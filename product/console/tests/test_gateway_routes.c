/* Route behaviour with a stubbed daemon: bootstrap, the directory, the preview
 * lease, request schemas, daemon refusals and the shaped status. Sessions are
 * opened directly, so only bootstrap spends PBKDF2 work. */
#define _POSIX_C_SOURCE 200809L

#include "gateway_internal.h"
#include "gateway_test.h"

#include <stdint.h>

#define TEST_ORIGIN "https://aula.test"
#define KEY_ONE "routes-test-key-0001"
#define KEY_TWO "routes-test-key-0002"

typedef struct fake_control {
  int calls;
  int result;
  const char *reply;
} fake_control;

static int fake_control_fn(void *context, uint8_t opcode, uint32_t request_id,
                           const char *payload, char *response,
                           size_t response_capacity) {
  fake_control *fake = context;
  int length;
  (void)opcode;
  (void)request_id;
  (void)payload;
  ++fake->calls;
  length = snprintf(response, response_capacity, "%s", fake->reply);
  if (length < 0 || (size_t)length >= response_capacity) return 0;
  return fake->result;
}

static aula_gateway gateway;
static aula_gateway_response response;
static fake_control fake;
static char cookie[128];
static char csrf[65];

static void reset(void) {
  aula_gateway_config config;
  aula_gateway_account *admin = &gateway.accounts[0];
  char set_cookie[256] = {0};
  (void)memset(&config, 0, sizeof(config));
  config.allowed_origin = TEST_ORIGIN;
  config.log_line = gateway_test_discard_log;
  aula_gateway_init(&gateway, &config);
  (void)memset(&fake, 0, sizeof(fake));
  fake.result = 1;
  fake.reply = "{\"ok\":true}";
  admin->configured = 1;
  admin->role = AULA_GATEWAY_ROLE_ADMIN;
  (void)snprintf(admin->username, sizeof(admin->username), "admin");
  gateway.account_revision = 1U;
  GATEWAY_CHECK(gateway_new_session(&gateway, "admin", AULA_GATEWAY_ROLE_ADMIN,
                                    1000U, set_cookie, csrf) != NULL);
  (void)snprintf(cookie, sizeof(cookie), "%.*s", (int)strcspn(set_cookie, ";"),
                 set_cookie);
}

static aula_gateway_request request_for(const char *method, const char *path,
                                        const char *body, const char *key) {
  aula_gateway_request request;
  (void)memset(&request, 0, sizeof(request));
  request.method = method;
  request.path = path;
  request.origin = TEST_ORIGIN;
  request.client_identity = "192.0.2.10";
  request.server_address = "192.0.2.5";
  request.server_port = "443";
  request.cookie = cookie;
  request.csrf_token = csrf;
  request.idempotency_key = key;
  request.body = body;
  request.now = 1001U;
  return request;
}

static unsigned int call(const char *method, const char *path, const char *body,
                         const char *key) {
  aula_gateway_request request = request_for(method, path, body, key);
  GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, fake_control_fn, &fake,
                                    &response));
  return response.status;
}

static int answered(const char *needle) {
  return strstr(response.body, needle) != NULL;
}

static void test_bootstrap(void) {
  aula_gateway_config config;
  aula_gateway_request request;
  (void)memset(&config, 0, sizeof(config));
  config.allowed_origin = TEST_ORIGIN;
  config.log_line = gateway_test_discard_log;
  config.bootstrap_code = "0123456789abcdef";
  aula_gateway_init(&gateway, &config);
  request = request_for("POST", "/zoom/api/v1/auth/bootstrap",
      "{\"username\":\"admin\",\"password\":\"short\",\"bootstrap_code\":\"0123456789abcdef\"}",
      NULL);
  GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, NULL, NULL, &response));
  GATEWAY_CHECK(response.status == 400U && answered("SCHEMA_INVALID"));
  GATEWAY_CHECK(!gateway.global_bucket.used);
  request.body = "{\"username\":\"admin\",\"password\":\"long enough password\","
                 "\"bootstrap_code\":\"0123456789abcdeX\"}";
  GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, NULL, NULL, &response));
  GATEWAY_CHECK(response.status == 403U && answered("BOOTSTRAP_INVALID"));
  GATEWAY_CHECK(aula_gateway_account_count(&gateway) == 0U);
  /* Without a store path the account cannot be saved, so nothing changes. */
  request.body = "{\"username\":\"admin\",\"password\":\"long enough password\","
                 "\"bootstrap_code\":\"0123456789abcdef\"}";
  GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, NULL, NULL, &response));
  GATEWAY_CHECK(response.status == 500U && answered("PERSISTENCE_FAILED"));
  GATEWAY_CHECK(aula_gateway_account_count(&gateway) == 0U);
  GATEWAY_CHECK(!gateway.bootstrap_disabled);
}

