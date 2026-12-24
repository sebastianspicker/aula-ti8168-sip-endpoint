/* Encrypted media with the real libsrtp: two RTP sessions on loopback and a
 * relay between them that reads, changes and repeats the packets. */
#include "aula_sipd/rtp.h"
#include "aula_sipd/sdp.h"
#include "aula_test.h"
#include "rtp/srtp_private.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static const uint8_t loopback[4] = {127U, 0U, 0U, 1U};
static const uint8_t payload_types[1] = {96U};
static const uint8_t payload[] = "a picture nobody else may see";

typedef struct relay {
  int sockets[2]; /* RTP and RTCP */
  uint16_t ports[2];
  uint8_t packet[2048];
  size_t length;
} relay;

static void must(aula_status status, const char *what) {
  if (status == AULA_STATUS_OK) return;
  (void)fprintf(stderr, "test setup failed: %s returned %d\n", what, (int)status);
  exit(EXIT_FAILURE);
}

static struct sockaddr_in at(uint16_t port) {
  struct sockaddr_in address;
  (void)memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(port);
  return address;
}

static void open_relay(relay *between) {
  int index;
  for (index = 0; index < 2; ++index) {
    struct sockaddr_in address = at(0U);
    socklen_t length = sizeof(address);
    struct timeval limit = {2, 0};
    between->sockets[index] = socket(AF_INET, SOCK_DGRAM, 0);
    if (between->sockets[index] < 0 ||
        bind(between->sockets[index], (struct sockaddr *)&address, length) != 0 ||
        getsockname(between->sockets[index], (struct sockaddr *)&address, &length) != 0 ||
        setsockopt(between->sockets[index], SOL_SOCKET, SO_RCVTIMEO, &limit,
                   sizeof(limit)) != 0) must(AULA_STATUS_IO_ERROR, "relay socket");
    between->ports[index] = ntohs(address.sin_port);
  }
}

static aula_rtp_session *open_session(uint32_t ssrc, const relay *between,
                                      const uint8_t own[30], const uint8_t other[30],
                                      uint64_t lifetime) {
  aula_rtp_transport_config transport;
  aula_rtp_session_policy policy;
  aula_rtp_identity identity = {ssrc, 1U, 1000U, 96U};
  aula_rtp_remote_target_authorization target;
  aula_rtp_srtp_config keys;
  aula_rtp_srtp_limits limits;
  aula_rtp_session *session = NULL;
  (void)memset(&transport, 0, sizeof(transport));
  transport.local_address = loopback;
  transport.local_address_length = sizeof(loopback);
  transport.minimum_port = 41000U;
  transport.maximum_port = 41100U;
  (void)memset(&policy, 0, sizeof(policy));
  policy.accepted_payloads = (aula_rtp_payload_set){payload_types, 1U};
  policy.peer.bind_address = loopback;
  policy.peer.bind_address_length = sizeof(loopback);
  policy.maximum_packet_bytes = 1500U;
  must(aula_rtp_session_reserve(&transport, &identity, &policy, &session), "reserve");
  (void)memset(&target, 0, sizeof(target));
  (void)memcpy(target.approved_remote.rtp_address, loopback, sizeof(loopback));
  target.approved_remote.rtp_address_length = sizeof(loopback);
  target.approved_remote.rtp_port = between->ports[0];
  (void)memcpy(target.approved_remote.rtcp_address, loopback, sizeof(loopback));
  target.approved_remote.rtcp_address_length = sizeof(loopback);
  target.approved_remote.rtcp_port = between->ports[1];
  target.authorization_epoch = 1U;
  target.reason_code = "test";
  must(aula_rtp_session_authorize_remote_target(session, &target), "authorize");
  (void)memcpy(keys.local_outbound_key_salt, own, 30U);
  (void)memcpy(keys.remote_inbound_key_salt, other, 30U);
  limits.local_outbound = lifetime;
  limits.remote_inbound = AULA_RTP_SRTP_MAX_RTP_LIFETIME;
  must(aula_rtp_session_configure_srtp_with_limits(session, &keys, &limits), "keys");
  return session;
}

