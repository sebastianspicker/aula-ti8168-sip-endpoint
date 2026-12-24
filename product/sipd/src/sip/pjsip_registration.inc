/* Registration at the provider's proxy (zoom_proxy). PJSIP renews it before it
 * expires. When an attempt fails, the connection breaks or the registration
 * runs out, a new attempt starts over: host lookup, authorization, TLS
 * connection with certificate check, REGISTER. */
#ifndef AULA_PJSIP_REGISTRATION_RETRY_SECONDS
#define AULA_PJSIP_REGISTRATION_RETRY_SECONDS 30U
#endif
/* The wait doubles with every failure: 30 s, 1, 2, 4, 8 and at most 10 min. */
#define AULA_PJSIP_REGISTRATION_RETRY_DOUBLINGS 5U
#define AULA_PJSIP_REGISTRATION_RETRY_LIMIT_SECONDS 600U
#define AULA_PJSIP_REGISTRATION_RETRY_AFTER_LIMIT_SECONDS 3600U
#define AULA_PJSIP_REGISTRATION_EXPIRES_SECONDS 300U

static uint64_t pjsip_seconds_from_now(uint32_t seconds) {
  uint64_t now;
  if (aula_platform_monotonic_now(&now) != AULA_STATUS_OK) return 1U;
  return now + (uint64_t)seconds * UINT64_C(1000000000);
}

static void pjsip_registration_failed(aula_pjsip_instance *instance,
                                      int status_code,
                                      uint32_t retry_after_seconds) {
  uint32_t delay;
  instance->registration_active = 0;
  instance->registration_expiration = 0U;
  instance->registration_status_code = status_code;
  /* Another try with the same password can lock the account. */
  if (status_code == 401 || status_code == 403 || status_code == 407)
    instance->registration_failures = AULA_PJSIP_REGISTRATION_RETRY_DOUBLINGS;
  delay = AULA_PJSIP_REGISTRATION_RETRY_SECONDS << instance->registration_failures;
  if (delay > AULA_PJSIP_REGISTRATION_RETRY_LIMIT_SECONDS)
    delay = AULA_PJSIP_REGISTRATION_RETRY_LIMIT_SECONDS;
  if (retry_after_seconds > AULA_PJSIP_REGISTRATION_RETRY_AFTER_LIMIT_SECONDS)
    retry_after_seconds = AULA_PJSIP_REGISTRATION_RETRY_AFTER_LIMIT_SECONDS;
  if (retry_after_seconds > delay) delay = retry_after_seconds;
  if (instance->registration_failures < AULA_PJSIP_REGISTRATION_RETRY_DOUBLINGS)
    ++instance->registration_failures;
  instance->registration_retry_ns = pjsip_seconds_from_now(delay);
}

static void pjsip_on_registration_complete(struct pjsip_regc_cbparam *result) {
  aula_pjsip_instance *instance = (aula_pjsip_instance *)result->token;
  if (instance == NULL || result->regc != instance->registration) return;
  if (result->is_unreg != 0) {
    instance->registration_active = 0;
    instance->registration_expiration = 0U;
    return;
  }
  if (result->status != PJ_SUCCESS || result->code < 200 ||
      result->code >= 300 || result->expiration == 0U) {
    pjsip_registration_failed(
        instance, result->code,
        result->rdata == NULL || result->rdata->msg_info.msg == NULL ? 0U :
            pjsip_retry_after_seconds(result->rdata->msg_info.msg));
    return;
  }
  instance->registration_active = 1;
  instance->registration_status_code = result->code;
  instance->registration_expiration = result->expiration;
  instance->registration_expires_ns = pjsip_seconds_from_now(result->expiration);
  instance->registration_retry_ns = 0U;
  instance->registration_failures = 0U;
  instance->registration_digest_attempts = 0U;
}

