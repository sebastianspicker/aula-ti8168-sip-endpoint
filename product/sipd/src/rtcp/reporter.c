#include "aula_sipd/rtcp.h"

#include "aula_sipd/platform.h"

#include <stdlib.h>
#include <string.h>

#define AULA_RTCP_CNAME_BYTES 256U

struct aula_rtcp_reporter {
  aula_rtcp_reporter_config config;
  char cname[AULA_RTCP_CNAME_BYTES];
  aula_rtcp_reporter_state state;
};

static int aula_rtcp_cname_is_valid(const char *cname) {
  size_t index;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (cname == NULL || cname[0] == '\0' || strlen(cname) >= AULA_RTCP_CNAME_BYTES) return 0;
  for (index = 0U; cname[index] != '\0'; ++index) {
    unsigned char c = (unsigned char)cname[index];
    if (c < 0x21U || c > 0x7eU) return 0;
  }
  return 1;
}

static void aula_rtcp_reporter_record_time(uint64_t *out_time) {
  uint64_t now = 0U;
  if (aula_platform_monotonic_now(&now) == AULA_STATUS_OK) *out_time = now;
}

static aula_status aula_rtcp_reporter_is_due(const aula_rtcp_reporter *reporter,
                                               uint64_t previous_report_ns) {
  uint64_t now_ns;
  uint64_t interval_ns;
  if (aula_platform_monotonic_now(&now_ns) != AULA_STATUS_OK) return AULA_STATUS_IO_ERROR;
  interval_ns = (uint64_t)reporter->config.report_interval_ms * UINT64_C(1000000);
  if (previous_report_ns != 0U && now_ns >= previous_report_ns &&
      now_ns - previous_report_ns < interval_ns) return AULA_STATUS_AGAIN;
  return AULA_STATUS_OK;
}

aula_status aula_rtcp_reporter_create(const aula_rtcp_reporter_config *config,
                                        aula_rtcp_reporter **out_reporter) {
  aula_rtcp_reporter *reporter;
  if (config == NULL || out_reporter == NULL || *out_reporter != NULL || config->local_ssrc == 0U ||
      config->report_interval_ms == 0U || !aula_rtcp_cname_is_valid(config->local_cname)) {
    return AULA_STATUS_INVALID_ARGUMENT;
  }
  reporter = (aula_rtcp_reporter *)calloc(1U, sizeof(*reporter));
  if (reporter == NULL) return AULA_STATUS_INTERNAL_ERROR;
  reporter->config = *config;
  /* nosemgrep */ /* Flawfinder: ignore - length bounded */
  (void)memcpy(reporter->cname, config->local_cname, strlen(config->local_cname) + 1U);
  reporter->config.local_cname = reporter->cname;
  reporter->state.local_ssrc = config->local_ssrc;
  *out_reporter = reporter;
  return AULA_STATUS_OK;
}

aula_status aula_rtcp_reporter_build_sender_report(aula_rtcp_reporter *reporter,
                                                      const aula_rtcp_sender_metrics *metrics,
                                                      aula_mutable_bytes *output) {
  aula_status status;
  if (reporter == NULL || metrics == NULL || metrics->ssrc != reporter->state.local_ssrc) {
    return AULA_STATUS_INVALID_ARGUMENT;
  }
  status = aula_rtcp_reporter_is_due(reporter, reporter->state.last_sender_report_ns);
  if (status != AULA_STATUS_OK) return status;
  status = aula_rtcp_build_sender_report(metrics, output);
  if (status != AULA_STATUS_OK) return status;
  status = aula_rtcp_append_sdes_cname(reporter->state.local_ssrc, reporter->cname, output);
  if (status == AULA_STATUS_OK) aula_rtcp_reporter_record_time(&reporter->state.last_sender_report_ns);
  return status;
}

aula_status aula_rtcp_reporter_build_receiver_report(aula_rtcp_reporter *reporter,
                                                        const aula_rtcp_report_metrics *metrics,
                                                        aula_mutable_bytes *output) {
  aula_rtcp_report_metrics report_metrics;
  aula_status status;
  if (reporter == NULL || metrics == NULL || metrics->report_block_ssrc == 0U) {
    return AULA_STATUS_INVALID_ARGUMENT;
  }
  status = aula_rtcp_reporter_is_due(reporter, reporter->state.last_receiver_report_ns);
  if (status != AULA_STATUS_OK) return status;
  report_metrics = *metrics;
  report_metrics.reporter_ssrc = reporter->state.local_ssrc;
  status = aula_rtcp_build_receiver_report(&report_metrics, output);
  if (status != AULA_STATUS_OK) return status;
  status = aula_rtcp_append_sdes_cname(reporter->state.local_ssrc, reporter->cname, output);
  if (status == AULA_STATUS_OK) aula_rtcp_reporter_record_time(&reporter->state.last_receiver_report_ns);
  return status;
}

aula_status aula_rtcp_reporter_build_bye(aula_rtcp_reporter *reporter,
                                           aula_mutable_bytes *output) {
  aula_status status;
  if (reporter == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  if (reporter->state.bye_sent) return AULA_STATUS_STATE_ERROR;
  status = aula_rtcp_build_bye(reporter->state.local_ssrc, output);
  if (status == AULA_STATUS_OK) {
    reporter->state.bye_sent = 1;
  }
  return status;
}

void aula_rtcp_reporter_destroy(aula_rtcp_reporter *reporter) {
  if (reporter != NULL) {
    (void)memset(reporter, 0, sizeof(*reporter));
    free(reporter);
  }
}
