#define _POSIX_C_SOURCE 200809L

#include "gateway_internal.h"
#include "../device/transport.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define AUTH_BUCKET_CAPACITY 3U
#define AUTH_GLOBAL_CAPACITY 8U
#define AUTH_REFILL_SECONDS 30U

static int client_identity_is_safe(const char *identity) {
  size_t index;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (identity == NULL || identity[0] == '\0' || strlen(identity) > 64U) return 0;
  for (index = 0U; identity[index] != '\0'; ++index)
    if (!isalnum((unsigned char)identity[index]) && identity[index] != '.' &&
        identity[index] != ':' && identity[index] != '-') return 0;
  return 1;
}

static void refill_auth_bucket(aula_gateway_auth_bucket *bucket, unsigned int capacity, uint64_t now) {
  if (now >= bucket->last_refill_at) {
    uint64_t refill = (now - bucket->last_refill_at) / AUTH_REFILL_SECONDS;
    if (refill > 0U) {
      bucket->tokens = (unsigned int)((refill >= capacity || bucket->tokens + refill >= capacity) ?
          capacity : bucket->tokens + refill);
      bucket->last_refill_at += refill * AUTH_REFILL_SECONDS;
    }
  }
}

/* Returns the bucket for `key`, a free slot, or, when the table is full, the
 * fully refilled bucket (no penalty) that was refilled longest ago. A
 * penalised bucket is never evicted, so cycling keys cannot reset a budget;
 * when every bucket is penalised NULL is returned and `retry_after` is the
 * time until the first one refills (the caller refuses the attempt). */
static aula_gateway_auth_bucket *find_auth_bucket(aula_gateway_auth_bucket *buckets,
                                                    size_t bucket_count, const char *key,
                                                    unsigned int capacity, uint64_t now,
                                                    unsigned int *retry_after) {
  aula_gateway_auth_bucket *free_slot = NULL;
  aula_gateway_auth_bucket *evictable = NULL;
  unsigned int soonest = AUTH_REFILL_SECONDS;
  size_t index;
  for (index = 0U; index < bucket_count; ++index) {
    if (!buckets[index].used) {
      if (free_slot == NULL) free_slot = &buckets[index];
    } else if (strcmp(buckets[index].key, key) == 0) {
      return &buckets[index];
    }
  }
  if (free_slot != NULL) return free_slot;
  for (index = 0U; index < bucket_count; ++index) {
    refill_auth_bucket(&buckets[index], capacity, now);
    if (buckets[index].tokens >= capacity) {
      if (evictable == NULL || buckets[index].last_refill_at < evictable->last_refill_at)
        evictable = &buckets[index];
    } else if (now >= buckets[index].last_refill_at &&
               AUTH_REFILL_SECONDS - (now - buckets[index].last_refill_at) < soonest) {
      soonest = (unsigned int)(AUTH_REFILL_SECONDS - (now - buckets[index].last_refill_at));
    }
  }
  if (evictable == NULL && retry_after != NULL) *retry_after = soonest;
  return evictable;
}

static void initialize_auth_bucket(aula_gateway_auth_bucket *bucket, const char *key,
                                   unsigned int capacity, uint64_t now) {
  if (!bucket->used || strcmp(bucket->key, key) != 0) {
    (void)memset(bucket, 0, sizeof(*bucket));
    bucket->used = 1;
    bucket->tokens = capacity;
    bucket->last_refill_at = now;
    (void)snprintf(bucket->key, sizeof(bucket->key), "%s", key);
  }
}

static int auth_bucket_take(aula_gateway_auth_bucket *buckets, size_t bucket_count,
                            const char *key, unsigned int capacity, uint64_t now,
                            unsigned int *retry_after) {
  aula_gateway_auth_bucket *bucket;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (now == 0U || key == NULL || strlen(key) >= sizeof(buckets[0].key)) return 0;
  bucket = find_auth_bucket(buckets, bucket_count, key, capacity, now, retry_after);
  if (bucket == NULL) return 0;
  initialize_auth_bucket(bucket, key, capacity, now);
  refill_auth_bucket(bucket, capacity, now);
  if (bucket->tokens == 0U) {
    if (retry_after != NULL) *retry_after = AUTH_REFILL_SECONDS - (unsigned int)(now - bucket->last_refill_at);
    return 0;
  }
  --bucket->tokens;
  return 1;
}

