//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCPTT client's emergency and imminent peril group states and its emergency alert states (TS 24.379
// clauses 6.2.8.1, 10.1.1.2.1.3 to 10.1.1.2.1.5, 10.1.2.2.1.3 to 10.1.2.2.1.5, 10.1.6.2, 12.1.1 and 12.1A.1): the
// Client driven in-process (tests/client_harness.hpp) as each cited item says, a user request, a received request or
// the response to a request it sent, and the state the item requires asserted. The expected values are read from the
// specification's text.
//
// How the client keeps the annex G states (read from src/client to know where to look, not what to expect):
//   MES  (annex G.1)  emergency_state_;
//   MEG  (annex G.3)  emergency_ of the live group (the selected group, or the call's monitored group): true is
//                     "MEG 2: in-progress"; the client has no separate "MEG 3: cancel-pending" / "MEG 4:
//                     confirm-pending": while a request is outstanding (priority_pending_, or the INVITE unanswered)
//                     the group stays in its previous state, which is asserted as "not MEG 2" (MEG 4) or "not yet
//                     MEG 1, the cancel pending" (MEG 3);
//   MIG  (annex G.6)  imminent_ of the live group, and imminent_group_states_[group] (the MIG name, where the client
//                     records it);
//   MEA  (annex G.5)  own_alert_initiated_ ("MEA 3"), alert_pending_ "start" / "call" ("MEA 2") and "cancel"
//                     ("MEA 4"); neither: "MEA 1";
//   AH-MEA (G.20)     ah_mea_;
//   MEGC (G.4)        emergency_call_granted_ ("MEGC 3"), this client's emergency request outstanding ("MEGC 2"),
//                     neither ("MEGC 1"): megc1(), megc3() below;
//   MIGC (G.7)        no member: read through the call's imminent peril state and the requests pending (migc1(),
//                     migc3() below).
//
// Specifications: TS 24.379 V19.7.0 (Rel-19).

#include "client_harness.hpp"

namespace {

using harness::check;
using mcx::McpttInfo;

const std::string me = "sip:alice.mcptt@mcx.test", other = "sip:bob.mcptt@mcx.test", group = "sip:operations@mcx.test",
                  psi = "sip:mcptt@mcx.test", client_id = "urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c";

//------------------------------------------------------------------------------
// A client signed in and affiliated to its group (group calls allowed on it), idle.
std::unique_ptr<mcx::Client> group_client() {
  auto c = harness::client();
  c->authorized_ = c->affiliated_ = c->registered_ = true;
  c->preconfigured_use_only_[group] = false;
  return c;
}

//------------------------------------------------------------------------------
// The client in an active group call of [type] on its group (its dialog "call-1").
void make_active(mcx::Client &c, const char *type = "prearranged") {
  c.dialog_ = "call-1";
  c.remote_ = c.local_;
  c.status_["call_state"] = "active";
  c.call_type_ = type;
}

//------------------------------------------------------------------------------
// A request from the participating function (trusted core, P-Asserted-Identity its PSI) with an MCPTT-Info body.
mcx::SipMessage request(const char *method, const McpttInfo &info, const std::string &dialog = {}) {
  mcx::SipMessage m;
  m.method = method;
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = psi;
  m.to_uri = "sip:alice@mcx.test";
  m.dialog_id = dialog;
  m.source_address = "127.0.0.1";
  m.headers = {{"P-Asserted-Identity", "<" + psi + ">"}};
  if (std::string_view(method) == "INFO") m.headers.push_back({"Info-Package", "g.3gpp.mcptt-info"});
  m.content_type = mcx::mcptt_mime;
  m.body = mcx::mcptt_info_xml(info);
  m.parts = {{m.content_type, m.body}};
  return m;
}

// A notice to this user about its group (clause 12.1.1.3 / 10.1.6.2.2): <mcptt-request-uri> this user,
// <mcptt-calling-group-id> the group, <mcptt-calling-user-id> the user it is about.
McpttInfo group_notice(const std::string &calling_user = other) {
  McpttInfo info;
  info.request_uri = me;
  info.calling_group = group;
  info.calling_user = calling_user;
  return info;
}

mcx::SipResponse warning_149() {
  return harness::response(200, {{"Warning", "399 mcx.test \"149 SIP INFO request pending\""}});
}

bool mea1(const mcx::Client &c) { return !c.own_alert_initiated_ && c.alert_pending_.empty(); }
bool mea2(const mcx::Client &c) {
  return !c.own_alert_initiated_ && (c.alert_pending_ == "call" || c.alert_pending_ == "start");
}
bool mea3(const mcx::Client &c) { return c.own_alert_initiated_ && c.alert_pending_.empty(); }
bool mig(const mcx::Client &c, int n) {
  const auto state = c.imminent_group_states_.value(group, std::string{});
  return state.starts_with("MIG " + std::to_string(n));
}

// The group call states of annex G.4 (MEGC) and G.7 (MIGC), read as the client keeps them: "MEGC 3:
// emergency-call-granted" is emergency_call_granted_ (this client's emergency group call request granted); "MEGC 2:
// emergency-call-requested" its emergency request outstanding (its REFER awaiting the re-INVITE, pre_refer_priority_
// "emergency", or an in-call request pending); "MEGC 1: emergency-gc-capable" neither. MIGC has no member: "MIGC 1:
// imminent-peril-gc-capable" is no imminent peril request of this client's outstanding and no imminent peril call of
// its own in progress (the precedent of test_group_states.cpp); "MIGC 3" the imminent peril call granted, nothing
// pending.
bool megc1(const mcx::Client &c) {
  return !c.emergency_call_granted_ && c.pre_refer_priority_ != "emergency" && !c.priority_pending_;
}

bool megc3(const mcx::Client &c) { return c.emergency_call_granted_ && !c.priority_pending_; }

bool migc1(const mcx::Client &c) {
  return (c.dialog_.empty() || !c.imminent_) && c.pre_refer_priority_ != "imminent" && !c.priority_pending_;
}

bool migc3(const mcx::Client &c) {
  return !c.dialog_.empty() && c.imminent_ && c.pre_refer_priority_.empty() && !c.priority_pending_;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.1 (the request for an emergency group call) and clause 6.2.8.1.4 1) (its 2xx): 3) 1) "shall
// set the MCPTT emergency state"; 3) 5) "if the MCPTT client emergency group state of the group is set to a value other
// than "MEG 2: in-progress" shall set [...] "MEG 4: confirm-pending""; on the 2xx, 1) a) "MEG 2: in-progress" if not
// already set, 1) b) from "MEA 2" without warning 149 "MEA 3: emergency-alert-initiated", 1) d) "MIGC 1" and "MIG 1:
// no-imminent-peril".
void test_emergency_group_call_request_granted() {
  auto c = group_client();
  c->group_call_command("call emergency alert");
  check(mcx::fake_sip::count("INVITE") == 1, "6.2.8.1.1: the emergency group call INVITE is sent");
  // TS 24.379 6.2.8.1.1 3)1)
  check(c->emergency_state_, "TS 24.379 6.2.8.1.1 p3 1): the MCPTT emergency state is set");
  // TS 24.379 6.2.8.1.1 3)5): MEG 4, not yet MEG 2 (the client's MEG 4 is the group not in progress before the 2xx).
  check(!c->emergency_, "TS 24.379 6.2.8.1.1 p3 5): MEG 4: confirm-pending (not MEG 2 before the 2xx)");
  // TS 24.379 6.2.8.1.1 3) with clause 6.2.8.1.4 1)b): the alert with the call is "MEA 2: confirm-pending".
  check(mea2(*c), "6.2.8.1.1 3)b): the alert requested with the call is MEA 2: emergency-alert-confirm-pending");
  c->imminent_ = true; // the group was in an imminent peril state; the emergency call takes over
  c->imminent_group_states_[group] = "MIG 2: in-progress";
  harness::answer_last("INVITE", harness::response(200));
  // TS 24.379 6.2.8.1.4 1)a)
  check(c->emergency_, "TS 24.379 6.2.8.1.4 1)a): MEG 2: in-progress on the 2xx");
  // TS 24.379 6.2.8.1.4 1)b)
  check(mea3(*c), "TS 24.379 6.2.8.1.4 1)b): MEA 2 -> MEA 3: emergency-alert-initiated (2xx without warning 149)");
  // TS 24.379 6.2.8.1.4 1)d)
  check(!c->imminent_ && mig(*c, 1), "TS 24.379 6.2.8.1.4 1)d): MIG 1: no-imminent-peril");

  // TS 24.379 6.2.8.1.1 3)5) "set to a value other than MEG 2": a group already in progress stays MEG 2.
  auto d = group_client();
  d->emergency_ = true;
  d->group_call_command("call emergency");
  check(d->emergency_, "TS 24.379 6.2.8.1.1 p3 5): MEG 2: in-progress kept by the request");
  check(d->emergency_state_, "6.2.8.1.1 p3 1): the MCPTT emergency state is set (group already MEG 2)");

  // TS 24.379 6.2.8.1.1 p2 (the MCPTT emergency state already set): 2) "MEGC 1" -> "MEGC 2: emergency-call-requested";
  // the 2xx then grants it (clause 6.2.8.1.4 1)c), "MEGC 3").
  auto e = group_client();
  e->emergency_state_ = true;
  check(megc1(*e), "6.2.8.1.1 p2: MEGC 1: emergency-gc-capable before the request");
  e->group_call_command("call emergency");
  check(!megc3(*e) && e->status_.value("call_state", "") == "calling" && !e->dialog_.empty(),
        "TS 24.379 6.2.8.1.1 p2 2): MEGC 1 -> MEGC 2: emergency-call-requested (the request outstanding, not granted)");
  harness::answer_last("INVITE", harness::response(200));
  check(megc3(*e), "6.2.8.1.4 1)c): the 2xx: MEGC 3: emergency-call-granted");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.4 1) b): the alert goes to "MEA 3" only when the 2xx "does not contain a Warning header field
