/* A new call: transport, PJSIP dialog, invite session and first INVITE. UDP,
 * TCP and TLS all go through PJSIP's invite session. */
static void pjsip_terminate_invite_session(aula_pjsip_dialog *dialog,
                                           int status_code) {
  pjsip_inv_session *invite;
  if (dialog == NULL || dialog->invite == NULL) return;
  dialog->closing = 1;
  invite = dialog->invite;
  dialog->invite = NULL;
  /* May free the invite session. */
  (void)pjsip_inv_terminate(invite, status_code, PJ_FALSE);
}

/* PJSIP can report a failure while it is still sending. The endpoint would then
 * free the call that is in use here, so it hears of it at the next poll. */
static pj_status_t pjsip_send_in_session(aula_pjsip_dialog *dialog,
                                         pjsip_tx_data *message) {
  pj_status_t status;
  dialog->sending = 1;
  status = pjsip_inv_send_msg(dialog->invite, message);
  dialog->sending = 0;
  return status;
}

static void pjsip_release_native_call(aula_pjsip_instance *instance,
                                      aula_pjsip_dialog *dialog) {
  pjsip_remove_terminal_event(instance, dialog);
  pjsip_guard_untrack_dialog(instance, dialog);
  pjsip_terminate_invite_session(dialog, PJSIP_SC_REQUEST_TERMINATED);
  if (dialog->dialog != NULL) {
    /* PJSIP may keep its dialog until the last transaction has ended. Without
     * the binding, later callbacks no longer find this call. */
    (void)pjsip_dlg_set_mod_data(dialog->dialog, instance->callback_module.id,
                                 NULL);
    if (dialog->session_retained != 0)
      (void)pjsip_dlg_dec_session(dialog->dialog, &instance->callback_module);
  }
  if (dialog->transport != NULL) {
    /* A connection without any answer may be dead. The next call then opens
     * its own, and a registration that uses this one starts over. */
    if (dialog->heard_from_peer == 0 &&
        (dialog->transport->flag & PJSIP_TRANSPORT_RELIABLE) != 0U)
      (void)pjsip_transport_shutdown(dialog->transport);
    pjsip_transport_dec_ref(dialog->transport);
  }
  dialog->dialog = NULL;
  dialog->transport = NULL;
  dialog->session_retained = 0;
  dialog->accepted_request = NULL;
  dialog->portable_request_tracked = 0;
  (void)memset(&dialog->verified_target, 0, sizeof(dialog->verified_target));
  (void)memset(&dialog->verified_route, 0, sizeof(dialog->verified_route));
}

/* RFC 3261 13.2.2.4: the ACK repeats the credentials of its INVITE. */
static void pjsip_copy_credentials(const pjsip_rx_data *answer,
                                   pjsip_tx_data *ack) {
  static const pjsip_hdr_e types[] = {PJSIP_H_AUTHORIZATION,
                                      PJSIP_H_PROXY_AUTHORIZATION};
  const pjsip_transaction *transaction =
      pjsip_rdata_get_tsx((pjsip_rx_data *)answer);
  size_t index;
  if (transaction == NULL || transaction->last_tx == NULL) return;
  for (index = 0U; index < sizeof(types) / sizeof(types[0]); ++index) {
    const pjsip_msg *invite = transaction->last_tx->msg;
    const pjsip_hdr *header =
        (const pjsip_hdr *)pjsip_msg_find_hdr(invite, types[index], NULL);
    while (header != NULL) {
      pjsip_msg_add_hdr(ack->msg,
                        (pjsip_hdr *)pjsip_hdr_clone(ack->pool, header));
      header = header->next == &invite->hdr ? NULL :
          (const pjsip_hdr *)pjsip_msg_find_hdr(invite, types[index],
                                                header->next);
    }
  }
}

