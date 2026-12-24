"""A simulated board: the real target scripts, every absolute path moved below a temp dir.

Mounts, identities, services and curl are stand-ins. `sync` can kill the
script at its n-th call, which leaves the files as a power cut would.
"""
import hashlib
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

from _fragments import TI8168

SHELL = shutil.which("dash") or "/bin/sh"
SERVICES = {"device": "aula-device-control", "sip": "aula-sipd",
            "gateway": "aula-gateway-fcgi", "web": "nginx"}
# The settings path that install.sh writes into a configuration stays as it is.
ABSOLUTE = re.compile(r"(?<![\w/.}*])(?<!file = )/(var|run|etc|proc|opt|tmp|usr/share/media|usr/lib/cbox"
                      r"|usr/bin/ffmpeg|usr/bin/curl)(?=[/\s\"';)#]|$)", re.MULTILINE)
REAL_PATH = re.compile(r"(?<![\w}*])/(var/(lib/cbox|run)|run/aula|etc/(passwd|group|shadow)|proc|opt)\b")
SYSTEM_PATH = "PATH=/usr/sbin:/usr/bin:/sbin:/bin"

STUBS = {
    "chown": "exit 0\n",
    # Root may empty a folder without write permission; the test user keeps the permission instead.
    "chmod": '[ "$1" != a-w ] || [ ! -d "$2" ] || exit 0\nexec /bin/chmod "$@"\n',
    "sync": """n=$(($(cat "$ROOT/syncs") + 1)); echo "$n" > "$ROOT/syncs"
[ "$n" != "${CRASH_AT:-0}" ] || kill -KILL "$PPID"
""",
    "id": """[ "${1:-}" != -u ] || { shift; [ "$#" -gt 0 ] || { echo 0; exit 0; }; }
awk -F: -v name="$1" '$1 == name { print $3; found = 1 } END { exit !found }' "$ROOT/etc/passwd"
""",
    # Everything belongs to root, except the one file whose owner the installer checks.
    "ls": """for last; do :; done
owner=0
case $last in */gateway.conf|*/.gateway.conf.bootstrap) owner=$(id -u aula-gateway) ;; esac
/bin/ls "$@" | awk -v owner="$owner" '{ $3 = owner; $4 = 0; print }'
""",
    "mount": """[ "$1 $2" = "-o bind" ] || exit 1
cp "$4" "$4.unbound"; ln -f "$3" "$4"
echo "1 0 0:1 /bound $4 rw" >> "$ROOT/proc/self/mountinfo"
""",
    "umount": """grep -v " $1 " "$ROOT/proc/self/mountinfo" > "$ROOT/mountinfo.new"
mv "$ROOT/mountinfo.new" "$ROOT/proc/self/mountinfo"; mv "$1.unbound" "$1"
""",
}

# Notices a missing file. The real verifier takes a second for each of its many runs.
QUICK_VERIFIER = """#!/bin/sh
sed 1d "$2/payload-manifest.tsv" | cut -f 1 | while read -r name; do [ -f "$2/$name" ] || exit 1; done
"""

INIT = """#!/bin/sh
PREFIX={root}/run/aula-state/current
echo "$1" >> {root}/service-calls
[ ! -e {root}/start-fails ] || [ "$1" != start ] || exit 1
for service in device sip gateway web; do
    pid={root}/var/run/aula-ti8168-sip-endpoint/$service.pid
    if [ "$1" = restart-crashed ]; then
        kill -0 "$(cat "$pid")" 2>/dev/null || cat {root}/pids/$service > "$pid"
    elif [ "$1" = start ]; then cat {root}/pids/$service > "$pid"; else rm -f "$pid"; fi
done
[ "$1" = stop ] || {root}/bin/select-release "$(readlink {root}/run/aula-state/current)"
"""

# Shared by all boards: macOS spends a tenth of a second on the first run of every new program.
STUB_FOLDER = tempfile.TemporaryDirectory(prefix="board-stubs.")
for stub, stub_body in STUBS.items():
    Path(STUB_FOLDER.name, stub).write_text(f"#!/bin/sh\n{stub_body}")
    Path(STUB_FOLDER.name, stub).chmod(0o755)
Path(STUB_FOLDER.name, "sh").symlink_to(SHELL)