// [...] with the [...] mcptt-warn-code set to "149""; with it the alert stays "MEA 2", and the SIP INFO request of
// clause 6.2.8.1.13 settles it: 2) a) ii) <alert-ind> "true": "MEA 3: emergency-alert-initiated". Clause 6.2.8.1.17 1)
// c) ("MEA 1: no-alert" for a call released while the alert is "MEA 2") applies "if the MCPTT emergency group call
// state is set to "MEGC 2: emergency-call-requested"" only; after the 2xx the call is "MEGC 3: emergency-call-granted"
// (clause 6.2.8.1.4 1) c)), whose release (6.2.8.1.17 3)) sets "MEGC 1" and no MEA state: the alert stays "MEA 2".
// The release in "MEGC 2" is test_priority_group_call_released_while_requested.
void test_emergency_alert_info_pending() {
  auto c = group_client();
  c->group_call_command("call emergency alert");
  const auto dialog = c->dialog_;
  harness::answer_last("INVITE", warning_149());
  c->call_state(dialog, mcx::SipCallState::confirmed, 200);
  // TS 24.379 6.2.8.1.4 1)b): with warning 149 the alert stays MEA 2.
  check(mea2(*c), "TS 24.379 6.2.8.1.4 1)b): 2xx with warning 149: MEA 2 kept (not MEA 3)");
  // TS 24.379 6.2.8.1.13 2)a)ii): the INFO with <alert-ind> "true" in the call's dialog: MEA 3.
  McpttInfo info;
  info.emergency = true;
  info.alert = true;
  const auto answer = c->incoming_clear(request("INFO", info, dialog));
  check(answer.status_code == 200, "TS 24.379 6.2.8.1.13 1): the INFO is answered 200 (OK)");
  check(mea3(*c), "TS 24.379 6.2.8.1.13 2)a)ii): <alert-ind> true: MEA 3: emergency-alert-initiated");
  check(c->emergency_, "6.2.8.1.13: the call stays an emergency call (MEG 2)");

  // TS 24.379 6.2.8.1.17 3): released in MEGC 3 while MEA 2 (2xx with warning 149, no INFO yet): no MEA change.
  auto d = group_client();
  d->group_call_command("call emergency alert");
  const auto dialog_d = d->dialog_;
  harness::answer_last("INVITE", warning_149());
  d->call_state(dialog_d, mcx::SipCallState::confirmed, 200);
  d->call_state(dialog_d, mcx::SipCallState::disconnected, 200);
  check(mea2(*d), "TS 24.379 6.2.8.1.17 3) (1)c) is MEGC 2 only): released after the 2xx with warning 149: MEA 2 kept, "
                  "not MEA 3");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.17 (a priority group call released while being established), "MEGC 2: emergency-call-
// requested": 1) b) from "MEG 4: confirm-pending" "MEG 1: no-emergency"; 1) c) from "MEA 2" "MEA 1: no-alert";
// "MIGC 2": 2) a) from "MIG 4: confirm-pending" "MIG 1: no-imminent-peril". The user's release of the call being set up
// (a CANCEL; the INVITE then gets its 487).
void test_priority_group_call_released_while_requested() {
  auto c = group_client();
  c->group_call_command("call emergency alert");
  const auto dialog = c->dialog_;
  c->call_state(dialog, mcx::SipCallState::disconnected, 487);
  harness::answer_last("INVITE", harness::response(487));
  // TS 24.379 6.2.8.1.17 1)b)
  check(!c->emergency_, "TS 24.379 6.2.8.1.17 p2 1)b): MEG 4 -> MEG 1: no-emergency");
  // TS 24.379 6.2.8.1.17 1)c)
  check(mea1(*c), "TS 24.379 6.2.8.1.17 p2 1)c): MEA 2 -> MEA 1: no-alert");
  check(c->dialog_.empty() && c->status_.value("call_state", "") == "idle", "6.2.8.1.17: the call is released");
  // TS 24.379 6.2.8.1.17 p2 1)a)
  check(megc1(*c), "TS 24.379 6.2.8.1.17 p2 1)a): MEGC 2 -> MEGC 1: emergency-gc-capable");

  auto d = group_client();
  d->group_call_command("call imminent");
  const auto dialog_d = d->dialog_;
  d->call_state(dialog_d, mcx::SipCallState::disconnected, 487);
  harness::answer_last("INVITE", harness::response(487));
  // TS 24.379 6.2.8.1.17 2)a)
  check(!d->imminent_ && !mig(*d, 2), "TS 24.379 6.2.8.1.17 p2 2)a): MIG 4 -> MIG 1: no-imminent-peril");
  // TS 24.379 6.2.8.1.17 p2 2)b)
  check(d->dialog_.empty() && migc1(*d), "TS 24.379 6.2.8.1.17 p2 2)b): MIGC 2 -> MIGC 1: imminent-peril-gc-capable");

  // TS 24.379 6.2.8.1.17 p2 3) ("MEGC 3", the stem's "MEGC 2: emergency-call-granted"): the granted call released.
  auto e = group_client();
  e->group_call_command("call emergency");
  const auto dialog_e = e->dialog_;
  harness::answer_last("INVITE", harness::response(200));
  e->call_state(dialog_e, mcx::SipCallState::confirmed, 200);
  check(megc3(*e), "6.2.8.1.4 1)c): MEGC 3: emergency-call-granted before the release");
  e->call_state(dialog_e, mcx::SipCallState::disconnected, 200);
  check(e->dialog_.empty() && megc1(*e), "TS 24.379 6.2.8.1.17 p2 3)a): MEGC 3 -> MEGC 1: emergency-gc-capable");

  // TS 24.379 6.2.8.1.17 p2 4) ("MIGC 3", the stem's "MIGC 2: imminent peril-call-granted").
  auto f = group_client();
  f->group_call_command("call imminent");
  const auto dialog_f = f->dialog_;
  harness::answer_last("INVITE", harness::response(200));
  f->call_state(dialog_f, mcx::SipCallState::confirmed, 200);
  check(migc3(*f), "6.2.8.1.4 2): MIGC 3: imminent-peril-call-granted before the release");
  f->call_state(dialog_f, mcx::SipCallState::disconnected, 200);
  check(f->dialog_.empty() && migc1(*f), "TS 24.379 6.2.8.1.17 p2 4)a): MIGC 3 -> MIGC 1: imminent-peril-gc-capable");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.5 (a 4xx, 5xx or 6xx to the request for a priority group call): 1) b) "if [...] "MEG 4:
// confirm-pending" shall set [...] "MEG 1: no-emergency""; 1) c) a request with <alert-ind> "true": "MEA 1:
// no-alert"; 2) a) "MIG 1: no-imminent-peril".
void test_priority_group_call_refused() {
  auto c = group_client();
  c->group_call_command("call emergency alert");
  harness::answer_last("INVITE", harness::response(403));
  // TS 24.379 6.2.8.1.5 1)b)
  check(!c->emergency_, "TS 24.379 6.2.8.1.5 p2 1)b): MEG 4 -> MEG 1: no-emergency");
  // TS 24.379 6.2.8.1.5 1)c)
  check(mea1(*c), "TS 24.379 6.2.8.1.5 p2 1)c): the request's <alert-ind> true: MEA 1: no-alert");
  // TS 24.379 6.2.8.1.5 p2 1)a)
  check(megc1(*c), "TS 24.379 6.2.8.1.5 p2 1)a): MEGC 2 -> MEGC 1: emergency-gc-capable");

  auto d = group_client();
  d->group_call_command("call imminent");
  harness::answer_last("INVITE", harness::response(480));
  // TS 24.379 6.2.8.1.5 2)a)
  check(!d->imminent_ && !mig(*d, 2), "TS 24.379 6.2.8.1.5 2)a): MIG 1: no-imminent-peril");

  // TS 24.379 6.2.8.1.5 2)a) for the upgrade of a call to imminent peril refused (clause 10.1.1.2.1.3).
  auto e = group_client();
  make_active(*e);
  e->change_priority(false, true);
  harness::answer_last("re-INVITE", harness::response(403));
  check(!e->imminent_ && !mig(*e, 2), "TS 24.379 6.2.8.1.5 2)a): the refused upgrade: MIG 1: no-imminent-peril");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.9 1) b) (the request for an imminent peril group call): "if the MCPTT client imminent peril
// group state of the group is set to a value other than "MIG 2: in-progress" shall set [...] "MIG 4:
// confirm-pending"". Then clause 6.2.8.1.13 3) a) (an INFO in the call's dialog, "MIGC 2" or "MIGC 3", <imminentperil-
// ind> "false" and <emergency-ind> "true"): i) "MIG 1: no-imminent-peril", iii) "MEG 2: in-progress".
void test_imminent_group_call_and_info_correction() {
  auto c = group_client();
  c->group_call_command("call imminent");
  // TS 24.379 6.2.8.1.9 1)b): MIG 4, not MIG 2, until the response.
  check(!c->imminent_ && !mig(*c, 2), "TS 24.379 6.2.8.1.9 1)b): MIG 4: confirm-pending (not MIG 2 before the 2xx)");
  const auto dialog = c->dialog_;
  harness::answer_last("INVITE", harness::response(200));
  c->call_state(dialog, mcx::SipCallState::confirmed, 200);
  check(c->imminent_ && mig(*c, 2), "6.2.8.1.4 2): the granted imminent peril call: MIG 2: in-progress");
  // TS 24.379 6.2.8.1.13 3)a): the INFO says the group is in an emergency instead.
  McpttInfo info;
  info.imminent_peril = false;
  info.emergency = true;
  check(c->incoming_clear(request("INFO", info, dialog)).status_code == 200, "TS 24.379 6.2.8.1.13 1): 200 (OK)");
  // TS 24.379 6.2.8.1.13 3)a)i): the live group state is no longer imminent peril; the client's MIG record agrees.
  check(!c->imminent_, "TS 24.379 6.2.8.1.13 p3 3)a)i): MIG 1: no-imminent-peril (the group's live state)");
  check(!mig(*c, 2), "TS 24.379 6.2.8.1.13 3)a)i): MIG 1: no-imminent-peril (imminent_group_states_)");
  // TS 24.379 6.2.8.1.13 3)a)iii)
  check(c->emergency_, "TS 24.379 6.2.8.1.13 p3 3)a)iii): MEG 2: in-progress");
  // TS 24.379 6.2.8.1.13 p3 3)a)ii): the call was "MIGC 3" (granted above).
  check(migc1(*c), "TS 24.379 6.2.8.1.13 p3 3)a)ii): MIGC 3 -> MIGC 1: imminent-peril-gc-capable");

  // TS 24.379 6.2.8.1.9 1)b) "a value other than MIG 2": a group already in progress stays MIG 2.
  auto d = group_client();
  d->imminent_ = true;
  d->group_call_command("call imminent");
  check(d->imminent_, "TS 24.379 6.2.8.1.9 1)b): MIG 2: in-progress kept by the request");
}

//------------------------------------------------------------------------------
// Helper: a client with an established pre-established session not in use (TS 24.379 clause 8.2), whose group call
// request goes over it as a REFER (clause 10.1.2.2.2.1).
std::unique_ptr<mcx::Client> pre_session_client() {
  auto c = group_client();
  c->pre_session_ = std::make_unique<mcx::Client::PreSession>();
  auto &session = *c->pre_session_;
  session.dialog = "pre-session-1";
  session.uri = "sip:pre-session-1@127.0.0.1";
  session.local = c->local_;
  session.remote = c->local_;
  session.state = "established";
  session.control = std::make_unique<mcx::PreEstablishedClient>(c->local_.floor_ssrc);
  session.control->started();
  return c;
}

