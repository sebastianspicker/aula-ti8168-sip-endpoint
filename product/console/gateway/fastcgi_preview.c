#define _POSIX_C_SOURCE 200809L
#include "fastcgi_preview.h"

#include "preview/preview_flv.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define AULA_PREVIEW_CONNECT_TIMEOUT_MS 2000
#define AULA_PREVIEW_LEASE_POLL_MS 1000
/* Both limits can be shortened by the adapter test. */
#ifndef AULA_PREVIEW_IDLE_MS
#define AULA_PREVIEW_IDLE_MS 10000U
#endif
#ifndef AULA_PREVIEW_FIRST_PICTURE_MS
#define AULA_PREVIEW_FIRST_PICTURE_MS 10000U
#endif
#define AULA_PREVIEW_ACCESS_UNIT_BYTES (2U * 1024U * 1024U)

typedef struct preview_output {
  FCGX_Request *request;
  aula_fastcgi_server *server;
  const aula_gateway_request *api_request;
  int headers_written;
} preview_output;

static void write_gateway_response(FCGX_Request *request,
                                   const aula_gateway_response *response) {
  (void)FCGX_FPrintF(request->out, "Status: %u\r\nContent-Type: %s\r\n",
                    response->status, response->content_type);
  if (response->set_cookie[0] != '\0') {
    (void)FCGX_FPrintF(request->out, "Set-Cookie: %s\r\n",
                      response->set_cookie);
  }
  (void)FCGX_FPrintF(request->out,
                    "Cache-Control: no-store\r\n"
                    "X-Content-Type-Options: nosniff\r\n\r\n%s",
                    response->body);
}

static void write_preview_error(FCGX_Request *request,
                                aula_fastcgi_server *server,
                                const aula_gateway_request *api_request,
                                unsigned int status, const char *code,
                                const char *message) {
  aula_gateway_response response = {0};
  response.status = status;
  (void)snprintf(response.content_type, sizeof(response.content_type),
                 "application/json");
  (void)snprintf(response.body, sizeof(response.body),
                 "{\"revision\":1,\"ok\":false,\"error\":{\"code\":\"%s\","
                 "\"message\":\"%s\"}}",
                 code, message);
  write_gateway_response(request, &response);
  aula_gateway_log_response(&server->gateway, api_request, &response, 0U);
}

int aula_fastcgi_is_preview_path(const char *path) {
  return path != NULL &&
         strcmp(path, "/zoom/api/v1/media/preview.flv") == 0;
}

static int reserve_preview(aula_fastcgi_server *server,
                           const aula_gateway_request *request,
                           aula_gateway_preview_lease *lease,
                           aula_gateway_response *response) {
  int authorized;
  authorized = aula_gateway_preview_authorize(&server->gateway, request, lease,
                                               response);
  (void)pthread_mutex_lock(&server->preview_mutex);
  if (authorized && server->preview_busy) authorized = -1;
  if (authorized == 1) server->preview_busy = 1;
  (void)pthread_mutex_unlock(&server->preview_mutex);
  return authorized;
}

static void release_preview(aula_fastcgi_server *server) {
  (void)pthread_mutex_lock(&server->preview_mutex);
  server->preview_busy = 0;
  (void)pthread_mutex_unlock(&server->preview_mutex);
}

static int lease_is_valid(aula_fastcgi_server *server,
                          const aula_gateway_preview_lease *lease) {
  return aula_gateway_preview_lease_valid(&server->gateway, lease,
                                           aula_gateway_clock_seconds());
}

static int wait_for_descriptor(int descriptor, short events, int timeout_ms) {
  struct pollfd poll_descriptor = {descriptor, events, 0};
  int result;
  do {
    result = poll(&poll_descriptor, 1U, timeout_ms);
  } while (result < 0 && errno == EINTR);
  return result == 1 && (poll_descriptor.revents & events) != 0 &&
         (poll_descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0;
}

static int connect_preview_socket(const aula_gateway_config *config) {
  struct sockaddr_in address;
  int descriptor;
  int flags;
  int error = 0;
  socklen_t error_length = sizeof(error);
  descriptor = socket(AF_INET, SOCK_STREAM, 0);
  if (descriptor < 0) return -1;
  flags = fcntl(descriptor, F_GETFL, 0);
  if (flags < 0 || fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) != 0) {
    (void)close(descriptor);
    return -1;
  }
  (void)memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_port = htons(config->preview_rtsp_port);
  if (inet_pton(AF_INET, config->preview_rtsp_ipv4, &address.sin_addr) != 1) {
    (void)close(descriptor);
    return -1;
  }
  if (connect(descriptor, (const struct sockaddr *)&address,
              sizeof(address)) == 0) return descriptor;
  if (errno != EINPROGRESS ||
      !wait_for_descriptor(descriptor, POLLOUT,
                           AULA_PREVIEW_CONNECT_TIMEOUT_MS) ||
      getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &error, &error_length) != 0 ||
      error != 0) {
    (void)close(descriptor);
    return -1;
  }
  return descriptor;
}