class Board:
    def __init__(self, root, quick_verifier=False):
        self._locate(root)
        for name in ("var/lib/cbox/crontabs", "var/run/aula-ti8168-sip-endpoint", "run/aula-device",
                     "run/aula-sipd", "run/aula-console", "etc", "proc/self", "tmp", "bin", "pids",
                     "scripts", "usr/share/media", "usr/lib/cbox", "usr/bin"):
            (self.root / name).mkdir(parents=True)
        self.write("syncs", "0\n")
        self.write("service-calls", "")
        self.write("proc/mounts", "")
        self.write("proc/uptime", "1000.50 900.00\n")
        self.program("usr/share/media/wait_media_ready", "exit 0\n")
        self.program("usr/bin/ffmpeg", "exit 0\n")
        self.program("usr/bin/curl", "printf 401\n")
        self.write("usr/lib/cbox/libcbox_media.so.0", "")
        for name in ("aula-device/control.sock", "aula-sipd/control.sock", "aula-console/gateway.fcgi.sock"):
            self.write(f"run/{name}", "")
        self._root_ssh()
        for script in TI8168.glob("*.sh"):
            self.write(f"scripts/{script.name}", self.rewrite(script.read_text()), 0o755)
        if quick_verifier:
            self.write("scripts/verify-payload.sh", QUICK_VERIFIER, 0o755)
        # The bind mount of the running services, and where their /proc entries point.
        (self.root / "run/aula-state").symlink_to(self.base)
        self.program("bin/select-release", "".join(
            f'[ ! -e "$ROOT/pids/{service}" ] || ln -sfn "$ROOT/run/aula-state/$1/bin/{name}" '
            f'"$ROOT/proc/$(cat "$ROOT/pids/{service}")/exe"\n' for service, name in SERVICES.items()))

    def _locate(self, root):
        self.root = Path(root).resolve()
        self.base = self.root / "var/lib/cbox/aula-ti8168-sip-endpoint"
        self.journal = self.base / "live-owned-files"
        self.scripts = self.root / "scripts"
        self.path = f"{self.root}/bin:{STUB_FOLDER.name}:/usr/bin:/bin:/usr/sbin:/sbin"

    def copy(self, root):
        """The same state below another folder, which is much faster than installing it again."""
        twin = object.__new__(Board)
        twin._locate(root)
        old, new = str(self.root), str(twin.root)
        for folder, folders, files in os.walk(self.root):
            target = twin.root / Path(folder).relative_to(self.root)
            target.mkdir(parents=True, exist_ok=True)
            target.chmod(os.stat(folder).st_mode & 0o777)
            for source in (Path(folder, name) for name in folders + files):
                if source.is_symlink():
                    (target / source.name).symlink_to(os.readlink(source).replace(old, new))
                elif source.is_file():
                    twin.write(target / source.name, source.read_text().replace(old, new),
                               source.stat().st_mode & 0o777)
        if (twin.root / "etc/group.unbound").exists():
            # The bind mount: the overlay and the view are one file.
            os.replace(twin.root / "etc/group", twin.root / "etc/group.copied")
            os.link(twin.base / "live-identities/group", twin.root / "etc/group")
        return twin

    def write(self, name, text, mode=0o644):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.exists():
            path.chmod(0o644)  # It may be read-only.
        path.write_text(text)
        path.chmod(mode)
        return path

    def program(self, name, body):
        return self.write(name, f"#!/bin/sh\nROOT={self.root}\n{body}", 0o755)

    def rewrite(self, text):
        """Refuses to return a script in which a path of the real system is left."""
        text = ABSOLUTE.sub(lambda match: f"{self.root}/{match.group(1)}", text)
        text = text.replace('[ "$path" != / ]', f'[ "$path" != {self.root} ]')
        # No socket can be bound in every test environment, and /proc is not the real one.
        text = text.replace("[ -S ", "[ -e ").replace("\n    validate_internal_lock\n", "\n    :\n")
        left = [line for line in text.replace(str(self.root) + "/", "@").splitlines()
                if REAL_PATH.search(line) and "file = /" not in line]
        if left:
            raise AssertionError(f"script still names real paths: {left}")
        return text.replace(SYSTEM_PATH, f"PATH={self.path}")

    def _root_ssh(self):
        overlay = "var/lib/cbox/root-ssh-provision/account-overlays/op"
        mounted = "/root-ssh-provision/account-overlays/op"
        source, view = self.root / overlay / "passwd", self.root / "etc/passwd"
        passwd = "root:x:0:0::/root:/bin/sh\nop:x:1000:1000::/:/bin/sh\n"
        self.write(f"{overlay}/passwd", passwd)
        self.write(f"{overlay}/shadow", "")
        self.write(f"{overlay}/.ls200-root-shell-managed", "managed-by=open-ls200-root-shell.sh\naccount=op\n")
        self.write("etc/passwd", passwd)
        self.write("etc/group", "root:x:0:\nop:x:1000:\n")
        apply = self.write(f"{overlay}/apply.sh", f"#!/bin/sh\npasswd_source='{source}'\n"
                           f"shadow_source='{source.with_name('shadow')}'\n: {view} '{mounted}/passwd'\n"
                           f"cp \"$passwd_source\" {view}\n", 0o755)
        self.write("var/lib/cbox/crontabs/root", "# ls200-root-ssh-op managed cron-bind\n"
                   f"* * * * * {apply} >/dev/null 2>&1\n")
        self.write("proc/self/mountinfo", f"1 0 0:1 {mounted}/passwd {view} rw\n"
                   f"1 0 0:1 {mounted}/shadow {self.root}/etc/shadow rw\n")

    def payload(self, version):
        """A minimal payload that passes the real verifier."""
        if (self.root / f"payload-{version}").exists():
            return
        prefix = f"{self.root}/run/aula-state/current"
        files = {f"bin/{name}": f"{name} {version}\n" for name in SERVICES.values()}
        files.update({
            "bin/aula-atomic-replace": '#!/bin/sh\nexec python3 -c '
                                       '"import os, sys; os.rename(sys.argv[1], sys.argv[2])" "$1" "$2"\n',
            "bin/aula-service": f"{prefix}/bin/aula-sipd {prefix}/bin/nginx\n",
            "etc/init.d/S99aula": INIT.format(root=self.root),
            "etc/nginx/nginx.conf": f"root {prefix}/ui;\n{prefix}/bin/aula-gateway-fcgi\n",
            "etc/nginx/mime.types": "", "etc/nginx/fastcgi_params": "",
            "etc/aula-ti8168-sip-endpoint/aula-sipd.conf.example": "gateway_uid = 1\n",
            "etc/aula-ti8168-sip-endpoint/gateway.conf.example":
                '{\n  "expected_sipd_uid": 1001,\n  "preview_rtsp_port": 554\n}\n',
            "ui/zoom/index.html": "<html>\n"})
        rows = []
        for name, text in sorted(files.items()):
            mode = 0o555 if name.startswith("bin/") or name.endswith("S99aula") else 0o444
            self.write(f"payload-{version}/{name}", text, mode)
            rows.append(f"{name}\t{mode:04o}\t{hashlib.sha256(text.encode()).hexdigest()}\t{len(text)}\n")
        self.write(f"payload-{version}/payload-manifest.tsv",
                   "aula-ti8168-sip-endpoint-payload-v1\n" + "".join(rows), 0o444)

    def run(self, script, *arguments, crash_at=0, cwd=None):
        self.write("syncs", "0\n")
        return subprocess.run([SHELL, str(script), *arguments], capture_output=True, text=True, cwd=cwd,
                              env={"PATH": self.path, "ROOT": str(self.root), "CRASH_AT": str(crash_at)}, timeout=120, check=False)

    def reboot(self):
        """What a power cut also ends: processes, bind mounts and everything below /run."""
        for pid in (self.root / "var/run/aula-ti8168-sip-endpoint").glob("*.pid"):
            pid.unlink()
        lock = self.root / "var/run/aula-ti8168-sip-endpoint-operation.lock"
        if lock.exists():
            for entry in lock.iterdir():
                entry.unlink()
            lock.rmdir()
        mounts = self.root / "proc/self/mountinfo"
        view = self.root / "etc/group"
        mounts.write_text("".join(f"{line}\n" for line in mounts.read_text().splitlines() if f" {view} " not in line))
        if view.with_name("group.unbound").exists():
            view.with_name("group.unbound").replace(view)

    def syncs(self):
        return int((self.root / "syncs").read_text())

    def install(self, version, *arguments, crash_at=0):
        self.payload(version)
        folder = self.root / f"payload-{version}"
        digest = hashlib.sha256((folder / "payload-manifest.tsv").read_bytes()).hexdigest()
        return self.run(self.scripts / "install.sh", "--payload", str(folder), "--version", version,
                        "--manifest-sha256", digest, *arguments, crash_at=crash_at)

    def installed(self, version="1.0"):
        result = self.install(version)
        if result.returncode != 0:
            raise AssertionError(result.stderr)
        return self

    def start(self, *arguments, **options):
        return self.run(self.base / "live-start.sh", *arguments, **options)

    def remove(self, *arguments, **options):
        return self.run(self.base / "live-remove.sh", *arguments, **options)

    def rollback(self, *arguments, **options):
        return self.run(self.base / "live-rollback.sh", *arguments, **options)

    def rows(self):
        return self.journal.read_text().splitlines()

    def forget(self, *starts):
        """Drops journal rows, as if a run had ended before writing them."""
        self.journal.write_text("".join(f"{row}\n" for row in self.rows() if not row.startswith(starts)))

    def calls(self):
        return (self.root / "service-calls").read_text().split()


