"""Whole runs of the target scripts on a simulated board, with a power cut at every durable step."""
import functools
import os
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from _board import Board, Services

PURGE = ("--purge-owned-state", "--purge-device-state")
WORKERS = min(8, os.cpu_count() or 1)


def in_parallel(function, items):
    with ThreadPoolExecutor(WORKERS) as pool:
        return list(pool.map(function, items))


TEMPLATES = tempfile.TemporaryDirectory(prefix="boards.")


@functools.cache
def template(*versions):
    board = Board(Path(TEMPLATES.name, "-".join(versions)), quick_verifier=True)
    for version in versions:
        board.installed(version)
    return board


class BoardTest(unittest.TestCase):
    def board(self, **options):
        holder = tempfile.TemporaryDirectory(prefix="board.")
        self.addCleanup(holder.cleanup)
        return Board(Path(holder.name) / "b", **options)

    def installed(self, *versions):
        holder = tempfile.TemporaryDirectory(prefix="board.")
        self.addCleanup(holder.cleanup)
        return template(*versions or ("1.0",)).copy(Path(holder.name) / "b")

    def running(self, board):
        services = Services(board)
        self.addCleanup(services.close)
        return services

    def ok(self, result):
        self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def purgeable(self):
        """An installation with the operator's state."""
        board = self.installed()
        board.write(board.base / "gateway/account.json", "{}")
        return board


