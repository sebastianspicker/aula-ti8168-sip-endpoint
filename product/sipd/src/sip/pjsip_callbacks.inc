/* Low-level PJLIB/PJSIP only. All pj_* objects remain private behind the
 * aula_sip_driver_vtable boundary. */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pjlib-util.h>
#include <pjlib.h>
#include <pjsip.h>
#include <pjsip_ua.h>
#include <pjsip-ua/sip_inv.h>
#include <pjsip-ua/sip_timer.h>
#include <pjsip-ua/sip_100rel.h>
#include <pjmedia/sdp.h>
#include <pjsip/sip_transport_tcp.h>
#if defined(PJ_HAS_SSL_SOCK) && PJ_HAS_SSL_SOCK
#include <pjsip/sip_transport_tls.h>
#endif
#include <pjsip/sip_transport_udp.h>
#include <stdio.h>
#include <stdlib.h>

#if !PJSIP_TCP_TRANSPORT_DONT_CREATE_LISTENER || \
    !PJSIP_TLS_TRANSPORT_DONT_CREATE_LISTENER
#error "pjproject may not listen: run make sipd-pjsip, or prepare-pjproject-signaling.sh and a build from a clean tree"
#endif

#define AULA_PJSIP_KEEP_ALIVE_INTERVAL_SECONDS 90L
#define AULA_PJSIP_SESSION_TIMER_MIN_SECONDS 90U
#define AULA_PJSIP_SESSION_TIMER_EXPIRES_SECONDS 180U
#define AULA_PJSIP_DIALOG_KEY_BYTES 256U
#define AULA_PJSIP_HOST_BYTES 256U

/* A challenge and a re-INVITE exist only while PJSIP waits in the callback that
 * reports them, so both live on that callback's stack. */
typedef struct aula_pjsip_challenge {
  pjsip_auth_clt_sess *session;
  void *token;
  const pjsip_auth_clt_async_on_chal_param *parameters;
  int answered;
} aula_pjsip_challenge;

typedef struct aula_pjsip_reinvite {
  pjsip_rx_data *rdata;
  pjsip_transaction *transaction;
  int answered;
} aula_pjsip_reinvite;

/* A host that has already been resolved to the peer of this call. */
typedef struct aula_pjsip_verified_host {
  char host[AULA_PJSIP_HOST_BYTES];
  uint16_t port;
  aula_transport transport;
} aula_pjsip_verified_host;

typedef struct aula_pjsip_dialog {
  char target_uri[AULA_SIP_MAX_URI_BYTES];
  uint8_t offer[AULA_SIPD_MAX_SDP_BYTES];
  size_t offer_length;
  aula_sip_transport_info peer;
  /* The PJSIP side, which the TCP fallback replaces as a whole. */
  pjsip_dialog *dialog;
  pjsip_inv_session *invite;
  pjsip_transport *transport;
  int session_retained;
  int closing;
  int bye_sent;
  int sending;
  int heard_from_peer;
  int connection_lost;
  int guard_tracked;
  char guard_call_id[AULA_PJSIP_DIALOG_KEY_BYTES];
  char guard_local_tag[AULA_PJSIP_DIALOG_KEY_BYTES];
  struct aula_pjsip_dialog *guard_next;
  aula_pjsip_verified_host verified_target;
  aula_pjsip_verified_host verified_route;
  /* 0 when no fallback is due any more. */
  uint64_t fallback_at_ns;
  struct aula_pjsip_dialog *terminal_next;
  int terminal_queued;
  int native_status_code;
  /* PJSIP numbers its own requests, too, so its CSeq can be ahead of the one
   * that the adapter counts. */
  uint32_t initial_invite_cseq;
  uint32_t initial_invite_number;
  uint32_t portable_request_cseq;
  uint32_t portable_request_number;
  aula_sip_method portable_request_method;
  int portable_request_tracked;
  uint32_t signed_refresh_cseq;
  char digest_realm[AULA_PJSIP_DIGEST_FIELD_BYTES];
  int digest_proxy;
  aula_pjsip_challenge *challenge;
  aula_pjsip_reinvite *reinvite;
  const pjsip_transaction *accepted_request;
  unsigned int info_diagnostic_count;
} aula_pjsip_dialog;

