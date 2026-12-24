/* The endpoint with a fake SIP driver: how a call ends, is retried or given
 * up. The driver records what it is asked to send, and each test plays the
 * peer by reporting answers. Media uses loopback sockets and empty files in a
 * private mkdtemp directory. Waiting times are skipped by moving the deadline
 * the endpoint waits for. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L

#include "aula_test.h"
#include "aula_sipd/endpoint.h"
#include "aula_sipd/platform.h"
#include "core/endpoint_internal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define TEST_PATH_BYTES 256U
#define PAST UINT64_C(1)

typedef struct fake_driver {
  aula_sip_driver_event_sink sink;
  void *sink_context;
  aula_status poll_status;
  aula_status send_status;
  unsigned int invites;
  unsigned int cancels;
  unsigned int byes;
  unsigned int acks;
  unsigned int answers;
  uint32_t bye_cseq;
  char offer[AULA_SIPD_MAX_SDP_BYTES + 1U];
} fake_driver;

static fake_driver fake;
/* Addresses only: one dialog and one transaction handle per INVITE. */
static char dialogs[16];
static char invite_handles[16];
static char bye_handles[16];
static char reinvite_handle;

static char test_directory[TEST_PATH_BYTES];
static char config_path[TEST_PATH_BYTES + 16U];
static char settings_path[TEST_PATH_BYTES + 16U];
static char video_path[TEST_PATH_BYTES + 16U];
static char audio_path[TEST_PATH_BYTES + 16U];
static char output_path[TEST_PATH_BYTES + 16U];

static const char answer_sdp[] =
    "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
    "m=video 50000 RTP/AVP 96\r\na=recvonly\r\na=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 packetization-mode=1;profile-level-id=42c01f\r\n"
    "m=audio 50002 RTP/AVP 0 101\r\na=recvonly\r\na=rtpmap:0 PCMU/8000\r\n"
    "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\n";

static aula_sip_transport_info peer(void) {
  aula_sip_transport_info info;
  (void)memset(&info, 0, sizeof(info));
  info.transport = AULA_TRANSPORT_UDP;
  info.local_port = 5060U;
  info.remote_port = 5070U;
  info.remote_address[0] = 127U;
  info.remote_address[3] = 1U;
  info.remote_address_length = 4U;
  return info;
}

static aula_status fake_create(void *context,
                               const aula_sip_endpoint_config *endpoint,
                               aula_sip_driver_event_sink sink,
                               void *sink_context, void **out_instance) {
  (void)context;
  (void)endpoint;
  fake.sink = sink;
  fake.sink_context = sink_context;
  *out_instance = &fake;
  return AULA_STATUS_OK;
}

static void fake_destroy(void *context, void *instance) {
  (void)context;
  (void)instance;
}

static aula_status fake_resolve(void *context, void *instance,
                                const aula_sip_resolver_request *request,
                                aula_sip_resolver_result *out_result) {
  (void)context;
  (void)instance;
  (void)request;
  (void)memset(out_result, 0, sizeof(*out_result));
  out_result->peer = peer();
  return AULA_STATUS_OK;
}

static aula_status fake_invite(void *context, void *instance,
                               const aula_sip_invite_request *request,
                               void **out_dialog) {
  (void)context;
  (void)instance;
  (void)memcpy(fake.offer, request->local_sdp.data, request->local_sdp.length);
  fake.offer[request->local_sdp.length] = '\0';
  *out_dialog = &dialogs[fake.invites];
  ++fake.invites;
  return AULA_STATUS_OK;
}

static aula_status fake_poll(void *context, void *instance,
                             aula_deadline deadline) {
  aula_status status = fake.poll_status;
  (void)context;
  (void)instance;
  (void)deadline;
  fake.poll_status = AULA_STATUS_AGAIN;
  return status;
}

static aula_status fake_ack(void *context, void *instance, void *dialog,
                            const aula_sip_transaction_identity *transaction) {
  (void)context;
  (void)instance;
  (void)dialog;
  (void)transaction;
  ++fake.acks;
  return AULA_STATUS_OK;
}

static aula_status fake_cancel(void *context, void *instance, void *dialog,
                               uint32_t cseq) {
  (void)context;
  (void)instance;
  (void)dialog;
  (void)cseq;
  if (fake.send_status == AULA_STATUS_OK) ++fake.cancels;
  return fake.send_status;
}

