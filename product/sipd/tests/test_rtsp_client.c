/* The native RTSP client against a scripted camera on loopback TCP. The
 * camera is stepped between the reads of the client. Long waits are not slept
 * through: the stored deadline is moved. */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#endif
#include "backends/rtsp_private.h"
#include "core/endpoint_internal.h"
#include "aula_test.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* AAC stands in for the optional decoder, so that sessions start on a host. */
struct aula_aac_decoder { int unused; };
static struct aula_aac_decoder aac_decoder;
int aula_aac_native_pipeline_available(void) { return 1; }
aula_status aula_aac_parse_audio_specific_config(aula_bytes config,
                                                  aula_aac_config *out) {
  (void)config;
  out->sample_rate = 48000U;
  out->channels = 1U;
  out->audio_object_type = 2U;
  return AULA_STATUS_OK;
}
aula_status aula_aac_decoder_create(const aula_aac_config *config,
                                    aula_aac_decoder **out) {
  (void)config;
  *out = &aac_decoder;
  return AULA_STATUS_OK;
}
aula_status aula_aac_decoder_decode(aula_aac_decoder *decoder, aula_bytes unit,
                                    aula_mutable_bytes *out) {
  (void)decoder;
  (void)unit;
  (void)memset(out->data, 0, 320U);
  out->length = 320U;
  return AULA_STATUS_OK;
}
void aula_aac_decoder_destroy(aula_aac_decoder *decoder) { (void)decoder; }

static const uint8_t sps[] = {0x67, 0x42, 0xc0, 0x1f, 0xd9, 0x00, 0x50, 0x05,
    0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03,
    0xc0, 0xf1, 0x83, 0x24, 0x80};
static const uint8_t pps[] = {0x68, 0xcb, 0x8c, 0xb2};

typedef struct camera {
  int listener;
  int client;
  uint16_t port;
  unsigned int connections;
  int playing;
  uint16_t sequence;
  uint32_t timestamp;
  char request[4096];
  size_t request_length;
  /* Behaviour. */
  int silent;                     /* reads requests and never answers */
  int hang_up;                    /* closes every new connection */
  unsigned int unavailable_on;    /* this connection answers DESCRIBE with 503 */
  unsigned int changed_on;        /* from this connection on, the SDP below */
  const char *changed_profile;
  const char *changed_codec;
  int frame_before_play;
  int no_profile;                 /* the SDP names no H.264 profile */
  const char *video_transport;    /* answers instead of the request */
  const char *audio_transport;
  int udp_rtp;                    /* the server ports, when opened */
  int udp_rtcp;
  uint16_t udp_port;
  struct sockaddr_in udp_target;  /* the client port of the video track */
  int no_server_port;
  const char *keepalive_status;   /* the answer to GET_PARAMETER */
  unsigned int options_while_playing;
} camera;

static uint64_t now_ns(void) {
  uint64_t now = 0U;
  (void)aula_platform_monotonic_now(&now);
  return now;
}

