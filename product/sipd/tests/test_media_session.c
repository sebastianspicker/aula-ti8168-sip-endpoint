/* Runs a complete media session in one process: a fake backend and renderer
 * on the inside, loopback UDP sockets as the peer on the outside. */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#endif
#include "media/session_private.h"
#include "aula_sipd/platform.h"
#include "aula_test.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PEER_VIDEO_SSRC UINT32_C(0x1111)
#define PEER_AUDIO_SSRC UINT32_C(0x2222)

typedef struct fake_source {
  uint8_t video[200000];
  size_t video_length;
  uint64_t video_pts_ns;
  int video_ready;
  int audio_on;
  uint64_t audio_next_ns;
  uint8_t pcm[320];
} fake_source;

typedef struct fake_sink {
  aula_status audio_status;
  aula_status video_status;
  unsigned int audio_frames;
  unsigned int video_frames;
} fake_sink;

typedef struct fake_peer {
  int video_rtp;
  int video_rtcp;
  int audio_rtp;
  int audio_rtcp;
  struct sockaddr_in to_video;
  struct sockaddr_in to_video_rtcp;
  struct sockaddr_in to_audio;
  struct sockaddr_in to_audio_rtcp;
} fake_peer;

static fake_source source;
static fake_sink sink;
static aula_backend_config backend_config;
static const uint8_t loopback[4] = {127U, 0U, 0U, 1U};

static uint64_t now_ns(void) {
  uint64_t now = 0U;
  (void)aula_platform_monotonic_now(&now);
  return now;
}

/* Fake backend. */
static aula_status backend_open(aula_media_backend *backend,
                                const aula_backend_config *config) {
  (void)backend; (void)config;
  return AULA_STATUS_OK;
}
static aula_status backend_simple(aula_media_backend *backend) {
  (void)backend;
  return AULA_STATUS_OK;
}
static aula_status backend_video(aula_media_backend *backend, aula_deadline deadline,
                                 aula_media_frame *frame) {
  (void)backend; (void)deadline;
  if (source.video_ready == 0) return AULA_STATUS_AGAIN;
  source.video_ready = 0;
  frame->kind = AULA_MEDIA_VIDEO_H264_ANNEX_B;
  frame->data = (aula_bytes){source.video, source.video_length};
  frame->pts_ns = source.video_pts_ns;
  return AULA_STATUS_OK;
}
static aula_status backend_audio(aula_media_backend *backend, aula_deadline deadline,
                                 aula_media_frame *frame) {
  (void)backend; (void)deadline;
  if (source.audio_on == 0) return AULA_STATUS_AGAIN;
  if (source.audio_next_ns == 0U) source.audio_next_ns = now_ns();
  if (now_ns() < source.audio_next_ns) return AULA_STATUS_AGAIN;
  source.audio_next_ns += UINT64_C(20000000);
  frame->kind = AULA_MEDIA_AUDIO_PCM_S16LE;
  frame->data = (aula_bytes){source.pcm, sizeof(source.pcm)};
  frame->sample_rate = 8000U;
  frame->channels = 1U;
  return AULA_STATUS_OK;
}
static aula_status backend_keyframe(aula_media_backend *backend) {
  (void)backend;
  return AULA_STATUS_UNSUPPORTED;
}
static aula_status backend_health(const aula_media_backend *backend,
                                  aula_media_health *health) {
  (void)backend;
  (void)memset(health, 0, sizeof(*health));
  return AULA_STATUS_OK;
}
static void backend_close(aula_media_backend *backend) {
  backend->vtable = NULL;
  backend->context = NULL;
}
static const aula_media_backend_vtable backend_vtable = {
    backend_open, backend_simple, backend_video, backend_audio,
    backend_keyframe, backend_health, backend_simple, backend_close};

/* Fake renderer. */
static aula_status renderer_reserve(aula_media_renderer *renderer, uint32_t capabilities) {
  (void)renderer; (void)capabilities;
  return AULA_STATUS_OK;
}
static aula_status renderer_start(aula_media_renderer *renderer) {
  (void)renderer;
  return AULA_STATUS_OK;
}
static aula_status renderer_render(aula_media_renderer *renderer,
                                   const aula_media_frame *frame) {
  (void)renderer;
  if (frame->kind == AULA_MEDIA_AUDIO_PCM_S16LE) {
    ++sink.audio_frames;
    return sink.audio_status;
  }
  ++sink.video_frames;
  return sink.video_status;
}
static aula_status renderer_health(const aula_media_renderer *renderer,
                                   aula_media_renderer_health *health) {
  (void)renderer;
  (void)memset(health, 0, sizeof(*health));
  health->healthy = 1;
  return AULA_STATUS_OK;
}
static void renderer_done(aula_media_renderer *renderer) { (void)renderer; }
static const aula_media_renderer_vtable renderer_vtable = {
    renderer_reserve, renderer_start, renderer_render,
    renderer_health, renderer_done, renderer_done};