static aula_status fake_bye(void *context, void *instance, void *dialog,
                            uint32_t cseq) {
  (void)context;
  (void)instance;
  (void)dialog;
  if (fake.send_status == AULA_STATUS_OK) {
    ++fake.byes;
    fake.bye_cseq = cseq;
  }
  return fake.send_status;
}

static aula_status fake_answer(
    void *context, void *instance, void *dialog, aula_bytes answer,
    const aula_sip_transaction_identity *transaction) {
  (void)context;
  (void)instance;
  (void)dialog;
  (void)answer;
  (void)transaction;
  ++fake.answers;
  return AULA_STATUS_OK;
}

static aula_status fake_reject(
    void *context, void *instance, void *dialog, uint16_t status,
    const aula_sip_transaction_identity *transaction) {
  (void)context;
  (void)instance;
  (void)dialog;
  (void)status;
  (void)transaction;
  return AULA_STATUS_OK;
}

static aula_status fake_digest(void *context, void *instance, void *dialog,
                               const aula_sip_digest_response *response) {
  (void)context;
  (void)instance;
  (void)dialog;
  (void)response;
  return AULA_STATUS_OK;
}

static aula_status fake_abort(void *context, void *instance, void *dialog) {
  (void)context;
  (void)instance;
  (void)dialog;
  return AULA_STATUS_OK;
}

static void fake_destroy_dialog(void *context, void *instance, void *dialog) {
  (void)context;
  (void)instance;
  (void)dialog;
}

static const aula_sip_driver_vtable fake_vtable = {
    AULA_SIP_DRIVER_VTABLE_VERSION, sizeof(aula_sip_driver_vtable),
    fake_create, fake_destroy, fake_resolve, fake_invite, fake_poll, fake_ack,
    fake_cancel, fake_bye, fake_answer, fake_reject,
    fake_digest, fake_abort, fake_destroy_dialog, NULL};

/* What the peer does. The newest INVITE is the one answered. */

static aula_status deliver(aula_sip_event *event) {
  aula_sip_driver_event driver_event;
  event->transport = peer();
  (void)memset(&driver_event, 0, sizeof(driver_event));
  driver_event.driver_dialog = &dialogs[fake.invites - 1U];
  driver_event.event = *event;
  return fake.sink(fake.sink_context, &driver_event);
}

static void invite_event(aula_sip_event *event, aula_sip_event_kind kind) {
  (void)memset(event, 0, sizeof(*event));
  event->kind = kind;
  event->transaction.handle = &invite_handles[fake.invites - 1U];
  event->transaction.role = AULA_SIP_TRANSACTION_ROLE_CLIENT;
  event->transaction.method = AULA_SIP_METHOD_INVITE;
  event->transaction.cseq_number = 1U;
  event->response.cseq_method = AULA_SIP_METHOD_INVITE;
  event->response.cseq_number = 1U;
}

static void peer_rings(void) {
  aula_sip_event event;
  invite_event(&event, AULA_SIP_EVENT_PROVISIONAL);
  event.response.status_code = 180U;
  AULA_CHECK_STATUS(deliver(&event), AULA_STATUS_OK);
}

static void peer_answers(uint16_t code, const char *sdp) {
  aula_sip_event event;
  invite_event(&event, AULA_SIP_EVENT_FINAL_RESPONSE);
  event.response.status_code = code;
  if (sdp != NULL) {
    event.response.has_sdp = 1;
    event.response.session_description =
        (aula_bytes){(const uint8_t *)sdp, strlen(sdp)};
  }
  AULA_CHECK_STATUS(deliver(&event), AULA_STATUS_OK);
}

static void peer_confirms_bye(void) {
  aula_sip_event event;
  invite_event(&event, AULA_SIP_EVENT_FINAL_RESPONSE);
  event.transaction.handle = &bye_handles[fake.invites - 1U];
  event.transaction.method = AULA_SIP_METHOD_BYE;
  event.transaction.cseq_number = fake.bye_cseq;
  event.response.cseq_method = AULA_SIP_METHOD_BYE;
  event.response.cseq_number = fake.bye_cseq;
  event.response.status_code = 200U;
  AULA_CHECK_STATUS(deliver(&event), AULA_STATUS_OK);
}

