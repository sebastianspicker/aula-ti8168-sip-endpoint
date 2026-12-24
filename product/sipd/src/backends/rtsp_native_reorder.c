#include "rtsp_private.h"
#include "aula_sipd/media_aac.h"
#include "aula_sipd/rtp.h"
#include "../media/h264_profile_private.h"

#include <string.h>

typedef aula_status (*native_rtp_handler)(native_context *context,
                                           aula_bytes bytes);

static aula_status native_observe_h264_nal(
    native_context *context, const aula_h264_nal *nal,
    char discovered_profile[7], int *idr) {
  char profile_level_id[7];
  if (aula_h264_parameter_sets_update(&context->parameter_sets, nal) !=
      AULA_STATUS_OK) return AULA_STATUS_INVALID_DATA;
  if (nal->type == 7U) {
    if (aula_h264_profile_level_id(&context->parameter_sets,
                                    profile_level_id) != AULA_STATUS_OK ||
        !aula_h264_profile_level_id_valid(profile_level_id))
      return AULA_STATUS_INVALID_DATA;
    if (context->expected_h264_present != 0 &&
        !aula_h264_profile_level_id_compatible(
            context->expected_h264.profile_level_id, profile_level_id)) {
      context->stream_changed = 1;
      return AULA_STATUS_INVALID_DATA;
    }
    if (context->discovery_only != 0)
      /* nosemgrep */ /* Flawfinder: ignore - length bounded */
      (void)memcpy(discovered_profile, profile_level_id, 7U);
  }
  if (nal->is_idr != 0) *idr = 1;
  return AULA_STATUS_OK;
}

static aula_status native_complete_h264_discovery(
    native_context *context, const char discovered_profile[7]) {
  if (context->discovery_only == 0 || discovered_profile[0] == '\0')
    return AULA_STATUS_AGAIN;
  /* nosemgrep */ /* Flawfinder: ignore - length bounded */
  (void)memcpy(context->discovered_h264.profile_level_id,
               discovered_profile, 7U);
  context->discovery_complete = 1;
  context->assembly_length = 0U;
  return AULA_STATUS_OK;
}

static aula_status native_reset_video_assembly(native_context *context) {
  aula_status status;
  aula_h264_depacketizer_destroy(context->depacketizer);
  context->depacketizer = NULL;
  context->assembly_length = 0U;
  context->video_synchronized = 0;
  status = aula_h264_depacketizer_create(context->maximum_access_unit_bytes,
                                           &context->depacketizer);
  return status;
}

static int native_h264_fu_start(const aula_rtp_packet *packet) {
  return packet->payload.length >= 3U &&
      (packet->payload.data[0] & 0x80U) == 0U &&
      (packet->payload.data[0] & 0x1fU) == 28U &&
      (packet->payload.data[1] & 0x80U) != 0U &&
      (packet->payload.data[1] & 0x1fU) != 0U;
}

static int native_h264_orphan_fragment(const aula_rtp_packet *packet) {
  int end;
  if (packet->payload.length < 3U ||
      (packet->payload.data[0] & 0x80U) != 0U ||
      (packet->payload.data[0] & 0x1fU) != 28U ||
      (packet->payload.data[1] & 0x80U) != 0U ||
      (packet->payload.data[1] & 0x1fU) == 0U) return 0;
  end = (packet->payload.data[1] & 0x40U) != 0U;
  /* A slice may end before its picture does, so an end needs no marker. */
  return end || packet->header.marker == 0U;
}