static aula_media_renderer renderer = {&renderer_vtable, &renderer};

static struct sockaddr_in loopback_address(uint16_t port) {
  struct sockaddr_in address;
  (void)memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(port);
  return address;
}

static int bound_socket(uint16_t port) {
  int receive_bytes = 1 << 20;
  struct sockaddr_in address = loopback_address(port);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_bytes, sizeof(receive_bytes));
  if (bind(fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
    (void)close(fd);
    return -1;
  }
  (void)fcntl(fd, F_SETFL, O_NONBLOCK);
  return fd;
}

/* RTP takes an even port and RTCP the next one, as the daemon requires. */
static uint16_t peer_sockets(int *rtp, int *rtcp) {
  static uint16_t next = 42000U;
  while (next < 48000U) {
    uint16_t port = next;
    next = (uint16_t)(next + 2U);
    *rtp = bound_socket(port);
    if (*rtp < 0) continue;
    *rtcp = bound_socket((uint16_t)(port + 1U));
    if (*rtcp >= 0) return port;
    (void)close(*rtp);
  }
  (void)fprintf(stderr, "no loopback ports for the test peer\n");
  exit(EXIT_FAILURE);
}

static aula_status allow_target(void *context, const char *address, uint16_t port,
                                int rtcp) {
  (void)context; (void)address; (void)port; (void)rtcp;
  return AULA_STATUS_OK;
}

static void must(aula_status status, const char *step) {
  if (status == AULA_STATUS_OK) return;
  (void)fprintf(stderr, "session setup: %s returned %d\n", step, (int)status);
  exit(EXIT_FAILURE);
}

static aula_status negotiate_audio_only(char text[1024], uint16_t audio_port,
                                        const aula_sdp_local_capabilities *reserved,
                                        aula_sdp_negotiated_session **negotiated) {
  aula_sdp_answer_policy policy;
  aula_sdp_session *offer = NULL;
  aula_sdp_session *answer = NULL;
  aula_status status;
  (void)snprintf(text, 1024U,
      "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
      "m=video 0 RTP/AVP 96\r\nm=audio %u RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\n"
      "a=rtcp:%u\r\n", (unsigned int)audio_port, audio_port + 1U);
  (void)memset(&policy, 0, sizeof(policy));
  policy.local_address = "127.0.0.1";
  policy.video_ports = reserved->video.ports;
  policy.audio_ports = reserved->audio.ports;
  policy.video_direction = AULA_SDP_INACTIVE;
  policy.audio_direction = AULA_SDP_SENDRECV;
  policy.allow_pcmu = 1;
  policy.allow_h264_packetization_mode_1 = 1;
  policy.remote_target_authorizer = allow_target;
  status = aula_sdp_parse_offer((aula_bytes){(const uint8_t *)text, strlen(text)}, &offer);
  if (status == AULA_STATUS_OK)
    status = aula_sdp_answer_remote_offer(offer, &policy, &answer, negotiated);
  aula_sdp_session_destroy(answer);
  aula_sdp_session_destroy(offer);
  return status;
}