static int write_file(const char *path, const char *text) {
  FILE *file = fopen(path, "w");
  if (file == NULL) return 0;
  if (fputs(text, file) == EOF) {
    (void)fclose(file);
    return 0;
  }
  return fclose(file) == 0 && chmod(path, 0600) == 0;
}

static int make_directory(void) {
  const char *base = getenv("TMPDIR");
  if (base == NULL || base[0] != '/' || strlen(base) > 40U) base = "/tmp";
  (void)snprintf(test_directory, sizeof(test_directory),
                 "%s/aula-endpoint-XXXXXX", base);
  if (mkdtemp(test_directory) == NULL) return 0;
  (void)snprintf(config_path, sizeof(config_path), "%s/c.conf", test_directory);
  (void)snprintf(settings_path, sizeof(settings_path), "%s/s.json", test_directory);
  (void)snprintf(video_path, sizeof(video_path), "%s/v.h264", test_directory);
  (void)snprintf(audio_path, sizeof(audio_path), "%s/a.pcm", test_directory);
  (void)snprintf(output_path, sizeof(output_path), "%s/out", test_directory);
  return write_file(video_path, "") && write_file(audio_path, "");
}

/* Removes only the files this test creates and its private directory. */
static void remove_directory(void) {
  (void)unlink(config_path);
  (void)unlink(settings_path);
  (void)unlink(video_path);
  (void)unlink(audio_path);
  (void)unlink(output_path);
  (void)rmdir(test_directory);
}

static aula_media_renderer *test_renderer;

static aula_endpoint *open_endpoint(const char *reconnects, const char *codec,
                                    const char *limits) {
  static const aula_sip_driver_config driver = {"fake", "1", NULL, &fake_vtable};
  char text[2048];
  aula_config *config = NULL;
  aula_config_diagnostic diagnostic;
  aula_endpoint_options options;
  aula_endpoint *endpoint = NULL;
  (void)memset(&fake, 0, sizeof(fake));
  fake.poll_status = AULA_STATUS_AGAIN;
  (void)snprintf(text, sizeof(text),
      "[runtime]\nsettings_file = %s\npid_file = %s/p.pid\nlog_level = error\n"
      "[sip]\nprofile = private_lab\nuri = sip:room@127.0.0.1:5070\n"
      "transport = udp\nenable_public_network = true\n"
      "max_reconnect_attempts = %s\n"
      "[media]\nbackend = fixture\nvideo_source = %s\naudio_source = %s\n"
      "preferred_audio_codec = %s\nsecurity = plain_compat\n[limits]\n%s",
      settings_path, test_directory, reconnects, video_path, audio_path, codec,
      limits);
  if (!write_file(config_path, text) ||
      aula_config_load_file_diagnosed(config_path, &config, &diagnostic) !=
          AULA_STATUS_OK) {
    (void)fprintf(stderr, "test configuration refused: %s\n", diagnostic.setting);
    exit(EXIT_FAILURE);
  }
  (void)memset(&options, 0, sizeof(options));
  options.sip_driver = &driver;
  options.renderer = test_renderer;
  if (aula_endpoint_create(config, &options, &endpoint) != AULA_STATUS_OK) {
    (void)fprintf(stderr, "endpoint creation failed\n");
    exit(EXIT_FAILURE);
  }
  aula_config_destroy(config);
  return endpoint;
}

static aula_status dial(aula_endpoint *endpoint) {
  aula_zoom_dial_request request;
  (void)memset(&request, 0, sizeof(request));
  request.profile = AULA_ZOOM_PROFILE_PRIVATE_LAB;
  request.meeting_id = "123456789";
  request.layout = AULA_ZOOM_LAYOUT_GALLERY;
  return aula_endpoint_originate(endpoint, &request);
}

static aula_status poll_once(aula_endpoint *endpoint) {
  uint64_t now = 0U;
  (void)aula_platform_monotonic_now(&now);
  return aula_endpoint_poll(endpoint, (aula_deadline){now + 1U});
}

/* Lets a scheduled redial happen now instead of after its waiting time. */
static void skip_backoff(aula_endpoint *endpoint) {
  if (endpoint->retry_deadline_ns != 0U) endpoint->retry_deadline_ns = PAST;
  (void)poll_once(endpoint);
}

static aula_call_state state(const aula_endpoint *endpoint) {
  return aula_call_get_state(endpoint->call);
}

static void establish(aula_endpoint *endpoint) {
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  peer_answers(200U, answer_sdp);
  AULA_CHECK(state(endpoint) == AULA_CALL_ESTABLISHED);
}

