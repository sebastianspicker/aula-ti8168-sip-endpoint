#include "endpoint_internal.h"
#include "../sdp/negotiated_private.h"
#include "../sip/pjsip_readiness.h"

#include <string.h>

/* PJSIP gives up a transaction after 32 s; this only catches what it misses. */
#define AULA_ENDPOINT_CLOSE_SECONDS UINT64_C(35)
/* A call that lasted this long was no failure, so redials count anew. */
#define AULA_ENDPOINT_STABLE_SECONDS UINT64_C(30)

static int matches_client_final(const aula_sip_event *event,
                                aula_sip_method method) {
  return event != NULL && event->kind == AULA_SIP_EVENT_FINAL_RESPONSE &&
         event->transaction.role == AULA_SIP_TRANSACTION_ROLE_CLIENT &&
         event->transaction.method == method &&
         event->response.cseq_method == method &&
         event->transaction.cseq_number != 0U &&
         event->response.cseq_number == event->transaction.cseq_number;
}

aula_status endpoint_finish_call(aula_endpoint *endpoint, aula_call_event event) {
  endpoint_release_pending_media(endpoint);
  endpoint_release_media(endpoint);
  endpoint_retire_dialog(endpoint);
  aula_sip_adapter_clear_outbound_target(endpoint->adapter);
  return aula_call_apply_event(endpoint->call, event, NULL);
}

aula_status endpoint_lose_call(aula_endpoint *endpoint) {
  if (aula_call_get_state(endpoint->call) == AULA_CALL_TERMINATING)
    return endpoint_finish_call(endpoint, AULA_CALL_EVENT_TERMINATION_COMPLETE);
  endpoint_retry(endpoint, 0U);
  return AULA_STATUS_OK;
}

void endpoint_await_close(aula_endpoint *endpoint) {
  endpoint->close_deadline_ns = endpoint_deadline_in(AULA_ENDPOINT_CLOSE_SECONDS);
}

/* The call is already given up here, and only the peer's last answer is due. */
static int is_closing(const aula_endpoint *endpoint) {
  aula_call_state state = aula_call_get_state(endpoint->call);
  return state == AULA_CALL_TERMINATING || state == AULA_CALL_FAILED;
}

/* The peer's answer crossed our CANCEL. The adapter has acknowledged it. */
static aula_status finish_late_invite(aula_endpoint *endpoint,
                                       const aula_sip_event *event) {
  if (event->response.status_code < 300U && endpoint->dialog != NULL &&
      aula_sip_adapter_send_bye(endpoint->dialog) == AULA_STATUS_OK) {
    endpoint_await_close(endpoint);
    return AULA_STATUS_OK;
  }
  return endpoint_lose_call(endpoint);
}

/* Only fixed stage labels and numeric status cross this diagnostic path. */
static void log_accept_failure(aula_endpoint *endpoint, const char *reason,
                                aula_status status) {
  endpoint_log(endpoint, AULA_LOG_WARNING, "invite_accept_failed", reason);
  aula_log_diagnostic(AULA_LOG_WARNING, "accept-stage=%s code=%d", reason,
                      (int)status);
}

/* The operator's mute and video-off choices hold for the whole call, across
 * reconnects and re-INVITEs. Callers fail the new session if this fails. */
static aula_status apply_operator_media(const aula_endpoint *endpoint,
                                        aula_media_session *session) {
  aula_status status = AULA_STATUS_OK;
  if (endpoint->operator_audio_muted != 0)
    status = aula_media_session_set_audio_muted(session, 1);
  if (status == AULA_STATUS_OK && endpoint->operator_video_disabled != 0)
    status = aula_media_session_set_video_transmit_enabled(session, 0);
  return status;
}

