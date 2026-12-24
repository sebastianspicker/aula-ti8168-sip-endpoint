/* Offers as peers send them in a re-INVITE, and answers to our own offer that
 * differ from it in harmless ways. */
#include "aula_sipd/sdp.h"
#include "sdp/negotiated_private.h"
#include "aula_test.h"

#include <stdint.h>

#define FMTP "packetization-mode=1;profile-level-id=42e01f"
#define HEADER \
  "v=0\r\no=- 1 1 IN IP4 192.168.1.10\r\ns=-\r\n" \
  "c=IN IP4 192.168.1.10\r\nt=0 0\r\n"
#define VIDEO_M "m=video 40000 RTP/AVP 96\r\n"
#define VIDEO_MAP "a=rtpmap:96 H264/90000\r\na=fmtp:96 " FMTP "\r\n"
#define VIDEO VIDEO_M VIDEO_MAP
#define AUDIO "m=audio 40002 RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\n"

static char rtp_authorized[2][16];
static size_t rtp_authorizations;
static uint16_t rtcp_authorized[2];
static size_t rtcp_authorizations;

static aula_status authorize(void *context, const char *address, uint16_t port,
                             int is_rtcp) {
  (void)context;
  if (is_rtcp == 0 && rtp_authorizations < 2U)
    (void)snprintf(rtp_authorized[rtp_authorizations++], sizeof(rtp_authorized[0]),
                   "%s", address);
  if (is_rtcp != 0 && rtcp_authorizations < 2U)
    rtcp_authorized[rtcp_authorizations++] = port;
  return AULA_STATUS_OK;
}

static aula_bytes text_bytes(const char *text) {
  return (aula_bytes){(const uint8_t *)text, strlen(text)};
}

static aula_sdp_answer_policy make_policy(void) {
  aula_sdp_answer_policy policy;
  (void)memset(&policy, 0, sizeof(policy));
  policy.local_address = "192.168.1.20";
  policy.video_ports = (aula_sdp_port_assignment){50000U, 50001U, 0};
  policy.audio_ports = (aula_sdp_port_assignment){50002U, 50003U, 0};
  policy.video_direction = AULA_SDP_SENDRECV;
  policy.audio_direction = AULA_SDP_SENDRECV;
  policy.allow_pcmu = 1;
  policy.allow_pcma = 1;
  policy.allow_telephone_event = 1;
  policy.allow_h264_packetization_mode_1 = 1;
  policy.remote_target_authorizer = authorize;
  return policy;
}

typedef struct exchange {
  aula_status status;
  aula_sdp_negotiated_session *negotiated;
  char answer[AULA_SIPD_MAX_SDP_BYTES + 1U];
} exchange;

static void answer_offer(const char *text, const aula_sdp_answer_policy *policy,
                         exchange *result) {
  aula_sdp_session *offer = NULL;
  aula_sdp_session *answer = NULL;
  aula_mutable_bytes output = {(uint8_t *)result->answer,
                               AULA_SIPD_MAX_SDP_BYTES, 0U};
  aula_sdp_negotiated_session_destroy(result->negotiated);
  result->negotiated = NULL;
  result->answer[0] = '\0';
  rtcp_authorizations = 0U;
  rtp_authorizations = 0U;
  result->status = aula_sdp_parse_offer(text_bytes(text), &offer);
  if (result->status == AULA_STATUS_OK)
    result->status = aula_sdp_answer_remote_offer(offer, policy, &answer,
                                                  &result->negotiated);
  if (result->status == AULA_STATUS_OK) {
    AULA_CHECK_STATUS(aula_sdp_serialize(answer, &output), AULA_STATUS_OK);
    result->answer[output.length] = '\0';
  }
  aula_sdp_session_destroy(answer);
  aula_sdp_session_destroy(offer);
}

static const aula_sdp_codec video_codecs[] = {
    {AULA_SDP_CODEC_H264, 96U, 90000U, 1U, FMTP}};