static void test_redials_are_limited(void) {
  static const char *const limits[] = {"0", "1", "3"};
  static const unsigned int calls[] = {1U, 2U, 4U};
  size_t index;
  for (index = 0U; index < 3U; ++index) {
    aula_endpoint *endpoint = open_endpoint(limits[index], "pcmu", "");
    unsigned int round;
    AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
    for (round = 0U; round < 8U && state(endpoint) != AULA_CALL_TERMINAL_FAILURE;
         ++round) {
      peer_answers(480U, NULL);
      skip_backoff(endpoint);
    }
    AULA_CHECK(state(endpoint) == AULA_CALL_TERMINAL_FAILURE);
    AULA_CHECK(fake.invites == calls[index]);
    aula_endpoint_destroy(endpoint);
  }
}

/* Every call is answered, but its media fails at once. */
static void test_broken_media_stops_redialling(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  unsigned int round;
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  for (round = 0U; round < 8U && state(endpoint) != AULA_CALL_TERMINAL_FAILURE;
       ++round) {
    peer_answers(200U, answer_sdp);
    AULA_CHECK(state(endpoint) == AULA_CALL_ESTABLISHED);
    endpoint_media_failure(endpoint);
    peer_confirms_bye();
    skip_backoff(endpoint);
  }
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINAL_FAILURE);
  AULA_CHECK(fake.invites == 4U);
  aula_endpoint_destroy(endpoint);
}

static void test_lasting_call_restores_the_redials(void) {
  aula_endpoint *endpoint = open_endpoint("1", "pcmu", "");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  peer_answers(480U, NULL);
  skip_backoff(endpoint);
  peer_answers(200U, answer_sdp);
  (void)poll_once(endpoint);
  AULA_CHECK(endpoint->status.reconnect_attempts == 1U);
  AULA_CHECK(endpoint->stable_deadline_ns != 0U);
  endpoint->stable_deadline_ns = PAST;
  (void)poll_once(endpoint);
  AULA_CHECK(endpoint->status.reconnect_attempts == 0U);
  aula_endpoint_destroy(endpoint);
}

static void test_success_clears_the_last_error(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  fake.poll_status = AULA_STATUS_IO_ERROR;
  AULA_CHECK_STATUS(poll_once(endpoint), AULA_STATUS_AGAIN);
  AULA_CHECK(endpoint->status.last_error == AULA_STATUS_IO_ERROR);
  skip_backoff(endpoint);
  peer_answers(200U, answer_sdp);
  (void)poll_once(endpoint);
  AULA_CHECK(state(endpoint) == AULA_CALL_ESTABLISHED);
  AULA_CHECK(endpoint->status.last_error == AULA_STATUS_OK);
  aula_endpoint_destroy(endpoint);
}

/* The connection to the peer is gone, so neither BYE nor CANCEL can be sent. */
static void test_hang_up_without_a_connection(void) {
  unsigned int answered;
  for (answered = 0U; answered < 2U; ++answered) {
    aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
    AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
    if (answered != 0U) peer_answers(200U, answer_sdp);
    fake.send_status = AULA_STATUS_SECURITY_ERROR;
    AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP),
                      AULA_STATUS_OK);
    AULA_CHECK(state(endpoint) == AULA_CALL_TERMINATED);
    AULA_CHECK(endpoint->media == NULL && endpoint->dialog == NULL);
    fake.send_status = AULA_STATUS_OK;
    AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
    aula_endpoint_destroy(endpoint);

    endpoint = open_endpoint("3", "pcmu", "");
    AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
    if (answered != 0U) peer_answers(200U, answer_sdp);
    fake.send_status = AULA_STATUS_END;
    AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_SHUTDOWN),
                      AULA_STATUS_OK);
    AULA_CHECK_STATUS(poll_once(endpoint), AULA_STATUS_END);
    aula_endpoint_destroy(endpoint);
  }
}

static void test_failed_call_does_not_end_the_service(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  fake.poll_status = AULA_STATUS_IO_ERROR;
  AULA_CHECK_STATUS(poll_once(endpoint), AULA_STATUS_AGAIN);
  AULA_CHECK(state(endpoint) == AULA_CALL_BACKING_OFF);
  AULA_CHECK_STATUS(poll_once(endpoint), AULA_STATUS_AGAIN);
  /* Without a call, the SIP service itself has failed. */
  fake.poll_status = AULA_STATUS_IO_ERROR;
  AULA_CHECK_STATUS(poll_once(endpoint), AULA_STATUS_IO_ERROR);
  aula_endpoint_destroy(endpoint);
}