typedef struct aula_pjsip_media_watch aula_pjsip_media_watch;

typedef struct aula_pjsip_instance {
  aula_sip_driver_event_sink sink;
  void *sink_context;
  /* Owned by the adapter, which updates it when the operator changes the
   * profile. */
  const aula_sip_endpoint_config *configuration;
  pj_caching_pool caching_pool;
  pj_pool_t *pool;
  pjsip_endpoint *endpoint;
  pjsip_regc *registration;
  pjsip_transport *registration_transport;
  uint64_t registration_retry_ns;
  uint64_t registration_expires_ns;
  uint32_t registration_failures;
  uint32_t registration_digest_attempts;
  int registration_status_code;
  int registration_active;
  unsigned registration_expiration;
  int registration_enabled;
  pjsip_module receive_guard_module;
  pjsip_module callback_module;
  pjsip_inv_callback invite_callbacks;
  char local_uri_storage[AULA_PJSIP_REGISTRAR_BYTES];
  char auth_username[AULA_SIP_MAX_USERNAME_BYTES];
  pj_str_t local_uri;
  pjsip_transport *udp_transport;
  pjsip_tpfactory *tcp_factory;
#if defined(PJ_HAS_SSL_SOCK) && PJ_HAS_SSL_SOCK
  pjsip_tpfactory *tls_factory;
#endif
  int caching_pool_initialized;
  int pj_initialized;
  aula_sip_crc_route crc_route;
  int allow_tcp_fallback;
  aula_pjsip_dialog *guard_head;
  aula_pjsip_dialog *terminal_head;
  aula_pjsip_dialog *terminal_tail;
  aula_pjsip_media_watch *media_watches;
  size_t media_watch_count;
} aula_pjsip_instance;

static aula_pjsip_instance *pjsip_callback_instance;
static aula_pjsip_instance *pjsip_active_instance;
static aula_status pjsip_status(pj_status_t status);
static aula_status pjsip_emit_event(aula_pjsip_instance *instance,
                                     aula_pjsip_dialog *dialog,
                                     aula_sip_event *event);
static pj_bool_t pjsip_on_rx_guard(pjsip_rx_data *rdata);
static pj_status_t pjsip_on_tx_request(pjsip_tx_data *request);
static void pjsip_on_tsx_state(pjsip_transaction *transaction,
                               pjsip_event *event);
static void pjsip_inv_state_changed(pjsip_inv_session *invite, pjsip_event *event);
static void pjsip_inv_send_ack(pjsip_inv_session *invite, pjsip_rx_data *rdata);
static pj_status_t pjsip_inv_reinvite_received(
    pjsip_inv_session *invite, const pjmedia_sdp_session *offer,
    pjsip_rx_data *rdata);
static pjsip_redirect_op pjsip_inv_stop_redirect(pjsip_inv_session *invite,
                                                 const pjsip_uri *target,
                                                 const pjsip_event *event);
static void pjsip_terminate_invite_session(aula_pjsip_dialog *dialog,
                                           int status_code);

#include "pjsip_readiness.inc"

#include "pjsip_callbacks_queues.inc"

static pj_bool_t pjsip_on_rx_request(pjsip_rx_data *rdata);

/* The call that a PJSIP dialog belongs to, or NULL once it has been given up. */
static aula_pjsip_dialog *pjsip_bound_dialog(const aula_pjsip_instance *instance,
                                             const pjsip_dialog *native) {
  return instance == NULL || native == NULL ||
                 instance->callback_module.id < 0 ? NULL :
      (aula_pjsip_dialog *)native->mod_data[instance->callback_module.id];
}

static aula_sip_method pjsip_method_from_native(const pjsip_method *method) {
  if (method == NULL) return AULA_SIP_METHOD_INVITE;
  if (method->id == PJSIP_ACK_METHOD) return AULA_SIP_METHOD_ACK;
  if (method->id == PJSIP_CANCEL_METHOD) return AULA_SIP_METHOD_CANCEL;
  if (method->id == PJSIP_BYE_METHOD) return AULA_SIP_METHOD_BYE;
  return AULA_SIP_METHOD_INVITE;
}