static aula_status native_finish_video(native_context *context,
                                        uint32_t timestamp) {
  aula_h264_annexb_iterator iterator;
  aula_h264_nal nal;
  aula_status status;
  size_t required;
  uint32_t parameter_generation = context->parameter_sets.generation;
  char discovered_profile[7] = {0};
  int idr = 0;
  int sps_present = 0;
  int pps_present = 0;
  if (context->assembly_length == 0U || aula_h264_annexb_iterator_init(
          &iterator, (aula_bytes){context->assembly, context->assembly_length},
          context->maximum_access_unit_bytes) != AULA_STATUS_OK) {
    return AULA_STATUS_INVALID_DATA;
  }
  for (;;) {
    status = aula_h264_annexb_iterator_next(&iterator, &nal);
    if (status == AULA_STATUS_END) break;
    if (status != AULA_STATUS_OK) return AULA_STATUS_INVALID_DATA;
    if (nal.type == 7U) sps_present = 1;
    if (nal.type == 8U) pps_present = 1;
    status = native_observe_h264_nal(context, &nal, discovered_profile, &idr);
    if (context->parameter_sets.generation != parameter_generation) {
      context->video_synchronized = 0;
    }
    if (status != AULA_STATUS_OK) return AULA_STATUS_INVALID_DATA;
  }
  status = native_complete_h264_discovery(context, discovered_profile);
  if (status == AULA_STATUS_OK) return status;
  if ((idr != 0 && aula_h264_can_transmit_access_unit(
          &context->parameter_sets, 1) == 0) ||
      (idr == 0 && context->video_synchronized == 0)) {
    context->assembly_length = 0U;
    context->health.frames_dropped++;
    return AULA_STATUS_AGAIN;
  }
  if (idr != 0) context->video_synchronized = 1;
  if (idr != 0 && (sps_present == 0 || pps_present == 0)) {
    required = 8U + context->parameter_sets.sps_length +
        context->parameter_sets.pps_length + context->assembly_length;
    if (required > context->maximum_access_unit_bytes) return AULA_STATUS_LIMIT_EXCEEDED;
    /* nosemgrep */ /* Flawfinder: ignore - length bounded */
    (void)memcpy(context->video, "\x00\x00\x00\x01", 4U);
    /* nosemgrep */ /* Flawfinder: ignore - length bounded */
    (void)memcpy(context->video + 4U, context->parameter_sets.sps,
                 context->parameter_sets.sps_length);
    /* nosemgrep */ /* Flawfinder: ignore - length bounded */
    (void)memcpy(context->video + 4U + context->parameter_sets.sps_length,
                 "\x00\x00\x00\x01", 4U);
    /* nosemgrep */ /* Flawfinder: ignore - length bounded */
    (void)memcpy(context->video + 8U + context->parameter_sets.sps_length,
                 context->parameter_sets.pps, context->parameter_sets.pps_length);
    /* nosemgrep */ /* Flawfinder: ignore - length bounded */
    (void)memcpy(context->video + 8U + context->parameter_sets.sps_length +
                     context->parameter_sets.pps_length,
                 context->assembly, context->assembly_length);
  } else {
    required = context->assembly_length;
    /* nosemgrep */ /* Flawfinder: ignore - length bounded */
    (void)memcpy(context->video, context->assembly, context->assembly_length);
  }
  context->video_length = required;
  context->video_pts_ns = (uint64_t)timestamp * UINT64_C(1000000000) /
      UINT64_C(90000);
  context->video_keyframe = idr;
  context->video_ready = 1;
  context->assembly_length = 0U;
  return AULA_STATUS_OK;
}

static aula_status native_handle_video(native_context *context,
                                        aula_bytes bytes) {
  aula_rtp_packet packet;
  aula_mutable_bytes output;
  int complete = 0;
  int retried = 0;
  aula_status status = aula_rtp_parse(bytes, &packet);
  if (status != AULA_STATUS_OK) return status;
  if (context->video_dropping != 0) {
    context->video_dropping = packet.header.marker == 0U;
    return AULA_STATUS_AGAIN;
  }
  /* A keyframe that misses a slice must not pass for a whole one. */
  if (context->video_gap != 0 &&
      aula_h264_payload_begins_picture(packet.payload) == 0) {
    context->video_gap = 0;
    context->video_dropping = packet.header.marker == 0U;
    context->health.frames_dropped++;
    return AULA_STATUS_AGAIN;
  }
  context->video_gap = 0;
  /* The buffer has seen to the order. Counting anew hides the numbers that
   * packets of other payload types have used up. */
  packet.header.sequence_number = context->video_position++;
retry:
  output.data = context->assembly + context->assembly_length;
  output.capacity = context->maximum_access_unit_bytes - context->assembly_length;
  output.length = 0U;
  status = aula_h264_depacketizer_push(context->depacketizer, &packet, &output,
                                         &complete);
  if (status == AULA_STATUS_INVALID_DATA && retried == 0 &&
      native_h264_fu_start(&packet) != 0) {
    status = native_reset_video_assembly(context);
    if (status != AULA_STATUS_OK) return status;
    context->health.frames_dropped++;
    retried = 1;
    goto retry;
  }
  if (status == AULA_STATUS_INVALID_DATA &&
      native_h264_orphan_fragment(&packet) != 0) {
    context->assembly_length = 0U;
    context->video_synchronized = 0;
    context->health.frames_dropped++;
    return AULA_STATUS_AGAIN;
  }
  if (status != AULA_STATUS_OK) return status;
  context->assembly_length += output.length;
  return complete != 0 ? native_finish_video(context, packet.header.timestamp) :
      AULA_STATUS_AGAIN;
}