class InstallTest(BoardTest):
    def test_real_verifier_accepts_an_installation(self):
        board = self.board().installed()
        self.assertEqual(os.readlink(board.base / "current"), "releases/1.0")
        self.assertIn(f"mount:{board.root}/etc/group:{board.base}/live-identities/group", board.rows())

    def test_power_cut_at_any_step(self):
        reference = template("1.0")
        rows = [row.replace(str(reference.root), "@") for row in reference.rows()]

        def cut(step):
            board = self.board(quick_verifier=True)
            first = board.install("1.0", crash_at=step)
            if step % 2:  # otherwise only the connection was lost
                board.reboot()
            second = board.install("1.0")
            return step, first.returncode, second, [row.replace(str(board.root), "@") for row in board.rows()]

        for step, first, second, found in in_parallel(cut, range(1, reference.syncs() + 1)):
            with self.subTest(step=step):
                self.assertNotEqual(first, 0)
                if step == reference.syncs():  # Everything was done.
                    self.assertIn("release is already active", second.stderr)
                else:
                    self.ok(second)
                self.assertEqual(sorted(row for row in found if not row.startswith(("release-sha256:", "sha256:"))),
                                 sorted(row for row in rows if not row.startswith(("release-sha256:", "sha256:"))))
                self.assertEqual(len(found), len(rows))

    def test_switched_passwd_source_without_its_rows_is_adopted(self):
        for foreign in ("", "other:x:900:900::/:/bin/sh\n"):
            with self.subTest(foreign=foreign):
                board = self.installed()
                before = board.rows()
                board.forget("root-ssh-")
                source = board.root / "var/lib/cbox/root-ssh-provision/account-overlays/op/passwd"
                for path in (source, board.root / "etc/passwd"):
                    path.write_text(path.read_text() + foreign)
                result = board.install("1.1")
                if foreign:
                    self.assertIn("backup already exists without journal ownership", result.stderr)
                else:
                    self.ok(result)
                    self.assertLess(set(before), set(board.rows()))

    def test_only_equal_files_are_adopted(self):
        board = self.installed()
        board.forget(f"file:{board.base}/live-start.sh", f"file:{board.base}/media-ready-gate")
        self.ok(board.install("1.1"))
        self.assertIn(f"file:{board.base}/live-start.sh", board.rows())
        board.forget(f"file:{board.base}/live-start.sh")
        starter = board.base / "live-start.sh"
        board.write(starter, starter.read_text() + "# changed\n", 0o755)
        self.assertIn("not recorded as owned", board.install("1.2").stderr)

    def test_recorded_release_is_activated_only_with_its_digest(self):
        board = self.installed("1.0", "1.1")
        self.assertIn("release is already active", board.install("1.1").stderr)
        manifest = board.root / "payload-1.0/payload-manifest.tsv"
        text = manifest.read_text()
        board.write("payload-1.0/other", "")
        board.write(manifest, text + "other\t0444\t" + "0" * 64 + "\t0\n", 0o444)
        self.assertIn("release already exists", board.install("1.0").stderr)
        board.write(manifest, text, 0o444)
        self.ok(board.install("1.0"))
        self.assertEqual(os.readlink(board.base / "current"), "releases/1.0")

    def test_staging_folders_of_dead_runs_are_deleted(self):
        board = self.installed()
        releases = board.base / "releases"
        kept = (".staging-1.1", ".staging-4242", ".staging-1.1-42x", ".staging-a b-42", "staging-1.1-42")
        for name in (".staging-1.1-4242", ".staging-2.0-rc1-7", *kept):
            board.write(releases / name / "bin/file", "")
        (releases / ".staging-1.0-99").symlink_to(board.root / "etc")
        self.ok(board.install("1.1"))
        self.assertEqual(sorted(path.name for path in releases.iterdir()),
                         sorted((*kept, ".staging-1.0-99", "1.0", "1.1")))
        self.assertTrue((board.root / "etc/passwd").exists())

    def test_published_release_needs_only_the_reserve(self):
        board = self.installed("1.0", "1.1")
        board.program("bin/du", 'echo "6000 $2"\n')
        for free, version, accepted in ((8048, "1.2", True), (8047, "1.3", False),
                                        (2048, "1.0", True), (2047, "1.1", False)):
            with self.subTest(free=free, version=version):
                board.program("bin/df", f"echo Filesystem; echo disk 99999 1 {free} 1% /\n")
                result = board.install(version)
                self.assertEqual(result.returncode == 0, accepted, result.stderr)
                if not accepted:
                    self.assertIn("insufficient persistent free space", result.stderr)

    def test_release_with_the_name_of_a_staging_folder_is_kept(self):
        board = self.installed()
        self.assertIn("staging folder", board.install(".staging-1.1-42").stderr)
        # An earlier installer has accepted it.
        (board.base / "releases/.staging-1.1-42").mkdir()
        with (board.base / "live-owned-files").open("a") as journal:
            journal.write("release:.staging-1.1-42\n")
        self.ok(board.install("1.1"))
        self.assertTrue((board.base / "releases/.staging-1.1-42").exists())

    def test_unfinished_removal_blocks_the_installer(self):
        for name in ("purge-transaction", "remove-transaction"):
            board = self.installed()
            board.write(board.base / name, "")
            self.assertIn("a removal is unfinished", board.install("1.1").stderr)

    def test_group_mount_is_recorded_after_a_stop(self):
        board = self.installed()
        row = f"mount:{board.root}/etc/group:{board.base}/live-identities/group"
        board.journal.write_text("".join(f"{line}\n" for line in board.rows() if line != row))
        self.ok(board.install("1.1"))
        self.assertIn(row, board.rows())

    def test_failed_root_ssh_apply_can_be_repeated(self):
        board = self.board(quick_verifier=True)
        overlay = board.root / "var/lib/cbox/root-ssh-provision/account-overlays/op"
        before = (overlay / "passwd").read_text()
        apply = (overlay / "apply.sh").read_text()
        board.write(overlay / "apply.sh", apply.replace("\ncp ", f"\n[ -e {board.root}/applies ] || exit 1\ncp "), 0o755)
        failed = board.install("1.0")
        self.assertIn("root-SSH apply failed", failed.stderr)
        self.assertEqual((overlay / "passwd").read_text(), before)
        board.write("applies", "")
        self.ok(board.install("1.0"))
        self.assertIn("aula-sip:", (board.root / "etc/passwd").read_text())


