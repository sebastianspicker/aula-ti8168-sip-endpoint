"""build-payload.py builds from the repository's own files and refuses bad input before it creates output."""
import importlib.util
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SOURCE = Path(__file__).resolve().parents[1] / "payload/build-payload.py"
REPO = SOURCE.parents[2]
NGINX = (REPO / "product/console/nginx/nginx.conf").read_text()
GATEWAY = json.loads((REPO / "product/console/gateway/config/aula-console.example.conf").read_text())


def load():
    spec = importlib.util.spec_from_file_location("build_payload_under_test", SOURCE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class BuildPayloadTest(unittest.TestCase):
    def build(self, nginx_text=NGINX, gateway_value=GATEWAY, ui_names=(), verify=False):
        module = load()
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp).resolve()
            work = tmp / ".work"
            work.mkdir()
            args = {}
            for name in ("sipd", "gateway", "device", "nginx", "atomic", "mime", "fcgi", "sipconf"):
                path = tmp / name
                path.write_text("x")
                path.chmod(0o755)
                args[name] = path
            ui = tmp / "ui"
            ui.mkdir()
            (ui / "index.html").write_text("x")
            for name in ui_names:
                (ui / name).write_text("x")
            if "link.js" in ui_names:
                (ui / "alias.js").symlink_to("link.js")
            nginx = tmp / "nginx.conf"
            nginx.write_text(nginx_text)
            gateway = tmp / "gateway.conf"
            gateway.write_text(json.dumps(gateway_value))
            output = work / "out"
            argv = ["build-payload.py", "--sipd", str(args["sipd"]), "--gateway", str(args["gateway"]),
                    "--device", str(args["device"]), "--nginx", str(args["nginx"]),
                    "--atomic-replace", str(args["atomic"]), "--ui-dist", str(ui),
                    "--nginx-config", str(nginx), "--mime-types", str(args["mime"]),
                    "--fastcgi-params", str(args["fcgi"]), "--sip-config", str(args["sipconf"]),
                    "--gateway-config", str(gateway), "--output", str(output)]
            with mock.patch.object(module, "WORK_ROOT", work), mock.patch.object(sys, "argv", argv):
                try:
                    module.main()
                    error = None
                except SystemExit as exit_error:
                    error = str(exit_error)
            if verify and error is None:
                self.verify(output, (work / "payload-manifest.sha256").read_text().strip())
            return error, output.exists(), (work / "payload-manifest.sha256").exists()

    def verify(self, output, digest):
        """The target's own verifier accepts the payload, and names a file that has changed."""
        text = (REPO / "deployment/targets/ti8168/verify-payload.sh").read_text()
        self.assertEqual(text.count("mktemp -d /tmp/"), 1)
        script = output.parent / "verify.sh"
        script.write_text(text.replace("mktemp -d /tmp/", f"mktemp -d {output.parent}/"))
        command = ["sh", str(script), "--payload", str(output), "--manifest-sha256", digest]
        result = subprocess.run(command, capture_output=True, text=True, timeout=60, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        service = (output / "bin/aula-service").read_text()
        self.assertIn("/run/aula-state/current/bin/aula-sipd", service)
        self.assertNotIn("/opt/", service)
        changed = output / "etc/nginx/mime.types"
        changed.chmod(0o644)
        changed.write_text("y")
        changed.chmod(0o444)
        result = subprocess.run(command, capture_output=True, text=True, timeout=60, check=False)
        self.assertEqual(result.returncode, 1)
        self.assertIn("payload file content changed: etc/nginx/mime.types", result.stderr)

    def test_repository_configs_build(self):
        self.assertEqual(self.build(verify=True), (None, True, True))

    def test_ui_names_the_target_refuses_leave_no_output(self):
        for name, message in (("a@b.js", "a name the target refuses"), ("link.js", "contains a symlink")):
            with self.subTest(name=name):
                error, output_exists, receipt_exists = self.build(ui_names=(name,))
                self.assertIn(message, error)
                self.assertFalse(output_exists or receipt_exists)

    def test_gateway_must_use_the_root_companion(self):
        for key, value in (("expected_device_uid", 1), ("development_device_provider", True)):
            with self.subTest(key=key):
                self.assertIn("root device companion", self.build(gateway_value={**GATEWAY, key: value})[0])

    def test_nginx_uses_no_directive_of_a_module_that_is_not_built(self):
        for name in ("nginx.conf", "nginx-qemu-dev.conf"):
            text = re.sub(r"#.*", "", (REPO / "product/console/nginx" / name).read_text())
            found = re.findall(r"(?:^|[;{}])\s*(if|set|rewrite|return|break|map|geo|proxy_pass|auth_basic)\b", text, re.M)
            self.assertEqual(found, [], name)

    def test_polled_routes_stay_out_of_the_access_log(self):
        api = (REPO / "product/console/web/src/api.ts").read_text()
        reads = set(re.findall(r"this\.request<[^(]*>\('(/[a-z/-]+)', \{ signal \}\)", api))
        once = {"/media", "/diagnostics/metrics"}
        self.assertIn("/status", reads)
        for route in reads - once:
            with self.subTest(route=route):
                self.assertIn(f"location = /zoom/api/v1{route} {{ access_log off;", NGINX)

    def test_missing_nginx_anchor_leaves_no_output(self):
        error, output_exists, receipt_exists = self.build("server { listen 8443 ssl; }\n", {})
        self.assertIn("required packaging anchor", error)
        self.assertFalse(output_exists)
        self.assertFalse(receipt_exists)

    def test_bad_gateway_schema_leaves_no_output(self):
        error, output_exists, _ = self.build(gateway_value={"unexpected": 1})
        self.assertIn("gateway config example has an unexpected schema", error)
        self.assertFalse(output_exists)


if __name__ == "__main__":
    unittest.main()