/* The peer picks up while the CANCEL is on its way. */
static void test_answer_crossing_a_hang_up(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  peer_rings();
  AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP),
                    AULA_STATUS_OK);
  AULA_CHECK(fake.cancels == 1U);
  peer_answers(200U, answer_sdp);
  AULA_CHECK(fake.acks == 1U && fake.byes == 1U);
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINATING);
  peer_confirms_bye();
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINATED);
  AULA_CHECK(endpoint->dialog == NULL && endpoint->media == NULL);
  aula_endpoint_destroy(endpoint);
}

/* The operator hangs up while the CANCEL of a timed-out call is on its way. */
static void test_hang_up_waits_for_a_late_answer(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  peer_rings();
  endpoint->invite_deadline_ns = PAST;
  (void)poll_once(endpoint);
  AULA_CHECK(fake.cancels == 1U && state(endpoint) == AULA_CALL_FAILED);
  AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP),
                    AULA_STATUS_OK);
  AULA_CHECK(fake.cancels == 1U && state(endpoint) == AULA_CALL_TERMINATING);
  peer_answers(200U, answer_sdp);
  AULA_CHECK(fake.acks == 1U && fake.byes == 1U);
  peer_confirms_bye();
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINATED);
  AULA_CHECK(endpoint->dialog == NULL && fake.invites == 1U);
  aula_endpoint_destroy(endpoint);
}

static void test_answer_after_the_deadline(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  peer_rings();
  endpoint->invite_deadline_ns = PAST;
  (void)poll_once(endpoint);
  AULA_CHECK(fake.cancels == 1U);
  peer_answers(200U, answer_sdp);
  AULA_CHECK(fake.acks == 1U && fake.byes == 1U);
  skip_backoff(endpoint);
  AULA_CHECK(fake.invites == 1U);
  peer_confirms_bye();
  AULA_CHECK(state(endpoint) == AULA_CALL_BACKING_OFF);
  skip_backoff(endpoint);
  AULA_CHECK(fake.invites == 2U);

  /* Usually the peer confirms the CANCEL with 487. */
  peer_rings();
  endpoint->invite_deadline_ns = PAST;
  (void)poll_once(endpoint);
  peer_answers(487U, NULL);
  AULA_CHECK(state(endpoint) == AULA_CALL_BACKING_OFF);
  skip_backoff(endpoint);
  AULA_CHECK(fake.invites == 3U && fake.byes == 1U);

  /* A peer that stays silent is given up in the end. */
  peer_rings();
  endpoint->invite_deadline_ns = PAST;
  (void)poll_once(endpoint);
  AULA_CHECK(state(endpoint) == AULA_CALL_FAILED);
  AULA_CHECK(endpoint->close_deadline_ns != 0U);
  endpoint->close_deadline_ns = PAST;
  (void)poll_once(endpoint);
  AULA_CHECK(state(endpoint) == AULA_CALL_BACKING_OFF);
  AULA_CHECK(endpoint->dialog == NULL);
  aula_endpoint_destroy(endpoint);
}

static void test_unconfirmed_hang_up_ends(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  establish(endpoint);
  AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP),
                    AULA_STATUS_OK);
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINATING);
  AULA_CHECK(endpoint->close_deadline_ns != 0U);
  endpoint->close_deadline_ns = PAST;
  (void)poll_once(endpoint);
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINATED);
  AULA_CHECK(endpoint->dialog == NULL);
  aula_endpoint_destroy(endpoint);
}

static void test_hang_up_of_a_failed_call(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  establish(endpoint);
  endpoint_media_failure(endpoint);
  AULA_CHECK(state(endpoint) == AULA_CALL_FAILED);
  AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP),
                    AULA_STATUS_OK);
  /* The BYE of the failure is still unanswered. */
  AULA_CHECK(fake.byes == 1U && state(endpoint) == AULA_CALL_TERMINATING);
  peer_confirms_bye();
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINATED);
  (void)poll_once(endpoint);
  AULA_CHECK(fake.invites == 1U);
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  aula_endpoint_destroy(endpoint);
}

