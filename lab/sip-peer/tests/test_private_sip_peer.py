"""Loopback dialog, completion rules and parser checks for the private SIP/RTP peer."""
from __future__ import annotations

import socket
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from private_sip_peer import PeerEvidence, ProtocolRejected, SipRtpPeer
from run_private_sip_peer import complete

LOOPBACK = "127.0.0.1"
SSRC_VIDEO, SSRC_AUDIO = 0x11110001, 0x11110002
OFFER = ("v=0\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
         "m=video 40000 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
         "a=fmtp:96 packetization-mode=1;profile-level-id=42e01f\r\n"
         "m=audio 40002 RTP/AVP 0\r\n")


def rtp(payload_type: int, ssrc: int, payload: bytes = b"\x65\x88") -> bytes:
    return struct.pack("!BBHII", 0x80, payload_type, 1, 160, ssrc) + payload


def rtcp(ssrc: int) -> bytes:
    return struct.pack("!BBHI", 0x80, 200, 6, ssrc) + bytes(20)


class PeerWith:
    def __init__(self, evidence: PeerEvidence) -> None:
        self.evidence = evidence


class Caller:
    """A scripted Aula: one SIP socket and one socket per media stream."""

    def __init__(self, peer: SipRtpPeer) -> None:
        self.peer = peer
        self.sip, self.video, self.audio = (self._socket() for _ in range(3))
        self.to = "<sip:peer@127.0.0.1>"

    @staticmethod
    def _socket() -> socket.socket:
        descriptor = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        descriptor.bind((LOOPBACK, 0))
        descriptor.settimeout(2)
        return descriptor

    def close(self) -> None:
        for descriptor in (self.sip, self.video, self.audio):
            descriptor.close()

    def request(self, method: str, cseq: int, body: str = "") -> None:
        message = (f"{method} sip:peer@127.0.0.1 SIP/2.0\r\nVia: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-test\r\n"
                   f"From: <sip:aula@127.0.0.1>;tag=caller\r\nTo: {self.to}\r\nCall-ID: test-call\r\n"
                   f"CSeq: {cseq} {method}\r\nContent-Length: {len(body)}\r\n\r\n{body}")
        self.sip.sendto(message.encode("ascii"), (LOOPBACK, self.peer.port))

    def response(self) -> str:
        return self.sip.recv(65535).decode("ascii")

    def invite(self) -> str:
        self.request("INVITE", 1, OFFER)
        for code in ("100", "180"):
            assert self.response().startswith(f"SIP/2.0 {code} ")
        answer = self.response()
        assert answer.startswith("SIP/2.0 200 ")
        self.to += ";tag=aula-private-peer"
        return answer

    def ack(self) -> None:
        self.request("ACK", 1)
        self.peer.wait_for(lambda evidence: evidence.ack_seen, 2, "ACK")

    def send_video(self, packet: bytes) -> None:
        self.video.sendto(packet, (LOOPBACK, self.peer.video.getsockname()[1]))

    def send_audio(self, packet: bytes) -> None:
        self.audio.sendto(packet, (LOOPBACK, self.peer.audio.getsockname()[1]))

    def send_media(self) -> None:
        self.send_video(rtcp(SSRC_VIDEO))
        self.send_audio(rtcp(SSRC_AUDIO))
        self.send_video(rtp(96, SSRC_VIDEO))
        self.send_audio(rtp(0, SSRC_AUDIO))

    def bye(self) -> None:
        self.request("BYE", 2)
        assert self.response().startswith("SIP/2.0 200 ")
        self.peer.wait_for(lambda evidence: evidence.dialogs_completed == 1, 2, "BYE")


class LoopbackDialogTests(unittest.TestCase):
    def start(self, **options) -> tuple[SipRtpPeer, Caller]:
        peer = SipRtpPeer(0, bind_address=LOOPBACK, advertised_address=LOOPBACK,
                          authorized_source_address=LOOPBACK,
                          aula_media_port_min=1024, aula_media_port_max=65535, **options)
        self.addCleanup(peer.close)
        peer.__enter__()
        caller = Caller(peer)
        self.addCleanup(caller.close)
        return peer, caller

    def test_invite_ack_media_both_ways_and_bye(self) -> None:
        peer, caller = self.start()
        answer = caller.invite()
        self.assertIn(f"m=video {peer.video.getsockname()[1]} RTP/AVP 96", answer)
        caller.ack()
        caller.send_media()
        self.assertEqual([caller.video.recv(2048)[1] & 0x7F for _ in range(3)], [96] * 3)
        self.assertEqual([caller.audio.recv(2048)[1] & 0x7F for _ in range(5)], [0] * 5)
        caller.bye()
        peer.close()
        evidence = peer.evidence
        self.assertEqual((evidence.outbound_video_packets, evidence.outbound_audio_packets), (1, 1))
        self.assertEqual((evidence.outbound_video_rtcp_packets, evidence.outbound_audio_rtcp_packets), (1, 1))
        self.assertEqual((evidence.peer_video_packets_sent, evidence.peer_audio_packets_sent), (3, 5))
        self.assertTrue(complete(peer, True))

    def test_media_rejected_after_the_ack_makes_the_run_incomplete(self) -> None:
        peer, caller = self.start()
        caller.invite()
        caller.ack()
        caller.send_media()
        caller.send_video(rtp(96, SSRC_VIDEO + 1))
        peer.wait_for(lambda evidence: evidence.rejected_media_packets == 1, 2, "second SSRC")
        caller.bye()
        self.assertFalse(complete(peer, True))
        self.assertFalse(complete(peer, False))

    def test_media_outside_an_acknowledged_dialog_is_counted_separately(self) -> None:
        peer, caller = self.start()
        caller.invite()
        caller.send_video(rtp(96, SSRC_VIDEO))
        peer.wait_for(lambda evidence: evidence.unacked_media_packets == 1, 2, "early media")
        caller.ack()
        caller.send_media()
        for _ in range(5):  # The peer answers once it has read both streams.
            caller.audio.recv(2048)
        caller.bye()
        caller.send_audio(rtp(0, SSRC_AUDIO))
        peer.wait_for(lambda evidence: evidence.unacked_media_packets == 2, 2, "trailing media")
        self.assertEqual(peer.evidence.rejected_media_packets, 0)
        self.assertTrue(complete(peer, True))

    def test_signaling_only_dialog_has_no_media(self) -> None:
        peer, caller = self.start(signaling_only=True)
        self.assertIn("a=inactive", caller.invite())
        caller.ack()
        caller.bye()
        self.assertTrue(complete(peer, False, signaling_only=True))


