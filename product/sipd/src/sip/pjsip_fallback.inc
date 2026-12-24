/* A private_lab peer that does not answer an INVITE over UDP gets one new
 * call over TCP: when the INVITE fails, or halfway to its deadline. */
static int pjsip_fallback_is_possible(const aula_pjsip_instance *instance,
                                      const aula_pjsip_dialog *dialog) {
  return instance->configuration->profile == AULA_ZOOM_PROFILE_PRIVATE_LAB &&
         instance->allow_tcp_fallback != 0 &&
         dialog->peer.transport == AULA_TRANSPORT_UDP &&
         dialog->fallback_at_ns != 0U;
}

static void pjsip_plan_fallback(aula_pjsip_instance *instance,
                                aula_pjsip_dialog *dialog,
                                aula_deadline deadline) {
  uint64_t now;
  dialog->fallback_at_ns = 1U;
  if (!pjsip_fallback_is_possible(instance, dialog) ||
      aula_platform_monotonic_now(&now) != AULA_STATUS_OK) {
    dialog->fallback_at_ns = 0U;
    return;
  }
  dialog->fallback_at_ns = deadline.monotonic_ns <= now ? now + 1U :
      now + (deadline.monotonic_ns - now) / 2U;
}

static aula_status pjsip_authorize_fallback(aula_pjsip_instance *instance,
                                            aula_pjsip_dialog *dialog,
                                            const aula_sip_transport_info *peer,
                                            uint32_t cseq) {
  aula_sip_event event;
  aula_sip_dialog_update update;
  (void)memset(&event, 0, sizeof(event));
  (void)memset(&update, 0, sizeof(update));
  event.kind = AULA_SIP_EVENT_TRANSPORT_FALLBACK;
  event.transport = *peer;
  /* The adapter expects the answers to the new INVITE under this CSeq. */
  update.local_cseq = cseq;
  event.dialog_update = &update;
  return pjsip_emit_event(instance, dialog, &event);
}

/* May free the dialog. */
static void pjsip_fall_back_to_tcp(aula_pjsip_instance *instance,
                                   aula_pjsip_dialog *dialog) {
  aula_sip_transport_info peer = dialog->peer;
  uint32_t cseq = (uint32_t)dialog->dialog->local.cseq;
  aula_status status;
  peer.transport = AULA_TRANSPORT_TCP;
  /* Only one attempt, whether it is refused or fails. */
  dialog->fallback_at_ns = 0U;
  status = pjsip_authorize_fallback(instance, dialog, &peer, cseq);
  if (status == AULA_STATUS_OK) {
    pjsip_release_native_call(instance, dialog);
    dialog->peer = peer;
    status = pjsip_start_native_call(instance, dialog, cseq);
  } else if (dialog->invite != NULL) {
    return; /* The INVITE over UDP is still waiting for an answer. */
  } else {
    cseq = dialog->initial_invite_number;
  }
  if (status == AULA_STATUS_OK) return;
  pjsip_log_failure("fallback", (int)status, 0);
  pjsip_emit_transaction_failure(instance, dialog, dialog,
                                 AULA_SIP_METHOD_INVITE, cseq,
                                 AULA_SIP_EVENT_TRANSPORT_ERROR,
                                 "transport_failure");
}

static void pjsip_run_due_fallbacks(aula_pjsip_instance *instance,
                                    uint64_t now) {
  aula_pjsip_dialog *dialog = instance->guard_head;
  while (dialog != NULL) {
    if (dialog->fallback_at_ns == 0U || now < dialog->fallback_at_ns) {
      dialog = dialog->guard_next;
      continue;
    }
    pjsip_fall_back_to_tcp(instance, dialog);
    dialog = instance->guard_head;
  }
}
