#include "media_control.h"

static int pjsip_tx_destination_matches_dialog(
    const pjsip_tx_data *request, const aula_pjsip_dialog *dialog);

static int pjsip_rx_source_matches_dialog(const pjsip_rx_data *rdata,
                                          const aula_pjsip_dialog *dialog) {
  aula_sip_transport_info source;
  return dialog != NULL && pjsip_transport_from_rdata(rdata, &source) ==
                               AULA_STATUS_OK &&
         source.transport == dialog->peer.transport &&
         source.remote_address_length == dialog->peer.remote_address_length &&
         source.remote_port == dialog->peer.remote_port &&
         memcmp(source.remote_address, dialog->peer.remote_address,
                source.remote_address_length) == 0;
}

/* Registered before the transaction layer. Returning true consumes an
 * untrusted matched-dialog message before transaction or invite/session code
 * can produce a response or update native state. */
static aula_pjsip_dialog *pjsip_guard_find_dialog(
    aula_pjsip_instance *instance, const pjsip_msg *message) {
  const pjsip_cid_hdr *call_id;
  const pjsip_fromto_hdr *local;
  aula_pjsip_dialog *dialog;
  if (instance == NULL || message == NULL) return NULL;
  call_id = (const pjsip_cid_hdr *)pjsip_msg_find_hdr(message, PJSIP_H_CALL_ID, NULL);
  local = (const pjsip_fromto_hdr *)pjsip_msg_find_hdr(
      message, message->type == PJSIP_REQUEST_MSG ? PJSIP_H_TO : PJSIP_H_FROM, NULL);
  if (call_id == NULL || local == NULL || call_id->id.slen <= 0 || local->tag.slen <= 0)
    return NULL;
  for (dialog = instance->guard_head; dialog != NULL; dialog = dialog->guard_next) {
    if ((pj_ssize_t)strlen(dialog->guard_call_id) == call_id->id.slen &&
        (pj_ssize_t)strlen(dialog->guard_local_tag) == local->tag.slen &&
        memcmp(dialog->guard_call_id, call_id->id.ptr, (size_t)call_id->id.slen) == 0 &&
        memcmp(dialog->guard_local_tag, local->tag.ptr, (size_t)local->tag.slen) == 0)
      return dialog;
  }
  return NULL;
}

static aula_status pjsip_guard_track_dialog(aula_pjsip_instance *instance,
                                             aula_pjsip_dialog *dialog) {
  const pj_str_t *call_id;
  const pj_str_t *local_tag;
  if (instance == NULL || dialog == NULL || dialog->dialog == NULL ||
      dialog->guard_tracked != 0)
    return AULA_STATUS_INVALID_ARGUMENT;
  call_id = &dialog->dialog->call_id->id;
  local_tag = &dialog->dialog->local.info->tag;
  if (call_id->slen <= 0 || local_tag->slen <= 0 ||
      (size_t)call_id->slen >= sizeof(dialog->guard_call_id) ||
      (size_t)local_tag->slen >= sizeof(dialog->guard_local_tag))
    return AULA_STATUS_LIMIT_EXCEEDED;
  (void)memcpy(dialog->guard_call_id, call_id->ptr, (size_t)call_id->slen);
  dialog->guard_call_id[call_id->slen] = '\0';
  (void)memcpy(dialog->guard_local_tag, local_tag->ptr, (size_t)local_tag->slen);
  dialog->guard_local_tag[local_tag->slen] = '\0';
  dialog->guard_next = instance->guard_head;
  instance->guard_head = dialog;
  dialog->guard_tracked = 1;
  return AULA_STATUS_OK;
}

static void pjsip_guard_untrack_dialog(aula_pjsip_instance *instance,
                                       aula_pjsip_dialog *dialog) {
  aula_pjsip_dialog **cursor;
  if (instance == NULL || dialog == NULL || dialog->guard_tracked == 0) return;
  for (cursor = &instance->guard_head; *cursor != NULL;
       cursor = &(*cursor)->guard_next) {
    if (*cursor == dialog) {
      *cursor = dialog->guard_next;
      break;
    }
  }
  dialog->guard_next = NULL;
  dialog->guard_tracked = 0;
  (void)memset(dialog->guard_call_id, 0, sizeof(dialog->guard_call_id));
  (void)memset(dialog->guard_local_tag, 0, sizeof(dialog->guard_local_tag));
}

