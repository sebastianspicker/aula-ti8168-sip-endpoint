/* The preview media core fed with scripted RTSP and RTP: handshake, FLV
 * output, loss, wrap-around, source changes and the session keepalive. */
#define _POSIX_C_SOURCE 200809L

#include "gateway_test.h"

#include "preview_flv.h"
#include "preview_reader.h"

#include <stdint.h>

static const char SDP[] =
    "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=x\r\nt=0 0\r\n"
    "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:track1\r\n";
static const uint8_t SPS[] = {0x67, 0x42, 0x00, 0x1e, 0xab, 0x40};
static const uint8_t PPS[] = {0x68, 0xce, 0x3c, 0x80};
static const uint8_t SEI[] = {0x06, 0x05, 0x01, 0x01, 0x80};
static const uint8_t AUD[] = {0x09, 0x10};
/* first_mb_in_slice is 0 in IDR and P, and above 0 in IDR_SECOND_SLICE. */
static const uint8_t IDR[] = {0x65, 0x88, 0x84, 1, 2, 3};
static const uint8_t IDR_SECOND_SLICE[] = {0x65, 0x40, 0x84, 4, 5, 6};
static const uint8_t P[] = {0x41, 0x9a, 1, 2, 3};
#define BYTES(value) value, sizeof(value)

typedef struct harness {
  aula_preview_reader *reader;
  aula_preview_flv_mux mux;
  uint8_t request[AULA_PREVIEW_REQUEST_BYTES];
  aula_mutable_bytes output;
  aula_preview_access_unit unit;
  uint8_t flv[65536];
  size_t flv_length;
  unsigned int units;
  unsigned int keyframes;
  unsigned int discontinuities;
  uint64_t last_timestamp;
  size_t last_unit_bytes;
  uint32_t cseq;
  uint16_t sequence;
  uint32_t ssrc;
} harness;

static aula_status sink(void *context, aula_bytes bytes) {
  harness *h = (harness *)context;
  if (bytes.length > sizeof(h->flv) - h->flv_length) return AULA_STATUS_IO_ERROR;
  (void)memcpy(h->flv + h->flv_length, bytes.data, bytes.length);
  h->flv_length += bytes.length;
  return AULA_STATUS_OK;
}

static aula_status feed(harness *h, const uint8_t *data, size_t length) {
  aula_status status = aula_preview_reader_push(
      h->reader, (aula_bytes){data, length}, &h->output, &h->unit);
  while (status == AULA_STATUS_OK) {
    if (h->unit.annex_b.length != 0U) {
      ++h->units;
      h->keyframes += h->unit.keyframe != 0;
      h->discontinuities += h->unit.discontinuity != 0;
      h->last_timestamp = h->unit.timestamp_90khz;
      h->last_unit_bytes = h->unit.annex_b.length;
      GATEWAY_CHECK(aula_preview_flv_mux_write(&h->mux, &h->unit, sink, h) ==
                    AULA_STATUS_OK);
    }
    status = aula_preview_reader_drain(h->reader, &h->output, &h->unit);
  }
  return status;
}

static aula_status reply_with(harness *h, unsigned int code, uint32_t cseq,
                              const char *headers, const char *body) {
  char message[2048];
  int length = snprintf(message, sizeof(message),
                        "RTSP/1.0 %u X\r\nCSeq: %u\r\n%sContent-Length: %zu\r\n\r\n%s",
                        code, cseq, headers, strlen(body), body);
  return feed(h, (const uint8_t *)message, (size_t)length);
}

static aula_status reply(harness *h, const char *headers, const char *body) {
  return reply_with(h, 200U, ++h->cseq, headers, body);
}

static void open_reader(harness *h) {
  static const aula_preview_reader_config config = {{127, 0, 0, 1}, 554, 65536};
  (void)memset(h, 0, sizeof(*h));
  h->ssrc = 7U;
  h->output = (aula_mutable_bytes){h->request, sizeof(h->request), 0U};
  GATEWAY_CHECK(aula_preview_reader_create(&config, &h->reader) == AULA_STATUS_OK);
  aula_preview_flv_mux_init(&h->mux);
  GATEWAY_CHECK(aula_preview_reader_start(h->reader, &h->output) == AULA_STATUS_OK);
}

/* Everything up to the reply to PLAY. */
static void shake_until_play(harness *h) {
  (void)reply(h, "", "");
  (void)reply(h, "", SDP);
  (void)reply(h, "Session: abc;timeout=6\r\n", "");
}

static void start_streaming(harness *h) {
  open_reader(h);
  shake_until_play(h);
  (void)reply(h, "Session: abc\r\n", "");
  GATEWAY_CHECK(aula_preview_reader_get_state(h->reader) ==
                AULA_PREVIEW_READER_STREAMING);
}