static const aula_sdp_codec audio_codecs[] = {
    {AULA_SDP_CODEC_PCMU, 0U, 8000U, 1U, NULL},
    {AULA_SDP_CODEC_TELEPHONE_EVENT, 101U, 8000U, 1U, "0-16"}};

static aula_status negotiate_answer(const char *text,
                                    aula_sdp_negotiated_session **negotiated) {
  aula_sdp_local_capabilities local;
  aula_sdp_session *offer = NULL;
  aula_status status;
  (void)memset(&local, 0, sizeof(local));
  local.local_address = "192.168.1.20";
  local.remote_target_authorizer = authorize;
  local.video = (aula_sdp_media_capabilities){{50000U, 50001U, 0},
      AULA_SDP_SENDRECV, video_codecs, 1U};
  local.audio = (aula_sdp_media_capabilities){{50002U, 50003U, 0},
      AULA_SDP_SENDRECV, audio_codecs, 2U};
  AULA_CHECK_STATUS(aula_sdp_create_initial_offer(&local, &offer),
                    AULA_STATUS_OK);
  status = aula_sdp_negotiate_remote_answer(offer, text_bytes(text),
                                            negotiated);
  aula_sdp_session_destroy(offer);
  return status;
}

static void test_answer_event_subset_keeps_dtmf(void) {
  static const char *const tails[] = {"a=fmtp:101 0-15\r\n",
                                      "a=fmtp:101 0-11\r\n", ""};
  size_t index;
  for (index = 0U; index < 3U; ++index) {
    aula_sdp_negotiated_session *negotiated = NULL;
    const aula_sdp_negotiated_media *audio;
    char text[1024];
    (void)snprintf(text, sizeof(text), "%s%s"
        "m=audio 40002 RTP/AVP 0 101\r\na=rtpmap:0 PCMU/8000\r\n"
        "a=rtpmap:101 telephone-event/8000\r\n%s", HEADER, VIDEO, tails[index]);
    AULA_CHECK_STATUS(negotiate_answer(text, &negotiated), AULA_STATUS_OK);
    audio = aula_sdp_negotiated_get_audio(negotiated);
    AULA_CHECK(audio != NULL && audio->codec_count == 2U &&
               audio->codecs[1].kind == AULA_SDP_CODEC_TELEPHONE_EVENT);
    aula_sdp_negotiated_session_destroy(negotiated);
  }
}

