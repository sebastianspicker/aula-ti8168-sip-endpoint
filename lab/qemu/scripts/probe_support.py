"""QEMU qtest/QMP transport and process lifecycle helpers."""

from __future__ import annotations

import json
import socket
import subprocess
import tempfile
from collections.abc import Iterator, Sequence
from contextlib import contextmanager
from pathlib import Path
from typing import TextIO


def recv_line(stream: socket.socket) -> str:
    data = bytearray()
    while not data.endswith(b"\n"):
        available = stream.recv(min(4096, 65537 - len(data)), socket.MSG_PEEK)
        newline = available.find(b"\n")
        chunk = stream.recv(newline + 1 if newline >= 0 else len(available))
        if not chunk:
            raise RuntimeError("QEMU closed a control socket unexpectedly")
        data.extend(chunk)
        if len(data) > 65536:
            raise RuntimeError("QEMU control response exceeded 64 KiB")
    return data.decode("utf-8", "strict").strip()


def qmp_response(stream: socket.socket) -> dict[str, object]:
    for _ in range(64):
        response = json.loads(recv_line(stream))
        if not isinstance(response, dict):
            raise RuntimeError("QEMU QMP response is not an object")
        if "event" not in response:
            return response
    raise RuntimeError("QEMU QMP response exceeded 64 asynchronous events")


def send_json(stream: socket.socket, value: dict[str, object]) -> None:
    stream.sendall(json.dumps(value, separators=(",", ":")).encode() + b"\n")


def qtest_command(
    stream: socket.socket, command: str, expected: str = "OK"
) -> None:
    stream.sendall(command.encode() + b"\n")
    try:
        response = recv_line(stream)
    except OSError as exc:
        raise RuntimeError(f"qtest command {command!r}: {exc}") from exc
    if response != expected:
        raise RuntimeError(
            f"qtest command {command!r}: expected {expected!r}, got {response!r}"
        )


def qmp_hmp(qmp: socket.socket, command: str) -> str:
    send_json(
        qmp,
        {
            "execute": "human-monitor-command",
            "arguments": {"command-line": command},
        },
    )
    response = qmp_response(qmp)
    if not isinstance(response.get("return"), str):
        raise RuntimeError(f"HMP {command!r} did not return text: {response!r}")
    return response["return"]


def terminate_process(process: subprocess.Popen[str]) -> None:
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=2)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=2)


def qtest_arguments(
    qemu: Path, machine: str, qtest_fd: int, qmp_fd: int | None,
    *, nic: str = "none", accel: str = "qtest",
) -> list[str]:
    arguments = [
        str(qemu), "-machine", machine, "-accel", accel, "-display", "none",
        "-serial", "none", "-nic", nic,
        "-chardev", f"socket,fd={qtest_fd},id=qtest0", "-qtest", "chardev:qtest0",
    ]
    if qmp_fd is not None:
        arguments.extend(
            (
                "-chardev", f"socket,fd={qmp_fd},id=qmp0",
                "-mon", "chardev=qmp0,mode=control",
            )
        )
    return arguments


@contextmanager
def qemu_process(
    qemu: Path, machine: str, stderr_log: TextIO, *, qmp: bool,
    nic: str = "none", accel: str = "qtest", extra: Sequence[str] = (),
    pass_fds: Sequence[int] = (),
) -> Iterator[tuple[subprocess.Popen[str], socket.socket, socket.socket | None]]:
    """Start QEMU with its control channels on inherited socket pairs.

    Nothing is bound in the filesystem, so this also works where bind() on a
    Unix socket is refused.
    """
    pairs = [socket.socketpair() for _ in range(2 if qmp else 1)]
    try:
        child_fds = [child.fileno() for _, child in pairs]
        process = subprocess.Popen(
            qtest_arguments(
                qemu, machine, child_fds[0], child_fds[1] if qmp else None,
                nic=nic, accel=accel,
            ) + list(extra),
            pass_fds=(*child_fds, *pass_fds),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=stderr_log,
            text=True,
        )
        try:
            # Only QEMU may hold its ends, so that its exit reads as EOF here.
            for _, child in pairs:
                child.close()
            for stream, _ in pairs:
                stream.settimeout(5)
            monitor = None
            if qmp:
                monitor = pairs[1][0]
                json.loads(recv_line(monitor))
                send_json(monitor, {"execute": "qmp_capabilities"})
                if "return" not in qmp_response(monitor):
                    raise RuntimeError("QMP setup failed")
            yield process, pairs[0][0], monitor
        finally:
            terminate_process(process)
    finally:
        for stream, child in pairs:
            stream.close()
            child.close()


def check_exit(
    process: subprocess.Popen[str], label: str, stderr_log: TextIO | None = None
) -> None:
    process.wait(timeout=5)
    if process.returncode != 0:
        stderr = ""
        if stderr_log is not None:
            stderr_log.seek(0)
            stderr = stderr_log.read()
        raise RuntimeError(
            f"{label} exited {process.returncode}: {stderr.strip()}"
        )


@contextmanager
def qtest_pair(
    qemu: Path, machine: str, prefix: str, exit_label: str
) -> Iterator[tuple[socket.socket, socket.socket]]:
    with (
        tempfile.TemporaryFile(mode="w+", encoding="utf-8", prefix=prefix) as stderr_log,
        qemu_process(qemu, machine, stderr_log, qmp=True) as (process, qtest, qmp),
    ):
        assert qmp is not None
        yield qtest, qmp
        send_json(qmp, {"execute": "quit"})
        qmp_response(qmp)
        check_exit(process, exit_label, stderr_log)


@contextmanager
def qtest_only(
    qemu: Path, machine: str, prefix: str
) -> Iterator[socket.socket]:
    with (
        tempfile.TemporaryFile(mode="w+", encoding="utf-8", prefix=prefix) as stderr_log,
        qemu_process(qemu, machine, stderr_log, qmp=False) as (_, qtest, _),
    ):
        yield qtest
