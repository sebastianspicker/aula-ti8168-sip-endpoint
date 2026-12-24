"""The dependency snapshot and the host build scripts, run against stub tools."""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

import _stubs

SCRIPTS = _stubs.ROOT / "dependencies/scripts"


class AdvisorySnapshotTest(unittest.TestCase):
    def test_every_verified_fix_is_in_the_snapshot(self):
        manifest = json.loads((_stubs.ROOT / "product/sipd/third_party/manifest.json").read_text())
        snapshot = json.loads(
            (_stubs.ROOT / "dependencies/advisories/pjproject-advisory-snapshot.json").read_text())
        ancestors = []

        def find(value):
            if isinstance(value, dict):
                ancestors.extend(value.get("verified_fix_ancestry", {}).get("ancestors", []))
                for child in value.values():
                    find(child)
            elif isinstance(value, list):
                for child in value:
                    find(child)

        find(manifest)
        self.assertTrue(ancestors)
        commits = [item["commit"] for item in snapshot["required_ancestor_commits"]]
        for ancestor in ancestors:
            short = re.match(r"[0-9a-f]+", ancestor).group(0)
            with self.subTest(ancestor=ancestor):
                self.assertTrue(any(commit.startswith(short) for commit in commits))


class HostBuild(unittest.TestCase):
    """A copy of one build script in a temporary tree, with stub tools first on PATH."""

    script = name = version = ""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        (self.root / "dependencies/scripts").mkdir(parents=True)
        shutil.copy(SCRIPTS / self.script, self.root / "dependencies/scripts")
        self.stubs = self.root / "stubs"
        self.stubs.mkdir()
        (self.stubs / "python3").symlink_to(sys.executable)
        self.stub("curl", "exit 9")

    def stub(self, name, body):
        (self.stubs / name).write_text(f"#!/bin/sh\n{body}\n")
        (self.stubs / name).chmod(0o755)

    def archive(self, filename, member, text):
        source = self.root / "archive-source" / member
        source.parent.mkdir(parents=True)
        source.write_text(text)
        source.chmod(0o755)
        cache = self.root / ".work/cache/dependencies"
        cache.mkdir(parents=True)
        top = member.split("/")[0]
        with tarfile.open(cache / filename, "w:gz") as output:
            output.add(self.root / "archive-source" / top, arcname=top)
        pin = {"name": self.name, "version": self.version, "immutable_url": "https://example.invalid/a",
               "archive_sha256": hashlib.sha256((cache / filename).read_bytes()).hexdigest()}
        (self.root / "dependencies/dependency-lock.json").write_text(json.dumps({"packages": [pin]}))

    def build(self):
        return subprocess.run(
            ["/bin/sh", str(self.root / "dependencies/scripts" / self.script)], capture_output=True, text=True,
            env={"PATH": f"{self.stubs}:/usr/bin:/bin", "TMPDIR": os.fspath(self.root)}, check=False)


class NginxHostBuildTest(HostBuild):
    script, name, version = "build-nginx-host.sh", "nginx", "1.0"

    def setUp(self):
        super().setUp()
        self.archive("nginx-1.0.tar.gz", "nginx-1.0/configure",
                     '#!/bin/sh\nfor a in "$@"; do case $a in --prefix=*) '
                     'printf %s "${a#--prefix=}" >prefix.txt ;; esac; done\n')
        binary = f"#!/bin/sh\\n[ ! -e {self.root}/broken ] || exit 127\\necho configured >&2\\n"
        self.stub("make", f"""[ "$1" = install ] || exit 0
echo built >>{self.root}/builds
p=$(cat prefix.txt); mkdir -p "$p/sbin"; printf '{binary}' >"$p/sbin/nginx"; chmod 755 "$p/sbin/nginx" """)
        self.stub("cc", "exit 0")
        self.stub("pkg-config", "exit 0")

    def build_count(self):
        return len((self.root / "builds").read_text().split())

    def builds(self):
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr)
        return self.build_count()

    def test_unchanged_build_is_reused_and_a_changed_script_rebuilds(self):
        self.assertEqual(self.builds(), 1)
        self.assertEqual(self.builds(), 1)
        with (self.root / "dependencies/scripts" / self.script).open("a") as script:
            script.write("# changed recipe\n")
        self.assertEqual(self.builds(), 2)

    def test_binary_that_no_longer_runs_is_rebuilt(self):
        self.assertEqual(self.builds(), 1)
        (self.root / "broken").touch()
        result = self.build()
        self.assertEqual(self.build_count(), 2, result.stderr)