class Services:
    """Four real processes that stand in for the services of one board."""
    def __init__(self, board, releases=None):
        self.board, self.running = board, {}
        releases = releases or board.root / "run/aula-state"
        release = os.readlink(board.base / "current")
        users = dict(line.split(":")[0:3:2] for line in (board.root / "etc/passwd").read_text().splitlines())
        self.executables = {service: releases / release / "bin" / name for service, name in SERVICES.items()}
        self.uids = {service: users["root" if service == "device" else f"aula-{service}"] for service in SERVICES}
        for service in SERVICES:
            self.begin(service)

    def begin(self, service):
        """The process that the next start of this service will find."""
        process = subprocess.Popen(["/bin/sleep", "300"])
        self.running[service] = process
        entry = self.board.root / f"proc/{process.pid}"
        entry.mkdir()
        (entry / "exe").symlink_to(self.executables[service])
        uid = self.uids[service]
        (entry / "stat").write_text(f"{process.pid} (service) S 1\n")
        (entry / "status").write_text(f"Uid:\t{uid}\t{uid}\n")
        self.board.write(f"pids/{service}", f"{process.pid}\n")

    def end(self, service):
        process = self.running.pop(service)
        process.kill()
        process.wait()
        entry = self.board.root / f"proc/{process.pid}"
        entry.rename(entry.with_name(f"ended-{process.pid}"))

    def close(self):
        for service in list(self.running):
            self.end(service)