int gateway_auth_budget_take(aula_gateway *gateway, const char *account_key,
                             const aula_gateway_request *request, unsigned int *retry_after) {
  static const char global_key[] = "global";
  if (gateway == NULL || request == NULL || !client_identity_is_safe(request->client_identity)) return 0;
  /* Source and global budgets first: a refused source never allocates an
   * account bucket, so a few addresses cannot fill the account table with
   * penalised entries and lock every account out. */
  if (!auth_bucket_take(gateway->source_buckets, AULA_GATEWAY_AUTH_BUCKETS, request->client_identity,
                        AUTH_BUCKET_CAPACITY, request->now, retry_after) ||
      !auth_bucket_take(&gateway->global_bucket, 1U, global_key, AUTH_GLOBAL_CAPACITY, request->now,
                        retry_after) ||
      !auth_bucket_take(gateway->account_buckets, AULA_GATEWAY_AUTH_BUCKETS, account_key,
                        AUTH_BUCKET_CAPACITY, request->now, retry_after)) return 0;
  return 1;
}

void aula_gateway_init(aula_gateway *gateway, const aula_gateway_config *config) {
  if (gateway == NULL) return;
  gateway_install_secure_json_allocator();
  (void)memset(gateway, 0, sizeof(*gateway));
  gateway->directory_revision = 1U;
  if (config != NULL) gateway->config = *config;
  if (gateway->config.device_socket_path == NULL)
    gateway->config.device_socket_path = AULA_DEVICE_SOCKET;
  if (!gateway->config.development_device_provider) gateway->config.expected_device_uid = 0;
  else if (gateway->config.policy_path == NULL)
    (void)fprintf(stderr, "WARNING: gateway DEVELOPMENT device provider enabled; expected peer UID=%lu; never use in production\n",
        (unsigned long)gateway->config.expected_device_uid);
  if (gateway->config.bootstrap_code != NULL &&
      /* Flawfinder: ignore - argument NUL-terminated */
      strlen(gateway->config.bootstrap_code) < sizeof(gateway->policy_bootstrap_code)) {
    (void)snprintf(gateway->policy_bootstrap_code, sizeof(gateway->policy_bootstrap_code),
                   "%s", gateway->config.bootstrap_code);
    gateway->config.bootstrap_code = gateway->policy_bootstrap_code;
  } else if (gateway->config.bootstrap_code != NULL) {
    gateway->config.bootstrap_code = NULL;
  }
  if (gateway->config.control_timeout_milliseconds == 0U)
    gateway->config.control_timeout_milliseconds = AULA_GATEWAY_CONTROL_TIMEOUT_MILLISECONDS;
  if (gateway->config.max_sessions == 0U || gateway->config.max_sessions > AULA_GATEWAY_MAX_SESSIONS)
    gateway->config.max_sessions = AULA_GATEWAY_MAX_SESSIONS;
  if (pthread_mutex_init(&gateway->state_mutex, NULL) != 0) return;
  if (pthread_mutex_init(&gateway->read_control_mutex, NULL) != 0) {
    (void)pthread_mutex_destroy(&gateway->state_mutex);
    return;
  }
  if (pthread_cond_init(&gateway->read_lane_free, NULL) != 0) {
    (void)pthread_mutex_destroy(&gateway->read_control_mutex);
    (void)pthread_mutex_destroy(&gateway->state_mutex);
    return;
  }
  if (pthread_mutex_init(&gateway->control_mutex, NULL) != 0) {
    (void)pthread_cond_destroy(&gateway->read_lane_free);
    (void)pthread_mutex_destroy(&gateway->read_control_mutex);
    (void)pthread_mutex_destroy(&gateway->state_mutex);
    return;
  }
  gateway->synchronization_ready = 1;
}

void gateway_disable_bootstrap_code(aula_gateway *gateway) {
  if (gateway == NULL) return;
  OPENSSL_cleanse(gateway->policy_bootstrap_code, sizeof(gateway->policy_bootstrap_code));
  gateway->config.bootstrap_code = NULL;
}

