#define _POSIX_C_SOURCE 200809L

#include "gateway_internal.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>

static int login_schema_valid(json_t *root, const char *username, const char *password) {
  static const char *const keys[] = {"username", "password"};
  return gateway_json_object_exact(root, keys, 2U) && gateway_is_safe_username(username) &&
      /* Flawfinder: ignore - argument NUL-terminated */
      password != NULL && strlen(password) <= 256U;
}

static void snapshot_login_account(const aula_gateway *gateway, const char *username,
                                   aula_gateway_account *snapshot) {
  static const uint8_t salt_dummy[AULA_GATEWAY_SALT_BYTES] = {
      0x6c, 0x73, 0x32, 0x30, 0x30, 0x2d, 0x67, 0x61, 0x74, 0x65, 0x77, 0x61, 0x79, 0x2d, 0x76, 0x31};
  static const uint8_t hash_dummy[AULA_GATEWAY_HASH_BYTES] = {
      0x85, 0xfb, 0x07, 0xfe, 0x0d, 0x66, 0xb1, 0x66, 0xb1, 0xd0, 0x7a, 0x1b, 0xe9, 0xf5, 0xd4, 0xd1,
      0xe2, 0xef, 0xa7, 0xdb, 0xce, 0x5d, 0xf2, 0xbc, 0x73, 0xf1, 0x82, 0xa9, 0x61, 0x39, 0xa6, 0x56};
  const aula_gateway_account *account = aula_gateway_find_account(gateway, username);
  (void)memset(snapshot, 0, sizeof(*snapshot));
  if (account != NULL) {
    *snapshot = *account;
  } else {
    /* nosemgrep - length bounded */
    (void)memcpy(snapshot->salt, salt_dummy, sizeof(snapshot->salt));
    /* nosemgrep - length bounded */
    (void)memcpy(snapshot->password_hash, hash_dummy, sizeof(snapshot->password_hash));
  }
}

static int login_account_unchanged(const aula_gateway *gateway, const char *username,
                                   const aula_gateway_account *snapshot) {
  const aula_gateway_account *account = aula_gateway_find_account(gateway, username);
  return snapshot->configured && account != NULL && account->configured == snapshot->configured &&
      account->role == snapshot->role && strcmp(account->username, snapshot->username) == 0 &&
      gateway_secure_equal(account->salt, snapshot->salt, sizeof(account->salt)) &&
      gateway_secure_equal(account->password_hash, snapshot->password_hash,
                           sizeof(account->password_hash));
}

static int reserve_login_hash(aula_gateway *gateway, const char *username,
                              const aula_gateway_request *request, aula_gateway_account *snapshot,
                              aula_gateway_response *response) {
  unsigned int retry = 0U;
  int reserved = 0;
  if (!gateway_state_lock(gateway)) {
    gateway_write_error(response, 500U, "INTERNAL", "authentication state is unavailable");
    return 0;
  }
  if (gateway->login_hash_active) {
    gateway_write_rate_limited(response, 1U);
  } else if (!gateway_auth_budget_take(gateway, username, request, &retry)) {
    gateway_write_rate_limited(response, retry);
  } else {
    snapshot_login_account(gateway, username, snapshot);
    gateway->login_hash_active = 1;
    reserved = 1;
  }
  gateway_state_unlock(gateway);
  return reserved;
}

