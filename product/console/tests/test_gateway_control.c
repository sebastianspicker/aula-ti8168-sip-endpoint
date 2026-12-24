/* The LSZ1 exchange with aula-sipd over a socket pair. The transport steps are
 * private to gateway_control.c, so this test includes it; the socket path and
 * peer checks need a named socket and are not covered here. */
#include "../gateway/gateway_control.c"

#include "gateway_test.h"

#include <stdlib.h>

#define REQUEST_ID 0x01020304U

typedef struct exchange {
  int result;
  char response[GATEWAY_LSZ1_MAX_PAYLOAD + 1U];
} exchange;

static size_t build_reply(uint8_t *frame, uint16_t flags, uint32_t request_id,
                          const char *payload) {
  size_t length = strlen(payload);
  build_control_request(frame, AULA_CONTROL_OPCODE_HANGUP, request_id, payload, length);
  flags = htons(flags);
  (void)memcpy(frame + 6U, &flags, sizeof(flags));
  return AULA_CONTROL_HEADER_BYTES + length;
}

/* Runs the client side against a peer that has already sent `frame`. */
static exchange run(const uint8_t *frame, size_t length) {
  static uint8_t request[AULA_CONTROL_HEADER_BYTES + GATEWAY_LSZ1_MAX_PAYLOAD];
  static uint8_t reply[AULA_CONTROL_HEADER_BYTES + GATEWAY_LSZ1_MAX_PAYLOAD];
  static uint8_t received[sizeof(request)];
  exchange outcome = {0, {0}};
  uint64_t now = 0U;
  int pair[2];
  GATEWAY_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  GATEWAY_CHECK(set_control_socket_nonblocking(pair[0]));
  GATEWAY_CHECK(gateway_monotonic_milliseconds(&now));
  build_control_request(request, AULA_CONTROL_OPCODE_HANGUP, REQUEST_ID, "{}", 2U);
  GATEWAY_CHECK(send_control_request(pair[0], request, AULA_CONTROL_HEADER_BYTES + 2U, 0,
                                     now + 500U));
  GATEWAY_CHECK(recv(pair[1], received, sizeof(received), 0) ==
                (ssize_t)(AULA_CONTROL_HEADER_BYTES + 2U));
  GATEWAY_CHECK(memcmp(received, AULA_CONTROL_MAGIC, 4U) == 0 &&
                received[5] == AULA_CONTROL_OPCODE_HANGUP);
  GATEWAY_CHECK(send(pair[1], frame, length, 0) == (ssize_t)length);
  GATEWAY_CHECK(shutdown(pair[1], SHUT_WR) == 0);
  if (receive_control_reply(pair[0], reply, AULA_CONTROL_OPCODE_HANGUP, REQUEST_ID, 0,
                            now + 500U))
    outcome.result = copy_control_reply(reply, AULA_CONTROL_OPCODE_HANGUP, outcome.response,
                                        sizeof(outcome.response));
  (void)close(pair[0]);
  (void)close(pair[1]);
  return outcome;
}

int main(void) {
  static uint8_t frame[AULA_CONTROL_HEADER_BYTES + GATEWAY_LSZ1_MAX_PAYLOAD + 1U];
  exchange outcome;
  size_t length = build_reply(frame, AULA_CONTROL_FRAME_RESPONSE, REQUEST_ID, "{\"ok\":true}");
  outcome = run(frame, length);
  GATEWAY_CHECK(outcome.result == 1 && strcmp(outcome.response, "{\"ok\":true}") == 0);
  /* A short frame and trailing bytes are both refused. */
  GATEWAY_CHECK(run(frame, length - 1U).result == 0);
  GATEWAY_CHECK(run(frame, length + 1U).result == 0);
  length = build_reply(frame, AULA_CONTROL_FRAME_RESPONSE | AULA_CONTROL_FRAME_ERROR, REQUEST_ID,
                       "{\"ok\":false,\"error\":{\"code\":\"COMMAND_FAILED\"}}");
  outcome = run(frame, length);
  GATEWAY_CHECK(outcome.result == 2 && strstr(outcome.response, "COMMAND_FAILED") != NULL);
  length = build_reply(frame, AULA_CONTROL_FRAME_RESPONSE, REQUEST_ID + 1U, "{\"ok\":true}");
  GATEWAY_CHECK(run(frame, length).result == 0);
  length = build_reply(frame, 0U, REQUEST_ID, "{\"ok\":true}");
  GATEWAY_CHECK(run(frame, length).result == 0);
  length = build_reply(frame, AULA_CONTROL_FRAME_RESPONSE, REQUEST_ID, "{\"ok\":true}");
  frame[14] = 0x10U;
  GATEWAY_CHECK(run(frame, length).result == 0);
  return gateway_test_result("test_gateway_control");
}