static void close_reader(harness *h) {
  aula_preview_reader_destroy(h->reader);
  h->reader = NULL;
}

static aula_status interleaved(harness *h, const uint8_t *packet, size_t length) {
  uint8_t frame[1600] = {'$', 0U};
  frame[2] = (uint8_t)(length >> 8U);
  frame[3] = (uint8_t)length;
  (void)memcpy(frame + 4U, packet, length);
  return feed(h, frame, length + 4U);
}

static void rtp_header(harness *h, uint8_t packet[12], uint8_t flags,
                       uint32_t timestamp, int marker) {
  uint16_t sequence = h->sequence++;
  packet[0] = flags;
  packet[1] = (uint8_t)(96 | (marker ? 0x80 : 0));
  packet[2] = (uint8_t)(sequence >> 8U);
  packet[3] = (uint8_t)sequence;
  packet[4] = (uint8_t)(timestamp >> 24U);
  packet[5] = (uint8_t)(timestamp >> 16U);
  packet[6] = (uint8_t)(timestamp >> 8U);
  packet[7] = (uint8_t)timestamp;
  packet[8] = (uint8_t)(h->ssrc >> 24U);
  packet[9] = (uint8_t)(h->ssrc >> 16U);
  packet[10] = (uint8_t)(h->ssrc >> 8U);
  packet[11] = (uint8_t)h->ssrc;
}

static aula_status rtp(harness *h, uint32_t timestamp, int marker,
                       const uint8_t *payload, size_t length) {
  uint8_t packet[1500];
  rtp_header(h, packet, 0x80U, timestamp, marker);
  (void)memcpy(packet + 12U, payload, length);
  return interleaved(h, packet, length + 12U);
}

/* One fragment of an IDR slice; `edge` is 0x80 for the first, 0x40 for the last. */
static aula_status fragment(harness *h, uint32_t timestamp, uint8_t edge) {
  const uint8_t payload[] = {0x7c, (uint8_t)(edge | 0x05U), 0x88, 0x84, 1, 2};
  return rtp(h, timestamp, edge == 0x40U, BYTES(payload));
}

/* A padding-only packet, as senders use for pacing. */
static aula_status padding(harness *h, uint32_t timestamp) {
  uint8_t packet[16] = {0};
  rtp_header(h, packet, 0xa0U, timestamp, 0);
  packet[15] = 4U;
  return interleaved(h, packet, sizeof(packet));
}

static void keyframe(harness *h, uint32_t timestamp) {
  (void)rtp(h, timestamp, 0, BYTES(SPS));
  (void)rtp(h, timestamp, 0, BYTES(PPS));
  (void)rtp(h, timestamp, 1, BYTES(IDR));
}

static uint32_t read_be(const uint8_t *data, size_t bytes) {
  uint32_t value = 0U;
  while (bytes-- != 0U) value = (value << 8U) | *data++;
  return value;
}

/* Walks the FLV tags; returns their number or 0 when the stream is damaged. */
static unsigned int flv_tags(const harness *h, uint8_t kinds[16][2],
                             uint32_t times[16]) {
  static const uint8_t header[] = {'F', 'L', 'V', 1, 1, 0, 0, 0, 9, 0, 0, 0, 0};
  size_t offset = sizeof(header);
  unsigned int count = 0U;
  if (h->flv_length < sizeof(header) ||
      memcmp(h->flv, header, sizeof(header)) != 0) return 0U;
  while (offset < h->flv_length && count < 16U) {
    uint32_t size;
    if (h->flv_length - offset < 15U || h->flv[offset] != 9U) return 0U;
    size = read_be(h->flv + offset + 1U, 3U);
    if (size < 2U || h->flv_length - offset < 15U + size ||
        read_be(h->flv + offset + 11U + size, 4U) != 11U + size) return 0U;
    kinds[count][0] = h->flv[offset + 11U];
    kinds[count][1] = h->flv[offset + 12U];
    times[count] = read_be(h->flv + offset + 4U, 3U);
    ++count;
    offset += 15U + size;
  }
  return count;
}

static void test_handshake_to_flv(void) {
  static harness h;
  uint8_t kinds[16][2];
  uint32_t times[16];
  uint32_t step;
  start_streaming(&h);
  keyframe(&h, 1000U);
  for (step = 1U; step < 3U; ++step) (void)rtp(&h, 1000U + step * 3000U, 1, BYTES(P));
  GATEWAY_CHECK(h.units == 3U && h.keyframes == 1U);
  GATEWAY_CHECK(flv_tags(&h, kinds, times) == 4U);
  GATEWAY_CHECK(kinds[0][0] == 0x17U && kinds[0][1] == 0U);
  GATEWAY_CHECK(kinds[1][0] == 0x17U && kinds[1][1] == 1U);
  GATEWAY_CHECK(kinds[2][0] == 0x27U && kinds[3][0] == 0x27U);
  GATEWAY_CHECK(times[1] == 0U && times[2] == 33U && times[3] == 66U);
  close_reader(&h);
}