class StartTest(BoardTest):
    def test_running_installation_is_left_alone(self):
        board = self.installed()
        self.running(board)
        self.ok(board.start("start"))
        self.ok(board.start("start"))
        self.ok(board.start("enable-autostart"))
        self.assertEqual(board.calls(), ["start"])
        self.assertTrue((board.base / "autostart-enabled").is_file())

    def test_one_dead_service_does_not_end_the_others(self):
        board = self.installed()
        services = self.running(board)
        self.ok(board.start("start"))
        services.end("sip")
        result = board.start("start")
        self.assertIn("run stop, then start", result.stderr)
        self.assertEqual(board.calls(), ["start"])

    def test_failed_start_stops_everything(self):
        board = self.installed()
        board.write("start-fails", "")
        self.assertIn("preserved for retry", board.start("start").stderr)
        self.assertEqual(board.calls(), ["start", "stop"])

    def test_called_without_a_slash(self):
        board = self.installed()
        self.running(board)
        self.ok(board.run("live-start.sh", "start", cwd=board.base))
        self.assertEqual(board.calls(), ["start"])

    def autostarting(self):
        board = self.installed()
        self.running(board)
        self.ok(board.start("enable-autostart"))
        self.assertIn(f"file:{board.base}/autostart-enabled", board.rows())
        return board

    def test_power_cut_at_any_step_of_disabling_autostart(self):
        reference = self.autostarting()
        self.ok(reference.start("disable-autostart"))
        self.ok(reference.start("disable-autostart"))

        def cut(step):
            board = self.autostarting()
            first = board.start("disable-autostart", crash_at=step)
            return step, first.returncode, board.start("disable-autostart"), board

        for step, first, second, board in in_parallel(cut, range(1, 5)):
            with self.subTest(step=step):
                self.assertNotEqual(first, 0)
                self.ok(second)
                self.assertNotIn(f"file:{board.base}/autostart-enabled", board.rows())
                self.assertFalse((board.base / "autostart-enabled").exists())
                self.assertFalse((board.base / "autostart-transaction").exists())

    def test_marker_that_someone_else_removed_is_refused(self):
        board = self.autostarting()
        (board.base / "autostart-enabled").unlink()
        self.assertNotEqual(board.start("disable-autostart").returncode, 0)
        self.assertIn(f"file:{board.base}/autostart-enabled", board.rows())


class RestartTest(BoardTest):
    def supervised(self):
        board = self.installed()
        services = self.running(board)
        self.ok(board.start("enable-autostart"))
        self.tick(board)
        self.assertTrue((board.root / "run/aula-ti8168-sip-endpoint-autostart.ok").exists())
        return board, services

    def tick(self, board):
        self.ok(board.run(board.base / "live-autostart.sh"))

    def log(self, board):
        return (board.root / "run/aula-ti8168-sip-endpoint-autostart.log").read_text()

    def crash(self, services, service="sip"):
        services.end(service)
        services.begin(service)

    def test_crashed_service_is_restarted(self):
        board, services = self.supervised()
        self.tick(board)
        self.crash(services)
        self.tick(board)
        self.tick(board)
        self.assertEqual(board.calls(), ["start", "restart-crashed"])
        self.assertIn("sip", self.log(board))
        self.ok(board.start("health"))

    def test_stopped_service_stays_stopped(self):
        board, _ = self.supervised()
        self.ok(board.start("stop"))
        self.tick(board)
        self.assertEqual(board.calls(), ["start", "stop"])

    def test_stop_that_was_cut_off_is_no_crash(self):
        board, services = self.supervised()
        self.crash(services)  # the service has ended, and its PID file is still there
        board.program(board.base / "current/etc/init.d/S99aula", "exit 1\n")
        self.assertNotEqual(board.start("stop").returncode, 0)
        self.tick(board)
        self.assertNotIn("restarting", self.log(board))
        self.assertEqual((board.root / "run/aula-ti8168-sip-endpoint-autostart.restarts").read_text(), "stopped\n")

    def test_nothing_happens_without_autostart(self):
        board, services = self.supervised()
        self.ok(board.start("disable-autostart"))
        self.crash(services)
        self.tick(board)
        self.assertEqual(board.calls(), ["start"])

    def test_three_restarts_in_ten_minutes(self):
        board, services = self.supervised()
        for second in (1000, 1100, 1200, 1300, 9000):
            board.write("proc/uptime", f"{second}.00 1.00\n")
            self.crash(services)
            self.tick(board)
        self.assertEqual(board.calls(), ["start"] + ["restart-crashed"] * 3)
        self.assertEqual(self.log(board).count("no further restart"), 1)
        # The operator starts it again, and the count begins anew.
        self.ok(board.start("stop"))
        self.ok(board.start("start"))
        self.crash(services)
        self.tick(board)
        self.assertEqual(board.calls()[-3:], ["stop", "start", "restart-crashed"])

    def test_old_restarts_do_not_count(self):
        board, services = self.supervised()
        for second in (1000, 1300, 1601, 1901, 2202):
            board.write("proc/uptime", f"{second}.00 1.00\n")
            self.crash(services)
            self.tick(board)
        self.assertEqual(board.calls().count("restart-crashed"), 5)


