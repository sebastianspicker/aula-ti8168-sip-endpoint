#define _POSIX_C_SOURCE 200809L

#include "gateway_internal.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum gateway_prepare_result {
  GATEWAY_PREPARE_COMPLETE = 1,
  GATEWAY_PREPARE_CONTROL = 2
};

static int copy_request_field(const char *source, char *destination, size_t capacity, const char **output) {
  if (source == NULL) {
    *output = NULL;
    return 1;
  }
  /* Flawfinder: ignore - argument NUL-terminated */
  if (strlen(source) >= capacity) return 0;
  (void)snprintf(destination, capacity, "%s", source);
  *output = destination;
  return 1;
}

static int copy_gateway_request(gateway_request_storage *storage, const aula_gateway_request *request) {
  storage->request = *request;
  return copy_request_field(request->method, storage->method, sizeof(storage->method), &storage->request.method) &&
      copy_request_field(request->path, storage->path, sizeof(storage->path), &storage->request.path) &&
      copy_request_field(request->origin, storage->origin, sizeof(storage->origin), &storage->request.origin) &&
      copy_request_field(request->fetch_site, storage->fetch_site, sizeof(storage->fetch_site),
                         &storage->request.fetch_site) &&
      copy_request_field(request->cookie, storage->cookie, sizeof(storage->cookie), &storage->request.cookie) &&
      copy_request_field(request->csrf_token, storage->csrf_token, sizeof(storage->csrf_token),
                         &storage->request.csrf_token) &&
      copy_request_field(request->idempotency_key, storage->idempotency_key, sizeof(storage->idempotency_key),
                         &storage->request.idempotency_key) &&
      copy_request_field(request->client_identity, storage->client_identity, sizeof(storage->client_identity),
                         &storage->request.client_identity) &&
      copy_request_field(request->server_address, storage->server_address, sizeof(storage->server_address),
                         &storage->request.server_address) &&
      copy_request_field(request->server_port, storage->server_port, sizeof(storage->server_port),
                         &storage->request.server_port) &&
      copy_request_field(request->body, storage->body, sizeof(storage->body), &storage->request.body);
}

static void copy_gateway_principal(gateway_transaction *transaction, const aula_gateway_session *session) {
  transaction->principal.used = 1;
  transaction->principal.role = session->role;
  /* nosemgrep - length bounded */
  (void)memcpy(transaction->principal.session_id, session->session_id,
              sizeof(transaction->principal.session_id));
  /* nosemgrep - length bounded */
  (void)memcpy(transaction->principal.token_hash, session->token_hash,
              sizeof(transaction->principal.token_hash));
  (void)snprintf(transaction->principal.username, sizeof(transaction->principal.username),
                "%s", session->username);
}

static int advance_transaction_time(gateway_transaction *transaction) {
  uint64_t now, elapsed, updated;
  if (!gateway_monotonic_milliseconds(&now) || now < transaction->started_at_milliseconds) return 0;
  elapsed = (now - transaction->started_at_milliseconds) / UINT64_C(1000);
  updated = elapsed > UINT64_MAX - transaction->requested_at_seconds ? UINT64_MAX :
      transaction->requested_at_seconds + elapsed;
  transaction->storage.request.now = updated;
  transaction->private_request.now = updated;
  return 1;
}

static aula_gateway_session *find_principal_session(aula_gateway *gateway,
                                                      const gateway_transaction *transaction) {
  size_t index;
  for (index = 0U; index < gateway->config.max_sessions; ++index) {
    aula_gateway_session *session = &gateway->sessions[index];
    if (session->used && gateway_secure_equal(session->session_id, transaction->principal.session_id,
                                              sizeof(session->session_id))) return session;
  }
  return NULL;
}

static int transaction_session_is_expired(const aula_gateway_session *session, uint64_t now) {
  return now < session->created_at ||
      now - session->created_at > AULA_GATEWAY_SESSION_ABSOLUTE_SECONDS ||
      (now >= session->last_seen_at && now - session->last_seen_at > AULA_GATEWAY_SESSION_IDLE_SECONDS);
}

