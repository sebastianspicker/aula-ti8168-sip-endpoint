/* What PJSIP reports about the transactions of a call. The invite session
 * runs first, so an answer has its ACK before the endpoint sees it. */
static uint32_t pjsip_retry_after_seconds(const pjsip_msg *message) {
  const pjsip_retry_after_hdr *header = (const pjsip_retry_after_hdr *)
      pjsip_msg_find_hdr(message, PJSIP_H_RETRY_AFTER, NULL);
  return header == NULL || header->ivalue <= 0 ? 0U : (uint32_t)header->ivalue;
}

static void pjsip_emit_response_event(aula_pjsip_instance *instance,
                                      aula_pjsip_dialog *dialog,
                                      pjsip_transaction *transaction,
                                      pjsip_rx_data *rdata) {
  const pjsip_msg *message = rdata->msg_info.msg;
  int code = message->line.status.code;
  aula_sip_event event;
  /* The peer is reachable over UDP. */
  dialog->fallback_at_ns = 0U;
  (void)memset(&event, 0, sizeof(event));
  event.kind = code < 200 ? AULA_SIP_EVENT_PROVISIONAL :
                            AULA_SIP_EVENT_FINAL_RESPONSE;
  pjsip_fill_transaction(&event.transaction, transaction,
                         AULA_SIP_TRANSACTION_ROLE_CLIENT,
                         pjsip_response_method(dialog, rdata->msg_info.cseq),
                         pjsip_portable_number(dialog, rdata->msg_info.cseq));
  event.response.status_code = (uint16_t)code;
  event.response.cseq_number = event.transaction.cseq_number;
  event.response.cseq_method = event.transaction.method;
  if (code >= 300) {
    event.response.retry_after_seconds = pjsip_retry_after_seconds(message);
  } else if (transaction->method.id == PJSIP_INVITE_METHOD) {
    /* The ACK could not be sent, and the end of the call is already queued. */
    if (code >= 200 && dialog->closing != 0) return;
    event.response.session_description = pjsip_received_sdp(rdata);
    event.response.has_sdp =
        event.response.session_description.length != 0U;
  }
  if (pjsip_transport_from_rdata(rdata, &event.transport) != AULA_STATUS_OK)
    return;
  (void)pjsip_emit_event(instance, dialog, &event);
}

static void pjsip_client_transaction_failed(aula_pjsip_instance *instance,
                                            aula_pjsip_dialog *dialog,
                                            pjsip_transaction *transaction,
                                            pjsip_event_id_e cause) {
  pjsip_cseq_hdr cseq;
  const char *reason_code = "transport_failure";
  if (dialog->sending != 0) {
    pjsip_queue_lost_connection(instance, dialog);
    return;
  }
  if (pjsip_fallback_is_possible(instance, dialog) &&
      (uint32_t)transaction->cseq == dialog->initial_invite_cseq &&
      transaction->method.id == PJSIP_INVITE_METHOD) {
    /* The invite session has ended with its INVITE, but the call goes on. */
    pjsip_remove_terminal_event(instance, dialog);
    dialog->fallback_at_ns = 1U;
    return;
  }
  if (cause == PJSIP_EVENT_TIMER) reason_code = "transaction_timeout";
#if defined(PJ_HAS_SSL_SOCK) && PJ_HAS_SSL_SOCK
  if (transaction->transport_err == PJSIP_TLS_ECERTVERIF)
    reason_code = AULA_SIP_REASON_CERTIFICATE_REJECTED;
#endif
  (void)memset(&cseq, 0, sizeof(cseq));
  cseq.cseq = transaction->cseq;
  cseq.method = transaction->method;
  pjsip_emit_transaction_failure(
      instance, dialog, transaction, pjsip_response_method(dialog, &cseq),
      pjsip_portable_number(dialog, &cseq),
      cause == PJSIP_EVENT_TIMER ? AULA_SIP_EVENT_TRANSACTION_TIMEOUT :
                                   AULA_SIP_EVENT_TRANSPORT_ERROR,
      reason_code);
}

