"""The live campaign fails a call in which the daemon received no media."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tooling/live"))

import campaign_calls


def stub_api(audio: int, video: int, requests: list[str]):
    def api(_session, _certificate, method, _path, _body, **_authentication):
        requests.append(method)
        if method == "GET":
            return {"audio": {"packets": audio}, "video": {"packets": video}}, None
        return {"ok": True}, None
    return api


class CampaignReceivedMediaTests(unittest.TestCase):
    def calls(self, api):
        stubs = {"peer_process": Mock(), "request_call": Mock(), "api": api,
                 "finish_peer": Mock(return_value={
                     "dtmf_tones": [11], "bye_seen": True, "dialogs_completed": 1,
                     "withheld_final_invites": 1, "dialogs_started": 2})}

        def short_call():
            with patch.object(campaign_calls, "_peer_process", stubs["peer_process"]), \
                    patch.object(campaign_calls, "_request_call"), patch.object(campaign_calls, "_api", api), \
                    patch.object(campaign_calls, "_finish_peer", stubs["finish_peer"]):
                campaign_calls._short_call(None, None, "cookie", "csrf")

        return {
            "short": short_call,
            "local hangup": lambda: campaign_calls._local_hangup_media_call(None, None, "cookie", "csrf", **stubs),
            "withheld final": lambda: campaign_calls._withheld_final_reconnect(
                None, None, "cookie", "csrf", wait_for_established=Mock(), **stubs),
        }

    def test_call_requires_received_audio_and_video(self) -> None:
        with patch.object(campaign_calls, "_stop_peer"), patch.object(campaign_calls.time, "sleep"):
            for audio, video in ((0, 3), (5, 0), (5, 3)):
                for name in self.calls(None):
                    requests: list[str] = []
                    api = stub_api(audio, video, requests)
                    with self.subTest(name=name, audio=audio, video=video):
                        if audio and video:
                            self.calls(api)[name]()
                        else:
                            with self.assertRaisesRegex(campaign_calls.CampaignError, "received no"):
                                self.calls(api)[name]()
                        # Either way the device does not stay in the call.
                        self.assertEqual(requests[-1], "DELETE")

    def test_failed_status_request_still_ends_the_call(self) -> None:
        requests: list[str] = []

        def api(_session, _certificate, method, _path, _body, **_authentication):
            requests.append(method)
            if method == "GET":
                raise campaign_calls.CampaignError("status request failed")
            return {"ok": True}, None

        with patch.object(campaign_calls, "_stop_peer"), patch.object(campaign_calls.time, "sleep"):
            for name, call in self.calls(api).items():
                with self.subTest(name=name):
                    with self.assertRaisesRegex(campaign_calls.CampaignError, "status request failed"):
                        call()
                    self.assertEqual(requests[-2:], ["GET", "DELETE"])


if __name__ == "__main__":
    unittest.main()