static void nonblocking(int fd) {
  (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static void camera_open(camera *server) {
  struct sockaddr_in address;
  socklen_t length = sizeof(address);
  (void)memset(server, 0, sizeof(*server));
  (void)memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  server->client = -1;
  server->udp_rtp = -1;
  server->udp_rtcp = -1;
  server->listener = socket(AF_INET, SOCK_STREAM, 0);
  if (server->listener < 0 ||
      bind(server->listener, (const struct sockaddr *)&address,
           sizeof(address)) != 0 ||
      listen(server->listener, 16) != 0 ||
      getsockname(server->listener, (struct sockaddr *)&address,
                  &length) != 0) {
    (void)fprintf(stderr, "no loopback listener for the test camera\n");
    exit(EXIT_FAILURE);
  }
  server->port = ntohs(address.sin_port);
  server->sequence = 5000U;
  nonblocking(server->listener);
}

static void camera_hang_up(camera *server) {
  if (server->client >= 0) (void)close(server->client);
  server->client = -1;
  server->playing = 0;
}

static void camera_close(camera *server) {
  camera_hang_up(server);
  (void)close(server->listener);
  if (server->udp_rtp >= 0) (void)close(server->udp_rtp);
  if (server->udp_rtcp >= 0) (void)close(server->udp_rtcp);
}

static void camera_write(camera *server, const void *data, size_t length) {
  if (server->client >= 0)
    (void)send(server->client, data, length, MSG_NOSIGNAL);
}

static size_t rtp_packet(camera *server, uint8_t *packet, int marker,
                         const uint8_t *payload, size_t length) {
  (void)memset(packet, 0, 12U);
  packet[0] = 0x80U;
  packet[1] = (uint8_t)((marker << 7) | 96);
  packet[2] = (uint8_t)(server->sequence >> 8);
  packet[3] = (uint8_t)server->sequence;
  packet[4] = (uint8_t)(server->timestamp >> 24);
  packet[5] = (uint8_t)(server->timestamp >> 16);
  packet[6] = (uint8_t)(server->timestamp >> 8);
  packet[7] = (uint8_t)server->timestamp;
  packet[11] = 1U;
  (void)memcpy(packet + 12, payload, length);
  ++server->sequence;
  return length + 12U;
}

static void camera_send(camera *server, int channel, int marker,
                        const uint8_t *payload, size_t length) {
  uint8_t data[128];
  size_t size = rtp_packet(server, data + 4, marker, payload, length);
  data[0] = '$';
  data[1] = (uint8_t)channel;
  data[2] = 0U;
  data[3] = (uint8_t)size;
  camera_write(server, data, size + 4U);
}

/* One keyframe with its parameter sets. */
static void camera_frame(camera *server, int channel) {
  static const uint8_t idr[] = {0x65, 0x55, 0x55, 0x55, 0x55};
  server->timestamp += 3000U;
  camera_send(server, channel, 0, sps, sizeof(sps));
  camera_send(server, channel, 0, pps, sizeof(pps));
  camera_send(server, channel, 1, idr, sizeof(idr));
}

static void camera_reply(camera *server, unsigned int cseq, const char *status,
                         const char *headers, const char *body) {
  char reply[2048];
  int length = snprintf(reply, sizeof(reply),
      "RTSP/1.0 %s\r\nCSeq: %u\r\n%sContent-Length: %u\r\n\r\n%s", status, cseq,
      headers, (unsigned int)strlen(body), body);
  if (length > 0 && (size_t)length < sizeof(reply))
    camera_write(server, reply, (size_t)length);
}

static void camera_describe(camera *server, unsigned int cseq) {
  char body[1024];
  const char *profile = "42c01f";
  const char *codec = "H264";
  if (server->connections == server->unavailable_on) {
    camera_reply(server, cseq, "503 Service Unavailable", "", "");
    return;
  }
  if (server->changed_on != 0U && server->connections >= server->changed_on) {
    if (server->changed_profile != NULL) profile = server->changed_profile;
    if (server->changed_codec != NULL) codec = server->changed_codec;
  }
  (void)snprintf(body, sizeof(body),
      "v=0\r\ns=x\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 %s/90000\r\n"
      "%s%s%s"
      "a=control:track1\r\nm=audio 0 RTP/AVP 97\r\n"
      "a=rtpmap:97 MPEG4-GENERIC/48000/1\r\n"
      "a=fmtp:97 mode=AAC-hbr;config=1188\r\na=control:track2\r\n",
      codec, server->no_profile != 0 ? "" :
      "a=fmtp:96 packetization-mode=1;profile-level-id=",
      server->no_profile != 0 ? "" : profile,
      server->no_profile != 0 ? "" : "\r\n");
  camera_reply(server, cseq, "200 OK", "", body);
}

static int udp_socket(uint16_t *port) {
  struct sockaddr_in address;
  socklen_t length = sizeof(address);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  (void)memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (fd < 0 ||
      bind(fd, (const struct sockaddr *)&address, sizeof(address)) != 0 ||
      getsockname(fd, (struct sockaddr *)&address, &length) != 0) {
    (void)fprintf(stderr, "no loopback UDP port for the test camera\n");
    exit(EXIT_FAILURE);
  }
  *port = ntohs(address.sin_port);
  return fd;
}

static void camera_setup(camera *server, unsigned int cseq,
                         const char *request) {
  char headers[512];
  char transport[256];
  int audio = strstr(request, "track2") != NULL;
  const char *chosen = audio ? server->audio_transport
                             : server->video_transport;
  const char *asked = strstr(request, "Transport: ");
  unsigned int client_port = 0U;
  int asked_length = asked == NULL ? 0 : (int)strcspn(asked, "\r");
  (void)snprintf(transport, sizeof(transport), "%.*s\r\n", asked_length,
                 asked == NULL ? "" : asked);
  if (asked != NULL && (asked = strstr(asked, "client_port=")) != NULL &&
      sscanf(asked, "client_port=%u", &client_port) == 1) {
    char server_port[64] = "";
    if (!audio) {
      uint16_t rtcp_port;
      if (server->udp_rtp < 0) {
        server->udp_rtp = udp_socket(&server->udp_port);
        server->udp_rtcp = udp_socket(&rtcp_port);
      }
      server->udp_target.sin_family = AF_INET;
      server->udp_target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      server->udp_target.sin_port = htons((uint16_t)client_port);
    }
    if (server->no_server_port == 0)
      (void)snprintf(server_port, sizeof(server_port), ";server_port=%u-%u",
                     audio ? 6002U : (unsigned int)server->udp_port,
                     audio ? 6003U : (unsigned int)server->udp_port + 1U);
    (void)snprintf(transport, sizeof(transport),
                   "Transport: RTP/AVP;unicast;client_port=%u-%u%s\r\n",
                   client_port, client_port + 1U, server_port);
  }
  (void)snprintf(headers, sizeof(headers), "Session: abc;timeout=30\r\n%s",
                 chosen != NULL ? chosen : transport);
  camera_reply(server, cseq, "200 OK", headers, "");
}

static void camera_answer(camera *server, const char *request) {
  const char *found = strstr(request, "CSeq: ");
  unsigned int cseq = found == NULL ? 0U : (unsigned int)atoi(found + 6);
  if (strncmp(request, "DESCRIBE ", 9U) == 0) {
    camera_describe(server, cseq);
  } else if (strncmp(request, "SETUP ", 6U) == 0) {
    camera_setup(server, cseq, request);
  } else if (strncmp(request, "PLAY ", 5U) == 0) {
    if (server->frame_before_play != 0) camera_frame(server, 0);
    camera_reply(server, cseq, "200 OK", "Session: abc\r\n", "");
    server->playing = 1;
  } else if (server->keepalive_status != NULL &&
             strncmp(request, "GET_PARAMETER ", 14U) == 0) {
    camera_reply(server, cseq, server->keepalive_status, "", "");
  } else if (server->playing != 0 && strncmp(request, "OPTIONS ", 8U) == 0) {
    ++server->options_while_playing;
    camera_reply(server, cseq, "200 OK", "", "");
  } else {
    camera_reply(server, cseq, "200 OK", "Session: abc\r\n", "");
  }
}

static void camera_step(camera *server) {
  ssize_t received;
  char *end;
  if (server->client < 0) {
    server->client = accept(server->listener, NULL, NULL);
    if (server->client < 0) return;
    nonblocking(server->client);
    ++server->connections;
    server->request_length = 0U;
    server->playing = 0;
    if (server->hang_up != 0) {
      camera_hang_up(server);
      return;
    }
  }
  received = read(server->client, server->request + server->request_length,
                  sizeof(server->request) - 1U - server->request_length);
  if (received == 0) {
    camera_hang_up(server);
    return;
  }
  if (received > 0) server->request_length += (size_t)received;
  server->request[server->request_length] = '\0';
  while ((end = strstr(server->request, "\r\n\r\n")) != NULL) {
    char request[1024];
    size_t used = (size_t)(end + 4 - server->request);
    (void)snprintf(request, sizeof(request), "%.*s", (int)used,
                   server->request);
    (void)memmove(server->request, server->request + used,
                  server->request_length - used + 1U);
    server->request_length -= used;
    if (server->silent == 0) camera_answer(server, request);
  }
}

typedef struct client {
  aula_media_backend backend;
  native_context *context;
  unsigned int frames;
} client;

static aula_backend_config client_config(const camera *server, char uri[64]) {
  aula_backend_config config;
  (void)memset(&config, 0, sizeof(config));
  (void)snprintf(uri, 64U, "rtsp://127.0.0.1:%u/movie",
                 (unsigned int)server->port);
  config.name = "rtsp_native";
  config.video_source = uri;
  config.authorized_rtsp_ipv4 = "127.0.0.1";
  config.maximum_access_unit_bytes = 65536U;
  config.maximum_pcm_frame_bytes = 4096U;
  return config;
}

static void client_open(client *reader, const camera *server, int use_udp) {
  static char uri[64];
  aula_backend_config config = client_config(server, uri);
  aula_rtsp_h264_capability expected = {"42c01f"};
  config.rtsp_use_udp = use_udp;
  (void)memset(reader, 0, sizeof(*reader));
  AULA_CHECK_STATUS(aula_rtsp_native_backend_create(&reader->backend),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(aula_rtsp_native_backend_expect_h264(&reader->backend,
                    &expected), AULA_STATUS_OK);
  AULA_CHECK_STATUS(reader->backend.vtable->open(&reader->backend, &config),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(reader->backend.vtable->start(&reader->backend),
                    AULA_STATUS_OK);
  reader->context = reader->backend.context;
}

static void client_close(client *reader) {
  reader->backend.vtable->close(&reader->backend);
}

/* One round of camera and client. Returns the first error of a read. */
static aula_status turn(camera *server, client *reader) {
  const struct timespec pause = {0, 500000L};
  aula_media_frame frame;
  aula_deadline deadline = {0U};
  aula_status status;
  camera_step(server);
  status = reader->backend.vtable->read_video_access_unit(&reader->backend,
                                                          deadline, &frame);
  if (status == AULA_STATUS_OK) ++reader->frames;
  else if (status != AULA_STATUS_AGAIN) return status;
  status = reader->backend.vtable->read_audio_pcm(&reader->backend, deadline,
                                                  &frame);
  (void)nanosleep(&pause, NULL);
  return status == AULA_STATUS_OK ? AULA_STATUS_AGAIN : status;
}

typedef int (*reached)(const camera *server, const client *reader);

/* Runs until the condition holds, a read fails or the time is up. */
static aula_status run_for(camera *server, client *reader, reached done,
                           uint64_t milliseconds) {
  uint64_t until = now_ns() + milliseconds * UINT64_C(1000000);
  while (now_ns() < until) {
    aula_status status = turn(server, reader);
    if (status != AULA_STATUS_AGAIN) return status;
    if (done != NULL && done(server, reader)) return AULA_STATUS_OK;
  }
  return AULA_STATUS_TIMEOUT;
}

static aula_status run(camera *server, client *reader, reached done) {
  /* Reached within milliseconds, unless the computer is busy. */
  return run_for(server, reader, done, 10000U);
}

static int playing(const camera *server, const client *reader) {
  return server->playing != 0 && reader->context->state == NATIVE_STREAMING;
}

static int has_frame(const camera *server, const client *reader) {
  (void)server;
  return reader->frames != 0U;
}

static int second_connection(const camera *server, const client *reader) {
  (void)reader;
  return server->connections >= 2U;
}

static void expect_frame(camera *server, client *reader) {
  reader->frames = 0U;
  camera_frame(server, 0);
  AULA_CHECK_STATUS(run(server, reader, has_frame), AULA_STATUS_OK);
}

static void start_playing(camera *server, client *reader) {
  camera_open(server);
  client_open(reader, server, 0);
  AULA_CHECK_STATUS(run(server, reader, playing), AULA_STATUS_OK);
  expect_frame(server, reader);
}

static void test_reconnect_survives_error_status(void) {
  camera server;
  client reader;
  aula_media_health health;
  start_playing(&server, &reader);
  server.unavailable_on = 2U;
  camera_hang_up(&server);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  AULA_CHECK(server.connections == 3U);
  expect_frame(&server, &reader);
  AULA_CHECK_STATUS(reader.backend.vtable->health(&reader.backend, &health),
                    AULA_STATUS_OK);
  AULA_CHECK(health.restarts == 2U);
  client_close(&reader);
  camera_close(&server);
}

static void test_first_handshake_error_stays_final(void) {
  camera server;
  client reader;
  camera_open(&server);
  server.unavailable_on = 1U;
  client_open(&reader, &server, 0);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_INVALID_DATA);
  AULA_CHECK(server.connections == 1U);
  client_close(&reader);
  camera_close(&server);
}

static void test_changed_stream_stays_final(void) {
  camera server;
  client reader;
  start_playing(&server, &reader);
  server.changed_on = 2U;
  server.changed_codec = "H265";
  camera_hang_up(&server);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_UNSUPPORTED);
  AULA_CHECK(server.connections == 2U);
  client_close(&reader);
  camera_close(&server);
}

/* Only the profile in the stream counts. */
static void test_profile_of_the_sdp_is_not_compared(void) {
  camera server;
  client reader;
  camera_open(&server);
  server.changed_on = 1U;
  server.changed_profile = "4d001f";
  client_open(&reader, &server, 0);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  expect_frame(&server, &reader);
  client_close(&reader);
  camera_close(&server);
}

static int keepalive_answered(const camera *server, const client *reader) {
  (void)server;
  return reader->context->keepalive_pending == 0 &&
      reader->context->keepalive_due_ns != 1U;
}

static void test_camera_without_get_parameter_stays_connected(void) {
  static const char *const answers[] = {"501 Not Implemented",
      "405 Method Not Allowed", "551 Option not supported"};
  size_t index;
  for (index = 0U; index < 3U; ++index) {
    camera server;
    client reader;
    start_playing(&server, &reader);
    server.keepalive_status = answers[index];
    reader.context->keepalive_due_ns = 1U;
    AULA_CHECK_STATUS(run(&server, &reader, keepalive_answered), AULA_STATUS_OK);
    AULA_CHECK(server.options_while_playing == 0U);
    reader.context->keepalive_due_ns = 1U;
    AULA_CHECK_STATUS(run(&server, &reader, keepalive_answered), AULA_STATUS_OK);
    AULA_CHECK(server.options_while_playing == 1U && server.connections == 1U);
    expect_frame(&server, &reader);
    client_close(&reader);
    camera_close(&server);
  }
}

static void test_forgotten_session_is_reconnected(void) {
  camera server;
  client reader;
  start_playing(&server, &reader);
  server.keepalive_status = "454 Session Not Found";
  reader.context->keepalive_due_ns = 1U;
  AULA_CHECK_STATUS(run(&server, &reader, second_connection), AULA_STATUS_OK);
  client_close(&reader);
  camera_close(&server);
}

static void test_silent_camera_is_reconnected(void) {
  camera server;
  client reader;
  camera_open(&server);
  server.silent = 1;
  client_open(&reader, &server, 0);
  AULA_CHECK_STATUS(run_for(&server, &reader, second_connection, 100U),
                    AULA_STATUS_TIMEOUT);
  /* Five seconds for the step the client waits in. */
  AULA_CHECK(reader.context->stall_deadline_ns > now_ns() +
             UINT64_C(3000000000));
  AULA_CHECK(reader.context->stall_deadline_ns <= now_ns() +
             UINT64_C(5000000000));
  server.silent = 0;
  reader.context->stall_deadline_ns = 1U;
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  AULA_CHECK(server.connections == 2U);
  client_close(&reader);
  camera_close(&server);
}

static void test_stream_without_rtp_is_reconnected(void) {
  camera server;
  client reader;
  start_playing(&server, &reader);
  /* Every packet starts the ten seconds again. */
  reader.context->stall_deadline_ns = now_ns() + UINT64_C(1000000000);
  expect_frame(&server, &reader);
  AULA_CHECK(reader.context->stall_deadline_ns > now_ns() +
             UINT64_C(9000000000));
  AULA_CHECK(reader.context->stall_deadline_ns <= now_ns() +
             UINT64_C(10000000000));
  reader.context->stall_deadline_ns = 1U;
  AULA_CHECK_STATUS(turn(&server, &reader), AULA_STATUS_AGAIN);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  AULA_CHECK(server.connections == 2U);
  expect_frame(&server, &reader);
  client_close(&reader);
  camera_close(&server);
}

/* PLAY succeeds every time, but no picture ever comes. */
static void test_reconnect_limit_covers_a_camera_without_media(void) {
  camera server;
  client reader;
  unsigned int round;
  aula_status status = AULA_STATUS_OK;
  start_playing(&server, &reader);
  for (round = 0U; round < AULA_RTSP_NATIVE_DEFAULT_RECONNECTS; ++round) {
    reader.context->stall_deadline_ns = 1U;
    AULA_CHECK_STATUS(turn(&server, &reader), AULA_STATUS_AGAIN);
    AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
    AULA_CHECK(reader.context->health.last_error != AULA_STATUS_OK);
  }
  reader.context->stall_deadline_ns = 1U;
  status = turn(&server, &reader);
  AULA_CHECK_STATUS(status, AULA_STATUS_IO_ERROR);
  AULA_CHECK(server.connections == AULA_RTSP_NATIVE_DEFAULT_RECONNECTS + 1U);
  client_close(&reader);
  camera_close(&server);
}

static void test_media_renews_the_reconnects(void) {
  camera server;
  client reader;
  start_playing(&server, &reader);
  reader.context->reconnect_attempts = 2U;
  reader.context->health.last_error = AULA_STATUS_TIMEOUT;
  expect_frame(&server, &reader);
  AULA_CHECK(reader.context->reconnect_attempts == 0U);
  AULA_CHECK(reader.context->health.last_error == AULA_STATUS_OK);
  client_close(&reader);
  camera_close(&server);
}

static void test_reconnect_limit_ends_with_io_error(void) {
  camera server;
  client reader;
  unsigned int index;
  camera_open(&server);
  server.hang_up = 1;
  client_open(&reader, &server, 0);
  AULA_CHECK_STATUS(run(&server, &reader, NULL), AULA_STATUS_IO_ERROR);
  AULA_CHECK(server.connections == AULA_RTSP_NATIVE_DEFAULT_RECONNECTS + 1U);
  for (index = 0U; index < 50U; ++index)
    AULA_CHECK_STATUS(turn(&server, &reader), AULA_STATUS_IO_ERROR);
  AULA_CHECK(server.connections == AULA_RTSP_NATIVE_DEFAULT_RECONNECTS + 1U);
  client_close(&reader);
  camera_close(&server);
}

static void test_request_is_queued_once_while_connecting(void) {
  struct pollfd connected;
  camera server;
  client reader;
  camera_open(&server);
  client_open(&reader, &server, 0);
  connected.fd = reader.context->fd;
  connected.events = POLLOUT;
  AULA_CHECK(poll(&connected, 1U, 10000) == 1);
  AULA_CHECK_STATUS(aula_rtsp_native_start_request(reader.context),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(aula_rtsp_native_start_request(reader.context),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  client_close(&reader);
  camera_close(&server);
}

static void test_channels_of_the_answer_are_used(void) {
  camera server;
  client reader;
  camera_open(&server);
  server.video_transport =
      "Transport: RTP/AVP/TCP;unicast;interleaved=4-5;ssrc=1\r\n";
  server.audio_transport = "transport: RTP/AVP/TCP;interleaved=6-7\r\n";
  client_open(&reader, &server, 0);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  camera_frame(&server, 4);
  AULA_CHECK_STATUS(run(&server, &reader, has_frame), AULA_STATUS_OK);
  client_close(&reader);
  camera_close(&server);
}

static void test_unusable_transport_ends_the_handshake(const char *video,
                                                       const char *audio,
                                                       int use_udp) {
  camera server;
  client reader;
  camera_open(&server);
  server.video_transport = video;
  server.audio_transport = audio;
  client_open(&reader, &server, use_udp);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_INVALID_DATA);
  client_close(&reader);
  camera_close(&server);
}

static void camera_udp_frame(camera *server, int fd) {
  static const uint8_t idr[] = {0x65, 0x55, 0x55, 0x55, 0x55};
  const uint8_t *units[] = {sps, pps, idr};
  const size_t lengths[] = {sizeof(sps), sizeof(pps), sizeof(idr)};
  size_t index;
  server->timestamp += 3000U;
  for (index = 0U; index < 3U; ++index) {
    uint8_t packet[128];
    size_t size = rtp_packet(server, packet, index == 2U, units[index],
                             lengths[index]);
    (void)sendto(fd, packet, size, 0,
                 (const struct sockaddr *)&server->udp_target,
                 sizeof(server->udp_target));
  }
}

static void test_server_ports_of_the_answer_are_used(void) {
  camera server;
  client reader;
  uint16_t port;
  int stranger;
  camera_open(&server);
  client_open(&reader, &server, 1);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  /* A sender the answer did not name, even if it is the first to arrive. */
  stranger = udp_socket(&port);
  camera_udp_frame(&server, stranger);
  AULA_CHECK_STATUS(run_for(&server, &reader, has_frame, 100U),
                    AULA_STATUS_TIMEOUT);
  server.sequence = 5000U;
  camera_udp_frame(&server, server.udp_rtp);
  AULA_CHECK_STATUS(run(&server, &reader, has_frame), AULA_STATUS_OK);
  (void)close(stranger);
  client_close(&reader);
  camera_close(&server);
}

static void test_answer_without_server_ports_is_refused(void) {
  camera server;
  client reader;
  camera_open(&server);
  server.no_server_port = 1;
  client_open(&reader, &server, 1);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_INVALID_DATA);
  client_close(&reader);
  camera_close(&server);
}

static void test_camera_sdp_variants_are_accepted(void) {
  static const char *const sessions[] = {
      "v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 h264/90000\r\n"
      "a=fmtp:96 Profile-Level-Id=42c01f\r\na=control:track1\r\n"
      "m=audio 0 RTP/AVP 97\r\na=rtpmap:97 mpeg4-generic/48000/1\r\n"
      "a=fmtp:97 mode=AAC-hbr;Config=1188\r\na=control:track2\r\n",
      "v=0\r\nm=video 0 RTP/AVP 96\r\n"
      "a=fmtp:96 profile-level-id=42c01f\r\na=rtpmap:96 H264/90000\r\n"
      "a=control:track1\r\nm=audio 0 RTP/AVP 97\r\n"
      "a=fmtp:97 mode=AAC-hbr;config=1188\r\n"
      "a=rtpmap:97 MPEG4-GENERIC/48000/1\r\na=control:track2\r\n",
      "v=0\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
      "a=fmtp:96 profile-level-id=42c01f\r\na=control:trackID=1\r\n"
      "m=audio 0 RTP/AVP 97\r\na=rtpmap:97 mpeg4-generic/48000/1\r\n"
      "a=fmtp:97 mode=AAC-hbr;config=1188\r\na=control:trackID=2\r\n"};
  aula_rtsp_uri uri;
  size_t index;
  AULA_CHECK_STATUS(aula_rtsp_parse_authorized_uri(
      "rtsp://127.0.0.1:554/movie", "127.0.0.1", &uri), AULA_STATUS_OK);
  for (index = 0U; index < 3U; ++index) {
    aula_rtsp_native_tracks tracks;
    AULA_CHECK_STATUS(aula_rtsp_sdp_select_native_tracks(&uri,
        (aula_bytes){(const uint8_t *)sessions[index],
                     strlen(sessions[index])}, &tracks), AULA_STATUS_OK);
    AULA_CHECK(tracks.h264_payload_type == 96U &&
               tracks.aac_payload_type == 97U &&
               tracks.aac.sample_rate == 48000U &&
               strcmp(tracks.h264.profile_level_id, "42c01f") == 0);
  }
}

static void test_media_before_play_answer_is_dropped(void) {
  camera server;
  client reader;
  camera_open(&server);
  server.frame_before_play = 1;
  client_open(&reader, &server, 0);
  AULA_CHECK_STATUS(run(&server, &reader, playing), AULA_STATUS_OK);
  AULA_CHECK(reader.frames == 0U);
  expect_frame(&server, &reader);
  client_close(&reader);
  camera_close(&server);
}

/* Discovery blocks, so the camera runs in its own process. It sends no media,
 * as if the first keyframe were far off. */
static pid_t camera_fork(camera *server) {
  pid_t child = fork();
  if (child < 0) exit(EXIT_FAILURE);
  if (child == 0) {
    const struct timespec pause = {0, 500000L};
    (void)alarm(10U);
    for (;;) {
      camera_step(server);
      (void)nanosleep(&pause, NULL);
    }
  }
  return child;
}

static aula_status discover(const char *backend, int no_profile,
                            const char *known_profile,
                            aula_endpoint *endpoint) {
  static char uri[64];
  static aula_config_view view;
  camera server;
  pid_t child;
  aula_status status;
  camera_open(&server);
  server.no_profile = no_profile;
  child = camera_fork(&server);
  view.sip_transaction_timeout_ms = 300U;
  (void)memset(endpoint, 0, sizeof(*endpoint));
  endpoint->view = &view;
  endpoint->backend_config = client_config(&server, uri);
  endpoint->backend_config.name = backend;
  if (known_profile != NULL) {
    (void)snprintf(endpoint->source_h264_profile_level_id,
                   sizeof(endpoint->source_h264_profile_level_id), "%s",
                   known_profile);
    endpoint->source_h264_profile_present = 1;
  }
  status = endpoint_discover_source_h264(endpoint);
  (void)kill(child, SIGKILL);
  (void)waitpid(child, NULL, 0);
  camera_close(&server);
  return status;
}

static void test_late_keyframe_uses_the_profile_of_the_sdp(void) {
  static aula_endpoint endpoint;
  AULA_CHECK_STATUS(discover("rtsp_native", 0, NULL, &endpoint),
                    AULA_STATUS_OK);
  AULA_CHECK(endpoint.source_h264_profile_present == 1);
  AULA_CHECK(strcmp(endpoint.source_h264_profile_level_id, "42c01f") == 0);
  /* A profile once read from the stream is worth more than the SDP. */
  AULA_CHECK_STATUS(discover("rtsp_native", 0, "42e01f", &endpoint),
                    AULA_STATUS_OK);
  AULA_CHECK(strcmp(endpoint.source_h264_profile_level_id, "42e01f") == 0);
  AULA_CHECK_STATUS(discover("rtsp_native", 1, NULL, &endpoint),
                    AULA_STATUS_TIMEOUT);
  AULA_CHECK(endpoint.source_h264_profile_present == 0);
}

static void test_both_backend_names_offer_the_camera_profile(void) {
  static aula_endpoint endpoint;
  aula_sdp_codec codec;
  char fmtp[64];
  size_t count = 0U;
  (void)memset(&endpoint, 0, sizeof(endpoint));
  endpoint.backend_config.name = "rtsp_gst_process";
  /* Without a discovery there is no video to offer. */
  AULA_CHECK(endpoint_video_codecs(&endpoint, &codec, fmtp, sizeof(fmtp),
                                   &count) == NULL);
  AULA_CHECK_STATUS(discover("rtsp_gst_process", 0, NULL, &endpoint),
                    AULA_STATUS_OK);
  AULA_CHECK(endpoint_video_codecs(&endpoint, &codec, fmtp, sizeof(fmtp),
                                   &count) == &codec);
  AULA_CHECK(count == 1U &&
             strcmp(fmtp, "packetization-mode=1;profile-level-id=42c01f") == 0);
}

int main(void) {
  (void)signal(SIGPIPE, SIG_IGN);
  if (setenv("AULA_SIPD_ENABLE_LOCAL_RTSP", "1", 1) != 0) return EXIT_FAILURE;
  test_reconnect_survives_error_status();
  test_first_handshake_error_stays_final();
  test_changed_stream_stays_final();
  test_profile_of_the_sdp_is_not_compared();
  test_camera_without_get_parameter_stays_connected();
  test_forgotten_session_is_reconnected();
  test_silent_camera_is_reconnected();
  test_stream_without_rtp_is_reconnected();
  test_reconnect_limit_covers_a_camera_without_media();
  test_media_renews_the_reconnects();
  test_reconnect_limit_ends_with_io_error();
  test_media_before_play_answer_is_dropped();
  test_request_is_queued_once_while_connecting();
  test_channels_of_the_answer_are_used();
  test_unusable_transport_ends_the_handshake("", NULL, 0);
  test_unusable_transport_ends_the_handshake(
      "Transport: RTP/AVP/TCP;unicast\r\n", NULL, 0);
  test_unusable_transport_ends_the_handshake(
      "Transport: RTP/AVP/TCP;interleaved=1-1\r\n", NULL, 0);
  test_unusable_transport_ends_the_handshake(
      "Transport: RTP/AVP/TCP;interleaved=256-257\r\n", NULL, 0);
  test_unusable_transport_ends_the_handshake(
      "Transport: RTP/AVP;client_port=1-2;server_port=3-4\r\n", NULL, 0);
  test_unusable_transport_ends_the_handshake(
      NULL, "Transport: RTP/AVP/TCP;interleaved=0-1\r\n", 0);
  test_server_ports_of_the_answer_are_used();
  test_answer_without_server_ports_is_refused();
  test_camera_sdp_variants_are_accepted();
  test_late_keyframe_uses_the_profile_of_the_sdp();
  test_both_backend_names_offer_the_camera_profile();
  return aula_test_result("test_rtsp_client");
}
