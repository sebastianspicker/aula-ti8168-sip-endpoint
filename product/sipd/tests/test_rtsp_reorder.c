/* Packet reordering and H.264 reassembly of the native RTSP backend, fed
 * directly. Waits are not slept through: the stored gap start is moved. */
#include "backends/rtsp_private.h"
#include "aula_test.h"

#define ACCESS_UNIT_BYTES (1U << 16)
#define FRAME_PACKETS 10U
#define GOP_FRAMES 30U

static const uint8_t sps[] = {0x67, 0x42, 0xc0, 0x1f, 0xd9, 0x00, 0x50, 0x05,
    0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03,
    0xc0, 0xf1, 0x83, 0x24, 0x80};
static const uint8_t pps[] = {0x68, 0xcb, 0x8c, 0xb2};

static native_context *context;
static uint32_t ssrc = 7U;
static unsigned int delivered;
static uint32_t delivered_frame;  /* frame number of the last delivery */
static int delivered_in_order = 1;

static void open_context(void) {
  context = calloc(1U, sizeof(*context));
  if (context == NULL) exit(EXIT_FAILURE);
  context->maximum_access_unit_bytes = ACCESS_UNIT_BYTES;
  context->assembly = malloc(ACCESS_UNIT_BYTES);
  context->video = malloc(ACCESS_UNIT_BYTES);
  context->jitter_max_ms = 120U;
  context->h264_payload_type = 96U;
  context->fd = -1;
  if (context->assembly == NULL || context->video == NULL ||
      aula_h264_depacketizer_create(ACCESS_UNIT_BYTES,
                                    &context->depacketizer) != AULA_STATUS_OK)
    exit(EXIT_FAILURE);
  ssrc = 7U;
  delivered = 0U;
  delivered_frame = 0U;
  delivered_in_order = 1;
}

static void close_context(void) {
  aula_h264_depacketizer_destroy(context->depacketizer);
  free(context->assembly);
  free(context->video);
  free(context);
}

/* Takes every finished picture, as the media session does between packets. */
static void take_frames(void) {
  while (context->video_ready != 0) {
    uint32_t frame = (uint32_t)((context->video_pts_ns * 90000U + 999999999U) /
                                1000000000U / 3000U);
    if (delivered != 0U && frame <= delivered_frame) delivered_in_order = 0;
    delivered_frame = frame;
    ++delivered;
    context->video_ready = 0;
    (void)aula_rtsp_native_expire_reorder(context);
  }
}

static aula_status push(uint16_t sequence, uint32_t frame, int marker,
                        const uint8_t *payload, size_t length) {
  uint8_t packet[256];
  uint32_t timestamp = frame * 3000U;
  aula_status status;
  (void)memset(packet, 0, 12U);
  packet[0] = 0x80U;
  packet[1] = (uint8_t)((marker << 7) | 96);
  packet[2] = (uint8_t)(sequence >> 8);
  packet[3] = (uint8_t)sequence;
  packet[4] = (uint8_t)(timestamp >> 24);
  packet[5] = (uint8_t)(timestamp >> 16);
  packet[6] = (uint8_t)(timestamp >> 8);
  packet[7] = (uint8_t)timestamp;
  packet[11] = (uint8_t)ssrc;
  (void)memcpy(packet + 12, payload, length);
  status = aula_rtsp_native_push_video(context,
                                       (aula_bytes){packet, length + 12U});
  take_frames();
  return status;
}

/* An FU-A fragment of a slice of type 1 (dependent) or 5 (IDR). The slice
 * header starts with first_mb_in_slice: 0x88 for zero, 0x55 for a later one. */
static aula_status slice_fragment(uint16_t sequence, uint32_t frame, int type,
                                  int start, int end, int marker,
                                  uint8_t header) {
  uint8_t payload[8] = {0x7c, 0, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55};
  payload[1] = (uint8_t)(type | (start << 7) | (end << 6));
  payload[2] = header;
  return push(sequence, frame, marker, payload, sizeof(payload));
}