static void test_directory_changes(void) {
  static const char entry[] =
      "{\"id\":\"room-1\",\"name\":\"Room one\",\"meeting_id\":\"123456789\","
      "\"profile\":\"zoom_direct\",\"default_layout\":\"gallery\",\"revision\":1}";
  reset();
  GATEWAY_CHECK(call("POST", "/zoom/api/v1/directory", entry, KEY_ONE) == 201U);
  GATEWAY_CHECK(call("POST", "/zoom/api/v1/directory", entry, KEY_TWO) == 409U &&
                answered("REVISION_CONFLICT"));
  GATEWAY_CHECK(call("GET", "/zoom/api/v1/directory", "", NULL) == 200U &&
                answered("Room one"));
  GATEWAY_CHECK(call("DELETE", "/zoom/api/v1/directory",
                     "{\"id\":\"room-1\",\"revision\":2}",
                     "routes-test-key-0003") == 200U);
  GATEWAY_CHECK(call("GET", "/zoom/api/v1/directory", "", NULL) == 200U &&
                !answered("Room one"));
  GATEWAY_CHECK(fake.calls == 0);
}

static void test_directory_names(void) {
  static const struct {
    const char *name;
    int allowed;
  } names[] = {{"H\xc3\xb6rsaal \xc3\x9c""1", 1}, {"\xc5\x81\xc3\xb3""d\xc5\xba", 1},
               {"\xe4\xbc\x9a\xe8\xad\xb0", 1}, {"\xc2\x85next line", 0},
               {"\xe2\x80\xaereversed", 0}, {"\xe2\x80\x8bhidden", 0},
               {"mark\xd8\x9c", 0}, {"\xe3\x85\xa4", 0}, {"a\xe3\x80\x80""b", 0},
               {"\xf0\x9f\x98\x80", 0}, {"s\xc3\xb6/s", 0}, {"\xc3\xb6sip:x", 0}};
  size_t index;
  for (index = 0U; index < sizeof(names) / sizeof(names[0]); ++index) {
    char body[256];
    reset();
    (void)snprintf(body, sizeof(body),
                   "{\"id\":\"room-1\",\"name\":\"%s\",\"meeting_id\":\"123456789\","
                   "\"profile\":\"zoom_direct\",\"default_layout\":\"gallery\",\"revision\":1}",
                   names[index].name);
    GATEWAY_CHECK(call("POST", "/zoom/api/v1/directory", body, KEY_ONE) ==
                  (names[index].allowed ? 201U : 400U));
    if (names[index].allowed)
      GATEWAY_CHECK(call("GET", "/zoom/api/v1/directory", "", NULL) == 200U &&
                    answered(names[index].name));
  }
}

static void test_preview_lease(void) {
  aula_gateway_preview_lease lease;
  aula_gateway_request request;
  reset();
  request = request_for("GET", "/zoom/api/v1/media/preview.flv", "", NULL);
  GATEWAY_CHECK(!aula_gateway_preview_authorize(&gateway, &request, &lease, &response));
  GATEWAY_CHECK(response.status == 503U && answered("PREVIEW_UNAVAILABLE"));
  gateway.config.preview_enabled = 1;
  request.csrf_token = NULL;
  GATEWAY_CHECK(!aula_gateway_preview_authorize(&gateway, &request, &lease, &response));
  GATEWAY_CHECK(response.status == 403U && answered("CSRF_INVALID"));
  request.csrf_token = csrf;
  GATEWAY_CHECK(aula_gateway_preview_authorize(&gateway, &request, &lease, &response));
  GATEWAY_CHECK(lease.expires_at == 1001U + AULA_GATEWAY_PREVIEW_MAX_SECONDS);
  GATEWAY_CHECK(aula_gateway_preview_lease_valid(&gateway, &lease, lease.expires_at - 1U));
  GATEWAY_CHECK(!aula_gateway_preview_lease_valid(&gateway, &lease, lease.expires_at + 1U));
  aula_gateway_revoke_account_sessions(&gateway, "admin");
  GATEWAY_CHECK(!aula_gateway_preview_lease_valid(&gateway, &lease, 1002U));
}