static int transaction_credentials_are_valid(aula_gateway *gateway, const gateway_transaction *transaction,
                                             const aula_gateway_session *session) {
  uint8_t token_hash[AULA_GATEWAY_HASH_BYTES] = {0};
  int used_grace = 0;
  int valid = gateway_request_token_hash(transaction->request, token_hash) &&
      gateway_find_session_by_token(gateway, token_hash, transaction->request->now, &used_grace) == session;
  OPENSSL_cleanse(token_hash, sizeof(token_hash));
  if ((transaction->plan.flags & R_MUTATION) != 0U)
    valid = valid && gateway_session_csrf_is_valid(session, transaction->request->csrf_token);
  return valid;
}

static aula_gateway_session *validated_principal_session(aula_gateway *gateway,
                                                           const gateway_transaction *transaction) {
  aula_gateway_session *session = find_principal_session(gateway, transaction);
  const aula_gateway_account *account;
  if (session == NULL) return NULL;
  account = aula_gateway_find_account(gateway, transaction->principal.username);
  if (transaction_session_is_expired(session, transaction->request->now) ||
      strcmp(session->username, transaction->principal.username) != 0 ||
      session->role != transaction->principal.role || account == NULL ||
      account->role != session->role || session->role < transaction->plan.role) {
    OPENSSL_cleanse(session, sizeof(*session));
    return NULL;
  }
  return transaction_credentials_are_valid(gateway, transaction, session) ? session : NULL;
}

static enum gateway_prepare_result prepare_gateway_transaction(aula_gateway *gateway,
                                                                gateway_transaction *transaction,
                                                                aula_gateway_response *response) {
  aula_gateway_session *session;
  int route;
  if (gateway_dispatch_auth(gateway, transaction->request, response)) return GATEWAY_PREPARE_COMPLETE;
  route = gateway_dispatch_route(transaction->request, &transaction->plan);
  if (route == 0) {
    gateway_write_error(response, 404U, "ROUTE_NOT_FOUND", "route is not available");
    return GATEWAY_PREPARE_COMPLETE;
  }
  session = gateway_authenticate(gateway, transaction->request, response,
                                 (transaction->plan.flags & R_MUTATION) != 0U);
  if (session == NULL || !gateway_require_role(session, transaction->plan.role, response))
    return GATEWAY_PREPARE_COMPLETE;
  if (!gateway_validate_route_body(transaction->request, &transaction->plan, response))
    return GATEWAY_PREPARE_COMPLETE;
  copy_gateway_principal(transaction, session);
  if (gateway_preflight(gateway, session, transaction->request, &transaction->plan, response) ||
      gateway_local_response(gateway, session, transaction->request, &transaction->plan, response))
    return GATEWAY_PREPARE_COMPLETE;
  if (!gateway_set_redacted_payload(&transaction->plan, transaction->request, transaction->sensitive, response))
    return GATEWAY_PREPARE_COMPLETE;
  return GATEWAY_PREPARE_CONTROL;
}

static int revalidate_gateway_transaction(aula_gateway *gateway, gateway_transaction *transaction,
                                          aula_gateway_response *response) {
  aula_gateway_session *session;
  if (!advance_transaction_time(transaction)) {
    response->set_cookie[0] = '\0';
    gateway_write_error(response, 500U, "INTERNAL", "request clock is unavailable");
    return 0;
  }
  session = validated_principal_session(gateway, transaction);
  if (session == NULL) {
    response->set_cookie[0] = '\0';
    gateway_write_error(response, 401U, "UNAUTHORIZED", "session is required");
    return 0;
  }
  if (response->set_cookie[0] != '\0' &&
      !gateway_secure_equal(session->token_hash, transaction->principal.token_hash,
                            sizeof(session->token_hash)))
    response->set_cookie[0] = '\0';
  return !gateway_preflight(gateway, session, transaction->request, &transaction->plan, response);
}