/* With `video_off` the peer makes the offer, and it has no video. */
static aula_media_session *open_session_with(fake_peer *peer, uint32_t video_queue,
                                             int video_off) {
  static const aula_sdp_codec video_codecs[] = {
      {AULA_SDP_CODEC_H264, 96U, 90000U, 1U,
       "packetization-mode=1;profile-level-id=42e01f"}};
  static const aula_sdp_codec audio_codecs[] = {
      {AULA_SDP_CODEC_PCMU, 0U, 8000U, 1U, NULL},
      {AULA_SDP_CODEC_TELEPHONE_EVENT, 101U, 8000U, 1U, "0-15"}};
  aula_media_session_config config;
  aula_media_session *session = NULL;
  aula_sdp_local_capabilities wanted;
  aula_sdp_local_capabilities reserved;
  aula_sdp_session *offer = NULL;
  aula_sdp_negotiated_session *negotiated = NULL;
  char answer[1024];
  uint16_t video_port;
  uint16_t audio_port;
  (void)memset(&source, 0, sizeof(source));
  (void)memset(&sink, 0, sizeof(sink));
  (void)memset(&backend_config, 0, sizeof(backend_config));
  backend_config.name = "fixture";
  backend_config.maximum_access_unit_bytes = 2097152U;
  backend_config.maximum_pcm_frame_bytes = 4096U;
  (void)memset(&config, 0, sizeof(config));
  config.backend = (aula_media_backend){&backend_vtable, &source};
  config.backend_config = &backend_config;
  config.transport.local_address = loopback;
  config.transport.local_address_length = sizeof(loopback);
  config.transport.minimum_port = 40000U;
  config.transport.maximum_port = 40100U;
  config.advertised_address = "127.0.0.1";
  config.local_cname = "aula-sipd";
  config.rtp_mtu = 1200U;
  config.maximum_video_queue_packets = video_queue;
  config.maximum_audio_queue_packets = 10U;
  config.maximum_queue_bytes = (video_queue + 10U) * 1500U;
  config.maximum_ssrcs = 4U;
  config.report_interval_ms = 5000U;
  config.renderer = &renderer;
  must(aula_media_session_create(&config, &session), "create");
  (void)memset(&wanted, 0, sizeof(wanted));
  wanted.local_address = "127.0.0.1";
  wanted.remote_target_authorizer = allow_target;
  wanted.video = (aula_sdp_media_capabilities){{0U, 0U, 0}, AULA_SDP_SENDRECV,
                                               video_codecs, 1U};
  wanted.audio = (aula_sdp_media_capabilities){{0U, 0U, 0}, AULA_SDP_SENDRECV,
                                               audio_codecs, 2U};
  must(aula_media_session_reserve(session, &wanted, &reserved), "reserve");
  must(aula_sdp_create_initial_offer(&reserved, &offer), "offer");
  aula_sdp_offer_enable_video_feedback(offer, 7U);
  video_port = peer_sockets(&peer->video_rtp, &peer->video_rtcp);
  audio_port = peer_sockets(&peer->audio_rtp, &peer->audio_rtcp);
  (void)snprintf(answer, sizeof(answer),
      "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
      "m=video %u RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
      "a=fmtp:96 packetization-mode=1;profile-level-id=42e01f\r\na=rtcp:%u\r\n"
      "a=rtcp-fb:96 nack\r\na=rtcp-fb:96 nack pli\r\na=sendrecv\r\n"
      "m=audio %u RTP/AVP 0 101\r\na=rtpmap:0 PCMU/8000\r\n"
      "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-15\r\na=rtcp:%u\r\n"
      "a=sendrecv\r\n", (unsigned int)video_port, video_port + 1U,
      (unsigned int)audio_port, audio_port + 1U);
  if (video_off != 0) {
    must(negotiate_audio_only(answer, audio_port, &reserved, &negotiated), "answer");
  } else {
    must(aula_sdp_negotiate_remote_answer(
        offer, (aula_bytes){(const uint8_t *)answer, strlen(answer)}, &negotiated),
        "negotiate");
  }
  must(aula_media_session_prepare(session, negotiated), "prepare");
  must(aula_media_session_commit(session), "commit");
  peer->to_video = loopback_address(reserved.video.ports.rtp_port);
  peer->to_video_rtcp = loopback_address(reserved.video.ports.rtcp_port);
  peer->to_audio = loopback_address(reserved.audio.ports.rtp_port);
  peer->to_audio_rtcp = loopback_address(reserved.audio.ports.rtcp_port);
  aula_sdp_negotiated_session_destroy(negotiated);
  aula_sdp_session_destroy(offer);
  return session;
}

static aula_media_session *open_session(fake_peer *peer, uint32_t video_queue) {
  return open_session_with(peer, video_queue, 0);
}

static void close_session(aula_media_session *session, fake_peer *peer) {
  (void)aula_media_session_stop(session);
  aula_media_session_destroy(session);
  (void)close(peer->video_rtp);
  (void)close(peer->video_rtcp);
  (void)close(peer->audio_rtp);
  (void)close(peer->audio_rtcp);
}

static void send_rtp(int fd, const struct sockaddr_in *to, uint8_t payload_type,
                     int marker, uint16_t sequence, uint32_t timestamp, uint32_t ssrc,
                     const uint8_t *payload, size_t length) {
  uint8_t packet[1500];
  uint32_t wire;
  packet[0] = 0x80U;
  packet[1] = (uint8_t)(payload_type | (marker != 0 ? 0x80U : 0U));
  packet[2] = (uint8_t)(sequence >> 8);
  packet[3] = (uint8_t)sequence;
  wire = htonl(timestamp);
  (void)memcpy(packet + 4, &wire, 4U);
  wire = htonl(ssrc);
  (void)memcpy(packet + 8, &wire, 4U);
  (void)memcpy(packet + 12, payload, length);
  AULA_CHECK(sendto(fd, packet, length + 12U, 0, (const struct sockaddr *)to,
                    sizeof(*to)) == (ssize_t)(length + 12U));
}