static void test_answer_keeps_supported_feedback(void) {
  static exchange result;
  aula_sdp_answer_policy policy = make_policy();
  answer_offer(HEADER VIDEO
      "a=rtcp-fb:96 nack\r\na=rtcp-fb:96 nack pli\r\n"
      "a=rtcp-fb:96 ccm fir\r\na=rtcp-fb:96 ccm tmmbr\r\n" AUDIO,
      &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  AULA_CHECK(aula_sdp_negotiated_video_feedback(result.negotiated) ==
             (AULA_SDP_FEEDBACK_NACK | AULA_SDP_FEEDBACK_PLI |
              AULA_SDP_FEEDBACK_FIR));
  AULA_CHECK(strstr(result.answer, "a=rtcp-fb:96 nack\r\n") != NULL);
  AULA_CHECK(strstr(result.answer, "a=rtcp-fb:96 nack pli\r\n") != NULL);
  AULA_CHECK(strstr(result.answer, "a=rtcp-fb:96 ccm fir\r\n") != NULL);
  AULA_CHECK(strstr(result.answer, "tmmbr") == NULL);
  answer_offer(HEADER VIDEO "a=rtcp-fb:* nack pli\r\n" AUDIO, &policy,
               &result);
  AULA_CHECK(aula_sdp_negotiated_video_feedback(result.negotiated) ==
             AULA_SDP_FEEDBACK_PLI);
  AULA_CHECK(strstr(result.answer, "a=rtcp-fb:96 nack pli\r\n") != NULL);
  answer_offer(HEADER VIDEO AUDIO, &policy, &result);
  AULA_CHECK(aula_sdp_negotiated_video_feedback(result.negotiated) == 0U);
  AULA_CHECK(strstr(result.answer, "rtcp-fb") == NULL);
  aula_sdp_negotiated_session_destroy(result.negotiated);
}

static void test_rtcp_mux_and_rtcp_in_either_order(void) {
  static const char *const offers[] = {
      HEADER VIDEO "a=rtcp-mux\r\na=rtcp:40001\r\n" AUDIO,
      HEADER VIDEO "a=rtcp:40001\r\na=rtcp-mux\r\n" AUDIO};
  size_t index;
  for (index = 0U; index < 2U; ++index) {
    aula_sdp_session *offer = NULL;
    const aula_sdp_media *video;
    AULA_CHECK_STATUS(aula_sdp_parse_offer(text_bytes(offers[index]), &offer),
                      AULA_STATUS_OK);
    video = aula_sdp_get_video(offer);
    AULA_CHECK(video != NULL && video->rtcp_mux == 1 &&
               video->rtcp_port == 40000U);
    aula_sdp_session_destroy(offer);
  }
}

static void expect_rtcp_target(const char *video_attributes, int local_mux,
                               uint16_t port, int mux) {
  static exchange result;
  aula_sdp_answer_policy policy = make_policy();
  const aula_sdp_negotiated_media *video;
  char text[1024];
  if (local_mux != 0)
    policy.video_ports = (aula_sdp_port_assignment){50000U, 50000U, 1};
  (void)snprintf(text, sizeof(text), "%s%s%s%s", HEADER, VIDEO,
                 video_attributes, AUDIO);
  answer_offer(text, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  video = aula_sdp_negotiated_get_video(result.negotiated);
  AULA_CHECK(video != NULL && video->remote_rtcp_port == port &&
             video->remote_rtcp_mux == mux);
  /* The port that will be used is the one that gets authorized. */
  AULA_CHECK(rtcp_authorizations == 2U && rtcp_authorized[0] == port);
  aula_sdp_negotiated_session_destroy(result.negotiated);
  result.negotiated = NULL;
}

static void test_declined_mux_uses_the_rtcp_port(void) {
  expect_rtcp_target("a=rtcp-mux\r\n", 0, 40001U, 0);
  expect_rtcp_target("a=rtcp-mux\r\na=rtcp:40007\r\n", 0, 40007U, 0);
  expect_rtcp_target("a=rtcp:40007\r\na=rtcp-mux\r\n", 0, 40007U, 0);
  expect_rtcp_target("a=rtcp-mux\r\n", 1, 40000U, 1);
  expect_rtcp_target("", 0, 40001U, 0);
}

static void expect_video_payload(const char *video, const char *line,
                                 uint8_t payload) {
  static exchange result;
  aula_sdp_answer_policy policy = make_policy();
  const aula_sdp_negotiated_media *negotiated;
  char text[2048];
  (void)snprintf(text, sizeof(text), "%s%s%s", HEADER, video, AUDIO);
  answer_offer(text, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  AULA_CHECK(strstr(result.answer, line) != NULL);
  negotiated = aula_sdp_negotiated_get_video(result.negotiated);
  AULA_CHECK(negotiated != NULL && negotiated->codec_count == 1U &&
             negotiated->codecs[0].payload_type == payload);
  aula_sdp_negotiated_session_destroy(result.negotiated);
  result.negotiated = NULL;
}

static void test_offer_with_several_h264_formats(void) {
  static exchange result;
  aula_sdp_answer_policy policy = make_policy();
  expect_video_payload("m=video 40000 RTP/AVP 96 97\r\n" VIDEO_MAP
      "a=rtpmap:97 H264/90000\r\na=fmtp:97 profile-level-id=42e01f\r\n",
      "m=video 50000 RTP/AVP 96\r\n", 96U);
  /* Mode 0 first, then a profile we do not know, then five formats in all. */
  expect_video_payload("m=video 40000 RTP/AVP 97 98 99 96 100\r\n"
      "a=rtpmap:97 H264/90000\r\n"
      "a=fmtp:97 packetization-mode=0;profile-level-id=42e01f\r\n"
      "a=rtpmap:98 H264/90000\r\n"
      "a=fmtp:98 packetization-mode=1;profile-level-id=000000\r\n"
      "a=rtpmap:99 H264/90000\r\n" VIDEO_MAP
      "a=rtpmap:100 H264/90000\r\na=fmtp:100 " FMTP "\r\n",
      "m=video 50000 RTP/AVP 96\r\n", 96U);
  /* More formats than are kept, with the parameters ahead of the maps. */
  expect_video_payload("m=video 40000 RTP/AVP 96 97 98 99 100 101 102 103 104\r\n"
      "a=fmtp:96 " FMTP "\r\na=fmtp:97 " FMTP "\r\na=fmtp:98 " FMTP "\r\n"
      "a=fmtp:99 " FMTP "\r\na=fmtp:100 " FMTP "\r\na=fmtp:101 " FMTP "\r\n"
      "a=fmtp:102 " FMTP "\r\na=fmtp:103 " FMTP "\r\na=fmtp:104 " FMTP "\r\n"
      "a=rtpmap:104 H264/90000\r\na=rtpmap:103 H264/90000\r\n"
      "a=rtpmap:102 H264/90000\r\na=rtpmap:101 H264/90000\r\n"
      "a=rtpmap:100 H264/90000\r\na=rtpmap:99 H264/90000\r\n"
      "a=rtpmap:98 H264/90000\r\na=rtpmap:97 H264/90000\r\n"
      "a=rtpmap:96 H264/90000\r\n",
      "m=video 50000 RTP/AVP 104\r\n", 104U);
  answer_offer(HEADER "m=video 40000 RTP/AVP 97 98\r\n"
      "a=rtpmap:97 H264/90000\r\n"
      "a=fmtp:97 packetization-mode=0;profile-level-id=42e01f\r\n"
      "a=rtpmap:98 H264/90000\r\n"
      "a=fmtp:98 packetization-mode=1;profile-level-id=000000\r\n" AUDIO,
      &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_UNSUPPORTED);
}

static void test_answer_to_our_offer_stays_strict(void) {
  aula_sdp_negotiated_session *negotiated = NULL;
  AULA_CHECK_STATUS(negotiate_answer(HEADER VIDEO_M
      "a=rtpmap:96 H264/90000\r\n"
      "a=fmtp:96 packetization-mode=0;profile-level-id=42e01f\r\n" AUDIO,
      &negotiated), AULA_STATUS_UNSUPPORTED);
  AULA_CHECK_STATUS(negotiate_answer(HEADER
      "m=video 40000 RTP/AVP 96 97 98 99\r\n" VIDEO_MAP
      "a=rtpmap:97 H264/90000\r\na=rtpmap:98 H264/90000\r\n"
      "a=rtpmap:99 H264/90000\r\n" AUDIO, &negotiated),
      AULA_STATUS_LIMIT_EXCEEDED);
  AULA_CHECK_STATUS(negotiate_answer(HEADER VIDEO AUDIO
      "m=application 40004 UDP/BFCP *\r\n", &negotiated),
      AULA_STATUS_UNSUPPORTED);
  AULA_CHECK(negotiated == NULL);
}

static void test_answer_describes_our_video(void) {
  static exchange result;
  aula_sdp_answer_policy policy = make_policy();
  static const char offer[] = HEADER VIDEO_M "a=rtpmap:96 H264/90000\r\n"
      "a=fmtp:96 " FMTP ";max-fs=8160;sprop-parameter-sets=UEVFUg==,UFBT\r\n"
      AUDIO;
  policy.video_format_parameters = "packetization-mode=1;"
      "profile-level-id=42c01f;sprop-parameter-sets=T1VSUw==,UFBT";
  answer_offer(offer, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  AULA_CHECK(strstr(result.answer, "UEVFUg==") == NULL);
  AULA_CHECK(strstr(result.answer, "max-fs") == NULL);
  AULA_CHECK(strstr(result.answer, "a=fmtp:96 packetization-mode=1;"
      "profile-level-id=42c01f;sprop-parameter-sets=T1VSUw==,UFBT\r\n") != NULL);
  if (result.status == AULA_STATUS_OK)
    AULA_CHECK(strcmp(aula_sdp_negotiated_get_video(
        result.negotiated)->h264.profile_level_id, "42c01f") == 0);
  /* A level our stream does not fit. */
  policy.video_format_parameters =
      "packetization-mode=1;profile-level-id=42c028";
  answer_offer(offer, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_UNSUPPORTED);
  /* Without our parameters nothing of the peer's text is repeated. */
  policy.video_format_parameters = NULL;
  answer_offer(offer, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  AULA_CHECK(strstr(result.answer, "a=fmtp:96 " FMTP "\r\n") != NULL);
  aula_sdp_negotiated_session_destroy(result.negotiated);
}

/* The m= lines of an answer, each up to its end, in order. */
static void media_lines(const char *answer, char *out, size_t capacity) {
  const char *cursor = answer;
  size_t used = 0U;
  out[0] = '\0';
  while ((cursor = strstr(cursor, "m=")) != NULL) {
    size_t length = strcspn(cursor, "\r");
    if (used + length + 2U > capacity) return;
    (void)memcpy(out + used, cursor, length);
    used += length;
    out[used++] = '|';
    out[used] = '\0';
    cursor += length;
  }
}

static void test_other_sections_are_refused_in_place(void) {
  static exchange result;
  aula_sdp_answer_policy policy = make_policy();
  char lines[512];
  answer_offer(HEADER
      "m=application 0 UDP/BFCP *\r\na=sendonly\r\na=rtpmap:0 X/1\r\n"
      "c=IN IP4 192.0.2.9\r\n"
      AUDIO VIDEO
      "m=video 40004 RTP/AVP 97 98\r\na=rtpmap:97 VP8/90000\r\n"
      "m=audio 40006 RTP/AVP 8\r\n", &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  media_lines(result.answer, lines, sizeof(lines));
  AULA_CHECK(strcmp(lines, "m=application 0 UDP/BFCP *|"
      "m=audio 50002 RTP/AVP 0|m=video 50000 RTP/AVP 96|"
      "m=video 0 RTP/AVP 97|m=audio 0 RTP/AVP 8|") == 0);
  AULA_CHECK(strstr(result.answer, "a=sendonly") == NULL);
  AULA_CHECK(strstr(result.answer, "a=recvonly") == NULL);
#define OTHER "m=text 40008 RTP/AVP 99\r\n"
  answer_offer(HEADER VIDEO AUDIO OTHER OTHER OTHER OTHER OTHER OTHER, &policy,
               &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  answer_offer(HEADER VIDEO AUDIO OTHER OTHER OTHER OTHER OTHER OTHER OTHER,
               &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_LIMIT_EXCEEDED);
  /* A refused section does not stand in for a missing one. */
  answer_offer(HEADER VIDEO OTHER, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_INVALID_DATA);
  aula_sdp_negotiated_session_destroy(result.negotiated);
}

static void test_peer_turns_video_off(void) {
  aula_sdp_answer_policy policy = make_policy();
  exchange result = {AULA_STATUS_OK, NULL, ""};
  const aula_sdp_negotiated_media *media;
  char lines[256];
  answer_offer(HEADER "m=video 0 RTP/AVP 96\r\n" VIDEO_MAP AUDIO, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  media_lines(result.answer, lines, sizeof(lines));
  AULA_CHECK(strcmp(lines, "m=video 0 RTP/AVP 96|m=audio 50002 RTP/AVP 0|") == 0);
  AULA_CHECK(aula_sdp_negotiated_video_is_off(result.negotiated));
  media = aula_sdp_negotiated_get_video(result.negotiated);
  AULA_CHECK(media != NULL && media->local_direction == AULA_SDP_INACTIVE &&
             media->remote_rtp_port == 0U);
  /* Only the audio target was asked about. */
  AULA_CHECK(rtp_authorizations == 1U && rtcp_authorizations == 1U);
  /* A second video section is the one to use. */
  answer_offer(HEADER "m=video 0 RTP/AVP 97\r\n" VIDEO AUDIO, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  media_lines(result.answer, lines, sizeof(lines));
  AULA_CHECK(strcmp(lines, "m=video 0 RTP/AVP 97|m=video 50000 RTP/AVP 96|"
                           "m=audio 50002 RTP/AVP 0|") == 0);
  AULA_CHECK(!aula_sdp_negotiated_video_is_off(result.negotiated));
  aula_sdp_negotiated_session_destroy(result.negotiated);
}

static void test_session_name_may_hold_any_text(void) {
  aula_sdp_answer_policy policy = make_policy();
  exchange result = {AULA_STATUS_OK, NULL, ""};
  answer_offer("v=0\r\no=- 1 1 IN IP4 192.168.1.10\r\ns=H\xc3\xb6rsaal\r\n"
               "c=IN IP4 192.168.1.10\r\nt=0 0\r\n" VIDEO AUDIO, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  /* No other line, and no control characters. */
  answer_offer("v=0\r\no=- 1 1 IN IP4 192.168.1.10\r\ns=a\x01\r\n"
               "c=IN IP4 192.168.1.10\r\nt=0 0\r\n" VIDEO AUDIO, &policy, &result);
  AULA_CHECK(result.status != AULA_STATUS_OK);
  answer_offer(HEADER VIDEO "a=x:\xc3\xb6\r\n" AUDIO, &policy, &result);
  AULA_CHECK(result.status != AULA_STATUS_OK);
  aula_sdp_negotiated_session_destroy(result.negotiated);
}

static void test_address_of_a_media_section(void) {
  aula_sdp_answer_policy policy = make_policy();
  exchange result = {AULA_STATUS_OK, NULL, ""};
  const aula_sdp_negotiated_media *media;
  answer_offer(HEADER VIDEO_M "c=IN IP4 192.168.1.11\r\n" VIDEO_MAP AUDIO, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  AULA_CHECK(rtp_authorizations == 2U && strcmp(rtp_authorized[0], "192.168.1.11") == 0 &&
             strcmp(rtp_authorized[1], "192.168.1.10") == 0);
  media = aula_sdp_negotiated_get_video(result.negotiated);
  AULA_CHECK(media != NULL && strcmp(media->remote_rtp_address, "192.168.1.11") == 0 &&
             strcmp(media->remote_rtcp_address, "192.168.1.11") == 0);
  /* Without one for the session, every section needs its own. */
  answer_offer("v=0\r\no=- 1 1 IN IP4 192.168.1.10\r\ns=-\r\nt=0 0\r\n"
               VIDEO_M "c=IN IP4 192.168.1.11\r\n" VIDEO_MAP AUDIO, &policy, &result);
  AULA_CHECK(result.status != AULA_STATUS_OK);
  answer_offer(HEADER VIDEO_M "c=IN IP4 192.168.1.11\r\nc=IN IP4 192.168.1.12\r\n"
               VIDEO_MAP AUDIO, &policy, &result);
  AULA_CHECK(result.status != AULA_STATUS_OK);
  aula_sdp_negotiated_session_destroy(result.negotiated);
}

static void test_trailing_separator_in_fmtp(void) {
  static exchange result;
  aula_sdp_answer_policy policy = make_policy();
  answer_offer(HEADER VIDEO_M "a=rtpmap:96 H264/90000\r\n"
      "a=fmtp:96 " FMTP "; \r\n" AUDIO, &policy, &result);
  AULA_CHECK_STATUS(result.status, AULA_STATUS_OK);
  aula_sdp_negotiated_session_destroy(result.negotiated);
}

int main(void) {
  test_answer_event_subset_keeps_dtmf();
  test_answer_keeps_supported_feedback();
  test_rtcp_mux_and_rtcp_in_either_order();
  test_declined_mux_uses_the_rtcp_port();
  test_offer_with_several_h264_formats();
  test_answer_to_our_offer_stays_strict();
  test_answer_describes_our_video();
  test_other_sections_are_refused_in_place();
  test_peer_turns_video_off();
  test_session_name_may_hold_any_text();
  test_address_of_a_media_section();
  test_trailing_separator_in_fmtp();
  return aula_test_result("test_sdp_reinvite");
}
