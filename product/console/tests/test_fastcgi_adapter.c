/* The FastCGI adapter's real workers and preview path, driven over loopback
 * TCP: stop signal, accept failures, held-back bodies and the camera preview.
 * Each case forks the server, so no case inherits another's workers. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L

#include "gateway_test.h"

#define AULA_PREVIEW_IDLE_MS 1300U
#define AULA_PREVIEW_FIRST_PICTURE_MS 600U

#define main gateway_adapter_main
#define FCGX_Accept_r test_accept
#include "../gateway/fastcgi_main.c"
#undef FCGX_Accept_r
#undef main
#include "../gateway/fastcgi_preview.c"

#include "gateway_internal.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/wait.h>

#define TEST_ORIGIN "https://aula.test"
#define SESSION_PATH "/zoom/api/v1/auth/session"
#define PREVIEW_PATH "/zoom/api/v1/media/preview.flv"
#define CHILD_LIFETIME_SECONDS 20U

int FCGX_Accept_r(FCGX_Request *request);

/* Accept injection, copied into the forked server: after `accept_skip` calls,
 * the next `accept_failures` calls fail with `accept_error`. */
static atomic_int accept_skip;
static atomic_int accept_failures;
static int accept_error;

int test_accept(FCGX_Request *request) {
  if (atomic_fetch_sub(&accept_skip, 1) <= 0 &&
      atomic_fetch_sub(&accept_failures, 1) > 0) {
    errno = accept_error;
    return -accept_error;
  }
  return FCGX_Accept_r(request);
}

typedef struct child_server {
  pid_t pid;
  uint16_t port;
} child_server;

static aula_fastcgi_server test_server;
/* Two viewer sessions; requests use the one selected by `session`. */
static char session_cookie[2][128];
static char session_csrf[2][65];
static int session;
/* Request log lines of the forked server. */
static int log_pipe[2];

static void pipe_log(void *context, const char *line) {
  (void)context;
  (void)dprintf(log_pipe[1], "%s\n", line);
}

static void pause_milliseconds(long milliseconds) {
  struct timespec wait = {milliseconds / 1000, (milliseconds % 1000) * 1000000L};
  (void)nanosleep(&wait, NULL);
}

static int listen_loopback(uint16_t *port) {
  struct sockaddr_in address;
  socklen_t length = sizeof(address);
  int descriptor = socket(AF_INET, SOCK_STREAM, 0);
  (void)memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (descriptor < 0 ||
      bind(descriptor, (const struct sockaddr *)&address, sizeof(address)) != 0 ||
      listen(descriptor, 16) != 0 ||
      getsockname(descriptor, (struct sockaddr *)&address, &length) != 0) {
    perror("loopback listener");
    exit(1);
  }
  *port = ntohs(address.sin_port);
  return descriptor;
}

static int connect_loopback(uint16_t port) {
  struct sockaddr_in address;
  int descriptor = socket(AF_INET, SOCK_STREAM, 0);
  (void)memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(port);
  if (descriptor >= 0 &&
      connect(descriptor, (const struct sockaddr *)&address, sizeof(address)) != 0) {
    (void)close(descriptor);
    return -1;
  }
  return descriptor;
}

static void prepare_gateway(void) {
  aula_gateway_config config;
  int index;
  aula_gateway_account *account = &test_server.gateway.accounts[0];
  (void)memset(&config, 0, sizeof(config));
  config.allowed_origin = TEST_ORIGIN;
  config.log_line = pipe_log;
  config.preview_enabled = 1;
  config.preview_rtsp_ipv4 = "127.0.0.1";
  aula_gateway_init(&test_server.gateway, &config);
  account->configured = 1;
  account->role = AULA_GATEWAY_ROLE_VIEWER;
  (void)snprintf(account->username, sizeof(account->username), "viewer");
  for (index = 0; index < 2; ++index) {
    char set_cookie[256] = {0};
    GATEWAY_CHECK(gateway_new_session(&test_server.gateway, "viewer",
                                      AULA_GATEWAY_ROLE_VIEWER,
                                      aula_gateway_clock_seconds(), set_cookie,
                                      session_csrf[index]) != NULL);
    (void)snprintf(session_cookie[index], sizeof(session_cookie[index]), "%.*s",
                   (int)strcspn(set_cookie, ";"), set_cookie);
  }
}