static int transaction_requires_live_session(const gateway_transaction *transaction) {
  return strcmp(transaction->request->path, "/zoom/api/v1/diagnostics") == 0 ||
      (transaction->plan.flags & (R_EXPORT | R_DEVICE)) != 0U;
}

static void finish_gateway_transaction(aula_gateway *gateway, gateway_transaction *transaction,
                                       int control_result, const char *backend,
                                       aula_gateway_response *response) {
  aula_gateway_session *session;
  session = advance_transaction_time(transaction) ? validated_principal_session(gateway, transaction) : NULL;
  if (session == NULL) {
    response->set_cookie[0] = '\0';
  } else if (response->set_cookie[0] != '\0' &&
             !gateway_secure_equal(session->token_hash, transaction->principal.token_hash,
                                   sizeof(session->token_hash))) {
    response->set_cookie[0] = '\0';
  }
  if (session == NULL && transaction_requires_live_session(transaction)) {
    gateway_write_error(response, 401U, "UNAUTHORIZED", "session is required");
    return;
  }
  if ((transaction->plan.flags & R_DEVICE) != 0U) {
    gateway_finish_device_reply(control_result, backend, response);
    return;
  }
  (void)gateway_finish_backend_response(gateway, &transaction->principal, session, transaction->request,
      &transaction->plan, control_result, backend, response);
}

/* Waits at most one control timeout for the read lane of the daemon or the
 * device companion, so that a hanging one does not queue every worker behind it. pthread_mutex_timedlock would do, but
 * macOS has none. */
static int acquire_read_lane(aula_gateway *gateway, int *busy) {
  const uint64_t limit = gateway->config.control_timeout_milliseconds;
  uint64_t started, now;
  int acquired = 0;
  if (!gateway_monotonic_milliseconds(&started) ||
      pthread_mutex_lock(&gateway->read_control_mutex) != 0) return 0;
  while (*busy) {
    struct timespec deadline;
    uint64_t nanoseconds;
    int waited;
    if (!gateway_monotonic_milliseconds(&now) || now - started >= limit ||
        clock_gettime(CLOCK_REALTIME, &deadline) != 0) break;
    nanoseconds = (uint64_t)deadline.tv_nsec + (limit - (now - started)) * UINT64_C(1000000);
    deadline.tv_sec += (time_t)(nanoseconds / UINT64_C(1000000000));
    deadline.tv_nsec = (long)(nanoseconds % UINT64_C(1000000000));
    waited = pthread_cond_timedwait(&gateway->read_lane_free, &gateway->read_control_mutex,
                                    &deadline);
    if (waited != 0 && waited != ETIMEDOUT) break;
  }
  if (!*busy) {
    *busy = 1;
    acquired = 1;
  }
  (void)pthread_mutex_unlock(&gateway->read_control_mutex);
  return acquired;
}

static int acquire_control_lane(aula_gateway *gateway, int mutation, int device) {
  return mutation ? pthread_mutex_lock(&gateway->control_mutex) == 0 :
      acquire_read_lane(gateway, &gateway->read_lane_busy[device]);
}

static void release_control_lane(aula_gateway *gateway, int mutation, int device) {
  if (mutation) {
    (void)pthread_mutex_unlock(&gateway->control_mutex);
    return;
  }
  if (pthread_mutex_lock(&gateway->read_control_mutex) != 0) return;
  gateway->read_lane_busy[device] = 0;
  (void)pthread_cond_broadcast(&gateway->read_lane_free);
  (void)pthread_mutex_unlock(&gateway->read_control_mutex);
}