static void test_failed_password_is_not_retried(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  aula_sip_digest_challenge challenge;
  aula_sip_event event;
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  (void)memset(&challenge, 0, sizeof(challenge));
  challenge.realm = "lab";
  challenge.nonce = "n1";
  challenge.algorithm = "SHA-256";
  challenge.qop = "auth";
  invite_event(&event, AULA_SIP_EVENT_DIGEST_CHALLENGE);
  event.response.status_code = 401U;
  event.digest_challenge = &challenge;
  /* No credentials are configured. PJSIP still uses the call while it reports
   * the challenge, so only the refusal that follows may end it. */
  (void)deliver(&event);
  AULA_CHECK(state(endpoint) == AULA_CALL_INVITING && endpoint->dialog != NULL);
  invite_event(&event, AULA_SIP_EVENT_FINAL_RESPONSE);
  event.response.status_code = 401U;
  (void)deliver(&event);
  AULA_CHECK(state(endpoint) == AULA_CALL_TERMINAL_FAILURE);
  AULA_CHECK(endpoint->dialog == NULL && endpoint->media == NULL);
  AULA_CHECK(endpoint->status.last_error == AULA_STATUS_PERMISSION_DENIED);
  aula_endpoint_destroy(endpoint);
}

static aula_status peer_reinvites(const char *offer) {
  aula_sip_reinvite reinvite;
  aula_sip_event event;
  (void)memset(&event, 0, sizeof(event));
  event.kind = AULA_SIP_EVENT_REINVITE;
  event.transaction.handle = &reinvite_handle;
  event.transaction.role = AULA_SIP_TRANSACTION_ROLE_SERVER;
  event.transaction.method = AULA_SIP_METHOD_REINVITE;
  event.transaction.cseq_number = 7U;
  reinvite.offer_sdp = (aula_bytes){(const uint8_t *)offer, strlen(offer)};
  reinvite.request_transaction = event.transaction;
  event.reinvite = &reinvite;
  return deliver(&event);
}

/* The peer numbers the formats of its own offer. */
static void test_reinvite_with_another_payload_number(void) {
#define REINVITE_VIDEO(formats, maps) \
    "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n" \
    "m=video 50000 RTP/AVP " formats "\r\na=recvonly\r\n" maps \
    "m=audio 50002 RTP/AVP 0 101\r\na=recvonly\r\na=rtpmap:0 PCMU/8000\r\n" \
    "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\n"
#define REINVITE_MAP(number, mode) \
    "a=rtpmap:" number " H264/90000\r\n" \
    "a=fmtp:" number " packetization-mode=" mode ";profile-level-id=42c01f\r\n"
  static const char *const offers[] = {
      REINVITE_VIDEO("97", REINVITE_MAP("97", "1")),
      REINVITE_VIDEO("97 96", REINVITE_MAP("97", "1") REINVITE_MAP("96", "1")),
      REINVITE_VIDEO("96 97", REINVITE_MAP("96", "0") REINVITE_MAP("97", "1"))};
  size_t index;
  for (index = 0U; index < sizeof(offers) / sizeof(offers[0]); ++index) {
    aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
    aula_media_session_status status;
    establish(endpoint);
    AULA_CHECK_STATUS(peer_reinvites(offers[index]), AULA_STATUS_OK);
    AULA_CHECK(fake.answers == 1U && endpoint->reinvite_pending == 1);
    AULA_CHECK_STATUS(aula_media_session_get_status(endpoint->pending_media, &status),
                      AULA_STATUS_OK);
    AULA_CHECK(status.video_payload_type == 97U);
    aula_endpoint_destroy(endpoint);
  }
}

/* Video that the peer had turned off may not come back in clear. */
static void test_encrypted_video_stays_encrypted(void) {
#define REINVITE_AUDIO \
    "m=audio 50002 RTP/AVP 0 101\r\na=recvonly\r\na=rtpmap:0 PCMU/8000\r\n" \
    "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\n"
#define REINVITE_HEAD \
    "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
  static const char off[] = REINVITE_HEAD "m=video 0 RTP/AVP 97\r\n" REINVITE_AUDIO;
  static const char on[] =
      REINVITE_HEAD "m=video 50000 RTP/AVP 97\r\na=recvonly\r\n"
      REINVITE_MAP("97", "1") REINVITE_AUDIO;
  int encrypted;
  for (encrypted = 0; encrypted < 2; ++encrypted) {
    aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
    establish(endpoint);
    endpoint->video_was_encrypted = encrypted;
    (void)peer_reinvites(off);
    AULA_CHECK(fake.answers == 1U);
    endpoint_release_pending_media(endpoint);
    (void)peer_reinvites(on);
    AULA_CHECK(fake.answers == (encrypted != 0 ? 1U : 2U));
    AULA_CHECK(state(endpoint) == AULA_CALL_ESTABLISHED);
    aula_endpoint_destroy(endpoint);
  }
}