static int send_all(int descriptor, aula_bytes bytes) {
  size_t offset = 0U;
  while (offset < bytes.length) {
    ssize_t written;
    if (!wait_for_descriptor(descriptor, POLLOUT,
                             AULA_PREVIEW_CONNECT_TIMEOUT_MS)) return 0;
    written = send(descriptor, bytes.data + offset, bytes.length - offset,
#ifdef MSG_NOSIGNAL
                   MSG_NOSIGNAL
#else
                   0
#endif
    );
    if (written > 0) {
      offset += (size_t)written;
    } else if (written == 0 || (errno != EINTR && errno != EAGAIN &&
                                errno != EWOULDBLOCK)) {
      return 0;
    }
  }
  return 1;
}

static aula_status write_flv(void *context, aula_bytes bytes) {
  preview_output *output = (preview_output *)context;
  size_t offset = 0U;
  if (!output->headers_written) {
    if (FCGX_FPrintF(output->request->out,
                    "Status: 200 OK\r\nContent-Type: video/x-flv\r\n"
                    "Cache-Control: no-store\r\n"
                    "X-Content-Type-Options: nosniff\r\n\r\n") < 0) {
      return AULA_STATUS_IO_ERROR;
    }
    output->headers_written = 1;
    {
      const aula_gateway_response started = {.status = 200U};
      aula_gateway_log_response(&output->server->gateway, output->api_request,
                                &started, 0U);
    }
  }
  while (offset < bytes.length) {
    size_t remaining = bytes.length - offset;
    int chunk = remaining > (size_t)INT_MAX ? INT_MAX : (int)remaining;
    int written = FCGX_PutStr((const char *)bytes.data + offset, chunk,
                              output->request->out);
    if (written != chunk) return AULA_STATUS_IO_ERROR;
    offset += (size_t)written;
  }
  return AULA_STATUS_OK;
}

static int consume_reader_output(int descriptor,
                                 const aula_mutable_bytes *request_bytes,
                                 const aula_preview_access_unit *unit,
                                 aula_preview_flv_mux *mux,
                                 preview_output *output) {
  if (request_bytes->length != 0U &&
      !send_all(descriptor, (aula_bytes){request_bytes->data,
                                         request_bytes->length})) return 0;
  if (unit->annex_b.length != 0U &&
      aula_preview_flv_mux_write(mux, unit, write_flv, output) !=
          AULA_STATUS_OK) return 0;
  return 1;
}

static int pump_reader(int descriptor, aula_preview_reader *reader,
                       aula_preview_flv_mux *mux, preview_output *output,
                       aula_bytes input) {
  uint8_t request_storage[AULA_PREVIEW_REQUEST_BYTES];
  aula_mutable_bytes request_bytes = {
      .data = request_storage,
      .capacity = sizeof(request_storage),
      .length = 0U,
  };
  aula_preview_access_unit unit;
  aula_status status = aula_preview_reader_push(reader, input,
                                                  &request_bytes, &unit);
  while (status == AULA_STATUS_OK) {
    if (!consume_reader_output(descriptor, &request_bytes, &unit, mux, output))
      return 0;
    status = aula_preview_reader_drain(reader, &request_bytes, &unit);
  }
  return status == AULA_STATUS_AGAIN;
}

static int open_preview_source(aula_fastcgi_server *server,
                               aula_preview_reader **out_reader,
                               int *out_descriptor) {
  uint8_t initial_request[AULA_PREVIEW_REQUEST_BYTES];
  aula_preview_reader_config reader_config;
  aula_mutable_bytes request_bytes = {
      .data = initial_request,
      .capacity = sizeof(initial_request),
      .length = 0U,
  };
  *out_reader = NULL;
  *out_descriptor = -1;
  (void)memset(&reader_config, 0, sizeof(reader_config));
  if (inet_pton(AF_INET, server->gateway.config.preview_rtsp_ipv4,
                reader_config.target_ipv4) != 1) return 0;
  reader_config.target_port = server->gateway.config.preview_rtsp_port;
  reader_config.maximum_access_unit_bytes = AULA_PREVIEW_ACCESS_UNIT_BYTES;
  if (aula_preview_reader_create(&reader_config, out_reader) != AULA_STATUS_OK)
    return 0;
  *out_descriptor = connect_preview_socket(&server->gateway.config);
  if (*out_descriptor >= 0 &&
      aula_preview_reader_start(*out_reader, &request_bytes) ==
          AULA_STATUS_OK &&
      send_all(*out_descriptor,
               (aula_bytes){request_bytes.data, request_bytes.length})) {
    return 1;
  }
  if (*out_descriptor >= 0) (void)close(*out_descriptor);
  *out_descriptor = -1;
  aula_preview_reader_destroy(*out_reader);
  *out_reader = NULL;
  return 0;
}