static void send_video(const fake_peer *peer, uint16_t sequence, const uint8_t *nal,
                       size_t length) {
  send_rtp(peer->video_rtp, &peer->to_video, 96U, 1, sequence, 1000U,
           PEER_VIDEO_SSRC, nal, length);
}

static void send_audio_from(const fake_peer *peer, uint16_t sequence, uint32_t ssrc) {
  static const uint8_t silence[160] = {0x7fU};
  send_rtp(peer->audio_rtp, &peer->to_audio, 0U, 0, sequence,
           (uint32_t)sequence * 160U, ssrc, silence, sizeof(silence));
}

static void send_audio(const fake_peer *peer, uint16_t sequence) {
  send_audio_from(peer, sequence, PEER_AUDIO_SSRC);
}

static void send_control(int fd, const struct sockaddr_in *to, const uint8_t *data,
                         size_t length) {
  AULA_CHECK(sendto(fd, data, length, 0, (const struct sockaddr *)to,
                    sizeof(*to)) == (ssize_t)length);
}

/* Polls like the daemon's loop, and on a busy computer until it has had enough
 * turns.  Returns the first status that ends a call. */
static aula_status run_for(aula_media_session *session, unsigned int milliseconds) {
  static const struct timespec pause = {0, 500000};
  uint64_t end = now_ns() + (uint64_t)milliseconds * UINT64_C(1000000);
  unsigned int turns;
  for (turns = 0U; now_ns() < end || turns < milliseconds / 2U; ++turns) {
    aula_status status = aula_media_session_poll(
        session, (aula_deadline){now_ns() + UINT64_C(1000000)});
    if (status != AULA_STATUS_OK && status != AULA_STATUS_AGAIN &&
        status != AULA_STATUS_END) return status;
    (void)nanosleep(&pause, NULL);
  }
  return AULA_STATUS_OK;
}

/* Reads everything the peer has received; keeps the last datagram. */
static unsigned int receive_all(int fd, uint8_t last[1500], size_t *last_length) {
  uint8_t packet[1500];
  unsigned int count = 0U;
  ssize_t length;
  while ((length = recv(fd, packet, sizeof(packet), 0)) >= 0) {
    ++count;
    if (last != NULL) {
      (void)memcpy(last, packet, (size_t)length);
      *last_length = (size_t)length;
    }
  }
  return count;
}

/* Counts keyframe requests.  Every control datagram must start with a report
 * and may not consist of feedback alone. */
static unsigned int count_keyframe_requests(int fd) {
  uint8_t packet[1500];
  unsigned int count = 0U;
  ssize_t length;
  while ((length = recv(fd, packet, sizeof(packet), 0)) >= 0) {
    AULA_CHECK(length >= 8 && (packet[1] == 200U || packet[1] == 201U));
    if (length > 20 && packet[length - 11] == 206U) {
      AULA_CHECK(packet[9] == 202U);
      ++count;
    }
  }
  return count;
}

static uint32_t read_u32(const uint8_t *data) {
  uint32_t value;
  (void)memcpy(&value, data, sizeof(value));
  return ntohl(value);
}

static size_t put_nal(uint8_t *output, uint8_t type, const uint8_t *body, size_t length) {
  static const uint8_t start_code[4] = {0U, 0U, 0U, 1U};
  (void)memcpy(output, start_code, sizeof(start_code));
  output[4] = type;
  if (body != NULL) (void)memcpy(output + 5, body, length);
  else (void)memset(output + 5, 0xab, length);
  return length + 5U;
}

static void offer_keyframe(size_t slice_bytes, uint64_t pts_ns) {
  static const uint8_t sps[] = {0x42U, 0xe0U, 0x1fU, 0x95U, 0xa0U, 0x14U, 0x01U, 0x6eU};
  static const uint8_t pps[] = {0xceU, 0x3cU, 0x80U};
  size_t length = put_nal(source.video, 0x67U, sps, sizeof(sps));
  length += put_nal(source.video + length, 0x68U, pps, sizeof(pps));
  length += put_nal(source.video + length, 0x65U, NULL, slice_bytes);
  source.video_length = length;
  source.video_pts_ns = pts_ns;
  source.video_ready = 1;
}

