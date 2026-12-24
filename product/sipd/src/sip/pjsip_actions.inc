/* What the endpoint asks of a call. PJSIP's invite session builds the requests;
 * this side pins them to the peer of the call. */
static aula_status pjsip_start_invite(void *context, void *opaque,
                                       const aula_sip_invite_request *request,
                                       void **out_dialog) {
  aula_pjsip_instance *instance = (aula_pjsip_instance *)opaque;
  aula_pjsip_dialog *dialog;
  aula_status status;
  (void)context;
  if (instance == NULL || request == NULL || out_dialog == NULL ||
      *out_dialog != NULL || request->cseq_number == 0U ||
      request->cseq_number > (uint32_t)INT32_MAX ||
      request->local_sdp.data == NULL || request->local_sdp.length == 0U ||
      request->local_sdp.length > AULA_SIPD_MAX_SDP_BYTES)
    return AULA_STATUS_INVALID_ARGUMENT;
  status = pjsip_reauthorize_transport(instance, &request->peer);
  if (status != AULA_STATUS_OK) return status;
  dialog = (aula_pjsip_dialog *)calloc(1U, sizeof(*dialog));
  if (dialog == NULL) return AULA_STATUS_INTERNAL_ERROR;
  dialog->peer = request->peer;
  dialog->offer_length = request->local_sdp.length;
  (void)memcpy(dialog->offer, request->local_sdp.data, request->local_sdp.length);
  status = aula_sip_copy(dialog->target_uri, sizeof(dialog->target_uri),
                         request->target_uri) ?
      pjsip_start_native_call(instance, dialog, request->cseq_number) :
      AULA_STATUS_INVALID_DATA;
  if (status != AULA_STATUS_OK) {
    pjsip_free_dialog(dialog);
    return status;
  }
  pjsip_plan_fallback(instance, dialog, request->deadline);
  *out_dialog = dialog;
  return AULA_STATUS_OK;
}

static aula_status pjsip_poll(void *context, void *opaque, aula_deadline deadline) {
  aula_pjsip_instance *instance = (aula_pjsip_instance *)opaque;
  pj_time_val timeout;
  pj_status_t event_status;
  uint64_t now;
  uint64_t remaining;
  (void)context;
  if (instance == NULL || deadline.monotonic_ns == 0U) return AULA_STATUS_INVALID_ARGUMENT;
  if (aula_platform_monotonic_now(&now) != AULA_STATUS_OK) return AULA_STATUS_IO_ERROR;
  /* Without the readiness watch the endpoint polls media at a fixed rate. */
  if (pjsip_media_readiness_arm(instance) != AULA_STATUS_OK)
    pjsip_media_readiness_cancel_instance(instance);
  remaining = now >= deadline.monotonic_ns ? 0U : deadline.monotonic_ns - now;
  if (remaining > UINT64_C(20000000)) remaining = UINT64_C(20000000);
  timeout.sec = (long)(remaining / UINT64_C(1000000000));
  timeout.msec = (long)((remaining % UINT64_C(1000000000)) / UINT64_C(1000000));
  event_status = pjsip_endpt_handle_events(instance->endpoint, &timeout);
  if (event_status == PJ_STATUS_FROM_OS(EINTR)) return AULA_STATUS_AGAIN;
  if (event_status != PJ_SUCCESS)
    return pjsip_operation_status("poll", event_status);
  /* What goes wrong with one call from here on is reported to that call. */
  pjsip_end_disconnected_calls(instance);
  pjsip_drain_terminal_events(instance);
  pjsip_run_due_fallbacks(instance, now);
  pjsip_maintain_registration(instance, now);
  return AULA_STATUS_OK;
}

static aula_status pjsip_send_invite_message(
    aula_pjsip_instance *instance, aula_pjsip_dialog *dialog,
    pjsip_tx_data *message, aula_sip_method method, uint32_t number) {
  aula_sip_transport_info next_hop = dialog->peer;
  const pjsip_cseq_hdr *cseq = (const pjsip_cseq_hdr *)
      pjsip_msg_find_hdr(message->msg, PJSIP_H_CSEQ, NULL);
  /* RFC 3261 9.1: a CANCEL follows its INVITE, whatever a 180 has named. */
  if ((method != AULA_SIP_METHOD_CANCEL &&
       pjsip_authorize_dialog_destinations(instance, dialog, &next_hop) !=
           AULA_STATUS_OK) ||
      pjsip_pin_dialog_request(message, &next_hop) != AULA_STATUS_OK) {
    (void)pjsip_tx_data_dec_ref(message);
    pjsip_queue_terminal_event(instance, dialog, PJSIP_SC_FORBIDDEN);
    return AULA_STATUS_END;
  }
  pjsip_track_portable_request(dialog, (uint32_t)cseq->cseq, number, method);
  if (pjsip_operation_status("request-send",
                             pjsip_send_in_session(dialog, message)) !=
      AULA_STATUS_OK) {
    pjsip_queue_lost_connection(instance, dialog);
    return AULA_STATUS_END;
  }
  return AULA_STATUS_OK;
}