static int execute_gateway_transaction(aula_gateway *gateway, gateway_transaction *transaction,
                                       aula_gateway_control_fn control, void *context,
                                       aula_gateway_response *response) {
  char backend[GATEWAY_LSZ1_MAX_PAYLOAD + 1U] = {0};
  int control_result;
  const int mutation = (transaction->plan.flags & R_MUTATION) != 0U;
  const int device = (transaction->plan.flags & R_DEVICE) != 0U;
  if (!acquire_control_lane(gateway, mutation, device)) {
    if (mutation || !gateway_state_lock(gateway)) return 0;
    /* The read lane stayed busy: answer as for an unreachable service. */
    finish_gateway_transaction(gateway, transaction, 0, backend, response);
    gateway_state_unlock(gateway);
    return 1;
  }
  if (!gateway_state_lock(gateway)) {
    release_control_lane(gateway, mutation, device);
    return 0;
  }
  if (!revalidate_gateway_transaction(gateway, transaction, response)) {
    gateway_state_unlock(gateway);
    release_control_lane(gateway, mutation, device);
    return 1;
  }
  gateway_state_unlock(gateway);
  control_result = device ?
      gateway_device_backend_reply(&gateway->config, transaction, backend, sizeof(backend)) :
      gateway_backend_control_reply(control, context, &transaction->plan, backend);
  if (!gateway_state_lock(gateway)) {
    OPENSSL_cleanse(backend, sizeof(backend));
    release_control_lane(gateway, mutation, device);
    return 0;
  }
  finish_gateway_transaction(gateway, transaction, control_result, backend, response);
  gateway_state_unlock(gateway);
  release_control_lane(gateway, mutation, device);
  OPENSSL_cleanse(backend, sizeof(backend));
  return 1;
}

static int handle_request(aula_gateway *gateway, const aula_gateway_request *request,
                          aula_gateway_control_fn control, void *context, aula_gateway_response *response) {
  gateway_transaction transaction;
  enum gateway_prepare_result prepared;
  int result = 1;
  if (!gateway_valid_request(gateway, request, response)) return 0;
  (void)memset(response, 0, sizeof(*response));
  (void)memset(&transaction, 0, sizeof(transaction));
  transaction.plan.payload = "{}";
  transaction.plan.role = AULA_GATEWAY_ROLE_VIEWER;
  if (!copy_gateway_request(&transaction.storage, request)) {
    gateway_write_error(response, 400U, "REQUEST_INVALID", "request fields exceed their bounds");
    goto cleanup;
  }
  transaction.requested_at_seconds = request->now;
  if (!gateway_monotonic_milliseconds(&transaction.started_at_milliseconds)) {
    result = 0;
    goto cleanup;
  }
  transaction.request = gateway_request_with_cleansed_body(&transaction.storage.request,
      &transaction.private_request, transaction.request_copy, response);
  if (transaction.request == NULL) goto cleanup;
  if (strcmp(transaction.request->path, "/zoom/api/v1/auth/login") == 0) {
    if (strcmp(transaction.request->method, "POST") != 0)
      gateway_write_error(response, 405U, "METHOD_NOT_ALLOWED", "POST is required");
    else
      result = gateway_handle_login(gateway, transaction.request, response);
    goto cleanup;
  }
  if (!gateway_state_lock(gateway)) {
    result = 0;
    goto cleanup;
  }
  prepared = prepare_gateway_transaction(gateway, &transaction, response);
  gateway_state_unlock(gateway);
  if (prepared == GATEWAY_PREPARE_CONTROL)
    result = execute_gateway_transaction(gateway, &transaction, control, context, response);
cleanup:
  OPENSSL_cleanse(&transaction, sizeof(transaction));
  return result;
}

int aula_gateway_handle(aula_gateway *gateway, const aula_gateway_request *request,
                         aula_gateway_control_fn control, void *context, aula_gateway_response *response) {
  uint64_t started = 0U;
  uint64_t finished = 0U;
  int result;
  (void)gateway_monotonic_milliseconds(&started);
  result = handle_request(gateway, request, control, context, response);
  if (!gateway_monotonic_milliseconds(&finished) || finished < started) finished = started;
  gateway_log_request(gateway, request, response, result, finished - started);
  return result;
}