static aula_sip_method pjsip_response_method(
    const aula_pjsip_dialog *dialog, const pjsip_cseq_hdr *cseq) {
  if (cseq->method.id == PJSIP_INVITE_METHOD &&
      (uint32_t)cseq->cseq != dialog->initial_invite_cseq)
    return AULA_SIP_METHOD_REINVITE;
  return pjsip_method_from_native(&cseq->method);
}

static int pjsip_native_method_matches_portable(
    const pjsip_method *native, aula_sip_method portable) {
  if (native == NULL) return 0;
  if (portable == AULA_SIP_METHOD_REINVITE)
    return native->id == PJSIP_INVITE_METHOD;
  return pjsip_method_from_native(native) == portable;
}

/* The adapter's number of the request that is answered, or 0 for one that
 * belongs to PJSIP. */
static uint32_t pjsip_portable_number(
    const aula_pjsip_dialog *dialog, const pjsip_cseq_hdr *cseq) {
  if (dialog == NULL || cseq == NULL || cseq->cseq <= 0) return 0U;
  if (dialog->portable_request_tracked != 0 &&
      (uint32_t)cseq->cseq == dialog->portable_request_cseq &&
      pjsip_native_method_matches_portable(
          &cseq->method, dialog->portable_request_method))
    return dialog->portable_request_number;
  /* The INVITE still gets its own answer after our CANCEL. */
  return cseq->method.id == PJSIP_INVITE_METHOD &&
      (uint32_t)cseq->cseq == dialog->initial_invite_cseq ?
      dialog->initial_invite_number : 0U;
}

static int pjsip_transaction_is_portable(
    const aula_pjsip_dialog *dialog, const pjsip_transaction *transaction) {
  pjsip_cseq_hdr synthetic;
  if (transaction == NULL || transaction->cseq <= 0) return 0;
  (void)memset(&synthetic, 0, sizeof(synthetic));
  synthetic.cseq = transaction->cseq;
  synthetic.method = transaction->method;
  return pjsip_portable_number(dialog, &synthetic) != 0U;
}

static void pjsip_track_portable_request(aula_pjsip_dialog *dialog,
                                         uint32_t cseq, uint32_t number,
                                         aula_sip_method method) {
  dialog->portable_request_cseq = cseq;
  dialog->portable_request_number = number;
  dialog->portable_request_method = method;
  dialog->portable_request_tracked = 1;
}

static int pjsip_copy_text(char *destination, size_t capacity, pj_str_t text) {
  if (destination == NULL || text.ptr == NULL || text.slen <= 0 ||
      (size_t)text.slen >= capacity) return 0;
  (void)memcpy(destination, text.ptr, (size_t)text.slen);
  destination[text.slen] = '\0';
  return 1;
}

/* Empty when the message carries no session description. PJSIP also finds one
 * inside a multipart body. The bytes belong to the received message. */
static aula_bytes pjsip_received_sdp(pjsip_rx_data *rdata) {
  const pjsip_rdata_sdp_info *info = pjsip_rdata_get_sdp_info(rdata);
  if (info == NULL || info->body.ptr == NULL || info->body.slen <= 0 ||
      (size_t)info->body.slen > AULA_SIPD_MAX_SDP_BYTES)
    return (aula_bytes){NULL, 0U};
  return (aula_bytes){(const uint8_t *)info->body.ptr, (size_t)info->body.slen};
}