static aula_status fragment(uint16_t sequence, uint32_t frame, int type,
                            int start, int end, int marker) {
  return slice_fragment(sequence, frame, type, start, end, marker, 0x88U);
}

/* Ten packets a picture; a keyframe starts with its parameter sets. */
static void send_packet(uint16_t sequence, uint32_t index) {
  uint32_t frame = index / FRAME_PACKETS;
  uint32_t position = index % FRAME_PACKETS;
  int idr = frame % GOP_FRAMES == 0U;
  uint32_t first = idr ? 2U : 0U;
  if (idr && position == 0U)
    (void)push(sequence, frame, 0, sps, sizeof(sps));
  else if (idr && position == 1U)
    (void)push(sequence, frame, 0, pps, sizeof(pps));
  else
    (void)fragment(sequence, frame, idr ? 5 : 1, position == first,
                   position == FRAME_PACKETS - 1U,
                   position == FRAME_PACKETS - 1U);
}

/* Sends frames [0, frames), leaving out packets [lose, lose + count). */
static void stream(uint16_t first_sequence, uint32_t frames, uint32_t lose,
                   uint32_t count) {
  uint32_t index;
  for (index = 0U; index < frames * FRAME_PACKETS; ++index) {
    if (index >= lose && index < lose + count) continue;
    send_packet((uint16_t)(first_sequence + index), index);
  }
}

static void test_one_loss_recovers_from_full_buffer(void) {
  open_context();
  /* Packet 5 of frame 40 is lost; the next keyframe is frame 60. The packets
   * arrive faster than the reorder wait, so the buffer fills first. */
  stream(1000U, 90U, 405U, 1U);
  AULA_CHECK(delivered == 40U + 30U);
  AULA_CHECK(delivered_frame == 89U);
  AULA_CHECK(delivered_in_order);
  close_context();
}

static void test_expired_wait_continues_at_next_packet(void) {
  open_context();
  /* 20 packets are lost up to the start of keyframe 30. Fewer than a buffer
   * full follow, so only the deadline ends the wait. */
  stream(1000U, 32U, 280U, 20U);
  AULA_CHECK(delivered == 28U);
  context->video_reorder.gap_started_ns = 1U;
  (void)aula_rtsp_native_expire_reorder(context);
  take_frames();
  AULA_CHECK(delivered == 30U);
  AULA_CHECK(delivered_frame == 31U);
  close_context();
}

static void test_order_across_sequence_wrap(void) {
  open_context();
  /* A packet of frame 40 is lost; the sequence numbers wrap five packets
   * later, among those that wait for it. */
  stream((uint16_t)(65536U - 410U), 90U, 405U, 1U);
  AULA_CHECK(delivered == 40U + 30U);
  AULA_CHECK(delivered_frame == 89U);
  AULA_CHECK(delivered_in_order);
  close_context();

  /* The same without loss, with the packets around the wrap swapped. */
  open_context();
  {
    uint32_t index;
    uint16_t base = (uint16_t)(65536U - 15U);
    for (index = 0U; index < 40U; index += 2U) {
      if (index == 0U) {
        send_packet(base, 0U);
        send_packet((uint16_t)(base + 1U), 1U);
        continue;
      }
      send_packet((uint16_t)(base + index + 1U), index + 1U);
      send_packet((uint16_t)(base + index), index);
    }
  }
  AULA_CHECK(delivered == 4U);
  AULA_CHECK(delivered_in_order);
  close_context();
}

static void test_orphan_slice_end_is_dropped(void) {
  open_context();
  stream(1000U, 1U, 0U, 0U);
  /* The start of the first slice (1010) was lost and given up on. */
  context->video_reorder.expected_sequence = 1011U;
  AULA_CHECK_STATUS(fragment(1011U, 1U, 1, 0, 0, 0), AULA_STATUS_AGAIN);
  AULA_CHECK_STATUS(fragment(1012U, 1U, 1, 0, 1, 0), AULA_STATUS_AGAIN);
  AULA_CHECK_STATUS(fragment(1013U, 1U, 1, 1, 0, 0), AULA_STATUS_AGAIN);
  AULA_CHECK_STATUS(fragment(1014U, 1U, 1, 0, 1, 1), AULA_STATUS_AGAIN);
  AULA_CHECK(delivered == 1U);
  close_context();
}