/* A repeated request gets its answer again and needs no further memory. */
static int pjsip_request_is_repeated(const pjsip_rx_data *rdata) {
  pj_str_t key;
  return pjsip_tsx_create_key(rdata->tp_info.pool, &key, PJSIP_ROLE_UAS,
                              &rdata->msg_info.msg->line.req.method, rdata) ==
             PJ_SUCCESS &&
         pjsip_tsx_layer_find_tsx(&key, PJ_FALSE) != NULL;
}

static int pjsip_message_is_within_limits(const aula_pjsip_instance *instance,
                                          const pjsip_rx_data *rdata) {
  const aula_sip_driver_limits *limits = &instance->configuration->limits;
  const pjsip_msg *message = rdata->msg_info.msg;
  if (rdata->msg_info.len < 0 ||
      (uint32_t)rdata->msg_info.len > limits->maximum_message_bytes ||
      pj_list_size(&message->hdr) > limits->maximum_header_count)
    return 0;
  return message->type != PJSIP_REQUEST_MSG ||
         message->line.req.method.id == PJSIP_ACK_METHOD ||
         message->line.req.method.id == PJSIP_BYE_METHOD ||
         message->line.req.method.id == PJSIP_CANCEL_METHOD ||
         pjsip_tsx_layer_get_tsx_count() < limits->maximum_transaction_count ||
         pjsip_request_is_repeated(rdata);
}

/* Sees every message before PJSIP's own layers do. A matching Call-ID and tag
 * prove nothing, so a message of a call must also come from the call's peer. */
static pj_bool_t pjsip_on_rx_guard(pjsip_rx_data *rdata) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  aula_pjsip_dialog *dialog;
  if (instance == NULL || rdata == NULL || rdata->msg_info.msg == NULL)
    return PJ_FALSE;
  if (!pjsip_message_is_within_limits(instance, rdata)) {
    pjsip_log_failure("message-limit", 0, 0);
    return PJ_TRUE;
  }
  dialog = pjsip_guard_find_dialog(instance, rdata->msg_info.msg);
  if (dialog == NULL) return PJ_FALSE;
  if (!pjsip_rx_source_matches_dialog(rdata, dialog)) return PJ_TRUE;
  dialog->heard_from_peer = 1;
  return PJ_FALSE;
}

static void pjsip_report_remote_ack(aula_pjsip_instance *instance,
                                    aula_pjsip_dialog *dialog,
                                    const pjsip_rx_data *rdata) {
  aula_sip_event event;
  (void)memset(&event, 0, sizeof(event));
  event.kind = AULA_SIP_EVENT_REMOTE_ACK;
  /* An ACK has no transaction of its own. */
  pjsip_fill_transaction(&event.transaction, dialog,
                         AULA_SIP_TRANSACTION_ROLE_SERVER,
                         AULA_SIP_METHOD_ACK,
                         (uint32_t)rdata->msg_info.cseq->cseq);
  if (pjsip_transport_from_rdata(rdata, &event.transport) == AULA_STATUS_OK)
    (void)pjsip_emit_event(instance, dialog, &event);
}

static int pjsip_is_picture_fast_update(const pjsip_msg *message) {
  const pjsip_msg_body *body;
  if (message == NULL || message->line.req.method.id != PJSIP_OTHER_METHOD ||
      pj_stricmp2(&message->line.req.method.name, "INFO") != 0)
    return 0;
  body = message->body;
  return body != NULL && body->data != NULL && body->len != 0U &&
      body->len <= AULA_SIPD_MAX_SIP_MESSAGE_BYTES &&
      pj_stricmp2(&body->content_type.type, "application") == 0 &&
      pj_stricmp2(&body->content_type.subtype, "media_control+xml") == 0 &&
      aula_sip_media_control_is_picture_update(
          (aula_bytes){(const uint8_t *)body->data, (size_t)body->len});
}

static int pjsip_request_is_accepted(aula_pjsip_instance *instance,
                                     aula_pjsip_dialog *dialog,
                                     const pjsip_msg *message) {
  if (message->line.req.method.id == PJSIP_OPTIONS_METHOD) return 1;
  return pjsip_is_picture_fast_update(message) &&
         instance->sink == aula_sip_adapter_driver_sink &&
         aula_sip_adapter_note_picture_fast_update(
             (aula_sip_adapter *)instance->sink_context, dialog) ==
             AULA_STATUS_OK;
}

/* The invite session handles INVITE, CANCEL and BYE itself and passes on the
 * rest. PJSIP answers with 500 what this function does not accept. */
