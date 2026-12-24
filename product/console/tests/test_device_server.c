/* The companion's framing over a socket pair: the right peer is answered, a
 * wrong one and bad frames are not. */
/* Included for its checks of what an earlier start has left behind. */
#include "../device/launcher.c"

#include "../device/server.h"
#include "gateway_test.h"

#include <arpa/inet.h>
#include <jansson.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

#define STATUS_REQUEST "{\"revision\":1,\"operation\":\"status\"}"

static int status_reads;

static json_t *read_status(void) {
  ++status_reads;
  return json_pack("{s:i,s:s,s:s}", "revision", 1, "recording", "unknown",
                   "streaming", "unknown");
}

/* Sends one frame that declares `declared` bytes and carries `body`. */
static int serve(uint32_t peer, uint32_t declared, const char *body, char *reply,
                 size_t capacity) {
  uint32_t size = htonl(declared);
  ssize_t received;
  int pair[2];
  int result;
  GATEWAY_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
  GATEWAY_CHECK(send(pair[1], &size, sizeof(size), 0) == (ssize_t)sizeof(size));
  if (*body != '\0')
    GATEWAY_CHECK(send(pair[1], body, strlen(body), 0) == (ssize_t)strlen(body));
  GATEWAY_CHECK(shutdown(pair[1], SHUT_WR) == 0);
  result = aula_device_serve_commands(pair[0], peer, read_status, NULL, NULL);
  (void)close(pair[0]);
  received = recv(pair[1], reply, capacity - 1U, 0);
  reply[received > 0 ? received : 0] = '\0';
  (void)close(pair[1]);
  return result;
}

static struct stat leftover(mode_t mode, uid_t owner, gid_t group) {
  struct stat info;
  (void)memset(&info, 0, sizeof(info));
  info.st_mode = mode;
  info.st_uid = owner;
  info.st_gid = group;
  return info;
}

/* A crash between creating the folder or socket and handing it to the gateway
 * group leaves it for root only. */
static void test_leftovers_of_a_crash_are_recognised(void) {
  struct stat info = leftover(S_IFDIR | 0700, 0U, 0U);
  GATEWAY_CHECK(directory_is_unfinished(&info));
  info = leftover(S_IFDIR | 0700, 501U, 0U);
  GATEWAY_CHECK(!directory_is_unfinished(&info));
  info = leftover(S_IFDIR | 0755, 0U, 0U);
  GATEWAY_CHECK(!directory_is_unfinished(&info));
  info = leftover(S_IFSOCK | 0660, 0U, 77U);
  GATEWAY_CHECK(socket_is_ours(&info, 77U));
  info = leftover(S_IFSOCK | 0600, 0U, 0U);
  GATEWAY_CHECK(socket_is_ours(&info, 77U));
  info = leftover(S_IFSOCK | 0660, 0U, 78U);
  GATEWAY_CHECK(!socket_is_ours(&info, 77U));
  info = leftover(S_IFSOCK | 0600, 501U, 0U);
  GATEWAY_CHECK(!socket_is_ours(&info, 77U));
  info = leftover(S_IFREG | 0600, 0U, 0U);
  GATEWAY_CHECK(!socket_is_ours(&info, 77U));
}

int main(void) {
  test_leftovers_of_a_crash_are_recognised();
  const uint32_t peer = (uint32_t)geteuid();
  const uint32_t length = (uint32_t)strlen(STATUS_REQUEST);
  char reply[512];
  GATEWAY_CHECK(serve(peer, length, STATUS_REQUEST, reply, sizeof(reply)));
  GATEWAY_CHECK(strstr(reply + 4, "\"recording\":\"unknown\"") != NULL);
  GATEWAY_CHECK(status_reads == 1);
  GATEWAY_CHECK(!serve(peer + 1U, length, STATUS_REQUEST, reply, sizeof(reply)));
  GATEWAY_CHECK(reply[0] == '\0' && status_reads == 1);
  GATEWAY_CHECK(!serve(peer, 0U, "", reply, sizeof(reply)));
  GATEWAY_CHECK(!serve(peer, 4097U, "", reply, sizeof(reply)));
  GATEWAY_CHECK(!serve(peer, length + 1U, STATUS_REQUEST, reply, sizeof(reply)));
  GATEWAY_CHECK(!serve(peer, 2U, "[]", reply, sizeof(reply)));
  GATEWAY_CHECK(status_reads == 1);
  return gateway_test_result("test_device_server");
}