static aula_status send_media(aula_rtp_session *session, uint16_t sequence) {
  aula_rtp_packet packet;
  (void)memset(&packet, 0, sizeof(packet));
  packet.header.payload_type = 96U;
  packet.header.sequence_number = sequence;
  packet.header.timestamp = 1000U;
  packet.header.ssrc = 0x11111111U;
  packet.payload = (aula_bytes){payload, sizeof(payload)};
  return aula_rtp_session_send_rtp(session, &packet);
}

static void take(relay *between, int rtcp) {
  ssize_t length = recv(between->sockets[rtcp], between->packet,
                        sizeof(between->packet), 0);
  AULA_CHECK(length > 0);
  between->length = length > 0 ? (size_t)length : 0U;
}

static void forward(const relay *between, int rtcp, const aula_rtp_session *to) {
  aula_rtp_transport_info info;
  struct sockaddr_in address;
  must(aula_rtp_session_get_transport(to, &info), "transport");
  address = at(rtcp != 0 ? info.ports.rtcp_port : info.ports.rtp_port);
  AULA_CHECK(sendto(between->sockets[rtcp], between->packet, between->length, 0,
                    (const struct sockaddr *)&address, sizeof(address)) ==
             (ssize_t)between->length);
}

static aula_status receive(aula_rtp_session *session, int rtcp, aula_bytes *content) {
  static uint8_t data[1500];
  aula_mutable_bytes buffer = {data, sizeof(data), 0U};
  aula_rtp_source source;
  aula_rtp_packet packet;
  aula_status status = AULA_STATUS_AGAIN;
  int attempt;
  for (attempt = 0; attempt < 2000 && status == AULA_STATUS_AGAIN; ++attempt) {
    buffer.length = 0U;
    status = rtcp != 0 ?
        aula_rtp_session_receive_rtcp(session, &buffer, &source) :
        aula_rtp_session_receive_rtp(session, &buffer, &source, &packet);
    if (status == AULA_STATUS_AGAIN) (void)usleep(1000);
  }
  if (status == AULA_STATUS_OK && content != NULL)
    *content = rtcp != 0 ? (aula_bytes){buffer.data, buffer.length} : packet.payload;
  return status;
}

static int contains(const relay *between, const uint8_t *text, size_t length) {
  size_t offset;
  for (offset = 0U; offset + length <= between->length; ++offset)
    if (memcmp(between->packet + offset, text, length) == 0) return 1;
  return 0;
}

static void close_all(aula_rtp_session *first, aula_rtp_session *second,
                      const relay *between) {
  aula_rtp_session_destroy(first);
  aula_rtp_session_destroy(second);
  (void)close(between->sockets[0]);
  (void)close(between->sockets[1]);
}

static void keys(uint8_t first[30], uint8_t second[30]) {
  size_t index;
  for (index = 0U; index < 30U; ++index) {
    first[index] = (uint8_t)(index * 7U + 1U);
    second[index] = (uint8_t)(index * 11U + 3U);
  }
}