static aula_status pjsip_transport_from_rdata(
    const pjsip_rx_data *rdata, aula_sip_transport_info *transport) {
  unsigned address_length;
  if (rdata == NULL || transport == NULL || rdata->tp_info.transport == NULL)
    return AULA_STATUS_INVALID_ARGUMENT;
  (void)memset(transport, 0, sizeof(*transport));
  switch (rdata->tp_info.transport->key.type) {
    case PJSIP_TRANSPORT_UDP: transport->transport = AULA_TRANSPORT_UDP; break;
    case PJSIP_TRANSPORT_TCP: transport->transport = AULA_TRANSPORT_TCP; break;
    case PJSIP_TRANSPORT_TLS: transport->transport = AULA_TRANSPORT_TLS; break;
    default: return AULA_STATUS_UNSUPPORTED;
  }
  address_length = pj_sockaddr_get_addr_len(&rdata->pkt_info.src_addr);
  if (address_length != 4U && address_length != 16U) return AULA_STATUS_INVALID_DATA;
  transport->remote_address_length = (uint8_t)address_length;
  (void)memcpy(transport->remote_address,
               pj_sockaddr_get_addr(&rdata->pkt_info.src_addr), address_length);
  transport->remote_port = pj_sockaddr_get_port(&rdata->pkt_info.src_addr);
  transport->local_port = pj_sockaddr_get_port(&rdata->tp_info.transport->local_addr);
  transport->rport = transport->remote_port;
  return aula_sip_transport_is_valid(transport) ? AULA_STATUS_OK :
                                                  AULA_STATUS_INVALID_DATA;
}

static void pjsip_fill_transaction(aula_sip_transaction_identity *transaction,
                                   void *handle, aula_sip_transaction_role role,
                                   aula_sip_method method, uint32_t cseq) {
  (void)memset(transaction, 0, sizeof(*transaction));
  transaction->handle = handle;
  transaction->role = role;
  transaction->method = method;
  transaction->cseq_number = cseq;
}

static aula_status pjsip_emit_event(aula_pjsip_instance *instance,
                                     aula_pjsip_dialog *dialog,
                                     aula_sip_event *event) {
  aula_sip_driver_event driver_event;
  if (instance == NULL || dialog == NULL || event == NULL) return AULA_STATUS_INVALID_ARGUMENT;
  (void)memset(&driver_event, 0, sizeof(driver_event));
  driver_event.driver_dialog = dialog;
  driver_event.event = *event;
  return instance->sink(instance->sink_context, &driver_event);
}


static aula_status pjsip_status(pj_status_t status) {
  return status == PJ_SUCCESS ? AULA_STATUS_OK : AULA_STATUS_IO_ERROR;
}

static void pjsip_wipe(void *memory, size_t length) {
  volatile unsigned char *cursor = (volatile unsigned char *)memory;
  while (length-- > 0U) *cursor++ = 0U;
}

static void pjsip_unregister(aula_pjsip_instance *instance);
static void pjsip_drop_registration(aula_pjsip_instance *instance);

static void pjsip_release_instance(aula_pjsip_instance *instance) {
  if (instance == NULL) return;
  pjsip_media_readiness_cancel_instance(instance);
  if (pjsip_active_instance == instance) pjsip_active_instance = NULL;
  pjsip_unregister(instance);
  pjsip_drop_registration(instance);
  if (pjsip_callback_instance == instance) pjsip_callback_instance = NULL;
  if (instance->endpoint != NULL && instance->receive_guard_module.id >= 0)
    (void)pjsip_endpt_unregister_module(instance->endpoint,
                                        &instance->receive_guard_module);
  if (instance->endpoint != NULL && instance->callback_module.id >= 0)
    (void)pjsip_endpt_unregister_module(instance->endpoint, &instance->callback_module);
  if (instance->endpoint != NULL) pjsip_endpt_destroy(instance->endpoint);
  if (instance->pool != NULL) pj_pool_release(instance->pool);
  if (instance->caching_pool_initialized != 0)
    pj_caching_pool_destroy(&instance->caching_pool);
  if (instance->pj_initialized != 0) pj_shutdown();
  pjsip_wipe(instance, sizeof(*instance));
  free(instance);
}