// The participating function's re-INVITE within the session for the call (clause 6.3.2.1.8.x), with [info].
mcx::SipResponse pre_session_reinvite(mcx::Client &c, const McpttInfo &info) {
  auto m = request("INVITE", info, c.pre_session_->dialog);
  m.remote_media = c.local_;
  m.headers.push_back({"Resource-Priority", "mcpttp.15"});
  return c.incoming_clear(m);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.16 (a re-INVITE within the pre-established session targeted by the REFER of an emergency or
// imminent peril group call): 1) "MEGC 2": a) no <emergency-ind> or "true", and no <imminentperil-ind>: i) "MEG 2:
// in-progress"; b) "MEA 2": i) <alert-ind> "true" or none: "MEA 3", ii) "false": "MEA 1"; 2) "MIGC 2": a)
// <imminentperil-ind> "true" or none: ii) "MIG 2: in-progress"; b) <imminentperil-ind> "false" and <emergency-ind>
// "true": "MEG 2: in-progress".
void test_pre_session_priority_reinvite() {
  {
    auto c = pre_session_client();
    c->group_call_command("chat emergency alert");
    check(mcx::fake_sip::count("REFER") == 1 && c->call_over_pre_session(),
          "10.1.2.2.2.1: the emergency chat call goes over the pre-established session (REFER)");
    // TS 24.379 6.2.8.1.1 3)b) with 6.2.8.1.16 1)b): the alert requested is MEA 2 until the re-INVITE.
    check(mea2(*c), "TS 24.379 6.2.8.1.16 1)b): before the re-INVITE the alert is MEA 2: confirm-pending");
    harness::answer_last("REFER", harness::response(200));
    // The re-INVITE with no <emergency-ind> and no <alert-ind>.
    const auto answer = pre_session_reinvite(*c, McpttInfo{});
    check(answer.status_code == 200, "6.2.8.1.16: the re-INVITE is answered 200 (OK)");
    // TS 24.379 6.2.8.1.16 1)a)i): no <emergency-ind>: MEG 2.
    check(c->emergency_, "TS 24.379 6.2.8.1.16 1)a)i): no <emergency-ind>: MEG 2: in-progress");
    // TS 24.379 6.2.8.1.16 1)b)i): no <alert-ind>: MEA 3.
    check(mea3(*c), "TS 24.379 6.2.8.1.16 1)b)i): no <alert-ind>: MEA 3: emergency-alert-initiated");
    // TS 24.379 6.2.8.1.16 p2 1)a)ii): the REFER's "MEGC 2" (pre_refer_priority_) granted.
    check(c->pre_refer_priority_.empty() && c->emergency_,
          "6.2.8.1.16 p2 1)a): the re-INVITE for the REFER: MEGC 2 left, the call an emergency call");
    check(megc3(*c), "TS 24.379 6.2.8.1.16 p2 1)a)ii): MEGC 2 -> MEGC 3: emergency-call-granted");
  }
  {
    auto c = pre_session_client();
    c->group_call_command("chat emergency alert");
    harness::answer_last("REFER", harness::response(200));
    McpttInfo info;
    info.emergency = true;
    info.alert = true;
    pre_session_reinvite(*c, info);
    // TS 24.379 6.2.8.1.16 1)a)i): <emergency-ind> "true": MEG 2.
    check(c->emergency_, "TS 24.379 6.2.8.1.16 1)a)i): <emergency-ind> true: MEG 2: in-progress");
    // TS 24.379 6.2.8.1.16 1)b)i): <alert-ind> "true": MEA 3.
    check(mea3(*c), "TS 24.379 6.2.8.1.16 1)b)i): <alert-ind> true: MEA 3: emergency-alert-initiated");
  }
  {
    auto c = pre_session_client();
    c->group_call_command("chat emergency alert");
    harness::answer_last("REFER", harness::response(200));
    McpttInfo info;
    info.emergency = true;
    info.alert = false;
    pre_session_reinvite(*c, info);
    // TS 24.379 6.2.8.1.16 1)b)ii)
    check(mea1(*c), "TS 24.379 6.2.8.1.16 1)b)ii): <alert-ind> false: MEA 1: no-alert");
  }
  {
    auto c = pre_session_client();
    c->group_call_command("chat imminent");
    harness::answer_last("REFER", harness::response(200));
    pre_session_reinvite(*c, McpttInfo{});
    // TS 24.379 6.2.8.1.16 2)a)ii): no <imminentperil-ind>: MIG 2.
    check(c->imminent_, "TS 24.379 6.2.8.1.16 2)a)ii): no <imminentperil-ind>: MIG 2: in-progress");
    // TS 24.379 6.2.8.1.16 p2 2)a)i)
    check(migc3(*c), "TS 24.379 6.2.8.1.16 p2 2)a)i): MIGC 2 -> MIGC 3: imminent-peril-call-granted");
  }
  {
    auto c = pre_session_client();
    c->group_call_command("chat imminent");
    harness::answer_last("REFER", harness::response(200));
    McpttInfo info;
    info.imminent_peril = true;
    pre_session_reinvite(*c, info);
    check(c->imminent_, "TS 24.379 6.2.8.1.16 2)a)ii): <imminentperil-ind> true: MIG 2: in-progress");
  }
  {
    auto c = pre_session_client();
    c->group_call_command("chat imminent");
    harness::answer_last("REFER", harness::response(200));
    McpttInfo info;
    info.imminent_peril = false;
    info.emergency = true;
    pre_session_reinvite(*c, info);
    // TS 24.379 6.2.8.1.16 2)b)
    check(c->emergency_, "TS 24.379 6.2.8.1.16 2)b): <imminentperil-ind> false, <emergency-ind> true: MEG 2");
  }
}

//------------------------------------------------------------------------------
// The user's priority changes within a group call (re-INVITE): TS 24.379 clause 10.1.1.2.1.3 (upgrade, prearranged;
// chat 10.1.2.2.1.4) 3) 2) "shall perform the actions specified in clause 6.2.8.1.4" on the 2xx; clause 6.2.8.1.3
// (cancel of the in-progress emergency, prearranged 10.1.1.2.1.4, chat 10.1.2.2.1.3): first case 2) "clear the MCPTT
// emergency state", 3) "MEG 3: cancel-pending", second case (an alert outstanding, the call only) 2) "MEG 3"; on a 4xx
// to 6xx "MEG 2: in-progress" (10.1.1.2.1.4 6) 1), 10.1.2.2.1.3 5) 1)) and the MEA state "shall revert to its value
// prior to entering the current procedure" (10.1.1.2.1.4 6) 3), 10.1.2.2.1.3 5) 3)); clause 6.2.8.1.11 (cancel of the
// in-progress imminent peril) 2) "MIG 3: cancel-pending", on a 4xx to 6xx with no <imminentperil-ind> "MIG 2"
// (10.1.1.2.1.5 5) 1), 10.1.2.2.1.5 5) 1)); on the 2xx to the emergency cancel "MEG 1: no-emergency" (chat:
// 10.1.2.2.1.3 4) 1)); clause 6.2.8.1.14 (a third party's cancel) 2) "MEG 3: cancel-pending".
void test_in_call_priority_changes(const char *type, const char *upgrade, const char *cancel_refused,
                                   const char *cancel_alert_kept, const char *imminent_refused,
                                   const char *cancel_granted) {
  // Upgrade to emergency, 2xx: 6.2.8.1.4 1)a).
  auto c = group_client();
  make_active(*c, type);
  c->change_priority(true, true);
  harness::answer_last("re-INVITE", harness::response(200));
  check(c->emergency_, upgrade);

  // TS 24.379 6.2.8.1.3 first case: no alert outstanding.
  c->emergency_state_ = true;
  c->change_priority(true, false);
  check(!c->emergency_state_, "TS 24.379 6.2.8.1.3 p3 2): the MCPTT emergency state is cleared");
  // MEG 3: still not MEG 1 while the cancel is pending.
  check(c->emergency_ && c->priority_pending_, "TS 24.379 6.2.8.1.3 p3 3): MEG 3: cancel-pending");
  harness::answer_last("re-INVITE", harness::response(403));
  check(c->emergency_, cancel_refused);

  // TS 24.379 6.2.8.1.3 second case: the user's alert outstanding ("MEA 3"), the call only cancelled.
  c->own_alert_initiated_ = true;
  c->alerts_.insert(me);
  c->emergency_state_ = true;
  c->change_priority(true, false);
  check(c->emergency_ && c->priority_pending_, "TS 24.379 6.2.8.1.3 p4 2): MEG 3: cancel-pending (alert kept)");
  harness::answer_last("re-INVITE", harness::response(486));
  check(mea3(*c), cancel_alert_kept);
  // The cancel granted: "MEG 1: no-emergency" on the 2xx.
  c->own_alert_initiated_ = false;
  c->alerts_.clear();
  c->change_priority(true, false);
  harness::answer_last("re-INVITE", harness::response(200));
  check(!c->emergency_, cancel_granted);

  // TS 24.379 6.2.8.1.11 2): the cancel of the in-progress imminent peril.
  auto d = group_client();
  make_active(*d, type);
  d->change_priority(false, true);
  harness::answer_last("re-INVITE", harness::response(200));
  check(d->imminent_, "6.2.8.1.4 2): the upgrade to imminent peril granted: MIG 2");
  d->change_priority(false, false);
  check(d->imminent_ && d->priority_pending_, "TS 24.379 6.2.8.1.11 3)2): MIG 3: cancel-pending");
  harness::answer_last("re-INVITE", harness::response(403));
  check(d->imminent_ && mig(*d, 2), imminent_refused);

  // TS 24.379 6.2.8.1.14 3)2): another user's emergency cancelled by this user (a third party).
  auto e = group_client();
  make_active(*e, type);
  e->emergency_ = true;
  e->third_party_cancel(false, {});
  check(mcx::fake_sip::count("re-INVITE") == 1, "6.2.8.1.14: the third-party cancel re-INVITE is sent");
  check(e->emergency_ && e->priority_pending_, "TS 24.379 6.2.8.1.14 p3 2): MEG 3: cancel-pending");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.6.2.1 (the user cancels the group's in-progress imminent peril state with no call ongoing): 7)
// "MIG 3: cancel-pending"; on the 2xx "MIG 1: no-imminent peril"; on a 4xx, 5xx or 6xx "MIG 2: in-progress". Clause
// 10.1.6.2.2 (the notification of that cancellation, <imminentperil-ind> "false") 1) b) "MIG 1: no-imminent-peril".
void test_imminent_state_cancel_outside_call() {
  auto c = group_client();
  c->imminent_ = true;
  c->imminent_group_states_[group] = "MIG 2: in-progress";
  c->imminent_state_cancel(group);
  check(mcx::fake_sip::count("MESSAGE") == 1, "10.1.6.2.1 8): the SIP MESSAGE is sent");
  // TS 24.379 10.1.6.2.1 7)
  check(mig(*c, 3), "TS 24.379 10.1.6.2.1 7): MIG 3: cancel-pending");
  harness::answer_last("MESSAGE", harness::response(200));
  // TS 24.379 10.1.6.2.1 (2xx)
  check(mig(*c, 1) && !c->imminent_, "TS 24.379 10.1.6.2.1 p3: 2xx: MIG 1: no-imminent peril");

  auto d = group_client();
  d->imminent_ = true;
  d->imminent_group_states_[group] = "MIG 2: in-progress";
  d->imminent_state_cancel(group);
  harness::answer_last("MESSAGE", harness::response(403));
  // TS 24.379 10.1.6.2.1 (4xx-6xx)
  check(mig(*d, 2) && d->imminent_, "TS 24.379 10.1.6.2.1 p4: 4xx: MIG 2: in-progress");

  // TS 24.379 10.1.6.2.2 1)b)
  auto e = group_client();
  e->imminent_ = true;
  e->imminent_group_states_[group] = "MIG 2: in-progress";
  auto info = group_notice();
  info.imminent_peril = false;
  check(e->incoming_clear(request("MESSAGE", info)).status_code == 200, "10.1.6.2.2 2): 200 (OK)");
  check(mig(*e, 1) && !e->imminent_, "TS 24.379 10.1.6.2.2 1)b): MIG 1: no-imminent-peril");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.1 (the user's emergency alert): 6) "set the MCPTT emergency state if not already set"; 7)
// "MEA 2: emergency-alert-confirm-pending"; on the 2xx "MEA 3: emergency-alert-initiated"; on a 4xx, 5xx or 6xx "MEA
// 1: no-alert".
void test_emergency_alert_origination() {
  auto c = group_client();
  c->change_alert(true);
  check(mcx::fake_sip::count("MESSAGE") == 1, "12.1.1.1 8): the alert MESSAGE is sent");
  check(c->emergency_state_, "TS 24.379 12.1.1.1 6): the MCPTT emergency state is set");
  check(mea2(*c), "TS 24.379 12.1.1.1 7): MEA 2: emergency-alert-confirm-pending");
  harness::answer_last("MESSAGE", harness::response(200));
  check(mea3(*c), "TS 24.379 12.1.1.1 p4: 2xx: MEA 3: emergency-alert-initiated");

  auto d = group_client();
  d->change_alert(true);
  harness::answer_last("MESSAGE", harness::response(403));
  check(mea1(*d), "TS 24.379 12.1.1.1 p5: 4xx: MEA 1: no-alert");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.2 (the user cancels the emergency alert): 7) without <originated-by>, "MEA 4:
// Emergency-alert-cancel-pending"; on the receipt (<alert-ind-rcvd> "true", the client ID, <alert-ind> "false") 1) a)
// "MEA 1: no-alert", b) "clear the MCPTT emergency state if not already cleared".
void test_emergency_alert_cancellation() {
  auto c = group_client();
  c->change_alert(true);
  harness::answer_last("MESSAGE", harness::response(200));
  c->change_alert(false);
  check(c->alert_pending_ == "cancel", "TS 24.379 12.1.1.2 7): MEA 4: Emergency-alert-cancel-pending");
  harness::answer_last("MESSAGE", harness::response(200));
  check(c->alert_pending_ == "cancel", "12.1.1.2: the 2xx leaves MEA 4 (the receipt completes it)");
  c->emergency_state_ = true; // the MCPTT emergency state still set at the receipt
  auto info = group_notice(me);
  info.alert = false;
  info.alert_received = true;
  info.client_id = client_id;
  check(c->incoming_clear(request("MESSAGE", info)).status_code == 200, "12.1.1.2: the receipt is answered 200 (OK)");
  check(mea1(*c), "TS 24.379 12.1.1.2 p3 1)a): the receipt: MEA 1: no-alert");
  check(!c->emergency_state_, "TS 24.379 12.1.1.2 p3 1)b): the MCPTT emergency state cleared");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.3 (the "SIP MESSAGE request for emergency notification"): 2) <alert-ind> "false": b) with
// <originated-by> this user's MCPTT ID "MEA 1: no-alert"; c) with <emergency-ind> "false": i) "MEG 1: no-emergency"; 3)
// <emergency-ind> "true": b) "MEG 2: in-progress"; 4) <emergency-ind> "false": b) "MEG 1: no-emergency"; 5)
// <imminentperil-ind> "true": b) "MIG 2: in-progress"; 6) <imminentperil-ind> "false": b) "MIG 1: no-imminent-peril".
void test_emergency_notifications() {
  auto c = group_client();
  c->own_alert_initiated_ = true;
  c->alerts_.insert(me);
  c->emergency_ = true;
  auto info = group_notice(other);
  info.alert = false;
  info.originated_by = me;
  info.emergency = false;
  check(c->incoming_clear(request("MESSAGE", info)).status_code == 200, "12.1.1.3: the notification answered 200 (OK)");
  check(mea1(*c), "TS 24.379 12.1.1.3 2)b): <originated-by> this user: MEA 1: no-alert");
  check(!c->emergency_, "TS 24.379 12.1.1.3 2)c)i): <emergency-ind> false: MEG 1: no-emergency");

  auto d = group_client();
  info = group_notice(other);
  info.emergency = true;
  d->incoming_clear(request("MESSAGE", info));
  check(d->emergency_, "TS 24.379 12.1.1.3 3)b): <emergency-ind> true: MEG 2: in-progress");
  d->incoming_clear(request("MESSAGE", info));
  check(d->emergency_, "TS 24.379 12.1.1.3 3)b): already MEG 2: kept");
  info.emergency = false;
  d->incoming_clear(request("MESSAGE", info));
  check(!d->emergency_, "TS 24.379 12.1.1.3 4)b): <emergency-ind> false: MEG 1: no-emergency");

  auto e = group_client();
  info = group_notice(other);
  info.imminent_peril = true;
  e->incoming_clear(request("MESSAGE", info));
  check(e->imminent_ && mig(*e, 2), "TS 24.379 12.1.1.3 5)b): <imminentperil-ind> true: MIG 2: in-progress");
  info.imminent_peril = false;
  e->incoming_clear(request("MESSAGE", info));
  check(!e->imminent_ && mig(*e, 1), "TS 24.379 12.1.1.3 6)b): <imminentperil-ind> false: MIG 1: no-imminent-peril");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.5 (the user cancels the in-progress emergency state of the group with no call ongoing), on
// the receipt (<emergency-ind-rcvd> "true", the client ID): 1) <emergency-ind> "false": a) "MEG 1: no-emergency".
void test_emergency_state_cancel_outside_call() {
  auto c = group_client();
  c->emergency_ = true;
  c->change_priority(true, false);
  const auto *sent = mcx::fake_sip::last("MESSAGE");
  check(sent && sent->body.find("emergency-ind") != std::string::npos,
        "12.1.1.5 5)b): the SIP MESSAGE with <emergency-ind> false is sent");
  harness::answer_last("MESSAGE", harness::response(200));
  auto info = group_notice(me);
  info.emergency = false;
  info.emergency_received = true;
  info.client_id = client_id;
  check(c->incoming_clear(request("MESSAGE", info)).status_code == 200, "12.1.1.5: the receipt answered 200 (OK)");
  check(!c->emergency_, "TS 24.379 12.1.1.5 p3 1)a): the receipt with <emergency-ind> false: MEG 1: no-emergency");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1A.1 (ad hoc group emergency alert): 12.1A.1.1 on a 4xx, 5xx or 6xx "AH-MEA 1: no-adhoc-alert";
// 12.1A.1.2 4) f) and 7) (without <originated-by>) "AH-MEA 4: adhoc-emergency-alert-cancel-pending", on the receipt
// (<adhoc-alert-ind-rcvd> "true", <adhoc-alert-ind> "false") 1) a) "AH-MEA 1", b) "clear the MCPTT emergency state";
// 12.1A.1.3 2) b) a notification of the cancellation whose <originated-by> is this user: "AH-MEA 1"; 12.1A.1.6 1) the
// criteria modification response: store a) the ad hoc group identity (<mcptt-calling-group-id>) and b) the criteria.
void test_adhoc_group_emergency_alert() {
  auto c = group_client();
  c->adhoc_alert("role=firefighter");
  check(c->ah_mea_ == 2, "12.1A.1.1: AH-MEA 2: adhoc-emergency-alert-confirm-pending");
  harness::answer_last("MESSAGE", harness::response(403));
  check(c->ah_mea_ == 1, "TS 24.379 12.1A.1.1 p6: 4xx: AH-MEA 1: no-adhoc-alert");

  // Initiated, then cancelled.
  McpttInfo granted;
  granted.calling_group = "sip:adhoc-1@mcx.test";
  auto d = group_client();
  d->adhoc_alert("role=firefighter");
  harness::answer_last("MESSAGE", harness::response(200, {}, mcx::mcptt_info_xml(granted)));
  check(d->ah_mea_ == 3 && d->emergency_state_,
        "TS 24.379 12.1A.1.1 p5 1): 2xx: AH-MEA 2 -> AH-MEA 3 (and the MCPTT emergency state)");
  d->adhoc_alert("cancel");
  const auto *cancel = mcx::fake_sip::last("MESSAGE");
  check(cancel && cancel->body.find("originated-by") == std::string::npos, "12.1A.1.2: no <originated-by>");
  check(d->ah_mea_ == 4, "TS 24.379 12.1A.1.2 4)f): AH-MEA 4: adhoc-emergency-alert-cancel-pending");
  check(d->ah_mea_ == 4, "TS 24.379 12.1A.1.2 7): without <originated-by>: AH-MEA 4");
  harness::answer_last("MESSAGE", harness::response(200));
  McpttInfo receipt;
  receipt.request_uri = me;
  receipt.calling_group = "sip:adhoc-1@mcx.test";
  receipt.calling_user = me;
  receipt.client_id = client_id;
  receipt.adhoc_alert = false;
  receipt.adhoc_alert_received = true;
  check(d->incoming_clear(request("MESSAGE", receipt)).status_code == 200, "12.1A.1.2: the receipt answered 200");
  check(d->ah_mea_ == 1, "TS 24.379 12.1A.1.2 p5 1)a): the receipt: AH-MEA 1: no-adhoc-alert");
  check(!d->emergency_state_, "TS 24.379 12.1A.1.2 p5 1)b): the MCPTT emergency state cleared");

  // TS 24.379 12.1A.1.3 2)b): another user cancels this user's ad hoc alert.
  auto e = group_client();
  e->adhoc_alert("role=firefighter");
  harness::answer_last("MESSAGE", harness::response(200, {}, mcx::mcptt_info_xml(granted)));
  McpttInfo notice;
  notice.request_uri = me;
  notice.calling_group = "sip:adhoc-1@mcx.test";
  notice.calling_user = other;
  notice.originated_by = me;
  notice.adhoc_alert = false;
  check(e->incoming_clear(request("MESSAGE", notice)).status_code == 200, "12.1A.1.3: answered 200 (OK)");
  check(e->ah_mea_ == 1, "TS 24.379 12.1A.1.3 2)b): <originated-by> this user: AH-MEA 1: no-adhoc-alert");

  // TS 24.379 12.1A.1.6 1)a), b)
  auto f = group_client();
  McpttInfo modified;
  modified.request_uri = me;
  modified.calling_group = "sip:adhoc-2@mcx.test";
  modified.participant_criteria = "role=medic";
  modified.service["resp-type"] = "ad-hoc-emergency-alert-participant-criteria-modification";
  check(f->incoming_clear(request("MESSAGE", modified)).status_code == 200, "12.1A.1.6 3): 200 (OK)");
  check(f->own_alert_group_ == "sip:adhoc-2@mcx.test",
        "TS 24.379 12.1A.1.6 1)a): the ad hoc group identity of <mcptt-calling-group-id> stored");
  check(f->status_["adhoc_alert_criteria"].value("criteria", std::string{}) == "role=medic",
        "TS 24.379 12.1A.1.6 1)b): the criteria of <call-participants-criterias> stored");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1A.1.2, the cancellation of an ad hoc group emergency alert another user originated: authorised
// by <allow-cancel-adhoc-group-emergency-alert> (clause 6.2.8.1.19; unauthorised: "1) should indicate [...] 2) shall
// skip the remainder of this procedure"); the SIP MESSAGE's MCPTT-Info has 4) a) the ad hoc group identity, b)
// <adhoc-alert-ind> "false", c) the client ID and e) "if the MCPTT user is cancelling an MCPTT adhoc group emergency
// alert originated by another MCPTT user, [...] the <originated-by> element set to the MCPTT ID of the MCPTT user who
// originated" it; 6) the Request-URI the participating function's PSI. 7) "AH-MEA 4" only for a request without
// <originated-by>: this user's own alert state is left as it is. The group alert counterpart (clause 12.1.1.2 4) e),
// "alert off <user> <group>") is checked by test_emergency_alert_cancellation.
void test_adhoc_alert_cancel_other_user() {
  const std::string adhoc_group = "sip:adhoc-7@mcx.test";
  const auto notified = [&](mcx::Client &c) {
    McpttInfo alert;
    alert.request_uri = me;
    alert.calling_group = adhoc_group;
    alert.calling_user = other;
    alert.adhoc_alert = true;
    alert.participant_criteria = "role=firefighter";
    check(c.incoming_clear(request("MESSAGE", alert)).status_code == 200,
          "12.1A.1.3 5): the notification of another user's ad hoc alert answered 200 (OK)");
  };
  // Unauthorised: nothing is sent.
  auto c = group_client();
  notified(*c);
  c->cfg_["mcptt"]["enforce_profile_ruleset"] = true;
  c->profile_loaded_ = true;
  c->profile_actions_.erase("allow-cancel-adhoc-group-emergency-alert");
  const auto before = mcx::fake_sip::count("MESSAGE");
  bool refused = false;
  try {
    c->command("adhoc-alert cancel " + other);
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused && mcx::fake_sip::count("MESSAGE") == before,
        "TS 24.379 12.1A.1.2 1), 2) (6.2.8.1.19): no <allow-cancel-adhoc-group-emergency-alert>: the user is told, "
        "nothing is sent");

  // Authorised: the alert this client was notified of, by its originator's MCPTT ID.
  for (const bool named_group : {false, true}) {
    auto d = group_client();
    notified(*d);
    d->cfg_["mcptt"]["enforce_profile_ruleset"] = true;
    d->profile_loaded_ = true;
    d->profile_actions_.insert("allow-cancel-adhoc-group-emergency-alert");
    d->command("adhoc-alert cancel " + other + (named_group ? " " + adhoc_group : std::string{}));
    const auto *sent = mcx::fake_sip::last("MESSAGE");
    const auto info = sent ? mcx::parse_mcptt_info(sent->body) : McpttInfo{};
    check(sent && sent->target == psi && info.request_uri == adhoc_group && info.adhoc_alert == false &&
              info.client_id == client_id && info.originated_by == other,
          named_group ? "TS 24.379 12.1A.1.2 4)a), b), c), e), 6): another user's ad hoc alert cancelled (group named): "
                        "the ad hoc group, <adhoc-alert-ind> false, the client ID, <originated-by> its originator"
                      : "TS 24.379 12.1A.1.2 4)a), b), c), e), 6): another user's ad hoc alert cancelled: the ad hoc "
                        "group, <adhoc-alert-ind> false, the client ID, <originated-by> its originator");
    check(d->ah_mea_ == 1, "TS 24.379 12.1A.1.2 7): with <originated-by>: this user's AH-MEA state unchanged");
    harness::answer_last("MESSAGE", harness::response(403));
    check(d->ah_mea_ == 1, "12.1A.1.2 (4xx) 1): a refusal of a request with <originated-by> changes no AH-MEA state");
  }
  // The originator named but no alert of that user known, and no group named: nothing is sent.
  auto e = group_client();
  const auto sent_before = mcx::fake_sip::count("MESSAGE");
  bool unknown = false;
  try {
    e->command("adhoc-alert cancel " + other);
  } catch (const std::exception &) {
    unknown = true;
  }
  check(unknown && mcx::fake_sip::count("MESSAGE") == sent_before,
        "12.1A.1.2 4)a): no ad hoc group identity known for that user's alert: nothing sent");
}

//------------------------------------------------------------------------------
// Helper: what a recorded request carries (its body and the bodies of its parts).
std::string carried(const mcx::fake_sip::Sent *sent) {
  if (!sent) return {};
  auto text = sent->body;
  for (const auto &part : sent->parts) text += "\n" + part.body;
  return text;
}

// Helper: whether the MCPTT-Info a request carries has the boolean element [name] (an <mcpttBoolean> inside it, annex
// F.1.2) set to [value].
bool has_flag(const std::string &text, const std::string &name, bool value) {
  auto start = text.find("<" + name + ">");
  if (start == std::string::npos) start = text.find("<" + name + " "); // with its type attribute
  if (start == std::string::npos) return false;
  const auto end = text.find("</" + name + ">", start);
  const auto inner = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
  return inner.find(value ? ">true<" : ">false<") != std::string::npos;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.1 4) d) and clause 12.1.1.2 4) d): "if the MCPTT client needs to include an active functional
// alias in the SIP MESSAGE request, the <anyExt> element with the <functional-alias-URI> element set to the URI of the
// used functional alias" (the alias the user uses, "fa use"). Clause 12.1.1.1 4) a) the <mcptt-request-uri>: i) A) the
// <uri-entry> of an <EmergencyAlert> "DedicatedGroup", whichever group is selected; B) "UseCurrentlySelectedGroup"
// with a group selected and ii) no <EmergencyAlert>: the group selected. The cancellation (clause 12.1.1.2 4) a)) names
// the group the alert went to, and its receipt (1) a)) completes it.
void test_emergency_alert_alias_and_target() {
  const std::string alias = "sip:incident-commander.alias@mcx.test", dedicated = "sip:operations-alert@mcx.test";
  auto c = group_client();
  c->functional_alias_ = alias;
  c->change_alert(true);
  auto text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find("functional-alias-URI") != std::string::npos && text.find(alias) != std::string::npos,
        "TS 24.379 12.1.1.1 4)d): the alert carries <functional-alias-URI> with the alias in use");
  harness::answer_last("MESSAGE", harness::response(200));
  c->change_alert(false);
  text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find("functional-alias-URI") != std::string::npos && text.find(alias) != std::string::npos,
        "TS 24.379 12.1.1.2 4)d): the alert cancel carries <functional-alias-URI> with the alias in use");
  auto plain = group_client();
  plain->change_alert(true);
  check(carried(mcx::fake_sip::last("MESSAGE")).find("functional-alias-URI") == std::string::npos,
        "12.1.1.1 4)d): no alias in use: no <functional-alias-URI>");

  // 4) a) i) A): "DedicatedGroup" while another group is selected.
  const auto profile = [](const std::string &info, const std::string &uri) {
    return "<mcptt-user-profile><MCPTT-group-call><EmergencyAlert><entry entry-info=\"" + info + "\"><uri-entry>" +
           uri + "</uri-entry></entry></EmergencyAlert></MCPTT-group-call></mcptt-user-profile>";
  };
  auto d = group_client();
  d->profile_body_ = profile("DedicatedGroup", dedicated);
  d->change_alert(true);
  text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find(dedicated) != std::string::npos && text.find(group) == std::string::npos,
        "TS 24.379 12.1.1.1 4)a)i)A): <mcptt-request-uri> the <EmergencyAlert> DedicatedGroup, not the selected group");
  check(mea2(*d), "TS 24.379 12.1.1.1 7): MEA 2 (dedicated group)");
  harness::answer_last("MESSAGE", harness::response(200));
  check(mea3(*d), "TS 24.379 12.1.1.1 p4: 2xx: MEA 3 (dedicated group)");
  d->change_alert(false);
  text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find(dedicated) != std::string::npos && d->alert_pending_ == "cancel",
        "TS 24.379 12.1.1.2 4)a), 7): the cancel names the dedicated group the alert went to: MEA 4");
  harness::answer_last("MESSAGE", harness::response(200));
  auto receipt = group_notice(me);
  receipt.calling_group = dedicated;
  receipt.alert = false;
  receipt.alert_received = true;
  receipt.client_id = client_id;
  check(d->incoming_clear(request("MESSAGE", receipt)).status_code == 200,
        "12.1.1.2: the receipt for the dedicated group (neither selected nor monitored) answered 200 (OK)");
  check(mea1(*d), "TS 24.379 12.1.1.2 p3/1)a): the receipt: MEA 1 (dedicated group)");

  // 4) a) i) B) with a group selected: the selected group.
  auto e = group_client();
  e->profile_body_ = profile("UseCurrentlySelectedGroup", dedicated);
  e->change_alert(true);
  text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find(group) != std::string::npos && text.find(dedicated) == std::string::npos,
        "TS 24.379 12.1.1.1 4)a)i)B): UseCurrentlySelectedGroup with a group selected: the selected group");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.3 (third case: "MEGC 3", the user's alert not "MEA 1", "the MCPTT user has indicated that
// the MCPTT emergency alert on the MCPTT group should be cancelled in addition to the MCPTT emergency group call"), in
// a group call (clause 10.1.1.2.1.4 2)): 1) <emergency-ind> "false"; 2) a) <alert-ind> "false", b) "MEA 4", c) the
// MCPTT emergency state cleared; 4) "MEG 3". On the 2xx (10.1.1.2.1.4) 2) "MEG 1" and 4) "MEA 1" (no warning 149);
// with warning 149 the INFO of clause 6.2.8.1.13 4) b) <alert-ind> "false" sets "MEA 1"; a 4xx-6xx without <alert-ind>
// 3) reverts the MEA state. The second case (the call only): the MCPTT emergency state is left set (NOTE 3). No call
// ongoing, clause 12.1.1.5: 5) b) <emergency-ind> "false", 6) <alert-ind> "false", 8) "MEA 4"; the receipt
// (<emergency-ind-rcvd>) 1) a) "MEG 1", 3) <alert-ind> "false": a) "MEA 1", b) the MCPTT emergency state cleared.
// The user's request is the command "emergency off alert".
void test_combined_emergency_alert_cancel() {
  const auto alert_on = [](mcx::Client &c) {
    c.emergency_ = true;
    c.emergency_state_ = true;
    c.own_alert_initiated_ = true;
    c.alerts_.insert(me);
  };
  {
    auto c = group_client();
    make_active(*c);
    alert_on(*c);
    c->run_command("emergency off alert");
    const auto text = carried(mcx::fake_sip::last("re-INVITE"));
    check(has_flag(text, "emergency-ind", false),
          "TS 24.379 6.2.8.1.3 (third case) 1): the re-INVITE with <emergency-ind> false");
    check(has_flag(text, "alert-ind", false),
          "TS 24.379 6.2.8.1.3 (third case) 2)a): the re-INVITE with <alert-ind> false");
    check(c->alert_pending_ == "cancel", "TS 24.379 6.2.8.1.3 p5 2)b): MEA 4: Emergency-alert-cancel-pending");
    check(!c->emergency_state_, "TS 24.379 6.2.8.1.3 p5 2)c): the MCPTT emergency state cleared");
    check(c->emergency_ && c->priority_pending_,
          "TS 24.379 6.2.8.1.3 p5 4) (third case): MEG 3: cancel-pending (authorised alert cancel)");
    harness::answer_last("re-INVITE", harness::response(200));
    check(!c->emergency_, "TS 24.379 10.1.1.2.1.4 p4 2): MEG 1: no-emergency");
    check(mea1(*c) && !c->alerts_.contains(me),
          "TS 24.379 10.1.1.2.1.4 p4 4): MEA 4 -> MEA 1: no-alert (2xx without warning 149)");
  }
  {
    auto c = group_client();
    make_active(*c, "chat");
    alert_on(*c);
    c->run_command("emergency off alert");
    harness::answer_last("re-INVITE", warning_149());
    check(c->alert_pending_ == "cancel", "10.1.2.2.1.3 p4 3) (its condition): with warning 149 MEA 4 is kept");
    McpttInfo info;
    info.alert = false;
    check(c->incoming_clear(request("INFO", info, "call-1")).status_code == 200, "6.2.8.1.13 1): INFO answered 200");
    check(mea1(*c), "TS 24.379 6.2.8.1.13 4)b): the INFO's <alert-ind> false: MEA 4 -> MEA 1: no-alert");
  }
  {
    auto c = group_client();
    make_active(*c);
    alert_on(*c);
    c->run_command("emergency off alert");
    harness::answer_last("re-INVITE", harness::response(403));
    check(mea3(*c), "TS 24.379 10.1.1.2.1.4 p6 3): no <alert-ind>: the MEA state reverts (MEA 3)");
    check(c->emergency_, "TS 24.379 10.1.1.2.1.4 p6 1): MEG 2: in-progress");
  }
  {
    // The third case without the right to cancel the alert (clause 6.2.8.1.6: <allow-cancel-emergency-alert> not in
    // the user profile): 2) does not apply, 3) the user is told; 1) and 4) apply all the same.
    auto c = group_client();
    make_active(*c);
    alert_on(*c);
    c->cfg_["mcptt"]["enforce_profile_ruleset"] = true;
    c->profile_loaded_ = true;
    c->profile_actions_.erase("allow-cancel-emergency-alert");
    c->run_command("emergency off alert");
    const auto *reinvite = mcx::fake_sip::count("re-INVITE") ? mcx::fake_sip::last("re-INVITE") : nullptr;
    const auto text = reinvite ? carried(reinvite) : std::string{};
    check(reinvite && has_flag(text, "emergency-ind", false) && text.find("alert-ind") == std::string::npos,
          "TS 24.379 6.2.8.1.3 p5 1), 2): not authorised: the re-INVITE with <emergency-ind> false, no <alert-ind>");
    check(c->alert_pending_ != "cancel" && c->own_alert_initiated_,
          "TS 24.379 6.2.8.1.3 p5 2)b): not authorised: no MEA 4, the alert kept");
    check(c->status_.contains("emergency_alert_cancel_not_authorised"),
          "TS 24.379 6.2.8.1.3 p5 3): the user told they are not authorised to cancel the alert");
    check(c->emergency_ && c->priority_pending_,
          "TS 24.379 6.2.8.1.3 p5 4): MEG 3: cancel-pending (alert cancel not authorised)");
  }
  {
    // The second case: the call only, the alert outstanding: no <alert-ind>, the MCPTT emergency state left set.
    auto c = group_client();
    make_active(*c);
    alert_on(*c);
    c->run_command("emergency off");
    check(carried(mcx::fake_sip::last("re-INVITE")).find("alert-ind") == std::string::npos,
          "6.2.8.1.3 (second case) 1): <emergency-ind> false only");
    check(c->emergency_state_, "TS 24.379 6.2.8.1.3 (second case) NOTE 3: the MCPTT emergency state stays set");
  }
  {
    // No call ongoing: clause 12.1.1.5.
    auto c = group_client();
    alert_on(*c);
    c->run_command("emergency off alert");
    const auto text = carried(mcx::fake_sip::last("MESSAGE"));
    check(has_flag(text, "emergency-ind", false), "TS 24.379 12.1.1.5 5)b): <emergency-ind> false");
    check(has_flag(text, "alert-ind", false), "TS 24.379 12.1.1.5 6): <alert-ind> false");
    check(c->alert_pending_ == "cancel", "TS 24.379 12.1.1.5 8): MEA 4: Emergency-alert-cancel-pending");
    harness::answer_last("MESSAGE", harness::response(200));
    check(c->alert_pending_ == "cancel", "12.1.1.5: the 2xx leaves MEA 4 (the receipt completes it)");
    c->emergency_state_ = true;
    auto info = group_notice(me);
    info.emergency = false;
    info.alert = false;
    info.emergency_received = true;
    info.client_id = client_id;
    check(c->incoming_clear(request("MESSAGE", info)).status_code == 200, "12.1.1.5: the receipt answered 200 (OK)");
    check(!c->emergency_, "TS 24.379 12.1.1.5 p3 1)a): MEG 1: no-emergency");
    check(mea1(*c), "TS 24.379 12.1.1.5 p3 3)a): <alert-ind> false: MEA 4 -> MEA 1: no-alert");
    check(!c->emergency_state_, "TS 24.379 12.1.1.5 p3 3)b): the MCPTT emergency state cleared");
  }
  {
    // "MEA 1: no-alert" (the user's alert ended, e.g. by the INFO of clause 6.2.8.1.13 with <alert-ind> "false"), the
    // user asking to cancel the emergency and the alert: clause 10.1.1.2.1.4 skips the re-INVITE only for a user not
    // authorised (item 1)); its item 2) takes clause 6.2.8.1.3, whose first case ("MEGC 3" and "MEA 1") applies: 1)
    // <emergency-ind> "false" (no <alert-ind>), 2) the MCPTT emergency state cleared, 3) "MEG 3: cancel-pending".
    auto c = group_client();
    make_active(*c);
    c->emergency_ = true;
    c->emergency_state_ = true;
    c->emergency_call_granted_ = true;
    check(mea1(*c), "the setup: MEA 1: no-alert");
    bool refused = false;
    try {
      c->run_command("emergency off alert");
    } catch (const std::exception &) {
      refused = true;
    }
    const auto *reinvite = mcx::fake_sip::count("re-INVITE") ? mcx::fake_sip::last("re-INVITE") : nullptr;
    const auto text = reinvite ? carried(reinvite) : std::string{};
    check(!refused && reinvite, "TS 24.379 10.1.1.2.1.4 1), 2): MEA 1, an authorised user: the re-INVITE is sent");
    check(has_flag(text, "emergency-ind", false) && text.find("alert-ind") == std::string::npos,
          "TS 24.379 6.2.8.1.3 (first case) 1): <emergency-ind> false, no <alert-ind>");
    check(!c->emergency_state_, "TS 24.379 6.2.8.1.3 (first case) 2): the MCPTT emergency state cleared");
    check(c->emergency_ && c->priority_pending_ && c->alert_pending_ != "cancel",
          "TS 24.379 6.2.8.1.3 (first case) 3): MEG 3: cancel-pending, no MEA 4");
    if (reinvite) harness::answer_last("re-INVITE", harness::response(200));
    check(!c->emergency_ && mea1(*c), "TS 24.379 10.1.1.2.1.4 p4 2): MEG 1: no-emergency, MEA 1 kept");
  }
  {
    // The same with no call ongoing (clause 12.1.1.5): no alert originated by the user to add (item 6)): the MESSAGE
    // with <emergency-ind> "false" only, no "MEA 4" (item 8)).
    auto c = group_client();
    c->emergency_ = true;
    c->emergency_state_ = true;
    bool refused = false;
    try {
      c->run_command("emergency off alert");
    } catch (const std::exception &) {
      refused = true;
    }
    const auto text = refused ? std::string{} : carried(mcx::fake_sip::last("MESSAGE"));
    check(!refused && has_flag(text, "emergency-ind", false) && text.find("alert-ind") == std::string::npos,
          "TS 24.379 12.1.1.5 5)b), 6): MEA 1: <emergency-ind> false, no <alert-ind>");
    check(c->alert_pending_ != "cancel", "TS 24.379 12.1.1.5 8): no <alert-ind>: no MEA 4");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.16 2) a) ii) with the record of the group's MIG state (annex G.6) the client keeps: the
// imminent peril chat call over the pre-established session granted by the re-INVITE; the clause applies to the
// re-INVITE for the sent REFER only.
void test_pre_session_imminent_record() {
  auto c = pre_session_client();
  c->group_call_command("chat imminent");
  harness::answer_last("REFER", harness::response(200));
  pre_session_reinvite(*c, McpttInfo{});
  check(c->imminent_ && mig(*c, 2), "TS 24.379 6.2.8.1.16 2)a)ii): MIG 2: in-progress (kept MIG record too)");
  c->imminent_ = false;
  pre_session_reinvite(*c, McpttInfo{});
  check(!c->imminent_, "6.2.8.1.16: applies to the re-INVITE for the sent REFER only");
}

//------------------------------------------------------------------------------
// Helper: a group call of [type] this client originated as an emergency group call ([alert]: with its emergency alert)
// and the participating function granted (2xx without warning 149, clause 6.2.8.1.4 1)): "MEG 2", "MEGC 3", the alert
// "MEA 3".
std::unique_ptr<mcx::Client> granted_emergency_call(const char *type, bool alert) {
  auto c = group_client();
  c->group_call_command(std::string(type) + " emergency" + (alert ? " alert" : ""));
  const auto dialog = c->dialog_;
  harness::answer_last("INVITE", harness::response(200));
  c->call_state(dialog, mcx::SipCallState::confirmed, 200);
  c->remote_ = c->local_; // the media the 2xx negotiated (the stand-in engine has none)
  return c;
}

//------------------------------------------------------------------------------
// The user's cancellation of the emergency (clause 6.2.8.1.3) in a group call this client originated as an emergency
// call (MEGC 3): TS 24.379 clause 10.1.1.2.1.4 (prearranged) and clause 10.1.2.2.1.3 (chat), "On receiving a SIP 2xx
// response to the SIP re-INVITE request": MEG 1, "MEGC 1: emergency-gc-capable" and, from "MEA 4" (no <originated-by>
// sent, no warning 149), "MEA 1: no-alert"; "On receiving a SIP 4xx response, SIP 5xx response or SIP 6xx response":
// 1) "MEG 2: in-progress", 2) a response with <alert-ind> "true": "MEA 3: emergency-alert-initiated", 3) no
// <alert-ind>: the MEA state reverts. Clause 6.2.8.1.13 4) a): with warning 149 the SIP INFO request settles "MEA 4":
// <alert-ind> "true": "MEA 3".
void test_cancel_reinvite_outcomes() {
  {
    auto c = granted_emergency_call("call", false);
    check(c->emergency_ && megc3(*c), "6.2.8.1.4 1)a), c): the granted emergency call: MEG 2, MEGC 3");
    c->change_priority(true, false);
    harness::answer_last("re-INVITE", harness::response(200));
    check(!c->emergency_, "10.1.1.2.1.4 p4 2): MEG 1: no-emergency");
    check(megc1(*c), "TS 24.379 10.1.1.2.1.4 p4 3): MEGC 3 -> MEGC 1: emergency-gc-capable");
  }
  {
    auto c = granted_emergency_call("chat", false);
    check(c->emergency_ && megc3(*c), "6.2.8.1.4 1)a), c): the granted chat emergency call: MEG 2, MEGC 3");
    c->change_priority(true, false);
    harness::answer_last("re-INVITE", harness::response(200));
    check(!c->emergency_, "TS 24.379 10.1.2.2.1.3 p4 1): MEG 2 -> MEG 1: no-emergency");
    check(megc1(*c), "TS 24.379 10.1.2.2.1.3 p4 2): MEGC 3 -> MEGC 1: emergency-gc-capable");
  }
  {
    // The call and the alert cancelled together (clause 6.2.8.1.3 third case), the 2xx without warning 149.
    auto c = granted_emergency_call("chat", true);
    check(mea3(*c), "6.2.8.1.4 1)b): the alert with the call: MEA 3");
    c->run_command("emergency off alert");
    check(c->alert_pending_ == "cancel", "6.2.8.1.3 p5 2)b): MEA 4");
    harness::answer_last("re-INVITE", harness::response(200));
    check(mea1(*c) && !c->alerts_.contains(me),
          "TS 24.379 10.1.2.2.1.3 p4 3): MEA 4 -> MEA 1: no-alert (no <originated-by>, no warning 149)");
  }
  {
    // A 4xx with <alert-ind> "true".
    auto c = granted_emergency_call("chat", true);
    c->run_command("emergency off alert");
    McpttInfo kept;
    kept.alert = true;
    harness::answer_last("re-INVITE", harness::response(403, {}, mcx::mcptt_info_xml(kept)));
    check(c->emergency_, "TS 24.379 10.1.2.2.1.3 p5 1): MEG 2: in-progress");
    check(mea3(*c),
          "TS 24.379 10.1.2.2.1.3 p5 2): the 4xx's <alert-ind> true: MEA 4 -> MEA 3: emergency-alert-initiated");
  }
  {
    // A 4xx without a body: the MEA state reverts to "MEA 3", its value before the procedure.
    auto c = granted_emergency_call("chat", true);
    c->run_command("emergency off alert");
    harness::answer_last("re-INVITE", harness::response(486));
    check(c->emergency_ && mea3(*c),
          "TS 24.379 10.1.2.2.1.3 p5 3): no <alert-ind>, no <originated-by>: the MEA state reverts (MEA 3)");
  }
  {
    // Warning 149: the SIP INFO request with <alert-ind> "true".
    auto c = granted_emergency_call("chat", true);
    const auto dialog = c->dialog_;
    c->run_command("emergency off alert");
    harness::answer_last("re-INVITE", warning_149());
    check(c->alert_pending_ == "cancel", "6.2.8.1.13: with warning 149 MEA 4 is kept until the INFO");
    McpttInfo info;
    info.alert = true;
    check(c->incoming_clear(request("INFO", info, dialog)).status_code == 200, "6.2.8.1.13 1): INFO answered 200");
    check(mea3(*c),
          "TS 24.379 6.2.8.1.13 p3 4)a): MEA 4, the INFO's <alert-ind> true: MEA 3: emergency-alert-initiated");
  }
}

//------------------------------------------------------------------------------
// The user's cancellation of the in-progress imminent peril (clause 6.2.8.1.11) in a group call, granted: TS 24.379
// clause 10.1.1.2.1.5 (prearranged) and clause 10.1.2.2.1.5 (chat), "On receiving a SIP 2xx response to the SIP
// re-INVITE request": "MIG 1: no-imminent-peril" and "MIGC 1: imminent-peril-gc-capable".
void test_imminent_cancel_granted(const char *type, const char *mig1, const char *migc1_text) {
  auto c = group_client();
  make_active(*c, type);
  c->change_priority(false, true);
  harness::answer_last("re-INVITE", harness::response(200));
  check(c->imminent_ && migc3(*c), "6.2.8.1.4 2): the upgrade granted: MIG 2, MIGC 3");
  c->change_priority(false, false);
  harness::answer_last("re-INVITE", harness::response(200));
  check(!c->imminent_ && !mig(*c, 2), mig1);
  check(migc1(*c), migc1_text);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.2.2.1.1 (a chat group call, on demand), "On receiving a SIP 2xx response to the SIP INVITE
// request": 2) "if the MCPTT emergency group call state is set to "MEGC 2: emergency-call-requested" [...] the MCPTT
// client shall perform the actions specified in clause 6.2.8.1.4": 1) a) "MEG 2: in-progress", c) "MEGC 3".
void test_chat_emergency_call_granted() {
  auto c = group_client();
  c->group_call_command("chat emergency");
  check(mcx::fake_sip::count("INVITE") == 1 && !c->emergency_ && !megc3(*c),
        "10.1.2.2.1.1: the chat emergency call requested (MEGC 2, MEG 4)");
  harness::answer_last("INVITE", harness::response(200));
  check(c->emergency_ && megc3(*c), "TS 24.379 10.1.2.2.1.1 p4 2): MEGC 2: the 6.2.8.1.4 actions: MEG 2: in-progress, "
                                    "MEGC 3: emergency-call-granted");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.2 (the user cancels the emergency alert), the receipt with <alert-ind> "true" (the alert kept,
// NOTE 2): 2) from "MEA 4" "MEA 3: emergency-alert-initiated"; a 4xx, 5xx or 6xx without an <alert-ind>: 2) from "MEA
// 4" "MEA 3".
void test_emergency_alert_cancel_refused() {
  auto c = group_client();
  c->change_alert(true);
  harness::answer_last("MESSAGE", harness::response(200));
  c->change_alert(false);
  harness::answer_last("MESSAGE", harness::response(200));
  check(c->alert_pending_ == "cancel", "12.1.1.2 7): MEA 4 until the receipt");
  auto info = group_notice(me);
  info.alert = true;
  info.alert_received = true;
  info.client_id = client_id;
  check(c->incoming_clear(request("MESSAGE", info)).status_code == 200, "12.1.1.2: the receipt answered 200 (OK)");
  check(mea3(*c),
        "TS 24.379 12.1.1.2 p3 2): the receipt's <alert-ind> true: MEA 4 -> MEA 3: emergency-alert-initiated");

  auto d = group_client();
  d->change_alert(true);
  harness::answer_last("MESSAGE", harness::response(200));
  d->change_alert(false);
  harness::answer_last("MESSAGE", harness::response(403));
  check(mea3(*d), "TS 24.379 12.1.1.2 p4 2): 4xx without <alert-ind>: MEA 4 -> MEA 3: emergency-alert-initiated");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.3 (the "SIP MESSAGE request for emergency notification") during a priority group call this
// client originated and had granted: 2) <alert-ind> "false" with c) <emergency-ind> "false": ii) "MEGC 1"; 4)
// <emergency-ind> "false": c) "MEGC 1: emergency-gc-capable"; 6) <imminentperil-ind> "false": c) "MIGC 1:
// imminent-peril-gc-capable".
void test_emergency_notification_call_states() {
  {
    auto c = granted_emergency_call("call", false);
    auto info = group_notice(other);
    info.emergency = false;
    check(c->incoming_clear(request("MESSAGE", info)).status_code == 200, "12.1.1.3: answered 200 (OK)");
    check(!c->emergency_, "12.1.1.3 4)b): MEG 1");
    check(megc1(*c), "TS 24.379 12.1.1.3 p1 4)c): <emergency-ind> false: MEGC 3 -> MEGC 1");
  }
  {
    auto c = granted_emergency_call("call", false);
    auto info = group_notice(other);
    info.alert = false;
    info.emergency = false;
    c->incoming_clear(request("MESSAGE", info));
    check(megc1(*c), "TS 24.379 12.1.1.3 p1 2)c)ii): <alert-ind> false, <emergency-ind> false: MEGC 3 -> MEGC 1");
  }
  {
    auto c = group_client();
    c->group_call_command("call imminent");
    const auto dialog = c->dialog_;
    harness::answer_last("INVITE", harness::response(200));
    c->call_state(dialog, mcx::SipCallState::confirmed, 200);
    check(migc3(*c), "6.2.8.1.4 2): MIGC 3");
    auto info = group_notice(other);
    info.imminent_peril = false;
    c->incoming_clear(request("MESSAGE", info));
    check(!c->imminent_ && migc1(*c),
          "TS 24.379 12.1.1.3 p1 6)c): <imminentperil-ind> false: MIGC 3 -> MIGC 1: imminent-peril-gc-capable");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.5 (the in-progress emergency state of the group and the alert cancelled with no call
// ongoing, the command "emergency off alert"): the receipt (<emergency-ind-rcvd> "true", the client ID) with
// <alert-ind> "true": 2) from "MEA 4" "MEA 3"; a 4xx, 5xx or 6xx with <alert-ind> "true": 1) from "MEA 4" "MEA 3".
// The request this client sent is also the alert cancellation of clause 12.1.1.2 with its step 5) (<alert-ind> "false",
// <emergency-ind> "false", the client ID, no <originated-by>): its receipt with <emergency-ind> "false" is clause
// 12.1.1.2's 3): a) "MEGC 1", b) "MEG 1".
void test_combined_cancel_outside_call_outcomes() {
  const auto alert_on = [](mcx::Client &c) {
    c.emergency_ = true;
    c.emergency_state_ = true;
    c.own_alert_initiated_ = true;
    c.alerts_.insert(me);
  };
  {
    auto c = group_client();
    alert_on(*c);
    c->run_command("emergency off alert");
    harness::answer_last("MESSAGE", harness::response(200));
    auto info = group_notice(me);
    info.emergency = false;
    info.alert = true;
    info.emergency_received = true;
    info.client_id = client_id;
    check(c->incoming_clear(request("MESSAGE", info)).status_code == 200, "12.1.1.5: the receipt answered 200 (OK)");
    check(mea3(*c),
          "TS 24.379 12.1.1.5 p3 2): the receipt's <alert-ind> true: MEA 4 -> MEA 3: emergency-alert-initiated");
    check(!c->emergency_, "TS 24.379 12.1.1.2 p3 3)b): <emergency-ind> false sent and received: MEG 1: no-emergency");
    check(megc1(*c),
          "TS 24.379 12.1.1.2 p3 3)a): <emergency-ind> false sent and received: MEGC 1: emergency-gc-capable");
  }
  {
    auto c = group_client();
    alert_on(*c);
    c->run_command("emergency off alert");
    McpttInfo kept;
    kept.alert = true;
    harness::answer_last("MESSAGE", harness::response(403, {}, mcx::mcptt_info_xml(kept)));
    check(mea3(*c), "TS 24.379 12.1.1.5 p4 1): the 4xx's <alert-ind> true: MEA 4 -> MEA 3: emergency-alert-initiated");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.9.1 (location information included with an emergency alert): "2) [...] a) shall include an
// application/vnd.3gpp.mcptt-location-info+xml MIME body [...] with a <Report> element [...]; b) shall set the
// <ReportType> element of the <Report> element to a value of "Emergency"; c) if the MCPTT client has been configured
// with an <EmergencyLocationInformation> element [...] received [...] by the procedures of clause 13.3.2; i) shall
// populate the <CurrentLocation> element of the <Report> element as indicated by the <EmergencyLocationInformation>
// element [...]; and ii) shall skip the rest of the steps; and d) if [not configured ...] i) shall include in the
// <CurrentLocation> element [...] a <CurrentCoordinate> element". Suite P.13.3 step 3: <EmergencyLocationInformation>
// <ServingEcgi/> only, the UE on a known cell.
void test_emergency_alert_location() {
  const auto alert_location = [](mcx::Client &c) {
    c.change_alert(true);
    const auto *message = mcx::fake_sip::last("MESSAGE");
    std::string text;
    if (message) {
      text = message->body;
      for (const auto &part : message->parts)
        if (part.content_type == "application/vnd.3gpp.mcptt-location-info+xml") text += part.body;
    }
    return text;
  };
  const std::string cell = "001010" + std::string(27, '0') + "1"; // MCC 001, MNC 01, cell 1 (as test_rest_states)
  for (const bool configured : {true, false}) {
    auto c = group_client();
    const auto now = mcx::monotonic_ms();
    c->location_.radio(mcx::location::Dimension::Cell, cell, now);
    c->location_.position(mcx::location::Point::at(45.0, 10.0), now);
    if (configured) {
      unsigned next = 0;
      c->location_.configure(
          mcx::location::configuration_from_json(
              {{"non_emergency", {{"coordinate", true}, {"minimum_interval", 10}}},
               {"emergency", {{"serving_ecgi", true}, {"minimum_interval", 10}}},
               {"triggers", {{{"id", "group-call"}, {"event", "GroupCallNonEmergency"}}}}},
              [&] { return "generated-" + std::to_string(++next); }),
          now);
    }
    const auto body = alert_location(*c);
    check(body.find("ReportType=\"Emergency\"") != std::string::npos,
          "TS 24.379 6.2.9.1 p2 2)a), 2)b): the alert's location-info <Report> with ReportType \"Emergency\"");
    if (configured)
      check(body.find("CurrentServingEcgi") != std::string::npos && body.find("CurrentCoordinate") == std::string::npos,
            "TS 24.379 6.2.9.1 p2 2)c)i), 2)c)ii): <EmergencyLocationInformation> <ServingEcgi/> configured: the "
            "<CurrentLocation> as it indicates (<CurrentServingEcgi>, no <CurrentCoordinate>)");
    else
      check(body.find("CurrentCoordinate") != std::string::npos,
            "TS 24.379 6.2.9.1 p2 2)d)i): no <EmergencyLocationInformation>: a <CurrentCoordinate>");
  }
}

} // namespace

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.8.1.13 within an MCData pre-established session (clause 9.2.5: the participating function's SIP
// INFO in the session's dialog, after a priority request of the communication over it was corrected, clauses 6.3.7.1.10
// and 9.2.5.2.2.1 2xx step 3): 1) 200 (OK); 3) a) an imminent peril communication on a group in the in-progress
// emergency state goes on at the emergency level: "MDIG 1", "MDIGC 1", "MDEG 2". Outside a communication over the
// session the INFO is refused.
void test_mcdata_pre_session_priority_info() {
  const std::string mcdata_psi = "sip:mcdata@mcx.test";
  auto c = harness::client([&](mcx::Json &cfg) {
    cfg["mcdata"] = {{"user_id", "sip:alice.mcdata@mcx.test"},
                     {"client_id", "urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3d"},
                     {"service_uri", mcdata_psi},
                     {"group_id", "sip:operations@mcx.test"}};
  });
  c->mcdata_pre_ = std::make_unique<mcx::Client::McdataPreSession>();
  c->mcdata_pre_->dialog = "mcdata-pre-1";
  c->mcdata_pre_->state = "established";
  mcx::mcdata::Info info;
  info.imminent_peril = false;
  info.emergency = true;
  mcx::SipMessage m;
  m.method = "INFO";
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = mcdata_psi;
  m.to_uri = "sip:alice@mcx.test";
  m.dialog_id = "mcdata-pre-1";
  m.source_address = "127.0.0.1";
  m.headers = {{"P-Asserted-Identity", "<" + mcdata_psi + ">"}, {"Info-Package", "g.3gpp.mcdata-info"}};
  m.content_type = mcx::mcdata::info_mime;
  m.body = mcx::mcdata::info_xml(info);
  m.parts = {{m.content_type, m.body}};
  check(c->incoming_clear(m).status_code == 403, "TS 24.282 9.2.5: no communication over the session, no correction");
  c->mcdata_pre_->communication = "established";
  c->mdigc_ = 3;
  c->mdig_ = 2;
  check(c->incoming_clear(m).status_code == 200, "TS 24.282 6.2.8.1.13 1): 200 (OK) within the session's dialog");
  check(c->mdig_ == 1 && c->mdigc_ == 1 && c->mdeg_ == 2,
        "TS 24.282 6.2.8.1.13 3)a): MDIG 1, MDIGC 1, MDEG 2 (the communication over the session corrected)");
}

int main() {
  test_emergency_group_call_request_granted();
  test_emergency_alert_location();
  test_emergency_alert_info_pending();
  test_priority_group_call_released_while_requested();
  test_priority_group_call_refused();
  test_imminent_group_call_and_info_correction();
  test_pre_session_priority_reinvite();
  test_in_call_priority_changes(
      "prearranged", "TS 24.379 10.1.1.2.1.3 p3 2): the upgrade's 2xx: the 6.2.8.1.4 actions (MEG 2)",
      "TS 24.379 10.1.1.2.1.4 p6 1): the refused cancel: MEG 2: in-progress",
      "TS 24.379 10.1.1.2.1.4 p6 3): the refused cancel: the MEA state reverts (MEA 3)",
      "TS 24.379 10.1.1.2.1.5 p5 1): the refused cancel, no <imminentperil-ind>: MIG 2: in-progress",
      "TS 24.379 10.1.1.2.1.4 p4 2): the cancel's 2xx: MEG 1: no-emergency");
  test_in_call_priority_changes(
      "chat", "TS 24.379 10.1.2.2.1.4 p3 2): the upgrade's 2xx: the 6.2.8.1.4 actions (MEG 2)",
      "TS 24.379 10.1.2.2.1.3 p5 1): the refused cancel: MEG 2: in-progress",
      "TS 24.379 10.1.2.2.1.3 p5 3): the refused cancel: the MEA state reverts (MEA 3)",
      "TS 24.379 10.1.2.2.1.5 p5 1): the refused cancel, no <imminentperil-ind>: MIG 2: in-progress",
      "TS 24.379 10.1.2.2.1.3 p4 1): the cancel's 2xx: MEG 1: no-emergency");
  test_imminent_state_cancel_outside_call();
  test_emergency_alert_origination();
  test_emergency_alert_cancellation();
  test_emergency_notifications();
  test_emergency_state_cancel_outside_call();
  test_adhoc_group_emergency_alert();
  test_adhoc_alert_cancel_other_user();
  test_emergency_alert_alias_and_target();
  test_combined_emergency_alert_cancel();
  test_pre_session_imminent_record();
  test_cancel_reinvite_outcomes();
  test_imminent_cancel_granted("prearranged",
                               "TS 24.379 10.1.1.2.1.5 p4 2): the cancel's 2xx: MIG 1: no-imminent-peril",
                               "TS 24.379 10.1.1.2.1.5 p4 3): the cancel's 2xx: MIGC 1: imminent-peril-gc-capable");
  test_imminent_cancel_granted("chat", "TS 24.379 10.1.2.2.1.5 p4 2): the cancel's 2xx: MIG 1: no-imminent-peril",
                               "TS 24.379 10.1.2.2.1.5 p4 3): the cancel's 2xx: MIGC 1: imminent-peril-gc-capable");
  test_chat_emergency_call_granted();
  test_emergency_alert_cancel_refused();
  test_emergency_notification_call_states();
  test_combined_cancel_outside_call_outcomes();
  test_mcdata_pre_session_priority_info();
  return harness::finish("emergency_states");
}