static aula_status native_handle_audio(native_context *context,
                                        aula_bytes bytes) {
  aula_rtp_packet packet;
  aula_mutable_bytes output = {context->pcm, context->maximum_pcm_frame_bytes, 0U};
  aula_bytes access_unit;
  aula_status status = aula_rtp_parse(bytes, &packet);
  if (status != AULA_STATUS_OK) return status;
  if (packet.payload.length < 4U) return AULA_STATUS_INVALID_DATA;
  status = aula_rtsp_aac_au_from_payload(packet.payload, &access_unit);
  if (status != AULA_STATUS_OK) return status;
  if (context->discovery_only != 0) return AULA_STATUS_AGAIN;
  status = aula_aac_decoder_decode(context->aac_decoder, access_unit, &output);
  if (status != AULA_STATUS_OK) return status;
  context->pcm_length = output.length;
  context->audio_pts_ns = (uint64_t)packet.header.timestamp * UINT64_C(1000000000) /
      (context->aac.sample_rate == 0U ? 8000U : context->aac.sample_rate);
  context->audio_ready = 1;
  return AULA_STATUS_OK;
}

void aula_rtsp_native_clear_reorder(native_reorder_state *state) {
  if (state != NULL) (void)memset(state, 0, sizeof(*state));
}

static aula_status native_reorder_drop_gap(native_context *context,
                                            native_rtp_handler handler) {
  if (handler != native_handle_video) return AULA_STATUS_OK;
  context->video_gap = 1;
  context->video_dropping = 0;
  return native_reset_video_assembly(context);
}

/* A single packet that cannot be decoded is dropped, whatever sent it. Only a
 * whole row of them is an error of the stream. */
static aula_status native_drop_bad_packet(native_context *context,
                                          native_reorder_state *state,
                                          aula_status status) {
  context->health.frames_dropped++;
  return ++state->bad_packets > AULA_RTSP_NATIVE_MAX_BAD_PACKETS ? status :
      AULA_STATUS_AGAIN;
}

static int native_payload_is_foreign(const native_context *context,
                                     native_rtp_handler handler,
                                     aula_bytes bytes) {
  return (bytes.data[1] & 0x7fU) != (handler == native_handle_video ?
      context->h264_payload_type : context->aac_payload_type);
}

/* `bytes` has already passed aula_rtp_parse(). */
static aula_status native_handle_packet(native_context *context,
                                        native_reorder_state *state,
                                        native_rtp_handler handler,
                                        aula_bytes bytes) {
  aula_status status;
  /* It takes a sequence number, but it is no part of a picture. */
  if (native_payload_is_foreign(context, handler, bytes) != 0)
    return native_drop_bad_packet(context, state, AULA_STATUS_INVALID_DATA);
  status = handler(context, bytes);
  if (status == AULA_STATUS_OK) state->bad_since_frame = 0U;
  if (status == AULA_STATUS_OK || status == AULA_STATUS_AGAIN) {
    state->bad_packets = 0U;
    return status;
  }
  if (context->stream_changed != 0 ||
      (status != AULA_STATUS_INVALID_DATA && status != AULA_STATUS_UNSUPPORTED &&
       status != AULA_STATUS_LIMIT_EXCEEDED)) return status;
  /* One packet can spoil a picture while all others look good. */
  if (++state->bad_since_frame > AULA_RTSP_NATIVE_MAX_BAD_PACKETS) return status;
  status = native_drop_bad_packet(context, state, status);
  if (status == AULA_STATUS_AGAIN &&
      native_reorder_drop_gap(context, handler) != AULA_STATUS_OK)
    return AULA_STATUS_INTERNAL_ERROR;
  return status;
}