static void test_media_is_encrypted_and_checked(void) {
  uint8_t first[30];
  uint8_t second[30];
  relay between;
  aula_bytes content = {NULL, 0U};
  aula_rtp_session *sender;
  aula_rtp_session *receiver;
  keys(first, second);
  open_relay(&between);
  sender = open_session(0x11111111U, &between, first, second, 1000U);
  receiver = open_session(0x22222222U, &between, second, first, 1000U);

  AULA_CHECK_STATUS(send_media(sender, 1U), AULA_STATUS_OK);
  take(&between, 0);
  AULA_CHECK(between.length == 12U + sizeof(payload) + 10U);
  AULA_CHECK(!contains(&between, payload, 8U));
  forward(&between, 0, receiver);
  AULA_CHECK_STATUS(receive(receiver, 0, &content), AULA_STATUS_OK);
  AULA_CHECK(content.length == sizeof(payload) &&
             memcmp(content.data, payload, sizeof(payload)) == 0);

  /* The same packet a second time. */
  forward(&between, 0, receiver);
  AULA_CHECK_STATUS(receive(receiver, 0, NULL), AULA_STATUS_SECURITY_ERROR);

  /* One changed bit, first in the content, then in the tag. */
  AULA_CHECK_STATUS(send_media(sender, 2U), AULA_STATUS_OK);
  take(&between, 0);
  between.packet[20] ^= 1U;
  forward(&between, 0, receiver);
  AULA_CHECK_STATUS(receive(receiver, 0, NULL), AULA_STATUS_SECURITY_ERROR);
  between.packet[20] ^= 1U;
  between.packet[between.length - 1U] ^= 1U;
  forward(&between, 0, receiver);
  AULA_CHECK_STATUS(receive(receiver, 0, NULL), AULA_STATUS_SECURITY_ERROR);
  between.packet[between.length - 1U] ^= 1U;
  forward(&between, 0, receiver);
  AULA_CHECK_STATUS(receive(receiver, 0, NULL), AULA_STATUS_OK);
  close_all(sender, receiver, &between);
}

static void test_control_packets_are_encrypted_and_checked(void) {
  static const uint8_t report[] = {
      0x80U, 201U, 0U, 1U, 0x11U, 0x11U, 0x11U, 0x11U, 0x81U, 202U, 0U, 3U,
      0x11U, 0x11U, 0x11U, 0x11U, 1U, 5U, 'r', 'o', 'o', 'm', '1', 0U};
  uint8_t first[30];
  uint8_t second[30];
  relay between;
  aula_bytes content = {NULL, 0U};
  aula_rtp_session *sender;
  aula_rtp_session *receiver;
  keys(first, second);
  open_relay(&between);
  sender = open_session(0x11111111U, &between, first, second, 1000U);
  receiver = open_session(0x22222222U, &between, second, first, 1000U);
  AULA_CHECK_STATUS(aula_rtp_session_send_rtcp(
      sender, (aula_bytes){report, sizeof(report)}), AULA_STATUS_OK);
  take(&between, 1);
  AULA_CHECK(between.length == sizeof(report) + 14U);
  AULA_CHECK(!contains(&between, (const uint8_t *)"room1", 5U));
  between.packet[between.length - 1U] ^= 1U;
  forward(&between, 1, receiver);
  AULA_CHECK_STATUS(receive(receiver, 1, NULL), AULA_STATUS_SECURITY_ERROR);
  between.packet[between.length - 1U] ^= 1U;
  forward(&between, 1, receiver);
  AULA_CHECK_STATUS(receive(receiver, 1, &content), AULA_STATUS_OK);
  AULA_CHECK(content.length == sizeof(report) &&
             memcmp(content.data, report, sizeof(report)) == 0);
  forward(&between, 1, receiver);
  AULA_CHECK_STATUS(receive(receiver, 1, NULL), AULA_STATUS_SECURITY_ERROR);
  close_all(sender, receiver, &between);
}

static void test_wrong_key_and_plain_media_are_refused(void) {
  uint8_t first[30];
  uint8_t second[30];
  relay between;
  aula_rtp_session *sender;
  aula_rtp_session *receiver;
  keys(first, second);
  open_relay(&between);
  sender = open_session(0x11111111U, &between, first, second, 1000U);
  receiver = open_session(0x22222222U, &between, first, second, 1000U);
  AULA_CHECK_STATUS(send_media(sender, 1U), AULA_STATUS_OK);
  take(&between, 0);
  forward(&between, 0, receiver);
  AULA_CHECK_STATUS(receive(receiver, 0, NULL), AULA_STATUS_SECURITY_ERROR);
  /* The header and the content without any protection. */
  (void)memcpy(between.packet + 12, payload, sizeof(payload));
  between.length = 12U + sizeof(payload);
  forward(&between, 0, receiver);
  AULA_CHECK_STATUS(receive(receiver, 0, NULL), AULA_STATUS_SECURITY_ERROR);
  close_all(sender, receiver, &between);
}