int gateway_handle_login(aula_gateway *gateway, const aula_gateway_request *request,
                         aula_gateway_response *response) {
  json_error_t error;
  json_t *root = NULL;
  const char *username, *password;
  char authenticated_username[33] = {0};
  char csrf[65] = {0};
  char data[128] = {0};
  uint8_t candidate[AULA_GATEWAY_HASH_BYTES] = {0};
  aula_gateway_account snapshot;
  uint64_t hashing_since, now;
  int derived = 0;
  (void)memset(&snapshot, 0, sizeof(snapshot));
  if (!gateway_request_origin_is_allowed(gateway, request)) {
    gateway_write_error(response, 403U, "ORIGIN_REQUIRED", "exact Origin is required");
    goto cleanup;
  }
  root = gateway_parse_json(request->body, &error);
  if (root == NULL) {
    gateway_write_error(response, 400U, "BAD_JSON", "body must be JSON");
    goto cleanup;
  }
  username = json_string_value(json_object_get(root, "username"));
  password = json_string_value(json_object_get(root, "password"));
  if (!login_schema_valid(root, username, password)) {
    gateway_write_error(response, 400U, "SCHEMA_INVALID", "body schema is invalid");
    goto cleanup;
  }
  (void)snprintf(authenticated_username, sizeof(authenticated_username), "%s", username);
  if (!reserve_login_hash(gateway, username, request, &snapshot, response)) goto cleanup;
  hashing_since = aula_gateway_clock_seconds();
  derived = gateway_password_hash_candidate(password, snapshot.salt, candidate);
  if (!gateway_state_lock(gateway)) {
    gateway_write_error(response, 500U, "INTERNAL", "authentication state is unavailable");
    goto cleanup;
  }
  gateway->login_hash_active = 0;
  /* Other requests ran during the hash and may have been seen later than this
   * one arrived; judged by the arrival time they would look expired. */
  now = request->now + (aula_gateway_clock_seconds() - hashing_since);
  if (!derived || !gateway_secure_equal(candidate, snapshot.password_hash, sizeof(candidate)) ||
      !login_account_unchanged(gateway, authenticated_username, &snapshot)) {
    gateway_write_error(response, 401U, "AUTH_INVALID", "invalid credentials");
  } else if (!gateway_session_slot_available(gateway, authenticated_username, snapshot.role,
                                             now)) {
    gateway_write_error(response, 503U, "SESSION_LIMIT", "all session slots hold higher-privileged sessions");
  } else if (gateway_new_session(gateway, authenticated_username, snapshot.role,
      now, response->set_cookie, csrf) == NULL) {
    gateway_write_error(response, 500U, "INTERNAL", "session creation failed");
  } else {
    (void)snprintf(data, sizeof(data), "{\"csrf_token\":\"%s\",\"role\":%u}",
                   csrf, (unsigned)snapshot.role);
    gateway_write_success(response, 200U, data);
  }
  gateway_state_unlock(gateway);
cleanup:
  if (root != NULL) json_decref(root);
  OPENSSL_cleanse(data, sizeof(data));
  OPENSSL_cleanse(candidate, sizeof(candidate));
  OPENSSL_cleanse(&snapshot, sizeof(snapshot));
  OPENSSL_cleanse(authenticated_username, sizeof(authenticated_username));
  OPENSSL_cleanse(csrf, sizeof(csrf));
  return 1;
}

static int bootstrap_schema_valid(json_t *root, const char *username, const char *password, const char *code) {
  static const char *const keys[] = {"username", "password", "bootstrap_code"};
  return gateway_json_object_exact(root, keys, 3U) && gateway_is_safe_username(username) &&
      password != NULL && code != NULL &&
      /* The hash's own bounds, checked here so that a typo costs no budget. */
      /* Flawfinder: ignore - argument NUL-terminated */
      strlen(password) >= 12U && strlen(password) <= 256U;
}

static int bootstrap_code_matches(const aula_gateway *gateway, const char *code) {
  /* Flawfinder: ignore - argument NUL-terminated */
  return strlen(code) == strlen(gateway->config.bootstrap_code) &&
      /* Flawfinder: ignore - argument NUL-terminated */
      gateway_secure_equal(code, gateway->config.bootstrap_code, strlen(gateway->config.bootstrap_code));
}

