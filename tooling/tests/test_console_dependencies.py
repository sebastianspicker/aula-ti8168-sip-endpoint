"""Console dependency installation in a throwaway checkout; pnpm is replaced."""
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import _stubs  # noqa: F401 - makes the console tooling importable

import dependencies


class ConsoleDependenciesTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.addCleanup(os.umask, os.umask(0o022))
        web = self.root / "product/console/web"
        web.mkdir(parents=True)
        for name in dependencies.MANIFESTS:
            (web / name).write_text("{}\n")

    def test_group_writable_umask_does_not_break_a_fresh_checkout(self):
        os.umask(0o002)
        dependencies.Dependencies(self.root)

    def test_leftover_pending_file_does_not_block_installation(self):
        installer = dependencies.Dependencies(self.root)
        installer.project.mkdir(parents=True)
        (installer.project / ".package.json.pending").write_text("left by a killed run")
        with patch.object(dependencies, "supervise", lambda *_a: 0), \
                patch.object(installer, "readiness", dict):
            self.assertEqual(installer.install(), 0)
        self.assertFalse((installer.project / ".package.json.pending").exists())


if __name__ == "__main__":
    unittest.main()