static void test_unacknowledged_reinvite_ends_the_call(void) {
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  aula_sip_reinvite reinvite;
  aula_sip_event event;
  establish(endpoint);
  (void)memset(&event, 0, sizeof(event));
  event.kind = AULA_SIP_EVENT_REINVITE;
  event.transaction.handle = &reinvite_handle;
  event.transaction.role = AULA_SIP_TRANSACTION_ROLE_SERVER;
  event.transaction.method = AULA_SIP_METHOD_REINVITE;
  event.transaction.cseq_number = 7U;
  reinvite.offer_sdp = (aula_bytes){(const uint8_t *)answer_sdp, strlen(answer_sdp)};
  reinvite.request_transaction = event.transaction;
  event.reinvite = &reinvite;
  AULA_CHECK_STATUS(deliver(&event), AULA_STATUS_OK);
  AULA_CHECK(fake.answers == 1U && endpoint->reinvite_pending == 1);
  AULA_CHECK(endpoint->reinvite_deadline_ns != 0U);
  endpoint->reinvite_deadline_ns = PAST;
  (void)poll_once(endpoint);
  AULA_CHECK(endpoint->reinvite_pending == 0 && endpoint->pending_media == NULL);
  AULA_CHECK(fake.byes == 1U && state(endpoint) == AULA_CALL_FAILED);
  aula_endpoint_destroy(endpoint);
}

static void test_settings_wait_for_the_redial(void) {
  static const char disable[] =
      "{\"revision\":1,\"profile\":\"private_lab\",\"media\":\"disabled\","
      "\"tls\":\"required\"}";
  aula_bytes request = {(const uint8_t *)disable, sizeof(disable) - 1U};
  uint8_t data[512];
  aula_mutable_bytes response = {data, sizeof(data), 0U};
  aula_endpoint *endpoint = open_endpoint("3", "pcmu", "");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  peer_answers(480U, NULL);
  AULA_CHECK(state(endpoint) == AULA_CALL_BACKING_OFF);
  AULA_CHECK_STATUS(endpoint_control_settings(endpoint, request, &response),
                    AULA_STATUS_STATE_ERROR);
  AULA_CHECK(endpoint->settings_revision == 1U);
  AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(endpoint_control_settings(endpoint, request, &response),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_PERMISSION_DENIED);
  aula_endpoint_destroy(endpoint);
  (void)unlink(settings_path);
}

/* Saved settings that the configuration does not allow. */
static void test_check_covers_the_saved_settings(void) {
  aula_config *config = NULL;
  /* Leaves a valid configuration file behind. */
  aula_endpoint_destroy(open_endpoint("3", "pcmu", ""));
  AULA_CHECK_STATUS(aula_config_load_file(config_path, &config), AULA_STATUS_OK);
  AULA_CHECK_STATUS(aula_endpoint_check_config(config), AULA_STATUS_OK);
  aula_config_destroy(config);
  config = NULL;
  AULA_CHECK(write_file(settings_path,
      "{\"revision\":2,\"profile\":\"zoom_direct\",\"media\":\"managed\","
      "\"tls\":\"required\"}"));
  AULA_CHECK_STATUS(aula_config_load_file(config_path, &config), AULA_STATUS_OK);
  AULA_CHECK_STATUS(aula_endpoint_check_config(config),
                    AULA_STATUS_CONFIGURATION_ERROR);
  aula_config_destroy(config);
  (void)unlink(settings_path);
}

static void test_preferred_codec_leads_the_offer(void) {
  static const char *const codecs[] = {"pcmu", "pcma"};
  static const char *const orders[] = {" 0 8 101\r\n", " 8 0 101\r\n"};
  size_t index;
  for (index = 0U; index < 2U; ++index) {
    aula_endpoint *endpoint = open_endpoint("0", codecs[index], "");
    const char *line;
    AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
    line = strstr(fake.offer, "m=audio ");
    AULA_CHECK(line != NULL);
    if (line != NULL) {
      line = strstr(line, "RTP/AVP");
      AULA_CHECK(line != NULL && strncmp(line + 7, orders[index],
                                         strlen(orders[index])) == 0);
    }
    aula_endpoint_destroy(endpoint);
  }
}