static void offer_delta_frame(size_t slice_bytes, uint64_t pts_ns) {
  source.video_length = put_nal(source.video, 0x41U, NULL, slice_bytes);
  source.video_pts_ns = pts_ns;
  source.video_ready = 1;
}

static void test_malformed_video_keeps_call(void) {
  static const uint8_t start_code_inside[] = {0x65U, 0U, 0U, 1U, 0xffU};
  static const uint8_t short_sps[] = {0x67U, 0x42U, 0x00U};
  static uint8_t long_pps[1100];
  const aula_bytes cases[] = {{start_code_inside, sizeof(start_code_inside)},
                              {short_sps, sizeof(short_sps)},
                              {long_pps, sizeof(long_pps)}};
  size_t index;
  (void)memset(long_pps, 0x11, sizeof(long_pps));
  long_pps[0] = 0x68U;
  for (index = 0U; index < 3U; ++index) {
    fake_peer peer;
    aula_media_session *session = open_session(&peer, 128U);
    send_video(&peer, 100U, cases[index].data, cases[index].length);
    AULA_CHECK_STATUS(run_for(session, 60U), AULA_STATUS_OK);
    AULA_CHECK(sink.video_frames == 0U);
    AULA_CHECK(session->status.rx_video_frames_dropped >= 1U);
    /* The peer is asked for a new picture. */
    AULA_CHECK(count_keyframe_requests(peer.video_rtcp) == 1U);
    close_session(session, &peer);
  }
}

static void test_renderer_trouble_keeps_call(void) {
  static const aula_status problems[] = {AULA_STATUS_LIMIT_EXCEEDED, AULA_STATUS_IO_ERROR};
  size_t index;
  for (index = 0U; index < 2U; ++index) {
    fake_peer peer;
    aula_media_session *session = open_session(&peer, 128U);
    sink.audio_status = problems[index];
    send_audio(&peer, 1U);
    AULA_CHECK_STATUS(run_for(session, 60U), AULA_STATUS_OK);
    AULA_CHECK(sink.audio_frames == 1U);
    if (problems[index] == AULA_STATUS_LIMIT_EXCEEDED) {
      AULA_CHECK(session->status.rx_audio_frames_dropped == 1U);
    } else {
      AULA_CHECK(session->status.rx_renderer_failures == 1U);
      AULA_CHECK(session->status.rx_renderer_healthy == 0);
    }
    close_session(session, &peer);
  }
}

static void test_control_packets_pass_a_full_buffer(void) {
  fake_peer peer;
  uint8_t feedback[20] = {0x80U, 201U, 0U, 1U, 0U, 0U, 0x11U, 0x11U,
                          0x81U, 206U, 0U, 2U, 0U, 0U, 0x11U, 0x11U};
  static const uint8_t slice[] = {0x41U, 1U, 2U};
  aula_media_session *session = open_session(&peer, 128U);
  uint32_t ssrc = htonl(session->video.identity.ssrc);
  uint16_t sequence;
  send_video(&peer, 1U, slice, sizeof(slice));
  AULA_CHECK_STATUS(run_for(session, 30U), AULA_STATUS_OK);
  for (sequence = 2U; sequence < 42U; ++sequence)
    send_video(&peer, sequence, slice, sizeof(slice));
  (void)memcpy(feedback + 16, &ssrc, sizeof(ssrc));
  AULA_CHECK(sendto(peer.video_rtcp, feedback, sizeof(feedback), 0,
                    (const struct sockaddr *)&peer.to_video_rtcp,
                    sizeof(peer.to_video_rtcp)) == (ssize_t)sizeof(feedback));
  (void)usleep(5000);
  (void)aula_media_session_poll(session, (aula_deadline){now_ns()});
  (void)aula_media_session_poll(session, (aula_deadline){now_ns()});
  AULA_CHECK(session->video_feedback_requests == 1U);
  close_session(session, &peer);
}

/* The peer has its camera off and has never sent a video packet. */
static void test_keyframe_request_without_inbound_video(void) {
  fake_peer peer;
  uint8_t request[20] = {0x80U, 201U, 0U, 1U, 0U, 0U, 0x11U, 0x11U,
                         0x81U, 206U, 0U, 2U, 0U, 0U, 0x11U, 0x11U};
  aula_media_session *session = open_session(&peer, 128U);
  uint32_t ssrc = htonl(session->video.identity.ssrc);
  (void)memcpy(request + 16, &ssrc, sizeof(ssrc));
  /* Another port may not ask. */
  send_control(peer.audio_rtcp, &peer.to_video_rtcp, request, sizeof(request));
  AULA_CHECK_STATUS(run_for(session, 30U), AULA_STATUS_OK);
  AULA_CHECK(session->video_feedback_requests == 0U);
  send_control(peer.video_rtcp, &peer.to_video_rtcp, request, sizeof(request));
  AULA_CHECK_STATUS(run_for(session, 30U), AULA_STATUS_OK);
  AULA_CHECK(session->video_feedback_requests == 1U);
  close_session(session, &peer);
}

