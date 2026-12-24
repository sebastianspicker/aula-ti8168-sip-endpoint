"""Calls between the endpoint with the real PJSIP driver and a scripted SIP peer.

Everything runs on 127.0.0.1. CTest passes the path of the call_driver program
in AULA_CALL_DRIVER. Messages are built by hand so that a test can also send
what a correct SIP library would not.
"""
from __future__ import annotations

import contextlib
import os
import queue
import re
import select
import shutil
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import NoReturn

DRIVER = os.environ.get("AULA_CALL_DRIVER", "")
MEETING = "123456789"
SDP = (
    "v=0\r\no=- 2 2 IN IP4 127.0.0.1\r\ns=p\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
    "m=video 45000 RTP/AVP 96\r\na=rtcp-mux\r\na=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 packetization-mode=1;profile-level-id=42e01f\r\na=sendrecv\r\n"
    "m=audio 45002 RTP/AVP 0 101\r\na=rtcp-mux\r\na=rtpmap:0 PCMU/8000\r\n"
    "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\na=sendrecv\r\n"
)
NO_VIDEO = SDP.replace("m=video 45000", "m=video 0")
CHALLENGE = 'Proxy-Authenticate: Digest realm="lab", nonce="{}", algorithm={}, qop="auth"'


class Message:
    def __init__(self, raw: bytes) -> None:
        head, _, self.body = raw.partition(b"\r\n\r\n")
        self.first, *lines = head.decode().split("\r\n")
        self.headers = [(name.strip().lower(), value.strip())
                        for name, _, value in (line.partition(":") for line in lines)]
        self.method = "" if self.first.startswith("SIP/2.0") else self.first.split()[0]
        self.code = int(self.first.split()[1]) if not self.method else 0
        self.sequence, self.sequence_method = self.get("CSeq").split()

    def all(self, name: str) -> list[str]:
        return [value for key, value in self.headers if key == name.lower()]

    def get(self, name: str) -> str:
        return next(iter(self.all(name)), "")

    def branch(self) -> str:
        found = re.search(r"branch=([^;]+)", self.get("Via"))
        return found.group(1) if found else ""


class Peer:
    """One SIP socket of the other side: UDP, TCP or TLS."""

    def __init__(self, kind: str, port: int = 0, context: ssl.SSLContext | None = None) -> None:
        self.kind, self.context = kind, context
        self.connection: socket.socket | None = None
        self.address: tuple[str, int] = ("", 0)
        self.buffer = b""
        self.socket = socket.socket(socket.AF_INET,
                                    socket.SOCK_DGRAM if kind == "udp" else socket.SOCK_STREAM)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.socket.bind(("127.0.0.1", port))
        self.port = self.socket.getsockname()[1]
        if kind != "udp":
            self.socket.listen(5)

    def close(self) -> None:
        self.drop()
        self.socket.close()

    def drop(self, reset: bool = False) -> None:
        """Close the connection the way a restarted server or a firewall does."""
        if self.connection is not None:
            if reset:
                self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            self.connection.close()
            self.connection = None
        self.buffer = b""

    def _whole_message(self) -> bytes | None:
        self.buffer = self.buffer.lstrip(b"\r\n")
        end = self.buffer.find(b"\r\n\r\n")
        if end < 0:
            return None
        length = re.search(rb"(?i)content-length\s*:\s*(\d+)", self.buffer[:end])
        total = end + 4 + (int(length.group(1)) if length else 0)
        if len(self.buffer) < total:
            return None
        raw, self.buffer = self.buffer[:total], self.buffer[total:]
        return raw

    def _readable(self, source: socket.socket, until: float) -> bool:
        if isinstance(source, ssl.SSLSocket) and source.pending():
            return True
        return bool(select.select([source], [], [], max(0.0, until - time.monotonic()))[0])

    def receive(self, timeout: float = 3.0) -> Message | None:
        until = time.monotonic() + timeout
        while True:
            if self.kind == "udp":
                if not self._readable(self.socket, until):
                    return None
                raw, self.address = self.socket.recvfrom(65535)
                if len(raw) > 10:
                    return Message(raw)
                continue
            if self.connection is None:
                if not self._readable(self.socket, until):
                    return None
                connection, self.address = self.socket.accept()
                try:
                    self.connection = (self.context.wrap_socket(connection, server_side=True)
                                       if self.context else connection)
                except OSError:
                    connection.close()
                continue
            raw = self._whole_message()
            if raw is not None:
                return Message(raw)
            if not self._readable(self.connection, until):
                return None
            try:
                data = self.connection.recv(65535)
            except OSError:
                data = b""
            if data:
                self.buffer += data
            else:
                self.drop()

    def expect(self, what: str | int, timeout: float = 5.0) -> Message:
        """The next message with this method or status; others are skipped."""
        until = time.monotonic() + timeout
        seen = []
        while (left := until - time.monotonic()) > 0:
            message = self.receive(left)
            if message is None:
                break
            if what in (message.method, message.code):
                return message
            seen.append(message.first)
        raise AssertionError(f"{self.kind}: no {what} within {timeout} s, only {seen}")

    def send(self, *messages: str) -> None:
        if self.kind == "udp":
            for message in messages:
                self.socket.sendto(message.encode(), self.address)
        else:
            assert self.connection is not None
            self.connection.sendall("".join(messages).encode())

    def contact(self) -> str:
        return f"Contact: <sip:peer@127.0.0.1:{self.port};transport={self.kind}>"

    def respond(self, request: Message, code: int, body: str = "", kind: str = "application/sdp",
                headers: tuple[str, ...] = (), contact: str = "") -> None:
        self.send(self.response(request, code, body, kind, headers, contact))

    def response(self, request: Message, code: int, body: str = "", kind: str = "application/sdp",
                 headers: tuple[str, ...] = (), contact: str = "") -> str:
        to = request.get("To")
        if code > 100 and "tag=" not in to:
            to += ";tag=peer"
        lines = [f"SIP/2.0 {code} Test", *(f"Via: {via}" for via in request.all("Via")),
                 f"From: {request.get('From')}", f"To: {to}",
                 f"Call-ID: {request.get('Call-ID')}", f"CSeq: {request.get('CSeq')}",
                 contact or self.contact(), *headers]
        return with_body(lines, body, kind)

    def request(self, invite: Message, method: str, sequence: int, body: str = "",
                kind: str = "application/sdp", branch: str = "") -> str:
        """A request of the peer within the call that invite has started."""
        target = re.search(r"<([^>]+)>", invite.get("Contact"))
        assert target is not None
        to = invite.get("To") + ("" if "tag=" in invite.get("To") else ";tag=peer")
        return with_body([
            f"{method} {target.group(1)} SIP/2.0",
            f"Via: SIP/2.0/{self.kind.upper()} 127.0.0.1:{self.port};branch=z9hG4bK{branch or method}{sequence}",
            "Max-Forwards: 70", f"From: {to}", f"To: {invite.get('From')}",
            f"Call-ID: {invite.get('Call-ID')}", f"CSeq: {sequence} {method}", self.contact(),
        ], body, kind)