def evidence_peer(**values) -> PeerWith:
    return PeerWith(PeerEvidence(invite_seen=True, ack_seen=True, **values))


MEDIA = dict.fromkeys(("outbound_video_packets", "outbound_audio_packets", "outbound_video_rtcp_packets",
                       "outbound_audio_rtcp_packets", "peer_video_packets_sent", "peer_audio_packets_sent"), 1)


class CompletionTests(unittest.TestCase):
    def test_dialog_needs_bye_or_the_answer_to_the_peer_bye(self) -> None:
        self.assertFalse(complete(evidence_peer(), False))
        self.assertTrue(complete(evidence_peer(bye_seen=True), False))
        self.assertFalse(complete(evidence_peer(bye_seen=True), False, peer_initiated_hangup=True))
        self.assertTrue(complete(evidence_peer(peer_bye_200_seen=1), False, peer_initiated_hangup=True))

    def test_bidirectional_needs_every_media_counter(self) -> None:
        self.assertTrue(complete(evidence_peer(bye_seen=True, **MEDIA), True))
        for name in MEDIA:
            with self.subTest(name=name):
                self.assertFalse(complete(evidence_peer(bye_seen=True, **{**MEDIA, name: 0}), True))

    def test_signaling_only_rejects_media(self) -> None:
        self.assertFalse(complete(evidence_peer(bye_seen=True, **MEDIA), False, signaling_only=True))

    def test_withheld_final_needs_a_cancelled_dialog_and_a_completed_one(self) -> None:
        values = {"bye_seen": True, "withheld_final_invites": 1, "withheld_final_cancels": 1,
                  "dialogs_started": 2, "dialogs_completed": 1}
        self.assertTrue(complete(evidence_peer(**values), False, withhold_first_invite_final=True))
        for name in values:
            with self.subTest(name=name):
                self.assertFalse(complete(evidence_peer(**{**values, name: 0}), False,
                                          withhold_first_invite_final=True))


class ParserTests(unittest.TestCase):
    def test_truncated_rtp_is_rejected(self) -> None:
        header = struct.pack("!BBHII", 0x80, 96, 1, 160, SSRC_VIDEO)
        self.assertEqual(SipRtpPeer._rtp_fields(header + b"x"), (96, 160, SSRC_VIDEO, b"x"))
        packets = {
            "header": header[:11],
            "empty payload": header,
            "CSRC list": bytes([0x81]) + header[1:],
            "extension": bytes([0x90]) + header[1:] + b"\0\0",
            "extension data": bytes([0x90]) + header[1:] + b"\0\0\0\x01",
            "padding": bytes([0xA0]) + header[1:] + b"\x09",
        }
        for label, packet in packets.items():
            with self.subTest(label=label), self.assertRaises(ProtocolRejected):
                SipRtpPeer._rtp_fields(packet)

    def test_truncated_rtcp_is_rejected(self) -> None:
        report = rtcp(SSRC_VIDEO)
        self.assertTrue(SipRtpPeer._valid_rtcp(report))
        self.assertTrue(SipRtpPeer._valid_rtcp(report + report))
        for packet in (b"", report[:3], report[:-1], report + report[:3], bytes([0x81]) + report[1:]):
            with self.subTest(packet=packet):
                self.assertFalse(SipRtpPeer._valid_rtcp(packet))

    def test_truncated_sip_and_sdp_are_rejected(self) -> None:
        peer = object.__new__(SipRtpPeer)
        message = (b"BYE sip:peer@127.0.0.1 SIP/2.0\r\nVia: v\r\nFrom: f\r\nTo: t\r\nCall-ID: c\r\n"
                   b"CSeq: 2 BYE\r\nContent-Length: 2\r\n\r\nok")
        self.assertEqual(peer._request(message)[0], "BYE")
        for length in (0, 10, message.index(b"\r\n\r\n"), len(message) - 1):
            with self.subTest(length=length), self.assertRaises(ProtocolRejected):
                peer._request(message[:length])
        self.assertEqual(SipRtpPeer._h264_profile_for(OFFER.encode()), "42e01f")
        with self.assertRaises(ProtocolRejected):
            SipRtpPeer._h264_profile_for(OFFER[:OFFER.index("a=fmtp")].encode())
        for value in ("<sip:a@b;tag=x", "<sip:a@b>;tag="):
            with self.subTest(value=value), self.assertRaises(ProtocolRejected):
                SipRtpPeer._dialog_tag(value)


if __name__ == "__main__":
    unittest.main()
