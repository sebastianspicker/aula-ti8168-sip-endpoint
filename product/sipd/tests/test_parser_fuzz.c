/* Feeds damaged copies of valid messages to every parser that reads data from
 * the network. It passes when none of them crashes; the sanitizer build also
 * finds reads beyond the exactly sized input. The seed is fixed. */
#include "aula_sipd/backend.h"
#include "aula_sipd/control_protocol.h"
#include "aula_sipd/h264.h"
#include "aula_sipd/rtcp.h"
#include "aula_sipd/rtp.h"
#include "aula_sipd/sdp.h"
#include "aula_sipd/sip.h"
#include "aula_test.h"
#include "control/request_decode.h"
#include "sip/media_control.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ROUNDS 2000U
#define MAXIMUM_BYTES 2048U

static uint32_t random_state = UINT32_C(0x2f6e2b1);

static uint32_t next_random(void) {
  random_state ^= random_state << 13;
  random_state ^= random_state >> 17;
  random_state ^= random_state << 5;
  return random_state;
}

/* Changes, removes or repeats a few bytes. The caller frees the copy. */
static uint8_t *damage(const uint8_t *sample, size_t length, size_t *out_length) {
  static uint8_t work[MAXIMUM_BYTES * 2U];
  unsigned int changes = 1U + next_random() % 4U;
  uint8_t *copy;
  (void)memcpy(work, sample, length);
  while (changes-- > 0U && length > 1U) {
    size_t at = next_random() % length;
    size_t span = 1U + next_random() % 16U;
    if (span > length - at) span = length - at;
    switch (next_random() % 5U) {
      case 0U: work[at] = (uint8_t)next_random(); break;
      case 1U: work[at] ^= (uint8_t)(1U << (next_random() % 8U)); break;
      case 2U: length = at + 1U; break;
      case 3U:
        (void)memmove(work + at, work + at + span, length - at - span);
        length -= span;
        break;
      default:
        if (length + span > MAXIMUM_BYTES) break;
        (void)memmove(work + at + span, work + at, length - at);
        length += span;
        break;
    }
  }
  copy = (uint8_t *)malloc(length == 0U ? 1U : length);
  if (copy == NULL) exit(EXIT_FAILURE);
  (void)memcpy(copy, work, length);
  *out_length = length;
  return copy;
}

typedef void (*parser_call)(aula_bytes input);

static unsigned int calls;

static void feed(const char *sample, size_t length, parser_call parse) {
  unsigned int round;
  for (round = 0U; round < ROUNDS; ++round) {
    size_t damaged_length;
    uint8_t *damaged = damage((const uint8_t *)sample, length, &damaged_length);
    parse((aula_bytes){damaged, damaged_length});
    free(damaged);
    ++calls;
  }
}

static void parse_sdp(aula_bytes input) {
  aula_sdp_session *offer = NULL;
  aula_sdp_session *answer = NULL;
  uint8_t text[4096];
  aula_mutable_bytes output = {text, sizeof(text), 0U};
  if (aula_sdp_parse_offer(input, &offer) == AULA_STATUS_OK)
    (void)aula_sdp_serialize(offer, &output);
  AULA_CHECK(output.length <= output.capacity);
  aula_sdp_session_destroy(offer);
  if (aula_sdp_parse_answer(input, &answer) == AULA_STATUS_OK)
    aula_sdp_session_destroy(answer);
}

static void parse_rtp(aula_bytes input) {
  static aula_h264_depacketizer *depacketizer;
  static uint8_t picture[4096];
  aula_mutable_bytes output = {picture, sizeof(picture), 0U};
  aula_rtp_packet packet;
  int complete = 0;
  if (depacketizer == NULL &&
      aula_h264_depacketizer_create(sizeof(picture), &depacketizer) !=
          AULA_STATUS_OK) exit(EXIT_FAILURE);
  if (aula_rtp_parse(input, &packet) == AULA_STATUS_OK &&
      aula_h264_depacketizer_push(depacketizer, &packet, &output, &complete) ==
          AULA_STATUS_OK)
    AULA_CHECK(output.length <= output.capacity);
  if (next_random() % 64U == 0U) {
    aula_h264_depacketizer_destroy(depacketizer);
    depacketizer = NULL;
  }
}

static void parse_h264(aula_bytes input) {
  aula_h264_annexb_iterator iterator;
  aula_h264_parameter_sets sets;
  aula_h264_nal nal;
  char profile[7];
  (void)memset(&sets, 0, sizeof(sets));
  if (aula_h264_annexb_iterator_init(&iterator, input, 4096U) != AULA_STATUS_OK)
    return;
  while (aula_h264_annexb_iterator_next(&iterator, &nal) == AULA_STATUS_OK)
    (void)aula_h264_parameter_sets_update(&sets, &nal);
  (void)aula_h264_profile_level_id(&sets, profile);
}

static void parse_rtcp(aula_bytes input) {
  aula_rtcp_compound_summary summary;
  (void)aula_rtcp_parse_compound(input, &summary);
}

static void parse_rtsp(aula_bytes input) {
  aula_rtsp_stream_parser *parser = NULL;
  aula_rtsp_message message;
  aula_status status;
  if (aula_rtsp_stream_parser_create(&parser) != AULA_STATUS_OK)
    exit(EXIT_FAILURE);
  status = aula_rtsp_stream_parser_push(parser, input, &message);
  while (status == AULA_STATUS_OK)
    status = aula_rtsp_stream_parser_push(parser, (aula_bytes){NULL, 0U}, &message);
  aula_rtsp_stream_parser_destroy(parser);
}