static int wait_for_preview_input(int descriptor) {
  struct pollfd poll_descriptor = {descriptor, POLLIN, 0};
  int result;
  do {
    result = poll(&poll_descriptor, 1U, AULA_PREVIEW_LEASE_POLL_MS);
  } while (result < 0 && errno == EINTR);
  if (result <= 0) return result;
  if ((poll_descriptor.revents & POLLIN) != 0) return 1;
  return -1;
}

static int preview_now_ms(uint64_t *milliseconds) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
  *milliseconds = (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_nsec / 1000000U;
  return 1;
}

static int send_keepalive(int descriptor, aula_preview_reader *reader,
                          uint64_t now) {
  uint8_t storage[AULA_PREVIEW_REQUEST_BYTES];
  aula_mutable_bytes request = {storage, sizeof(storage), 0U};
  if (aula_preview_reader_keepalive(reader, now, &request) != AULA_STATUS_OK)
    return 0;
  return request.length == 0U ||
      send_all(descriptor, (aula_bytes){request.data, request.length});
}

static void pump_preview_connection(
    FCGX_Request *request, aula_fastcgi_server *server,
    const aula_gateway_preview_lease *lease, int descriptor,
    aula_preview_reader *reader, aula_preview_flv_mux *mux,
    preview_output *output) {
  uint8_t input[8192];
  uint64_t connected_at;
  uint64_t last_media;
  uint64_t media_seen = 0U;
  if (!preview_now_ms(&connected_at)) return;
  last_media = connected_at;
  while (lease_is_valid(server, lease)) {
    int readiness = wait_for_preview_input(descriptor);
    uint64_t now;
    ssize_t received;
    if (readiness < 0) return;
    /* Idle counts media only, so keepalive replies do not hold the slot. */
    if (!preview_now_ms(&now) || now - last_media > AULA_PREVIEW_IDLE_MS ||
        (!output->headers_written &&
         now - connected_at > AULA_PREVIEW_FIRST_PICTURE_MS) ||
        !send_keepalive(descriptor, reader, now)) return;
    if (readiness == 0) continue;
    received = recv(descriptor, input, sizeof(input), 0);
    if (received > 0) {
      if (!pump_reader(descriptor, reader, mux, output,
                       (aula_bytes){input, (size_t)received})) return;
      if (output->headers_written && FCGX_FFlush(request->out) != 0) return;
      if (aula_preview_reader_media_messages(reader) != media_seen) {
        media_seen = aula_preview_reader_media_messages(reader);
        if (!preview_now_ms(&last_media)) return;
      }
      continue;
    }
    if (received == 0) {
      (void)aula_preview_reader_eof(reader);
      return;
    }
    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return;
  }
}

static void stream_preview(FCGX_Request *request, aula_fastcgi_server *server,
                           const aula_gateway_request *api_request,
                           const aula_gateway_preview_lease *lease) {
  aula_preview_reader *reader = NULL;
  aula_preview_flv_mux mux;
  preview_output output = {request, server, api_request, 0};
  int descriptor = -1;
  if (open_preview_source(server, &reader, &descriptor)) {
    aula_preview_flv_mux_init(&mux);
    pump_preview_connection(request, server, lease, descriptor, reader, &mux,
                            &output);
  }
  if (descriptor >= 0) (void)close(descriptor);
  aula_preview_reader_destroy(reader);
  if (!output.headers_written) {
    write_preview_error(request, server, api_request, 503U,
                        "PREVIEW_SOURCE_UNAVAILABLE",
                        "local preview source is unavailable");
  }
}

void aula_fastcgi_handle_preview(FCGX_Request *request,
                                  aula_fastcgi_server *server,
                                  const aula_gateway_request *api_request) {
  aula_gateway_preview_lease lease;
  aula_gateway_response response;
  int reserved = reserve_preview(server, api_request, &lease, &response);
  if (reserved == 0) {
    write_gateway_response(request, &response);
    aula_gateway_log_response(&server->gateway, api_request, &response, 0U);
    return;
  }
  if (reserved < 0) {
    write_preview_error(request, server, api_request, 409U,
                        "PREVIEW_SOURCE_BUSY",
                        "local preview source is already in use");
    return;
  }
  stream_preview(request, server, api_request, &lease);
  release_preview(server);
}