static pj_status_t pjsip_sign_registration(
    aula_pjsip_instance *instance, pjsip_auth_clt_sess *session,
    const pjsip_auth_clt_async_on_chal_param *parameters,
    pjsip_tx_data **out_request) {
  const aula_sip_endpoint_config *settings = instance->configuration;
  uint32_t limit = settings->max_digest_retries == 0U ?
      2U : settings->max_digest_retries;
  aula_pjsip_challenge_text text;
  if (instance->registration_digest_attempts >= limit ||
      !pjsip_read_challenge(parameters->rdata, &text))
    return PJ_EINVAL;
  ++instance->registration_digest_attempts;
  return pjsip_sign_with_password(instance, session, parameters, &text,
                                  out_request);
}

static pj_bool_t pjsip_on_registration_challenge(
    pjsip_auth_clt_sess *session, void *token,
    const pjsip_auth_clt_async_on_chal_param *parameters) {
  aula_pjsip_instance *instance = pjsip_callback_instance;
  pjsip_tx_data *request = NULL;
  if (instance != NULL && instance->registration != NULL &&
      session == pjsip_regc_get_auth_sess(instance->registration) &&
      pjsip_sign_registration(instance, session, parameters, &request) ==
          PJ_SUCCESS)
    (void)pjsip_auth_clt_async_send_req(session, token, request);
  else
    (void)pjsip_auth_clt_async_abandon(session, token);
  return PJ_TRUE;
}

static void pjsip_drop_registration(aula_pjsip_instance *instance) {
  pjsip_regc *registration = instance->registration;
  instance->registration = NULL;
  if (registration != NULL) (void)pjsip_regc_destroy(registration);
  if (instance->registration_transport != NULL)
    pjsip_transport_dec_ref(instance->registration_transport);
  instance->registration_transport = NULL;
  instance->registration_active = 0;
  instance->registration_expiration = 0U;
}

static aula_status pjsip_send_registration(aula_pjsip_instance *instance) {
  pjsip_auth_clt_async_setting authentication;
  pjsip_tpselector selector;
  pjsip_tx_data *request = NULL;
  pj_str_t registrar = pj_str(pjsip_context.registrar_uri);
  pj_str_t contact;
  char contact_text[AULA_PJSIP_REGISTRAR_BYTES];
  pj_status_t status;
  if (pjsip_local_contact(instance, instance->registration_transport,
                          contact_text, sizeof(contact_text)) != AULA_STATUS_OK)
    return AULA_STATUS_INVALID_DATA;
  contact = pj_str(contact_text);
  status = pjsip_regc_create(instance->endpoint, instance,
                             &pjsip_on_registration_complete,
                             &instance->registration);
  if (status == PJ_SUCCESS)
    status = pjsip_regc_init(instance->registration, &registrar,
                             &instance->local_uri, &instance->local_uri, 1,
                             &contact,
                             AULA_PJSIP_REGISTRATION_EXPIRES_SECONDS);
  (void)memset(&selector, 0, sizeof(selector));
  selector.type = PJSIP_TPSELECTOR_TRANSPORT;
  selector.u.transport = instance->registration_transport;
  if (status == PJ_SUCCESS)
    status = pjsip_regc_set_transport(instance->registration, &selector);
  (void)memset(&authentication, 0, sizeof(authentication));
  authentication.cb = &pjsip_on_registration_challenge;
  if (status == PJ_SUCCESS)
    status = pjsip_auth_clt_async_configure(
        pjsip_regc_get_auth_sess(instance->registration), &authentication);
  if (status == PJ_SUCCESS)
    status = pjsip_regc_register(instance->registration, PJ_TRUE, &request);
  if (status == PJ_SUCCESS)
    status = pjsip_regc_send(instance->registration, request);
  return pjsip_operation_status("register", status);
}