static void record(const char *id, unsigned int revision, const char *state) {
  char body[200];
  (void)snprintf(body, sizeof(body),
      "{\"revision\":%u,\"events\":[{\"id\":\"call-state-%s\","
      "\"type\":\"call_state\",\"message\":\"%s\"}]}", revision, id, state);
  GATEWAY_CHECK(gateway_record_events(&gateway, body));
}

static void test_events_of_a_restarted_daemon_replace_the_history(void) {
  reset();
  record("1", 1U, "idle");
  record("2", 2U, "resolving");
  record("3", 3U, "inviting");
  record("3", 3U, "inviting");
  GATEWAY_CHECK(gateway.events[2].used && !gateway.events[3].used);
  record("1", 1U, "idle");
  GATEWAY_CHECK(gateway.events[0].used && !gateway.events[1].used);
  GATEWAY_CHECK(strcmp(gateway.events[0].id, "call-state-1") == 0);
}

static void test_credentials_the_daemon_cannot_read_are_refused(void) {
  static const char *const refused[] = {
      "{\"username\":\"room\",\"password\":\"abcdefghijkl\\\"1\"}",
      "{\"username\":\"room\",\"password\":\"abcdefghijkl\\\\1\"}",
      "{\"username\":\"room\",\"password\":\"abcdefghijkl\\u0041\"}",
      "{\"username\":\"room\",\"password\":\"abcdefghijkl\xc3\xbc\"}",
      "{\"username\":\"room\",\"password\":\"abcdefghijk\"}",
      "{\"username\":\"room\",\"password\":123456789012}",
      "{\"username\":\"\",\"password\":\"abcdefghijkl\"}",
      "{\"username\":\"r\\u0009\",\"password\":\"abcdefghijkl\"}"};
  char long_body[400];
  char long_text[258] = {0};
  size_t index;
  reset();
  for (index = 0U; index < sizeof(refused) / sizeof(refused[0]); ++index) {
    GATEWAY_CHECK(call("POST", "/zoom/api/v1/settings/credentials",
                       refused[index], KEY_ONE) == 400U);
    GATEWAY_CHECK(answered("SCHEMA_INVALID") && answered("12 to 256"));
    GATEWAY_CHECK(!answered("abcdefgh"));
  }
  (void)memset(long_text, 'a', 257U);
  (void)snprintf(long_body, sizeof(long_body),
                 "{\"username\":\"room\",\"password\":\"%s\"}", long_text);
  GATEWAY_CHECK(call("POST", "/zoom/api/v1/settings/credentials", long_body,
                     KEY_ONE) == 400U);
  GATEWAY_CHECK(fake.calls == 0);
  GATEWAY_CHECK(call("POST", "/zoom/api/v1/settings/credentials",
                     "{\"username\":\"room 1\",\"password\":\"abc def'{}!~\"}",
                     KEY_ONE) == 200U);
  GATEWAY_CHECK(fake.calls == 1);
}