static void test_timestamp_and_sequence_wrap(void) {
  static harness h;
  uint32_t first = 0xfffff000U;
  uint32_t step;
  start_streaming(&h);
  h.sequence = 0xfffeU;
  keyframe(&h, first);
  for (step = 1U; step < 5U; ++step) (void)rtp(&h, first + step * 3000U, 1, BYTES(P));
  GATEWAY_CHECK(h.units == 5U && h.discontinuities == 0U);
  GATEWAY_CHECK(h.last_timestamp == 12000U);
  close_reader(&h);
}

static void test_source_change_waits_for_a_new_keyframe(void) {
  static harness h;
  start_streaming(&h);
  keyframe(&h, 0U);
  h.ssrc = 8U;
  (void)rtp(&h, 3000U, 1, BYTES(P));
  GATEWAY_CHECK(h.units == 1U);
  keyframe(&h, 6000U);
  GATEWAY_CHECK(h.units == 2U && h.keyframes == 2U && h.discontinuities == 1U);
  close_reader(&h);
}

static void test_media_before_the_play_reply(void) {
  static harness h;
  open_reader(&h);
  shake_until_play(&h);
  GATEWAY_CHECK(rtp(&h, 0U, 0, BYTES(SPS)) == AULA_STATUS_AGAIN);
  (void)reply(&h, "Session: abc\r\n", "");
  GATEWAY_CHECK(aula_preview_reader_get_state(h.reader) ==
                AULA_PREVIEW_READER_STREAMING);
  keyframe(&h, 3000U);
  GATEWAY_CHECK(h.units == 1U);
  close_reader(&h);
  /* Before PLAY was sent, media is still an error. */
  open_reader(&h);
  (void)reply(&h, "", "");
  GATEWAY_CHECK(rtp(&h, 0U, 0, BYTES(SPS)) == AULA_STATUS_STATE_ERROR);
  close_reader(&h);
}

