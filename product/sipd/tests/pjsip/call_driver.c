/* Runs the endpoint with the real PJSIP driver for test_calls.py. It reads one
 * command per line from stdin (see run_command) and reports
 * every change on stdout in lines that start with "@ ". Everything else in its
 * output was written by the daemon code or by PJSIP. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "aula_sipd/endpoint.h"
#include "aula_sipd/media_renderer.h"
#include "aula_sipd/pjsip.h"
#include "aula_sipd/platform.h"
#include "core/endpoint_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pjsip.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static aula_status read_password(void *context,
                                 const aula_sip_digest_challenge *challenge,
                                 aula_mutable_bytes *out_response) {
  const char *path = (const char *)context;
  (void)challenge;
  return path[0] == '\0' ? AULA_STATUS_PERMISSION_DENIED
                         : aula_config_read_secret_file(path, out_response);
}

static void report(const char *text) {
  (void)printf("@ %s\n", text);
  (void)fflush(stdout);
}

static void report_changes(const aula_endpoint_status *status) {
  static const char *const registrations[] = {"disabled", "registering",
                                              "registered", "failed"};
  static char last[3][64];
  char now[3][64];
  size_t index;
  (void)snprintf(now[0], sizeof(now[0]), "state %s",
                 endpoint_call_state_name(status->call_state));
  (void)snprintf(now[1], sizeof(now[1]), "registration %s",
                 registrations[status->registration.state]);
  (void)snprintf(now[2], sizeof(now[2]), "error %d", (int)status->last_error);
  for (index = 0U; index < 3U; ++index) {
    if (strcmp(now[index], last[index]) == 0) continue;
    (void)memcpy(last[index], now[index], sizeof(last[index]));
    report(now[index]);
  }
}

static unsigned count_listeners(void) {
  unsigned count = 0U;
  int descriptor;
  for (descriptor = 0; descriptor < 256; ++descriptor) {
    int flags = fcntl(descriptor, F_GETFL);
    int accepted;
    if (flags < 0) continue;
    /* Only a listening socket can wait here. macOS has no SO_ACCEPTCONN. */
    (void)fcntl(descriptor, F_SETFL, flags | O_NONBLOCK);
    accepted = accept(descriptor, NULL, NULL);
    if (accepted >= 0 || errno == EAGAIN || errno == EWOULDBLOCK) ++count;
    if (accepted >= 0) (void)close(accepted);
    (void)fcntl(descriptor, F_SETFL, flags);
  }
  return count;
}

/* Returns 0 when the test wants the program to end. */
static int run_command(aula_endpoint *endpoint, aula_zoom_profile profile,
                       const char *command) {
  char text[64];
  aula_status status = AULA_STATUS_OK;
  if (strcmp(command, "quit") == 0) return 0;
  if (strcmp(command, "dial") == 0) {
    aula_zoom_dial_request request;
    (void)memset(&request, 0, sizeof(request));
    request.profile = profile;
    request.meeting_id = "123456789";
    status = aula_endpoint_originate(endpoint, &request);
  } else if (strcmp(command, "hangup") == 0) {
    status = aula_endpoint_command(endpoint, AULA_CONTROL_HANGUP);
  } else if (strcmp(command, "leave-proxy") == 0) {
    status = aula_sip_adapter_apply_policy(
        endpoint->adapter, AULA_ZOOM_PROFILE_PRIVATE_LAB, 1, AULA_TRANSPORT_TLS);
  } else if (strcmp(command, "join-proxy") == 0) {
    status = aula_sip_adapter_apply_policy(
        endpoint->adapter, AULA_ZOOM_PROFILE_PROXY_REGISTRATION, 1,
        AULA_TRANSPORT_TLS);
  } else if (strcmp(command, "video") == 0) {
    aula_endpoint_status now;
    status = aula_endpoint_get_status(endpoint, &now);
    report(status == AULA_STATUS_OK && now.video_direction != AULA_SDP_INACTIVE ?
           "video active" : "video inactive");
    return 1;
  } else if (strcmp(command, "listeners") == 0) {
    (void)snprintf(text, sizeof(text), "listeners %u", count_listeners());
    report(text);
    return 1;
  } else if (strcmp(command, "transactions") == 0) {
    (void)snprintf(text, sizeof(text), "transactions %u",
                   pjsip_tsx_layer_get_tsx_count());
    report(text);
    return 1;
  }
  (void)snprintf(text, sizeof(text), "done %s %d", command, (int)status);
  report(text);
  return 1;
}

