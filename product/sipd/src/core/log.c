#define _POSIX_C_SOURCE 200809L

#include "aula_sipd/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>

#define AULA_LOG_LINE_BYTES 1024U

/* The logger whose level and budget apply to diagnostic lines, if any. */
static aula_logger *diagnostic_logger;

struct aula_logger {
  aula_log_config config;
  uint64_t interval_start_ns;
  uint32_t emitted;
  uint32_t suppressed;
  int syslog_open;
};

static uint64_t logger_now_ns(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0U;
  return ((uint64_t)now.tv_sec * UINT64_C(1000000000)) + (uint64_t)now.tv_nsec;
}

static const char *level_name(aula_log_level level);

static int format_event_line(char *line, size_t capacity, const aula_log_event *event,
                             uint64_t now) {
  const char *correlation = event->correlation_id == NULL ? "-" : event->correlation_id;
  const char *state = event->call_state == NULL ? "-" : event->call_state;
  const char *reason = event->reason_code == NULL ? "-" : event->reason_code;
  return snprintf(line, capacity,
                    "{\"level\":\"%s\",\"component\":\"%s\",\"event\":\"%s\",\"correlation_id\":\"%s\",\"call_state\":\"%s\",\"reason_code\":\"%s\",\"monotonic_ns\":%llu,\"rx_rendering\":false}",
                    level_name(event->level), event->component, event->event,
                    correlation, state, reason, (unsigned long long)now);
}

static int is_one_of(const char *value, const char *const *allowed,
                     size_t allowed_count, int required) {
  size_t index;
  if (value == NULL) return required ? 0 : 1;
  for (index = 0U; index < allowed_count; ++index)
    if (strcmp(value, allowed[index]) == 0) return 1;
  return 0;
}

static int is_correlation_id(const char *value) {
  size_t index;
  if (value == NULL) return 1;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (strlen(value) != 32U) return 0;
  for (index = 0U; index < 32U; ++index)
    if (!((value[index] >= '0' && value[index] <= '9') ||
          (value[index] >= 'a' && value[index] <= 'f'))) return 0;
  return 1;
}

static const char *level_name(aula_log_level level) {
  switch (level) {
    case AULA_LOG_DEBUG: return "debug";
    case AULA_LOG_INFO: return "info";
    case AULA_LOG_NOTICE: return "notice";
    case AULA_LOG_WARNING: return "warning";
    case AULA_LOG_ERROR: return "error";
  }
  return "invalid";
}

static int syslog_priority(aula_log_level level) {
  switch (level) {
    case AULA_LOG_DEBUG: return LOG_DEBUG;
    case AULA_LOG_INFO: return LOG_INFO;
    case AULA_LOG_NOTICE: return LOG_NOTICE;
    case AULA_LOG_WARNING: return LOG_WARNING;
    case AULA_LOG_ERROR: return LOG_ERR;
  }
  return LOG_ERR;
}

static aula_status emit_line(aula_logger *logger, const char *line, aula_log_level level) {
  if (logger->config.sink == AULA_LOG_SINK_SYSLOG) {
    syslog(syslog_priority(level), "%s", line);
  } else if (fputs(line, stderr) < 0 || fputc('\n', stderr) == EOF) {
    return AULA_STATUS_IO_ERROR;
  }
  return AULA_STATUS_OK;
}

static aula_status emit_summary(aula_logger *logger) {
  char line[AULA_LOG_LINE_BYTES];
  int written;
  if (logger->suppressed == 0U) return AULA_STATUS_OK;
  written = snprintf(line, sizeof(line),
                     "{\"level\":\"notice\",\"component\":\"logger\",\"event\":\"rate_summary\",\"suppressed\":%u,\"rx_rendering\":false}",
                     logger->suppressed);
  if (written < 0 || (size_t)written >= sizeof(line)) return AULA_STATUS_INTERNAL_ERROR;
  logger->suppressed = 0U;
  return emit_line(logger, line, AULA_LOG_NOTICE);
}

static aula_status prepare_interval(aula_logger *logger, uint64_t now) {
  uint64_t duration;
  if (now == 0U) return AULA_STATUS_IO_ERROR;
  duration = (uint64_t)logger->config.interval_seconds * UINT64_C(1000000000);
  if (logger->interval_start_ns == 0U) {
    logger->interval_start_ns = now;
    return AULA_STATUS_OK;
  }
  if (now - logger->interval_start_ns >= duration) {
    aula_status status = emit_summary(logger);
    logger->interval_start_ns = now;
    logger->emitted = 0U;
    return status;
  }
  return AULA_STATUS_OK;
}

