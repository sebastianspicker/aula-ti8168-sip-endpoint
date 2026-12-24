"""A crash between mkdir and the pid write must not wedge the operation lock or autostart."""
import os
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from _fragments import PRELUDE, TI8168, function_text, run_sh

SCRIPTS = ["install.sh", "start.sh", "rollback.sh", "remove.sh", "configure-private-lab.sh"]


class LockRecoveryTest(unittest.TestCase):
    def acquire(self, script, prepare):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            lock = tmp / "lock"
            prepare(lock)
            result = run_sh(tmp / "run.sh", PRELUDE + f"LOCK={lock}\nstaged_untransacted=0\n"
                            + function_text(script, "acquire_lock") + "\n"
                            + function_text(script, "release_lock") + "\nacquire_lock\n")
            pid = (lock / "pid").read_text().strip() if (lock / "pid").exists() else None
            return result, pid

    def test_stale_empty_lock_is_reclaimed(self):
        def prepare(lock):
            lock.mkdir()
            old = time.time() - 120
            os.utime(lock, (old, old))
        for script in SCRIPTS:
            with self.subTest(script=script):
                result, pid = self.acquire(script, prepare)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(pid and pid.isdigit(), pid)

    def test_fresh_empty_lock_and_live_lock_are_kept(self):
        def fresh(lock):
            lock.mkdir()

        def live(lock):
            lock.mkdir()
            (lock / "pid").write_text(f"{os.getpid()}\n")
            old = time.time() - 120
            os.utime(lock, (old, old))
        for script in SCRIPTS:
            for prepare in (fresh, live):
                with self.subTest(script=script, case=prepare.__name__):
                    result, _ = self.acquire(script, prepare)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("another live operation is active", result.stderr)

    def test_dead_owner_is_replaced(self):
        def prepare(lock):
            lock.mkdir()
            (lock / "pid").write_text(f"{ended_process()}\n")
        for script in SCRIPTS:
            with self.subTest(script=script):
                result, pid = self.acquire(script, prepare)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(pid and pid.isdigit(), pid)

    def test_only_one_of_two_contenders_takes_over(self):
        """The second script takes the dead lock while the first one is between its check and its claim."""
        for script in SCRIPTS:
            with self.subTest(script=script), tempfile.TemporaryDirectory() as tmp:
                tmp = Path(tmp)
                lock = tmp / "lock"
                lock.mkdir()
                (lock / "pid").write_text(f"{ended_process()}\n")
                text = PRELUDE + f"LOCK={lock}\n" + function_text(script, "acquire_lock") + "\n"
                (tmp / "second.sh").write_text(text + f"acquire_lock\necho $$ > {tmp}/winner\n")
                result = run_sh(tmp / "run.sh", text + "kill() {\n"
                                f"    [ -e {tmp}/winner ] || sh {tmp}/second.sh\n    return 1\n}}\nacquire_lock\n")
                self.assertIn("another live operation is active", result.stderr)
                self.assertEqual((lock / "pid").read_text(), (tmp / "winner").read_text())


def ended_process():
    process = subprocess.Popen(["true"])
    process.wait()
    return process.pid


class AutostartOnceTest(unittest.TestCase):
    def run_autostart(self, tmp, users="return 0", times=3):
        text = (TI8168 / "autostart.sh").read_text()
        tail = text[text.index('[ ! -e "$SENTINEL" ]'):]
        starter = tmp / "starter.sh"
        starter.write_text(f'#!/bin/sh\n[ "$1" = start ] && echo x >> {tmp}/starts\nexit 1\n')
        starter.chmod(0o755)
        stubs = "".join(f"{n}() {{ :; }}\n" for n in (
            "validate_current", "safe_executable", "validated_preflight",
            "record_healthy_sentinel", "prepare_startup_log"))
        body = (f"set -eu\nSENTINEL={tmp}/ok\nATTEMPT={tmp}/attempt\nSTARTUP_LOG={tmp}/log\nLOCK={tmp}/lock\n"
                f"STARTER={starter}\n{stubs}service_users_resolve() {{ {users}; }}\n"
                + function_text("autostart.sh", "operation_is_active") + tail)
        for _ in range(times):
            result = run_sh(tmp / "run.sh", body)
            self.assertEqual(result.returncode, 0, result.stderr)
        return (tmp / "starts").read_text() if (tmp / "starts").exists() else ""

    def test_passing_conditions_do_not_use_up_the_attempt(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            self.assertEqual(self.run_autostart(tmp, users="return 1"), "")
            (tmp / "lock").mkdir()
            self.assertEqual(self.run_autostart(tmp), "")
            (tmp / "lock/pid").write_text(f"{os.getpid()}\n")
            self.assertEqual(self.run_autostart(tmp), "")
            self.assertFalse((tmp / "attempt").exists())
            (tmp / "lock/pid").write_text(f"{ended_process()}\n")
            self.assertEqual(self.run_autostart(tmp), "x\n")

    def test_failed_start_is_attempted_once_per_boot(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self.run_autostart(Path(tmp)), "x\n")


if __name__ == "__main__":
    unittest.main()