/* It has sent video, starts over with another SSRC and has its camera off. */
static void test_keyframe_request_after_a_new_start(void) {
  static const uint8_t slice[] = {0x41U, 1U, 2U, 3U};
  fake_peer peer;
  uint8_t request[20] = {0x80U, 201U, 0U, 1U, 0U, 0U, 0x33U, 0x33U,
                         0x81U, 206U, 0U, 2U, 0U, 0U, 0x33U, 0x33U};
  aula_media_session *session = open_session(&peer, 128U);
  uint32_t ssrc = htonl(session->video.identity.ssrc);
  (void)memcpy(request + 16, &ssrc, sizeof(ssrc));
  send_video(&peer, 1U, slice, sizeof(slice));
  AULA_CHECK_STATUS(run_for(session, 30U), AULA_STATUS_OK);
  AULA_CHECK(session->video.received_ssrc != 0U);
  send_control(peer.video_rtcp, &peer.to_video_rtcp, request, sizeof(request));
  AULA_CHECK_STATUS(run_for(session, 30U), AULA_STATUS_OK);
  AULA_CHECK(session->video_feedback_requests == 0U);
  session->video.received_ns -= UINT64_C(2000000000);
  send_control(peer.video_rtcp, &peer.to_video_rtcp, request, sizeof(request));
  AULA_CHECK_STATUS(run_for(session, 30U), AULA_STATUS_OK);
  AULA_CHECK(session->video_feedback_requests == 1U);
  close_session(session, &peer);
}

static void test_new_stream_after_a_goodbye_or_silence(void) {
  static const uint8_t goodbye[] = {0x80U, 201U, 0U, 1U, 0U, 0U, 0x22U, 0x22U,
                                    0x81U, 203U, 0U, 1U, 0U, 0U, 0x22U, 0x22U};
  int silence;
  for (silence = 0; silence < 2; ++silence) {
    fake_peer peer;
    aula_media_session *session = open_session(&peer, 128U);
    send_audio(&peer, 1U);
    AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
    AULA_CHECK(sink.audio_frames == 1U);
    /* While the stream runs, another SSRC is not heard. */
    send_audio_from(&peer, 9000U, 0x3333U);
    AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
    AULA_CHECK(sink.audio_frames == 1U && session->rejected_packets == 1U);
    if (silence) session->audio.received_ns -= UINT64_C(2000000000);
    else send_control(peer.audio_rtcp, &peer.to_audio_rtcp, goodbye, sizeof(goodbye));
    AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
    send_audio_from(&peer, 9001U, 0x3333U);
    AULA_CHECK_STATUS(run_for(session, 60U), AULA_STATUS_OK);
    AULA_CHECK(sink.audio_frames == 2U && session->audio.received_ssrc == 0x3333U);
    /* Now the new one is locked, and the old one is not heard. */
    send_audio(&peer, 2U);
    AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
    AULA_CHECK(sink.audio_frames == 2U);
    close_session(session, &peer);
  }
}