class RollbackTest(BoardTest):
    def upgraded(self):
        board = self.installed("1.0", "1.1")
        self.running(board)
        return board

    def test_selects_the_older_release(self):
        board = self.upgraded()
        self.ok(board.rollback("--to", "1.0"))
        self.assertEqual(os.readlink(board.base / "current"), "releases/1.0")
        self.assertIn("already active", board.rollback("--to", "1.0").stderr)

    def test_failed_health_restores_the_newer_release(self):
        board = self.upgraded()
        board.write("start-fails", "")
        self.assertNotEqual(board.rollback("--to", "1.0").returncode, 0)
        self.assertEqual(os.readlink(board.base / "current"), "releases/1.1")

    def test_power_cut_at_any_step(self):
        reference = self.upgraded()
        self.ok(reference.rollback("--to", "1.0"))

        def cut(step):
            board = self.upgraded()
            first = board.rollback("--to", "1.0", crash_at=step)
            board.reboot()
            return step, first.returncode, board.start("start"), board

        for step, first, second, board in in_parallel(cut, range(1, reference.syncs() + 1)):
            with self.subTest(step=step):
                self.assertNotEqual(first, 0)
                self.ok(second)
                self.assertFalse((board.base / "rollback-transaction").exists())


class RemoveTest(BoardTest):
    def assert_purged(self, board):
        self.assertFalse(board.base.exists())
        self.assertNotIn("aula-", (board.root / "etc/passwd").read_text())
        self.assertNotIn("aula-", (board.root / "etc/group").read_text())
        self.assertNotIn("aula-ti8168", (board.root / "var/lib/cbox/crontabs/root").read_text())

    def test_power_cut_at_any_step_of_a_purge(self):
        reference = self.purgeable()
        self.ok(reference.remove(*PURGE))
        self.assert_purged(reference)

        def cut(step):
            board = self.purgeable()
            first = board.remove(*PURGE, crash_at=step)
            if step % 2:  # otherwise only the connection was lost
                board.reboot()
            # Its last steps delete the installed script; the one from the transfer then finishes.
            script = board.base / "live-remove.sh"
            again = board.run(script if script.exists() else board.scripts / "remove.sh", *PURGE)
            return step, first.returncode, again if again.returncode == 0 or board.base.exists() else None, board

        for step, first, second, board in in_parallel(cut, range(1, reference.syncs() + 1)):
            with self.subTest(step=step):
                self.assertNotEqual(first, 0)
                if second is not None:
                    self.ok(second)
                self.assert_purged(board)

    def test_purge_resumes_after_a_half_deleted_release(self):
        board = self.purgeable()
        # The first deletion of a release takes away a part of it, then the power fails.
        board.program("bin/rm", 'case ${2:-} in */releases/1.0) [ -e "$ROOT/cut" ] || {\n'
                      '    mv "$2/bin" "$ROOT/cut"; kill -KILL "$PPID"; exit 1; } ;; esac\nexec /bin/rm "$@"\n')
        self.assertNotEqual(board.remove(*PURGE).returncode, 0)
        self.assertTrue((board.base / "releases/1.0/etc/init.d/S99aula").exists())
        self.ok(board.remove(*PURGE))
        self.assert_purged(board)

    def test_leftover_blocks_the_purge_before_anything_is_deleted(self):
        for leftover in ("releases/.staging-1.1-4242", "sip/.account.json.pending", "device/.account.json.pending",
                         "gateway/.account.json.tmp.0123456789abcdeg", "gateway/.account.json.tmp.0123",
                         "gateway/.aula-settings-1-2", "sip/.aula-settings-1-", "sip/.aula-settings-1-2-3", "sip/.aula-settings-1-2:3",
                         "tls/service.log.1", ".live-incoming-77", "live-identities/.group.new"):
            with self.subTest(leftover=leftover):
                board = self.purgeable()
                if leftover.startswith(("releases", ".live", "live")):
                    (board.base / leftover).mkdir()
                else:
                    board.write(board.base / leftover, "")
                result = board.remove(*PURGE)
                self.assertIn("unexpected object blocks", result.stderr)
                self.assertIn(leftover, result.stderr)
                self.assertTrue((board.base / "gateway/account.json").exists())
                self.assertTrue((board.base / "current/bin/aula-sipd").exists())
                if (board.base / leftover).is_dir():
                    (board.base / leftover).rmdir()
                else:
                    (board.base / leftover).unlink()
                self.ok(board.remove(*PURGE))
                self.assert_purged(board)

    def test_leftovers_of_the_product_do_not_block_the_purge(self):
        board = self.purgeable()
        for name in ("gateway/service.log.1", "nginx/service.log.1", "sip/service.log.1", "device/service.log.1",
                     "gateway/.account.json.pending", "gateway/.account.json.tmp.0123456789abcdef",
                     "sip/.aula-settings-812-0"):
            board.write(board.base / name, "")
        (board.base / "device").chmod(0o700)
        self.ok(board.remove(*PURGE))
        self.assert_purged(board)

    def test_removed_profile_can_be_installed_and_purged(self):
        board = self.purgeable()
        config = (board.base / "aula-sipd.conf").read_text()
        self.ok(board.remove("--apply"))
        self.assertNotIn("aula-", (board.root / "etc/passwd").read_text())
        self.assertFalse(any((board.base / "releases").iterdir()))
        self.assertEqual([row for row in board.rows() if "live-start" in row or row.startswith(("release", "root-ssh"))], [])
        self.ok(board.remove("--apply"))
        self.ok(board.install("1.0"))
        self.assertIn("aula-sip:", (board.root / "etc/passwd").read_text())
        self.assertEqual((board.base / "aula-sipd.conf").read_text(), config)
        self.assertTrue((board.base / "gateway/account.json").exists())
        self.ok(board.remove("--apply"))
        self.ok(board.remove(*PURGE))
        self.assert_purged(board)

    def test_power_cut_at_any_step_of_a_removal(self):
        reference = self.purgeable()
        self.ok(reference.remove("--apply"))

        def cut(step):
            board = self.purgeable()
            first = board.remove("--apply", crash_at=step)
            if step % 2:
                board.reboot()
            arguments = PURGE if step % 3 == 0 else ("--apply",)
            return step, first.returncode, board.remove(*arguments), arguments, board

        for step, first, second, arguments, board in in_parallel(cut, range(1, reference.syncs() + 1)):
            with self.subTest(step=step):
                self.assertNotEqual(first, 0)
                self.ok(second)
                if arguments == PURGE:
                    self.assert_purged(board)
                else:
                    self.assertFalse((board.base / "remove-transaction").exists())
                    self.assertEqual(sorted(row.replace(str(board.root), "@") for row in board.rows()),
                                     sorted(row.replace(str(reference.root), "@") for row in reference.rows()))
                    self.ok(board.install("1.0"))

    def test_one_old_release_is_deleted(self):
        board = self.installed("1.0", "1.1", "1.2")
        for version, message in (("1.2", "is active"), ("1.1", "way back"), ("2.0", "not recorded"),
                                 ("../1.0", "unsafe"), (".", "unsafe")):
            with self.subTest(version=version):
                self.assertIn(message, board.remove("--release", version).stderr)
        self.assertEqual(len(list((board.base / "releases").iterdir())), 3)
        self.ok(board.remove("--release", "1.0"))
        self.assertEqual(sorted(path.name for path in (board.base / "releases").iterdir()), ["1.1", "1.2"])
        self.assertFalse(any(row.startswith(("release:1.0", "release-sha256:1.0")) for row in board.rows()))
        self.assertIn("not recorded", board.remove("--release", "1.0").stderr)
        self.ok(board.remove(*PURGE))
        self.assert_purged(board)

    def test_power_cut_at_any_step_of_deleting_a_release(self):
        reference = self.installed("1.0", "1.1", "1.2")
        self.ok(reference.remove("--release", "1.0"))

        def cut(step):
            board = self.installed("1.0", "1.1", "1.2")
            first = board.remove("--release", "1.0", crash_at=step)
            arguments = ("--release", "1.0") if step % 2 else PURGE
            return step, first.returncode, board.remove(*arguments), board

        for step, first, second, board in in_parallel(cut, range(1, reference.syncs() + 1)):
            with self.subTest(step=step):
                self.assertNotEqual(first, 0)
                self.ok(second)
                self.assertFalse((board.base / "releases/1.0").exists())
                self.assertFalse((board.base / "remove-transaction").exists())

    def test_unrecorded_selector_blocks_the_purge_before_anything_is_deleted(self):
        board = self.purgeable()
        row = f"link:{board.base}/current"
        self.assertIn(row, board.rows())
        board.journal.write_text("".join(f"{line}\n" for line in board.rows() if line != row))
        self.assertIn("unexpected object blocks owned-state purge: current", board.remove(*PURGE).stderr)
        self.assertTrue((board.base / "gateway/account.json").exists())


if __name__ == "__main__":
    unittest.main()