static aula_status pjsip_initialize_stack(aula_pjsip_instance *instance) {
  pj_status_t status;
  /* PJSIP's own log would show peer addresses, dialled numbers and complete
   * messages, for every packet that anybody sends. */
  pj_log_set_level(0);
  status = pj_init();
  if (status != PJ_SUCCESS) return pjsip_status(status);
  instance->pj_initialized = 1;
  status = pjlib_util_init();
  if (status != PJ_SUCCESS) return pjsip_status(status);
  pj_caching_pool_init(&instance->caching_pool, NULL, 0U);
  instance->caching_pool_initialized = 1;
  instance->pool = pj_pool_create(&instance->caching_pool.factory, "aula-sip", 8192U,
                                  8192U, NULL);
  if (instance->pool == NULL) return AULA_STATUS_INTERNAL_ERROR;
  instance->media_watches = (aula_pjsip_media_watch *)pj_pool_calloc(
      instance->pool, AULA_PJSIP_MEDIA_WATCH_LIMIT,
      sizeof(*instance->media_watches));
  if (instance->media_watches == NULL) return AULA_STATUS_INTERNAL_ERROR;
  {
    size_t index;
    for (index = 0U; index < AULA_PJSIP_MEDIA_WATCH_LIMIT; ++index) {
      instance->media_watches[index].source_descriptor = -1;
      instance->media_watches[index].owned_descriptor = -1;
    }
  }
  status = pjsip_endpt_create(&instance->caching_pool.factory, "aula-sip",
                              &instance->endpoint);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  status = pjsip_tsx_layer_init_module(instance->endpoint);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  status = pjsip_ua_init_module(instance->endpoint, NULL);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  (void)memset(&instance->invite_callbacks, 0, sizeof(instance->invite_callbacks));
  instance->invite_callbacks.on_state_changed = &pjsip_inv_state_changed;
  instance->invite_callbacks.on_send_ack = &pjsip_inv_send_ack;
  instance->invite_callbacks.on_rx_reinvite = &pjsip_inv_reinvite_received;
  /* The invite usage never receives authorization to follow a redirect. */
  instance->invite_callbacks.on_redirected = &pjsip_inv_stop_redirect;
  status = pjsip_inv_usage_init(instance->endpoint, &instance->invite_callbacks);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  status = pjsip_100rel_init_module(instance->endpoint);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  status = pjsip_timer_init_module(instance->endpoint);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  (void)memset(&instance->callback_module, 0, sizeof(instance->callback_module));
  instance->callback_module.id = -1;
  instance->callback_module.name = pj_str("aula-pjsip");
  instance->callback_module.priority = PJSIP_MOD_PRIORITY_APPLICATION;
  instance->callback_module.on_rx_request = &pjsip_on_rx_request;
  instance->callback_module.on_tx_request = &pjsip_on_tx_request;
  instance->callback_module.on_tsx_state = &pjsip_on_tsx_state;
  status = pjsip_endpt_register_module(instance->endpoint, &instance->callback_module);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  (void)memset(&instance->receive_guard_module, 0,
               sizeof(instance->receive_guard_module));
  instance->receive_guard_module.id = -1;
  instance->receive_guard_module.name = pj_str("aula-pjsip-rx-guard");
  /* The guard must run before the transaction layer (16). It uses the
   * adapter-owned Call-ID/local-tag registry because UA association has not
   * happened yet, covering initial responses as well as established dialogs. */
  instance->receive_guard_module.priority = PJSIP_MOD_PRIORITY_TSX_LAYER - 1;
  instance->receive_guard_module.on_rx_request = &pjsip_on_rx_guard;
  instance->receive_guard_module.on_rx_response = &pjsip_on_rx_guard;
  status = pjsip_endpt_register_module(instance->endpoint,
                                       &instance->receive_guard_module);
  if (status != PJ_SUCCESS) {
    (void)pjsip_endpt_unregister_module(instance->endpoint, &instance->callback_module);
    return pjsip_status(status);
  }
  pjsip_callback_instance = instance;
  return pjsip_status(status);
}

/* A library that was built with other options than its headers say would accept
 * connections from everyone. */
static aula_status pjsip_require_no_listener(pj_status_t status,
                                             const pjsip_tpfactory *factory) {
  if (status != PJ_SUCCESS) return pjsip_status(status);
  if (pj_sockaddr_get_port(&factory->local_addr) == 0U) return AULA_STATUS_OK;
  aula_log_diagnostic(AULA_LOG_ERROR, "sip-stage=unexpected-listener");
  return AULA_STATUS_CONFIGURATION_ERROR;
}