/* A keyframe of two slices with two fragments each, without packet `lose`. */
static void two_slice_keyframe(uint16_t sequence, uint32_t frame, unsigned int lose) {
  unsigned int index;
  for (index = 0U; index < 6U; ++index) {
    uint16_t number = (uint16_t)(sequence + index);
    if (index == lose) continue;
    if (index == 0U) (void)push(number, frame, 0, sps, sizeof(sps));
    else if (index == 1U) (void)push(number, frame, 0, pps, sizeof(pps));
    else (void)slice_fragment(number, frame, 5, index % 2U == 0U, index % 2U,
                              index == 5U, index < 4U ? 0x88U : 0x55U);
  }
}

static void end_wait(void) {
  context->video_reorder.gap_started_ns = 1U;
  (void)aula_rtsp_native_expire_reorder(context);
  take_frames();
}

static void test_keyframe_without_a_slice_is_dropped(void) {
  unsigned int lose;
  for (lose = 2U; lose < 6U; ++lose) {
    open_context();
    two_slice_keyframe(1000U, 1U, 6U);
    AULA_CHECK(delivered == 1U);
    two_slice_keyframe(1006U, 2U, lose);
    (void)fragment(1012U, 3U, 1, 1, 0, 0);
    (void)fragment(1013U, 3U, 1, 0, 1, 1);
    end_wait();
    /* Neither the broken keyframe nor the picture that refers to it. */
    AULA_CHECK(delivered == 1U && context->video_synchronized == 0);
    two_slice_keyframe(1014U, 4U, 6U);
    AULA_CHECK(delivered == 2U && delivered_frame == 4U);
    close_context();
  }
}

static void test_joining_at_a_second_slice(void) {
  open_context();
  (void)slice_fragment(1U, 1U, 5, 1, 0, 0, 0x55U);
  (void)slice_fragment(2U, 1U, 5, 0, 1, 1, 0x55U);
  AULA_CHECK(delivered == 0U);
  two_slice_keyframe(3U, 2U, 6U);
  AULA_CHECK(delivered == 1U);
  close_context();
}

static void test_sequence_restart_with_the_same_ssrc(void) {
  uint32_t index;
  open_context();
  stream(30000U, 2U, 0U, 0U);
  delivered = 0U;
  delivered_frame = 0U;
  for (index = 300U; index < 320U; ++index)
    send_packet((uint16_t)(index - 200U), index);
  /* The first packet only raises the suspicion. It held the known SPS. */
  AULA_CHECK(delivered == 2U);
  for (index = 600U; index < 620U; ++index)
    send_packet((uint16_t)(index - 480U), index);
  AULA_CHECK(delivered == 4U);
  /* Old duplicates in a row are no restart. */
  send_packet(110U, 610U);
  send_packet(111U, 611U);
  for (index = 620U; index < 630U; ++index)
    send_packet((uint16_t)(index - 480U), index);
  AULA_CHECK(delivered == 5U);
  close_context();
}

static void test_stray_packet_far_ahead(void) {
  uint32_t index;
  open_context();
  stream(1000U, 2U, 0U, 0U);
  (void)fragment(31000U, 9U, 1, 0, 0, 0);
  end_wait();
  delivered = 0U;
  for (index = 20U; index < 30U; ++index)
    send_packet((uint16_t)(1000U + index), index);
  for (index = 300U; index < 310U; ++index)
    send_packet((uint16_t)(730U + index), index);
  AULA_CHECK(delivered == 1U);
  close_context();
}

static void test_restarted_fragment_recovers(void) {
  open_context();
  stream(1U, 1U, 0U, 0U);
  AULA_CHECK_STATUS(fragment(11U, 1U, 5, 1, 0, 0), AULA_STATUS_AGAIN);
  /* The sender starts the picture over. */
  AULA_CHECK_STATUS(fragment(12U, 1U, 5, 1, 0, 0), AULA_STATUS_AGAIN);
  (void)fragment(13U, 1U, 5, 0, 1, 1);
  AULA_CHECK(delivered == 2U);
  close_context();
}