/* Checked before the invite session changes its state for a request that could
 * then not be sent. */
static aula_status pjsip_preflight_session(const aula_pjsip_instance *instance,
                                           const aula_pjsip_dialog *dialog) {
  if (instance == NULL || dialog == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  if (dialog->invite == NULL || dialog->closing != 0)
    return AULA_STATUS_STATE_ERROR;
  return pjsip_connection_is_lost(dialog->transport) ? AULA_STATUS_IO_ERROR :
                                                       AULA_STATUS_OK;
}

static aula_status pjsip_preflight_invite_operation(
    aula_pjsip_instance *instance, aula_pjsip_dialog *dialog) {
  aula_sip_transport_info next_hop;
  aula_status status = pjsip_preflight_session(instance, dialog);
  return status != AULA_STATUS_OK ? status :
         pjsip_authorize_dialog_destinations(instance, dialog, &next_hop);
}

/* The invite session has sent the ACK before the endpoint hears of the answer,
 * and it repeats the ACK by itself. */
static aula_status pjsip_ack(void *c, void *i, void *d,
                              const aula_sip_transaction_identity *t) {
  (void)c;
  (void)i;
  return t == NULL || d == NULL ? AULA_STATUS_INVALID_ARGUMENT : AULA_STATUS_OK;
}

static aula_status pjsip_cancel(void *c, void *i, void *d, uint32_t seq) {
  aula_pjsip_instance *instance = (aula_pjsip_instance *)i;
  aula_pjsip_dialog *dialog = (aula_pjsip_dialog *)d;
  pjsip_tx_data *cancel = NULL;
  aula_status status = pjsip_preflight_session(instance, dialog);
  (void)c;
  if (status != AULA_STATUS_OK) return status;
  dialog->fallback_at_ns = 0U;
  /* Before the first answer there is nothing to send yet: the invite session
   * then sends the CANCEL as soon as the peer has answered. */
  status = pjsip_operation_status(
      "cancel-build", pjsip_inv_end_session(dialog->invite,
                                            PJSIP_SC_REQUEST_TERMINATED, NULL,
                                            &cancel));
  if (status != AULA_STATUS_OK || cancel == NULL) return status;
  return pjsip_send_invite_message(instance, dialog, cancel,
                                   AULA_SIP_METHOD_CANCEL, seq);
}

static aula_status pjsip_bye(void *c, void *i, void *d, uint32_t seq) {
  aula_pjsip_instance *instance = (aula_pjsip_instance *)i;
  aula_pjsip_dialog *dialog = (aula_pjsip_dialog *)d;
  pjsip_tx_data *bye = NULL;
  aula_status status = pjsip_preflight_invite_operation(instance, dialog);
  (void)c;
  if (status != AULA_STATUS_OK) return status;
  /* PJSIP itself hangs up after an answer without a session description. */
  if (dialog->bye_sent != 0) return AULA_STATUS_OK;
  status = pjsip_operation_status(
      "bye-build", pjsip_inv_end_session(dialog->invite, PJSIP_SC_OK, NULL,
                                         &bye));
  if (status != AULA_STATUS_OK || bye == NULL) return status;
  status = pjsip_send_invite_message(instance, dialog, bye, AULA_SIP_METHOD_BYE,
                                     seq);
  /* end_session() has stopped the session timer, so the session must not
   * outlive a BYE that could not be sent. */
  if (status != AULA_STATUS_OK)
    pjsip_terminate_invite_session(dialog, PJSIP_SC_GONE);
  return status;
}

static int pjsip_reinvite_is_current(
    const aula_pjsip_dialog *dialog,
    const aula_sip_transaction_identity *transaction) {
  return dialog != NULL && transaction != NULL && dialog->reinvite != NULL &&
         dialog->reinvite->transaction == transaction->handle &&
         transaction->method == AULA_SIP_METHOD_REINVITE;
}

static aula_status pjsip_answer(void *c, void *i, void *d, aula_bytes s,
                                 const aula_sip_transaction_identity *t) {
  aula_pjsip_dialog *dialog = (aula_pjsip_dialog *)d;
  pjmedia_sdp_session *answer = NULL;
  aula_status status;
  (void)c;
  (void)i;
  if (!pjsip_reinvite_is_current(dialog, t)) return AULA_STATUS_STATE_ERROR;
  status = pjsip_parse_local_sdp(dialog, s, &answer);
  return status != AULA_STATUS_OK ? status :
         pjsip_answer_reinvite(dialog, 200, answer);
}

static aula_status pjsip_reject(void *c, void *i, void *d, uint16_t code,
                                 const aula_sip_transaction_identity *t) {
  aula_pjsip_dialog *dialog = (aula_pjsip_dialog *)d;
  (void)c;
  (void)i;
  if (code < 300U || code > 699U || !pjsip_reinvite_is_current(dialog, t))
    return AULA_STATUS_STATE_ERROR;
  return pjsip_answer_reinvite(dialog, (int)code, NULL);
}

static aula_status pjsip_digest(void *c, void *i, void *d,
                                 const aula_sip_digest_response *r) {
  aula_pjsip_dialog *dialog = (aula_pjsip_dialog *)d;
  aula_pjsip_instance *instance = (aula_pjsip_instance *)i;
  aula_pjsip_challenge *challenge = dialog == NULL ? NULL : dialog->challenge;
  aula_sip_transport_info next_hop;
  pjsip_tx_data *request = NULL;
  uint32_t cseq;
  uint32_t number;
  int is_invite;
  aula_status status;
  (void)c;
  if (instance == NULL || challenge == NULL || challenge->answered != 0 ||
      instance->auth_username[0] == '\0' || r == NULL || r->challenge == NULL ||
      r->response.data == NULL || r->response.length == 0U ||
      r->response.length > AULA_SIPD_MAX_SIP_MESSAGE_BYTES)
    return AULA_STATUS_STATE_ERROR;
  if (pjsip_sign_request(instance, challenge->session, challenge->parameters,
                         r->challenge->realm, r->response, &request) !=
      PJ_SUCCESS)
    return AULA_STATUS_SECURITY_ERROR;
  is_invite = request->msg->line.req.method.id == PJSIP_INVITE_METHOD &&
      dialog->portable_request_method == AULA_SIP_METHOD_INVITE;
  status = is_invite ?
      pjsip_authorize_initial_dialog_destinations(instance, dialog, &next_hop) :
      pjsip_authorize_dialog_destinations(instance, dialog, &next_hop);
  if (status == AULA_STATUS_OK)
    status = pjsip_pin_dialog_request(request, &next_hop);
  if (status != AULA_STATUS_OK) {
    (void)pjsip_tx_data_dec_ref(request);
    return status;
  }
  /* PJSIP numbers the signed request as a new one. */
  cseq = (uint32_t)dialog->dialog->local.cseq;
  number = dialog->portable_request_number + 1U;
  if (is_invite) {
    dialog->initial_invite_cseq = cseq;
    dialog->initial_invite_number = number;
  }
  pjsip_track_portable_request(dialog, cseq, number,
                               dialog->portable_request_method);
  pjsip_remember_authority(dialog, r->challenge);
  status = pjsip_send_signed_request(dialog, challenge, request);
  if (status != AULA_STATUS_OK) pjsip_queue_lost_connection(instance, dialog);
  return status;
}

static aula_status pjsip_abort(void *c, void *i, void *d) {
  (void)c;
  if (i == NULL || d == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  pjsip_release_native_call((aula_pjsip_instance *)i, (aula_pjsip_dialog *)d);
  return AULA_STATUS_OK;
}

static void pjsip_destroy_dialog(void *c, void *i, void *d) {
  if (pjsip_abort(c, i, d) != AULA_STATUS_OK) return;
  pjsip_free_dialog((aula_pjsip_dialog *)d);
}

static aula_status pjsip_registration_status(
    void *context, void *opaque, aula_sip_registration_status *out_status) {
  aula_pjsip_instance *instance = (aula_pjsip_instance *)opaque;
  (void)context;
  if (instance == NULL || out_status == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  (void)memset(out_status, 0, sizeof(*out_status));
  if (instance->registration_enabled == 0) return AULA_STATUS_OK;
  out_status->state = instance->registration_active != 0
      ? AULA_SIP_REGISTRATION_REGISTERED
      : instance->registration_status_code == 0
          ? AULA_SIP_REGISTRATION_REGISTERING
          : AULA_SIP_REGISTRATION_FAILED;
  out_status->status_code = instance->registration_status_code > 0 &&
      instance->registration_status_code <= 699
      ? (uint16_t)instance->registration_status_code : 0U;
  out_status->expires_seconds = instance->registration_expiration;
  return AULA_STATUS_OK;
}

static const aula_sip_driver_vtable pjsip_vtable = {
  AULA_SIP_DRIVER_VTABLE_VERSION, sizeof(pjsip_vtable), pjsip_create,
  pjsip_destroy, pjsip_driver_resolve, pjsip_start_invite, pjsip_poll, pjsip_ack,
  pjsip_cancel, pjsip_bye, pjsip_answer, pjsip_reject,
  pjsip_digest, pjsip_abort, pjsip_destroy_dialog, pjsip_registration_status
};