static child_server start_server(void) {
  child_server child;
  int listener = listen_loopback(&child.port);
  child.pid = fork();
  if (child.pid == 0) {
    (void)alarm(CHILD_LIFETIME_SECONDS);
    if (!initialize_fastcgi() ||
        pthread_mutex_init(&test_server.preview_mutex, NULL) != 0) _exit(70);
    test_server.listener = listener;
    _exit(start_workers(&test_server) ? 0 : 72);
  }
  (void)close(listener);
  return child;
}

/* Returns 1 and the wait status when the child exits within the limit. */
static int wait_for_exit(pid_t pid, int milliseconds, int *status) {
  int waited;
  for (waited = 0; waited < milliseconds; waited += 10) {
    if (waitpid(pid, status, WNOHANG) == pid) return 1;
    pause_milliseconds(10);
  }
  return 0;
}

static void stop_child(pid_t pid) {
  int status;
  (void)kill(pid, SIGKILL);
  (void)waitpid(pid, &status, 0);
}

static size_t add_record(uint8_t *message, size_t used, uint8_t type,
                         const uint8_t *body, size_t length) {
  const uint8_t header[8] = {1U, type, 0U, 1U, (uint8_t)(length >> 8U),
                             (uint8_t)length, 0U, 0U};
  (void)memcpy(message + used, header, sizeof(header));
  if (length != 0U) (void)memcpy(message + used + sizeof(header), body, length);
  return used + sizeof(header) + length;
}

static size_t add_param(uint8_t *params, size_t used, const char *name,
                        const char *value) {
  size_t name_length = strlen(name);
  size_t value_length = strlen(value);
  params[used++] = (uint8_t)name_length;
  params[used++] = (uint8_t)value_length;
  (void)memcpy(params + used, name, name_length);
  used += name_length;
  (void)memcpy(params + used, value, value_length);
  return used + value_length;
}

/* Sends one request. An announced but unfinished body stays held back. */
static int send_fastcgi(uint16_t port, const char *method, const char *path,
                        const char *content_length, int finish) {
  static const uint8_t begin[8] = {0U, 1U, 0U, 0U, 0U, 0U, 0U, 0U};
  uint8_t params[1024];
  uint8_t message[2048];
  size_t used = 0U;
  size_t length;
  int descriptor = connect_loopback(port);
  used = add_param(params, used, "REQUEST_METHOD", method);
  used = add_param(params, used, "DOCUMENT_URI", path);
  used = add_param(params, used, "REQUEST_URI", path);
  used = add_param(params, used, "QUERY_STRING", "");
  used = add_param(params, used, "CONTENT_LENGTH", content_length);
  used = add_param(params, used, "AULA_CLIENT_ID", "192.0.2.10");
  used = add_param(params, used, "HTTP_ORIGIN", TEST_ORIGIN);
  used = add_param(params, used, "HTTP_COOKIE", session_cookie[session]);
  used = add_param(params, used, "HTTP_X_CSRF_TOKEN", session_csrf[session]);
  used = add_param(params, used, "HTTP_IDEMPOTENCY_KEY", "adapter-test-key-0001");
  length = add_record(message, 0U, 1U, begin, sizeof(begin));
  length = add_record(message, length, 4U, params, used);
  length = add_record(message, length, 4U, NULL, 0U);
  if (finish) length = add_record(message, length, 5U, NULL, 0U);
  GATEWAY_CHECK(descriptor >= 0 &&
                send(descriptor, message, length, 0) == (ssize_t)length);
  return descriptor;
}

typedef struct fastcgi_reply {
  uint8_t wire[65536];
  size_t wire_length;
  char out[65536];
  size_t out_length;
  int ended;
} fastcgi_reply;

/* Collects STDOUT until the request ends, `needle` appears or time runs out. */
static int read_reply(int descriptor, fastcgi_reply *reply, const char *needle,
                      int milliseconds) {
  uint64_t now = 0U;
  uint64_t deadline = 0U;
  (void)gateway_monotonic_milliseconds(&now);
  deadline = now + (uint64_t)milliseconds;
  while (!reply->ended && now < deadline) {
    struct pollfd item = {descriptor, POLLIN, 0};
    ssize_t count;
    if (needle != NULL && strstr(reply->out, needle) != NULL) return 1;
    if (poll(&item, 1U, (int)(deadline - now)) == 1) {
      count = recv(descriptor, reply->wire + reply->wire_length,
                   sizeof(reply->wire) - reply->wire_length, 0);
      if (count <= 0) {
        reply->ended = 1;
        break;
      }
      reply->wire_length += (size_t)count;
      while (reply->wire_length >= 8U) {
        size_t body = ((size_t)reply->wire[4] << 8U) | reply->wire[5];
        size_t record = 8U + body + reply->wire[6];
        if (reply->wire_length < record) break;
        if (reply->wire[1] == 6U && body < sizeof(reply->out) - reply->out_length) {
          (void)memcpy(reply->out + reply->out_length, reply->wire + 8U, body);
          reply->out_length += body;
          reply->out[reply->out_length] = '\0';
        }
        if (reply->wire[1] == 3U) reply->ended = 1;
        reply->wire_length -= record;
        (void)memmove(reply->wire, reply->wire + record, reply->wire_length);
      }
    }
    (void)gateway_monotonic_milliseconds(&now);
  }
  return needle != NULL && strstr(reply->out, needle) != NULL;
}