static aula_status accept_invite(aula_endpoint *endpoint,
                                  const aula_sip_event *event) {
  aula_sdp_negotiated_session *negotiated = NULL;
  aula_status status = aula_call_apply_event(
      endpoint->call, AULA_CALL_EVENT_ACCEPTED, NULL);
  if (status == AULA_STATUS_OK &&
      event->response.session_description.length > endpoint->view->limits.sdp_bytes) {
    status = AULA_STATUS_LIMIT_EXCEEDED;
    log_accept_failure(endpoint, "sdp_negotiation_failed", status);
  } else if (status == AULA_STATUS_OK && event->response.has_sdp != 0) {
    status = endpoint->sip_config.profile == AULA_ZOOM_PROFILE_DIRECT_CRC ?
        aula_sdp_negotiate_remote_answer_direct_crc(
            endpoint->offer, event->response.session_description, &negotiated) :
        aula_sdp_negotiate_remote_answer(
            endpoint->offer, event->response.session_description, &negotiated);
    if (status != AULA_STATUS_OK) {
      log_accept_failure(endpoint, "sdp_negotiation_failed", status);
    }
  } else if (status == AULA_STATUS_OK) {
    status = AULA_STATUS_INVALID_DATA;
    log_accept_failure(endpoint, "missing_sdp_answer", status);
  }
  if (status == AULA_STATUS_OK) {
    status = aula_media_session_prepare(endpoint->media, negotiated);
    if (status != AULA_STATUS_OK) {
      log_accept_failure(endpoint, "media_prepare_failed", status);
    }
  }
  if (status == AULA_STATUS_OK) {
    status = aula_media_session_commit(endpoint->media);
    if (status == AULA_STATUS_OK) status = apply_operator_media(endpoint, endpoint->media);
    if (status != AULA_STATUS_OK) {
      log_accept_failure(endpoint, "media_commit_failed", status);
    }
  }
  aula_sdp_negotiated_session_destroy(negotiated);
  if (status == AULA_STATUS_OK)
    status = aula_call_apply_event(endpoint->call,
                                    AULA_CALL_EVENT_MEDIA_READY, NULL);
  if (status != AULA_STATUS_OK) {
    endpoint_media_failure(endpoint);
    return status;
  }
  endpoint->last_endpoint_error = AULA_STATUS_OK;
  endpoint->stable_deadline_ns = endpoint_deadline_in(AULA_ENDPOINT_STABLE_SECONDS);
  return AULA_STATUS_OK;
}

static aula_status finish_invite(aula_endpoint *endpoint,
                                  const aula_sip_event *event) {
  endpoint->invite_deadline_ns = 0U;
  if (is_closing(endpoint)) return finish_late_invite(endpoint, event);
  if (event->response.status_code < 300U && event->is_duplicate == 0)
    return accept_invite(endpoint, event);
  if (event->response.status_code >= 300U &&
      event->response.final_classification == AULA_SIP_FINAL_TRANSIENT) {
    endpoint_retry(endpoint, event->response.retry_after_seconds);
    return AULA_STATUS_OK;
  }
  if (event->response.status_code >= 300U)
    return endpoint_finish_call(endpoint, AULA_CALL_EVENT_PERMANENT_FAILURE);
  return AULA_STATUS_OK;
}

static aula_status final_response(aula_endpoint *endpoint,
                                   const aula_sip_event *event) {
  if (matches_client_final(event, AULA_SIP_METHOD_BYE))
    return is_closing(endpoint) ? endpoint_lose_call(endpoint) : AULA_STATUS_OK;
  if (matches_client_final(event, AULA_SIP_METHOD_CANCEL))
    return AULA_STATUS_OK;
  if (matches_client_final(event, AULA_SIP_METHOD_INVITE))
    return finish_invite(endpoint, event);
  return AULA_STATUS_OK;
}

static aula_status remote_ack(aula_endpoint *endpoint,
                               const aula_sip_event *event) {
  aula_status status;
  if (endpoint->reinvite_pending == 0 ||
      event->transaction.role != AULA_SIP_TRANSACTION_ROLE_SERVER ||
      event->transaction.method != AULA_SIP_METHOD_ACK ||
      event->transaction.cseq_number != endpoint->reinvite_cseq)
    return AULA_STATUS_OK;
  status = aula_media_session_commit(endpoint->pending_media);
  if (status == AULA_STATUS_OK) status = apply_operator_media(endpoint, endpoint->pending_media);
  if (status == AULA_STATUS_OK) {
    aula_pjsip_media_readiness_cancel();
    endpoint_destroy_media_session(&endpoint->media);
    endpoint->media = endpoint->pending_media;
    endpoint->pending_media = NULL;
    endpoint->reserved = endpoint->pending_reserved;
    (void)memset(&endpoint->pending_reserved, 0,
                 sizeof(endpoint->pending_reserved));
  } else {
    endpoint_release_pending_media(endpoint);
    return status;
  }
  endpoint->reinvite_pending = 0;
  endpoint->reinvite_deadline_ns = 0U;
  aula_sdp_negotiated_session_destroy(endpoint->staged_reinvite);
  endpoint->staged_reinvite = NULL;
  endpoint->reinvite_cseq = 0U;
  return status;
}

/* Without a usable password the driver reports the refusal itself next, which
 * ends the call. Here PJSIP still needs the session. */
