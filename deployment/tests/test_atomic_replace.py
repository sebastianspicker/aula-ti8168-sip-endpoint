"""atomic-replace.c swaps one release link for another and refuses everything else."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "payload/atomic-replace.c"
COMPILER = shutil.which(os.environ.get("CC", "cc")) or ""


@unittest.skipUnless(COMPILER, "needs a C compiler")
class AtomicReplaceTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        holder = tempfile.TemporaryDirectory(prefix="replace.")
        cls.addClassCleanup(holder.cleanup)
        cls.tool = Path(holder.name) / "aula-atomic-replace"
        subprocess.run([COMPILER, "-std=c99", "-Wall", "-Wextra", "-Werror", "-O2", str(SOURCE),
                        "-o", str(cls.tool)], check=True, timeout=60)

    def setUp(self):
        holder = tempfile.TemporaryDirectory(prefix="replace.")
        self.addCleanup(holder.cleanup)
        self.folder = Path(holder.name).resolve()
        self.new = self.folder / ".current-new"
        self.new.symlink_to("releases/2")
        self.current = self.folder / "current"

    def replace(self, *arguments):
        return subprocess.run([str(self.tool), *map(str, arguments)], capture_output=True, text=True,
                              timeout=60, check=False)

    def test_replaces_a_link_and_creates_a_missing_one(self):
        for previous in ("releases/1", None):
            with self.subTest(previous=previous):
                if previous:
                    self.current.symlink_to(previous)
                else:
                    self.current = self.folder / "other"
                    self.new.symlink_to("releases/2")
                result = self.replace(self.new, self.current)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(os.readlink(self.current), "releases/2")
                self.assertFalse(self.new.is_symlink())

    def test_refuses_what_is_not_a_link_in_the_same_folder(self):
        (self.folder / "file").write_text("x")
        (self.folder / "below").mkdir()
        for source, target, message in (
                (self.new, self.folder / "file", "destination is not a symlink"),
                (self.new, self.folder / "below", "destination is not a symlink"),
                (self.folder / "file", self.current, "source is not a symlink"),
                (self.new, self.folder / "below/current", "requires a shared parent directory"),
                (".current-new", self.current, "rejecting invalid path")):
            with self.subTest(message=message):
                result = self.replace(source, target)
                self.assertEqual(result.returncode, 1)
                self.assertIn(message, result.stderr)
        self.assertEqual((self.folder / "file").read_text(), "x")
        self.assertTrue(self.new.is_symlink())


if __name__ == "__main__":
    unittest.main()
