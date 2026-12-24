"""What the live build receipt says about tools and UI packages."""
import copy
import os
import tempfile
import unittest
from pathlib import Path

import _stubs  # noqa: F401 - makes the live tooling importable
import build
import receipts

TOOL = {"path": "/usr/bin/tool", "sha256": "0" * 64, "version": "tool 1.0"}
RECEIPT = {
    "schema": receipts.BUILD_SCHEMA,
    "artifacts": {},
    "host_tools": {name: TOOL for name in receipts.BUILD_TOOLS},
    "input_manifest_sha256": "0" * 64,
    "node_modules": {"files": 1, "sha256": "0" * 64},
    "source_sha256": "0" * 64,
}


class BuildReceiptTest(unittest.TestCase):
    def folder(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        return Path(temporary.name).resolve()

    def test_every_change_below_node_modules_changes_the_digest(self):
        modules = self.folder()
        (modules / ".pnpm/a").mkdir(parents=True)
        (modules / ".pnpm/a/index.js").write_text("1")
        (modules / "a").symlink_to(".pnpm/a")
        seen = [build.node_modules_receipt(modules)]
        self.assertEqual(seen[0]["files"], 2)
        for change in (
            lambda: (modules / ".pnpm/a/index.js").write_text("2"),
            lambda: (modules / ".pnpm/a/index.js").chmod(0o755),
            lambda: (modules / ".pnpm/a/other.js").write_text(""),
            lambda: (modules / ".pnpm/a/.vite").mkdir() or (modules / ".pnpm/a/.vite/x").write_text(""),
            lambda: os.replace(modules / "a", modules / "b"),
        ):
            change()
            found = build.node_modules_receipt(modules)
            self.assertNotIn(found, seen)
            seen.append(found)
        # What the UI build writes itself.
        (modules / ".vite").mkdir()
        (modules / ".vite/results.json").write_text("{}")
        self.assertEqual(build.node_modules_receipt(modules), seen[-1])

    def test_folder_that_cannot_be_listed_is_refused(self):
        modules = self.folder()
        (modules / "a").mkdir()
        (modules / "a/index.js").write_text("1")
        (modules / "b.js").write_text("1")
        (modules / "a").chmod(0o311)
        self.addCleanup((modules / "a").chmod, 0o755)
        with self.assertRaisesRegex(build.BuildError, "cannot be listed"):
            build.node_modules_receipt(modules)

    def test_empty_or_absent_node_modules_are_refused(self):
        modules = self.folder()
        for path in (modules, modules / "absent"):
            with self.assertRaisesRegex(build.BuildError, "absent or empty"):
                build.node_modules_receipt(path)

    def test_tools_are_recorded_with_their_version(self):
        programs = self.folder()
        for name in receipts.BUILD_TOOLS:
            (programs / name).write_text(f"#!/bin/sh\necho {name} 1.2\necho more\n")
            (programs / name).chmod(0o755)
        environment = {"PATH": f"{programs}:/usr/bin:/bin"}
        tools = build.host_tools_receipt({}, environment)
        self.assertEqual({name: tool["version"] for name, tool in tools.items()},
                         {name: f"{name} 1.2" for name in receipts.BUILD_TOOLS})
        self.assertEqual(tools["cmake"]["path"], str(programs / "cmake"))
        (programs / "cmake").write_text("#!/bin/sh\nexit 1\n")
        with self.assertRaisesRegex(build.BuildError, "version: cmake"):
            build.host_tools_receipt({}, environment)

    def test_receipt_form(self):
        def check(value):
            receipts.require_build_receipt(value, error=ValueError, context="receipt")

        check(RECEIPT)
        for field, value in (("schema", "other"), ("host_tools", {}), ("host_tools", {**RECEIPT["host_tools"], "make": {}}),
                             ("node_modules", {"files": 0, "sha256": "0" * 64}), ("input_manifest_sha256", "x")):
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                check({**copy.deepcopy(RECEIPT), field: value})
        old = {name: RECEIPT[name] for name in ("artifacts", "input_manifest_sha256", "source_sha256")}
        with self.assertRaisesRegex(ValueError, "older format"):
            check({**old, "schema": "aula-ti8168-sip-endpoint-live-build-receipt-v1"})


if __name__ == "__main__":
    unittest.main()
