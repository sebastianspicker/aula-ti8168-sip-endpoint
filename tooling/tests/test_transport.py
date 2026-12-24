"""SSH transport and transfer checks without a network connection."""
import io
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import _stubs
import campaign
import campaign_transfer
import campaign_transport


class TransferPrefixTest(unittest.TestCase):
    def remote_command(self, directory):
        commands = []
        archive = directory / "archive.tar"
        archive.write_bytes(b"")

        class Process:
            def __init__(self, argv, **_kwargs):
                commands.append(argv[-1])
                self.stdin = io.BytesIO()

            def wait(self, timeout=None):
                return 0

        with patch.object(campaign_transfer, "_snapshot_transfer_archive", lambda *_a: (archive, b"")), \
                patch.object(campaign_transfer.subprocess, "Popen", Process):
            campaign_transfer._tar_transfer(
                _stubs.session(), Path("known"), Path("control"), [],
                "/run/.aula-ti8168-sip-endpoint-live-lab1")
        return commands[0]

    def test_run_directory_writable_by_others_is_refused(self):
        with tempfile.TemporaryDirectory() as temporary:
            tmp = Path(temporary).resolve()
            prefix = self.remote_command(tmp).split("[ ! -e /run/", 1)[0]
            run = tmp / "run"
            run.mkdir()
            # The check for a root owner cannot hold for a test folder; expect this user instead.
            prefix = prefix.replace("= 0 ]", f"= {os.getuid()} ]").replace(" /run", f" {run}")
            self.assertNotIn(" /run", prefix)
            for mode, accepted in ((0o755, True), (0o777, False), (0o775, False)):
                with self.subTest(mode=oct(mode)):
                    run.chmod(mode)
                    result = subprocess.run(["/bin/sh", "-c", prefix + "echo reached"],
                                            capture_output=True, text=True, check=False)
                    self.assertEqual("reached" in result.stdout, accepted, result.stderr)


class ControlSocketTest(unittest.TestCase):
    def test_control_path_is_short_private_and_removed(self):
        with tempfile.TemporaryDirectory() as temporary:
            private = Path(temporary) / ".work/live" / ("a" * 64) / "private"
            private.mkdir(parents=True)
            seen = []

            def run(argv, **_kwargs):
                if "-M" in argv:
                    control = next(item for item in argv if item.startswith("ControlPath="))
                    path = Path(control.partition("=")[2])
                    seen.append((path, path.parent.stat().st_mode & 0o777))

            with patch.object(campaign_transport, "_private_root", lambda _s: private), \
                    patch.object(campaign_transport, "_run", run), \
                    campaign_transport._ssh_master(
                        _stubs.session(session_id="a" * 64), topology=lambda _s, contact: None,
                        scan_host_key=lambda _s, directory: (directory / "known-hosts", [])):
                pass
            control, mode = seen[0]
            # ssh appends a 17-byte suffix while it creates the socket; macOS allows 103 bytes.
            self.assertLess(len(os.fsencode(control)) + 17, 104, control)
            self.assertEqual(mode, 0o700)
            self.assertTrue(control.is_relative_to(tempfile.gettempdir()))
            self.assertFalse(control.parent.exists())


class KeepaliveTest(unittest.TestCase):
    def test_dead_connection_is_detected(self):
        options = campaign_transport._ssh_options(_stubs.session(), Path("known"))
        self.assertIn("ServerAliveInterval=15", options)
        self.assertIn("ServerAliveCountMax=4", options)


class CertificateLifetimeTest(unittest.TestCase):
    def test_expiring_certificate_stops_the_reboot_before_any_change(self):
        with tempfile.TemporaryDirectory() as temporary:
            private = Path(temporary)
            (private / "tls").mkdir()
            (private / "tls/server.crt").touch()
            reached = []

            def run(argv, **_kwargs):
                return subprocess.CompletedProcess(argv, 1 if "-checkend" in argv else 0, b"", b"")

            with patch.object(campaign, "_private_root", lambda _s: private), \
                    patch.object(campaign, "_run", run), \
                    patch.object(campaign, "_local_topology", lambda *_a, **_k: reached.append(1)), \
                    self.assertRaisesRegex(campaign.CampaignError, "expire"):
                campaign._reboot(_stubs.session(), None)
            self.assertEqual(reached, [])

    def test_fresh_certificate_passes_the_real_check(self):
        with tempfile.TemporaryDirectory() as temporary:
            certificate, key = Path(temporary) / "server.crt", Path(temporary) / "server.key"
            subprocess.run(
                ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj",
                 "/CN=console.invalid", "-keyout", str(key), "-out", str(certificate)],
                check=True, capture_output=True)
            campaign_transport._require_certificate_lifetime(certificate)


if __name__ == "__main__":
    unittest.main()
