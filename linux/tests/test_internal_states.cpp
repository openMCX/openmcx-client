//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCPTT client's internal states and cached data that no capture shows (the class C items of the
// conformance suite's docs/mcptt/STEP4_UNVERIFIED.csv): the emergency private call states on a release, the priority
// ad hoc group call states on the final response and on the re-INVITE within the pre-established session, the
// security related information of an ad hoc group call over the session, and the ambient listening cache. Each check
// runs the rule the client's code path calls (src/client/core/client_rules.hpp) and asserts what the cited item of the
// specification requires, read from the specification's text.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19).

#include "client_rules.hpp"

#include <cstdio>
#include <optional>
#include <string>

namespace {

int failures = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
void check(bool ok, const char *what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what);
}

using mcx::client_rules::AdhocPriorityStates;
using mcx::client_rules::PrivatePriorityStates;

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.18: "Upon receiving a request to release the MCPTT session when an MCPTT emergency private
// call is in-progress or is in the process of being established: 1) if the MCPTT emergency private call state is set
// to "MEPC 2: emergency-call-requested": a) [...] "MEPC 1: emergency-pc-capable"; b) if [...] "MEPP 4: confirm-pending"
// [...] "MEPP 1: no-emergency"; and c) if [...] "MPEA 2: emergency-alert-confirm-pending" [...] "MPEA 1: no-alert"."
// Client::clear_call_state runs private_priority_released on every release of the call (on demand or within the
// pre-established session, the clause's NOTE).
void test_emergency_private_call_release() {
  using mcx::client_rules::private_priority_released;
  // The states of an emergency private call request with an alert (clause 6.2.8.3.2): MEPC 2, MEPP 4, MPEA 2.
  const PrivatePriorityStates requested{2, 4, 2};
  const auto released = private_priority_released(requested);
  // TS 24.379 6.2.8.1.18 1)a)
  check(released.mepc == 1, "TS 24.379 6.2.8.1.18 1)a): MEPC 2 -> MEPC 1: emergency-pc-capable");
  // TS 24.379 6.2.8.1.18 1)b)
  check(released.mepp == 1, "TS 24.379 6.2.8.1.18 1)b): MEPP 4: confirm-pending -> MEPP 1: no-emergency");
  // TS 24.379 6.2.8.1.18 1)c)
  check(released.mpea == 1, "TS 24.379 6.2.8.1.18 1)c): MPEA 2: emergency-alert-confirm-pending -> MPEA 1: no-alert");
  // A request without an alert (MPEA 1) and one whose MEPP is not confirm-pending: the same end states.
  check(private_priority_released({2, 4, 1}) == PrivatePriorityStates{},
        "TS 24.379 6.2.8.1.18 1)a), b) without an alert: MEPC 1, MEPP 1, MPEA 1 kept");
  check(private_priority_released({2, 1, 1}).mepc == 1, "TS 24.379 6.2.8.1.18 1)a) whatever the MEPP state");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.22: "On receiving a SIP 2xx response to a SIP request for a priority adhoc group call [...]
// 1) if [...] "MEAGC 2: emergency-call-requested": a) shall set [...] "MEAG 2: in-progress" if it was not already set;
// b) shall set [...] "MEAGC 3: emergency-call-granted"; and c) shall set [...] "MIAGC 1: imminent-peril-gc-capable" and
// [...] "MIAG 1: no-imminent-peril"; or 2) if [...] "MIAGC 2: imminent-peril-call-requested": a) [...] "MIAGC 3:
// imminent-peril-call-granted"; and b) [...] "MIAG 2: in-progress"." The client runs adhoc_priority_granted on the 2xx
// of its on-demand ad hoc INVITE (Client::adhoc_call), after adhoc_priority_requested on the request.
void test_adhoc_priority_granted() {
  using namespace mcx::client_rules;
  // The emergency request (clause 6.2.8.1.21 3), 4)): MEAGC 2, MEAG 4.
  const auto emergency = adhoc_priority_requested({}, "emergency");
  check(emergency.meagc == 2 && emergency.meag == 4, "6.2.8.1.21 3), 4): the request sets MEAGC 2, MEAG 4");
  auto s = adhoc_priority_granted(emergency);
  // TS 24.379 6.2.8.1.22 1)a)
  check(s.meag == 2, "TS 24.379 6.2.8.1.22 1)a): MEAG 2: in-progress");
  // TS 24.379 6.2.8.1.22 1)a) "if it was not already set": a group already in progress stays MEAG 2.
  check(adhoc_priority_granted({2, 2, 1, 1}).meag == 2, "TS 24.379 6.2.8.1.22 1)a): MEAG 2 already set, kept");
  // TS 24.379 6.2.8.1.22 1)b)
  check(s.meagc == 3, "TS 24.379 6.2.8.1.22 1)b): MEAGC 3: emergency-call-granted");
  // TS 24.379 6.2.8.1.22 1)c): the imminent peril states back to their initial values, whatever they were.
  check(s.miagc == 1 && s.miag == 1, "TS 24.379 6.2.8.1.22 1)c): MIAGC 1, MIAG 1");
  s = adhoc_priority_granted({2, 4, 3, 2});
  check(s.miagc == 1 && s.miag == 1, "TS 24.379 6.2.8.1.22 1)c): MIAGC 3 and MIAG 2 -> MIAGC 1, MIAG 1");
  // TS 24.379 6.2.8.1.22 2)a), b)
  const auto imminent = adhoc_priority_requested({}, "imminent");
  s = adhoc_priority_granted(imminent);
  check(s.miagc == 3, "TS 24.379 6.2.8.1.22 2)a): MIAGC 3: imminent-peril-call-granted");
  check(s.miag == 2, "TS 24.379 6.2.8.1.22 2)b): MIAG 2: in-progress");
  check(s.meagc == 1 && s.meag == 1, "TS 24.379 6.2.8.1.22 2): the emergency states untouched");
  // Neither requested: a 2xx to a normal ad hoc call changes nothing.
  check(adhoc_priority_granted({}) == AdhocPriorityStates{}, "6.2.8.1.22: no priority request, no change");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.23: "Upon receiving a SIP 4xx response, SIP 5xx response or a SIP 6xx response to a SIP
// request for a priority adhoc group call the MCPTT client: 1) if [...] "MEAGC 2: emergency-call-requested": a) shall
// set [...] "MEAGC 1: emergency-gc-capable"; and b) if [...] "MEAG 4: confirm-pending", shall set [...] "MEAG 1:
// no-emergency"; or 2) if [...] "MIAGC 2: imminent-peril-call-requested": a) if [...] "MIAG 1: confirm-pending" (the
// confirm-pending state is MIAG 4, annex G.18), shall set [...] "MIAG 1: no-imminent-peril"; and b) shall set [...]
// "MIAGC 1: imminent-peril-gc-capable"." The client runs adhoc_priority_refused on a 4xx to 6xx to its ad hoc INVITE
// and to its ad hoc REFER over the pre-established session (clause 17.2.2.2.1, 4xx-6xx step 2).
void test_adhoc_priority_refused() {
  using namespace mcx::client_rules;
  const auto emergency = adhoc_priority_requested({}, "emergency");
  auto s = adhoc_priority_refused(emergency);
  // TS 24.379 6.2.8.1.23 1)a)
  check(s.meagc == 1, "TS 24.379 6.2.8.1.23 1)a): MEAGC 1: emergency-gc-capable");
  // TS 24.379 6.2.8.1.23 1)b)
  check(s.meag == 1, "TS 24.379 6.2.8.1.23 1)b): MEAG 4: confirm-pending -> MEAG 1: no-emergency");
  // TS 24.379 6.2.8.1.23 1)b) only from confirm-pending: a group already in progress stays MEAG 2.
  s = adhoc_priority_refused({2, 2, 1, 1});
  check(s.meagc == 1 && s.meag == 2, "TS 24.379 6.2.8.1.23 1)b): MEAG 2: in-progress kept");
  const auto imminent = adhoc_priority_requested({}, "imminent");
  check(imminent.miagc == 2 && imminent.miag == 4, "6.2.8.1.25 1)b), c): the request sets MIAGC 2, MIAG 4");
  s = adhoc_priority_refused(imminent);
  // TS 24.379 6.2.8.1.23 2)a)
  check(s.miag == 1, "TS 24.379 6.2.8.1.23 2)a): MIAG 4: confirm-pending -> MIAG 1: no-imminent-peril");
  // TS 24.379 6.2.8.1.23 2)a) only from confirm-pending
  check(adhoc_priority_refused({1, 1, 2, 2}).miag == 2, "TS 24.379 6.2.8.1.23 2)a): MIAG 2: in-progress kept");
  // TS 24.379 6.2.8.1.23 2)b)
  check(s.miagc == 1, "TS 24.379 6.2.8.1.23 2)b): MIAGC 1: imminent-peril-gc-capable");
  // TS 24.379 6.2.8.1.23 2)b) with 6.2.8.1.25 1): back in "MIAGC 1" (and "MEAG 1"), a new imminent peril request by
  // the user is one again: MIAGC 2, MIAG 4 (and its INVITE carries <imminentperil-ind> "true", 6.2.8.1.25 1)a)).
  s = adhoc_priority_requested(s, "imminent");
  check(s.miagc == 2 && s.miag == 4, "TS 24.379 6.2.8.1.23 2)b): the retried request finds MIAGC 1 (6.2.8.1.25 1))");
  check(adhoc_priority_refused({}) == AdhocPriorityStates{}, "6.2.8.1.23: no priority request, no change");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.25: "When the MCPTT client receives a request from the MCPTT user to originate an MCPTT
// imminent peril adhoc group call, and this is an authorised request [...] 1) if [...] "MIAGC 1:
// imminent-peril-gc-capable" and [...] "MEAG 1: no-emergency": [...] b) shall set [...] "MIAGC 2:
// imminent-peril-call-requested" state; c) shall set [...] "MIAG 4: confirm-pending"". Client::adhoc_call runs
// adhoc_priority_requested on the user's request, on demand and over the pre-established session.
void test_adhoc_imminent_peril_request() {
  using mcx::client_rules::adhoc_priority_requested;
  const auto s = adhoc_priority_requested({}, "imminent");
  // TS 24.379 6.2.8.1.25 1)b)
  check(s.miagc == 2, "TS 24.379 6.2.8.1.25 1)b): MIAGC 2: imminent-peril-call-requested");
  // TS 24.379 6.2.8.1.25 1)c)
  check(s.miag == 4, "TS 24.379 6.2.8.1.25 1)c): MIAG 4: confirm-pending");
  check(s.meagc == 1 && s.meag == 1, "TS 24.379 6.2.8.1.25 1): the emergency states untouched");
  // TS 24.379 6.2.8.1.25 1)b), c) only "if MIAGC 1 [...] and MEAG 1": not with the group in an emergency, nor with an
  // imminent peril call already requested or granted.
  check(adhoc_priority_requested({3, 2, 1, 1}, "imminent") == AdhocPriorityStates({3, 2, 1, 1}),
        "TS 24.379 6.2.8.1.25 1)b), c): MEAG 2: in-progress: no change");
  check(adhoc_priority_requested({1, 1, 3, 2}, "imminent") == AdhocPriorityStates({1, 1, 3, 2}),
        "TS 24.379 6.2.8.1.25 1)b), c): MIAGC 3: granted: no change");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1, on the re-INVITE: "On receiving a SIP re-INVITE request within the pre-established
// session targeted by the sent SIP REFER request, and if the sent SIP REFER request was a request for an MCPTT
// emergency adhoc group call or an MCPTT imminent peril adhoc group call, the MCPTT client: 1) shall perform the
// actions specified in clause 6.2.8.1.26; 2) shall check if a Resource-Priority header field is included in the
// incoming SIP re-INVITE request and may perform further actions outside the scope of this specification [...]".
// Clause 6.2.8.1.26 2): "if [...] "MIAGC 2: imminent-peril-call-requested: [...] b) if the SIP re-INVITE request
// contains <imminentperil-ind> element set to a value of "false" and an <adhoc-emergency-ind> element set to a value of
// "true", shall set the MCPTT emergency adhoc group state of the adhoc group to "MEAG 2: in-progress"" (the NOTE: the
// imminent peril request denied, the user takes part at the emergency level). Client::pre_session_request runs
// adhoc_priority_reinvite on every re-INVITE within the session during the ad hoc group call.
void test_adhoc_pre_session_reinvite() {
  using namespace mcx::client_rules;
  const auto imminent = adhoc_priority_requested({}, "imminent");
  // TS 24.379 6.2.8.1.26 2)b)
  auto r = adhoc_priority_reinvite(imminent, "imminent", true, false, "mcpttp.12");
  check(r.states.meag == 2, "TS 24.379 6.2.8.1.26 2)b): <imminentperil-ind> false, <adhoc-emergency-ind> true: MEAG 2");
  check(r.states.miagc != 3, "TS 24.379 6.2.8.1.26 2)b): the imminent peril call is not granted (2)a) not applied)");
  check(r.priority == "emergency", "TS 24.379 6.2.8.1.26 2)b) NOTE: the call goes on at the emergency level");
  // TS 24.379 6.2.8.1.26 2)b) needs both indications: <imminentperil-ind> "false" alone sets no MEAG 2.
  r = adhoc_priority_reinvite(imminent, "imminent", std::nullopt, false, "");
  check(r.states.meag == 1 && r.priority == "imminent",
        "TS 24.379 6.2.8.1.26 2)b): no <adhoc-emergency-ind>: no MEAG 2");
  r = adhoc_priority_reinvite(imminent, "imminent", false, false, "");
  check(r.states.meag == 1, "TS 24.379 6.2.8.1.26 2)b): <adhoc-emergency-ind> false: no MEAG 2");
  // TS 24.379 6.2.8.1.26 2)b) applies only "if [...] MIAGC 2": an emergency request is clause 6.2.8.1.26 1).
  r = adhoc_priority_reinvite(adhoc_priority_requested({}, "emergency"), "emergency", true, false, "");
  check(r.states.meagc == 2 && r.states.meag == 4, "TS 24.379 6.2.8.1.26 2)b): not for an emergency request");
  // TS 24.379 17.2.2.2.1 2) (re-INVITE): the Resource-Priority checked for, found or not.
  r = adhoc_priority_reinvite(imminent, "imminent", std::nullopt, std::nullopt, "mcpttp.13");
  check(r.resource_priority == std::optional<std::string>("mcpttp.13"),
        "TS 24.379 17.2.2.2.1 2): the re-INVITE's Resource-Priority found");
  r = adhoc_priority_reinvite(adhoc_priority_requested({}, "emergency"), "emergency", std::nullopt, std::nullopt, "");
  check(!r.resource_priority, "TS 24.379 17.2.2.2.1 2): a re-INVITE without Resource-Priority: none found");
  check(r.states.meagc == 3 && r.states.meag == 2, "TS 24.379 17.2.2.2.1 1) with 6.2.8.1.26 1)a): granted");
  // A normal ad hoc call: no state change (clause 6.2.8.1.26 is for priority requests); the check is made all the same.
  r = adhoc_priority_reinvite({}, "normal", true, true, "mcpttp.8");
  check(r.states == AdhocPriorityStates{} && r.priority == "normal" && r.resource_priority,
        "17.2.2.2.1: a normal ad hoc call's re-INVITE: states unchanged");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1, on the 2xx: "On receiving a final SIP 2xx response to the SIP REFER request, the MCPTT
// client: [...] 2) if the <preconfigured-group-id> element received in the application/vnd.3gpp.mcptt-info+xml MIME
// body, shall use the security related information from the group configuration associated with the received
// preconfigured group identity" (TS 33.180 clause 5.7: the GMK of that group). Client::adhoc_pre_session_key picks the
// group with adhoc_key_group on the REFER's 2xx (setup, and rejoin by clause 17.2.5.2.1) and selects its GMK.
void test_adhoc_pre_session_security() {
  using mcx::client_rules::adhoc_key_group;
  // TS 24.379 17.2.2.2.1 2): the received preconfigured group is the one whose security related information is used.
  check(adhoc_key_group("sip:adhoc-security@mcx.test", "") == "sip:adhoc-security@mcx.test",
        "TS 24.379 17.2.2.2.1 2): the received <preconfigured-group-id>'s group");
  // TS 24.379 17.2.2.2.1 2) on a rejoin's 2xx (17.2.5.2.1): a newly received group replaces the one kept.
  check(adhoc_key_group("sip:new@mcx.test", "sip:old@mcx.test") == "sip:new@mcx.test",
        "TS 24.379 17.2.2.2.1 2): the received group, not the one that keyed the call before");
  // Without the element nothing is received: no group of its own (the call is keyed with nothing new).
  check(adhoc_key_group("", "").empty(), "17.2.2.2.1 2): no <preconfigured-group-id>, no group");
  // The ordering of the Connect and the 2xx: the group is in use once both are in (TS 24.380 clause 9.2.2.3.5).
  mcx::client_rules::AdhocPreSessionSetup setup;
  check(!mcx::client_rules::adhoc_setup_connected(setup) && mcx::client_rules::adhoc_setup_answered(setup),
        "17.2.2.2.1 2xx steps 1), 2): checked on the later of the Connect and the 2xx");
}

//------------------------------------------------------------------------------
// The cached ambient listening call data of Client::AmbientCall (TS 24.379 clause 11.1.6.2): its dialog, type and role.
struct AmbientCache {
  std::string dialog, type, role;
};

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.2.5: "Upon receiving an interaction with the media plane indicating release of the ambient
// listening call but preservation of the pre-established session [...] the MCPTT client: 1) if the cached ambient
// listening client role is equal to "listened-to MCPTT user", shall provide no indication that an ambient listening
// call has been terminated; 2) if [...] "listening MCPTT user", may provide an indication [...]; and 3) shall clear the
// cache of the data stored as: a) ambient listening client role; and b) ambient listening type." The Disconnect of the
// call over the session (TS 24.380 clause 9.2.2) ends it in Client::call_state, which runs ambient_call_ended and
// ambient_end_indicated on the call's "pre-call-..." identifier.
void test_ambient_pre_session_release() {
  using mcx::client_rules::ambient_call_ended;
  using mcx::client_rules::ambient_end_indicated;
  std::optional<AmbientCache> cache = AmbientCache{"pre-call-1", "remote-init", "listening"};
  // Another call's end leaves the cache.
  check(!ambient_call_ended(cache, "pre-call-2") && cache && cache->role == "listening",
        "11.1.6.2.2.5: another call's release keeps the ambient listening cache");
  const auto ended = ambient_call_ended(cache, "pre-call-1");
  check(ended && ended->role == "listening" && ended->type == "remote-init", "11.1.6.2.2.5: the ended call's data");
  // TS 24.379 11.1.6.2.2.5 3)a)
  check(!cache, "TS 24.379 11.1.6.2.2.5 3)a): the cached ambient listening client role cleared");
  // TS 24.379 11.1.6.2.2.5 3)b)
  check(!cache, "TS 24.379 11.1.6.2.2.5 3)b): the cached ambient listening type cleared");
  // The listened-to side, local-init: the same clearing.
  cache = AmbientCache{"pre-call-3", "local-init", "listened-to"};
  const auto listened_to = ambient_call_ended(cache, "pre-call-3");
  check(listened_to && !cache, "TS 24.379 11.1.6.2.2.5 3)a), b): cleared for the listened-to MCPTT user too");
  // TS 24.379 11.1.6.2.2.5 1): which end event the client raises (the MMI shows "ambient_call_terminated" only).
  check(!ambient_end_indicated(listened_to->role), "TS 24.379 11.1.6.2.2.5 1): listened-to: no indication");
  // TS 24.379 11.1.6.2.2.5 2)
  check(ambient_end_indicated(ended->role), "TS 24.379 11.1.6.2.2.5 2): listening: the user may be told");
  check(!ambient_call_ended(cache, "pre-call-3"), "11.1.6.2.2.5 3): nothing left to clear");
}

} // namespace

int main() {
  test_emergency_private_call_release();
  test_adhoc_priority_granted();
  test_adhoc_priority_refused();
  test_adhoc_imminent_peril_request();
  test_adhoc_pre_session_reinvite();
  test_adhoc_pre_session_security();
  test_ambient_pre_session_release();
  if (failures) std::fprintf(stderr, "%d check(s) failed\n", failures);
  return failures ? 1 : 0;
}