static void test_key_lifetime_ends_sending(void) {
  uint8_t first[30];
  uint8_t second[30];
  relay between;
  aula_rtp_session *sender;
  aula_rtp_session *receiver;
  keys(first, second);
  open_relay(&between);
  sender = open_session(0x11111111U, &between, first, second, 2U);
  receiver = open_session(0x22222222U, &between, second, first, 2U);
  AULA_CHECK_STATUS(send_media(sender, 1U), AULA_STATUS_OK);
  AULA_CHECK_STATUS(send_media(sender, 2U), AULA_STATUS_OK);
  AULA_CHECK_STATUS(send_media(sender, 3U), AULA_STATUS_LIMIT_EXCEEDED);
  close_all(sender, receiver, &between);
}

#define KEY "MDEyMzQ1Njc4OWFiY2RlZjAxMjM0NTY3ODlhYmNk"
#define SHA1_32 "a=crypto:1 AES_CM_128_HMAC_SHA1_32 inline:" KEY "\r\n"
#define SHA1_80 "a=crypto:2 AES_CM_128_HMAC_SHA1_80 inline:" KEY "\r\n"
#define DAMAGED "a=crypto:3 AES_CM_128_HMAC_SHA1_80 inline:short\r\n"

/* `keys` stands in both media sections. */
static aula_status parse_keys(const char *keys, int offered) {
  aula_sdp_session *session = NULL;
  char text[2048];
  aula_bytes input;
  aula_status status;
  (void)snprintf(text, sizeof(text),
      "v=0\r\no=- 1 1 IN IP4 192.168.1.10\r\ns=-\r\nc=IN IP4 192.168.1.10\r\nt=0 0\r\n"
      "m=video 40000 RTP/SAVP 96\r\na=rtpmap:96 H264/90000\r\n"
      "a=fmtp:96 packetization-mode=1;profile-level-id=42e01f\r\n%s"
      "m=audio 40002 RTP/SAVP 0\r\na=rtpmap:0 PCMU/8000\r\n%s", keys, keys);
  input = (aula_bytes){(const uint8_t *)text, strlen(text)};
  status = offered ? aula_sdp_parse_offer(input, &session) :
                     aula_sdp_parse_answer(input, &session);
  aula_sdp_session_destroy(session);
  return status;
}

static void test_offers_may_list_several_suites(void) {
  AULA_CHECK_STATUS(parse_keys(SHA1_80, 1), AULA_STATUS_OK);
  AULA_CHECK_STATUS(parse_keys(SHA1_32 SHA1_80, 1), AULA_STATUS_OK);
  AULA_CHECK_STATUS(parse_keys(SHA1_80 SHA1_32, 1), AULA_STATUS_OK);
  AULA_CHECK_STATUS(parse_keys(DAMAGED SHA1_80, 1), AULA_STATUS_OK);
  AULA_CHECK(parse_keys(SHA1_32, 1) != AULA_STATUS_OK);
  AULA_CHECK(parse_keys(DAMAGED, 1) != AULA_STATUS_OK);
  AULA_CHECK(parse_keys("", 1) != AULA_STATUS_OK);
  /* An answer has to pick one. */
  AULA_CHECK_STATUS(parse_keys(SHA1_80, 0), AULA_STATUS_OK);
  AULA_CHECK(parse_keys(SHA1_80 SHA1_32, 0) != AULA_STATUS_OK);
}

int main(void) {
  test_media_is_encrypted_and_checked();
  test_control_packets_are_encrypted_and_checked();
  test_wrong_key_and_plain_media_are_refused();
  test_key_lifetime_ends_sending();
  test_offers_may_list_several_suites();
  return aula_test_result("test_srtp");
}