static aula_status validate_event(const aula_log_event *event) {
  static const char *const components[] = {"core", "endpoint", "logger", "sip", "sdp",
    "rtp", "rtcp", "media", "backend", "platform", "control"};
  static const char *const events[] = {"state", "created", "destroyed", "event_failure",
    "rate_summary", "invite_accept_failed", "media_target_rejected"};
  static const char *const states[] = {"idle", "resolving", "inviting", "early",
    "establishing_media", "established", "terminating", "backing_off", "failed",
    "terminated", "stopped", "terminal_failure"};
  static const char *const reasons[] = {"ok", "local_ready", "transaction_rejected",
    "orderly_stop", "timeout", "transport_error", "media_error", "transient_failure",
    "sdp_negotiation_failed", "missing_sdp_answer", "media_prepare_failed",
    "media_commit_failed", "sip_peer_not_pinned", "external_policy_rejected",
    "sip_peer_address_mismatch"};
  if (event == NULL || event->level < AULA_LOG_DEBUG || event->level > AULA_LOG_ERROR || event->rx_rendering != 0 ||
      !is_one_of(event->component, components, sizeof(components) / sizeof(components[0]), 1) ||
      !is_one_of(event->event, events, sizeof(events) / sizeof(events[0]), 1) ||
      !is_correlation_id(event->correlation_id) ||
      !is_one_of(event->call_state, states, sizeof(states) / sizeof(states[0]), 0) ||
      !is_one_of(event->reason_code, reasons, sizeof(reasons) / sizeof(reasons[0]), 0))
    return AULA_STATUS_SECURITY_ERROR;
  return AULA_STATUS_OK;
}

aula_status aula_log_create(const aula_log_config *config, aula_logger **out_logger) {
  aula_logger *logger;
  if (config == NULL || out_logger == NULL || *out_logger != NULL ||
      (config->sink != AULA_LOG_SINK_STDERR && config->sink != AULA_LOG_SINK_SYSLOG) ||
      config->minimum_level < AULA_LOG_DEBUG || config->minimum_level > AULA_LOG_ERROR ||
      config->maximum_events_per_interval == 0U || config->maximum_events_per_interval > 10000U ||
      config->interval_seconds == 0U || config->interval_seconds > 86400U) return AULA_STATUS_INVALID_ARGUMENT;
  logger = (aula_logger *)calloc(1U, sizeof(*logger));
  if (logger == NULL) return AULA_STATUS_INTERNAL_ERROR;
  logger->config = *config;
  if (config->sink == AULA_LOG_SINK_SYSLOG) { openlog("aula-sipd", LOG_PID | LOG_NDELAY, LOG_DAEMON); logger->syslog_open = 1; }
  *out_logger = logger;
  return AULA_STATUS_OK;
}

/* Whether one more line of this level may be written now. */
static aula_status admit_line(aula_logger *logger, aula_log_level level, uint64_t now) {
  aula_status status;
  if (level < logger->config.minimum_level) return AULA_STATUS_END;
  status = prepare_interval(logger, now);
  if (status != AULA_STATUS_OK) return status;
  if (logger->emitted >= logger->config.maximum_events_per_interval) {
    ++logger->suppressed;
    return AULA_STATUS_AGAIN;
  }
  ++logger->emitted;
  return AULA_STATUS_OK;
}

aula_status aula_log_write(aula_logger *logger, const aula_log_event *event) {
  char line[AULA_LOG_LINE_BYTES];
  uint64_t now;
  int written;
  aula_status status;
  if (logger == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  status = validate_event(event);
  if (status != AULA_STATUS_OK) return status;
  now = event->monotonic_ns == 0U ? logger_now_ns() : event->monotonic_ns;
  written = format_event_line(line, sizeof(line), event, now);
  if (written < 0 || (size_t)written >= sizeof(line)) return AULA_STATUS_LIMIT_EXCEEDED;
  status = admit_line(logger, event->level, now);
  if (status == AULA_STATUS_END) return AULA_STATUS_OK;
  return status == AULA_STATUS_OK ? emit_line(logger, line, event->level) : status;
}

void aula_log_use_for_diagnostics(aula_logger *logger) { diagnostic_logger = logger; }

void aula_log_diagnostic(aula_log_level level, const char *format, ...) {
  char line[AULA_LOG_LINE_BYTES];
  va_list arguments;
  int written;
  if (diagnostic_logger != NULL &&
      admit_line(diagnostic_logger, level, logger_now_ns()) != AULA_STATUS_OK) return;
  va_start(arguments, format);
  written = vsnprintf(line, sizeof(line), format, arguments);
  va_end(arguments);
  if (written < 0) return;
  (void)fprintf(stderr, "aula-sipd: %s\n", line);
  (void)fflush(stderr);
}

void aula_log_destroy(aula_logger *logger) {
  if (logger != NULL) {
    (void)emit_summary(logger);
    if (logger->syslog_open) closelog();
    (void)memset(logger, 0, sizeof(*logger));
    free(logger);
  }
}