static void test_joining_in_the_middle_of_a_picture(void) {
  static harness h;
  start_streaming(&h);
  GATEWAY_CHECK(fragment(&h, 0U, 0U) == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(fragment(&h, 0U, 0x40U) == AULA_STATUS_AGAIN);
  keyframe(&h, 3000U);
  GATEWAY_CHECK(h.units == 1U && h.discontinuities == 0U);
  close_reader(&h);
  /* The same behind a padding-only packet. */
  start_streaming(&h);
  GATEWAY_CHECK(padding(&h, 0U) == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(fragment(&h, 0U, 0U) == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(fragment(&h, 0U, 0x40U) == AULA_STATUS_AGAIN);
  keyframe(&h, 3000U);
  GATEWAY_CHECK(h.units == 1U && h.discontinuities == 0U);
  close_reader(&h);
}

/* Sender reports go on when a camera's video has stopped. */
static void test_only_video_counts_as_media(void) {
  static harness h;
  static const uint8_t report[] = {'$', 1U, 0U, 4U, 0x80, 0xc8, 0U, 0U};
  uint64_t before;
  start_streaming(&h);
  keyframe(&h, 0U);
  before = aula_preview_reader_media_messages(h.reader);
  GATEWAY_CHECK(before == 3U);
  GATEWAY_CHECK(feed(&h, BYTES(report)) == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(aula_preview_reader_media_messages(h.reader) == before);
  close_reader(&h);
}

static void test_padding_only_packets(void) {
  static harness h;
  start_streaming(&h);
  keyframe(&h, 0U);
  GATEWAY_CHECK(padding(&h, 0U) == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(rtp(&h, 3000U, 1, BYTES(P)) == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(h.units == 2U && h.discontinuities == 0U);
  /* The same between the packets of one picture. */
  (void)rtp(&h, 6000U, 0, BYTES(SPS));
  GATEWAY_CHECK(padding(&h, 6000U) == AULA_STATUS_AGAIN);
  (void)rtp(&h, 6000U, 0, BYTES(PPS));
  GATEWAY_CHECK(rtp(&h, 6000U, 1, BYTES(IDR)) == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(h.units == 3U && h.discontinuities == 0U);
  close_reader(&h);
}

static void test_parameter_sets_with_an_earlier_timestamp(void) {
  static harness h;
  uint32_t group;
  start_streaming(&h);
  for (group = 0U; group < 3U; ++group) {
    uint32_t time = group * 100000U;
    (void)rtp(&h, time, 0, BYTES(AUD));
    (void)rtp(&h, time, 0, BYTES(SEI));
    (void)rtp(&h, time, 0, BYTES(SPS));
    (void)rtp(&h, time, 0, BYTES(PPS));
    (void)rtp(&h, time + 3000U, 1, BYTES(IDR));
    (void)rtp(&h, time + 6000U, 1, BYTES(P));
  }
  GATEWAY_CHECK(h.units == 6U && h.keyframes == 3U);
  close_reader(&h);
}

static void test_lost_first_slice_drops_the_picture(void) {
  static harness h;
  start_streaming(&h);
  keyframe(&h, 0U);
  (void)rtp(&h, 3000U, 0, BYTES(SPS));
  (void)rtp(&h, 3000U, 0, BYTES(PPS));
  ++h.sequence; /* the first slice */
  (void)rtp(&h, 3000U, 1, BYTES(IDR_SECOND_SLICE));
  GATEWAY_CHECK(h.units == 1U);
  keyframe(&h, 6000U);
  GATEWAY_CHECK(h.units == 2U && h.keyframes == 2U);
  /* The same loss when the parameter sets ended with a marker. */
  (void)rtp(&h, 9000U, 1, BYTES(SPS));
  ++h.sequence;
  (void)rtp(&h, 9000U, 0, BYTES(IDR_SECOND_SLICE));
  (void)rtp(&h, 9000U, 1, BYTES(IDR_SECOND_SLICE));
  GATEWAY_CHECK(h.units == 2U);
  keyframe(&h, 12000U);
  GATEWAY_CHECK(h.units == 3U);
  close_reader(&h);
}

/* Loss before a picture leaves that picture whole. */
static void test_picture_after_a_lost_picture_is_kept(void) {
  static harness h;
  start_streaming(&h);
  keyframe(&h, 0U);
  ++h.sequence;
  keyframe(&h, 6000U);
  GATEWAY_CHECK(h.units == 2U && h.keyframes == 2U);
  ++h.sequence;
  (void)rtp(&h, 12000U, 1, BYTES(IDR));
  GATEWAY_CHECK(h.units == 3U && h.keyframes == 3U);
  close_reader(&h);
}

static void test_session_keepalive(void) {
  static harness h;
  start_streaming(&h);
  h.cseq = 4U;
  /* A six-second session is refreshed every two seconds. */
  GATEWAY_CHECK(aula_preview_reader_keepalive(h.reader, 1000U, &h.output) ==
                AULA_STATUS_OK && h.output.length == 0U);
  GATEWAY_CHECK(aula_preview_reader_keepalive(h.reader, 2999U, &h.output) ==
                AULA_STATUS_OK && h.output.length == 0U);
  GATEWAY_CHECK(aula_preview_reader_keepalive(h.reader, 3000U, &h.output) ==
                AULA_STATUS_OK && h.output.length != 0U);
  h.request[h.output.length < sizeof(h.request) ? h.output.length : 0U] = 0U;
  GATEWAY_CHECK(strncmp((const char *)h.request, "GET_PARAMETER rtsp://127.0.0.1:554/movie ", 41U) == 0);
  GATEWAY_CHECK(strstr((const char *)h.request, "CSeq: 5\r\n") != NULL);
  GATEWAY_CHECK(strstr((const char *)h.request, "Session: abc\r\n") != NULL);
  GATEWAY_CHECK(reply_with(&h, 200U, 99U, "", "") == AULA_STATUS_AGAIN);
  GATEWAY_CHECK(reply_with(&h, 200U, 5U, "Session: abc\r\n", "") == AULA_STATUS_AGAIN);
  /* A camera that does not implement the method is still alive. */
  GATEWAY_CHECK(aula_preview_reader_keepalive(h.reader, 5000U, &h.output) ==
                AULA_STATUS_OK && h.output.length != 0U);
  GATEWAY_CHECK(reply_with(&h, 501U, 6U, "", "") == AULA_STATUS_AGAIN);
  keyframe(&h, 0U);
  GATEWAY_CHECK(h.units == 1U);
  GATEWAY_CHECK(aula_preview_reader_keepalive(h.reader, 7000U, &h.output) ==
                AULA_STATUS_OK && h.output.length != 0U);
  GATEWAY_CHECK(reply_with(&h, 454U, 7U, "", "") == AULA_STATUS_INVALID_DATA);
  GATEWAY_CHECK(aula_preview_reader_get_state(h.reader) ==
                AULA_PREVIEW_READER_FAILED);
  close_reader(&h);
}

int main(void) {
  test_handshake_to_flv();
  test_timestamp_and_sequence_wrap();
  test_source_change_waits_for_a_new_keyframe();
  test_media_before_the_play_reply();
  test_joining_in_the_middle_of_a_picture();
  test_only_video_counts_as_media();
  test_padding_only_packets();
  test_parameter_sets_with_an_earlier_timestamp();
  test_lost_first_slice_drops_the_picture();
  test_picture_after_a_lost_picture_is_kept();
  test_session_keepalive();
  return gateway_test_result("test_preview_reader");
}
