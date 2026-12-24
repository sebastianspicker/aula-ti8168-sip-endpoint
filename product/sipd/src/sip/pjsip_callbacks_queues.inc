/* Calls that PJSIP has ended on its own. The endpoint hears about them after
 * PJSIP has returned from its event handling. */
static void pjsip_remove_terminal_event(aula_pjsip_instance *instance,
                                        aula_pjsip_dialog *dialog) {
  aula_pjsip_dialog *previous = NULL;
  aula_pjsip_dialog *cursor;
  if (instance == NULL || dialog == NULL || dialog->terminal_queued == 0)
    return;
  cursor = instance->terminal_head;
  while (cursor != NULL && cursor != dialog) {
    previous = cursor;
    cursor = cursor->terminal_next;
  }
  if (cursor != NULL) {
    if (previous == NULL)
      instance->terminal_head = cursor->terminal_next;
    else
      previous->terminal_next = cursor->terminal_next;
    if (instance->terminal_tail == cursor) instance->terminal_tail = previous;
  }
  dialog->terminal_queued = 0;
  dialog->terminal_next = NULL;
}

static int pjsip_connection_is_lost(const pjsip_transport *transport) {
  return transport != NULL && PJSIP_TRANSPORT_IS_RELIABLE(transport) &&
         (transport->is_shutdown != 0 || transport->is_destroying != 0);
}

static void pjsip_queue_terminal_event(aula_pjsip_instance *instance,
                                       aula_pjsip_dialog *dialog,
                                       int status_code) {
  if (instance == NULL || dialog == NULL || dialog->terminal_queued != 0)
    return;
  dialog->native_status_code = status_code;
  dialog->terminal_queued = 1;
  dialog->terminal_next = NULL;
  if (instance->terminal_tail == NULL)
    instance->terminal_head = dialog;
  else
    instance->terminal_tail->terminal_next = dialog;
  instance->terminal_tail = dialog;
}

/* A signed request could not be sent. PJSIP may have ended the session already
 * and queued that end without the reason. */
static void pjsip_queue_lost_connection(aula_pjsip_instance *instance,
                                        aula_pjsip_dialog *dialog) {
  dialog->connection_lost = 1;
  pjsip_queue_terminal_event(instance, dialog, PJSIP_SC_GONE);
}

/* PJSIP does not report that a connection has ended while nothing is sent. */
static void pjsip_end_disconnected_calls(aula_pjsip_instance *instance) {
  aula_pjsip_dialog *dialog;
  for (dialog = instance->guard_head; dialog != NULL; dialog = dialog->guard_next) {
    if (dialog->closing == 0 && dialog->invite != NULL &&
        dialog->invite->state == PJSIP_INV_STATE_CONFIRMED &&
        pjsip_connection_is_lost(dialog->transport))
      pjsip_queue_terminal_event(instance, dialog, PJSIP_SC_GONE);
  }
}

static void pjsip_drain_terminal_events(aula_pjsip_instance *instance) {
  while (instance->terminal_head != NULL) {
    aula_pjsip_dialog *dialog = instance->terminal_head;
    aula_sip_event event;
    pjsip_remove_terminal_event(instance, dialog);
    (void)memset(&event, 0, sizeof(event));
    event.kind = AULA_SIP_EVENT_SESSION_TERMINATED;
    event.transport = dialog->peer;
    event.reason_code = dialog->connection_lost != 0 ?
        AULA_SIP_REASON_CONNECTION_LOST :
        dialog->native_status_code == PJSIP_SC_REQUEST_TIMEOUT ?
        "session_timer_expired" : "native_session_terminated";
    /* The sink retires and frees the dialog. */
    (void)pjsip_emit_event(instance, dialog, &event);
  }
}

static void pjsip_emit_transaction_failure(
    aula_pjsip_instance *instance, aula_pjsip_dialog *dialog, void *handle,
    aula_sip_method method, uint32_t cseq, aula_sip_event_kind kind,
    const char *reason_code) {
  aula_sip_event event;
  (void)memset(&event, 0, sizeof(event));
  event.kind = kind;
  event.transaction.handle = handle;
  event.transaction.role = AULA_SIP_TRANSACTION_ROLE_CLIENT;
  event.transaction.method = method;
  event.transaction.cseq_number = cseq;
  event.transport = dialog->peer;
  event.reason_code = reason_code;
  (void)pjsip_emit_event(instance, dialog, &event);
}