static int policy_origin_port_is_valid(const char *value) {
  unsigned int port = 0U;
  size_t index;
  if (value == NULL || value[0] == '\0' ||
      /* Flawfinder: ignore - argument NUL-terminated */
      (value[0] == '0' && value[1] != '\0') || strlen(value) > 5U) return 0;
  for (index = 0U; value[index] != '\0'; ++index) {
    if (value[index] < '0' || value[index] > '9') return 0;
    port = port * 10U + (unsigned int)(value[index] - '0');
  }
  return port > 0U && port <= 65535U;
}

static int policy_origin_host_character_is_valid(unsigned char character) {
  if (character >= 'a' && character <= 'z') return 1;
  if (character >= '0' && character <= '9') return 1;
  return character == '.' || character == '-';
}

static int policy_origin_host_is_valid(const char *start, size_t length) {
  size_t index;
  if (start == NULL || length == 0U || start[0] == '.' || start[0] == '-' ||
      start[length - 1U] == '-') return 0;
  for (index = 0U; index < length; ++index) {
    unsigned char character = (unsigned char)start[index];
    if (!policy_origin_host_character_is_valid(character)) return 0;
    if (character == '.' && index + 1U < length && start[index + 1U] == '.') return 0;
  }
  return 1;
}

static int policy_origin_ipv6_is_valid(const char *authority) {
  struct in6_addr address;
  char host[INET6_ADDRSTRLEN];
  const char *host_end = strchr(authority, ']');
  size_t host_length;
  if (host_end == NULL || host_end == authority + 1U) return 0;
  host_length = (size_t)(host_end - authority - 1U);
  if (host_length >= sizeof(host)) return 0;
  /* nosemgrep */ /* Flawfinder: ignore - length bounded */
  (void)memcpy(host, authority + 1U, host_length);
  host[host_length] = '\0';
  if (inet_pton(AF_INET6, host, &address) != 1) return 0;
  if (host_end[1] == '\0') return 1;
  return host_end[1] == ':' && policy_origin_port_is_valid(host_end + 2U);
}

static int static_policy_origin_is_valid(const char *origin) {
  const char *authority;
  const char *port = NULL;
  const char *host_end;
  size_t host_length;
  if (origin == NULL || strncmp(origin, "https://", 8U) != 0) return 0;
  authority = origin + 8U;
  if (authority[0] == '\0' || strpbrk(authority, "/?#@") != NULL) return 0;
  if (authority[0] == '[') return policy_origin_ipv6_is_valid(authority);
  host_end = strchr(authority, ':');
  if (host_end != NULL) {
    if (strchr(host_end + 1U, ':') != NULL) return 0;
    port = host_end + 1U;
  } else {
    /* Flawfinder: ignore - argument NUL-terminated */
    host_end = authority + strlen(authority);
  }
  host_length = (size_t)(host_end - authority);
  return policy_origin_host_is_valid(authority, host_length) &&
      (port == NULL || policy_origin_port_is_valid(port));
}

static int load_policy_origin(aula_gateway *gateway, json_t *root) {
  json_t *value = json_object_get(root, "allowed_origin");
  const char *origin;
  if (!json_is_string(value)) return 0;
  origin = json_string_value(value);
  /* Flawfinder: ignore - argument NUL-terminated */
  if (strlen(origin) >= sizeof(gateway->policy_origin) ||
      (strcmp(origin, "device") != 0 && !static_policy_origin_is_valid(origin)))
    return 0;
  (void)snprintf(gateway->policy_origin, sizeof(gateway->policy_origin), "%s", json_string_value(value));
  return 1;
}

static int load_policy_path(json_t *root, const char *key, char *destination, size_t capacity) {
  json_t *value = json_object_get(root, key);
  /* Flawfinder: ignore - argument NUL-terminated */
  if (!json_is_string(value) || strlen(json_string_value(value)) >= capacity ||
      !gateway_safe_absolute_path(json_string_value(value))) return 0;
  (void)snprintf(destination, capacity, "%s", json_string_value(value));
  return 1;
}