/* Sends one datagram as it is. */
static aula_status push_raw(const uint8_t *data, size_t length) {
  aula_status status = aula_rtsp_native_push_video(context, (aula_bytes){data, length});
  take_frames();
  return status;
}

static void test_single_bad_packets_are_dropped(void) {
  static const uint8_t junk[] = {0x00U, 0x01U, 0x02U};
  uint8_t foreign[16] = {0x80U, 97U};
  unsigned int index;
  open_context();
  stream(1000U, 30U, 0U, 0U);
  AULA_CHECK(delivered == 30U);
  /* No RTP at all, as a forged datagram would be. */
  AULA_CHECK_STATUS(push_raw(junk, sizeof(junk)), AULA_STATUS_AGAIN);
  /* Another payload type in the middle of a picture leaves the picture whole. */
  for (index = 300U; index < 305U; ++index) send_packet((uint16_t)(1000U + index), index);
  foreign[2] = (uint8_t)(1305U >> 8);
  foreign[3] = (uint8_t)(1305U & 0xffU);
  foreign[11] = (uint8_t)ssrc;
  AULA_CHECK_STATUS(push_raw(foreign, sizeof(foreign)), AULA_STATUS_AGAIN);
  for (index = 305U; index < 310U; ++index) send_packet((uint16_t)(1001U + index), index);
  AULA_CHECK(delivered == 31U);
  AULA_CHECK(delivered_in_order);
  close_context();
}

static void test_only_bad_packets_end_the_stream(void) {
  static const uint8_t junk[] = {0x00U, 0x01U, 0x02U};
  unsigned int index;
  open_context();
  for (index = 0U; index < 50U; ++index)
    AULA_CHECK_STATUS(push_raw(junk, sizeof(junk)), AULA_STATUS_AGAIN);
  /* One good packet starts the count again. */
  AULA_CHECK_STATUS(push(1000U, 0U, 0, sps, sizeof(sps)), AULA_STATUS_AGAIN);
  for (index = 0U; index < 50U; ++index)
    AULA_CHECK_STATUS(push_raw(junk, sizeof(junk)), AULA_STATUS_AGAIN);
  AULA_CHECK(push_raw(junk, sizeof(junk)) != AULA_STATUS_AGAIN);
  close_context();
}

/* A keyframe of 125 bytes; returns the first status that is not AGAIN. */
static aula_status large_picture(uint16_t sequence, uint32_t frame) {
  aula_status status = AULA_STATUS_AGAIN;
  unsigned int index;
  for (index = 0U; index < 20U && status == AULA_STATUS_AGAIN; ++index)
    status = fragment((uint16_t)(sequence + index), frame, 5, index == 0U,
                      index == 19U, index == 19U);
  return status;
}

/* Every picture is larger than allowed, which only one packet of it shows. */
static void test_only_bad_pictures_end_the_stream(void) {
  uint32_t frame;
  open_context();
  context->maximum_access_unit_bytes = 100U;
  for (frame = 0U; frame < 40U; ++frame)
    AULA_CHECK_STATUS(large_picture((uint16_t)(frame * 20U), frame), AULA_STATUS_AGAIN);
  /* One whole picture starts the count again. */
  stream(800U, 1U, 0U, 0U);
  AULA_CHECK(delivered == 1U);
  for (frame = 0U; frame < 50U; ++frame)
    AULA_CHECK_STATUS(large_picture((uint16_t)(810U + frame * 20U), 41U + frame),
                      AULA_STATUS_AGAIN);
  AULA_CHECK_STATUS(large_picture((uint16_t)(810U + frame * 20U), 41U + frame),
                    AULA_STATUS_LIMIT_EXCEEDED);
  close_context();
}