static int read_commands(aula_endpoint *endpoint, aula_zoom_profile profile) {
  static char pending[256];
  static size_t used;
  ssize_t count = read(STDIN_FILENO, pending + used, sizeof(pending) - used - 1U);
  char *newline;
  if (count == 0) return 0;
  if (count > 0) used += (size_t)count;
  pending[used] = '\0';
  while ((newline = strchr(pending, '\n')) != NULL) {
    size_t consumed = (size_t)(newline - pending) + 1U;
    *newline = '\0';
    if (!run_command(endpoint, profile, pending)) return 0;
    used -= consumed;
    (void)memmove(pending, pending + consumed, used + 1U);
  }
  return 1;
}

int main(int argc, char **argv) {
  aula_config *config = NULL;
  aula_config_diagnostic diagnostic;
  const aula_config_view *view;
  aula_pjsip_driver_options driver_options;
  aula_sip_driver_config driver;
  aula_endpoint_options options;
  aula_media_renderer renderer;
  aula_endpoint *endpoint = NULL;
  aula_status status = AULA_STATUS_AGAIN;
  char text[64];
  int plain_media = argc == 3 && strcmp(argv[2], "plain-media") == 0;
  if ((argc != 2 && plain_media == 0) ||
      aula_config_load_file_diagnosed(argv[1], &config, &diagnostic) !=
          AULA_STATUS_OK) {
    (void)fprintf(stderr, "configuration refused\n");
    return 2;
  }
  view = aula_config_get_view(config);
  /* zoom_proxy asks for encrypted media, which this build does not have. */
  if (plain_media != 0)
    ((aula_config_view *)view)->media_security_policy = PLAIN_COMPAT;
  (void)memset(&driver_options, 0, sizeof(driver_options));
  (void)memset(&options, 0, sizeof(options));
  (void)memset(&renderer, 0, sizeof(renderer));
  driver_options.profile = strcmp(view->sip_profile, "zoom_proxy") == 0
      ? AULA_ZOOM_PROFILE_PROXY_REGISTRATION : AULA_ZOOM_PROFILE_PRIVATE_LAB;
  driver_options.registrar_uri =
      view->sip_registrar_uri[0] == '\0' ? NULL : view->sip_registrar_uri;
  driver_options.local_uri = view->sip_uri;
  driver_options.tls_ca_file = view->tls_ca_file[0] == '\0' ? NULL : view->tls_ca_file;
  driver_options.bind_address = view->media_bind_address;
  options.sip_driver = &driver;
  options.credential_provider = read_password;
  options.credential_context = (void *)view->auth_secret_file;
  options.renderer = &renderer;
  if (aula_pjsip_driver_configure(&driver_options, &driver) != AULA_STATUS_OK ||
      aula_fake_renderer_create(
          AULA_MEDIA_RENDER_G711_RX | AULA_MEDIA_RENDER_H264_RX |
          AULA_MEDIA_RENDER_FAKE_AUDIO | AULA_MEDIA_RENDER_FAKE_HDMI,
          &renderer) != AULA_STATUS_OK ||
      aula_endpoint_create(config, &options, &endpoint) != AULA_STATUS_OK) {
    (void)fprintf(stderr, "endpoint creation failed\n");
    return 3;
  }
  (void)fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
  report("up");
  while (read_commands(endpoint, driver_options.profile)) {
    aula_endpoint_status now_status;
    uint64_t now;
    if (aula_platform_monotonic_now(&now) != AULA_STATUS_OK) break;
    status = aula_endpoint_poll(endpoint, (aula_deadline){now + UINT64_C(20000000)});
    if (aula_endpoint_get_status(endpoint, &now_status) == AULA_STATUS_OK)
      report_changes(&now_status);
    /* The daemon's main loop ends on these results. */
    if (status != AULA_STATUS_OK && status != AULA_STATUS_AGAIN) break;
  }
  (void)snprintf(text, sizeof(text), "end %d", (int)status);
  report(text);
  aula_endpoint_destroy(endpoint);
  renderer.vtable->destroy(&renderer);
  aula_config_destroy(config);
  report("clean");
  return 0;
}
