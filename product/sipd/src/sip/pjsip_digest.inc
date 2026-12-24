/* Password challenges (RFC 7616). Calls and the proxy registration share the
 * parser and the signing; only SHA-256 with qop=auth is answered. */
typedef struct aula_pjsip_challenge_text {
  char realm[AULA_PJSIP_DIGEST_FIELD_BYTES];
  char nonce[AULA_PJSIP_DIGEST_FIELD_BYTES];
  char opaque[AULA_PJSIP_DIGEST_FIELD_BYTES];
  char algorithm[AULA_PJSIP_DIGEST_FIELD_BYTES];
  char qop[AULA_PJSIP_DIGEST_FIELD_BYTES];
  aula_sip_digest_challenge challenge;
} aula_pjsip_challenge_text;

static int pjsip_read_challenge(const pjsip_rx_data *rdata,
                                aula_pjsip_challenge_text *text) {
  const pjsip_www_authenticate_hdr *header;
  const pjsip_digest_challenge *digest;
  int proxy;
  (void)memset(text, 0, sizeof(*text));
  if (rdata == NULL || rdata->msg_info.msg == NULL) return 0;
  proxy = rdata->msg_info.msg->line.status.code == 407;
  header = (const pjsip_www_authenticate_hdr *)pjsip_msg_find_hdr(
      rdata->msg_info.msg,
      proxy ? PJSIP_H_PROXY_AUTHENTICATE : PJSIP_H_WWW_AUTHENTICATE, NULL);
  if (header == NULL || pj_stricmp2(&header->scheme, "Digest") != 0) return 0;
  digest = &header->challenge.digest;
  if (!pjsip_copy_text(text->realm, sizeof(text->realm), digest->realm) ||
      !pjsip_copy_text(text->nonce, sizeof(text->nonce), digest->nonce) ||
      !pjsip_copy_text(text->algorithm, sizeof(text->algorithm),
                       digest->algorithm) ||
      !pjsip_copy_text(text->qop, sizeof(text->qop), digest->qop) ||
      (digest->opaque.slen != 0 &&
       !pjsip_copy_text(text->opaque, sizeof(text->opaque), digest->opaque)))
    return 0;
  if (strcmp(text->algorithm, "SHA-256") != 0 || strcmp(text->qop, "auth") != 0 ||
      !aula_sip_realm_is_safe(text->realm))
    return 0;
  text->challenge.realm = text->realm;
  text->challenge.nonce = text->nonce;
  text->challenge.opaque = text->opaque[0] == '\0' ? NULL : text->opaque;
  text->challenge.algorithm = text->algorithm;
  text->challenge.qop = text->qop;
  text->challenge.proxy_challenge = proxy;
  return 1;
}

static void pjsip_forget_credentials(pjsip_auth_clt_sess *session) {
  pjsip_cred_info none;
  unsigned index;
  for (index = 0U; index < session->cred_cnt; ++index) {
    if (session->cred_info[index].data.ptr != NULL &&
        session->cred_info[index].data.slen > 0)
      pjsip_wipe(session->cred_info[index].data.ptr,
                 (size_t)session->cred_info[index].data.slen);
  }
  (void)memset(&none, 0, sizeof(none));
  (void)pjsip_auth_clt_set_credentials(session, 0, &none);
}

/* PJSIP holds the password only while it computes the answer. */
static pj_status_t pjsip_sign_request(
    aula_pjsip_instance *instance, pjsip_auth_clt_sess *session,
    const pjsip_auth_clt_async_on_chal_param *parameters, const char *realm,
    aula_bytes password, pjsip_tx_data **out_request) {
  pjsip_cred_info credential;
  pj_status_t status;
  (void)memset(&credential, 0, sizeof(credential));
  credential.scheme = pj_str("digest");
  credential.username = pj_str(instance->auth_username);
  credential.realm = pj_str((char *)realm);
  credential.data_type = PJSIP_CRED_DATA_PLAIN_PASSWD;
  credential.data.ptr = (char *)password.data;
  credential.data.slen = (pj_ssize_t)password.length;
  credential.algorithm_type = PJSIP_AUTH_ALGORITHM_SHA256;
  status = pjsip_auth_clt_set_credentials(session, 1, &credential);
  if (status == PJ_SUCCESS)
    status = pjsip_auth_clt_reinit_req(session, parameters->rdata,
                                       parameters->tdata, out_request);
  pjsip_forget_credentials(session);
  return status;
}

static pj_status_t pjsip_sign_with_password(
    aula_pjsip_instance *instance, pjsip_auth_clt_sess *session,
    const pjsip_auth_clt_async_on_chal_param *parameters,
    const aula_pjsip_challenge_text *text, pjsip_tx_data **out_request) {
  const aula_sip_endpoint_config *settings = instance->configuration;
  uint8_t password_data[512];
  aula_mutable_bytes password = {password_data, sizeof(password_data), 0U};
  pj_status_t status = PJ_EINVAL;
  if (settings->credential_provider != NULL &&
      instance->auth_username[0] != '\0' &&
      settings->credential_provider(settings->credential_context,
                                    &text->challenge, &password) ==
          AULA_STATUS_OK &&
      password.length != 0U && password.length <= password.capacity)
    status = pjsip_sign_request(instance, session, parameters, text->realm,
                                (aula_bytes){password_data, password.length},
                                out_request);
  pjsip_wipe(password_data, sizeof(password_data));
  return status;
}