def with_body(lines: list[str], body: str, kind: str) -> str:
    if body:
        lines = [*lines, f"Content-Type: {kind}"]
    return "\r\n".join([*lines, f"Content-Length: {len(body)}", "", body])


class Endpoint:
    """The call_driver process."""

    def __init__(self, config: Path, *options: str) -> None:
        self.process = subprocess.Popen(
            [DRIVER, str(config), *options], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, errors="replace")
        self.reports: queue.Queue[str] = queue.Queue()
        self.history: list[str] = []
        self.output: list[str] = []
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self) -> None:
        assert self.process.stdout is not None
        for line in self.process.stdout:
            if line.startswith("@ "):
                self.reports.put(line[2:].strip())
            else:
                self.output.append(line)

    def tell(self, command: str) -> None:
        assert self.process.stdin is not None
        self.process.stdin.write(command + "\n")
        self.process.stdin.flush()

    def wait(self, report: str, timeout: float = 5.0) -> str:
        """Wait for a report that starts with this text and return it."""
        until = time.monotonic() + timeout
        while (left := until - time.monotonic()) > 0:
            try:
                line = self.reports.get(timeout=left)
            except queue.Empty:
                break
            self.history.append(line)
            if line.startswith(report):
                return line
        raise AssertionError(f"no '{report}' within {timeout} s, only {self.history}\n"
                             + "".join(self.output[-20:]))

    def close(self) -> int:
        """End the program and return its exit code."""
        with contextlib.suppress(OSError, ValueError):
            self.tell("quit")
        try:
            self.process.wait(8)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.reader.join(2)
        for stream in (self.process.stdin, self.process.stdout):
            if stream is not None:
                with contextlib.suppress(OSError):
                    stream.close()
        return self.process.returncode