static void pjsip_inv_send_ack(pjsip_inv_session *invite, pjsip_rx_data *rdata) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  aula_pjsip_dialog *dialog = pjsip_bound_dialog(instance, invite->dlg);
  aula_sip_transport_info next_hop;
  pjsip_tx_data *ack = NULL;
  aula_status status;
  /* An answer can come again right after the peer's BYE. */
  if (dialog == NULL || dialog->invite != invite) return;
  status = pjsip_operation_status(
      "ack-create", pjsip_inv_create_ack(invite, rdata->msg_info.cseq->cseq,
                                         &ack));
  if (status == AULA_STATUS_OK) {
    pjsip_copy_credentials(rdata, ack);
    status = pjsip_authorize_dialog_destinations(instance, dialog, &next_hop);
    if (status == AULA_STATUS_OK)
      status = pjsip_pin_dialog_request(ack, &next_hop);
    if (status != AULA_STATUS_OK) {
      pjsip_log_failure("ack-authorize", (int)status, 0);
      (void)pjsip_tx_data_dec_ref(ack);
      pjsip_queue_terminal_event(instance, dialog, PJSIP_SC_FORBIDDEN);
    }
  }
  if (status == AULA_STATUS_OK)
    status = pjsip_operation_status("ack-send", pjsip_inv_send_msg(invite, ack));
  if (status == AULA_STATUS_OK) return;
  /* PJSIP would otherwise keep the session and its timer. */
  pjsip_queue_terminal_event(instance, dialog, PJSIP_SC_GONE);
  pjsip_terminate_invite_session(dialog, PJSIP_SC_GONE);
}

/* Where the peer reaches us during the call: this end of the connection, or our
 * UDP socket. */
static aula_status pjsip_local_contact(const aula_pjsip_instance *instance,
                                       const pjsip_transport *transport,
                                       char *contact, size_t capacity) {
  const char *user = instance->local_uri_storage + 4U; /* after "sip:" */
  const char *end = strchr(user, '@');
  const pjsip_host_port *own = &transport->local_name;
  int is_ipv6 = own->host.slen > 0 &&
      memchr(own->host.ptr, ':', (size_t)own->host.slen) != NULL;
  int written;
  if (strncmp(instance->local_uri_storage, "sip:", 4U) != 0 || end == NULL ||
      own->host.slen <= 0 || own->port <= 0)
    return AULA_STATUS_INVALID_DATA;
  written = snprintf(contact, capacity, "<sip:%.*s@%s%.*s%s:%d;transport=%s>",
                     (int)(end - user), user, is_ipv6 ? "[" : "",
                     (int)own->host.slen, own->host.ptr, is_ipv6 ? "]" : "",
                     own->port, PJSIP_TRANSPORT_IS_SECURE(transport) ? "tls" :
                     PJSIP_TRANSPORT_IS_RELIABLE(transport) ? "tcp" : "udp");
  return written > 0 && (size_t)written < capacity ? AULA_STATUS_OK :
                                                     AULA_STATUS_INVALID_DATA;
}

static aula_status pjsip_create_invite_session(aula_pjsip_dialog *dialog) {
  pjsip_auth_clt_async_setting authentication;
  pjmedia_sdp_session *offer = NULL;
  pjsip_timer_setting timer;
  /* The timer sends its own refreshes, and PJSIP would resolve the peer again
   * for each of them on UDP. A reliable transport keeps its connection. */
  int with_timer = dialog->peer.transport != AULA_TRANSPORT_UDP;
  aula_status status = pjsip_parse_local_sdp(
      dialog, (aula_bytes){dialog->offer, dialog->offer_length}, &offer);
  if (status == AULA_STATUS_OK)
    status = pjsip_operation_status(
        "invite-create", pjsip_inv_create_uac(
            dialog->dialog, offer, with_timer ? PJSIP_INV_SUPPORT_TIMER : 0U,
            &dialog->invite));
  if (status == AULA_STATUS_OK && with_timer) {
    (void)pjsip_timer_setting_default(&timer);
    timer.min_se = AULA_PJSIP_SESSION_TIMER_MIN_SECONDS;
    timer.sess_expires = AULA_PJSIP_SESSION_TIMER_EXPIRES_SECONDS;
    status = pjsip_operation_status(
        "timer-init", pjsip_timer_init_session(dialog->invite, &timer));
  }
  (void)memset(&authentication, 0, sizeof(authentication));
  authentication.cb = &pjsip_on_call_challenge;
  authentication.user_data = dialog->dialog;
  if (status == AULA_STATUS_OK)
    status = pjsip_operation_status(
        "auth-configure", pjsip_auth_clt_async_configure(
            &dialog->dialog->auth_sess, &authentication));
  return status;
}