static int load_policy_uid(aula_gateway *gateway, json_t *root) {
  json_t *value = json_object_get(root, "expected_sipd_uid");
  if (!json_is_integer(value) || json_integer_value(value) < 0 ||
      (uint64_t)json_integer_value(value) > UINT32_MAX) return 0;
  gateway->policy_sipd_uid = (uint32_t)json_integer_value(value);
  return 1;
}

static int load_policy_device(aula_gateway *gateway, json_t *root, size_t *present) {
  json_t *path = json_object_get(root, "device_socket_path");
  json_t *uid = json_object_get(root, "expected_device_uid");
  json_t *development = json_object_get(root, "development_device_provider");
  *present = (path != NULL) + (uid != NULL) + (development != NULL);
  if (development != NULL && !json_is_boolean(development)) return 0;
  if (uid != NULL && (!json_is_integer(uid) || json_integer_value(uid) < 0 ||
      (uint64_t)json_integer_value(uid) > UINT32_MAX)) return 0;
  if (uid != NULL && json_integer_value(uid) != 0 && !json_is_true(development)) return 0;
  if (path != NULL && (!json_is_string(path) ||
      /* Flawfinder: ignore - argument NUL-terminated */
      json_string_length(path) != strlen(json_string_value(path)))) return 0;
  if (path != NULL && !load_policy_path(root, "device_socket_path", gateway->policy_device_socket,
      sizeof(gateway->policy_device_socket))) return 0;
  if (path == NULL) (void)snprintf(gateway->policy_device_socket,
      sizeof(gateway->policy_device_socket), "%s", AULA_DEVICE_SOCKET);
  gateway->config.device_socket_path = gateway->policy_device_socket;
  gateway->config.expected_device_uid = uid == NULL ? 0U : (uint32_t)json_integer_value(uid);
  gateway->config.development_device_provider = json_is_true(development);
  return 1;
}

static int load_policy_control_timeout(aula_gateway *gateway, json_t *root, int *present) {
  json_t *value = json_object_get(root, "control_timeout_milliseconds");
  *present = value != NULL;
  if (value == NULL) return 1;
  if (!json_is_integer(value) || json_integer_value(value) <= 0 ||
      (uint64_t)json_integer_value(value) > AULA_GATEWAY_CONTROL_TIMEOUT_MILLISECONDS)
    return 0;
  gateway->config.control_timeout_milliseconds = (unsigned int)json_integer_value(value);
  return 1;
}

static int load_policy_bootstrap(aula_gateway *gateway, json_t *root, int *present) {
  json_t *value = json_object_get(root, "bootstrap_code");
  *present = value != NULL;
  if (value == NULL) return 1;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (!json_is_string(value) || strlen(json_string_value(value)) < 16U ||
      /* Flawfinder: ignore - argument NUL-terminated */
      strlen(json_string_value(value)) >= sizeof(gateway->policy_bootstrap_code)) return 0;
  (void)snprintf(gateway->policy_bootstrap_code, sizeof(gateway->policy_bootstrap_code),
                 "%s", json_string_value(value));
  return 1;
}

static int preview_ipv4_is_private(const char *value) {
  struct in_addr address;
  uint32_t host;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (value == NULL || strlen(value) >= 16U || inet_pton(AF_INET, value, &address) != 1)
    return 0;
  host = ntohl(address.s_addr);
  return (host >> 24U) == 127U || (host >> 24U) == 10U ||
      (host >> 20U) == UINT32_C(0x0ac1) || (host >> 16U) == UINT32_C(0xc0a8);
}

static int load_policy_preview(aula_gateway *gateway, json_t *root) {
  json_t *enabled = json_object_get(root, "preview_enabled");
  json_t *ipv4 = json_object_get(root, "preview_rtsp_ipv4");
  json_t *port = json_object_get(root, "preview_rtsp_port");
  if (!json_is_boolean(enabled) || !json_is_string(ipv4) ||
      !preview_ipv4_is_private(json_string_value(ipv4)) || !json_is_integer(port) ||
      json_integer_value(port) < 1 || json_integer_value(port) > 65535)
    return 0;
  (void)snprintf(gateway->policy_preview_rtsp_ipv4, sizeof(gateway->policy_preview_rtsp_ipv4),
                 "%s", json_string_value(ipv4));
  gateway->config.preview_enabled = json_is_true(enabled);
  gateway->config.preview_rtsp_ipv4 = gateway->policy_preview_rtsp_ipv4;
  gateway->config.preview_rtsp_port = (uint16_t)json_integer_value(port);
  return 1;
}

