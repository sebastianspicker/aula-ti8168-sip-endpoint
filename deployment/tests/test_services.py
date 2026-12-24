"""The service scripts of the payload: S99aula and aula-service, on a simulated board."""
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from _board import SERVICES, SHELL, Board, Services
from _fragments import TI8168

RUNTIME = TI8168.parents[1] / "payload/runtime"


class ServiceScriptTest(unittest.TestCase):
    def setUp(self):
        holder = tempfile.TemporaryDirectory(prefix="services.")
        self.addCleanup(holder.cleanup)
        self.board = Board(Path(holder.name) / "b", quick_verifier=True)

    def script(self, name):
        text = (RUNTIME / name).read_text()
        # The builder puts the runtime prefix here; without real mounts it is the persistent folder.
        text = text.replace("/opt/aula-ti8168-sip-endpoint/current", str(self.board.base / "current"))
        return self.board.write(f"payload/{name}", self.board.rewrite(text), 0o755)

    def execute(self, path, *arguments):
        return subprocess.run([SHELL, str(path), *arguments], capture_output=True, text=True, timeout=60,
                              env={"PATH": self.board.path, "ROOT": str(self.board.root)}, check=False)


class InitScriptTest(ServiceScriptTest):
    def setUp(self):
        super().setUp()
        self.board.installed()
        self.board.write("var/run/cbox/vendor-media.ready", "")
        self.board.program("bin/sleep", "exit 0\n")
        self.board.program("bin/start-stop-daemon", 'for name; do :; done\n'
                           'echo "$name" >> "$ROOT/started"\ncat "$ROOT/pids/$name" > "$5"\n')
        self.init = self.script("etc/init.d/S99aula")
        self.pids = self.board.root / "var/run/aula-ti8168-sip-endpoint"

    def services(self):
        services = Services(self.board, releases=self.board.base)
        self.addCleanup(services.close)
        return services

    def started(self):
        path = self.board.root / "started"
        return path.read_text().split() if path.exists() else []

    def test_second_start_changes_nothing(self):
        services = self.services()
        first = self.execute(self.init, "start")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(self.started(), list(SERVICES))
        second = self.execute(self.init, "start")
        self.assertEqual(second.returncode, 1)
        self.assertIn("already running, nothing was changed", second.stderr)
        self.assertEqual(self.started(), list(SERVICES))
        self.assertEqual({name: process.poll() for name, process in services.running.items()},
                         dict.fromkeys(SERVICES))
        self.assertEqual(sorted(path.stem for path in self.pids.iterdir()), sorted(SERVICES))

    def test_only_crashed_services_are_restarted(self):
        services = self.services()
        self.assertEqual(self.execute(self.init, "start").returncode, 0)
        old = {path.stem: path.read_text() for path in self.pids.iterdir()}
        services.end("sip")
        services.begin("sip")
        (self.pids / "web.pid").unlink()  # stopped, not crashed
        result = self.execute(self.init, "restart-crashed")
        self.assertEqual(result.returncode, 0, result.stderr)
        new = {path.stem: path.read_text() for path in self.pids.iterdir()}
        self.assertEqual(self.started(), [*SERVICES, "sip"])
        self.assertEqual(sorted(new), ["device", "gateway", "sip"])
        self.assertNotEqual(new["sip"], old["sip"])
        services.end("sip")
        self.assertIn("ended again: sip", self.execute(self.init, "restart-crashed").stderr)

    def test_one_broken_service_does_not_keep_the_others_down(self):
        services = self.services()
        self.assertEqual(self.execute(self.init, "start").returncode, 0)
        for name in ("device", "sip", "web"):
            services.end(name)
            services.begin(name)
        services.end("device")  # ends again after each start
        old = (self.pids / "sip.pid").read_text()
        self.board.write("etc/resolv.conf", "nameserver 10.0.0.1\n", 0o666)
        result = self.execute(self.init, "restart-crashed")
        self.assertEqual(result.returncode, 1)
        self.assertIn("ended again: device", result.stderr)
        self.assertIn("could not be started: sip", result.stderr)
        self.assertEqual(self.started(), [*SERVICES, "device", "web"])
        self.assertEqual((self.pids / "sip.pid").read_text(), old)
        self.board.write("etc/resolv.conf", "nameserver 10.0.0.1\n", 0o644)
        services.begin("device")
        self.assertEqual(self.execute(self.init, "restart-crashed").returncode, 0)
        self.assertEqual(self.started()[-2:], ["device", "sip"])

    def test_three_valid_nameservers_are_used(self):
        for text, servers in (("nameserver 192.168.1.1\n", "192.168.1.1"),
                              (("nameserver fe80::1%eth0\nnameserver 10.0.0.1\nsearch lan\nnameserver 10.0.0.2\n"
                               "nameserver 10.0.0.300\nnameserver 10.0.0\nnameserver\nnameserver 010.0.0.9\n"
                               "nameserver 10.0.0.3 # third\nnameserver 10.0.0.4\n"), "10.0.0.1,10.0.0.2,10.0.0.3"),
                              ("nameserver ::1\n", ""), ("", "")):
            with self.subTest(text=text):
                self.board.write("etc/resolv.conf", text)
                script = self.init.read_text()
                fragment = self.board.write("dns.sh", script[:script.index("\nprepare_state_view()")]
                                            + "\nsip_dns_servers\n")
                result = self.execute(fragment)
                self.assertEqual((result.returncode, result.stdout), (0, servers), result.stderr)

    def test_start_after_all_services_have_died(self):
        services = self.services()
        self.assertEqual(self.execute(self.init, "start").returncode, 0)
        old = {path.name: path.read_text() for path in self.pids.iterdir()}
        services.close()
        self.services()
        again = self.execute(self.init, "start")
        self.assertEqual(again.returncode, 0, again.stderr)
        new = {path.name: path.read_text() for path in self.pids.iterdir()}
        self.assertEqual(sorted(new), sorted(old))
        self.assertTrue(all(new[name] != old[name] for name in old))


class LogCapTest(ServiceScriptTest):
    def test_running_service_keeps_its_log_small(self):
        self.board.base.mkdir()
        for service, logs in (("device", ["device/service.log"]),
                              ("web", ["nginx/service.log", "nginx/nginx-error.log", "nginx/nginx-access.log"])):
            with self.subTest(service=service):
                state = self.board.root / "run/aula-state"
                for name in logs:
                    self.board.write(state / name, "old line\n" * 150000 + "last line\n")
                self.board.program("bin/sleep", "exec /bin/sleep 0.1\n")
                self.board.program(self.board.base / "current/bin" / SERVICES[service],
                                   "/bin/sleep 1.5\necho written later\n")
                started = time.monotonic()
                result = self.execute(self.script("bin/aula-service"), service)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertLess(time.monotonic() - started, 30)
                for name in logs:
                    self.assertLessEqual((state / name).stat().st_size, 262144 + 100, name)
                self.assertTrue((state / logs[0]).read_text().endswith("last line\nwritten later\n"))
                self.assertEqual([path.name for path in (self.board.root / "tmp").iterdir()], [])


if __name__ == "__main__":
    unittest.main()