static aula_status pjsip_attach_native_dialog(aula_pjsip_instance *instance,
                                              aula_pjsip_dialog *dialog) {
  pjsip_tpselector selector;
  pj_status_t status;
  (void)memset(&selector, 0, sizeof(selector));
  selector.type = PJSIP_TPSELECTOR_TRANSPORT;
  selector.u.transport = dialog->transport;
  pjsip_dlg_inc_lock(dialog->dialog);
  status = pjsip_dlg_add_usage(dialog->dialog, &instance->callback_module, dialog);
  if (status == PJ_SUCCESS) {
    status = pjsip_dlg_inc_session(dialog->dialog, &instance->callback_module);
    if (status == PJ_SUCCESS) dialog->session_retained = 1;
  }
  if (status == PJ_SUCCESS)
    status = pjsip_dlg_set_transport(dialog->dialog, &selector);
  pjsip_dlg_dec_lock(dialog->dialog);
  return pjsip_operation_status("dialog-attach", status);
}

static aula_status pjsip_send_initial_invite(aula_pjsip_instance *instance,
                                             aula_pjsip_dialog *dialog) {
  pjsip_tx_data *invite = NULL;
  aula_sip_transport_info next_hop;
  aula_status status = pjsip_operation_status(
      "invite-build", pjsip_inv_invite(dialog->invite, &invite));
  if (status != AULA_STATUS_OK) return status;
  if (pjsip_authorize_initial_dialog_destinations(instance, dialog, &next_hop) !=
          AULA_STATUS_OK ||
      pjsip_pin_dialog_request(invite, &next_hop) != AULA_STATUS_OK) {
    (void)pjsip_tx_data_dec_ref(invite);
    return AULA_STATUS_PERMISSION_DENIED;
  }
  pjsip_track_portable_request(dialog, dialog->initial_invite_cseq,
                               dialog->initial_invite_number,
                               AULA_SIP_METHOD_INVITE);
  return pjsip_operation_status("invite-send",
                                pjsip_send_in_session(dialog, invite));
}

/* Calls dialog->peer, which the endpoint has authorized. On failure nothing of
 * the PJSIP side is left. */
static aula_status pjsip_start_native_call(aula_pjsip_instance *instance,
                                           aula_pjsip_dialog *dialog,
                                           uint32_t cseq) {
  pj_str_t target = pj_str(dialog->target_uri);
  pj_str_t contact;
  char contact_text[AULA_PJSIP_REGISTRAR_BYTES];
  pj_sockaddr remote;
  int remote_length;
  aula_status status =
      pjsip_peer_to_sockaddr(&dialog->peer, &remote, &remote_length);
  dialog->closing = 0;
  dialog->bye_sent = 0;
  dialog->heard_from_peer = 0;
  dialog->connection_lost = 0;
  if (status == AULA_STATUS_OK)
    status = pjsip_operation_status(
        "transport-acquire", pjsip_acquire_authorized_transport(
            instance, dialog->target_uri, &dialog->peer, &remote, remote_length,
            &dialog->transport));
  if (status == AULA_STATUS_OK)
    status = pjsip_local_contact(instance, dialog->transport, contact_text,
                                 sizeof(contact_text));
  if (status == AULA_STATUS_OK) {
    contact = pj_str(contact_text);
    status = pjsip_operation_status(
        "dialog-create", pjsip_dlg_create_uac(
            pjsip_ua_instance(), &instance->local_uri, &contact, &target,
            &target, &dialog->dialog));
  }
  if (status == AULA_STATUS_OK) {
    /* PJSIP would start with a random number, but the adapter counts itself. */
    dialog->dialog->local.cseq = (pj_int32_t)cseq;
    dialog->initial_invite_cseq = cseq;
    dialog->initial_invite_number = cseq;
    status = pjsip_create_invite_session(dialog);
    if (status != AULA_STATUS_OK && dialog->invite == NULL) {
      /* No session holds the dialog yet. */
      (void)pjsip_dlg_terminate(dialog->dialog);
      dialog->dialog = NULL;
    }
  }
  if (status == AULA_STATUS_OK)
    status = pjsip_attach_native_dialog(instance, dialog);
  if (status == AULA_STATUS_OK)
    status = pjsip_guard_track_dialog(instance, dialog);
  if (status == AULA_STATUS_OK)
    status = pjsip_send_initial_invite(instance, dialog);
  if (status != AULA_STATUS_OK) pjsip_release_native_call(instance, dialog);
  return status;
}

static void pjsip_free_dialog(aula_pjsip_dialog *dialog) {
  pjsip_wipe(dialog, sizeof(*dialog));
  free(dialog);
}