static aula_status answer_challenge(aula_endpoint *endpoint) {
  return endpoint->dialog == NULL
      ? AULA_STATUS_STATE_ERROR
      : aula_sip_adapter_continue_digest(endpoint->dialog);
}

static int is_retry_event(aula_sip_event_kind kind) {
  return kind == AULA_SIP_EVENT_TRANSPORT_ERROR ||
         kind == AULA_SIP_EVENT_TRANSACTION_TIMEOUT;
}

static aula_status dispatch_resolved_peer(aula_endpoint *endpoint) {
  return aula_call_get_state(endpoint->call) == AULA_CALL_RESOLVING
             ? aula_call_apply_event(endpoint->call,
                                      AULA_CALL_EVENT_RESOLVED, NULL)
             : AULA_STATUS_OK;
}

static aula_status dispatch_provisional(aula_endpoint *endpoint,
                                         const aula_sip_event *event) {
  return event->transaction.role == AULA_SIP_TRANSACTION_ROLE_CLIENT &&
                 event->transaction.method == AULA_SIP_METHOD_INVITE
             ? aula_call_apply_event(endpoint->call,
                                      AULA_CALL_EVENT_PROVISIONAL, NULL)
             : AULA_STATUS_OK;
}

static int is_remote_hangup_event(aula_sip_event_kind kind) {
  return kind == AULA_SIP_EVENT_REMOTE_BYE ||
         kind == AULA_SIP_EVENT_REMOTE_CANCEL ||
         kind == AULA_SIP_EVENT_SESSION_TERMINATED;
}

static aula_status dispatch_remaining_event(aula_endpoint *endpoint,
                                             const aula_sip_event *event) {
  switch (event->kind) {
    case AULA_SIP_EVENT_REINVITE:
      return endpoint_stage_reinvite(endpoint, event);
    case AULA_SIP_EVENT_REMOTE_ACK:
      return remote_ack(endpoint, event);
    case AULA_SIP_EVENT_DIGEST_CHALLENGE:
      return answer_challenge(endpoint);
    case AULA_SIP_EVENT_TRANSPORT_FALLBACK:
      return AULA_STATUS_OK;
    default:
      return AULA_STATUS_INVALID_DATA;
  }
}

static int is_rejected_certificate(const aula_sip_event *event) {
  return event->kind == AULA_SIP_EVENT_TRANSPORT_ERROR &&
         event->reason_code != NULL &&
         strcmp(event->reason_code, AULA_SIP_REASON_CERTIFICATE_REJECTED) == 0;
}

static int is_lost_attempt(const aula_sip_event *event) {
  return event->kind == AULA_SIP_EVENT_SESSION_TERMINATED &&
         strcmp(event->reason_code, AULA_SIP_REASON_CONNECTION_LOST) == 0;
}

static aula_status dispatch_event(aula_endpoint *endpoint,
                                   const aula_sip_event *event) {
  if (is_rejected_certificate(event) && !is_closing(endpoint)) {
    (void)endpoint_finish_call(endpoint, AULA_CALL_EVENT_PERMANENT_FAILURE);
    return AULA_STATUS_SECURITY_ERROR;
  }
  if (is_retry_event(event->kind)) return endpoint_lose_call(endpoint);
  if (event->kind == AULA_SIP_EVENT_RESOLVED_PEER)
    return dispatch_resolved_peer(endpoint);
  if (event->kind == AULA_SIP_EVENT_PROVISIONAL)
    return dispatch_provisional(endpoint, event);
  if (event->kind == AULA_SIP_EVENT_FINAL_RESPONSE)
    return final_response(endpoint, event);
  if (is_lost_attempt(event) ||
      (event->kind == AULA_SIP_EVENT_SESSION_TERMINATED && is_closing(endpoint)))
    return endpoint_lose_call(endpoint);
  if (is_remote_hangup_event(event->kind))
    return endpoint_finish_call(endpoint, AULA_CALL_EVENT_REMOTE_HANGUP);
  return dispatch_remaining_event(endpoint, event);
}

void endpoint_sip_event(void *context, const aula_sip_event *event) {
  aula_endpoint *endpoint = (aula_endpoint *)context;
  aula_status status;
  if (endpoint == NULL || event == NULL) return;
  status = dispatch_event(endpoint, event);
  if (status != AULA_STATUS_OK) {
    endpoint->last_endpoint_error = status;
    endpoint_log(endpoint, AULA_LOG_WARNING, "event_failure",
                 "transaction_rejected");
  }
  endpoint_refresh_status(endpoint);
}