static int native_sequence_after(uint16_t sequence, uint16_t expected) {
  return (int16_t)(sequence - expected) > 0;
}

static native_reorder_packet *native_reorder_find(native_reorder_state *state,
                                                   uint16_t sequence) {
  size_t index;
  for (index = 0U; index < AULA_RTSP_NATIVE_MAX_REORDER_PACKETS; ++index) {
    if (state->packets[index].occupied != 0 &&
        state->packets[index].sequence == sequence) return &state->packets[index];
  }
  return NULL;
}

static native_reorder_packet *native_reorder_slot(native_reorder_state *state) {
  size_t index;
  for (index = 0U; index < AULA_RTSP_NATIVE_MAX_REORDER_PACKETS; ++index) {
    if (state->packets[index].occupied == 0) return &state->packets[index];
  }
  return NULL;
}

static native_reorder_packet *native_reorder_next(native_reorder_state *state) {
  native_reorder_packet *next = NULL;
  uint16_t next_distance = 0U;
  size_t index;
  for (index = 0U; index < AULA_RTSP_NATIVE_MAX_REORDER_PACKETS; ++index) {
    uint16_t distance;
    if (state->packets[index].occupied == 0) continue;
    distance = (uint16_t)(state->packets[index].sequence -
                          state->expected_sequence);
    if (next == NULL || distance < next_distance) {
      next = &state->packets[index];
      next_distance = distance;
    }
  }
  return next;
}

static int native_reorder_has_packets(const native_reorder_state *state) {
  size_t index;
  for (index = 0U; index < AULA_RTSP_NATIVE_MAX_REORDER_PACKETS; ++index) {
    if (state->packets[index].occupied != 0) return 1;
  }
  return 0;
}

static void native_reorder_update_gap(native_reorder_state *state,
                                      uint64_t now_ns) {
  if (native_reorder_has_packets(state) == 0 ||
      native_reorder_find(state, state->expected_sequence) != NULL) {
    state->gap_started_ns = 0U;
  } else if (state->gap_started_ns == 0U) {
    state->gap_started_ns = now_ns;
  }
}

static aula_status native_reorder_drain(native_context *context,
                                         native_reorder_state *state,
                                         native_rtp_handler handler) {
  aula_status status = AULA_STATUS_AGAIN;
  for (;;) {
    native_reorder_packet *packet = native_reorder_find(state, state->expected_sequence);
    if (packet == NULL) return status;
    status = native_handle_packet(context, state, handler,
                                  (aula_bytes){packet->data, packet->length});
    packet->occupied = 0;
    state->expected_sequence = (uint16_t)(state->expected_sequence + 1U);
    if (status != AULA_STATUS_OK && status != AULA_STATUS_AGAIN) return status;
    if (status == AULA_STATUS_OK) return status;
  }
}

static aula_status native_reorder_expected(native_context *context,
                                            native_reorder_state *state,
                                            native_rtp_handler handler,
                                            aula_bytes bytes,
                                            uint64_t now_ns) {
  aula_status status = native_handle_packet(context, state, handler, bytes);
  aula_status drained;
  state->expected_sequence = (uint16_t)(state->expected_sequence + 1U);
  state->gap_started_ns = 0U;
  if (status != AULA_STATUS_OK && status != AULA_STATUS_AGAIN) return status;
  if (status == AULA_STATUS_OK) {
    native_reorder_update_gap(state, now_ns);
    return status;
  }
  drained = native_reorder_drain(context, state, handler);
  native_reorder_update_gap(state, now_ns);
  return drained == AULA_STATUS_AGAIN ? status : drained;
}

/* Gives up on the missing packets and continues with the next stored one.
 * The pictures they belonged to are lost. */
static aula_status native_reorder_skip_gap(native_context *context,
                                            native_reorder_state *state,
                                            native_rtp_handler handler) {
  native_reorder_packet *next = native_reorder_next(state);
  aula_status status;
  if (next == NULL || next->sequence == state->expected_sequence)
    return AULA_STATUS_OK;
  context->health.frames_dropped++;
  status = native_reorder_drop_gap(context, handler);
  if (status != AULA_STATUS_OK) return status;
  state->expected_sequence = next->sequence;
  return AULA_STATUS_OK;
}