static void parse_control(aula_bytes input) {
  aula_control_frame frame;
  aula_control_originate_request originate;
  aula_control_credentials_request credentials;
  aula_control_media_request media;
  aula_control_settings_request settings;
  uint8_t digit;
  (void)aula_control_frame_decode(input, &frame);
  (void)aula_control_decode_originate(input, &originate);
  (void)aula_control_decode_credentials(input, &credentials);
  (void)aula_control_decode_media(input, &media);
  (void)aula_control_decode_settings(input, &settings);
  (void)aula_control_decode_dtmf(input, &digit);
}

static void parse_sip_text(aula_bytes input) {
  char text[MAXIMUM_BYTES + 1U];
  aula_sip_dial_target target;
  (void)memcpy(text, input.data, input.length);
  text[input.length] = '\0';
  (void)aula_sip_parse_dial_target(text, &target);
  (void)aula_sip_media_control_is_picture_update(input);
}

#define FEED(sample, parser) feed(sample, sizeof(sample) - 1U, parser)

int main(void) {
  static const char sdp[] =
      "v=0\r\no=- 2 2 IN IP4 192.0.2.1\r\ns=p\r\nc=IN IP4 192.0.2.1\r\nt=0 0\r\n"
      "m=video 45000 RTP/SAVP 96 97\r\na=rtcp:45001 IN IP4 192.0.2.1\r\n"
      "a=crypto:1 AES_CM_128_HMAC_SHA1_80 "
      "inline:MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg5|2^31\r\n"
      "a=rtpmap:96 H264/90000\r\na=fmtp:96 packetization-mode=1;"
      "profile-level-id=42e01f;sprop-parameter-sets=Z0LAH9kA,aMuMsg==\r\n"
      "a=rtpmap:97 VP8/90000\r\na=rtcp-fb:* nack pli\r\na=sendrecv\r\n"
      "m=audio 45002 RTP/AVP 0 101\r\na=rtcp-mux\r\na=rtpmap:0 PCMU/8000\r\n"
      "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\na=recvonly\r\n"
      "m=application 45004 UDP/BFCP *\r\nc=IN IP4 192.0.2.1\r\n";
  static const char fragment[] =
      "\xb1\xe0\x12\x34\x00\x01\x00\x00\x11\x22\x33\x44\x55\x66\x77\x88"
      "\xbe\xde\x00\x01\x10\xaa\x00\x00\x7c\x85\x88\x84\x00\x10\x20\x02";
  static const char aggregate[] =
      "\x80\x60\x12\x35\x00\x01\x00\x00\x11\x22\x33\x44\x78\x00\x04\x67\x42"
      "\xe0\x1f\x00\x02\x68\xce\x00\x03\x65\x88\x84";
  static const char annex_b[] =
      "\x00\x00\x00\x01\x67\x42\xe0\x1f\x00\x00\x01\x68\xce\x38\x80\x00\x00"
      "\x00\x01\x65\x88\x84\x00\x00\x03\x01";
  static const char rtcp[] =
      "\x81\xc8\x00\x0c\x11\x22\x33\x44\x00\x00\x00\x01\x00\x00\x00\x02"
      "\x00\x00\x00\x03\x00\x00\x00\x04\x00\x00\x00\x05\x55\x66\x77\x88"
      "\x01\x00\x00\x02\x00\x00\x10\x00\x00\x00\x00\x07\x00\x00\x00\x00"
      "\x00\x00\x00\x00\x81\xca\x00\x03\x11\x22\x33\x44\x01\x04peer\x00\x00"
      "\x84\xce\x00\x04\x11\x22\x33\x44\x00\x00\x00\x00\x55\x66\x77\x88"
      "\x01\x00\x00\x00\x81\xcb\x00\x01\x11\x22\x33\x44";
  static const char rtsp[] =
      "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: 12345678;timeout=60\r\n"
      "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nContent-Length: 4\r\n\r\nbody"
      "$\x00\x00\x04" "abcdRTSP/1.0 401 No\r\nCSeq: 4\r\n\r\n";
  static const char control[] =
      "LSZ1\x01\x02\x00\x00\x00\x00\x00\x07\x00\x00\x00\x02{}";
  static const char request[] =
      "{\"profile\":\"private_lab\",\"meeting_id\":\"123456789\","
      "\"passcode\":\"123456\",\"layout\":\"gallery\",\"revision\":1,"
      "\"username\":\"room\",\"password\":\"0123456789abcdef\",\"digit\":\"5\"}";
  static const char uri[] = "sip:123456789.654321@crc.example.com:5061;transport=tls";
  static const char xml[] =
      "<?xml version=\"1.0\"?><media_control><vc_primitive><to_encoder>"
      "<picture_fast_update/></to_encoder></vc_primitive></media_control>";
  FEED(sdp, parse_sdp);
  FEED(fragment, parse_rtp);
  FEED(aggregate, parse_rtp);
  FEED(annex_b, parse_h264);
  FEED(rtcp, parse_rtcp);
  FEED(rtsp, parse_rtsp);
  FEED(control, parse_control);
  FEED(request, parse_control);
  FEED(uri, parse_sip_text);
  FEED(xml, parse_sip_text);
  AULA_CHECK(calls == 10U * ROUNDS);
  return aula_test_result("test_parser_fuzz");
}
