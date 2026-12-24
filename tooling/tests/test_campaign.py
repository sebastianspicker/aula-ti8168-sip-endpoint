"""Campaign phases driven with stand-ins for the target, the peer, and the console."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import _stubs
import campaign
import campaign_actions
import campaign_evidence

SAMPLE = {
    "available_ram_mib": 100, "rss_mib": 10, "fds": 5, "clk_tck": 100, "state_mib": 1, "vendor_health": 1,
    "kernel_errors": 0, "network_errors": 0, "jffs_mounts": 1, "ext4_mounts": 1,
}
BASELINE_KEYS = (
    "mounts", "crontab", "passwd", "group", "shadow", "passwd_meta", "group_meta",
    "shadow_meta", "persistent_paths", "root_ssh",
)
CONFIRMED = {"LIVE_CONFIRM": "YES", "LIVE_REBOOT_CONFIRM": "GRACEFUL", "LIVE_PURGE_CONFIRM": "PURGE"}


class Temporary(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.tmp = Path(temporary.name).resolve()
        self.session = _stubs.session()
        self.patch(campaign_evidence, "ROOT", _stubs.private_work(self.tmp))
        self.private = campaign_evidence._private_root(self.session)

    def patch(self, target, name, value):
        patcher = patch.object(target, name, value)
        patcher.start()
        self.addCleanup(patcher.stop)

    def certificate(self):
        (self.private / "tls").mkdir(mode=0o700)
        (self.private / "tls/server.crt").touch()


class SoakTest(Temporary):
    def soak(self, call_state):
        self.certificate()
        status = dict.fromkeys(campaign._calls.ACTIVE_CALL_STATUS_KEYS)
        status["call_state"] = call_state
        self.requests = []

        def api(_session, _certificate, method, path, _body, **_kwargs):
            self.requests.append((method, path))
            return (dict(status) if method == "GET" else {"ok": True}), None

        for name, value in {
            "_temporary_console_password": lambda _prompt: bytearray(b"x" * 12),
            "_local_topology": lambda _session, contact: None,
            "_peer_process": lambda *_a: None,
            "_ssh_master": _stubs.master,
            "_verify_identity": lambda *_a: None,
            "_login_console": lambda *_a: ("c", "t"),
            "_refresh_console_session": lambda _s, _c, cookie, csrf: (cookie, csrf),
            "_request_call": lambda *_a: None,
            "_ssh": lambda *_a, **_k: b"",
            "_sample": lambda *_a: {**SAMPLE, "cpu_ticks": 0},
            "_api": api,
            "_finish_peer": lambda *_a: {"bye_seen": True},
        }.items():
            self.patch(campaign, name, value)
        self.patch(campaign._calls, "_stop_peer", lambda _peer: None)
        self.patch(campaign.time, "sleep", lambda _seconds: None)
        evidence = campaign_evidence.PhaseEvidence("soak-15", 1)
        campaign._soak(self.session, evidence, 15)
        return evidence

    def test_established_call_is_read_every_minute(self):
        evidence = self.soak("established")
        self.assertIs(evidence.checks["active_private_call"], True)
        self.assertEqual(self.requests.count(("GET", "/calls/active")), 15)

    def test_ended_call_fails_the_soak(self):
        with self.assertRaises(campaign.CampaignError):
            self.soak("terminated")


class SampleCommandTest(Temporary):
    def command(self):
        commands = []

        def ssh(_session, _known, _control, command, **_kwargs):
            commands.append(command)
            return b""

        self.patch(campaign, "_ssh", ssh)
        with self.assertRaises(campaign.CampaignError):
            campaign._sample(self.session, Path("known"), Path("control"))
        return commands[0]

    def test_clock_rate_comes_from_getconf_not_the_kernel_configuration(self):
        command = self.command()
        self.assertNotIn("CONFIG_HZ", command)
        self.assertNotIn("config.gz", command)
        self.assertIn("getconf CLK_TCK", command)

    def test_child_processes_are_sampled(self):
        collect = self.command().split("; rss=0;", 1)[0]
        run = self.tmp / "run"
        run.mkdir()
        (run / "web.pid").write_text("100\n")
        for pid, parent in (("100", "1"), ("101", "100"), ("102", "1000")):
            (self.tmp / "proc" / pid).mkdir(parents=True)
            (self.tmp / "proc" / pid / "status").write_text(f"Name:\tnginx\nPPid:\t{parent}\n")
        collect = collect.replace("/var/run/aula-ti8168-sip-endpoint", str(run))
        collect = collect.replace("/proc/", f"{self.tmp}/proc/")
        result = subprocess.run(["/bin/sh", "-c", collect + "; echo $pids"], capture_output=True, text=True,
                                check=True)
        self.assertEqual(sorted(result.stdout.split()), ["100", "101"])

    def test_only_a_vanished_service_ends_the_sampling(self):
        loop = "rss=0; " + self.command().split("; rss=0; ", 1)[1].split(" done; ", 1)[0]
        loop = loop.replace("/proc/", f"{self.tmp}/proc/")
        for pid in ("100", "102"):
            (self.tmp / "proc" / pid / "fd").mkdir(parents=True)
        (self.tmp / "proc/100/status").write_text("VmRSS:\t2048 kB\n")
        (self.tmp / "proc/100/stat").write_text(" ".join(["1"] * 20))
        # 101 is gone before it is looked at, 102 while it is read.
        for gone in ("101", "102"):
            for services, expected in (("100", (0, "2 2")), (f"100 {gone}", (1, ""))):
                with self.subTest(gone=gone, services=services):
                    script = (f"set -eu; pids='100 {gone}'; services='{services}'; {loop} done; "
                              "echo $rss $cpu_ticks")
                    result = subprocess.run(["/bin/sh", "-c", script], capture_output=True, text=True,
                                            check=False)
                    self.assertEqual((result.returncode, result.stdout.strip()), expected)


class RemovalTest(Temporary):
    def publish(self, *, passed, baseline=None):
        evidence = campaign_evidence.PhaseEvidence("preflight", 1)
        if baseline is not None:
            evidence.private_observations["baseline"] = baseline
        evidence.checks["target_baseline" if passed else "phase_completed"] = passed
        campaign_evidence._publish(evidence, self.session)

    def remove(self):
        self.commands = []
        baseline = {**dict.fromkeys(BASELINE_KEYS, "x"), "profile": "absent"}

        def ssh(_session, _known, _control, command, **_kwargs):
            self.commands.append(command)
            return b""

        campaign_actions.remove(
            self.session, campaign_evidence.PhaseEvidence("remove", 3),
            local_topology=lambda _s, contact: None, ssh_master=_stubs.master,
            verify_identity=lambda *_a: None, remote_baseline=lambda *_a: dict(baseline), ssh=ssh,
            private_root=campaign_evidence._private_root,
        )
        return self.commands[0]

    def test_a_later_failed_preflight_keeps_the_good_baseline(self):
        self.publish(passed=True, baseline=dict.fromkeys(BASELINE_KEYS, "x"))
        self.publish(passed=False)
        self.publish(passed=False, baseline=dict.fromkeys(BASELINE_KEYS, "other"))
        self.remove()

    def test_no_passed_baseline_refuses_removal(self):
        self.publish(passed=False)
        with self.assertRaises(campaign.CampaignError):
            self.remove()

    def test_removal_without_autostart_marker(self):
        self.publish(passed=True, baseline=dict.fromkeys(BASELINE_KEYS, "x"))
        command = self.remove()
        base = self.tmp / "target"
        base.mkdir()
        (base / "live-start.sh").write_text(
            '#!/bin/sh\necho "$1" >>"$(dirname "$0")/calls"\n[ "$1" != disable-autostart ] || '
            '[ -f "$(dirname "$0")/autostart-enabled" ]\n')
        (base / "live-start.sh").chmod(0o700)
        (base / "live-remove.sh").write_text('echo removed >>"$(dirname "$0")/calls"\n')
        command = command.replace("/var/lib/cbox/aula-ti8168-sip-endpoint", str(base))
        self.assertNotIn("/var/lib", command)
        for marker, expected in ((False, ["stop", "removed"]), (True, ["stop", "disable-autostart", "removed"])):
            with self.subTest(marker=marker):
                if marker:
                    (base / "autostart-enabled").touch()
                (base / "calls").write_text("")
                subprocess.run(["/bin/sh", "-c", command], check=True, capture_output=True)
                self.assertEqual((base / "calls").read_text().split(), expected)


class GateCheckTest(Temporary):
    def refuse(self, argv, **_kwargs):
        self.assertEqual(argv[-1], "--check")
        raise campaign.CampaignError("gate check failed")

    def test_install_checks_the_receipt_before_any_transfer(self):
        transfers = []
        self.patch(campaign, "_run", self.refuse)
        for name, value in {
            "_verified_payload_digest": lambda: "0" * 64,
            "_certificate": lambda _s: (Path("c"), Path("k")),
            "_local_topology": lambda _s, contact: None,
            "_ssh_master": _stubs.master,
            "_verify_identity": lambda *_a: None,
            "_tar_transfer": lambda *_a, **_k: transfers.append(1),
            "_ssh": lambda *_a, **_k: b"",
        }.items():
            self.patch(campaign, name, value)
        with self.assertRaisesRegex(campaign.CampaignError, "gate check failed"):
            campaign._install(self.session, campaign_evidence.PhaseEvidence("install", 1))
        self.assertEqual(transfers, [])

    def test_smoke_and_reboot_check_the_receipt_first(self):
        self.certificate()
        reached = []
        self.patch(campaign, "_run", self.refuse)
        self.patch(campaign, "_verified_payload_digest", lambda: "0" * 64)
        self.patch(campaign, "_temporary_console_password", lambda _p: reached.append("password"))
        self.patch(campaign, "_local_topology", lambda _s, contact: reached.append("topology"))
        for phase in (campaign._smoke, campaign._reboot):
            with self.subTest(phase=phase.__name__), \
                    self.assertRaisesRegex(campaign.CampaignError, "gate check failed"):
                phase(self.session, campaign_evidence.PhaseEvidence("smoke", 1))
        self.assertEqual(reached, [])


class SmokeEvidenceTest(Temporary):
    def test_no_rendering_check_is_claimed(self):
        self.certificate()
        for name, value in {
            "_run": lambda *_a, **_k: None,
            "_verified_payload_digest": lambda: "0" * 64,
            "_temporary_console_password": lambda _p: bytearray(b"x" * 12),
            "_local_topology": lambda _s, contact: None,
            "_ssh_master": _stubs.master,
            "_verify_identity": lambda *_a: None,
            "_ssh": lambda *_a, **_k: b"",
            "_establish_console": lambda *_a: ("c", "t"),
            "_signaling_only_call": lambda *_a: {},
            "_local_hangup_media_call": lambda *_a: {"dtmf_tones": [11]},
            "_withheld_final_reconnect": lambda *_a: {},
            "_remote_hangup_call": lambda *_a: {},
            "_tar_transfer": lambda *_a, **_k: None,
            "_login_console": lambda *_a: ("c", "t"),
            "_short_call": lambda *_a: {},
        }.items():
            self.patch(campaign, name, value)
        evidence = campaign_evidence.PhaseEvidence("smoke", 1)
        campaign._smoke(self.session, evidence)
        self.assertFalse([name for name in evidence.checks if "rendering" in name])


class UnresolvedPhaseTest(Temporary):
    def run_main(self, action, extra=None):
        session = _stubs.session(require_action=lambda _action: None)
        ran = []
        with patch.object(campaign, "_require_private_identity_provider", lambda: None), \
                patch.object(campaign, "load_session", lambda _path: session), \
                patch.object(campaign, "_run_action", lambda name, _s, _e: ran.append(name)), \
                patch.object(campaign.resource, "setrlimit", lambda *_a: None), \
                patch.dict(os.environ, {**CONFIRMED, **(extra or {})}, clear=True), \
                patch("sys.argv", ["campaign.py", action]), \
                patch("sys.stdout"), patch("sys.stderr"):
            campaign.main()
        return ran

    def test_interrupted_or_failed_change_blocks_until_acknowledged(self):
        for state in ("interrupted", "failed"):
            with self.subTest(state=state):
                campaign_evidence._record_journal(self.session, "install", "started")
                campaign_evidence._record_journal(self.session, "install", state)
                self.assertEqual(self.run_main("preflight"), ["preflight"])
                self.assertEqual(self.run_main("smoke"), [])
                self.assertEqual(self.run_main("smoke", {"LIVE_RECOVERY_CONFIRM": "yes"}), [])
                self.assertEqual(self.run_main("remove"), ["remove"])
                campaign_evidence._record_journal(self.session, "install", state)
                self.assertEqual(self.run_main("smoke", {"LIVE_RECOVERY_CONFIRM": "RECONCILED"}), ["smoke"])
                # The acknowledged phase completed, so the next one needs no acknowledgement.
                self.assertEqual(self.run_main("soak-15"), ["soak-15"])

    def test_failed_read_only_phase_does_not_block(self):
        campaign_evidence._record_journal(self.session, "preflight", "failed")
        self.assertEqual(self.run_main("install"), ["install"])


class EvidenceWriteTest(Temporary):
    def test_failed_write_leaves_no_record(self):
        def fail(*_args, **_kwargs):
            raise campaign.CampaignError("disk full")

        with patch.object(campaign_evidence.receipts, "write_all", fail), \
                self.assertRaises(campaign.CampaignError):
            campaign_evidence._record_journal(self.session, "install", "started")
        journal = campaign_evidence._journal_root(self.session)
        self.assertEqual(list(journal.iterdir()), [])
        record = campaign_evidence._record_journal(self.session, "install", "started")
        self.assertEqual(list(journal.iterdir()), [record])


if __name__ == "__main__":
    unittest.main()
