/* Bounded, redacted per-request log: one line per request handled by
 * aula_gateway_handle and per preview start or refusal. Lines carry only the method, the route path, the
 * status, the error code, the nginx-supplied client address and the
 * duration: never bodies, cookies, CSRF tokens, idempotency keys, usernames,
 * query strings or diagnostics export identifiers. Three fixed budgets per
 * minute bound the volume: refused or failed requests, successful reads and
 * successful state-changing requests each have their own, so neither
 * continuous polling nor a flood of refused requests can hide an admin
 * action. */
#define _POSIX_C_SOURCE 200809L

#include "gateway_internal.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#define GATEWAY_LOG_WINDOW_SECONDS 60U
#define GATEWAY_LOG_AUDIT_LINES_PER_WINDOW 30U
#define GATEWAY_LOG_READ_LINES_PER_WINDOW 12U
#define GATEWAY_LOG_WRITE_LINES_PER_WINDOW 120U
#define GATEWAY_LOG_EXPORT_PREFIX "/zoom/api/v1/diagnostics/export/"

/* Copies `source` up to `stop` (or its end), replacing any character outside
 * `allowed` so request-controlled text cannot forge or split a log line. */
static void copy_field(char *destination, size_t capacity, const char *source,
                       const char *allowed, char stop) {
  size_t index = 0U;
  if (source == NULL || source[0] == '\0') {
    (void)snprintf(destination, capacity, "-");
    return;
  }
  for (; source[index] != '\0' && source[index] != stop && index + 1U < capacity; ++index)
    destination[index] = strchr(allowed, source[index]) != NULL ? source[index] : '?';
  destination[index] = '\0';
}

static void response_code(char *destination, size_t capacity, const char *body) {
  const char *code = strstr(body, "\"code\":\"");
  size_t index = 0U;
  if (code == NULL) {
    (void)snprintf(destination, capacity, "-");
    return;
  }
  code += 8;
  for (; ((code[index] >= 'A' && code[index] <= 'Z') || code[index] == '_') &&
         index + 1U < capacity; ++index)
    destination[index] = code[index];
  destination[index] = '\0';
  if (index == 0U) (void)snprintf(destination, capacity, "-");
}

static int request_is_refused(const aula_gateway_response *response, int handled) {
  return !handled || response->status >= 400U;
}

static int request_is_read(const aula_gateway_request *request) {
  return request->method != NULL && strcmp(request->method, "GET") == 0;
}

/* Takes one line from the audit (`audit`), write (`write`) or read budget for
 * the current minute. Reports lines any budget dropped in the previous minute
 * through `suppressed`. */
static int take_log_budget_locked(aula_gateway *gateway, uint64_t now, int audit, int write,
                                  unsigned int *suppressed) {
  uint64_t window = now / GATEWAY_LOG_WINDOW_SECONDS;
  unsigned int *lines = audit ? &gateway->log_lines :
      write ? &gateway->log_write_lines : &gateway->log_read_lines;
  unsigned int limit = audit ? GATEWAY_LOG_AUDIT_LINES_PER_WINDOW :
      write ? GATEWAY_LOG_WRITE_LINES_PER_WINDOW : GATEWAY_LOG_READ_LINES_PER_WINDOW;
  int allowed;
  *suppressed = 0U;
  if (window != gateway->log_window) {
    *suppressed = gateway->log_suppressed;
    gateway->log_window = window;
    gateway->log_lines = 0U;
    gateway->log_read_lines = 0U;
    gateway->log_write_lines = 0U;
    gateway->log_suppressed = 0U;
  }
  allowed = *lines < limit;
  if (allowed) ++*lines;
  else if (gateway->log_suppressed < UINT_MAX) ++gateway->log_suppressed;
  return allowed;
}

static int take_log_budget(aula_gateway *gateway, uint64_t now, int audit, int write,
                           unsigned int *suppressed) {
  int allowed;
  if (!gateway_state_lock(gateway)) return 0;
  allowed = take_log_budget_locked(gateway, now, audit, write, suppressed);
  gateway_state_unlock(gateway);
  return allowed;
}

static void emit(const aula_gateway *gateway, const char *line) {
  if (gateway->config.log_line != NULL)
    gateway->config.log_line(gateway->config.log_context, line);
  else
    (void)fprintf(stderr, "%s\n", line);
}

void gateway_log_request(aula_gateway *gateway, const aula_gateway_request *request,
                         const aula_gateway_response *response, int handled,
                         uint64_t elapsed_milliseconds) {
  static const char route_characters[] =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/_.-";
  char method[8];
  char route[65];
  char client[46];
  char code[33];
  char line[256];
  unsigned int suppressed;
  if (gateway == NULL || request == NULL || response == NULL ||
      !take_log_budget(gateway, request->now, request_is_refused(response, handled),
                       !request_is_refused(response, handled) && !request_is_read(request),
                       &suppressed))
    return;
  if (suppressed != 0U) {
    (void)snprintf(line, sizeof(line),
                   "aula-gateway: request log suppressed=%u in the previous minute", suppressed);
    emit(gateway, line);
  }
  copy_field(method, sizeof(method), request->method, "ABCDEFGHIJKLMNOPQRSTUVWXYZ", '\0');
  if (request->path != NULL &&
      /* Flawfinder: ignore - argument NUL-terminated */
      strncmp(request->path, GATEWAY_LOG_EXPORT_PREFIX, strlen(GATEWAY_LOG_EXPORT_PREFIX)) == 0)
    (void)snprintf(route, sizeof(route), "%s<id>", GATEWAY_LOG_EXPORT_PREFIX);
  else
    copy_field(route, sizeof(route), request->path, route_characters, '?');
  copy_field(client, sizeof(client), request->client_identity, "0123456789abcdefABCDEF.:", '\0');
  if (handled) response_code(code, sizeof(code), response->body);
  else (void)snprintf(code, sizeof(code), "GATEWAY_FAILURE");
  (void)snprintf(line, sizeof(line),
                 "aula-gateway: request method=%s route=%s status=%u code=%s client=%s ms=%llu",
                 method, route, handled ? response->status : 500U, code, client,
                 (unsigned long long)elapsed_milliseconds);
  emit(gateway, line);
}

void aula_gateway_log_response(aula_gateway *gateway, const aula_gateway_request *request,
                               const aula_gateway_response *response,
                               uint64_t elapsed_milliseconds) {
  gateway_log_request(gateway, request, response, 1, elapsed_milliseconds);
}

void gateway_log_notice_locked(aula_gateway *gateway, uint64_t now, const char *text) {
  char line[128];
  unsigned int suppressed;
  if (!take_log_budget_locked(gateway, now, 1, 0, &suppressed)) return;
  if (suppressed != 0U) {
    (void)snprintf(line, sizeof(line),
                   "aula-gateway: request log suppressed=%u in the previous minute", suppressed);
    emit(gateway, line);
  }
  (void)snprintf(line, sizeof(line), "aula-gateway: %s", text);
  emit(gateway, line);
}