static aula_status pjsip_start_transports(
    aula_pjsip_instance *instance, const aula_pjsip_context *settings,
    const aula_sip_endpoint_config *endpoint) {
  pj_status_t status;
  pj_sockaddr_in bound;
  const pj_sockaddr_in *local = NULL;
  if (instance == NULL || settings == NULL || endpoint == NULL)
    return AULA_STATUS_INVALID_ARGUMENT;
  /* Listen only on the configured address (the validated media address),
   * never on every interface, when one is configured. Port 0 stays
   * ephemeral. */
  if (settings->bind_address[0] != '\0') {
    pj_str_t address = pj_str((char *)settings->bind_address);
    if (pj_sockaddr_in_init(&bound, &address, 0U) != PJ_SUCCESS)
      return AULA_STATUS_CONFIGURATION_ERROR;
    local = &bound;
  }
  if (settings->profile == AULA_ZOOM_PROFILE_PROXY_REGISTRATION &&
      (endpoint->enable_tls == 0 ||
       endpoint->preferred_transport != AULA_TRANSPORT_TLS))
    return AULA_STATUS_CONFIGURATION_ERROR;
  if ((endpoint->enable_tls != 0) !=
      (endpoint->preferred_transport == AULA_TRANSPORT_TLS))
    return AULA_STATUS_CONFIGURATION_ERROR;
  /* Pin the documented PJSIP 90-second default as an explicit production
   * policy before either connection-oriented transport factory is created.
   * UDP has no equivalent policy in this adapter. */
  pjsip_cfg()->tcp.keep_alive_interval = AULA_PJSIP_KEEP_ALIVE_INTERVAL_SECONDS;
  pjsip_cfg()->tls.keep_alive_interval = AULA_PJSIP_KEEP_ALIVE_INTERVAL_SECONDS;
  if (endpoint->enable_tls != 0) {
#if defined(PJ_HAS_SSL_SOCK) && PJ_HAS_SSL_SOCK
    pjsip_tls_setting tls;
    if (settings->tls_ca_file[0] == '\0') return AULA_STATUS_CONFIGURATION_ERROR;
    pjsip_tls_setting_default(&tls);
    tls.ca_list_file = pj_str((char *)settings->tls_ca_file);
    tls.verify_server = PJ_TRUE;
    tls.verify_client = PJ_FALSE;
    tls.require_client_cert = PJ_FALSE;
    tls.enable_renegotiation = PJ_FALSE;
    tls.proto = PJ_SSL_SOCK_PROTO_TLS1_2 | PJ_SSL_SOCK_PROTO_TLS1_3;
    tls.timeout.sec = (long)(endpoint->transaction_timeout_ms / 1000U);
    tls.timeout.msec = (long)(endpoint->transaction_timeout_ms % 1000U);
    status = pjsip_tls_transport_start(instance->endpoint, &tls, local, NULL, 1U,
                                       &instance->tls_factory);
    return pjsip_require_no_listener(status, instance->tls_factory);
#else
    (void)settings;
    return AULA_STATUS_UNSUPPORTED;
#endif
  }
  /* The UDP socket also receives. TCP and TLS only open connections: requests
   * of the peer come through the connection of the call. */
  status = pjsip_udp_transport_start(instance->endpoint, local, NULL, 1U,
                                     &instance->udp_transport);
  if (status != PJ_SUCCESS) return pjsip_status(status);
  status = pjsip_tcp_transport_start(instance->endpoint, local, 1U,
                                     &instance->tcp_factory);
  return pjsip_require_no_listener(status, instance->tcp_factory);
}

static aula_status pjsip_parse_local_sdp(aula_pjsip_dialog *dialog,
                                         aula_bytes sdp,
                                         pjmedia_sdp_session **out_sdp) {
  /* PJSIP keeps pointers into the text, so it lives as long as the dialog. */
  char *text;
  if (sdp.data == NULL || sdp.length == 0U ||
      sdp.length > AULA_SIPD_MAX_SDP_BYTES)
    return AULA_STATUS_INVALID_ARGUMENT;
  text = (char *)pj_pool_alloc(dialog->dialog->pool, sdp.length + 1U);
  if (text == NULL) return AULA_STATUS_INTERNAL_ERROR;
  (void)memcpy(text, sdp.data, sdp.length);
  text[sdp.length] = '\0';
  return pjsip_status(pjmedia_sdp_parse(dialog->dialog->pool, text,
                                        (pj_size_t)sdp.length, out_sdp));
}
