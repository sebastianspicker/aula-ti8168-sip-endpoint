/* aula_gateway_handle() from several threads at once, as the FastCGI workers
 * call it. Worth running with -fsanitize=thread. */
#define _POSIX_C_SOURCE 200809L

#include "gateway_internal.h"
#include "gateway_test.h"

#include <time.h>

#define TEST_ORIGIN "https://aula.test"
#define THREADS 4U
#define ROUNDS 50U
#define TIMEOUT_MILLISECONDS 300U

static aula_gateway gateway;
static char cookie[128];
static char csrf[65];

static void sleep_milliseconds(long milliseconds) {
  struct timespec wait = {milliseconds / 1000, (milliseconds % 1000) * 1000000L};
  (void)nanosleep(&wait, NULL);
}

static int snapshot_control(void *context, uint8_t opcode, uint32_t request_id,
                            const char *payload, char *response,
                            size_t response_capacity) {
  (void)context;
  (void)request_id;
  (void)payload;
  (void)snprintf(response, response_capacity, "%s",
      opcode == AULA_CONTROL_OPCODE_SUBSCRIBE ?
      "{\"revision\":1,\"events\":[{\"id\":\"call-state-1\","
      "\"type\":\"call_state\",\"message\":\"idle\"}]}" : "{\"ok\":true}");
  return 1;
}

/* A daemon that does not answer within the control timeout. */
static int hanging_control(void *context, uint8_t opcode, uint32_t request_id,
                           const char *payload, char *response,
                           size_t response_capacity) {
  (void)context;
  (void)opcode;
  (void)request_id;
  (void)payload;
  (void)response;
  (void)response_capacity;
  sleep_milliseconds(TIMEOUT_MILLISECONDS);
  return 0;
}

static aula_gateway_request request_for(const char *method, const char *path) {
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
  request.body = "";
  request.now = 1001U;
  return request;
}

static void *mixed_requests(void *context) {
  const size_t thread = (size_t)(uintptr_t)context;
  unsigned int round;
  for (round = 0U; round < ROUNDS; ++round) {
    static const char *const reads[] = {
        "/zoom/api/v1/events", "/zoom/api/v1/directory", "/zoom/api/v1/auth/session"};
    aula_gateway_response response;
    aula_gateway_request request = request_for("GET", reads[(thread + round) % 3U]);
    char key[40];
    GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, snapshot_control, NULL, &response));
    GATEWAY_CHECK(response.status == 200U);
    request = request_for("DELETE", "/zoom/api/v1/calls/active");
    (void)snprintf(key, sizeof(key), "threads-key-%04zu-%04u", thread, round);
    request.idempotency_key = key;
    GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, snapshot_control, NULL, &response));
    GATEWAY_CHECK(response.status == 200U);
  }
  return NULL;
}

static void *read_from_a_hanging_daemon(void *context) {
  uint64_t *elapsed = context;
  uint64_t started = 0U;
  uint64_t finished = 0U;
  aula_gateway_response response;
  aula_gateway_request request = request_for("GET", "/zoom/api/v1/status");
  GATEWAY_CHECK(gateway_monotonic_milliseconds(&started));
  GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, hanging_control, NULL, &response));
  GATEWAY_CHECK(response.status == 503U);
  GATEWAY_CHECK(gateway_monotonic_milliseconds(&finished));
  *elapsed = finished - started;
  return NULL;
}

int main(void) {
  aula_gateway_config config;
  char set_cookie[256] = {0};
  pthread_t threads[THREADS];
  uint64_t elapsed[THREADS] = {0};
  size_t index;
  (void)memset(&config, 0, sizeof(config));
  config.allowed_origin = TEST_ORIGIN;
  config.log_line = gateway_test_discard_log;
  config.control_timeout_milliseconds = TIMEOUT_MILLISECONDS;
  aula_gateway_init(&gateway, &config);
  gateway.accounts[0].configured = 1;
  gateway.accounts[0].role = AULA_GATEWAY_ROLE_ADMIN;
  (void)snprintf(gateway.accounts[0].username, sizeof(gateway.accounts[0].username), "admin");
  gateway.account_revision = 1U;
  GATEWAY_CHECK(gateway_new_session(&gateway, "admin", AULA_GATEWAY_ROLE_ADMIN, 1000U,
                                    set_cookie, csrf) != NULL);
  (void)snprintf(cookie, sizeof(cookie), "%.*s", (int)strcspn(set_cookie, ";"), set_cookie);
  for (index = 0U; index < THREADS; ++index)
    GATEWAY_CHECK(pthread_create(&threads[index], NULL, mixed_requests,
                                 (void *)(uintptr_t)index) == 0);
  for (index = 0U; index < THREADS; ++index)
    GATEWAY_CHECK(pthread_join(threads[index], NULL) == 0);
  /* A device companion that hangs does not make the daemon look down. */
  {
    aula_gateway_response response;
    aula_gateway_request request = request_for("GET", "/zoom/api/v1/events");
    gateway.read_lane_busy[1] = 1;
    GATEWAY_CHECK(aula_gateway_handle(&gateway, &request, snapshot_control, NULL, &response));
    GATEWAY_CHECK(response.status == 200U);
    gateway.read_lane_busy[1] = 0;
  }
  /* Queued reads give up after one timeout instead of taking turns. */
  for (index = 0U; index < THREADS; ++index)
    GATEWAY_CHECK(pthread_create(&threads[index], NULL, read_from_a_hanging_daemon,
                                 &elapsed[index]) == 0);
  for (index = 0U; index < THREADS; ++index) {
    GATEWAY_CHECK(pthread_join(threads[index], NULL) == 0);
    GATEWAY_CHECK(elapsed[index] < 3U * TIMEOUT_MILLISECONDS);
  }
  return gateway_test_result("test_gateway_threads");
}