static pj_bool_t pjsip_on_rx_request(pjsip_rx_data *rdata) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  aula_pjsip_dialog *dialog =
      pjsip_bound_dialog(instance, pjsip_rdata_get_dlg(rdata));
  if (dialog == NULL) return PJ_FALSE;
  if (rdata->msg_info.msg->line.req.method.id == PJSIP_ACK_METHOD) {
    pjsip_report_remote_ack(instance, dialog, rdata);
    return PJ_TRUE;
  }
  pjsip_observe_in_dialog_info(dialog, rdata);
  if (!pjsip_request_is_accepted(instance, dialog, rdata->msg_info.msg))
    return PJ_FALSE;
  dialog->accepted_request = pjsip_rdata_get_tsx(rdata);
  return PJ_TRUE;
}

static aula_status pjsip_answer_reinvite(aula_pjsip_dialog *dialog, int code,
                                         const pjmedia_sdp_session *sdp) {
  aula_pjsip_reinvite *reinvite = dialog->reinvite;
  pjsip_tx_data *response = NULL;
  pj_status_t status;
  if (reinvite == NULL || reinvite->answered != 0 || dialog->invite == NULL)
    return AULA_STATUS_STATE_ERROR;
  status = pjsip_inv_initial_answer(dialog->invite, reinvite->rdata, code, NULL,
                                    sdp, &response);
  if (status == PJ_SUCCESS)
    status = pjsip_inv_send_msg(dialog->invite, response);
  if (status == PJ_SUCCESS) reinvite->answered = 1;
  return pjsip_operation_status("answer-reinvite", status);
}

/* The endpoint answers or refuses the offer during the event. */
static pj_status_t pjsip_inv_reinvite_received(
    pjsip_inv_session *invite, const pjmedia_sdp_session *offer,
    pjsip_rx_data *rdata) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  pjsip_dialog *native = invite->dlg;
  aula_pjsip_dialog *dialog = pjsip_bound_dialog(instance, native);
  aula_pjsip_reinvite reinvite = {rdata, pjsip_rdata_get_tsx(rdata), 0};
  aula_sip_reinvite details;
  aula_sip_event event;
  (void)offer;
  if (dialog == NULL) return PJ_EINVALIDOP;
  (void)memset(&event, 0, sizeof(event));
  (void)memset(&details, 0, sizeof(details));
  event.kind = AULA_SIP_EVENT_REINVITE;
  pjsip_fill_transaction(&event.transaction, reinvite.transaction,
                         AULA_SIP_TRANSACTION_ROLE_SERVER,
                         AULA_SIP_METHOD_REINVITE,
                         (uint32_t)rdata->msg_info.cseq->cseq);
  details.offer_sdp = pjsip_received_sdp(rdata);
  details.request_transaction = event.transaction;
  event.reinvite = &details;
  dialog->reinvite = &reinvite;
  if (pjsip_transport_from_rdata(rdata, &event.transport) == AULA_STATUS_OK)
    (void)pjsip_emit_event(instance, dialog, &event);
  /* The endpoint frees the dialog when it gives the call up. */
  dialog = pjsip_bound_dialog(instance, native);
  if (dialog == NULL) return PJ_SUCCESS;
  if (reinvite.answered == 0)
    (void)pjsip_answer_reinvite(dialog, PJSIP_SC_INTERNAL_SERVER_ERROR, NULL);
  dialog->reinvite = NULL;
  return PJ_SUCCESS;
}

/* PJSIP has chosen the transport and the address of the request by now. This
 * also covers the requests that PJSIP creates itself. */
static pj_status_t pjsip_on_tx_request(pjsip_tx_data *request) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  aula_pjsip_dialog *dialog =
      pjsip_bound_dialog(instance, pjsip_tdata_get_dlg(request));
  if (dialog == NULL) return PJ_SUCCESS;
  if (dialog->closing == 0 &&
      pjsip_tx_destination_matches_dialog(request, dialog)) {
    if (request->msg->line.req.method.id == PJSIP_BYE_METHOD)
      dialog->bye_sent = 1;
    return PJ_SUCCESS;
  }
  /* Otherwise the endpoint would not learn that a session refresh failed. */
  if (dialog->closing == 0)
    pjsip_queue_terminal_event(instance, dialog, PJSIP_SC_FORBIDDEN);
  return PJ_EINVALIDOP;
}