static int load_policy_fields(aula_gateway *gateway, json_t *root,
                              int *bootstrap_present, int *timeout_present) {
  size_t device_present = 0;
  return load_policy_origin(gateway, root) &&
      load_policy_path(root, "control_socket_path", gateway->policy_control_socket,
                       sizeof(gateway->policy_control_socket)) &&
      load_policy_path(root, "account_store_path", gateway->policy_account_store,
                       sizeof(gateway->policy_account_store)) &&
      load_policy_uid(gateway, root) &&
      load_policy_device(gateway, root, &device_present) &&
      load_policy_preview(gateway, root) &&
      load_policy_control_timeout(gateway, root, timeout_present) &&
      load_policy_bootstrap(gateway, root, bootstrap_present) &&
      json_object_size(root) == 7U + device_present + (*bootstrap_present ? 1U : 0U) + (*timeout_present ? 1U : 0U);
}

int aula_gateway_load_policy(aula_gateway *gateway) {
  json_error_t error;
  json_t *root;
  int descriptor;
  int bootstrap_present;
  int timeout_present;
  if (gateway == NULL || gateway->config.policy_path == NULL) return 1;
  if (gateway_open_verified_regular(gateway->config.policy_path, 0, &descriptor) != 1) {
    (void)fputs("gateway policy: verified open failed\n", stderr);
    return 0;
  }
  root = json_loadfd(descriptor, JSON_REJECT_DUPLICATES, &error);
  (void)close(descriptor);
  if (root == NULL || !json_is_object(root)) {
    (void)fputs("gateway policy: strict JSON parse failed\n", stderr);
    if (root != NULL) json_decref(root);
    return 0;
  }
  if (!load_policy_fields(gateway, root, &bootstrap_present, &timeout_present)) {
    (void)fputs("gateway policy: schema validation failed\n", stderr);
    json_decref(root);
    return 0;
  }
  json_decref(root);
  if (gateway->config.development_device_provider)
    (void)fprintf(stderr, "WARNING: gateway DEVELOPMENT device provider enabled; expected peer UID=%lu; never use in production\n",
        (unsigned long)gateway->config.expected_device_uid);
  if (!bootstrap_present) gateway_disable_bootstrap_code(gateway);
  gateway->config.allowed_origin = gateway->policy_origin;
  gateway->config.control_socket_path = gateway->policy_control_socket;
  gateway->config.account_store_path = gateway->policy_account_store;
  gateway->config.expected_sipd_uid = gateway->policy_sipd_uid;
  gateway->config.bootstrap_code =
      gateway->policy_bootstrap_code[0] != '\0' ? gateway->policy_bootstrap_code : NULL;
  return 1;
}

int aula_gateway_set_account(aula_gateway *gateway, const char *username, const char *password,
                              aula_gateway_role role, const uint8_t salt[AULA_GATEWAY_SALT_BYTES]) {
  aula_gateway_account account = {0};
  int result = 0;
  if (gateway == NULL || !gateway_is_safe_username(username) || salt == NULL ||
      role < AULA_GATEWAY_ROLE_VIEWER || role > AULA_GATEWAY_ROLE_ADMIN) return 0;
  if (!gateway_password_hash(password, salt, account.password_hash)) goto cleanup;
  account.configured = 1;
  account.role = role;
  /* nosemgrep */ /* Flawfinder: ignore - length bounded */
  (void)memcpy(account.salt, salt, AULA_GATEWAY_SALT_BYTES);
  (void)snprintf(account.username, sizeof(account.username), "%s", username);
  (void)memset(gateway->accounts, 0, sizeof(gateway->accounts));
  gateway->accounts[0] = account;
  gateway->account_revision = 1U;
  result = 1;
cleanup:
  OPENSSL_cleanse(&account, sizeof(account));
  return result;
}