/* One whole exchange; true when the reply contains `needle`. */
static int request_answers(uint16_t port, const char *path, const char *needle,
                           int milliseconds) {
  static fastcgi_reply reply;
  int descriptor = send_fastcgi(port, "GET", path, "0", 1);
  int found;
  (void)memset(&reply, 0, sizeof(reply));
  found = read_reply(descriptor, &reply, needle, milliseconds);
  (void)close(descriptor);
  return found;
}

static void test_stop_signal_ends_the_workers(void) {
  child_server child = start_server();
  int status = 0;
  int exited;
  GATEWAY_CHECK(request_answers(child.port, SESSION_PATH, "Status: 200", 2000));
  (void)kill(child.pid, SIGTERM);
  exited = wait_for_exit(child.pid, 2000, &status);
  GATEWAY_CHECK(exited);
  GATEWAY_CHECK(exited && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
  if (!exited) stop_child(child.pid);
}

static void test_preview_body_is_refused_before_it_arrives(void) {
  child_server child = start_server();
  static fastcgi_reply reply;
  int held[4];
  size_t index;
  for (index = 0U; index < 4U; ++index)
    held[index] = send_fastcgi(child.port, "GET", PREVIEW_PATH, "1024", 0);
  (void)memset(&reply, 0, sizeof(reply));
  GATEWAY_CHECK(read_reply(held[0], &reply, "Status: 400", 1000));
  GATEWAY_CHECK(request_answers(child.port, SESSION_PATH, "Status: 200", 4000));
  for (index = 0U; index < 4U; ++index) (void)close(held[index]);
  stop_child(child.pid);
}

static void test_temporary_accept_failure_keeps_the_workers(void) {
  child_server child;
  accept_error = EMFILE;
  atomic_store(&accept_failures, (int)AULA_GATEWAY_WORKERS);
  child = start_server();
  atomic_store(&accept_failures, 0);
  GATEWAY_CHECK(request_answers(child.port, SESSION_PATH, "Status: 200", 2000));
  stop_child(child.pid);
}

static void test_permanent_accept_failure_ends_the_process(void) {
  child_server child;
  int status = 0;
  int exited;
  accept_error = EBADF;
  atomic_store(&accept_skip, 2);
  atomic_store(&accept_failures, 1);
  child = start_server();
  atomic_store(&accept_skip, 0);
  atomic_store(&accept_failures, 0);
  exited = wait_for_exit(child.pid, 2000, &status);
  GATEWAY_CHECK(exited);
  GATEWAY_CHECK(exited && WIFEXITED(status) && WEXITSTATUS(status) == 72);
  if (!exited) stop_child(child.pid);
}

typedef enum camera_mode {
  CAMERA_GOOD,
  CAMERA_WITHOUT_KEYFRAME,
  CAMERA_STOPS_AFTER_KEYFRAME
} camera_mode;

typedef struct camera {
  pid_t pid;
  int events; /* one 'K' per keepalive received */
} camera;

static void camera_reply(int descriptor, const char *request) {
  static const char sdp[] =
      "v=0\r\ns=x\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\n"
      "a=rtpmap:96 H264/90000\r\na=control:track1\r\n";
  const char *cseq = strstr(request, "CSeq: ");
  const char *body = strncmp(request, "DESCRIBE ", 9U) == 0 ? sdp : "";
  char reply[512];
  int length = snprintf(reply, sizeof(reply),
      "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: abc;timeout=3\r\n"
      "Content-Length: %zu\r\n\r\n%s",
      cseq == NULL ? 0 : atoi(cseq + 6), strlen(body), body);
  (void)send(descriptor, reply, (size_t)length, 0);
}

static int camera_packet(int descriptor, uint16_t *sequence, uint32_t timestamp,
                         int marker, const uint8_t *nal, size_t length) {
  uint8_t packet[64] = {'$', 0U, 0U, 0U, 0x80U, 96U};
  packet[3] = (uint8_t)(12U + length);
  if (marker) packet[5] |= 0x80U;
  packet[6] = (uint8_t)(*sequence >> 8U);
  packet[7] = (uint8_t)*sequence;
  ++*sequence;
  packet[8] = (uint8_t)(timestamp >> 24U);
  packet[9] = (uint8_t)(timestamp >> 16U);
  packet[10] = (uint8_t)(timestamp >> 8U);
  packet[11] = (uint8_t)timestamp;
  (void)memcpy(packet + 16U, nal, length);
  return send(descriptor, packet, 16U + length, 0) == (ssize_t)(16U + length);
}

static int camera_picture(int descriptor, uint16_t *sequence, uint32_t index,
                          int keyframe) {
  static const uint8_t sps[] = {0x67, 0x42, 0x00, 0x1e, 0xab, 0x40};
  static const uint8_t pps[] = {0x68, 0xce, 0x3c, 0x80};
  static const uint8_t idr[] = {0x65, 0x88, 0x84, 1, 2, 3};
  static const uint8_t p[] = {0x41, 0x9a, 1, 2, 3};
  uint32_t timestamp = index * 3600U;
  if (!keyframe)
    return camera_packet(descriptor, sequence, timestamp, 1, p, sizeof(p));
  return camera_packet(descriptor, sequence, timestamp, 0, sps, sizeof(sps)) &&
      camera_packet(descriptor, sequence, timestamp, 0, pps, sizeof(pps)) &&
      camera_packet(descriptor, sequence, timestamp, 1, idr, sizeof(idr));
}

static void camera_serve(int descriptor, camera_mode mode, int events) {
  char input[4096];
  size_t length = 0U;
  uint16_t sequence = 0U;
  uint32_t frame = 0U;
  int playing = 0;
  for (;;) {
    struct pollfd item = {descriptor, POLLIN, 0};
    char *end;
    if (poll(&item, 1U, playing ? 40 : 2000) == 1) {
      ssize_t count = recv(descriptor, input + length, sizeof(input) - 1U - length, 0);
      if (count <= 0) return;
      length += (size_t)count;
      input[length] = '\0';
      while ((end = strstr(input, "\r\n\r\n")) != NULL) {
        size_t used = (size_t)(end - input) + 4U;
        camera_reply(descriptor, input);
        if (strncmp(input, "PLAY ", 5U) == 0) playing = 1;
        if (strncmp(input, "GET_PARAMETER ", 14U) == 0) (void)write(events, "K", 1U);
        length -= used;
        (void)memmove(input, input + used, length + 1U);
      }
      continue;
    }
    if (!playing) return;
    if (mode != CAMERA_STOPS_AFTER_KEYFRAME || frame == 0U) {
      if (!camera_picture(descriptor, &sequence, frame,
                          mode != CAMERA_WITHOUT_KEYFRAME && frame % 10U == 0U))
        return;
    }
    ++frame;
  }
}

static camera start_camera(camera_mode mode) {
  camera started;
  uint16_t port;
  int events[2];
  int listener = listen_loopback(&port);
  GATEWAY_CHECK(pipe(events) == 0);
  test_server.gateway.config.preview_rtsp_port = port;
  started.pid = fork();
  if (started.pid == 0) {
    (void)alarm(CHILD_LIFETIME_SECONDS);
    for (;;) {
      int descriptor = accept(listener, NULL, NULL);
      if (descriptor < 0) _exit(1);
      camera_serve(descriptor, mode, events[1]);
      (void)close(descriptor);
    }
  }
  (void)close(listener);
  (void)close(events[1]);
  started.events = events[0];
  return started;
}

static void stop_camera(camera *started) {
  stop_child(started->pid);
  (void)close(started->events);
}

/* Drains the log pipe and counts the lines that contain `needle`. */
static unsigned int logged(const char *needle) {
  char text[4096] = {0};
  char *line = text;
  struct pollfd item = {log_pipe[0], POLLIN, 0};
  unsigned int count = 0U;
  size_t length = 0U;
  while (poll(&item, 1U, 100) == 1 && length < sizeof(text) - 1U) {
    ssize_t received = read(log_pipe[0], text + length, sizeof(text) - 1U - length);
    if (received <= 0) break;
    length += (size_t)received;
  }
  while (needle[0] != '\0' && (line = strstr(line, needle)) != NULL) {
    ++count;
    ++line;
  }
  return count;
}

static void test_preview_streams_until_logout(void) {
  camera source = start_camera(CAMERA_GOOD);
  child_server child = start_server();
  static fastcgi_reply stream;
  struct pollfd keepalive = {source.events, POLLIN, 0};
  static fastcgi_reply reply;
  int descriptor;
  int logout;
  int waited;
  (void)logged("");
  (void)memset(&stream, 0, sizeof(stream));
  session = 0;
  descriptor = send_fastcgi(child.port, "GET", PREVIEW_PATH, "0", 1);
  GATEWAY_CHECK(read_reply(descriptor, &stream, "FLV", 2000));
  GATEWAY_CHECK(strstr(stream.out, "Status: 200") != NULL);
  GATEWAY_CHECK(logged("method=GET route=" PREVIEW_PATH " status=200 code=-") == 1U);
  session = 1;
  GATEWAY_CHECK(request_answers(child.port, PREVIEW_PATH, "PREVIEW_SOURCE_BUSY", 1000));
  GATEWAY_CHECK(logged("route=" PREVIEW_PATH " status=409 code=PREVIEW_SOURCE_BUSY") == 1U);
  GATEWAY_CHECK(poll(&keepalive, 1U, 2000) == 1);
  session = 0;
  (void)memset(&reply, 0, sizeof(reply));
  logout = send_fastcgi(child.port, "POST", "/zoom/api/v1/auth/logout", "0", 1);
  GATEWAY_CHECK(read_reply(logout, &reply, "logged_out", 1000));
  (void)close(logout);
  for (waited = 0; waited < 30 && !stream.ended; ++waited) {
    stream.out_length = 0U;
    (void)read_reply(descriptor, &stream, NULL, 100);
  }
  GATEWAY_CHECK(stream.ended);
  (void)close(descriptor);
  (void)logged("");
  GATEWAY_CHECK(request_answers(child.port, PREVIEW_PATH, "Status: 401", 1000));
  GATEWAY_CHECK(logged("method=GET route=" PREVIEW_PATH " status=401") == 1U);
  session = 1;
  GATEWAY_CHECK(request_answers(child.port, PREVIEW_PATH, "Status: 200", 2000));
  session = 0;
  stop_child(child.pid);
  stop_camera(&source);
}

static void test_preview_without_a_keyframe_gives_up(void) {
  camera source = start_camera(CAMERA_WITHOUT_KEYFRAME);
  child_server child = start_server();
  GATEWAY_CHECK(request_answers(child.port, PREVIEW_PATH, "Status: 503", 1800));
  /* The slot is free again: the next viewer is not told that it is busy. */
  GATEWAY_CHECK(request_answers(child.port, PREVIEW_PATH, "Status: 503", 1800));
  stop_child(child.pid);
  stop_camera(&source);
}

/* Answered keepalives do not make up for missing video. */
static void test_preview_ends_when_video_stops(void) {
  camera source = start_camera(CAMERA_STOPS_AFTER_KEYFRAME);
  child_server child = start_server();
  static fastcgi_reply stream;
  int descriptor;
  (void)memset(&stream, 0, sizeof(stream));
  descriptor = send_fastcgi(child.port, "GET", PREVIEW_PATH, "0", 1);
  (void)read_reply(descriptor, &stream, NULL, 3000);
  GATEWAY_CHECK(strstr(stream.out, "Status: 200") != NULL);
  GATEWAY_CHECK(stream.ended);
  (void)close(descriptor);
  stop_child(child.pid);
  stop_camera(&source);
}

int main(void) {
  static void (*const cases[])(void) = {
      test_stop_signal_ends_the_workers,
      test_preview_body_is_refused_before_it_arrives,
      test_temporary_accept_failure_keeps_the_workers,
      test_permanent_accept_failure_ends_the_process,
      test_preview_streams_until_logout,
      test_preview_without_a_keyframe_gives_up,
      test_preview_ends_when_video_stops};
  pid_t running[sizeof(cases) / sizeof(cases[0])];
  size_t index;
  (void)signal(SIGPIPE, SIG_IGN);
  prepare_gateway();
  /* The cases wait on the server's time limits, so they run side by side. */
  for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
    running[index] = fork();
    if (running[index] == 0) {
      (void)alarm(CHILD_LIFETIME_SECONDS);
      GATEWAY_CHECK(pipe(log_pipe) == 0);
      cases[index]();
      _exit(gateway_test_failures != 0);
    }
  }
  for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
    int status = 0;
    GATEWAY_CHECK(waitpid(running[index], &status, 0) == running[index] &&
                  WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }
  return gateway_test_result("test_fastcgi_adapter");
}
