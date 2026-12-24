"""Source digest and local gate entry points."""
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import _stubs  # noqa: F401 - makes the live tooling importable
import gates
import source_provenance


class SourceDigestTest(unittest.TestCase):
    def test_finder_metadata_does_not_change_the_digest(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "lab").mkdir()
            (root / "lab/source.py").write_text("x = 1\n")
            before = source_provenance.source_digest(root=root, source_roots=(root / "lab",))
            (root / "lab/.DS_Store").write_bytes(b"finder")
            self.assertEqual(
                source_provenance.source_digest(root=root, source_roots=(root / "lab",)), before)


class LiveGatesTest(unittest.TestCase):
    def test_run_fails_before_any_gate_work(self):
        with tempfile.TemporaryDirectory() as temporary:
            helper = Path(temporary).resolve() / "helper"
            helper.touch()
            with patch.object(gates, "build_receipt") as receipt, \
                    patch.object(gates.subprocess, "run") as run, \
                    self.assertRaisesRegex(gates.GateError, "synthetic QEMU lane"):
                gates.run_gates(helper)
            receipt.assert_not_called()
            run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