/* Answers a request that pjsip_on_rx_request() has accepted. PJSIP can send
 * the response only now that the transaction has seen the request. */
static void pjsip_answer_accepted_request(aula_pjsip_dialog *dialog,
                                          pjsip_transaction *transaction,
                                          const pjsip_event *event) {
  pjsip_tx_data *response = NULL;
  pj_status_t status;
  if (dialog->accepted_request != transaction ||
      transaction->state != PJSIP_TSX_STATE_TRYING ||
      event->body.tsx_state.type != PJSIP_EVENT_RX_MSG)
    return;
  dialog->accepted_request = NULL;
  status = pjsip_dlg_create_response(dialog->dialog,
                                     event->body.tsx_state.src.rdata, 200, NULL,
                                     &response);
  if (status == PJ_SUCCESS)
    status = pjsip_dlg_send_response(dialog->dialog, transaction, response);
  (void)pjsip_operation_status("answer-request", status);
}

/* RFC 3261 14.2 and 12.2.2. PJSIP leaves an INVITE without an answer before the
 * call is established and after its end. Its transaction would stay for ever,
 * and a CANCEL for it would fail an assertion in PJSIP. */
static void pjsip_refuse_untimely_invite(pjsip_transaction *transaction,
                                         const pjsip_event *event) {
  pjsip_dialog *native = pjsip_tsx_get_dlg(transaction);
  const pjsip_inv_session *invite =
      native == NULL ? NULL : pjsip_dlg_get_inv_session(native);
  pjsip_tx_data *response = NULL;
  pj_status_t status;
  int code;
  if (native == NULL || transaction->role != PJSIP_ROLE_UAS ||
      transaction->method.id != PJSIP_INVITE_METHOD ||
      transaction->state != PJSIP_TSX_STATE_TRYING ||
      event->body.tsx_state.type != PJSIP_EVENT_RX_MSG ||
      (invite != NULL && invite->state == PJSIP_INV_STATE_CONFIRMED))
    return;
  code = invite == NULL || invite->state == PJSIP_INV_STATE_DISCONNECTED ?
      PJSIP_SC_CALL_TSX_DOES_NOT_EXIST : PJSIP_SC_REQUEST_PENDING;
  status = pjsip_dlg_create_response(native, event->body.tsx_state.src.rdata,
                                     code, NULL, &response);
  if (status == PJ_SUCCESS)
    status = pjsip_dlg_send_response(native, transaction, response);
  (void)pjsip_operation_status("refuse-invite", status);
}

static void pjsip_on_tsx_state(pjsip_transaction *transaction,
                               pjsip_event *event) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  aula_pjsip_dialog *dialog;
  pjsip_event_id_e cause;
  if (transaction == NULL || event == NULL ||
      event->type != PJSIP_EVENT_TSX_STATE)
    return;
  pjsip_refuse_untimely_invite(transaction, event);
  dialog = pjsip_bound_dialog(instance, pjsip_tsx_get_dlg(transaction));
  if (dialog == NULL) return;
  if (transaction->role == PJSIP_ROLE_UAS) {
    pjsip_answer_accepted_request(dialog, transaction, event);
    return;
  }
  /* Session refreshes belong to PJSIP and stay out of the call's own state. */
  if (!pjsip_transaction_is_portable(dialog, transaction)) return;
  cause = event->body.tsx_state.type;
  if (cause == PJSIP_EVENT_RX_MSG)
    pjsip_emit_response_event(instance, dialog, transaction,
                              event->body.tsx_state.src.rdata);
  else if (transaction->state == PJSIP_TSX_STATE_TERMINATED &&
           /* After a final response this is only the end of its retransmissions. */
           event->body.tsx_state.prev_state < PJSIP_TSX_STATE_COMPLETED &&
           (cause == PJSIP_EVENT_TRANSPORT_ERROR || cause == PJSIP_EVENT_TIMER))
    pjsip_client_transaction_failed(instance, dialog, transaction, cause);
}