static int handle_bootstrap(aula_gateway *gateway, const aula_gateway_request *request,
                            aula_gateway_response *response) {
  json_error_t error;
  json_t *root = NULL;
  const char *username, *password, *code;
  uint8_t salt[AULA_GATEWAY_SALT_BYTES] = {0};
  unsigned retry = 0U;
  aula_gateway_account backup_accounts[AULA_GATEWAY_MAX_ACCOUNTS] = {{0}};
  unsigned int backup_revision = 0U;
  int backup_disabled = 0;
  aula_gateway_store_result store_result;
  int result = 1;
  if (!gateway_request_origin_is_allowed(gateway, request)) {
    gateway_write_error(response, 403U, "ORIGIN_REQUIRED", "exact Origin is required");
    goto cleanup;
  }
  if (gateway->bootstrap_disabled || aula_gateway_account_count(gateway) != 0U ||
      gateway->config.bootstrap_code == NULL) {
    gateway_write_error(response, 409U, "BOOTSTRAP_DISABLED", "bootstrap is disabled");
    goto cleanup;
  }
  root = gateway_parse_json(request->body, &error);
  if (root == NULL) {
    gateway_write_error(response, 400U, "BAD_JSON", "body must be JSON");
    goto cleanup;
  }
  username = json_string_value(json_object_get(root, "username"));
  password = json_string_value(json_object_get(root, "password"));
  code = json_string_value(json_object_get(root, "bootstrap_code"));
  if (!bootstrap_schema_valid(root, username, password, code)) {
    gateway_write_error(response, 400U, "SCHEMA_INVALID", "body schema is invalid");
    goto cleanup;
  }
  if (!gateway_auth_budget_take(gateway, username, request, &retry)) {
    gateway_write_rate_limited(response, retry);
    goto cleanup;
  }
  /* nosemgrep - length bounded */
  (void)memcpy(backup_accounts, gateway->accounts, sizeof(backup_accounts));
  backup_revision = gateway->account_revision;
  backup_disabled = gateway->bootstrap_disabled;
  if (!bootstrap_code_matches(gateway, code) || RAND_bytes(salt, sizeof(salt)) != 1 ||
      !aula_gateway_set_account(gateway, username, password, AULA_GATEWAY_ROLE_ADMIN, salt)) {
    /* nosemgrep */ /* Flawfinder: ignore - length bounded */
    (void)memcpy(gateway->accounts, backup_accounts, sizeof(backup_accounts));
    gateway->account_revision = backup_revision;
    gateway->bootstrap_disabled = backup_disabled;
    gateway_write_error(response, 403U, "BOOTSTRAP_INVALID", "bootstrap request rejected");
    goto cleanup;
  }
  gateway->bootstrap_disabled = 1;
  store_result = aula_gateway_store_account(gateway);
  if (store_result == AULA_GATEWAY_STORE_NOT_COMMITTED) {
    (void)memcpy(gateway->accounts, backup_accounts, sizeof(backup_accounts));
    gateway->account_revision = backup_revision;
    gateway->bootstrap_disabled = backup_disabled;
    gateway_write_error(response, 500U, "PERSISTENCE_FAILED", "account state was not saved");
    goto cleanup;
  }
  gateway_disable_bootstrap_code(gateway);
  if (store_result == AULA_GATEWAY_STORE_DURABILITY_UNCERTAIN) {
    gateway_write_error(response, 503U, "PERSISTENCE_UNCERTAIN",
                        "account was committed but restart durability was not confirmed");
    goto cleanup;
  }
  gateway_write_success(response, 201U, "{\"bootstrapped\":true}");
cleanup:
  if (root != NULL) json_decref(root);
  OPENSSL_cleanse(salt, sizeof(salt));
  OPENSSL_cleanse(backup_accounts, sizeof(backup_accounts));
  return result;
}

int gateway_dispatch_auth(aula_gateway *gateway, const aula_gateway_request *request,
                          aula_gateway_response *response) {
  if (strcmp(request->path, "/zoom/api/v1/auth/bootstrap") == 0) {
    if (strcmp(request->method, "POST") != 0)
      gateway_write_error(response, 405U, "METHOD_NOT_ALLOWED", "POST is required");
    else
      (void)handle_bootstrap(gateway, request, response);
    return 1;
  }
  return 0;
}
