/* The parts of the native driver in the order in which they need each other.
 * They stay one translation unit so that no PJSIP type leaves pjsip.c. */
#include "pjsip_diagnostics.inc"
#include "pjsip_transport_callbacks.inc"
#include "pjsip_transport_routing.inc"
#include "pjsip_digest.inc"
#include "pjsip_transport_dialog.inc"
#include "pjsip_fallback.inc"
#include "pjsip_events.inc"
#include "pjsip_registration.inc"