static void test_call_without_video(void) {
  static const uint8_t slice[] = {0x41U, 1U, 2U, 3U};
  int descriptors[8];
  fake_peer peer;
  aula_media_session_status status;
  aula_media_session *session = open_session_with(&peer, 128U, 1);
  offer_keyframe(1000U, 1U);
  /* Whoever sends video all the same is not heard and wakes nobody. */
  send_video(&peer, 1U, slice, sizeof(slice));
  send_audio(&peer, 1U);
  AULA_CHECK_STATUS(run_for(session, 60U), AULA_STATUS_OK);
  AULA_CHECK(aula_media_session_get_descriptors_internal(session, descriptors, 8U) == 2U);
  AULA_CHECK_STATUS(aula_media_session_get_status(session, &status), AULA_STATUS_OK);
  AULA_CHECK(sink.audio_frames == 1U && session->received_packets == 1U);
  AULA_CHECK(source.video_ready == 0); /* The camera's queue is emptied. */
  AULA_CHECK(status.video_direction == AULA_SDP_INACTIVE &&
             status.video_transmit_enabled == 0 && status.video_packets_sent == 0U &&
             status.video_packets_queued == 0U);
  AULA_CHECK_STATUS(aula_media_session_set_video_transmit_enabled(session, 0),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(aula_media_session_set_video_transmit_enabled(session, 1),
                    AULA_STATUS_STATE_ERROR);
  AULA_CHECK_STATUS(aula_media_session_stop(session), AULA_STATUS_OK);
  close_session(session, &peer);
}

static void test_largest_packets_are_received(void) {
  static uint8_t slice[1488];
  fake_peer peer;
  aula_media_session *session = open_session(&peer, 128U);
  (void)memset(slice, 0x55, sizeof(slice));
  slice[0] = 0x41U;
  send_video(&peer, 1U, slice, sizeof(slice));
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(session->received_packets == 1U && session->rejected_packets == 0U);
  close_session(session, &peer);
}

static void test_large_keyframe_fits_the_default_queue(void) {
  aula_media_session *session;
  fake_peer peer;
  session = open_session(&peer, 128U);
  offer_keyframe(40000U, UINT64_C(40000000));
  AULA_CHECK_STATUS(run_for(session, 120U), AULA_STATUS_OK);
  AULA_CHECK(session->video_access_unit_drops == 0U);
  AULA_CHECK(receive_all(peer.video_rtp, NULL, NULL) >= 34U);
  close_session(session, &peer);
}

static void test_dropped_frame_waits_for_a_keyframe(void) {
  fake_peer peer;
  aula_media_session *session = open_session(&peer, 8U);
  offer_keyframe(2000U, UINT64_C(40000000));
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.video_rtp, NULL, NULL) == 4U);
  offer_delta_frame(12000U, UINT64_C(80000000));
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(session->video_access_unit_drops == 1U);
  offer_delta_frame(1000U, UINT64_C(120000000));
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.video_rtp, NULL, NULL) == 0U);
  AULA_CHECK(session->status.keyframe_requests >= 1U);
  offer_keyframe(2000U, UINT64_C(160000000));
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.video_rtp, NULL, NULL) == 4U);
  close_session(session, &peer);
}

static void test_mute_advances_the_timestamp(void) {
  fake_peer peer;
  uint8_t packet[1500];
  size_t length = 0U;
  uint32_t before;
  uint32_t advanced;
  uint32_t elapsed;
  uint64_t started;
  unsigned int index;
  aula_media_session *session = open_session(&peer, 128U);
  source.audio_on = 1;
  AULA_CHECK_STATUS(run_for(session, 110U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.audio_rtp, packet, &length) >= 3U);
  before = read_u32(packet + 4);
  started = now_ns();
  AULA_CHECK_STATUS(aula_media_session_set_audio_muted(session, 1), AULA_STATUS_OK);
  AULA_CHECK_STATUS(run_for(session, 600U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.audio_rtp, NULL, NULL) == 0U);
  AULA_CHECK_STATUS(aula_media_session_set_audio_muted(session, 0), AULA_STATUS_OK);
  for (index = 0U; index < 100U; ++index) {
    AULA_CHECK_STATUS(run_for(session, 1U), AULA_STATUS_OK);
    if (receive_all(peer.audio_rtp, packet, &length) != 0U) break;
  }
  advanced = read_u32(packet + 4) - before;
  elapsed = (uint32_t)((now_ns() - started) / UINT64_C(125000));
  AULA_CHECK(advanced + 480U >= elapsed && advanced <= elapsed + 480U);
  AULA_CHECK((packet[1] & 0x80U) != 0U);
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.audio_rtp, packet, &length) >= 1U);
  AULA_CHECK((packet[1] & 0x80U) == 0U);
  close_session(session, &peer);
}

static void test_sender_counters_wrap(void) {
  fake_peer peer;
  uint8_t packet[1500];
  size_t length = 0U;
  aula_media_session *session = open_session(&peer, 128U);
  session->audio.sent_packets = UINT64_C(0x100000005);
  session->audio.sent_octets = UINT64_C(0x1000003e8);
  source.audio_on = 1;
  AULA_CHECK_STATUS(run_for(session, 60U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.audio_rtcp, packet, &length) >= 1U);
  AULA_CHECK(length >= 28U && read_u32(packet + 20) < 100U);
  AULA_CHECK(length >= 28U && read_u32(packet + 24) < 10000U);
  close_session(session, &peer);
}