const aula_gateway_account *aula_gateway_find_account(const aula_gateway *gateway, const char *username) {
  size_t index;
  if (gateway == NULL || !gateway_is_safe_username(username)) return NULL;
  for (index = 0U; index < AULA_GATEWAY_MAX_ACCOUNTS; ++index)
    if (gateway->accounts[index].configured && strcmp(gateway->accounts[index].username, username) == 0)
      return &gateway->accounts[index];
  return NULL;
}

static aula_gateway_account *find_account_mutable(aula_gateway *gateway, const char *username) {
  return (aula_gateway_account *)aula_gateway_find_account(gateway, username);
}

unsigned int aula_gateway_account_count(const aula_gateway *gateway) {
  unsigned int count = 0U;
  size_t index;
  if (gateway == NULL) return 0U;
  for (index = 0U; index < AULA_GATEWAY_MAX_ACCOUNTS; ++index)
    if (gateway->accounts[index].configured) ++count;
  return count;
}

unsigned int aula_gateway_admin_count(const aula_gateway *gateway) {
  unsigned int count = 0U;
  size_t index;
  if (gateway == NULL) return 0U;
  for (index = 0U; index < AULA_GATEWAY_MAX_ACCOUNTS; ++index)
    if (gateway->accounts[index].configured && gateway->accounts[index].role == AULA_GATEWAY_ROLE_ADMIN)
      ++count;
  return count;
}

int gateway_install_account(aula_gateway *gateway, const char *username, aula_gateway_role role,
                            const uint8_t salt[AULA_GATEWAY_SALT_BYTES],
                            const uint8_t hash[AULA_GATEWAY_HASH_BYTES]) {
  aula_gateway_account *account;
  aula_gateway_account replacement = {0};
  if (gateway == NULL || !gateway_is_safe_username(username) ||
      role < AULA_GATEWAY_ROLE_VIEWER || role > AULA_GATEWAY_ROLE_ADMIN) return 0;
  account = find_account_mutable(gateway, username);
  if (account == NULL) {
    for (size_t index = 0U; index < AULA_GATEWAY_MAX_ACCOUNTS; ++index)
      if (!gateway->accounts[index].configured) { account = &gateway->accounts[index]; break; }
  }
  if (account == NULL) return 0;
  replacement.configured = 1;
  replacement.role = role;
  /* nosemgrep */ /* Flawfinder: ignore - length bounded */
  (void)memcpy(replacement.salt, salt, AULA_GATEWAY_SALT_BYTES);
  /* nosemgrep */ /* Flawfinder: ignore - length bounded */
  (void)memcpy(replacement.password_hash, hash, AULA_GATEWAY_HASH_BYTES);
  (void)snprintf(replacement.username, sizeof(replacement.username), "%s", username);
  *account = replacement;
  OPENSSL_cleanse(&replacement, sizeof(replacement));
  return 1;
}

int aula_gateway_upsert_account(aula_gateway *gateway, const char *username,
                                 const char *password, aula_gateway_role role) {
  uint8_t salt[AULA_GATEWAY_SALT_BYTES] = {0};
  uint8_t hash[AULA_GATEWAY_HASH_BYTES] = {0};
  int result = RAND_bytes(salt, sizeof(salt)) == 1 && gateway_password_hash(password, salt, hash) &&
      gateway_install_account(gateway, username, role, salt, hash);
  OPENSSL_cleanse(salt, sizeof(salt));
  OPENSSL_cleanse(hash, sizeof(hash));
  return result;
}

int aula_gateway_delete_account(aula_gateway *gateway, const char *username) {
  aula_gateway_account *account = find_account_mutable(gateway, username);
  if (account == NULL) return 0;
  OPENSSL_cleanse(account, sizeof(*account));
  return 1;
}

void aula_gateway_revoke_account_sessions(aula_gateway *gateway, const char *username) {
  size_t index;
  if (gateway == NULL || username == NULL) return;
  for (index = 0U; index < gateway->config.max_sessions; ++index)
    if (gateway->sessions[index].used && strcmp(gateway->sessions[index].username, username) == 0)
      OPENSSL_cleanse(&gateway->sessions[index], sizeof(gateway->sessions[index]));
}

int gateway_safe_reference_id(const char *value) {
  size_t index;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (value == NULL || value[0] == '\0' || strlen(value) > 32U) return 0;
  for (index = 0U; value[index] != '\0'; ++index)
    if (!isalnum((unsigned char)value[index]) && value[index] != '_' && value[index] != '-') return 0;
  return 1;
}