class CallCase(unittest.TestCase):
    directory: Path

    @classmethod
    def setUpClass(cls) -> None:
        if not DRIVER:
            raise unittest.SkipTest("AULA_CALL_DRIVER is not set")
        cls.temporary = tempfile.TemporaryDirectory(prefix="aula-calls-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.directory = Path(cls.temporary.name).resolve()
        for name, data in (("video.h264", b"\0\0\0\1\x67\x42\xe0\x1f\0\0\0\1\x68\xce\x38\x80\0\0\0\1\x65\x88"),
                           ("audio.pcm", bytes(3200)), ("password", b"pw123\n")):
            path = cls.directory / name
            path.write_bytes(data)
            path.chmod(0o600)

    def unavailable(self, reason: str) -> NoReturn:
        """A skipped test must not count as passed in CI."""
        if os.environ.get("CI"):
            self.fail(reason)
        self.skipTest(reason)

    def certificate(self, name: str) -> tuple[Path, ssl.SSLContext]:
        """A self-signed certificate for localhost and a server that uses it."""
        openssl = shutil.which("openssl")
        if openssl is None:
            self.unavailable("openssl is not installed")
        path, key = self.directory / f"{name}.pem", self.directory / f"{name}.key"
        if not path.exists():
            subprocess.run(
                [openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
                 "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
                 "-keyout", str(key), "-out", str(path)], check=True, capture_output=True)
            path.chmod(0o600)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(path, key)
        return path, context

    def peer(self, kind: str, port: int = 0, name: str = "peer") -> Peer:
        peer = Peer(kind, port, self.certificate(name)[1] if kind == "tls" else None)
        self.addCleanup(peer.close)
        return peer

    def endpoint(self, peer: Peer, *, password: bool = False, trusted: str = "peer",
                 limits: str = "", options: tuple[str, ...] = (), **settings: str) -> Endpoint:
        tls = peer.kind == "tls"
        values = {
            "profile": "private_lab",
            "uri": f"sip:room@{'localhost' if tls else '127.0.0.1'}:{peer.port}",
            "transport": peer.kind, "enable_tls": "true" if tls else "false",
            "tls_ca_file": str(self.certificate(trusted)[0]) if tls else "",
            "enable_public_network": "true",
            "auth_username": "alice" if password else "",
            "auth_secret_file": str(self.directory / "password") if password else "",
            **settings,
        }
        security = "required" if values["profile"] == "zoom_proxy" else "plain_compat"
        descriptor, name = tempfile.mkstemp(dir=self.directory, suffix=".conf")
        with os.fdopen(descriptor, "w") as config:
            config.write(
                "[runtime]\nlog_level = error\n[sip]\n"
                + "".join(f"{key} = {value}\n" for key, value in values.items())
                + f"[media]\nbackend = fixture\nvideo_source = {self.directory}/video.h264\n"
                f"audio_source = {self.directory}/audio.pcm\nsecurity = {security}\n[limits]\n{limits}")
        endpoint = Endpoint(Path(name), *options)
        self.addCleanup(self.ended_cleanly, endpoint)
        endpoint.wait("up")
        return endpoint

    def ended_cleanly(self, endpoint: Endpoint) -> None:
        self.assertEqual(endpoint.close(), 0, "".join(endpoint.output[-40:]))

    def each(self, *kinds: str) -> Iterator[Peer]:
        """One peer per transport. Errors name it, as subTest cannot span a generator."""
        for kind in kinds:
            yield self.peer(kind)

    def establish(self, peer: Peer, endpoint: Endpoint) -> Message:
        endpoint.tell("dial")
        invite = peer.expect("INVITE")
        peer.respond(invite, 200, SDP)
        peer.expect("ACK")
        endpoint.wait("state established")
        return invite

    def hang_up(self, peer: Peer, endpoint: Endpoint) -> Message:
        endpoint.tell("hangup")
        bye = peer.expect("BYE")
        peer.respond(bye, 200)
        endpoint.wait("state terminated")
        return bye


class Passwords(CallCase):
    def test_password_call_is_acknowledged(self) -> None:
        for peer in self.each("udp", "tcp", "tls"):
            endpoint = self.endpoint(peer, password=True)
            endpoint.tell("dial")
            peer.respond(peer.expect("INVITE"), 407, headers=(CHALLENGE.format("n1", "SHA-256"),))
            invite = peer.expect("INVITE")
            self.assertEqual(invite.sequence, "2")
            self.assertIn('username="alice"', invite.get("Proxy-Authorization"))
            peer.respond(invite, 180)
            endpoint.wait("state early")
            peer.respond(invite, 200, SDP)
            ack = peer.expect("ACK")
            self.assertEqual(ack.sequence, "2")
            self.assertEqual(ack.get("Proxy-Authorization"), invite.get("Proxy-Authorization"))
            endpoint.wait("state established")
            self.assertEqual(self.hang_up(peer, endpoint).sequence, "3")

    def test_password_call_can_be_cancelled(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer, password=True)
            endpoint.tell("dial")
            peer.respond(peer.expect("INVITE"), 407, headers=(CHALLENGE.format("n1", "SHA-256"),))
            invite = peer.expect("INVITE")
            peer.respond(invite, 180)
            endpoint.wait("state early")
            endpoint.tell("hangup")
            cancel = peer.expect("CANCEL")
            self.assertEqual((cancel.sequence, cancel.branch()), ("2", invite.branch()))
            peer.respond(cancel, 200)
            peer.respond(invite, 487)
            endpoint.wait("state terminated")

    def test_hang_up_can_need_the_password_too(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer, password=True)
            self.establish(peer, endpoint)
            endpoint.tell("hangup")
            peer.respond(peer.expect("BYE"), 407, headers=(CHALLENGE.format("n1", "SHA-256"),))
            bye = peer.expect("BYE")
            self.assertEqual(bye.sequence, "3")
            self.assertIn("Digest", bye.get("Proxy-Authorization"))
            peer.respond(bye, 200)
            endpoint.wait("state terminated")

    def test_challenge_right_after_the_peers_bye(self) -> None:
        for peer in self.each("udp", "tcp", "tls"):
            endpoint = self.endpoint(peer, password=True)
            invite = self.establish(peer, endpoint)
            endpoint.tell("hangup")
            bye = peer.expect("BYE")
            peer.send(peer.request(invite, "BYE", 11),
                      peer.response(bye, 407, headers=(CHALLENGE.format("n1", "SHA-256"),)))
            endpoint.wait("state terminated")

    def test_connection_lost_during_the_challenge_is_retried(self) -> None:
        for reset in (False, True):
            for peer in self.each("tcp", "tls"):
                endpoint = self.endpoint(peer, password=True)
                endpoint.tell("dial")
                peer.respond(peer.expect("INVITE"), 407, headers=(CHALLENGE.format("n1", "SHA-256"),))
                peer.drop(reset=reset)
                endpoint.wait("state backing_off")

    def test_realm_with_a_space(self) -> None:
        for realm, accepted in (("My PBX", True), ("a\\\\b", False), ("a\\\"b", False)):
            peer = self.peer("udp")
            endpoint = self.endpoint(peer, password=True)
            endpoint.tell("dial")
            challenge = CHALLENGE.format("n1", "SHA-256").replace("lab", realm)
            peer.respond(peer.expect("INVITE"), 407, headers=(challenge,))
            if accepted:
                invite = peer.expect("INVITE")
                self.assertIn(f'realm="{realm}"', invite.get("Proxy-Authorization"))
                peer.respond(invite, 200, SDP)
                endpoint.wait("state established")
            else:
                endpoint.wait("state terminal_failure")

    def test_refused_password_ends_the_call(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer, password=True)
            endpoint.tell("dial")
            for nonce in ("n1", "n2", "n3"):
                peer.respond(peer.expect("INVITE"), 407,
                             headers=(CHALLENGE.format(nonce, "SHA-256"),))
            endpoint.wait("state terminal_failure")

    def test_weak_challenge_ends_the_call(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer, password=True)
            endpoint.tell("dial")
            peer.respond(peer.expect("INVITE"), 407, headers=(CHALLENGE.format("n1", "MD5"),))
            endpoint.wait("state terminal_failure")


    def without_password(self, peer: Peer, configured: bool) -> Endpoint:
        """An endpoint without a password, or one whose password file has gone."""
        if not configured:
            return self.endpoint(peer)
        secret = self.directory / "vanishing"
        secret.write_bytes(b"pw123\n")
        secret.chmod(0o600)
        endpoint = self.endpoint(peer, password=True, auth_secret_file=str(secret))
        secret.unlink()
        return endpoint

    def test_challenge_without_a_password_ends_the_call(self) -> None:
        challenge = (CHALLENGE.format("n1", "SHA-256"),)
        for configured in (False, True):
            for peer in self.each("udp", "tcp", "tls"):
                endpoint = self.without_password(peer, configured)
                endpoint.tell("dial")
                peer.respond(peer.expect("INVITE"), 407, headers=challenge)
                endpoint.wait("state terminal_failure")
            for peer in self.each("udp", "tcp", "tls"):
                endpoint = self.without_password(peer, configured)
                self.establish(peer, endpoint)
                endpoint.tell("hangup")
                peer.respond(peer.expect("BYE"), 407, headers=challenge)
                endpoint.wait("state terminated")


class Refreshes(CallCase):
    TIMER = ("Session-Expires: 90;refresher=uac", "Require: timer",
             "Allow: INVITE, ACK, BYE, CANCEL, UPDATE")

    def refreshing(self, password_for_call: bool) -> tuple[Peer, Endpoint]:
        """Leaves the INVITE of the call in self.invite."""
        peer = self.peer("tcp")
        endpoint = self.endpoint(peer, password=True)
        endpoint.tell("dial")
        if password_for_call:
            peer.respond(peer.expect("INVITE"), 407, headers=(CHALLENGE.format("n1", "SHA-256"),))
        self.invite = peer.expect("INVITE")
        peer.respond(self.invite, 200, SDP, headers=self.TIMER)
        peer.expect("ACK")
        endpoint.wait("state established")
        return peer, endpoint

    def test_refresh_can_need_the_password_too(self) -> None:
        """PJSIP refreshes after 45 s at the earliest, so all cases share the wait."""
        accepted, refused, other_realm, crossing = (
            self.refreshing(True), self.refreshing(False), self.refreshing(True),
            self.refreshing(True))
        with self.subTest("accepted"):
            peer, endpoint = accepted
            peer.respond(peer.expect("UPDATE", 60), 407,
                         headers=(CHALLENGE.format("n2", "SHA-256"),))
            refresh = peer.expect("UPDATE")
            self.assertIn('nonce="n2"', refresh.get("Proxy-Authorization"))
            peer.respond(refresh, 200, headers=self.TIMER)
            endpoint.tell("hangup")
            peer.respond(peer.expect("BYE"), 407, headers=(CHALLENGE.format("n3", "SHA-256"),))
            bye = peer.expect("BYE")
            self.assertIn('nonce="n3"', bye.get("Proxy-Authorization"))
            peer.respond(bye, 200)
            endpoint.wait("state terminated")
        with self.subTest("refused"):
            peer, endpoint = refused
            for nonce in ("n1", "n2"):
                peer.respond(peer.expect("UPDATE", 20), 407,
                             headers=(CHALLENGE.format(nonce, "SHA-256"),))
            request = peer.receive(1)
            self.assertTrue(request is None or request.method == "BYE")
        with self.subTest("right after the peer's BYE"):
            peer, endpoint = crossing
            refresh = peer.expect("UPDATE", 20)
            peer.send(peer.request(self.invite, "BYE", 11),
                      peer.response(refresh, 407, headers=(CHALLENGE.format("n2", "SHA-256"),)))
            endpoint.wait("state terminated")
        with self.subTest("another realm"):
            peer, endpoint = other_realm
            challenge = CHALLENGE.format("n2", "SHA-256").replace('"lab"', '"other"')
            peer.respond(peer.expect("UPDATE", 20), 407, headers=(challenge,))
            request = peer.receive(1)
            self.assertTrue(request is None or request.method == "BYE")


class Endings(CallCase):
    def test_cancel_matches_its_invite(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            invite = peer.expect("INVITE")
            peer.respond(invite, 180)
            endpoint.wait("state early")
            endpoint.tell("hangup")
            cancel = peer.expect("CANCEL")
            self.assertEqual(cancel.first.split()[1], invite.first.split()[1])
            for header in ("From", "To", "Call-ID"):
                self.assertEqual(cancel.get(header), invite.get(header))
            self.assertEqual(cancel.branch(), invite.branch())
            peer.respond(cancel, 200)
            peer.respond(invite, 487)
            endpoint.wait("state terminated")

    def test_cancel_waits_for_the_first_answer(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            invite = peer.expect("INVITE")
            endpoint.tell("hangup")
            endpoint.wait("done hangup 0")
            early = peer.receive(0.3)
            self.assertTrue(early is None or early.method == "INVITE")
            peer.respond(invite, 180)
            peer.respond(peer.expect("CANCEL"), 200)
            peer.respond(invite, 487)
            endpoint.wait("state terminated")

    def test_answer_crossing_the_cancel(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            invite = peer.expect("INVITE")
            peer.respond(invite, 180)
            endpoint.wait("state early")
            endpoint.tell("hangup")
            peer.respond(peer.expect("CANCEL"), 200)
            peer.respond(invite, 200, SDP)
            peer.expect("ACK")
            peer.respond(peer.expect("BYE"), 200)
            endpoint.wait("state terminated")

    def test_hang_up_after_the_timeout_waits_for_a_late_answer(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer, transaction_timeout_ms="2000")
            endpoint.tell("dial")
            invite = peer.expect("INVITE")
            peer.respond(invite, 180)
            peer.respond(peer.expect("CANCEL"), 200)
            endpoint.wait("state failed")
            endpoint.tell("hangup")
            peer.respond(invite, 200, SDP)
            peer.expect("ACK")
            peer.respond(peer.expect("BYE"), 200)
            endpoint.wait("state terminated")

    def test_unusable_answer_gets_ack_and_bye(self) -> None:
        for body in (SDP.replace("H264/90000", "VP8/90000"), ""):
            for peer in self.each("udp", "tcp"):
                endpoint = self.endpoint(peer)
                endpoint.tell("dial")
                peer.respond(peer.expect("INVITE"), 200, body)
                peer.expect("ACK")
                peer.respond(peer.expect("BYE"), 200)
                endpoint.wait("state backing_off")

    def test_bye_right_after_another_request(self) -> None:
        others: tuple[Callable[[Peer, Message], str], ...] = (
            lambda peer, invite: peer.request(invite, "INFO", 10, "x", "text/plain"),
            lambda peer, invite: peer.request(
                invite, "INFO", 10,
                '<?xml version="1.0"?><media_control><vc_primitive><to_encoder><picture_fast_update/>'
                "</to_encoder></vc_primitive></media_control>", "application/media_control+xml"),
            lambda peer, invite: peer.request(invite, "OPTIONS", 10),
            lambda peer, invite: peer.request(invite, "INVITE", 10, SDP),
        )
        for other in others:
            for peer in self.each("udp", "tcp"):
                endpoint = self.endpoint(peer)
                invite = self.establish(peer, endpoint)
                peer.send(other(peer, invite), peer.request(invite, "BYE", 11))
                until = time.monotonic() + 3
                while (answer := peer.receive(until - time.monotonic())) is not None:
                    if answer.sequence_method == "BYE":
                        break
                self.assertIsNotNone(answer)
                assert answer is not None
                self.assertEqual(answer.code, 200)
                endpoint.wait("state terminated")

    def test_lost_connection_ends_the_call(self) -> None:
        for reset in (False, True):
            for peer in self.each("tcp", "tls"):
                endpoint = self.endpoint(peer)
                self.establish(peer, endpoint)
                peer.drop(reset=reset)
                endpoint.wait("state terminated", 1)
                # The next call opens its own connection.
                self.establish(peer, endpoint)
                self.hang_up(peer, endpoint)

    def test_cancel_goes_to_the_peer_whatever_the_ringing_names(self) -> None:
        for peer in self.each("udp", "tcp"):
            for contact in ("Contact: <sip:x@127.0.0.2:9>", "Contact: <sip:x@no-such-host.invalid>"):
                endpoint = self.endpoint(peer)
                endpoint.tell("dial")
                invite = peer.expect("INVITE")
                peer.respond(invite, 180, contact=contact)
                endpoint.wait("state early")
                endpoint.tell("hangup")
                peer.respond(peer.expect("CANCEL"), 200)
                peer.respond(invite, 487)
                endpoint.wait("state terminated")
                peer.drop()

    def test_hang_up_right_after_the_connection_is_reset(self) -> None:
        for early in (False, True):
            for pause in (0.0, 0.1):
                for peer in self.each("tcp", "tls"):
                    endpoint = self.endpoint(peer)
                    if early:
                        endpoint.tell("dial")
                        peer.respond(peer.expect("INVITE"), 180)
                        endpoint.wait("state early")
                    else:
                        self.establish(peer, endpoint)
                    peer.drop(reset=True)
                    time.sleep(pause)
                    endpoint.tell("hangup")
                    endpoint.wait("state terminated")

    def test_repeated_answer_right_after_the_peers_bye(self) -> None:
        for peer in self.each("udp", "tcp", "tls"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            invite = peer.expect("INVITE")
            answer = peer.response(invite, 200, SDP)
            peer.send(answer, peer.request(invite, "BYE", 11), answer)
            endpoint.wait("state terminated")

    def test_invite_after_the_end_leaves_nothing_behind(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        invite = self.establish(peer, endpoint)
        peer.send(peer.request(invite, "BYE", 11), peer.request(invite, "INVITE", 12, SDP))
        self.assertEqual(peer.expect(481).sequence_method, "INVITE")
        peer.send(peer.request(invite, "ACK", 12, branch="INVITE"))
        time.sleep(5.5)  # T4: an acknowledged refusal is kept this long.
        endpoint.tell("transactions")
        self.assertEqual(endpoint.wait("transactions"), "transactions 1")  # The BYE.


class Answers(CallCase):
    def test_repeated_answer_is_acknowledged_again(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        invite = self.establish(peer, endpoint)
        for _ in range(2):
            peer.respond(invite, 200, SDP)
            self.assertEqual(peer.expect("ACK", 1).sequence, "1")
        self.hang_up(peer, endpoint)

    def test_refusal_with_a_text_body(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            peer.respond(peer.expect("INVITE"), 486, "busy", "text/plain")
            endpoint.wait("state backing_off", 2)

    def test_multipart_answer(self) -> None:
        body = f"--b\r\nContent-Type: application/sdp\r\n\r\n{SDP}\r\n--b--\r\n"
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            peer.respond(peer.expect("INVITE"), 200, body, "multipart/mixed;boundary=b")
            peer.expect("ACK")
            endpoint.wait("state established")

    def test_retry_after_delays_the_next_call(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        endpoint.tell("dial")
        peer.respond(peer.expect("INVITE"), 503, headers=("Retry-After: 3",))
        started = time.monotonic()
        while (message := peer.receive(6)) is not None and message.method != "INVITE":
            pass
        self.assertIsNotNone(message)
        self.assertGreater(time.monotonic() - started, 2.5)

    def test_oversized_message_is_ignored(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer, limits="sip_message_bytes = 2048\n")
            endpoint.tell("dial")
            invite = peer.expect("INVITE")
            peer.respond(invite, 486, headers=(f"X-Fill: {'x' * 2048}",))
            peer.respond(invite, 200, SDP)
            endpoint.wait("state established")


class Requests(CallCase):
    def test_reinvite_is_answered_once(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            invite = self.establish(peer, endpoint)
            peer.send(peer.request(invite, "INVITE", 20, SDP))
            peer.expect(200)
            peer.send(peer.request(invite, "ACK", 20))
            # The first repetition would come after 0.5 s.
            self.assertIsNone(peer.receive(1.2))
            self.hang_up(peer, endpoint)

    def test_peer_turns_video_off_and_on_again(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            invite = self.establish(peer, endpoint)
            for sequence, body, video in ((20, NO_VIDEO, "m=video 0 RTP/AVP 96"),
                                          (21, SDP, "m=video 4")):
                peer.send(peer.request(invite, "INVITE", sequence, body))
                self.assertIn(video, peer.expect(200).body.decode())
                peer.send(peer.request(invite, "ACK", sequence))
                expected = "video inactive" if body is NO_VIDEO else "video active"
                for _ in range(50):  # Until the ACK has been handled.
                    endpoint.tell("video")
                    if endpoint.wait("video") == expected:
                        break
                    time.sleep(0.05)
                else:
                    self.fail(f"never reported: {expected}")
            self.hang_up(peer, endpoint)

    def test_reinvite_with_another_section(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        invite = self.establish(peer, endpoint)
        section = "m=application 45010 UDP/BFCP *\r\n"
        peer.send(peer.request(invite, "INVITE", 20, SDP + section))
        self.assertIn("m=application 0 UDP/BFCP *", peer.expect(200).body.decode())
        peer.send(peer.request(invite, "ACK", 20))
        self.hang_up(peer, endpoint)

    def test_refused_reinvite_does_not_block_the_next(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            invite = self.establish(peer, endpoint)
            for sequence, body in ((20, ""), (21, "no description"),
                                   (22, SDP.replace("H264/90000", "VP8/90000"))):
                peer.send(peer.request(invite, "INVITE", sequence, body))
                answer = peer.receive()
                assert answer is not None
                self.assertGreaterEqual(answer.code, 400)
                peer.send(peer.request(invite, "ACK", sequence, branch="INVITE"))
            peer.send(peer.request(invite, "INVITE", 23, SDP))
            peer.expect(200)
            peer.send(peer.request(invite, "ACK", 23))
            self.hang_up(peer, endpoint)

    def test_refused_requests_leave_nothing_behind(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        invite = self.establish(peer, endpoint)
        peer.send(peer.request(invite, "INVITE", 20, SDP))
        peer.expect(200)
        for sequence in range(21, 26):
            peer.send(peer.request(invite, "INVITE", sequence, SDP))
            answer = peer.receive()
            while answer is not None and answer.code == 200:  # The first answer again.
                answer = peer.receive()
            assert answer is not None
            self.assertIn(answer.code, (491, 500))
            # The ACK to a refusal belongs to the transaction of its INVITE.
            peer.send(peer.request(invite, "ACK", sequence, branch="INVITE"))
        peer.send(peer.request(invite, "ACK", 20))
        time.sleep(5.5)  # T4: an acknowledged refusal is kept this long.
        endpoint.tell("transactions")
        # PJSIP keeps the accepted one longer to recognise repetitions of it.
        self.assertIn(endpoint.wait("transactions"), ("transactions 0", "transactions 1"))

    def test_reinvite_before_our_call_is_answered(self) -> None:
        for peer in self.each("udp", "tcp", "tls"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            invite = peer.expect("INVITE")
            peer.send(peer.request(invite, "INVITE", 20, SDP))
            peer.expect(491)
            peer.respond(invite, 200, SDP)
            peer.expect("ACK")
            endpoint.wait("state established")
            peer.send(peer.request(invite, "CANCEL", 20, branch="INVITE"))
            self.hang_up(peer, endpoint)

    def test_many_requests_do_not_block_the_call(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        invite = self.establish(peer, endpoint)
        for sequence in range(20, 50):
            peer.send(peer.request(invite, "OPTIONS", sequence))
            self.assertEqual(peer.expect(200, 1).sequence, str(sequence))
        peer.send(peer.request(invite, "INVITE", 50, SDP))
        peer.expect(200, 1)
        peer.send(peer.request(invite, "ACK", 50))
        self.hang_up(peer, endpoint)

    def test_repetitions_are_answered_at_the_limit(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        invite = self.establish(peer, endpoint)
        for sequence in range(20, 120):
            peer.send(peer.request(invite, "OPTIONS", sequence))
            answer = peer.receive(0.3)
            if answer is None:
                break
        self.assertIsNone(answer)
        peer.send(peer.request(invite, "OPTIONS", 20))
        self.assertEqual(peer.expect(200, 1).sequence, "20")
        self.hang_up(peer, endpoint)

    def test_options_within_a_call(self) -> None:
        for peer in self.each("udp", "tcp"):
            endpoint = self.endpoint(peer)
            invite = self.establish(peer, endpoint)
            peer.send(peer.request(invite, "OPTIONS", 20))
            answer = peer.receive()
            self.assertIsNotNone(answer)
            assert answer is not None
            self.assertEqual((answer.code, answer.sequence_method), (200, "OPTIONS"))
            self.hang_up(peer, endpoint)

    def test_junk_is_not_logged(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer)
        self.establish(peer, endpoint)
        for index in range(100):
            peer.send(f"OPTIONS sip:room@127.0.0.1 SIP/2.0\r\nVia: SIP/2.0/UDP 127.0.0.1:{peer.port};"
                      f"branch=z9hG4bKj{index}\r\nFrom: <sip:intruder@x>;tag=1\r\nTo: <sip:room@x>\r\n"
                      f"Call-ID: j{index}\r\nCSeq: 1 OPTIONS\r\nContent-Length: 0\r\n\r\n")
        self.hang_up(peer, endpoint)
        endpoint.close()
        self.assertEqual("".join(endpoint.output), "")


class Connections(CallCase):
    def test_contact_names_our_own_address(self) -> None:
        for peer in self.each("udp", "tcp", "tls"):
            endpoint = self.endpoint(peer)
            invite = self.establish(peer, endpoint)
            self.assertEqual(invite.get("Contact"),
                             f"<sip:room@127.0.0.1:{peer.address[1]};transport={peer.kind}>")
            peer.send(peer.request(invite, "BYE", 11))
            endpoint.wait("state terminated")

    def test_nobody_can_connect_to_us(self) -> None:
        for peer in self.each("udp", "tcp", "tls"):
            endpoint = self.endpoint(peer)
            invite = self.establish(peer, endpoint)
            endpoint.tell("listeners")
            self.assertEqual(endpoint.wait("listeners"), "listeners 0")
            self.assertIn("127.0.0.1", invite.get("Contact"))
            self.hang_up(peer, endpoint)

    def test_contact_with_unknown_parameters(self) -> None:
        for peer in self.each("udp", "tcp", "tls"):
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            contact = f"Contact: <sip:peer@127.0.0.1:{peer.port};transport={peer.kind};ob;x-line=7>"
            peer.respond(peer.expect("INVITE"), 200, SDP, contact=contact)
            self.assertIn(";ob;x-line=7", peer.expect("ACK").first)
            endpoint.wait("state established")
            self.hang_up(peer, endpoint)

    def test_route_with_other_parameters(self) -> None:
        for extra, state in ((";ftag=1;x-any", "established"), (";ftag=1;maddr=127.0.0.2", "terminated")):
            for peer in self.each("udp", "tcp", "tls"):
                endpoint = self.endpoint(peer)
                endpoint.tell("dial")
                route = f"<sip:127.0.0.1:{peer.port};transport={peer.kind};lr{extra}>"
                peer.respond(peer.expect("INVITE"), 200, SDP, headers=(f"Record-Route: {route}",))
                endpoint.wait(f"state {state}")
                if state == "established":
                    self.assertEqual(peer.expect("ACK").get("Route"), route)
                    self.hang_up(peer, endpoint)

    def test_contact_that_leads_elsewhere_ends_the_call(self) -> None:
        for extra in (";maddr=127.0.0.2", ";ob;maddr=127.0.0.2"):
            peer = self.peer("udp")
            endpoint = self.endpoint(peer)
            endpoint.tell("dial")
            contact = f"Contact: <sip:peer@127.0.0.1:{peer.port}{extra}>"
            peer.respond(peer.expect("INVITE"), 200, SDP, contact=contact)
            endpoint.wait("state terminated")

    def test_silent_udp_peer_is_called_over_tcp(self) -> None:
        silent = self.peer("udp")
        peer = self.peer("tcp", silent.port)
        endpoint = self.endpoint(silent, transaction_timeout_ms="4000")
        endpoint.tell("dial")
        silent.expect("INVITE")
        invite = peer.expect("INVITE", 3)
        peer.respond(invite, 180)
        endpoint.wait("state early")
        endpoint.tell("hangup")
        cancel = peer.expect("CANCEL")
        self.assertEqual(cancel.branch(), invite.branch())
        peer.respond(cancel, 200)
        peer.respond(invite, 487)
        endpoint.wait("state terminated")

    def test_cancelled_call_does_not_move_to_tcp(self) -> None:
        silent = self.peer("udp")
        peer = self.peer("tcp", silent.port)
        endpoint = self.endpoint(silent, transaction_timeout_ms="2000", max_retransmissions="2")
        endpoint.tell("dial")
        silent.expect("INVITE")
        endpoint.tell("hangup")
        self.assertIsNone(peer.receive(3))
        endpoint.wait("state terminated")

    def test_unreachable_peer_does_not_end_the_service(self) -> None:
        peer = self.peer("udp")
        endpoint = self.endpoint(peer, transaction_timeout_ms="2000")
        endpoint.tell("dial")
        peer.expect("INVITE")
        # Nobody listens on the TCP port.
        endpoint.wait("state backing_off")
        self.assertIsNotNone(peer.expect("INVITE"))

    def test_call_after_a_silent_connection_opens_a_new_one(self) -> None:
        peer = self.peer("tcp")
        endpoint = self.endpoint(peer, transaction_timeout_ms="2000")
        endpoint.tell("dial")
        peer.expect("INVITE")
        first = peer.address
        endpoint.wait("state backing_off")
        self.assertIsNotNone(peer.expect("INVITE", 8))
        self.assertNotEqual(peer.address, first)

    def test_untrusted_certificate_is_final(self) -> None:
        peer = self.peer("tls")
        endpoint = self.endpoint(peer, trusted="other")
        endpoint.tell("dial")
        self.assertIsNone(peer.receive(1))
        endpoint.wait("state terminal_failure")
        self.assertTrue("error -9" in endpoint.history or endpoint.wait("error -9"))


class Registration(CallCase):
    def test_silent_proxy_connection_is_not_used_for_the_next_call(self) -> None:
        peer = self.peer("tls")
        endpoint = self.endpoint(peer, password=True, profile="zoom_proxy", transaction_timeout_ms="2000",
                                 registrar_uri=f"sip:room@localhost:{peer.port}", options=("plain-media",))
        request = peer.expect("REGISTER")
        self.assertEqual(request.get("Contact"),
                         f"<sip:room@127.0.0.1:{peer.address[1]};transport=tls>")
        peer.respond(request, 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")
        first = peer.address
        endpoint.tell("dial")
        peer.expect("INVITE")
        self.assertEqual(peer.address, first)
        endpoint.wait("state backing_off")
        # Nobody answered, so the registration and the next call use a new connection.
        peer.respond(peer.expect("REGISTER", 10), 200, headers=("Expires: 300",))
        self.assertNotEqual(peer.address, first)
        endpoint.wait("registration registered")
        peer.respond(peer.expect("INVITE", 10), 200, SDP)
        endpoint.wait("state established")

    def registering(self, peer: Peer, registrar: str = "") -> Endpoint:
        return self.endpoint(peer, password=True, profile="zoom_proxy",
                             registrar_uri=registrar or f"sip:room@localhost:{peer.port}")

    def test_registration_recovers(self) -> None:
        peer = self.peer("tls")
        endpoint = self.registering(peer)
        peer.respond(peer.expect("REGISTER"), 503)
        endpoint.wait("registration failed")
        request = peer.expect("REGISTER")
        peer.respond(request, 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")
        # The registrar restarts.
        peer.drop()
        endpoint.wait("registration registering")
        peer.respond(peer.expect("REGISTER"), 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")

    def test_realm_of_the_registrar(self) -> None:
        for realm, accepted in (("My PBX", True), ("a\\\\b", False), ("a\\\"b", False)):
            with self.subTest(realm=realm):
                peer = self.peer("tls")
                endpoint = self.registering(peer)
                challenge = CHALLENGE.format("n1", "SHA-256").replace("lab", realm)
                peer.respond(peer.expect("REGISTER"), 407, headers=(challenge,))
                if accepted:
                    request = peer.expect("REGISTER")
                    self.assertIn(f'realm="{realm}"', request.get("Proxy-Authorization"))
                    peer.respond(request, 200, headers=("Expires: 300",))
                    endpoint.wait("registration registered")
                else:
                    endpoint.wait("registration failed")

    def test_silent_registrar_connection_is_not_used_again(self) -> None:
        peer = self.peer("tls")
        endpoint = self.registering(peer)
        peer.respond(peer.expect("REGISTER"), 503)
        first = peer.address
        endpoint.wait("registration failed")
        peer.respond(peer.expect("REGISTER"), 200, headers=("Expires: 300",))
        self.assertNotEqual(peer.address, first)
        endpoint.wait("registration registered")

    def test_registration_ends_with_the_service(self) -> None:
        peer = self.peer("tls")
        endpoint = self.registering(peer)
        peer.respond(peer.expect("REGISTER"), 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")
        endpoint.tell("quit")
        peer.respond(peer.expect("REGISTER"), 407, headers=(CHALLENGE.format("n1", "SHA-256"),))
        request = peer.expect("REGISTER")
        self.assertIn('nonce="n1"', request.get("Proxy-Authorization"))
        peer.respond(request, 200)

    def test_registrar_is_not_there_yet(self) -> None:
        reserved = self.peer("tls")
        port = reserved.port
        reserved.close()
        endpoint = self.endpoint(reserved, password=True, profile="zoom_proxy",
                                 registrar_uri=f"sip:room@localhost:{port}")
        peer = self.peer("tls", port)
        peer.respond(peer.expect("REGISTER"), 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")

    def test_leaving_the_proxy_ends_the_registration(self) -> None:
        peer = self.peer("tls")
        endpoint = self.registering(peer)
        peer.respond(peer.expect("REGISTER"), 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")
        endpoint.tell("leave-proxy")
        request = peer.expect("REGISTER")
        self.assertIn("expires=0", request.get("Contact") + "expires=" + request.get("Expires"))
        peer.respond(request, 200)
        endpoint.wait("registration disabled")
        endpoint.tell("join-proxy")
        peer.respond(peer.expect("REGISTER"), 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")

    def test_registrar_port_defaults_to_5061(self) -> None:
        try:
            peer = self.peer("tls", 5061)
        except OSError:
            self.unavailable("port 5061 is in use")
        endpoint = self.registering(peer, "sip:room@localhost")
        peer.respond(peer.expect("REGISTER"), 200, headers=("Expires: 300",))
        endpoint.wait("registration registered")


if __name__ == "__main__":
    unittest.main()
