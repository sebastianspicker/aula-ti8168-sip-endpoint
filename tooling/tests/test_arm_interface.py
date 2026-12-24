"""The source scan of the ARM interface report."""
import importlib.util
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[2] / "product/sipd/tools"
spec = importlib.util.spec_from_file_location("audit_arm_interface", TOOLS / "audit-arm-interface.py")
assert spec is not None and spec.loader is not None
audit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(audit)


class SourceScanTest(unittest.TestCase):
    def test_reports_a_forbidden_call_in_every_kind_of_source_file(self):
        policy = audit.load_policy(TOOLS / "linux-2.6.37-interface-policy.json")
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            for name in ("a.c", "b.h", "c.inc"):
                (root / name).write_text("// getrandom(\nint fd = memfd_create(name, 0);\n")
            with patch.object(audit, "PROJECT", root):
                _, findings, conditional = audit.source_findings(root, policy)
        self.assertEqual([(item["path"], item["line"], item["interface"]) for item in findings],
                         [(name, 2, "memfd_create") for name in ("a.c", "b.h", "c.inc")])
        self.assertEqual(conditional, [])


if __name__ == "__main__":
    unittest.main()