static int reference_name_character_is_safe(unsigned char character) {
  return character >= 0x20U && character <= 0x7eU && character != '/' &&
      character != '@' && character != '%' && character != '\\';
}

/* Characters between the letters that show nothing, a blank or only change the
 * direction or the look of others. The web console has the same list. */
static int reference_name_point_is_invisible(unsigned int point) {
  static const struct {
    unsigned short first, last;
  } ranges[] = {{0x034fU, 0x034fU}, {0x0600U, 0x0605U}, {0x061cU, 0x061cU}, {0x06ddU, 0x06ddU},
                {0x070fU, 0x070fU}, {0x0890U, 0x0891U}, {0x08e2U, 0x08e2U}, {0x115fU, 0x1160U},
                {0x1680U, 0x1680U}, {0x17b4U, 0x17b5U}, {0x180bU, 0x180fU}, {0x3000U, 0x3000U},
                {0x3164U, 0x3164U}};
  size_t index;
  for (index = 0U; index < sizeof(ranges) / sizeof(ranges[0]); ++index)
    if (point >= ranges[index].first && point <= ranges[index].last) return 1;
  return 0;
}

/* The length of the character at `value`, or 0 if it may not be used. Beyond
 * ASCII these are the letters from U+00C0 to U+1FFF and U+2C00 to U+D7FF. */
static size_t reference_name_character_length(const char *value) {
  const unsigned char *byte = (const unsigned char *)value;
  unsigned int point;
  if (byte[0] < 0x80U) return reference_name_character_is_safe(byte[0]) ? 1U : 0U;
  if ((byte[1] & 0xc0U) != 0x80U) return 0U;
  if (byte[0] >= 0xc3U && byte[0] <= 0xdfU)
    return reference_name_point_is_invisible(((byte[0] & 0x1fU) << 6U) | (byte[1] & 0x3fU)) ? 0U : 2U;
  if ((byte[0] & 0xf0U) != 0xe0U || (byte[2] & 0xc0U) != 0x80U) return 0U;
  point = ((byte[0] & 0x0fU) << 12U) | ((byte[1] & 0x3fU) << 6U) | (byte[2] & 0x3fU);
  if (reference_name_point_is_invisible(point)) return 0U;
  return (point >= 0x800U && point <= 0x1fffU) || (point >= 0x2c00U && point <= 0xd7ffU) ? 3U : 0U;
}

static int reference_name_has_sip_scheme(const char *value, size_t index, size_t length) {
  return index + 3U < length && tolower((unsigned char)value[index]) == 's' &&
      tolower((unsigned char)value[index + 1U]) == 'i' &&
      tolower((unsigned char)value[index + 2U]) == 'p' && value[index + 3U] == ':';
}

int gateway_safe_reference_name(const char *value) {
  size_t index;
  size_t length;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (value == NULL || value[0] == '\0' || strlen(value) > 64U) return 0;
  /* Flawfinder: ignore - argument NUL-terminated */
  length = strlen(value);
  for (index = 0U; index < length;) {
    size_t step = reference_name_character_length(value + index);
    if (step == 0U || reference_name_has_sip_scheme(value, index, length)) return 0;
    index += step;
  }
  return 1;
}

int gateway_safe_reference_meeting_id(const char *value) {
  size_t index;
  /* Flawfinder: ignore - argument NUL-terminated */
  if (value == NULL || strlen(value) < 9U || strlen(value) > 11U) return 0;
  for (index = 0U; value[index] != '\0'; ++index)
    if (!isdigit((unsigned char)value[index])) return 0;
  return 1;
}

int gateway_safe_reference_profile(const char *value) {
  return value != NULL && (strcmp(value, "zoom_direct") == 0 ||
      strcmp(value, "zoom_proxy") == 0 || strcmp(value, "private_lab") == 0);
}

int gateway_safe_reference_layout(const char *value) {
  return value != NULL && (strcmp(value, "gallery") == 0 ||
      strcmp(value, "full_screen") == 0 || strcmp(value, "dual_video") == 0);
}