static void test_daemon_refusals(void) {
  static const struct {
    const char *code;
    unsigned int status;
    const char *answer;
  } cases[] = {
      {"COMMAND_FAILED", 409U, "COMMAND_REJECTED"},
      {"PERMISSION_DENIED", 403U, "COMMAND_FORBIDDEN"},
      {"INVALID_REQUEST", 502U, "BACKEND_PROTOCOL"}};
  char reply[100];
  size_t index;
  reset();
  fake.result = 2;
  for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
    int calls = fake.calls;
    (void)snprintf(reply, sizeof(reply),
                   "{\"ok\":false,\"error\":{\"code\":\"%s\"}}", cases[index].code);
    fake.reply = reply;
    GATEWAY_CHECK(call("DELETE", "/zoom/api/v1/calls/active", "", KEY_ONE) ==
                  cases[index].status);
    GATEWAY_CHECK(answered(cases[index].answer));
    /* A refusal is not retained: the retry reaches the daemon again. */
    GATEWAY_CHECK(call("DELETE", "/zoom/api/v1/calls/active", "", KEY_ONE) ==
                  cases[index].status);
    GATEWAY_CHECK(fake.calls == calls + 2);
  }
}

static void test_status_with_the_longest_counters(void) {
  static const char template[] =
      "{\"call_state\":\"terminal_failure\",\"media_state\":\"none\",\"revision\":1,"
      "\"rx_rendering\":false,\"reconnect_attempts\":0,"
      "\"video_transmit_enabled\":false,\"audio_muted\":false,"
      "\"renderer\":{\"healthy\":false,"
      "\"audio\":{\"rendering\":false,\"fresh\":false,\"last_success_ns\":%s},"
      "\"video\":{\"rendering\":false,\"fresh\":false,\"last_success_ns\":%s}},"
      "\"aec\":{\"delay_state\":\"inactive\",\"available\":false,\"active\":false,"
      "\"processed_frames\":%s,\"reference_underflows\":%s,\"resets\":%s},"
      "\"sip\":{\"profile\":\"private_lab\",\"transport\":\"udp\","
      "\"registration\":\"registering\",\"status_code\":699,\"expires_seconds\":4294967295},"
      "\"video\":{\"payload_type\":127,\"direction\":\"sendrecv\",\"security\":\"srtp\","
      "\"h264_profile_level_id\":\"42e01f\",\"frames\":%s,\"packets\":%s,\"lost\":%s,"
      "\"jitter_ns\":%s},"
      "\"audio\":{\"payload_type\":127,\"direction\":\"sendrecv\",\"security\":\"srtp\","
      "\"frames\":%s,\"packets\":%s,\"lost\":%s,\"jitter_ns\":%s},\"last_error\":0}";
  static const char *const paths[] = {
      "/zoom/api/v1/status", "/zoom/api/v1/media", "/zoom/api/v1/diagnostics"};
  static const char *const max = "9223372036854775807";
  static char status[2048];
  int length;
  size_t index;
  reset();
  length = snprintf(status, sizeof(status), template, max, max, max, max, max,
                    max, max, max, max, max, max, max, max);
  GATEWAY_CHECK(length > 1024 && (size_t)length < sizeof(status));
  fake.reply = status;
  for (index = 0U; index < sizeof(paths) / sizeof(paths[0]); ++index)
    GATEWAY_CHECK(call("GET", paths[index], "", NULL) == 200U);
}

static void test_device_origin_on_the_default_port(void) {
  aula_gateway_request request;
  reset();
  gateway.config.allowed_origin = "device";
  request = request_for("POST", "/x", "", NULL);
  request.origin = "https://192.0.2.5";
  GATEWAY_CHECK(gateway_request_origin_is_allowed(&gateway, &request));
  request.origin = "https://192.0.2.5:443";
  GATEWAY_CHECK(!gateway_request_origin_is_allowed(&gateway, &request));
  request.server_port = "8443";
  request.origin = "https://192.0.2.5:8443";
  GATEWAY_CHECK(gateway_request_origin_is_allowed(&gateway, &request));
  request.server_address = "127.0.0.1";
  request.server_port = "443";
  request.origin = "https://localhost";
  GATEWAY_CHECK(gateway_request_origin_is_allowed(&gateway, &request));
}

int main(void) {
  test_bootstrap();
  test_directory_changes();
  test_directory_names();
  test_preview_lease();
  test_events_of_a_restarted_daemon_replace_the_history();
  test_credentials_the_daemon_cannot_read_are_refused();
  test_daemon_refusals();
  test_status_with_the_longest_counters();
  test_device_origin_on_the_default_port();
  return gateway_test_result("test_gateway_routes");
}