static aula_status native_reorder_expire(native_context *context,
                                          native_reorder_state *state,
                                          native_rtp_handler handler,
                                          uint64_t now_ns) {
  uint64_t maximum_gap_ns;
  aula_status status;
  status = native_reorder_drain(context, state, handler);
  native_reorder_update_gap(state, now_ns);
  if (status != AULA_STATUS_AGAIN) return status;
  if (native_reorder_has_packets(state) == 0 || state->gap_started_ns == 0U) {
    return AULA_STATUS_AGAIN;
  }
  if (now_ns < state->gap_started_ns) {
    state->gap_started_ns = now_ns;
    return AULA_STATUS_AGAIN;
  }
  maximum_gap_ns = (uint64_t)context->jitter_max_ms * UINT64_C(1000000);
  if (maximum_gap_ns != 0U &&
      now_ns - state->gap_started_ns < maximum_gap_ns) {
    return AULA_STATUS_AGAIN;
  }
  status = native_reorder_skip_gap(context, state, handler);
  if (status != AULA_STATUS_OK) return status;
  state->gap_started_ns = now_ns;
  status = native_reorder_drain(context, state, handler);
  native_reorder_update_gap(state, now_ns);
  return status;
}

static aula_status native_reorder_queue(native_context *context,
                                         native_reorder_state *state,
                                         native_rtp_handler handler,
                                         const aula_rtp_packet *parsed,
                                         aula_bytes bytes, uint64_t now_ns) {
  native_reorder_packet *slot;
  aula_status drained = AULA_STATUS_AGAIN;
  aula_status status;
  if (native_reorder_find(state, parsed->header.sequence_number) != NULL) {
    context->health.frames_dropped++;
    return AULA_STATUS_AGAIN;
  }
  slot = native_reorder_slot(state);
  if (slot == NULL) {
    /* A full buffer ends the wait like an expired deadline. */
    native_reorder_packet *next = native_reorder_next(state);
    if ((uint16_t)(parsed->header.sequence_number - state->expected_sequence) <
        (uint16_t)(next->sequence - state->expected_sequence)) {
      /* The new packet is itself the next one after the gap. */
      context->health.frames_dropped++;
      status = native_reorder_drop_gap(context, handler);
      if (status != AULA_STATUS_OK) return status;
      state->expected_sequence = parsed->header.sequence_number;
      return native_reorder_expected(context, state, handler, bytes, now_ns);
    }
    status = native_reorder_skip_gap(context, state, handler);
    if (status != AULA_STATUS_OK) return status;
    drained = native_reorder_drain(context, state, handler);
    if (drained != AULA_STATUS_OK && drained != AULA_STATUS_AGAIN)
      return drained;
    state->gap_started_ns = 0U;
    slot = native_reorder_slot(state);
    if (slot == NULL) {
      context->health.frames_dropped++;
      return drained;
    }
  }
  /* nosemgrep */ /* Flawfinder: ignore - length bounded */
  (void)memcpy(slot->data, bytes.data, bytes.length);
  slot->length = bytes.length;
  slot->sequence = parsed->header.sequence_number;
  slot->occupied = 1;
  if (drained == AULA_STATUS_OK) {
    native_reorder_update_gap(state, now_ns);
    return drained;
  }
  return native_reorder_expire(context, state, handler, now_ns);
}