static void test_video_clock_jump_is_hidden(void) {
  static const uint64_t restarted = UINT64_C(5000000000);
  fake_peer peer;
  uint8_t packet[1500];
  size_t length = 0U;
  uint32_t first;
  uint32_t step;
  aula_media_session *session = open_session(&peer, 128U);
  offer_keyframe(2000U, UINT64_C(10000000000000));
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.video_rtp, packet, &length) == 4U);
  first = read_u32(packet + 4);
  offer_delta_frame(1000U, restarted);
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.video_rtp, packet, &length) == 1U);
  step = read_u32(packet + 4) - first;
  AULA_CHECK(step >= 90U * 20U && step <= 90U * 200U);
  /* The new clock continues from there at its own pace. */
  first = read_u32(packet + 4);
  offer_delta_frame(1000U, restarted + UINT64_C(40000000));
  AULA_CHECK_STATUS(run_for(session, 40U), AULA_STATUS_OK);
  AULA_CHECK(receive_all(peer.video_rtp, packet, &length) == 1U);
  step = read_u32(packet + 4) - first;
  AULA_CHECK(step >= 3599U && step <= 3601U);
  close_session(session, &peer);
}

/* RFC 3550 6.1: a goodbye may not travel alone either. */
static void test_goodbye_is_a_compound_packet(void) {
  fake_peer peer;
  uint8_t packet[1500];
  unsigned int goodbyes = 0U;
  aula_media_session *session = open_session(&peer, 64U);
  must(aula_media_session_stop(session), "stop");
  for (;;) {
    ssize_t length = recv(peer.video_rtcp, packet, sizeof(packet), MSG_DONTWAIT);
    size_t offset = 0U;
    if (length <= 0) break;
    AULA_CHECK(packet[1] == 200U || packet[1] == 201U);
    while (offset + 4U <= (size_t)length) {
      if (packet[offset + 1U] == 203U) ++goodbyes;
      offset += 4U * (1U + (((size_t)packet[offset + 2U] << 8) | packet[offset + 3U]));
    }
    AULA_CHECK(offset == (size_t)length);
  }
  AULA_CHECK(goodbyes == 1U);
  close_session(session, &peer);
}

static int renderer_dead;
static aula_status mortal_health(const aula_media_renderer *self,
                                 aula_media_renderer_health *health) {
  (void)self;
  (void)memset(health, 0, sizeof(*health));
  health->healthy = renderer_dead == 0;
  health->reserved = 1;
  health->capabilities = AULA_MEDIA_RENDER_G711_RX | AULA_MEDIA_RENDER_H264_RX;
  return AULA_STATUS_OK;
}
static void mortal_release(aula_media_renderer *self) {
  (void)self;
  if (renderer_dead == 1) renderer_dead = 0;
}

static void test_dead_renderer_is_started_again(void) {
  static const aula_media_renderer_vtable vtable = {
      renderer_reserve, renderer_start, renderer_render,
      mortal_health, mortal_release, renderer_done};
  aula_media_renderer mortal = {&vtable, &renderer_dead};
  aula_sdp_local_capabilities wanted;
  aula_sdp_local_capabilities allowed;
  (void)memset(&wanted, 0, sizeof(wanted));
  wanted.video.direction = AULA_SDP_SENDRECV;
  wanted.audio.direction = AULA_SDP_SENDRECV;
  renderer_dead = 1;
  must(aula_media_session_gate_renderer(&mortal, &wanted, &allowed), "gate");
  AULA_CHECK(allowed.video.direction == AULA_SDP_SENDRECV);
  AULA_CHECK(allowed.audio.direction == AULA_SDP_SENDRECV);
  renderer_dead = 2; /* Does not come back. */
  must(aula_media_session_gate_renderer(&mortal, &wanted, &allowed), "gate");
  AULA_CHECK(allowed.video.direction == AULA_SDP_SENDONLY);
  AULA_CHECK(allowed.audio.direction == AULA_SDP_SENDONLY);
}

int main(void) {
  test_malformed_video_keeps_call();
  test_renderer_trouble_keeps_call();
  test_control_packets_pass_a_full_buffer();
  test_keyframe_request_without_inbound_video();
  test_keyframe_request_after_a_new_start();
  test_new_stream_after_a_goodbye_or_silence();
  test_call_without_video();
  test_largest_packets_are_received();
  test_large_keyframe_fits_the_default_queue();
  test_dropped_frame_waits_for_a_keyframe();
  test_mute_advances_the_timestamp();
  test_sender_counters_wrap();
  test_video_clock_jump_is_hidden();
  test_goodbye_is_a_compound_packet();
  test_dead_renderer_is_started_again();
  return aula_test_result("test_media_session");
}