/* The offer has promised the peer another profile. */
static void test_wrong_profile_in_the_stream_is_final(void) {
  aula_status status = AULA_STATUS_AGAIN;
  uint32_t index;
  open_context();
  context->expected_h264_present = 1;
  (void)snprintf(context->expected_h264.profile_level_id,
                 sizeof(context->expected_h264.profile_level_id), "640028");
  for (index = 0U; index < FRAME_PACKETS && status == AULA_STATUS_AGAIN; ++index) {
    if (index == 0U) status = push(1000U, 0U, 0, sps, sizeof(sps));
    else if (index == 1U) status = push(1001U, 0U, 0, pps, sizeof(pps));
    else status = fragment((uint16_t)(1000U + index), 0U, 5, index == 2U,
                           index == FRAME_PACKETS - 1U, index == FRAME_PACKETS - 1U);
  }
  AULA_CHECK_STATUS(status, AULA_STATUS_INVALID_DATA);
  AULA_CHECK(context->stream_changed != 0);
  close_context();
}

static void test_new_ssrc_restarts_the_stream(void) {
  uint32_t index;
  open_context();
  stream(30000U, 2U, 0U, 0U);
  AULA_CHECK(delivered == 2U);
  /* The encoder restarts: new SSRC, earlier sequence numbers, and it happens
   * to begin with a dependent picture. */
  ssrc = 8U;
  delivered = 0U;
  delivered_frame = 0U;
  for (index = 10U; index < 20U; ++index)
    send_packet((uint16_t)(100U + index), index);
  AULA_CHECK(delivered == 0U);
  for (index = 300U; index < 320U; ++index)
    send_packet((uint16_t)(index - 180U), index);
  AULA_CHECK(delivered == 2U);
  close_context();
}

static int has_nal(uint8_t type) {
  aula_h264_annexb_iterator iterator;
  aula_h264_nal nal;
  int count = 0;
  if (aula_h264_annexb_iterator_init(&iterator,
          (aula_bytes){context->video, context->video_length},
          ACCESS_UNIT_BYTES) != AULA_STATUS_OK) return -1;
  while (aula_h264_annexb_iterator_next(&iterator, &nal) == AULA_STATUS_OK)
    if (nal.type == type) ++count;
  return count;
}

static void test_parameter_sets_only_on_keyframes_that_lack_them(void) {
  open_context();
  /* A keyframe that brings its own sets keeps them once. */
  stream(1000U, 1U, 0U, 0U);
  AULA_CHECK(delivered == 1U);
  AULA_CHECK(has_nal(7U) == 1 && has_nal(8U) == 1 && has_nal(5U) == 1);
  /* A dependent picture gets none. */
  {
    uint32_t index;
    for (index = 10U; index < 20U; ++index)
      send_packet((uint16_t)(1000U + index), index);
  }
  AULA_CHECK(delivered == 2U);
  AULA_CHECK(has_nal(7U) == 0 && has_nal(8U) == 0 && has_nal(1U) == 1);
  /* A keyframe without them gets the cached ones. */
  (void)fragment(1020U, 2U, 5, 1, 0, 0);
  (void)fragment(1021U, 2U, 5, 0, 1, 1);
  AULA_CHECK(delivered == 3U);
  AULA_CHECK(has_nal(7U) == 1 && has_nal(8U) == 1 && has_nal(5U) == 1);
  close_context();
}

int main(void) {
  test_one_loss_recovers_from_full_buffer();
  test_expired_wait_continues_at_next_packet();
  test_order_across_sequence_wrap();
  test_orphan_slice_end_is_dropped();
  test_keyframe_without_a_slice_is_dropped();
  test_joining_at_a_second_slice();
  test_sequence_restart_with_the_same_ssrc();
  test_stray_packet_far_ahead();
  test_restarted_fragment_recovers();
  test_single_bad_packets_are_dropped();
  test_only_bad_packets_end_the_stream();
  test_only_bad_pictures_end_the_stream();
  test_wrong_profile_in_the_stream_is_final();
  test_new_ssrc_restarts_the_stream();
  test_parameter_sets_only_on_keyframes_that_lack_them();
  return aula_test_result("test_rtsp_reorder");
}