aula_status aula_rtsp_native_expire_reorder(native_context *context) {
  uint64_t now_ns = 0U;
  aula_status video_status;
  aula_status audio_status;
  if (context == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  if (aula_platform_monotonic_now(&now_ns) != AULA_STATUS_OK) {
    return AULA_STATUS_IO_ERROR;
  }
  video_status = context->video_ready != 0 ? AULA_STATUS_AGAIN :
      native_reorder_expire(context, &context->video_reorder,
                            native_handle_video, now_ns);
  if (video_status != AULA_STATUS_OK && video_status != AULA_STATUS_AGAIN) {
    return video_status;
  }
  audio_status = context->audio_ready != 0 ? AULA_STATUS_AGAIN :
      native_reorder_expire(context, &context->audio_reorder,
                            native_handle_audio, now_ns);
  if (audio_status != AULA_STATUS_OK && audio_status != AULA_STATUS_AGAIN) {
    return audio_status;
  }
  return video_status == AULA_STATUS_OK || audio_status == AULA_STATUS_OK ?
      AULA_STATUS_OK : AULA_STATUS_AGAIN;
}

/* RFC 3550 A.1: two packets in a row from far behind are a sender that has
 * started over with the same SSRC, not late duplicates. */
static int native_reorder_restarted(native_reorder_state *state,
                                    uint16_t sequence) {
  int restarted = state->restart_suspected != 0 &&
      sequence == state->restart_sequence;
  state->restart_suspected = (uint16_t)(state->expected_sequence - sequence) >
      AULA_RTSP_NATIVE_MAX_LATE_PACKETS;
  state->restart_sequence = (uint16_t)(sequence + 1U);
  return restarted;
}

static aula_status native_reorder_push(native_context *context,
                                        native_reorder_state *state,
                                        native_rtp_handler handler,
                                        aula_bytes bytes) {
  aula_rtp_packet parsed;
  aula_status status;
  uint64_t now_ns = 0U;
  if (context == NULL || bytes.data == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  status = aula_rtp_parse(bytes, &parsed);
  if (status != AULA_STATUS_OK)
    return native_drop_bad_packet(context, state, status);
  (void)aula_platform_monotonic_now(&now_ns);
  if (state->expected_valid != 0 &&
      (parsed.header.ssrc != state->ssrc ||
       (native_sequence_after(parsed.header.sequence_number,
                              state->expected_sequence) == 0 &&
        parsed.header.sequence_number != state->expected_sequence &&
        native_reorder_restarted(state, parsed.header.sequence_number)))) {
    /* The sender restarted: its sequence numbers start over. */
    aula_rtsp_native_clear_reorder(state);
  }
  if (state->expected_valid == 0) {
    status = native_reorder_drop_gap(context, handler);
    if (status != AULA_STATUS_OK) return status;
    state->expected_valid = 1;
    state->ssrc = parsed.header.ssrc;
    state->expected_sequence = parsed.header.sequence_number;
  }
  if (parsed.header.sequence_number == state->expected_sequence) return
      native_reorder_expected(context, state, handler, bytes, now_ns);
  if (native_sequence_after(parsed.header.sequence_number,
                            state->expected_sequence) == 0) {
    context->health.frames_dropped++;
    return AULA_STATUS_AGAIN;
  }
  return native_reorder_queue(context, state, handler, &parsed, bytes, now_ns);
}

aula_status aula_rtsp_native_push_video(native_context *context,
                                          aula_bytes bytes) {
  return native_reorder_push(context, &context->video_reorder, native_handle_video,
                             bytes);
}

aula_status aula_rtsp_native_push_audio(native_context *context,
                                          aula_bytes bytes) {
  return native_reorder_push(context, &context->audio_reorder, native_handle_audio,
                             bytes);
}

aula_status aula_rtsp_aac_au_from_payload(aula_bytes payload,
                                             aula_bytes *out_access_unit) {
  uint16_t au_headers_length;
  uint16_t au_header;
  size_t access_unit_length;
  if (payload.data == NULL || out_access_unit == NULL || payload.length < 4U) {
    return AULA_STATUS_INVALID_ARGUMENT;
  }
  au_headers_length = (uint16_t)(((uint16_t)payload.data[0] << 8U) |
                                 payload.data[1]);
  if (au_headers_length != 16U) return AULA_STATUS_UNSUPPORTED;
  au_header = (uint16_t)(((uint16_t)payload.data[2] << 8U) | payload.data[3]);
  if ((au_header & 7U) != 0U) return AULA_STATUS_UNSUPPORTED;
  access_unit_length = (size_t)(au_header >> 3U);
  if (access_unit_length == 0U || access_unit_length != payload.length - 4U ||
      access_unit_length > AULA_SIPD_MAX_AUDIO_FRAME_BYTES) {
    return AULA_STATUS_INVALID_DATA;
  }
  out_access_unit->data = payload.data + 4U;
  out_access_unit->length = access_unit_length;
  return AULA_STATUS_OK;
}