static void test_answer_over_the_sdp_limit(void) {
  aula_endpoint *endpoint = open_endpoint("0", "pcmu", "sdp_bytes = 200\n");
  AULA_CHECK_STATUS(dial(endpoint), AULA_STATUS_OK);
  peer_answers(200U, answer_sdp);
  AULA_CHECK(fake.acks == 1U && fake.byes == 1U);
  AULA_CHECK(state(endpoint) == AULA_CALL_FAILED);
  aula_endpoint_destroy(endpoint);
}

/* At log level "error" a failing call writes nothing. */
static void test_log_level_covers_diagnostics(void) {
  struct stat details;
  int saved;
  int output;
  aula_endpoint *endpoint = open_endpoint("0", "pcmu", "");
  (void)fflush(stderr);
  saved = dup(STDERR_FILENO);
  output = open(output_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  AULA_CHECK(saved >= 0 && output >= 0);
  if (saved < 0 || output < 0) exit(EXIT_FAILURE);
  (void)dup2(output, STDERR_FILENO);
  (void)dial(endpoint);
  peer_answers(200U, "v=0\r\nnonsense\r\n");
  peer_confirms_bye();
  (void)dial(endpoint);
  peer_answers(200U, answer_sdp);
  endpoint_media_failure(endpoint);
  aula_endpoint_destroy(endpoint);
  (void)fflush(stderr);
  AULA_CHECK(fstat(output, &details) == 0);
  (void)dup2(saved, STDERR_FILENO);
  (void)close(saved);
  (void)close(output);
  AULA_CHECK(details.st_size == 0);
}

static void test_renderer_ends_with_the_call(void) {
  aula_media_renderer renderer;
  aula_media_renderer_health health;
  aula_endpoint *endpoint;
  (void)memset(&renderer, 0, sizeof(renderer));
  AULA_CHECK_STATUS(aula_fake_renderer_create(
      AULA_MEDIA_RENDER_G711_RX | AULA_MEDIA_RENDER_H264_RX |
      AULA_MEDIA_RENDER_FAKE_AUDIO | AULA_MEDIA_RENDER_FAKE_HDMI, &renderer),
      AULA_STATUS_OK);
  test_renderer = &renderer;
  endpoint = open_endpoint("0", "pcmu", "");
  establish(endpoint);
  AULA_CHECK_STATUS(renderer.vtable->health(&renderer, &health), AULA_STATUS_OK);
  AULA_CHECK(health.reserved == 1);
  AULA_CHECK_STATUS(aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP),
                    AULA_STATUS_OK);
  AULA_CHECK_STATUS(renderer.vtable->health(&renderer, &health), AULA_STATUS_OK);
  AULA_CHECK(health.reserved == 0);
  peer_confirms_bye();
  aula_endpoint_destroy(endpoint);
  renderer.vtable->destroy(&renderer);
  test_renderer = NULL;
}

int main(void) {
  if (!make_directory()) {
    (void)fprintf(stderr, "test directory setup failed\n");
    return EXIT_FAILURE;
  }
  test_redials_are_limited();
  test_broken_media_stops_redialling();
  test_lasting_call_restores_the_redials();
  test_success_clears_the_last_error();
  test_hang_up_without_a_connection();
  test_failed_call_does_not_end_the_service();
  test_answer_crossing_a_hang_up();
  test_hang_up_waits_for_a_late_answer();
  test_answer_after_the_deadline();
  test_unconfirmed_hang_up_ends();
  test_hang_up_of_a_failed_call();
  test_failed_password_is_not_retried();
  test_reinvite_with_another_payload_number();
  test_encrypted_video_stays_encrypted();
  test_unacknowledged_reinvite_ends_the_call();
  test_settings_wait_for_the_redial();
  test_check_covers_the_saved_settings();
  test_preferred_codec_leads_the_offer();
  test_answer_over_the_sdp_limit();
  test_log_level_covers_diagnostics();
  test_renderer_ends_with_the_call();
  remove_directory();
  return aula_test_result("test_endpoint");
}