/* A call keeps the realm of its first challenge. */
static void pjsip_remember_authority(aula_pjsip_dialog *dialog,
                                     const aula_sip_digest_challenge *challenge) {
  (void)pjsip_copy_text(dialog->digest_realm, sizeof(dialog->digest_realm),
                        pj_str((char *)challenge->realm));
  dialog->digest_proxy = challenge->proxy_challenge != 0;
}

static int pjsip_is_known_authority(const aula_pjsip_dialog *dialog,
                                    const aula_sip_digest_challenge *challenge) {
  return dialog->digest_realm[0] == '\0' ||
         (strcmp(dialog->digest_realm, challenge->realm) == 0 &&
          dialog->digest_proxy == (challenge->proxy_challenge != 0));
}

static aula_status pjsip_send_signed_request(aula_pjsip_dialog *dialog,
                                             aula_pjsip_challenge *challenge,
                                             pjsip_tx_data *request) {
  pj_status_t status;
  challenge->answered = 1;
  dialog->sending = 1;
  status = pjsip_auth_clt_async_send_req(challenge->session, challenge->token,
                                         request);
  dialog->sending = 0;
  return pjsip_operation_status("digest-send", status);
}

/* A challenge to a request that PJSIP sends on its own, such as a session
 * refresh. The adapter does not know these requests. Each is signed once. */
static void pjsip_sign_native_request(aula_pjsip_instance *instance,
                                      aula_pjsip_dialog *dialog,
                                      aula_pjsip_challenge *challenge,
                                      const aula_pjsip_challenge_text *text) {
  const pjsip_cseq_hdr *cseq = challenge->parameters->rdata->msg_info.cseq;
  aula_sip_transport_info next_hop;
  pjsip_tx_data *request = NULL;
  if ((uint32_t)cseq->cseq == dialog->signed_refresh_cseq ||
      !pjsip_is_known_authority(dialog, &text->challenge) ||
      pjsip_sign_with_password(instance, challenge->session,
                               challenge->parameters, text, &request) !=
          PJ_SUCCESS)
    return;
  if (pjsip_authorize_dialog_destinations(instance, dialog, &next_hop) !=
          AULA_STATUS_OK ||
      pjsip_pin_dialog_request(request, &next_hop) != AULA_STATUS_OK) {
    (void)pjsip_tx_data_dec_ref(request);
    return;
  }
  pjsip_remember_authority(dialog, &text->challenge);
  dialog->signed_refresh_cseq = (uint32_t)dialog->dialog->local.cseq;
  (void)pjsip_send_signed_request(dialog, challenge, request);
}

/* A challenge to a request of a call. The endpoint decides during the event;
 * pjsip_digest() then sends the signed request. */
static pj_bool_t pjsip_on_call_challenge(
    pjsip_auth_clt_sess *session, void *token,
    const pjsip_auth_clt_async_on_chal_param *parameters) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  aula_pjsip_dialog *dialog = pjsip_bound_dialog(
      instance, (pjsip_dialog *)parameters->user_data);
  const pjsip_rx_data *rdata = parameters->rdata;
  aula_pjsip_challenge_text text;
  aula_pjsip_challenge challenge = {session, token, parameters, 0};
  aula_sip_event event;
  /* The peer's BYE can end the session just before the answer to our request. */
  int readable = dialog != NULL && dialog->invite != NULL &&
      pjsip_read_challenge(rdata, &text);
  uint32_t number = pjsip_portable_number(dialog, rdata->msg_info.cseq);
  if (readable && number == 0U) {
    pjsip_sign_native_request(instance, dialog, &challenge, &text);
  } else if (readable) {
    dialog->fallback_at_ns = 0U;
    (void)memset(&event, 0, sizeof(event));
    event.kind = AULA_SIP_EVENT_DIGEST_CHALLENGE;
    pjsip_fill_transaction(&event.transaction,
                           pjsip_rdata_get_tsx((pjsip_rx_data *)rdata),
                           AULA_SIP_TRANSACTION_ROLE_CLIENT,
                           pjsip_response_method(dialog, rdata->msg_info.cseq),
                           number);
    event.response.status_code = (uint16_t)rdata->msg_info.msg->line.status.code;
    event.response.cseq_number = event.transaction.cseq_number;
    event.response.cseq_method = event.transaction.method;
    event.digest_challenge = &text.challenge;
    event.transport = dialog->peer;
    dialog->challenge = &challenge;
    (void)pjsip_emit_event(instance, dialog, &event);
    /* The endpoint frees the dialog when it gives the call up. */
    dialog = pjsip_bound_dialog(instance, (pjsip_dialog *)parameters->user_data);
    if (dialog != NULL) dialog->challenge = NULL;
  }
  if (challenge.answered == 0)
    (void)pjsip_auth_clt_async_abandon(session, token);
  return PJ_TRUE;
}