static void pjsip_inv_state_changed(pjsip_inv_session *invite, pjsip_event *event) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  aula_pjsip_dialog *dialog;
  (void)event;
  if (invite->state != PJSIP_INV_STATE_DISCONNECTED) return;
  dialog = pjsip_bound_dialog(instance, invite->dlg);
  if (dialog == NULL) return;
  pjsip_log_invite_disconnected((int)invite->state, (int)invite->cause,
                                dialog->closing != 0);
  /* Local teardown marks closing first. Only an independently initiated
   * native disconnect crosses the portable boundary. */
  if (dialog->closing != 0 || dialog->invite != invite) return;
  dialog->invite = NULL;
  dialog->closing = 1;
  pjsip_queue_terminal_event(instance, dialog, (int)invite->cause);
}

static pjsip_redirect_op pjsip_inv_stop_redirect(pjsip_inv_session *invite,
                                                 const pjsip_uri *target,
                                                 const pjsip_event *event) {
  (void)invite;
  (void)target;
  (void)event;
  /* The low-level adapter has no redirect-following policy. */
  return PJSIP_REDIRECT_STOP;
}

static aula_status pjsip_start_registration(aula_pjsip_instance *instance);

static aula_status pjsip_set_local_uri(aula_pjsip_instance *instance,
                                        const aula_pjsip_context *settings,
                                        const aula_sip_endpoint_config *endpoint) {
  const char *local_uri = settings->local_uri[0] == '\0' ? endpoint->outbound_uri :
                                                            settings->local_uri;
  if (local_uri == NULL || strlen(local_uri) >= sizeof(instance->local_uri_storage))
    return AULA_STATUS_INVALID_DATA;
  (void)memcpy(instance->local_uri_storage, local_uri, strlen(local_uri) + 1U);
  instance->local_uri = pj_str(instance->local_uri_storage);
  return AULA_STATUS_OK;
}

static aula_status pjsip_set_auth_username(aula_pjsip_instance *instance,
                                            const char *auth_username) {
  if (auth_username == NULL) return AULA_STATUS_OK;
  if (!aula_sip_text_is_safe(auth_username, sizeof(instance->auth_username)))
    return AULA_STATUS_INVALID_DATA;
  (void)memcpy(instance->auth_username, auth_username, strlen(auth_username) + 1U);
  return AULA_STATUS_OK;
}

static aula_status pjsip_instance_copy_crc_route(
    aula_pjsip_instance *instance, const aula_pjsip_context *settings) {
  return aula_sip_crc_route_initialize(&instance->crc_route,
                                        settings->crc_address);
}

static aula_status pjsip_start_instance(aula_pjsip_instance *instance,
                                          const aula_pjsip_context *settings,
                                          const aula_sip_endpoint_config *endpoint) {
  aula_status status;
  status = pjsip_initialize_stack(instance);
  if (status == AULA_STATUS_OK) status = pjsip_start_transports(instance, settings, endpoint);
  if (status == AULA_STATUS_OK) status = pjsip_start_registration(instance);
  return status;
}

static aula_status pjsip_create(void *context,
                                 const aula_sip_endpoint_config *endpoint,
                                 aula_sip_driver_event_sink sink,
                                 void *sink_context, void **out_instance) {
  aula_pjsip_instance *instance;
  aula_status status;
  const aula_pjsip_context *settings = (const aula_pjsip_context *)context;
  if (settings == NULL || endpoint == NULL || sink == NULL || out_instance == NULL ||
      *out_instance != NULL)
    return AULA_STATUS_INVALID_ARGUMENT;
  if (pjsip_active_instance != NULL) return AULA_STATUS_STATE_ERROR;
  instance = (aula_pjsip_instance *)calloc(1U, sizeof(*instance));
  if (instance == NULL) return AULA_STATUS_INTERNAL_ERROR;
  instance->sink = sink;
  instance->sink_context = sink_context;
  instance->configuration = endpoint;
  instance->callback_module.id = -1;
  instance->receive_guard_module.id = -1;
  instance->allow_tcp_fallback = endpoint->allow_tcp_fallback != 0;
  status = pjsip_instance_copy_crc_route(instance, settings);
  if (status == AULA_STATUS_OK)
    status = pjsip_set_local_uri(instance, settings, endpoint);
  if (status == AULA_STATUS_OK)
    status = pjsip_set_auth_username(instance, endpoint->auth_username);
  if (status == AULA_STATUS_OK) status = pjsip_start_instance(instance, settings, endpoint);
  if (status != AULA_STATUS_OK) {
    pjsip_release_instance(instance);
    return status;
  }
  pjsip_tsx_set_max_retransmit_count((int)endpoint->max_retransmissions);
  pjsip_active_instance = instance;
  *out_instance = instance;
  return AULA_STATUS_OK;
}