static aula_status pjsip_register(aula_pjsip_instance *instance) {
  aula_sip_resolver_request request;
  aula_sip_resolver_result result;
  pj_sockaddr remote;
  int remote_length;
  aula_status status;
  (void)memset(&request, 0, sizeof(request));
  (void)memset(&result, 0, sizeof(result));
  request.target_uri = pjsip_context.registrar_uri;
  request.preferred_transport = AULA_TRANSPORT_TLS;
  request.enable_tls = 1;
  /* PJSIP would use an open connection again, even if nothing answers there. */
  if (instance->registration_transport != NULL)
    (void)pjsip_transport_shutdown(instance->registration_transport);
  pjsip_drop_registration(instance);
  instance->registration_retry_ns = 0U;
  instance->registration_digest_attempts = 0U;
  status = pjsip_driver_resolve(NULL, instance, &request, &result);
  if (status == AULA_STATUS_OK)
    status = pjsip_reauthorize_transport(instance, &result.peer);
  if (status == AULA_STATUS_OK)
    status = pjsip_peer_to_sockaddr(&result.peer, &remote, &remote_length);
  if (status == AULA_STATUS_OK)
    status = pjsip_operation_status(
        "register-connect", pjsip_acquire_authorized_transport(
            instance, request.target_uri, &result.peer, &remote, remote_length,
            &instance->registration_transport));
  if (status == AULA_STATUS_OK) status = pjsip_send_registration(instance);
  if (status != AULA_STATUS_OK) pjsip_drop_registration(instance);
  return status;
}

static aula_status pjsip_start_registration(aula_pjsip_instance *instance) {
  const aula_sip_endpoint_config *settings = instance->configuration;
  aula_status status;
  if (settings->profile != AULA_ZOOM_PROFILE_PROXY_REGISTRATION)
    return AULA_STATUS_OK;
  if (pjsip_context.registrar_uri[0] == '\0' ||
      settings->credential_provider == NULL || settings->auth_username == NULL ||
      settings->auth_username[0] == '\0')
    return AULA_STATUS_CONFIGURATION_ERROR;
  instance->registration_enabled = 1;
  status = pjsip_register(instance);
  /* The network may come up later than this service. */
  if (status != AULA_STATUS_IO_ERROR) return status;
  pjsip_registration_failed(instance, 0, 0U);
  return AULA_STATUS_OK;
}

static void pjsip_unregister(aula_pjsip_instance *instance) {
  pjsip_tx_data *request = NULL;
  pj_time_val timeout = {0, 25};
  unsigned attempt;
  if (instance->endpoint == NULL || instance->registration == NULL ||
      instance->registration_active == 0)
    return;
  if (pjsip_regc_unregister(instance->registration, &request) != PJ_SUCCESS ||
      request == NULL ||
      pjsip_regc_send(instance->registration, request) != PJ_SUCCESS)
    return;
  /* The proxy gets a short time to answer. Its other contacts stay registered,
   * and a failure never prevents the local teardown. */
  for (attempt = 0U; attempt < 12U && instance->registration_active != 0;
       ++attempt)
    (void)pjsip_endpt_handle_events(instance->endpoint, &timeout);
}

static int pjsip_registration_is_lost(const aula_pjsip_instance *instance,
                                      uint64_t now) {
  const pjsip_transport *transport = instance->registration_transport;
  return (transport != NULL && (transport->is_shutdown != 0 ||
                                transport->is_destroying != 0)) ||
         (instance->registration_active != 0 &&
          now >= instance->registration_expires_ns);
}

static void pjsip_maintain_registration(aula_pjsip_instance *instance,
                                        uint64_t now) {
  if (instance->registration_enabled == 0) return;
  if (instance->configuration->profile != AULA_ZOOM_PROFILE_PROXY_REGISTRATION) {
    /* The operator has switched to a profile without the proxy. */
    pjsip_unregister(instance);
    pjsip_drop_registration(instance);
    instance->registration_status_code = 0;
    instance->registration_failures = 0U;
    instance->registration_retry_ns = now;
    return;
  }
  if (instance->registration_retry_ns == 0U &&
      pjsip_registration_is_lost(instance, now))
    pjsip_registration_failed(instance, 0, 0U);
  /* The host lookup may block, which must not interrupt a call. */
  if (instance->registration_retry_ns == 0U ||
      now < instance->registration_retry_ns || instance->guard_head != NULL)
    return;
  if (pjsip_register(instance) != AULA_STATUS_OK)
    pjsip_registration_failed(instance, 0, 0U);
}