class PjprojectHostBuildTest(HostBuild):
    script, name, version = "build-pjproject-host.sh", "pjproject", "git-abc"

    def setUp(self):
        super().setUp()
        self.archive("pjproject-abc.tar.gz", "pjproject-abc/pjlib/build/Makefile", "lib:\n")
        # Stop the script right after extraction.
        (self.root / "dependencies/scripts/prepare-pjproject-signaling.sh").write_text("exit 7\n")
        self.build_root = self.root / ".work/build/pjproject"

    def test_interrupted_extraction_is_not_reused(self):
        self.stub("tar", 'mkdir -p "$4/pjproject-abc/pjlib/build"; exit 1')
        self.assertNotEqual(self.build().returncode, 0)
        self.assertFalse((self.build_root / "pjproject-abc").exists())
        self.stub("tar", 'exec /usr/bin/tar "$@"')
        self.assertEqual(self.build().returncode, 7)
        self.assertTrue((self.build_root / "pjproject-abc/pjlib/build/Makefile").is_file())

    def test_objects_older_than_the_options_are_built_again(self):
        self.assertEqual(self.build().returncode, 7)
        source = self.build_root / "pjproject-abc"
        (source / "configure").write_text("#!/bin/sh\nexit 1\n")  # stops the script after the check
        (source / "configure").chmod(0o755)
        (self.root / "dependencies/scripts/prepare-pjproject-signaling.sh").write_text("exit 0\n")
        site = source / "pjlib/include/pj/config_site.h"
        code = source / "pjsip/src/pjsip/sip_transport_tcp.c"
        built = source / "pjsip/build/output/x/sip_transport_tcp.o"
        for path in (site, code, built):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        for options, objects, again in ((200, 100, True), (100, 200, False)):
            with self.subTest(again=again):
                os.utime(code, (50, 50))
                os.utime(site, (options, options))
                os.utime(built, (objects, objects))
                self.assertIn("configure failed", self.build().stderr)
                self.assertEqual(code.stat().st_mtime != 50, again)


class PjprojectPreparationTest(unittest.TestCase):
    """The preparation script with the digests and the patch of a toy Makefile."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.source = self.root / "pjproject"
        self.makefile = self.source / "pjlib/build/Makefile"
        self.site = self.source / "pjlib/include/pj/config_site.h"
        for path in (self.makefile, self.site):
            path.parent.mkdir(parents=True)
        self.makefile.write_text("old\n")
        scripts = self.root / "dependencies/scripts"
        scripts.mkdir(parents=True)
        (self.root / "dependencies/patches").mkdir()
        (self.root / "dependencies/patches/pjproject-signaling-only.patch").write_text(
            "--- a/pjlib/build/Makefile\n+++ b/pjlib/build/Makefile\n@@ -1 +1 @@\n-old\n+new\n")
        text = (SCRIPTS / "prepare-pjproject-signaling.sh").read_text()
        for name, content in (("original", b"old\n"), ("patched", b"new\n")):
            text, count = re.subn(f"^{name}_sha256=.*$",
                                  f"{name}_sha256={hashlib.sha256(content).hexdigest()}", text,
                                  flags=re.MULTILINE)
            self.assertEqual(count, 1)
        self.script = scripts / "prepare-pjproject-signaling.sh"
        self.script.write_text(text)

    def prepare(self):
        return subprocess.run(["/bin/sh", str(self.script), str(self.source)], check=False,
                              capture_output=True, text=True).returncode

    def test_library_is_built_without_listeners(self):
        self.assertEqual(self.prepare(), 0)
        self.assertEqual(self.makefile.read_text(), "new\n")
        options = self.site.read_text()
        for transport in ("TCP", "TLS"):
            self.assertIn(f"#define PJSIP_{transport}_TRANSPORT_DONT_CREATE_LISTENER 1\n", options)
        self.assertEqual(self.prepare(), 0)
        self.assertEqual(self.site.read_text(), options)

    def test_tree_prepared_earlier_gets_the_options(self):
        self.makefile.write_text("new\n")
        self.site.touch()
        self.assertEqual(self.prepare(), 0)
        self.assertIn("DONT_CREATE_LISTENER", self.site.read_text())

    def test_other_options_and_other_sources_are_refused(self):
        self.site.write_text("#define PJ_DEBUG 1\n")
        self.assertEqual(self.prepare(), 1)
        self.assertEqual(self.site.read_text(), "#define PJ_DEBUG 1\n")
        self.site.write_text("")
        self.makefile.write_text("something else\n")
        self.assertEqual(self.prepare(), 1)
        self.assertEqual(self.site.read_text(), "")


if __name__ == "__main__":
    unittest.main()
