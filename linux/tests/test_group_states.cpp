//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCPTT client's group call states and stored data that no capture shows (the class 3 items of the
// conformance suite's docs/mcptt/STEP4_P23_GROUP.csv and STEP4_P23_EMERGENCY.csv for group calls, ad hoc group calls,
// remote group selection, remotely initiated group calls, regroups and the pre-established session; the outcome of each
// item in docs/STEP4_UNIT_TESTS.md). The Client is driven in-process (tests/client_harness.hpp): a request the
// participating function sends is handed to Client::incoming as the SIP engine would, a request the client sends is
// answered through its recorded handler, a media plane message goes to the pre-established session handler. Each check
// asserts what the cited item requires, read from the specification's text.
//
// How the client keeps the states of TS 24.379 annex G (read from the client only to know where to look):
//   MEG 2 "in-progress" / MEG 1: Client::emergency_ true / false (the live group's view);
//   MIG 2 "in-progress" / MIG 1: Client::imminent_ true / false (and imminent_group_states_, kept for the cancellation
//     outside a call of clause 10.1.6.2);
//   MEA 3 "emergency-alert-initiated" (this user's own alert): Client::own_alert_initiated_; MEA 2: alert_pending_;
//   MEGC / MIGC: no variable of its own: "MEGC 2/3", "MIGC 2/3" is the client's own priority request for its call (the
//     call's mcptt-info and priority_pending_); with no call of its own and nothing pending the client is in "MEGC 1" /
//     "MIGC 1";
//   MEAGC, MEAG, MIAGC, MIAG (annex G.14 to G.18): Client::adhoc_states_ (numbers, client_rules::AdhocPriorityStates),
//     the ad hoc call's level also in adhoc_priority_ ("emergency", "imminent", "normal").
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19).

#include "client_harness.hpp"

#include <ctime>

namespace {

using harness::check;
using mcx::Client;
using mcx::McpttInfo;
using mcx::SipCallState;
using mcx::SipMessage;
using mcx::SipResponse;

const std::string bob = "sip:bob.mcptt@mcx.test";
const std::string alice = "sip:alice.mcptt@mcx.test";
const std::string operations = "sip:operations@mcx.test";

//------------------------------------------------------------------------------
// Helper: the client under test, authorised and affiliated to its group, the server's media address the lab's
// (127.0.0.1), ad hoc group calls allowed over the pre-established session.
std::unique_ptr<Client> ready_client(bool protect_media = false) {
  auto c = harness::client([protect_media](mcx::Json &cfg) {
    cfg["server_address"] = "127.0.0.1";
    cfg["mcptt"]["adhoc_support"] = "assume";
    cfg["mcptt"]["allowed_groups"] = {operations, "sip:operations-south@mcx.test"};
    if (protect_media) cfg["security"] = {{"protect_media", true}};
  });
  c->authorized_ = c->affiliated_ = c->registered_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  c->preconfigured_use_only_[operations] = false; // the group document read: calls allowed (no HTTP in the test)
  return c;
}

//------------------------------------------------------------------------------
// Helper: run what the client scheduled for its run loop.
void drain(Client &c) {
  while (!c.pending_.empty()) {
    auto task = std::move(c.pending_.front());
    c.pending_.pop_front();
    task();
  }
}

//------------------------------------------------------------------------------
// The server's media of a call: the lab's address, its floor control SSRC.
mcx::MediaDescription server_media(const Client &c, std::optional<std::uint8_t> floor_priority = 5) {
  auto m = c.local_;
  m.address = m.floor_address = "127.0.0.1";
  m.audio_port = 31000;
  m.rtcp_port = 31001;
  m.floor_port = 31002;
  m.floor_ssrc = 0x1234;
  m.audio_ssrc = 0x5678;
  m.queueing = false;
  m.implicit_request = m.granted = false;
  m.floor_priority = floor_priority;
  return m;
}

//------------------------------------------------------------------------------
// A request of the participating function (From and P-Asserted-Identity its PSI, from the trusted core) to alice, with
// an MCPTT-Info body.
SipMessage server_request(const Client &c, const std::string &method, const McpttInfo &info,
                          const std::string &dialog = "fake-dialog-in") {
  SipMessage m;
  m.method = method;
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = c.service();
  m.to_uri = "sip:alice@mcx.test";
  m.call_id = m.dialog_id = dialog;
  m.source_address = "127.0.0.1";
  m.headers = {{"P-Asserted-Identity", "<" + c.service() + ">"}};
  m.content_type = mcx::mcptt_mime;
  m.body = mcx::mcptt_info_xml(info);
  m.parts = {{m.content_type, m.body}};
  return m;
}

//------------------------------------------------------------------------------
// The MCPTT-Info of a group call (or its re-INVITE) the participating function sends to alice.
McpttInfo group_info(const std::string &session_type = "prearranged") {
  McpttInfo info;
  info.session_type = session_type;
  info.request_uri = alice;
  info.calling_user = bob;
  info.calling_group = operations;
  return info;
}

//------------------------------------------------------------------------------
// Helper: a group call of alice's in progress (dialog "fake-dialog-in"), its media negotiated.
void in_group_call(Client &c, const std::string &type = "prearranged") {
  c.dialog_ = "fake-dialog-in";
  c.call_type_ = type;
  c.remote_ = server_media(c);
  c.status_["call_state"] = "active";
}

//------------------------------------------------------------------------------
// Helper: an established pre-established session not in use (TS 24.380 clause 9.2.2: 'U: Pre-established session not
// in use'), its media negotiated.
void pre_session(Client &c) {
  auto s = std::make_unique<Client::PreSession>();
  s->dialog = "fake-pre-session";
  s->uri = "sip:pre-session-1@mcx.test";
  s->local = c.local_;
  s->remote = server_media(c, std::nullopt);
  s->control = std::make_unique<mcx::PreEstablishedClient>(s->local.floor_ssrc);
  s->control->started();
  s->control->set_ssrc(s->remote->floor_ssrc);
  s->state = "established";
  c.pre_session_ = std::move(s);
}

// A pre-established session call control message from the participating function (TS 24.380 clause 8.3).
mcx::PreEstablishedMessage pre_message(mcx::PreEstablishedMessageType type, const std::string &group = {},
                                       mcx::PreEstablishedSessionType session = mcx::PreEstablishedSessionType::Chat) {
  mcx::PreEstablishedMessage m;
  m.type = type;
  m.session_identity = "sip:session-1@mcx.test";
  m.group_identity = group;
  m.session_type = session;
  return m;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.2: "Upon receipt of an initial SIP INVITE request [...] 4) if the SIP INVITE request
// contains [...] <emergency-ind> [...] "true": [...] b) shall set the MCPTT emergency group state to "MEG 2:
// in-progress"; c) shall set the MCPTT imminent peril group state to "MIG 1: no-imminent-peril"; and d) shall set the
// MCPTT imminent peril group call state to "MIGC 1: imminent-peril-gc-capable"; otherwise 5) if [...]
// <imminentperil-ind> [...] "true": [...] b) shall set the MCPTT imminent peril group state to "MIG 2: in-progress"".
// Clause 10.1.2.2.1.6 has the same steps for a chat group call: 3) b), c), d) and 4) b).
// The citations are given whole by the caller ("TS 24.379 <clause> p3 <item>").
void group_invite_priority(const std::string &session_type, const std::string &clause, const std::string &meg,
                           const std::string &mig1, const std::string &migc1, const std::string &mig2) {
  const std::string tag;
  {
    auto c = ready_client();
    // The group was in an imminent peril state (MIG 2: in-progress) before the emergency call.
    c->imminent_ = true;
    c->imminent_group_states_[operations] = "MIG 2: in-progress";
    auto info = group_info(session_type);
    info.emergency = true;
    info.alert = false;
    auto m = server_request(*c, "INVITE", info);
    m.remote_media = server_media(*c);
    check(c->incoming(m).status_code == 200, (clause + ": the emergency group call is accepted").c_str());
    check(c->emergency_, (tag + meg + ": MEG 2: in-progress").c_str());
    check(!c->imminent_, (tag + mig1 + ": MIG 1: no-imminent-peril").c_str());
    // MIG 1 also in the per-group imminent peril state the client keeps (clause 10.1.6.2).
    check(c->imminent_group_states_.value(operations, std::string{}) != "MIG 2: in-progress",
          (tag + mig1 + ": MIG 1 in the group's kept imminent peril state (imminent_group_states_)").c_str());
    // MIGC 1: the client holds no imminent peril request of its own for the call.
    check(!c->priority_pending_ && !c->imminent_, (tag + migc1 + ": MIGC 1: imminent-peril-gc-capable").c_str());
  }
  {
    auto c = ready_client();
    auto info = group_info(session_type);
    info.imminent_peril = true;
    auto m = server_request(*c, "INVITE", info);
    m.remote_media = server_media(*c);
    check(c->incoming(m).status_code == 200, (clause + ": the imminent peril call is accepted").c_str());
    check(c->imminent_ && !c->emergency_, (tag + mig2 + ": MIG 2: in-progress").c_str());
  }
}

void test_prearranged_invite_priority() {
  group_invite_priority("prearranged", "10.1.1.2.1.2", "TS 24.379 10.1.1.2.1.2 p3 4)b)",
                        "TS 24.379 10.1.1.2.1.2 p3 4)c)", "TS 24.379 10.1.1.2.1.2 p3 4)d)",
                        "TS 24.379 10.1.1.2.1.2 p3 5)b)");
}

void test_chat_invite_priority() {
  group_invite_priority("chat", "10.1.2.2.1.6", "TS 24.379 10.1.2.2.1.6 p3 3)b)", "TS 24.379 10.1.2.2.1.6 p3 3)c)",
                        "TS 24.379 10.1.2.2.1.6 p3 3)d)", "TS 24.379 10.1.2.2.1.6 p3 4)b)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.2.2.1.6 13) "shall interact with the media plane as specified in 3GPP TS 24.380" (and clause
// 10.1.1.2.1.6 12) for a re-INVITE): the media plane of the call takes the negotiated media control parameters, in
// particular the "mc_priority" of the offer (TS 24.380 clause 14.3.3: the highest floor priority this client may ask
// for); the floor control itself is judged by the TS 24.380 checks of the suite.
void test_group_media_plane_interaction() {
  {
    auto c = ready_client();
    auto m = server_request(*c, "INVITE", group_info("chat"));
    m.remote_media = server_media(*c, 7);
    const auto r = c->incoming(m);
    check(r.status_code == 200 && r.local_media.has_value(), "TS 24.379 10.1.2.2.1.6 13): answered with the media");
    check(c->local_.floor_priority == std::optional<std::uint8_t>(7),
          "TS 24.379 10.1.2.2.1.6 13): the media plane takes the offered mc_priority (TS 24.380 14.3.3)");
    check(c->dialog_ == "fake-dialog-in" && c->call_type_ == "chat",
          "TS 24.379 10.1.2.2.1.6 13): the call's media plane is the chat call's");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    c->local_.floor_priority = 5;
    auto info = group_info();
    info.emergency = true;
    auto m = server_request(*c, "INVITE", info);
    m.remote_media = server_media(*c, 9);
    check(c->incoming(m).status_code == 200, "TS 24.379 10.1.1.2.1.6 12): the re-INVITE accepted");
    check(c->local_.floor_priority == std::optional<std::uint8_t>(9),
          "TS 24.379 10.1.1.2.1.6 12): the media plane takes the re-INVITE's mc_priority (TS 24.380 14.3.3)");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.6 ("This clause covers both on-demand session and pre-established sessions"), and clause
// 10.1.2.2.1.2 with the same items for a chat group call: "Upon receipt of a SIP re-INVITE request the MCPTT client:
// 1) if [...] <emergency-ind> [...] "true": [...] c) shall set the MCPTT emergency group state to "MEG 2: in-progress";
// d) shall set the MCPTT imminent peril group state to "MIG 1: no-imminent-peril"; and e) shall set the MCPTT imminent
// peril group call state to "MIGC 1: imminent-peril-gc-capable"; 2) if [...] <imminentperil-ind> [...] "true": [...]
// b) shall set the MCPTT imminent peril group state to "MIG 2: in-progress"; 3) if [...] <emergency-ind> [...]
// "false": [...] b) if [...] <alert-ind> [...] "false": [...] ii) if [...] <originated-by> [...]: B) if the MCPTT ID
// contained in the <originated-by> element is the MCPTT ID of the receiving MCPTT user shall set the MCPTT emergency
// alert state to "MEA 1: no-alert"; c) shall set the MCPTT emergency group state to "MEG 1: no-emergency"; and d) if
// the MCPTT emergency group call state of the group is set to "MEGC 3: emergency-call-granted", shall set [...] "MEGC
// 1: emergency-gc-capable"; 4) if [...] <imminentperil-ind> [...] "false": [...] b) shall set the MCPTT imminent peril
// group state to "MIG 1: no-imminent-peril"; and c) shall set the MCPTT imminent peril group call state to "MIGC 1:
// imminent-peril-gc-capable"".
void group_reinvite_priority(const std::string &type, const std::string &clause, bool over_pre_session) {
  const std::string tag = "TS 24.379 " + clause + " ";
  const std::string suffix = over_pre_session ? " (pre-established session)" : "";
  const auto call = [&](Client &c) {
    if (over_pre_session) {
      pre_session(c);
      c.dialog_ = "pre-call-1";
      c.call_type_ = type;
      c.remote_ = c.pre_session_->remote;
      c.status_["call_state"] = "active";
    } else
      in_group_call(c, type);
  };
  const auto deliver = [&](Client &c, const McpttInfo &info) {
    auto m = server_request(c, "INVITE", info, over_pre_session ? "fake-pre-session" : "fake-dialog-in");
    m.remote_media = over_pre_session ? *c.pre_session_->remote : server_media(c);
    return c.incoming(m).status_code;
  };
  // 1) emergency-ind true, during an imminent peril call.
  {
    auto c = ready_client();
    call(*c);
    c->imminent_ = true;
    c->imminent_group_states_[operations] = "MIG 2: in-progress";
    auto info = group_info(type);
    info.emergency = true;
    check(deliver(*c, info) == 200, (tag + "1): re-INVITE accepted" + suffix).c_str());
    check(c->emergency_, (tag + "1)c): MEG 2: in-progress" + suffix).c_str());
    check(!c->imminent_, (tag + "1)d): MIG 1: no-imminent-peril" + suffix).c_str());
    check(c->imminent_group_states_.value(operations, std::string{}) != "MIG 2: in-progress",
          (tag + "1)d): MIG 1 in the group's kept imminent peril state (imminent_group_states_)" + suffix).c_str());
    check(!c->imminent_ && !c->priority_pending_, (tag + "1)e): MIGC 1: imminent-peril-gc-capable" + suffix).c_str());
  }
  // 2) imminentperil-ind true.
  {
    auto c = ready_client();
    call(*c);
    auto info = group_info(type);
    info.imminent_peril = true;
    check(deliver(*c, info) == 200, (tag + "2): re-INVITE accepted" + suffix).c_str());
    check(c->imminent_, (tag + "2)b): MIG 2: in-progress" + suffix).c_str());
  }
  // 3) emergency-ind false with alert-ind false and originated-by alice: the cancellation of alice's own alert in the
  // call alice upgraded (MEGC 3: emergency-call-granted, her alert MEA 3).
  {
    auto c = ready_client();
    call(*c);
    c->emergency_ = true;
    c->emergency_state_ = true;
    c->own_alert_initiated_ = true;
    c->alerts_ = {alice};
    auto info = group_info(type);
    info.emergency = false;
    info.alert = false;
    info.originated_by = alice;
    check(deliver(*c, info) == 200, (tag + "3): re-INVITE accepted" + suffix).c_str());
    check(!c->emergency_, (tag + "3)c): MEG 1: no-emergency" + suffix).c_str());
    check(!c->emergency_ && !c->priority_pending_,
          (tag + "3)d): MEGC 3 -> MEGC 1: emergency-gc-capable" + suffix).c_str());
    check(!c->alerts_.contains(alice), (tag + "3)b)ii)B): alice's alert no longer listed" + suffix).c_str());
    check(!c->own_alert_initiated_,
          (tag + "3)b)ii)B): MEA 1: no-alert (the user's own alert no longer initiated)" + suffix).c_str());
    // Another user's alert cancelled: the item applies to the receiving user's own MCPTT ID only.
    auto d = ready_client();
    call(*d);
    d->emergency_ = true;
    d->alerts_ = {bob};
    info.originated_by = bob;
    deliver(*d, info);
    check(!d->alerts_.contains(bob) && !d->emergency_, (tag + "3)c): another user's cancellation: MEG 1" + suffix).c_str());
  }
  // 4) imminentperil-ind false.
  {
    auto c = ready_client();
    call(*c);
    c->imminent_ = true;
    c->imminent_group_states_[operations] = "MIG 2: in-progress";
    auto info = group_info(type);
    info.imminent_peril = false;
    check(deliver(*c, info) == 200, (tag + "4): re-INVITE accepted" + suffix).c_str());
    check(!c->imminent_, (tag + "4)b): MIG 1: no-imminent-peril" + suffix).c_str());
    check(c->imminent_group_states_.value(operations, std::string{}) != "MIG 2: in-progress",
          (tag + "4)b): MIG 1 in the group's kept imminent peril state (imminent_group_states_)" + suffix).c_str());
    check(!c->imminent_ && !c->priority_pending_, (tag + "4)c): MIGC 1: imminent-peril-gc-capable" + suffix).c_str());
  }
}

// The items group_reinvite_priority asserts (its checks name them after the clause), on demand and over the
// pre-established session: TS 24.379 10.1.1.2.1.6 p2 1)c), 1)d), 1)e), 2)b), 3)b)ii)B), 3)c), 3)d), 4)b), 4)c).
void test_prearranged_reinvite_priority() {
  group_reinvite_priority("prearranged", "10.1.1.2.1.6", false);
  group_reinvite_priority("prearranged", "10.1.1.2.1.6", true);
}

// The same items for a chat group call: TS 24.379 10.1.2.2.1.2 p2 1)c), 1)d), 1)e), 2)b), 3)b)ii)B), 3)c), 3)d), 4)b),
// 4)c).
void test_chat_reinvite_priority() {
  group_reinvite_priority("chat", "10.1.2.2.1.2", false);
  group_reinvite_priority("chat", "10.1.2.2.1.2", true);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.2.2.2.1, its paragraph "On call release by interaction with the media plane as specified in
// clause 9.2.2 of 3GPP TS 24.380 [5] if the sent SIP REFER request was a request for an MCPTT emergency group call or an
// MCPTT imminent peril group call, the MCPTT client shall perform the procedures specified in clause 6.2.8.1.17", whose
// 1) (MEGC 2: emergency-call-requested) a) MEGC 1, b) MEG 4 -> MEG 1, c) MEA 2 -> MEA 1; 2) (MIGC 2) a) MIG 4 -> MIG 1,
// b) MIGC 1; 3) (granted) a) MEGC 1. Driven: the chat emergency call over the pre-established session (REFER), the
// participating function's Disconnect (TS 24.380 clause 9.2.2.4.5) before and after the grant (clause 6.2.8.1.16).
void test_chat_pre_session_release() {
  {
    auto c = ready_client();
    pre_session(*c);
    c->group_call_command("chat emergency");
    check(mcx::fake_sip::last("REFER") && c->call_over_pre_session(),
          "10.1.2.2.2.1: the chat emergency call is set up by REFER");
    harness::answer_last("REFER", harness::response(200));
    c->pre_session_message(pre_message(mcx::PreEstablishedMessageType::Disconnect));
    check(c->dialog_.empty() && c->call_type_.empty() && !c->priority_pending_,
          "TS 24.379 10.1.2.2.2.1 p7 -> 6.2.8.1.17 p2 1)a): the call released: MEGC 1");
    check(!c->emergency_, "TS 24.379 10.1.2.2.2.1 p7 -> 6.2.8.1.17 p2 1)b): MEG 1: no-emergency");
    check(!c->own_alert_initiated_ && c->alert_pending_.empty(),
          "TS 24.379 10.1.2.2.2.1 p7 -> 6.2.8.1.17 p2 1)c): MEA 1: no-alert");
  }
  {
    auto c = ready_client();
    pre_session(*c);
    c->group_call_command("chat emergency");
    harness::answer_last("REFER", harness::response(200));
    auto reinvite = server_request(*c, "INVITE", group_info("chat"), "fake-pre-session");
    reinvite.remote_media = *c->pre_session_->remote;
    check(c->incoming(reinvite).status_code == 200, "10.1.2.2.2.1: the participating function's re-INVITE answered");
    c->pre_session_message(pre_message(mcx::PreEstablishedMessageType::Connect, operations));
    check(c->status_.value("call_state", "") == "active", "10.1.2.2.2.1: the call over the session connected");
    c->pre_session_message(pre_message(mcx::PreEstablishedMessageType::Disconnect));
    check(c->dialog_.empty() && !c->priority_pending_,
          "TS 24.379 10.1.2.2.2.1 p7 -> 6.2.8.1.17 p2 3)a): MEGC 1: emergency-gc-capable");
  }
  {
    auto c = ready_client();
    pre_session(*c);
    c->group_call_command("chat imminent");
    harness::answer_last("REFER", harness::response(200));
    c->pre_session_message(pre_message(mcx::PreEstablishedMessageType::Disconnect));
    check(c->dialog_.empty() && !c->imminent_, "TS 24.379 10.1.2.2.2.1 p7 -> 6.2.8.1.17 p2 2)a), 2)b): MIG 1, MIGC 1");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.4.2.1, on the "SIP MESSAGE request for group selection change response for terminating
// client": "1) shall determine the success or failure of the sent group selection change request from the value of
// the <selected-group-change-outcome> element [...]".
void test_remote_selection_outcome() {
  for (const std::string outcome : {"success", "fail"}) {
    auto c = ready_client();
    c->mcptt_procedures_.selection_result = {{"target", bob}, {"group", operations}, {"status", 200},
                                             {"warning", ""},  {"outcome", ""},       {"request", 1}};
    McpttInfo info;
    info.request_uri = alice;
    info.calling_user = bob;
    info.calling_group = operations;
    info.service = {{"response-type", "group-selection-change-response"}, {"selected-group-change-outcome", outcome}};
    check(c->incoming(server_request(*c, "MESSAGE", info)).status_code == 200, "10.1.4.2.1: the response accepted");
    drain(*c);
    check(c->mcptt_procedures_.selection_result.value("outcome", std::string{}) == outcome,
          "TS 24.379 10.1.4.2.1 1) (response paragraph): the outcome from <selected-group-change-outcome>");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.4.2.2: "Upon receiving a "SIP MESSAGE request for group selection change request for
// terminating client" [...] 2) if [...] the <affiliation-required> element was not present [...]: a) shall change the
// MCPTT client's selected group to the MCPTT group identified by the contents of the <mcptt-calling-group-id> [...]; and
// b) shall determine the success or failure of the change of selected group action". Partial: the change to another
// group reads its group document from the GMS over HTTPS, which the harness has no stand-in for; driven here: the
// request naming the group already selected (selected group = the requested one, outcome "success") and one naming a
// group the client cannot select (not provisioned: no change, outcome "fail").
void test_remote_selection_target() {
  for (const std::string &group : {operations, std::string("sip:not-provisioned@mcx.test")}) {
    auto c = ready_client();
    McpttInfo info;
    info.request_uri = alice;
    info.calling_user = bob;
    info.calling_group = group;
    info.service = {{"request-type", "group-selection-change-request"}};
    c->incoming(server_request(*c, "MESSAGE", info));
    drain(*c);
    const bool selectable = group == operations;
    check(c->group() == operations, selectable
                                        ? "TS 24.379 10.1.4.2.2 2)a): the selected group is the requested one"
                                        : "TS 24.379 10.1.4.2.2 2)a): a group the client cannot select leaves the selection");
    check(c->mcptt_procedures_.selection.value("outcome", std::string{}) == (selectable ? "success" : "fail"),
          "TS 24.379 10.1.4.2.2 2)b): the success or failure of the change determined");
  }
}

//------------------------------------------------------------------------------
// Helpers of the remote group selection with affiliation required (TS 24.379 clause 10.1.4.2.2 step 1)): the request
// of bob for alice's selected group (operations, which alice has left, so that step 1 a) has a PUBLISH to send), and
// the participating function's affiliation status NOTIFY (clause 9.2.1.3) on alice's subscription, with a <p-id> when a
// PUBLISH caused it.
std::unique_ptr<Client> selection_client() {
  auto c = ready_client();
  c->left_selected_ = true; // the user is not interested in the selected group (TS 24.379 9.2.1.2 5) c))
  c->affiliation_statuses_ = mcx::Json::object();
  return c;
}

McpttInfo selection_request_info() {
  McpttInfo info;
  info.request_uri = alice;
  info.calling_user = bob;
  info.calling_group = operations;
  info.service = {{"request-type", "group-selection-change-request"}, {"affiliation-required", "true"}};
  return info;
}

SipMessage affiliation_notification(const Client &c, const std::string &dialog, const std::string &publication_id,
                                    const std::vector<std::string> &groups, const std::string &state = "active") {
  SipMessage m;
  m.method = "NOTIFY";
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = c.service();
  m.to_uri = "sip:alice@mcx.test";
  m.call_id = m.dialog_id = dialog;
  m.source_address = "127.0.0.1";
  m.headers = {{"Event", "presence"}, {"Subscription-State", state}, {"P-Asserted-Identity", "<" + c.service() + ">"}};
  m.content_type = "application/pidf+xml";
  m.body = mcx::affiliation_xml({alice, c.client_id(), publication_id, groups, {}}, true);
  m.parts = {{m.content_type, m.body}};
  return m;
}

// The group selection change response of step 3), if the client sent one after `before` requests: its outcome.
std::string selection_response_outcome(std::size_t before) {
  const auto &sent = mcx::fake_sip::sent();
  for (std::size_t i = before; i < sent.size(); ++i) {
    if (sent[i].method != "MESSAGE" || sent[i].body.find("group-selection-change-response") == std::string::npos)
      continue;
    if (sent[i].body.find(">success<") != std::string::npos) return "success";
    if (sent[i].body.find(">fail<") != std::string::npos) return "fail";
    return "?";
  }
  return "";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.4.2.2 1): "if the received SIP MESSAGE request contains [...] an <affiliation-required> element
// set to a value of "true": a) shall invoke the procedures of clause 9.2.1.2 to affiliate to the MCPTT group [...];
// b) if the MCPTT client has not already invoked the procedures of clause 9.2.1.3, shall invoke the procedures of
// clause 9.2.1.3; and c) upon receiving a SIP NOTIFY request including a <p-id> element set to a value matching the
// <p-id> value included in the SIP PUBLISH request sent in step 1) a) [...] shall determine if the affiliation
// procedure [...] was successful"; then 2) the change and 3) the response. Suite P.12.15 on the real bench: the
// subscription ended (in-dialog SUBSCRIBE Expires 0, terminating NOTIFY), the request answered by a PUBLISH only, no
// SUBSCRIBE and no response. An ended subscription no longer brings the NOTIFY of step 1 c), so 1 b) applies.
void test_remote_selection_affiliation_subscription() {
  {
    // The subscription ended before the request: subscribe (9.2.1.3), then affiliate, then answer.
    auto c = selection_client();
    c->subscription_ = "affiliation-dialog";
    c->affiliation_notify(affiliation_notification(*c, "affiliation-dialog", "", {}, "terminated;reason=timeout"));
    check(c->subscription_.empty(), "9.2.1.3 / RFC 6665 4.1.3: the terminating NOTIFY ends the subscription");
    const auto before = mcx::fake_sip::sent().size();
    const auto subscribes = mcx::fake_sip::count("SUBSCRIBE"), publishes = mcx::fake_sip::count("PUBLISH");
    c->incoming(server_request(*c, "MESSAGE", selection_request_info()));
    drain(*c);
    const auto *subscribe = mcx::fake_sip::count("SUBSCRIBE") > subscribes ? mcx::fake_sip::last("SUBSCRIBE") : nullptr;
    check(subscribe && subscribe->event == "presence" && subscribe->target == c->service() &&
              subscribe->body.find("application/simple-filter+xml") != std::string::npos &&
              subscribe->body.find(alice) != std::string::npos,
          "TS 24.379 10.1.4.2.2 1)b): no subscription in force: an initial SUBSCRIBE of 9.2.1.3 (Event presence, to "
          "the PSI, <mcptt-request-uri> the user, the simple-filter of 9.2.1.3 7))");
    if (!subscribe) return;
    const bool accept = std::any_of(subscribe->headers.begin(), subscribe->headers.end(), [](const auto &h) {
      return h.name == "Accept" && h.value == "application/pidf+xml";
    });
    check(accept, "TS 24.379 9.2.1.3 6): Accept application/pidf+xml");
    check(!c->subscription_.empty() && c->subscription_ == subscribe->dialog,
          "TS 24.379 10.1.4.2.2 1)b): the new subscription is the client's affiliation status subscription");
    check(mcx::fake_sip::count("PUBLISH") == publishes && selection_response_outcome(before).empty(),
          "TS 24.379 10.1.4.2.2 1)a), 1)c): the PUBLISH once the subscription is in force (its NOTIFY reaches it)");
    // The subscription's first NOTIFY (current state, no <p-id>) does not decide step 1 c).
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, "", {}));
    drain(*c);
    harness::answer_last("SUBSCRIBE", harness::response(200, {{"Expires", "4294967295"}}));
    drain(*c);
    const auto *publish = mcx::fake_sip::count("PUBLISH") > publishes ? mcx::fake_sip::last("PUBLISH") : nullptr;
    check(publish && publish->body.find(operations) != std::string::npos && !c->mcptt_sent_pid_.empty() &&
              publish->body.find(c->mcptt_sent_pid_) != std::string::npos,
          "TS 24.379 10.1.4.2.2 1)a): the PUBLISH of 9.2.1.2 affiliating to the group, with its <p-id>");
    check(selection_response_outcome(before).empty(),
          "TS 24.379 10.1.4.2.2 1)c): no response before the NOTIFY with the PUBLISH's <p-id>");
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, "another-p-id", {operations}));
    drain(*c);
    check(selection_response_outcome(before).empty(), "TS 24.379 10.1.4.2.2 1)c): a NOTIFY of another PUBLISH waits");
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, c->mcptt_sent_pid_, {operations}));
    drain(*c);
    check(selection_response_outcome(before) == "success",
          "TS 24.379 10.1.4.2.2 1)c), 2), 3)e)ii)B): affiliated per the NOTIFY with the <p-id>, the selection made: "
          "the response with <selected-group-change-outcome> \"success\"");
  }
  {
    // A subscription in force: 1 b) does not apply, the PUBLISH goes at once, no new SUBSCRIBE.
    auto c = selection_client();
    c->subscription_ = "affiliation-dialog";
    const auto subscribes = mcx::fake_sip::count("SUBSCRIBE"), publishes = mcx::fake_sip::count("PUBLISH");
    const auto before = mcx::fake_sip::sent().size();
    c->incoming(server_request(*c, "MESSAGE", selection_request_info()));
    drain(*c);
    check(mcx::fake_sip::count("SUBSCRIBE") == subscribes && mcx::fake_sip::count("PUBLISH") == publishes + 1,
          "TS 24.379 10.1.4.2.2 1)a), 1)b): subscription in force: the PUBLISH only, no second subscription");
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, c->mcptt_sent_pid_, {operations}));
    drain(*c);
    check(selection_response_outcome(before) == "success", "TS 24.379 10.1.4.2.2 3): the response, \"success\"");
  }
  {
    // The subscription refused: step 1 a) still affiliates, but no NOTIFY can decide 1 c): the response says "fail".
    auto c = selection_client();
    const auto publishes = mcx::fake_sip::count("PUBLISH");
    const auto before = mcx::fake_sip::sent().size();
    c->incoming(server_request(*c, "MESSAGE", selection_request_info()));
    drain(*c);
    harness::answer_last("SUBSCRIBE", harness::response(403));
    drain(*c);
    check(mcx::fake_sip::count("PUBLISH") == publishes + 1, "TS 24.379 10.1.4.2.2 1)a): the affiliation still asked for");
    check(selection_response_outcome(before) == "fail",
          "TS 24.379 10.1.4.2.2 3)e)ii)C)I): no affiliation status subscription: the affiliation not determined "
          "successful, the response with \"fail\"");
  }
  {
    // The PUBLISH refused: the affiliation failed (1 c)), the response says "fail".
    auto c = selection_client();
    c->subscription_ = "affiliation-dialog";
    const auto before = mcx::fake_sip::sent().size();
    c->incoming(server_request(*c, "MESSAGE", selection_request_info()));
    drain(*c);
    harness::answer_last("PUBLISH", harness::response(403));
    drain(*c);
    check(selection_response_outcome(before) == "fail",
          "TS 24.379 10.1.4.2.2 1)c), 3)e)ii)C)I): the affiliation failed: the response with \"fail\"");
  }
  {
    // The PUBLISH answered 412 (RFC 3903 section 5) and sent anew: the NOTIFY of the new PUBLISH decides 1 c).
    auto c = selection_client();
    c->subscription_ = "affiliation-dialog";
    c->affiliation_etag_ = "stale-etag";
    const auto before = mcx::fake_sip::sent().size();
    c->incoming(server_request(*c, "MESSAGE", selection_request_info()));
    drain(*c);
    const auto first_pid = c->mcptt_sent_pid_;
    harness::answer_last("PUBLISH", harness::response(412));
    drain(*c);
    check(c->mcptt_sent_pid_ != first_pid, "RFC 3903 5: the affiliation published anew after the 412");
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-2"}}));
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, c->mcptt_sent_pid_, {operations}));
    drain(*c);
    check(selection_response_outcome(before) == "success",
          "TS 24.379 10.1.4.2.2 1)c), 3): the NOTIFY naming the PUBLISH sent anew: the response, \"success\"");
  }
  {
    // The NOTIFY with the PUBLISH's <p-id> leaves the group out: per clause 9.3.1.2 7) the per-user affiliation
    // information has an <affiliation> element for each group the user is interested in at the client, so a group
    // not listed is not affiliated (9.2.1.3): the affiliation was not successful (1 c)), the response says "fail".
    auto c = selection_client();
    c->subscription_ = "affiliation-dialog";
    const auto before = mcx::fake_sip::sent().size();
    c->incoming(server_request(*c, "MESSAGE", selection_request_info()));
    drain(*c);
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
    c->affiliation_notify(
        affiliation_notification(*c, c->subscription_, c->mcptt_sent_pid_, {"sip:north@mcx.test"}));
    drain(*c);
    check(selection_response_outcome(before) == "fail",
          "TS 24.379 10.1.4.2.2 1)c), 3)e)ii)C)I) with 9.3.1.2 7): the NOTIFY with the <p-id> not listing the group: "
          "the affiliation failed, the response with \"fail\"");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.5.2.1, on the "SIP MESSAGE request for remotely initiated group call response for terminating
// client": "1) shall determine the success or failure of the sent remotely initiated group call request from the value
// of the <remotely-initiated-call -outcome> element [...]".
void test_remote_group_call_outcome() {
  for (const std::string outcome : {"success", "fail"}) {
    auto c = ready_client();
    McpttInfo info;
    info.request_uri = alice;
    info.calling_user = bob;
    info.service = {{"response-type", "remotely-initiated-group-call-response"},
                    {"remotely-initiated-call-outcome", outcome}};
    check(c->incoming(server_request(*c, "MESSAGE", info)).status_code == 200, "10.1.5.2.1: the response accepted");
    drain(*c);
    check(c->service_outcomes_.value("remotely-initiated-group-call-response", std::string{}) == outcome,
          "TS 24.379 10.1.5.2.1 1) (response paragraph): the outcome from <remotely-initiated-call-outcome>");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.5.2.2: "3) if according to local policy pre-established sessions are to be used for remotely
// initiated group calls and a pre-established session is available, shall invoke the procedures of clause
// 10.1.1.2.2.1 to originate an MCPTT group call [...]. Upon completion of the procedures of clause 10.1.1.2.1.1 or
// clause 10.1.1.2.2.1, the MCPTT client: 1) shall generate a SIP MESSAGE request [...] e) [...] ii) [...] A) the
// <response-type> element set to a value of "remotely-initiated-group-call-response"; B) if the procedures [...] were
// successful [...] "success"; and C) if [...] not successful [...] "fail"". Over the session the call is established
// by the Connect (TS 24.380 clause 9.2.2.3.5) after the REFER's 2xx; refused by a final response of 300 or more.
void test_remote_group_call_over_pre_session() {
  const auto response_sent = [](std::size_t before, const std::string &outcome) {
    const auto &sent = mcx::fake_sip::sent();
    for (std::size_t i = before; i < sent.size(); ++i) {
      if (sent[i].method != "MESSAGE") continue;
      std::string text = sent[i].body;
      for (const auto &part : sent[i].parts) text += part.body;
      if (text.find("remotely-initiated-group-call-response") != std::string::npos &&
          text.find(">" + outcome + "<") != std::string::npos)
        return true;
    }
    return false;
  };
  for (const bool accepted : {true, false}) {
    auto c = ready_client();
    pre_session(*c);
    McpttInfo request;
    request.request_uri = alice;
    request.calling_user = bob;
    request.calling_group = operations;
    request.service = {{"request-type", "remotely-initiated-group-call-request"}, {"notify-remote-user", "false"}};
    check(c->incoming(server_request(*c, "MESSAGE", request)).status_code == 200,
          "10.1.5.2.2: the remotely initiated group call request accepted");
    const auto refers = mcx::fake_sip::count("REFER");
    drain(*c);
    check(mcx::fake_sip::count("REFER") == refers + 1 && c->call_over_pre_session(),
          "TS 24.379 10.1.5.2.2 3): the group call originated over the pre-established session (10.1.1.2.2.1)");
    const auto before = mcx::fake_sip::sent().size();
    if (accepted) {
      harness::answer_last("REFER", harness::response(200));
      c->pre_session_message(
          pre_message(mcx::PreEstablishedMessageType::Connect, operations, mcx::PreEstablishedSessionType::Prearranged));
      check(c->status_.value("call_state", "") == "active", "10.1.1.2.2.1: the call over the session connected");
      check(response_sent(before, "success"),
            "TS 24.379 10.1.5.2.2 p2 1), 1)e)ii)A), B): the call over the session established: the remotely "
            "initiated group call response MESSAGE, \"success\"");
    } else {
      harness::answer_last("REFER", harness::response(403));
      check(response_sent(before, "fail"),
            "TS 24.379 10.1.5.2.2 p2 1), 1)e)ii)A), C): the REFER refused: the remotely initiated group call response "
            "MESSAGE, \"fail\"");
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.1 p5: "On receiving a SIP 403 (Forbidden) response with the warning text set to "120 user
// is not affiliated to this group" in a Warning header field as specified in clause 4.4 and the SIP INVITE request was
// sent with <remotely-initiated-call-request-ind> element set to "true", then the MCPTT client: 1) shall invoke the
// procedures of clause 9.2.1.2 to affiliate the MCPTT user to the targeted MCPTT group; 2) if the procedures of clause
// 9.2.1.2 were not successful: A) shall skip the rest of the steps of the present clause; 3) upon receiving a SIP NOTIFY
// request [...]: A) if the SIP NOTIFY request contains an application/pidf+xml MIME body indicating per-user
// affiliation information constructed according to clause 9.3.1, shall determine if the per user affiliation
// information indicates that the MCPTT user is affiliated; and B) if per user affiliation information in the received
// SIP NOTIFY request indicates that the MCPTT user is not affiliated to the targeted MCPTT group, shall skip the rest
// of the steps of the present clause; and 4) shall re-initiate the establishing of the session using the procedure
// defined in the present clause". The call is the one of a remotely initiated group call request (clause 10.1.5.2.2
// 2)); a skipped rest is its failure ("fail" in the response MESSAGE). Suite P.12.5 steps 18 to 25 (emulator).
namespace remote_120 {

const std::string w120 = "399 mcx.test \"120 user is not affiliated to this group\"";

bool remotely_initiated(const mcx::fake_sip::Sent &invite) {
  for (const auto &part : invite.parts)
    if (part.content_type == mcx::mcptt_mime && mcx::parse_mcptt_info(part.body).remotely_initiated_call_request == true)
      return true;
  return false;
}

bool response_sent(std::size_t before, const std::string &outcome) {
  const auto &sent = mcx::fake_sip::sent();
  for (std::size_t i = before; i < sent.size(); ++i) {
    if (sent[i].method != "MESSAGE") continue;
    std::string text = sent[i].body;
    for (const auto &part : sent[i].parts) text += part.body;
    if (text.find("remotely-initiated-group-call-response") != std::string::npos &&
        text.find(">" + outcome + "<") != std::string::npos)
      return true;
  }
  return false;
}

// Alice's client, its affiliation subscription in force, gets bob's request and places the call; the INVITE is
// refused with `status` and `warning`, and the engine ends the dialog.
std::unique_ptr<Client> refused(int status, const std::string &warning) {
  auto c = ready_client();
  c->subscription_ = "affiliation-dialog";
  c->affiliation_etag_ = "etag-0";
  McpttInfo request;
  request.request_uri = alice;
  request.calling_user = bob;
  request.calling_group = operations;
  request.service = {{"request-type", "remotely-initiated-group-call-request"}, {"notify-remote-user", "false"}};
  c->incoming(server_request(*c, "MESSAGE", request));
  drain(*c);
  const auto *invite = mcx::fake_sip::last("INVITE");
  check(invite && remotely_initiated(*invite),
        "10.1.1.2.1.1 14)g): the call of the remotely initiated request, <remotely-initiated-call-request-ind> true");
  if (!invite) return c;
  const auto dialog = invite->dialog;
  std::vector<mcx::SipHeader> headers;
  if (!warning.empty()) headers.push_back({"Warning", warning});
  harness::answer_last("INVITE", harness::response(status, headers));
  c->call_state(dialog, SipCallState::disconnected, status);
  drain(*c);
  return c;
}

} // namespace remote_120

void test_remote_group_call_not_affiliated() {
  using namespace remote_120;
  {
    // Affiliated per the NOTIFY: the session initiated again.
    // (each client built clears the record of sent requests: counted from 0)
    const std::size_t before = 0;
    auto c = refused(403, w120);
    const auto *publish = mcx::fake_sip::last("PUBLISH");
    check(publish && mcx::get_header(publish->headers, "Event") == "presence" &&
              publish->body.find(operations) != std::string::npos &&
              !c->mcptt_sent_pid_.empty() && publish->body.find(c->mcptt_sent_pid_) != std::string::npos,
          "TS 24.379 10.1.1.2.1.1 p5 1): the 403 \"120\" to the remotely initiated call's INVITE: the PUBLISH of 9.2.1.2 "
          "affiliating to the targeted group, with its <p-id>");
    check(!response_sent(before, "fail") && !response_sent(before, "success"),
          "TS 24.379 10.1.1.2.1.1 p5 3): the outcome waits for the NOTIFY");
    const auto invites = mcx::fake_sip::count("INVITE");
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, "another-p-id", {operations}));
    drain(*c);
    check(mcx::fake_sip::count("INVITE") == invites,
          "TS 24.379 10.1.1.2.1.1 p5 3): a NOTIFY of another PUBLISH does not decide");
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, c->mcptt_sent_pid_, {operations}));
    drain(*c);
    const auto *again = mcx::fake_sip::count("INVITE") == invites + 1 ? mcx::fake_sip::last("INVITE") : nullptr;
    check(again != nullptr, "TS 24.379 10.1.1.2.1.1 p5 3)A), 4): affiliated per the NOTIFY with the PUBLISH's <p-id>: "
                            "the session initiated again (a new INVITE)");
    check(again && remotely_initiated(*again),
          "TS 24.379 10.1.1.2.1.1 p5 4): the session initiated again by the present clause: "
          "<remotely-initiated-call-request-ind> \"true\" (14)g))");
    if (again) {
      harness::answer_last("INVITE", harness::response(200));
      check(response_sent(before, "success") && !response_sent(before, "fail"),
            "10.1.5.2.2 1)e)ii)B): the call initiated again succeeds: the response MESSAGE says \"success\"");
    }
  }
  {
    // The PUBLISH refused: the rest skipped.
    const std::size_t before = 0;
    auto c = refused(403, w120);
    const auto invites = mcx::fake_sip::count("INVITE");
    check(harness::answer_last("PUBLISH", harness::response(403)), "the PUBLISH of 1) sent");
    drain(*c);
    check(mcx::fake_sip::count("INVITE") == invites && response_sent(before, "fail"),
          "TS 24.379 10.1.1.2.1.1 p5 2)A): the affiliation not successful (PUBLISH refused): the rest skipped, no new "
          "INVITE (the remotely initiated call failed)");
  }
  {
    // The NOTIFY says the user is not affiliated to the group: the rest skipped.
    const std::size_t before = 0;
    auto c = refused(403, w120);
    const auto invites = mcx::fake_sip::count("INVITE");
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
    c->affiliation_notify(affiliation_notification(*c, c->subscription_, c->mcptt_sent_pid_, {}));
    drain(*c);
    check(mcx::fake_sip::count("INVITE") == invites && response_sent(before, "fail"),
          "TS 24.379 10.1.1.2.1.1 p5 3)B): the NOTIFY leaves the user not affiliated to the group: the rest skipped, no "
          "new INVITE");
  }
  {
    // Another refusal: no affiliation, the call failed.
    const std::size_t before = 0;
    auto c = refused(403, "");
    check(mcx::fake_sip::count("PUBLISH") == 0 && response_sent(before, "fail"),
          "10.1.1.2.1.1 p5: a 403 without warning 120: no affiliation, the call failed");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.2.2.2.1 p8 (a chat group call within the pre-established session): "On receiving a SIP INFO
// request where the Request-URI contains an MCPTT session ID identifying an ongoing group session, the MCPTT client
// shall follow the actions specified in clause 6.2.8.1.13". Clause 6.2.8.1.13: "Upon receiving a SIP INFO request
// within the dialog of the SIP request for a priority group call: - with the Info-Package header field containing the
// g.3gpp.mcptt-info package name; - with the application/vnd.3gpp.mcptt-info+xml MIME body [...]; and - with one or
// more of the <alert-ind>, <imminentperil-ind> and <emergency-ind> elements set [...]; the MCPTT client: 1) shall send a
// SIP 200 (OK) response to the SIP INFO request [...]; 2) if the MCPTT emergency group call state is set to "MEGC 3:
// emergency-call-granted": a) if the MCPTT emergency alert state is set to "MEA 2: emergency-alert-confirm-pending":
// [...] ii) if the <alert-ind> element is set to a value of "true", shall set the MCPTT emergency alert state to "MEA 3:
// emergency-alert-initiated"". The call over the session has no dialog of its own: the INFO comes in the session's.
// Suite 6.1.2.2 step 18B (emulator).
void test_chat_pre_session_priority_info() {
  auto c = ready_client();
  pre_session(*c);
  c->dialog_ = "pre-call-1";
  c->call_type_ = "chat";
  c->call_group_ = operations;
  c->status_["call_state"] = "active";
  c->emergency_call_granted_ = true; // "MEGC 3: emergency-call-granted"
  c->alert_pending_ = "call";        // "MEA 2: emergency-alert-confirm-pending"
  c->alert_pending_group_ = operations;
  McpttInfo info;
  info.emergency = true;
  info.alert = true;
  auto m = server_request(*c, "INFO", info, "fake-pre-session");
  m.headers.push_back({"Info-Package", "g.3gpp.mcptt-info"});
  const auto r = c->incoming(m);
  check(r.status_code == 200, "TS 24.379 10.1.2.2.2.1 p8 -> 6.2.8.1.13 1): the INFO of the chat call over the "
                              "pre-established session (in the session's dialog) answered 200 (OK)");
  check(c->alert_pending_.empty() && c->own_alert_initiated_,
        "TS 24.379 6.2.8.1.13 2)a)ii) (chat call over the pre-established session): <alert-ind> true: \"MEA 3: "
        "emergency-alert-initiated\"");
  // An INFO of another package in the session's dialog is still refused.
  auto other = server_request(*c, "INFO", info, "fake-pre-session");
  other.headers.push_back({"Info-Package", "g.3gpp.other"});
  check(c->incoming(other).status_code == 405, "6.2.8.1.13: an INFO of another package is not this clause's");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 16.2.1.3: "Upon receiving a "SIP MESSAGE request to the MCPTT client to request creation of a
// regroup using preconfigured group" [...] 3) [...] a) shall store the value of the <mcptt-regroup-uri> element as the
// temporary group identity [...]; b) if a <users-for-regroup> element is included [...] shall consider the regroup as a
// user regroup; and c) if a <groups-for-regroup> element is included [...] shall consider the regroup as a group
// regroup; 4) shall consider that the MCPTT Client is affiliated with the regroup". Clause 16.2.1.4: "Upon receiving a
// "SIP MESSAGE request to the MCPTT client to request removal of a regroup using preconfigured group" [...] 3) shall
// consider that the MCPTT client is de-affiliated from the regroup." "Affiliated with the regroup" is what the client
// does with a call on it: it takes a call on the regroup without any other affiliation.
void test_regroup_storage_and_affiliation() {
  const std::string tgi = "sip:regroup-7@mcx.test";
  const auto notice = [&](Client &c, const mcx::Regroup &regroup) {
    SipMessage m;
    m.method = "MESSAGE";
    m.request_uri = "sip:alice@mcx.test";
    m.from_uri = c.service();
    m.to_uri = "sip:alice@mcx.test";
    m.call_id = m.dialog_id = "fake-regroup";
    m.source_address = "127.0.0.1";
    m.headers = {{"P-Asserted-Identity", "<" + c.service() + ">"}};
    m.content_type = mcx::regroup_mime;
    m.body = mcx::regroup_xml(regroup);
    m.parts = {{m.content_type, m.body}};
    const auto status = c.incoming(m).status_code;
    drain(c);
    return status;
  };
  const auto call_on_regroup = [&](Client &c) {
    auto info = group_info();
    info.calling_group = tgi;
    auto m = server_request(c, "INVITE", info, "fake-dialog-regroup");
    m.remote_media = server_media(c);
    const auto status = c.incoming(m).status_code;
    c.dialog_.clear();
    c.status_["call_state"] = "idle";
    return status;
  };
  auto c = ready_client();
  c->affiliated_ = false; // no other affiliation: only the regroup's own
  mcx::Regroup group_regroup;
  group_regroup.action = "create";
  group_regroup.regroup_uri = tgi;
  group_regroup.preconfigured_group = "sip:operations-preconf@mcx.test";
  group_regroup.groups = {operations, "sip:operations-south@mcx.test"};
  check(notice(*c, group_regroup) == 200, "16.2.1.3 2): 200 (OK)");
  check(c->regroups_.contains(tgi),
        "TS 24.379 16.2.1.3 3)a): the <mcptt-regroup-uri> stored as the temporary group identity");
  check(c->regroups_.contains(tgi) && c->regroups_.at(tgi).value("groups", std::vector<std::string>{}).size() == 2 &&
            c->regroups_.at(tgi).value("users", std::vector<std::string>{}).empty(),
        "TS 24.379 16.2.1.3 3)c): <groups-for-regroup> stored: a group regroup");
  check(call_on_regroup(*c) == 200, "TS 24.379 16.2.1.3 4): affiliated with the regroup: its call is taken");
  const std::string user_tgi = "sip:regroup-8@mcx.test";
  mcx::Regroup user_regroup;
  user_regroup.action = "create";
  user_regroup.regroup_uri = user_tgi;
  user_regroup.preconfigured_group = "sip:operations-preconf@mcx.test";
  user_regroup.users = {alice, bob};
  notice(*c, user_regroup);
  check(c->regroups_.contains(user_tgi) &&
            c->regroups_.at(user_tgi).value("users", std::vector<std::string>{}) == std::vector<std::string>{alice, bob} &&
            c->regroups_.at(user_tgi).value("groups", std::vector<std::string>{}).empty(),
        "TS 24.379 16.2.1.3 3)b): <users-for-regroup> stored: a user regroup");
  mcx::Regroup removal;
  removal.action = "remove";
  removal.regroup_uri = tgi;
  check(notice(*c, removal) == 200, "16.2.1.4 2): 200 (OK)");
  check(!c->regroups_.contains(tgi), "TS 24.379 16.2.1.4 3): the regroup forgotten");
  check(call_on_regroup(*c) != 200, "TS 24.379 16.2.1.4 3): de-affiliated from the regroup: its call is not taken");
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 6.2.8.1.21 ("1) if the MCPTT emergency state is clear, shall set the MCPTT emergency state; [...]
// 3) shall set the MCPTT emergency adhoc group call state to "MEAGC 2: emergency-call-requested"; 4) shall set the
// MCPTT emergency adhoc group state of the MCPTT adhoc group to "MEAG 4: confirm-pending"") and 6.2.8.1.25 1) ("b) shall
// set the MCPTT imminent peril adhoc group call state to "MIAGC 2: imminent-peril-call-requested" state; c) shall set
// the MCPTT imminent peril adhoc group state of the MCPTT adhoc group to "MIAG 4: confirm-pending""), on the user's
// request, on demand (INVITE, clause 17.2.2.1.1) and over the pre-established session (REFER, clause 17.2.2.2.1). The
// rules alone: test_internal_states.cpp; here the client's own request path.
void test_adhoc_priority_request() {
  for (const bool over_pre_session : {false, true}) {
    const std::string suffix = over_pre_session ? " (REFER)" : " (INVITE)";
    {
      auto c = ready_client();
      if (over_pre_session) pre_session(*c);
      check(!c->emergency_state_, "6.2.8.1.21 1): the MCPTT emergency state clear before");
      c->adhoc_call("emergency " + bob);
      check(mcx::fake_sip::count(over_pre_session ? "REFER" : "INVITE") == 1,
            ("6.2.8.1.21: the request sent" + suffix).c_str());
      check(c->emergency_state_, ("TS 24.379 6.2.8.1.21 1): the MCPTT emergency state set" + suffix).c_str());
      check(c->adhoc_states_.meagc == 2, ("TS 24.379 6.2.8.1.21 3): MEAGC 2: emergency-call-requested" + suffix).c_str());
      check(c->adhoc_states_.meag == 4, ("TS 24.379 6.2.8.1.21 4): MEAG 4: confirm-pending" + suffix).c_str());
    }
    {
      auto c = ready_client();
      if (over_pre_session) pre_session(*c);
      c->adhoc_call("imminent " + bob);
      check(c->adhoc_states_.miagc == 2,
            ("TS 24.379 6.2.8.1.25 1)b): MIAGC 2: imminent-peril-call-requested" + suffix).c_str());
      check(c->adhoc_states_.miag == 4, ("TS 24.379 6.2.8.1.25 1)c): MIAG 4: confirm-pending" + suffix).c_str());
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.22: "On receiving a SIP 2xx response to a SIP request for a priority adhoc group call [...]
// 1) if [...] "MEAGC 2: emergency-call-requested": a) shall set [...] "MEAG 2: in-progress" if it was not already set;
// b) shall set [...] "MEAGC 3: emergency-call-granted"; and c) shall set [...] "MIAGC 1: imminent-peril-gc-capable" and
// [...] "MIAG 1: no-imminent-peril"". Clause 6.2.8.1.23: "Upon receiving a SIP 4xx response, SIP 5xx response or a
// SIP 6xx response to a SIP request for a priority adhoc group call [...] 1) if [...] "MEAGC 2 [...]": a) shall set
// [...] "MEAGC 1: emergency-gc-capable"; and b) if [...] "MEAG 4: confirm-pending", shall set [...] "MEAG 1:
// no-emergency"; or 2) if [...] "MIAGC 2 [...]": a) if [...] "MIAG 1: confirm-pending" (confirm-pending is MIAG 4,
// annex G.18), shall set [...] "MIAG 1: no-imminent-peril"". The final responses through the client's handlers (the
// rules alone: test_internal_states.cpp).
void test_adhoc_priority_response() {
  McpttInfo answer;
  answer.calling_group = "sip:adhoc-1@mcx.test";
  answer.session_type = "adhoc";
  {
    auto c = ready_client();
    c->adhoc_call("emergency " + bob);
    harness::answer_last("INVITE", harness::response(200, {}, mcx::mcptt_info_xml(answer)));
    check(c->adhoc_states_.meag == 2, "TS 24.379 6.2.8.1.22 1)a): MEAG 2: in-progress");
    check(c->adhoc_states_.meagc == 3, "TS 24.379 6.2.8.1.22 1)b): MEAGC 3: emergency-call-granted");
    check(c->adhoc_states_.miagc == 1 && c->adhoc_states_.miag == 1, "TS 24.379 6.2.8.1.22 1)c): MIAGC 1, MIAG 1");
    // TS 24.379 17.2.2.1.1 p4 6): the 2xx to the request for a priority ad hoc group call: the 6.2.8.1.22 actions.
    check(c->adhoc_states_.meagc == 3 && c->adhoc_states_.meag == 2,
          "TS 24.379 17.2.2.1.1 p4 6): the 2xx to the priority ad hoc INVITE: the clause 6.2.8.1.22 actions (MEAGC 3, "
          "MEAG 2)");
  }
  for (const int status : {403, 500, 603}) {
    auto c = ready_client();
    c->adhoc_call("emergency " + bob);
    harness::answer_last("INVITE", harness::response(status));
    check(c->adhoc_states_.meagc == 1, "TS 24.379 6.2.8.1.23 1)a): MEAGC 1: emergency-gc-capable");
    check(c->adhoc_states_.meag == 1, "TS 24.379 6.2.8.1.23 1)b): MEAG 4 -> MEAG 1: no-emergency");
    auto d = ready_client();
    d->adhoc_call("imminent " + bob);
    harness::answer_last("INVITE", harness::response(status));
    check(d->adhoc_states_.miag == 1, "TS 24.379 6.2.8.1.23 2)a): MIAG 4 (confirm-pending) -> MIAG 1: no-imminent-peril");
    check(d->adhoc_states_.miagc == 1, "6.2.8.1.23 2)b): MIAGC 1");
    // TS 24.379 17.2.2.1.1 p5 2): the 4xx-6xx to the request for a priority ad hoc group call: the 6.2.8.1.23 actions.
    check(c->adhoc_states_.meagc == 1 && c->adhoc_states_.meag == 1 && d->adhoc_states_.miagc == 1 &&
              d->adhoc_states_.miag == 1,
          "TS 24.379 17.2.2.1.1 p5 2): the 4xx-6xx to the priority ad hoc INVITE: the clause 6.2.8.1.23 actions");
  }
  {
    // Over the pre-established session: the REFER's 4xx (clause 17.2.2.2.1, 4xx-6xx step 2 -> 6.2.8.1.23).
    auto c = ready_client();
    pre_session(*c);
    c->adhoc_call("emergency " + bob);
    harness::answer_last("REFER", harness::response(486));
    check(c->adhoc_states_.meagc == 1 && c->adhoc_states_.meag == 1,
          "TS 24.379 6.2.8.1.23 1)a), 1)b): the REFER refused: MEAGC 1, MEAG 1");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.1, "On receiving a SIP 4xx response, a SIP 5xx response or a SIP 6xx response to the SIP
// INVITE request: 1) shall interact with the user plane as specified in 3GPP TS 24.380": the floor participant of the
// call being set up, which this client's implicit floor request put in 'U: pending Request' (TS 24.380 clause
// 6.2.4.2.2), takes the call release (TS 24.380 clause 6.2.4.7.2, 'MCPTT call release - 1'): 1. "shall stop sending
// floor control messages and stop all running timers"; 2. the client stops sending RTP media (the talk burst prepared
// for the implicit request is dropped).
void test_adhoc_refused_media_plane() {
  const auto wav = std::filesystem::temp_directory_path() / ("mcx-unit-adhoc-" + std::to_string(getpid()) + ".wav");
  mcx::write_wav(wav, std::vector<std::int16_t>(1600, 0));
  for (const int status : {403, 500, 603}) {
    auto c = ready_client();
    c->next_implicit_ = Client::ImplicitChoice{true, wav.string()};
    c->adhoc_call(bob);
    const auto dialog = c->dialog_;
    check(!dialog.empty() && !c->transmit_.empty() && c->implicit_offered_,
          "17.2.2.1.1 14): the ad hoc INVITE with an implicit floor request (its talk burst prepared)");
    harness::answer_last("INVITE", harness::response(status));
    c->call_state(dialog, SipCallState::disconnected, status);
    const auto later = mcx::monotonic_ms() + 600000;
    check(c->floor_timers_.tick(later).empty(),
          "TS 24.379 17.2.2.1.1 p5 1) (TS 24.380 6.2.4.7.2 1.): the refused INVITE: no floor control message, no timer "
          "running");
    check(!c->talking_ && !c->requesting_ && c->transmit_.empty() && !c->implicit_offered_,
          "TS 24.379 17.2.2.1.1 p5 1) (TS 24.380 6.2.4.7.2 2.): the refused INVITE: no RTP media to send, the implicit "
          "floor request dropped");
    check(c->dialog_.empty() && c->status_.value("call_state", "") == "idle", "17.2.2.1.1: the call is released");
  }
  std::filesystem::remove(wav);
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.4.11 (Floor Taken in 'U: pending Request') item 7.: "if: a. the floor participant has
// requested the floor with pre-emptive floor priority; and b. the Floor Taken message is received as a result of the
// floor being taken by another floor participant; then remain in the 'U: pending request state'; otherwise, a. shall
// stop timer T101 (Floor Request); and b. shall enter the 'U: has no permission' state". Clause 6.2.1 NOTE: a
// pre-emptive request is one the user explicitly makes to pre-empt the current sender ("ptt preempt"), at the highest
// floor priority permitted in the call (the negotiated "mc_priority", 5 here).
void test_floor_taken_preemptive_pending() {
  using namespace mcx;
  const auto wav = std::filesystem::temp_directory_path() / ("mcx-unit-preempt-" + std::to_string(getpid()) + ".wav");
  mcx::write_wav(wav, std::vector<std::int16_t>(1600, 0));
  for (const bool preempt : {true, false}) {
    auto c = ready_client();
    in_group_call(*c);
    c->ptt_command(std::string(preempt ? "ptt preempt " : "ptt ") + wav.string());
    check(c->floor_timers_.state() == FloorParticipantState::PendingRequest &&
              c->floor_timers_.preemptive_request() == preempt,
          "TS 24.380 6.2.4.3.5: the Floor Request sent, 'U: pending Request' (pre-emptive only for \"ptt preempt\")");
    const auto request = c->floor_message(FloorType::Request);
    const auto *priority = find_floor_field(request, FloorFieldId::FloorPriority);
    if (preempt)
      check(priority && read_priority(*priority) == 5,
            "TS 24.380 6.2.1 NOTE: the pre-emptive request asks for the highest priority permitted (mc_priority 5)");
    FloorPacket taken;
    taken.type = FloorType::Taken;
    taken.ssrc = c->remote_->floor_ssrc;
    taken.fields = {granted_party_identity_field("sip:carol@mcx.test"), audio_ssrc_field(0x2222),
                    message_sequence_field(1)};
    c->floor_message(taken, false);
    const auto later = mcx::monotonic_ms() + 1500;
    const auto retried = c->floor_timers_.tick(later);
    if (preempt)
      check(c->floor_timers_.state() == FloorParticipantState::PendingRequest && c->requesting_ &&
                retried.size() == 1 && retried.front().type == FloorType::Request,
            "TS 24.380 6.2.4.4.11 7.: a pre-emptive request, the floor taken by another participant: remain in 'U: "
            "pending Request', T101 running (its expiry sends the Floor Request again, 6.2.4.4.5)");
    else
      check(c->floor_timers_.state() == FloorParticipantState::NoPermission && retried.empty(),
            "TS 24.380 6.2.4.4.11 7.a., 7.b. (otherwise): T101 stopped, 'U: has no permission'");
  }
  std::filesystem::remove(wav);
}

//------------------------------------------------------------------------------
// TS 24.380 clauses 6.2.4.3.4, 6.2.4.4.7, 6.2.4.6.6 1. ("R: RTP Media" in each state): "shall request the MCPTT client
// to start rendering the RTP media packets". The rendering is reported per talk burst: a Floor Taken (another burst)
// or a Floor Idle (the burst over, 6.2.4.3.2) ends the report, so the media of the next burst, in whatever state it
// arrives (e.g. 'U: pending Release'), is reported again with that state (Client::audio_packet).
void test_media_rendering_per_burst() {
  using namespace mcx;
  for (const auto type : {FloorType::Taken, FloorType::Idle}) {
    auto c = ready_client();
    in_group_call(*c);
    c->status_["media_rendering"] = true;
    FloorPacket packet;
    packet.type = type;
    packet.ssrc = c->remote_->floor_ssrc;
    packet.fields = {message_sequence_field(1)};
    if (type == FloorType::Taken) {
      packet.fields.push_back(granted_party_identity_field("sip:carol@mcx.test"));
      packet.fields.push_back(audio_ssrc_field(0x2222));
    }
    c->floor_message(packet, false);
    check(!c->status_.value("media_rendering", true),
          type == FloorType::Taken
              ? "TS 24.380 6.2.4.3.3 with 6.2.4.3.4 1.: a Floor Taken starts another talk burst: its RTP media is "
                "reported rendered anew"
              : "TS 24.380 6.2.4.3.2 with 6.2.4.6.6 1.: a Floor Idle ends the talk burst: the next RTP media is "
                "reported rendered anew");
  }
  check(std::string(Client::floor_state_name(FloorParticipantState::PendingRelease)) == "PendingRelease",
        "the rendering report names the participant state ('U: pending Release', 6.2.4.6.6)");
}

//------------------------------------------------------------------------------
// TS 24.380 clause 13.3.3: "1. in an on-network group call of an MCPTT group which is not a constituent MCPTT group of
// a temporary MCPTT group: A) [...] using [...] the GMK and GMK-ID [of the MCPTT group]"; "2. in an on-network group
// call of an MCPTT group which is a constituent MCPTT group of a temporary MCPTT group: A) if [...] the GMK and the
// GMK-ID of the temporary MCPTT group were received [...]: i) shall encrypt sent media [...] using [...] the GMK and
// GMK-ID of the temporary MCPTT group [...]; and ii) shall decrypt received media [...] using [...] the GMK and GMK-ID
// of the temporary MCPTT group". The constituent's group document names the temporary group (<on-network-regrouped>,
// TS 24.481 clause 6.3.14.3).
void test_temporary_group_media_key() {
  const std::string constituent = "sip:a@mcx.test", temporary = "sip:t@mcx.test", other = "sip:b@mcx.test";
  auto c = ready_client(true);
  c->mcptt_temporary_of_[constituent] = temporary;
  check(c->call_key_group_of(constituent) == constituent,
        "TS 24.380 13.3.3 2.A): the temporary group's GMK not received yet: the constituent's call is not keyed with it");
  mcx::keying::KeyMessage gmk;
  gmk.csb_id = 0x10000123;
  mcx::keying::KeyProperties properties;
  properties.type = 0;
  properties.activation_unix_seconds = static_cast<std::uint64_t>(std::time(nullptr)) - 60;
  properties.groups = {temporary};
  gmk.properties = properties;
  c->group_keys_[gmk.csb_id] = gmk;
  check(c->call_key_group_of(constituent) == temporary,
        "TS 24.380 13.3.3 2.A)i), ii): a call of a constituent MCPTT group of a temporary MCPTT group: media encrypted "
        "and decrypted with the temporary group's GMK and GMK-ID");
  check(c->call_key_group_of(other) == other && c->call_key_group_of(temporary) == temporary,
        "TS 24.380 13.3.3 1.A)i), ii): a group that is no constituent of a temporary group: its own GMK");
  check(c->select_call_key(constituent), "TS 24.380 13.3.3 2.A): the temporary group's GMK selected for the call");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.26 (from clause 17.2.2.2.1, re-INVITE step 1): "Upon receipt of a SIP re-INVITE request
// within the pre-established session targeted by the sent SIP REFER request [...] 2) if [...] "MIAGC 2:
// imminent-peril-call-requested: [...] b) if the SIP re-INVITE request contains <imminentperil-ind> element set to a
// value of "false" and an <adhoc-emergency-ind> element set to a value of "true", shall set the MCPTT emergency adhoc
// group state of the adhoc group to "MEAG 2: in-progress"". Driven: the imminent peril ad hoc REFER, then the
// participating function's re-INVITE in the session's dialog (the rule alone: test_internal_states.cpp).
void test_adhoc_pre_session_reinvite() {
  auto c = ready_client();
  pre_session(*c);
  c->adhoc_call("imminent " + bob);
  check(c->call_over_pre_session() && c->adhoc_states_.miagc == 2, "6.2.8.1.26: the imminent peril REFER (MIAGC 2)");
  McpttInfo info;
  info.session_type = "adhoc";
  info.imminent_peril = false;
  info.adhoc_emergency = true;
  auto m = server_request(*c, "INVITE", info, "fake-pre-session");
  m.remote_media = *c->pre_session_->remote;
  m.headers.push_back({"Resource-Priority", "mcpttp.15"});
  check(c->incoming(m).status_code == 200, "17.2.2.2.1 re-INVITE 3): 200 (OK)");
  check(c->adhoc_states_.meag == 2, "TS 24.379 6.2.8.1.26 2)b): MEAG 2: in-progress");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.27: "Upon receiving a request to release the MCPTT emergency adhoc group call or an MCPTT
// imminent peril adhoc group call in an MCPTT group session is in-progress or is in the process of being established:
// 1) if [...] "MEAGC 2: emergency-call-requested": a) shall set [...] "MEAGC 1: emergency-gc-capable"; and b) if [...]
// "MEAG 3: confirm-pending" (confirm-pending is MEAG 4, annex G.15), shall set [...] "MEAG 1: no-emergency"; 2) if
// [...] "MIAGC 2: imminent-peril-call-requested": a) [...] "MIAGC 1 [...]"; and b) if [...] "MIAG 3: confirm-pending"
// (MIAG 4, annex G.18), shall set [...] "MIAG 1: no-imminent-peril"; 3) if [...] "MEAGC 2: emergency-call-granted"
// (granted is MEAGC 3, annex G.14): a) shall set [...] "MEAG 1: no-emergency"; and b) [...] "MEAGC 1 [...]"; and 4) if
// [...] "MIAGC 2: imminent peril-call-granted" (MIAGC 3, annex G.17): a) [...] "MIAG 1 [...]"; and b) [...] "MIAGC 1
// [...]"." On demand: the call's dialog ended (the user's release or the server's BYE, the engine's disconnected
// state). The rule alone: test_internal_states.cpp.
void test_adhoc_release() {
  McpttInfo answer;
  answer.calling_group = "sip:adhoc-1@mcx.test";
  answer.session_type = "adhoc";
  const auto release = [](Client &c) { c.call_state(std::string(c.dialog_), SipCallState::disconnected, 200); };
  {
    auto c = ready_client();
    c->adhoc_call("emergency " + bob);
    release(*c); // being established
    check(c->adhoc_states_.meagc == 1, "TS 24.379 6.2.8.1.27 1)a): MEAGC 2 -> MEAGC 1: emergency-gc-capable");
    check(c->adhoc_states_.meag == 1, "TS 24.379 6.2.8.1.27 1)b): MEAG confirm-pending -> MEAG 1: no-emergency");
  }
  {
    auto c = ready_client();
    c->adhoc_call("imminent " + bob);
    release(*c);
    check(c->adhoc_states_.miagc == 1, "TS 24.379 6.2.8.1.27 2)a): MIAGC 2 -> MIAGC 1: imminent-peril-gc-capable");
    check(c->adhoc_states_.miag == 1, "TS 24.379 6.2.8.1.27 2)b): MIAG confirm-pending -> MIAG 1: no-imminent-peril");
  }
  {
    auto c = ready_client();
    c->adhoc_call("emergency " + bob);
    harness::answer_last("INVITE", harness::response(200, {}, mcx::mcptt_info_xml(answer)));
    check(c->adhoc_states_.meagc == 3 && c->adhoc_states_.meag == 2, "6.2.8.1.27 3): the granted call (MEAGC 3, MEAG 2)");
    c->call_state(std::string(c->dialog_), SipCallState::confirmed, 200);
    release(*c);
    check(c->adhoc_states_.meag == 1, "TS 24.379 6.2.8.1.27 3)a): MEAG 1: no-emergency");
    check(c->adhoc_states_.meagc == 1, "TS 24.379 6.2.8.1.27 3)b): MEAGC 1: emergency-gc-capable");
  }
  {
    auto c = ready_client();
    c->adhoc_call("imminent " + bob);
    harness::answer_last("INVITE", harness::response(200, {}, mcx::mcptt_info_xml(answer)));
    check(c->adhoc_states_.miagc == 3 && c->adhoc_states_.miag == 2, "6.2.8.1.27 4): the granted call (MIAGC 3, MIAG 2)");
    c->call_state(std::string(c->dialog_), SipCallState::confirmed, 200);
    release(*c);
    check(c->adhoc_states_.miag == 1, "TS 24.379 6.2.8.1.27 4)a): MIAG 1: no-imminent-peril");
    check(c->adhoc_states_.miagc == 1, "TS 24.379 6.2.8.1.27 4)b): MIAGC 1: imminent-peril-capable");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1, its paragraph "On call release by interaction with the media plane as specified in
// clause 9.2.2 of 3GPP TS 24.380 [5] if the sent SIP REFER request was a request for an MCPTT emergency adhoc group call
// or an MCPTT imminent peril adhoc group call, the MCPTT client shall perform the procedures specified in clause
// 6.2.8.1.27". Driven: the emergency ad hoc REFER over the session, granted by the participating function's re-INVITE
// (clause 6.2.8.1.26 1)), the Connect, then the Disconnect (TS 24.380 clause 9.2.2.4.5); and an imminent peril REFER
// released by a Disconnect before its grant.
void test_adhoc_pre_session_release() {
  {
    auto c = ready_client();
    pre_session(*c);
    c->adhoc_call("emergency " + bob);
    McpttInfo answer;
    answer.calling_group = "sip:adhoc-1@mcx.test";
    harness::answer_last("REFER", harness::response(202, {}, mcx::mcptt_info_xml(answer)));
    McpttInfo info;
    info.session_type = "adhoc";
    auto m = server_request(*c, "INVITE", info, "fake-pre-session");
    m.remote_media = *c->pre_session_->remote;
    c->incoming(m);
    check(c->adhoc_states_.meagc == 3 && c->adhoc_states_.meag == 2,
          "17.2.2.2.1: granted in the session (6.2.8.1.26 1)a))");
    c->pre_session_message(pre_message(mcx::PreEstablishedMessageType::Connect, "sip:adhoc-1@mcx.test"));
    check(c->status_.value("call_state", "") == "active", "17.2.2.2.1: the ad hoc call over the session connected");
    c->pre_session_message(pre_message(mcx::PreEstablishedMessageType::Disconnect));
    check(c->dialog_.empty(), "17.2.2.2.1: the call released by the Disconnect");
    check(c->adhoc_states_.meag == 1 && c->adhoc_states_.meagc == 1,
          "TS 24.379 17.2.2.2.1 (release paragraph) -> 6.2.8.1.27 3): MEAG 1, MEAGC 1");
  }
  {
    auto c = ready_client();
    pre_session(*c);
    c->adhoc_call("imminent " + bob);
    harness::answer_last("REFER", harness::response(202));
    c->pre_session_message(pre_message(mcx::PreEstablishedMessageType::Disconnect));
    check(c->dialog_.empty() && c->adhoc_states_.miag == 1 && c->adhoc_states_.miagc == 1,
          "TS 24.379 17.2.2.2.1 (release paragraph) -> 6.2.8.1.27 2): MIAGC 1, MIAG 1");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.2: "Upon receipt of an initial SIP INVITE request [...] 4) if [...] <adhoc-emergency-ind>
// [...] "true": [...] b) shall set the MCPTT emergency adhoc group state to "MEAG 2: in-progress"; and c) shall set the
// MCPTT imminent peril adhoc group call state to "MIAGC 1: imminent-peril-capable" and the MCPTT imminent peril adhoc
// group state to "MIAG 1: no-imminent-peril"; 5) if [...] <imminentperil-ind> [...] "true": [...] b) shall set the
// MCPTT imminent peril adhoc group state to "MIAG 2: in-progress"".
void test_adhoc_terminating_priority() {
  const auto invite = [](Client &c, McpttInfo info) {
    info.session_type = "adhoc";
    info.request_uri = alice;
    info.calling_user = bob;
    info.calling_group = "sip:adhoc-9@mcx.test";
    auto m = server_request(c, "INVITE", info, "fake-dialog-adhoc");
    m.remote_media = server_media(c);
    return c.incoming(m).status_code;
  };
  {
    auto c = ready_client();
    McpttInfo info;
    info.adhoc_emergency = true;
    check(invite(*c, info) == 200, "17.2.2.1.2: the emergency ad hoc call accepted");
    check(c->adhoc_priority_ == "emergency", "TS 24.379 17.2.2.1.2 4)b): the call taken as an emergency ad hoc call");
    check(c->adhoc_states_.meag == 2, "TS 24.379 17.2.2.1.2 4)b): MEAG 2: in-progress");
    check(c->adhoc_states_.miagc == 1 && c->adhoc_states_.miag == 1,
          "TS 24.379 17.2.2.1.2 4)c): MIAGC 1: imminent-peril-capable, MIAG 1: no-imminent-peril");
  }
  {
    auto c = ready_client();
    McpttInfo info;
    info.imminent_peril = true;
    check(invite(*c, info) == 200, "17.2.2.1.2: the imminent peril ad hoc call accepted");
    check(c->adhoc_priority_ == "imminent", "TS 24.379 17.2.2.1.2 5)b): the call taken as an imminent peril ad hoc call");
    check(c->adhoc_states_.miag == 2, "TS 24.379 17.2.2.1.2 5)b): MIAG 2: in-progress");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.2: "7) if the <preconfigured-group-id> element received in the
// application/vnd.3gpp.mcptt-info+xml MIME body, shall use the security related information from the group
// configuration associated with the received preconfigured group identity". The group whose GMK keys the call is the
// received one; the client holds no GMK of it here (no KMS in the harness), so the protected call is refused rather
// than keyed with another group's key, and that group's GMK is asked for (the groups whose keys it subscribes to).
void test_adhoc_terminating_security() {
  auto c = ready_client(true);
  McpttInfo info;
  info.session_type = "adhoc";
  info.request_uri = alice;
  info.calling_user = bob;
  info.calling_group = "sip:adhoc-9@mcx.test";
  info.preconfigured_group_id = "sip:adhoc-security@mcx.test";
  auto m = server_request(*c, "INVITE", info, "fake-dialog-adhoc");
  m.remote_media = server_media(*c);
  m.remote_media->protected_media = true;
  const auto status = c->incoming(m).status_code;
  check(c->adhoc_security_group_ == "sip:adhoc-security@mcx.test",
        "TS 24.379 17.2.2.1.2 7): the received preconfigured group's security related information is the one used");
  check(c->adhoc_security_groups_.contains("sip:adhoc-security@mcx.test"),
        "TS 24.379 17.2.2.1.2 7): that group's key asked for");
  check(status == 488, "TS 24.379 17.2.2.1.2 7): without that group's GMK the call is not keyed with another key");
}

//------------------------------------------------------------------------------
// TS 33.180 clause 7.3.4: "The security context for a broadcast group communication is established similar to that
// of a secure group communication where the GMK associated to the broadcast group shall be converted into the SRTP
// Master Key/Salt per clause 7.4.2" (clause 7.3.5 the same for the group-broadcast group); TS 24.481 clause
// 6.3.13.2.1: the GMK comes through a subscription to the group's <GKTPs>. A broadcast hierarchy call (TS 23.379 clause
// 10.6.2.5.2) reaches alice through her selected group (<associated-group-id>) on a broadcast group whose GMK she does
// not hold: the invitation has a 183 (Session Progress) while that group's GMK is subscribed to, and alice stays busy;
// a refused subscription, or no key by the deadline, refuses the call with 488 (Not Acceptable Here). The key-installed
// path needs a GMS and a KMS: the protected broadcast lab (tests/integration/protected_broadcast_scenario.py).
void test_broadcast_hierarchy_key_wait() {
  const std::string everyone = "sip:everyone@mcx.test";
  // A key management client that is never provisioned (no KMS in the harness): the GMK never arrives.
  const mcx::Json security{
      {"kms_uri", "https://kms.mcx.test"},
      {"key_parameter_profile",
       {{"message_type", 10}, {"algorithm", 1}, {"key_parameters_iei", 121}, {"encrypted_payload_iei", 120}}}};
  auto c = ready_client(true);
  c->cfg_["gms"]["subscription_psi"] = "sip:gms@mcx.test";
  c->keys_ = std::make_unique<mcx::KeyClient>(c->kms_http_, security, alice);
  const auto invite = [&](const std::string &dialog) {
    auto info = group_info();
    info.broadcast = true;
    info.calling_group = everyone;
    info.associated_group = operations;
    auto m = server_request(*c, "INVITE", info, dialog);
    m.remote_media = server_media(*c);
    m.remote_media->protected_media = true;
    return c->incoming(m);
  };
  const auto key_subscription = [&]() -> const mcx::fake_sip::Sent * {
    for (auto it = mcx::fake_sip::sent().rbegin(); it != mcx::fake_sip::sent().rend(); ++it)
      if (it->method == "SUBSCRIBE" && it->event == "xcap-diff" && it->body.find(everyone) != std::string::npos)
        return &*it;
    return nullptr;
  };
  const auto answered = [](const std::string &dialog) {
    const auto *sent = mcx::fake_sip::last("ANSWER");
    return sent && sent->dialog == dialog ? sent->response.status_code : 0;
  };

  auto r = invite("fake-dialog-bc1");
  check(r.status_code == 183 && r.deferred && !r.local_media,
        "TS 33.180 7.3.4: the hierarchy call waits for the broadcast group's GMK (183, answered later)");
  check(key_subscription() != nullptr && c->broadcast_key_groups_.contains(everyone),
        "TS 24.481 6.3.13.2.1: the broadcast group's <GKTPs> subscribed to on the invitation");
  check(c->dialog_ == "fake-dialog-bc1" && c->status_.value("call_state", "") == "awaiting_key",
        "the client waits in the invitation's dialog");
  check(invite("fake-dialog-other").status_code == 486, "another invitation meanwhile finds the client busy");
  // The GMS does not give this user the group's GMK: the call is refused, the key asked for again only when called.
  const auto *subscription = key_subscription();
  auto handler = subscription->handler;
  handler(harness::response(403));
  drain(*c);
  check(answered("fake-dialog-bc1") == 488, "TS 33.180 7.3.4: without the broadcast group's GMK the call gets 488");
  check(c->dialog_.empty() && !c->call_key_wait_ && !c->broadcast_key_groups_.contains(everyone),
        "the refused key leaves no call and no wanted key behind");

  // Again: subscribed anew; past the deadline without a key, refused.
  const auto before = mcx::fake_sip::count("SUBSCRIBE");
  check(invite("fake-dialog-bc2").status_code == 183 && mcx::fake_sip::count("SUBSCRIBE") == before + 1,
        "the next invitation asks for the GMK again");
  c->call_key_wait_->deadline_ms = 0;
  c->call_key_wait_done({}, false);
  check(answered("fake-dialog-bc2") == 488 && c->dialog_.empty(), "no GMK by the deadline: 488");
  check(c->broadcast_key_groups_.contains(everyone), "the granted subscription is kept for later calls");

  // A third invitation, cancelled while it waits: nothing is answered for it.
  check(invite("fake-dialog-bc3").status_code == 183 && mcx::fake_sip::count("SUBSCRIBE") == before + 1,
        "a later invitation waits on the subscription in place");
  c->call_state("fake-dialog-bc3", SipCallState::disconnected, 487);
  const auto answers = mcx::fake_sip::count("ANSWER");
  c->call_key_wait_done(everyone, true);
  check(!c->call_key_wait_ && c->dialog_.empty() && mcx::fake_sip::count("ANSWER") == answers,
        "an invitation ended while waiting is not answered");

  // Not through the selected group (no <associated-group-id>): refused at once, as before.
  {
    auto other = ready_client(true);
    other->keys_ = std::make_unique<mcx::KeyClient>(other->kms_http_, security, alice);
    auto info = group_info();
    info.broadcast = true;
    info.calling_group = everyone;
    auto m = server_request(*other, "INVITE", info, "fake-dialog-bc4");
    m.remote_media = server_media(*other);
    m.remote_media->protected_media = true;
    check(other->incoming(m).status_code == 488, "a broadcast call not reaching the client's group is still refused");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.2: "Upon receiving a SIP re-INVITE request within a pre-established Session without an
// associated MCPTT session [...], the MCPTT client shall follow the procedures as specified in clause 17.2.2.1.2";
// clause 17.2.2.1.2: "1) may reject the SIP INVITE request if [...] c) any other reason outside the scope of this
// specification; 2) if the SIP INVITE request is rejected in step 1), shall respond toward participating MCPTT function
// either with an appropriate reject code as specified in 3GPP TS 24.229 [4] and warning texts as specified in clause
// 4.4.2 or with SIP 480 [...] not including warning texts if the user is authorised to restrict the reason for
// failure"; "5b) may display to the MCPTT user the MCPTT ID of the inviting MCPTT user"; "9) shall perform the
// automatic commencement procedures specified in clause 6.2.3.1.2 if [...] a) SIP INVITE request contains an
// Answer-Mode header field with the value "Auto" and the MCPTT service setting at the invited MCPTT client for
// answering the call is set to automatic commencement mode". The user is not authorised to restrict the reason (no
// <allow-failure-restriction>). Clause 17.2.2.1.2 the same for the on-demand INVITE.
void test_adhoc_pre_session_offer() {
  const auto reinvite = [](Client &c, McpttInfo info, std::vector<mcx::SipHeader> headers) {
    info.session_type = "adhoc";
    info.request_uri = alice;
    auto m = server_request(c, "INVITE", info, "fake-pre-session");
    for (auto &header : headers) m.headers.push_back(header);
    m.remote_media = *c.pre_session_->remote;
    return c.incoming(m);
  };
  {
    // The SS's re-INVITE (TS 37.579 emulator, suite P.6.7 step 24): no <mcptt-calling-user-id>, Answer-Mode "Auto".
    auto c = ready_client();
    pre_session(*c);
    McpttInfo info;
    info.calling_group = "sip:adhoc-9@mcx.test";
    const auto r = reinvite(*c, info, {{"Answer-Mode", "Auto"}});
    check(r.status_code == 200 && !r.deferred && r.local_media,
          "TS 24.379 17.2.2.2.2 -> 17.2.2.1.2 9)a): Answer-Mode \"Auto\", automatic commencement: 200 (OK) at once "
          "(5b): the inviting user's MCPTT ID only displayed, not required)");
    check(c->call_type_ == "adhoc" && c->call_group_ == "sip:adhoc-9@mcx.test" &&
              c->pre_session_->control->state() == mcx::PreEstablishedClientState::InUse,
          "TS 24.379 17.2.2.2.2 1): the session in use by the ad hoc call; the Connect follows");
  }
  {
    // No Answer-Mode (clause 6.3.2.2.6.3 NOTE 1): manual commencement, the user's answer.
    auto c = ready_client();
    pre_session(*c);
    McpttInfo info;
    info.calling_user = bob;
    info.calling_group = "sip:adhoc-9@mcx.test";
    const auto r = reinvite(*c, info, {});
    check(r.deferred && c->pending_answer_, "TS 24.379 17.2.2.1.2 10): no Answer-Mode: the user's answer awaited");
  }
  {
    auto c = ready_client();
    pre_session(*c);
    McpttInfo info;
    info.calling_user = bob;
    const auto r = reinvite(*c, info, {{"Answer-Mode", "Auto"}});
    check(r.status_code == 488 &&
              mcx::client_rules::has_warning(mcx::get_header(r.headers, "Warning"), 150),
          "TS 24.379 17.2.2.2.2 -> 17.2.2.1.2 1)c), 2): a re-INVITE naming no ad hoc group rejected with a reject code "
          "and a clause 4.4.2 warning text");
  }
  {
    auto c = ready_client(true);
    pre_session(*c);
    McpttInfo info;
    info.calling_user = bob;
    info.calling_group = "sip:adhoc-9@mcx.test";
    info.preconfigured_group_id = "sip:adhoc-security@mcx.test";
    const auto r = reinvite(*c, info, {{"Answer-Mode", "Auto"}});
    check(r.status_code == 488 &&
              mcx::client_rules::has_warning(mcx::get_header(r.headers, "Warning"), 100),
          "TS 24.379 17.2.2.2.2 -> 17.2.2.1.2 7), 2): no security information for the preconfigured group: rejected "
          "with a clause 4.4.2 warning text");
  }
  {
    // On demand (clause 17.2.2.1.2): no <mcptt-calling-user-id> accepted; a rejection carries the warning text.
    auto c = ready_client();
    McpttInfo info;
    info.session_type = "adhoc";
    info.request_uri = alice;
    info.calling_group = "sip:adhoc-9@mcx.test";
    auto m = server_request(*c, "INVITE", info, "fake-dialog-adhoc");
    m.remote_media = server_media(*c);
    check(c->incoming(m).status_code == 200, "TS 24.379 17.2.2.1.2 5b): no <mcptt-calling-user-id>: accepted");
    c = ready_client();
    info.calling_group.clear();
    info.calling_user = bob;
    m = server_request(*c, "INVITE", info, "fake-dialog-adhoc");
    m.remote_media = server_media(*c);
    const auto r = c->incoming(m);
    check(r.status_code == 488 && mcx::client_rules::has_warning(mcx::get_header(r.headers, "Warning"), 150),
          "TS 24.379 17.2.2.1.2 1)c), 2): no ad hoc group: a reject code and a clause 4.4.2 warning text");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.3.1.1: "On receipt of the SIP 200 (OK) response the MCPTT client: 1) shall interact with media
// plane as specified in 3GPP TS 24.380 [5], if there is change in media parameters or codecs in the received SDP
// answer, compared to those in the previously agreed SDP". The client modifies the session ("pre-session-modify");
// the answer's media (new ports and floor SSRC at the participating function) are what the session's media plane uses.
void test_pre_session_modification() {
  auto c = ready_client();
  pre_session(*c);
  c->pre_session_modify_command("pre-session-modify implicit");
  check(mcx::fake_sip::count("re-INVITE") == 1, "8.3.1.1 1): the re-INVITE with the offer");
  check(c->pre_session_->remote->floor_port == 31002, "TS 24.379 8.3.1.1 NOTE: the agreed media kept until the 200 (OK)");
  auto changed = *c->pre_session_->remote;
  changed.audio_port = 32000;
  changed.rtcp_port = 32001;
  changed.floor_port = 32002;
  changed.floor_ssrc = 0x4321;
  mcx::fake_sip::callbacks().on_media("fake-pre-session", changed); // the engine's negotiated media of the answer
  harness::answer_last("re-INVITE", harness::response(200));
  check(c->pre_session_->remote->audio_port == 32000 && c->pre_session_->remote->floor_port == 32002,
        "TS 24.379 8.3.1.1 (200 OK) 1): the media plane uses the changed media parameters");
  check(c->pre_session_->remote->floor_ssrc == 0x4321,
        "TS 24.379 8.3.1.1 (200 OK) 1): the session's control channel takes the new floor SSRC (TS 24.380 4.3)");
  check(c->pre_session_->local.implicit_request, "8.3.1.1: the modification (implicit floor request) in force");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.4.1.1: "4) shall, upon receiving a SIP 200 (OK) response to the SIP BYE request interact with the
// media plane as specified in 3GPP TS 24.380 [5]" (the session's media plane resources released, TS 24.380 clause
// 9.2.2.3.3); clause 8.4.1.2: a BYE of the participating function with "2) [...] no MCPTT call using the
// pre-established session [...] a) interact with the media plane as specified in 3GPP TS 24.380 [5] for disconnecting
// the media plane resources towards the participating MCPTT function". The engine reports the dialog's end
// (disconnected) on the BYE's 200 (OK), or once it has answered the received BYE.
void test_pre_session_release() {
  {
    auto c = ready_client();
    pre_session(*c);
    c->pre_session_release_command();
    check(mcx::fake_sip::count("BYE") == 1 && c->pre_session_ && c->pre_session_->state == "releasing",
          "8.4.1.1 1)-3): the BYE sent, the session kept until its 200 (OK)");
    mcx::fake_sip::callbacks().on_call_state("fake-pre-session", SipCallState::disconnected, 200);
    check(!c->pre_session_, "TS 24.379 8.4.1.1 4): on the 200 (OK) the session's media plane resources released");
  }
  {
    auto c = ready_client();
    pre_session(*c);
    SipMessage bye;
    bye.method = "BYE";
    bye.from_uri = c->service();
    bye.dialog_id = bye.call_id = "fake-pre-session";
    bye.source_address = "127.0.0.1";
    check(c->incoming(bye).status_code == 200, "8.4.1.2 2)b): 200 (OK) to the BYE");
    mcx::fake_sip::callbacks().on_call_state("fake-pre-session", SipCallState::disconnected, 200);
    check(!c->pre_session_,
          "TS 24.379 8.4.1.2 2)a): the media plane resources towards the participating function disconnected");
  }
}

//------------------------------------------------------------------------------
// Helper: what a recorded request carries (its body and the bodies of its parts).
std::string carried(const mcx::fake_sip::Sent *sent) {
  if (!sent) return {};
  auto text = sent->body;
  for (const auto &part : sent->parts) text += "\n" + part.body;
  return text;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 16.2.1.2 1): "if the MCPTT client can determine that the in-progress emergency state of the regroup
// is set to a value of "true": a) should notify the user, and shall not proceed with the remaining steps" (no
// MESSAGE); the client learns it from the regroup's emergency call (clause 10.1.1.2.1.2 4) b)) and its end leaves it
// set; once cancelled (the notice with <emergency-ind> "false" of the regroup selected) the removal is sent. Clauses
// 16.2.1.1 6) b), 16.3.1.1 6) b) and 16.2.1.2 8) b): the active functional alias the user uses in each request.
void test_regroup_removal_and_alias() {
  const std::string tgi = "sip:regroup-9@mcx.test", alias = "sip:duty-officer.alias@mcx.test";
  auto c = ready_client();
  c->functional_alias_ = alias;
  c->regroup_command("create", tgi, "sip:operations-preconf@mcx.test", {operations, "sip:operations-south@mcx.test"},
                     {});
  auto text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find("functional-alias-URI") != std::string::npos && text.find(alias) != std::string::npos,
        "TS 24.379 16.2.1.1 6)b): the group regroup request carries <functional-alias-URI>");
  c->regroup_command("create", "sip:regroup-10@mcx.test", "sip:operations-preconf@mcx.test", {}, {alice, bob});
  text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find("functional-alias-URI") != std::string::npos && text.find(alias) != std::string::npos,
        "TS 24.379 16.3.1.1 6)b): the user regroup request carries <functional-alias-URI>");
  mcx::Regroup created;
  created.action = "create";
  created.regroup_uri = tgi;
  created.preconfigured_group = "sip:operations-preconf@mcx.test";
  created.groups = {operations, "sip:operations-south@mcx.test"};
  c->regroup_notified(created);
  c->regroup_command("remove", tgi, {}, {}, {});
  text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find("functional-alias-URI") != std::string::npos && text.find(alias) != std::string::npos,
        "TS 24.379 16.2.1.2 8)b): the regroup removal carries <functional-alias-URI>");

  // The regroup's emergency call (another user's), released: the regroup stays in the in-progress emergency state.
  auto info = group_info();
  info.calling_group = tgi;
  info.emergency = true;
  auto m = server_request(*c, "INVITE", info, "fake-dialog-regroup");
  m.remote_media = server_media(*c);
  check(c->incoming(m).status_code == 200, "10.1.1.2.1.2: the regroup's emergency call taken");
  c->call_state("fake-dialog-regroup", SipCallState::disconnected, 200);
  check(c->dialog_.empty(), "the regroup's emergency call released");
  const auto before = mcx::fake_sip::count("MESSAGE");
  bool refused = false;
  try {
    c->run_command("regroup remove " + tgi);
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused && mcx::fake_sip::count("MESSAGE") == before,
        "TS 24.379 16.2.1.2 1)a): the regroup in the in-progress emergency state: no removal MESSAGE, the user told");
  // A repeated notice of the regroup keeps what is known of its emergency state.
  c->regroup_notified(created);
  refused = false;
  try {
    c->run_command("regroup remove " + tgi);
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused, "16.2.1.2 1)a): still refused after a repeated regroup notice");
  // The regroup selected and its emergency cancelled (the notice <emergency-ind> "false"): the removal goes.
  c->cfg_["mcptt"]["group_id"] = tgi;
  McpttInfo cancelled;
  cancelled.request_uri = alice;
  cancelled.calling_group = tgi;
  cancelled.calling_user = bob;
  cancelled.emergency = false;
  check(c->incoming(server_request(*c, "MESSAGE", cancelled, "fake-notice")).status_code == 200,
        "12.1.1.3: the regroup's emergency cancelled (notice)");
  c->run_command("regroup remove " + tgi);
  check(mcx::fake_sip::count("MESSAGE") == before + 1, "16.2.1.2 2): no emergency state: the removal MESSAGE sent");
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 12.1A.1.1 4) d) and 12.1A.1.2 4) d): the ad hoc group emergency alert and its cancel carry the
// active functional alias the user uses (<functional-alias-URI>).
void test_adhoc_alert_alias() {
  const std::string alias = "sip:incident-commander.alias@mcx.test";
  auto c = ready_client();
  c->functional_alias_ = alias;
  c->adhoc_alert("role=firefighter");
  auto text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find("functional-alias-URI") != std::string::npos && text.find(alias) != std::string::npos,
        "TS 24.379 12.1A.1.1 4)d): the ad hoc alert carries <functional-alias-URI>");
  McpttInfo granted;
  granted.calling_group = "sip:adhoc-1@mcx.test";
  harness::answer_last("MESSAGE", harness::response(200, {}, mcx::mcptt_info_xml(granted)));
  c->adhoc_alert("cancel");
  text = carried(mcx::fake_sip::last("MESSAGE"));
  check(text.find("functional-alias-URI") != std::string::npos && text.find(alias) != std::string::npos,
        "TS 24.379 12.1A.1.2 4)d): the ad hoc alert cancel carries <functional-alias-URI>");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.2.2.2.1 3) (a chat group call over the pre-established session with an implicit floor request,
// the user profile allowing the location when talking): the single <entry> "uri" carries in its hname "body" c) i) the
// SDP offer, ii) the MCPTT-Info and iii) the location-info; with XML protection (clause 6.6.2.1) both XML bodies are
// encrypted, and the entry URI is longer than 4096 characters. It is sent (it was refused locally as "invalid
// conference URI"), and the participating function's parser (parse_pre_established_refer) reads its three parts.
void test_pre_session_refer_long_entry() {
  const auto wav = std::filesystem::temp_directory_path() / ("mcx-unit-implicit-" + std::to_string(getpid()) + ".wav");
  {
    std::ofstream out(wav, std::ios::binary);
    const unsigned char header[44] = {'R', 'I', 'F', 'F', 0x24, 0x01, 0,   0,   'W', 'A', 'V', 'E', 'f', 'm', 't',
                                      ' ', 0x10, 0,    0,    0,   1,   0,   1,   0,   0x80, 0x3e, 0,   0,   0,   0x7d,
                                      0,   0,    2,    0,    16,  0,   'd', 'a', 't', 'a', 0,   1,   0,   0};
    out.write(reinterpret_cast<const char *>(header), sizeof header);
    const std::string silence(256, '\0');
    out.write(silence.data(), static_cast<std::streamsize>(silence.size()));
  }
  auto c = ready_client();
  pre_session(*c);
  c->cfg_["mcptt"]["location_when_talking"] = "always";
  c->location_.position(mcx::location::Point::at(45.0, 10.0), mcx::monotonic_ms());
  mcx::ServiceProtection protection;
  protection.integrity = false;
  c->service_protection_["mcptt"] = protection;
  mcx::keying::KeyMessage csk;
  csk.csb_id = 0x2a000001;
  for (unsigned index = 0; index < 16; ++index) csk.key[index] = std::uint8_t(index + 1);
  c->csk_ = csk;
  bool sent = true;
  try {
    c->command("chat implicit=" + wav.string());
  } catch (const std::exception &error) {
    sent = false;
    std::fprintf(stderr, "chat refused: %s\n", error.what());
  }
  std::filesystem::remove(wav);
  const auto *refer = mcx::fake_sip::last("REFER");
  check(sent && refer != nullptr, "TS 24.379 10.1.2.2.2.1 12): the REFER is sent (no local \"invalid conference URI\")");
  if (!refer) return;
  const auto list = std::find_if(refer->parts.begin(), refer->parts.end(),
                                 [](const mcx::BodyPart &part) { return part.content_type == mcx::resource_lists_mime; });
  const auto entries = list == refer->parts.end() ? std::vector<std::string>{}
                                                  : mcx::refer_resource_list_entries(list->body);
  check(entries.size() == 1 && entries.front().size() > 4096,
        "10.1.2.2.2.1 3): a single <entry> whose URI is longer than 4096 characters (XML protection, location)");
  bool parsed = false, sdp = false, info = false, location = false;
  try {
    const auto request = mcx::parse_pre_established_refer(refer->headers, refer->parts);
    parsed = true;
    for (const auto &part : request.entry.body) {
      sdp = sdp || part.content_type == "application/sdp";
      info = info || (part.content_type == mcx::mcptt_mime && part.body.find("EncryptedData") != std::string::npos);
      location = location ||
                 (part.content_type == mcx::mcptt_location_mime && part.body.find("EncryptedData") != std::string::npos);
    }
  } catch (const std::exception &error) {
    std::fprintf(stderr, "REFER unreadable: %s\n", error.what());
  }
  check(parsed && sdp, "TS 24.379 10.1.2.2.2.1 3)c)i): the entry's body has the SDP offer (read as the server reads it)");
  check(info, "TS 24.379 10.1.2.2.2.1 3)c)ii): the entry's body has the MCPTT-Info, encrypted (6.6.2.1)");
  check(location, "TS 24.379 10.1.2.2.2.1 3)c)iii): the entry's body has the location-info, encrypted (6.6.2.1)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.2.1 (prearranged group call within the pre-established session, as clause 10.1.2.2.2.1)
// and clause 10.1.2.2.2.1 3) c) iii) (chat): "if: A) implicit floor control is required; and B) [...]
// <allow-location-info-when-talking> [...] is set to a value of "true"; then shall include an
// application/vnd.3gpp.mcptt-location-info+xml MIME body with a <Report> element" in the hname "body" of the single
// <entry> (3) c)), with the SDP offer (i)) and the MCPTT-Info (ii)). The profile's right, not the lab option of
// test_pre_session_refer_long_entry; a session established with or without an implicit floor request (TS 37.579
// suite P.12.2 step 16: the session established with one). Without the implicit request, no location.
void test_pre_session_refer_location() {
  const auto wav = std::filesystem::temp_directory_path() / ("mcx-unit-refer-loc-" + std::to_string(getpid()) + ".wav");
  {
    std::ofstream out(wav, std::ios::binary);
    const unsigned char header[44] = {'R', 'I', 'F', 'F', 0x24, 0x01, 0,   0,   'W', 'A', 'V', 'E', 'f', 'm', 't',
                                      ' ', 0x10, 0,    0,    0,   1,   0,   1,   0,   0x80, 0x3e, 0,   0,   0,   0x7d,
                                      0,   0,    2,    0,    16,  0,   'd', 'a', 't', 'a', 0,   1,   0,   0};
    out.write(reinterpret_cast<const char *>(header), sizeof header);
    const std::string silence(256, '\0');
    out.write(silence.data(), static_cast<std::streamsize>(silence.size()));
  }
  struct Case {
    const char *command;
    bool session_implicit, implicit;
  };
  for (const auto &[command, session_implicit, implicit] :
       {Case{"call", false, true}, Case{"call", true, true}, Case{"chat", false, true}, Case{"chat", true, true},
        Case{"call", false, false}, Case{"chat", false, false}}) {
    auto c = ready_client();
    pre_session(*c);
    c->pre_session_->local.implicit_request = session_implicit;
    c->profile_loaded_ = true;
    c->profile_actions_.insert("allow-location-info-when-talking");
    c->location_.position(mcx::location::Point::at(45.0, 10.0), mcx::monotonic_ms());
    const auto before = mcx::fake_sip::count("REFER");
    c->command(std::string(command) + (implicit ? " implicit=" + wav.string() : std::string{}));
    const auto *refer = mcx::fake_sip::count("REFER") > before ? mcx::fake_sip::last("REFER") : nullptr;
    bool info = false, location = false;
    if (refer) {
      const auto request = mcx::parse_pre_established_refer(refer->headers, refer->parts);
      for (const auto &part : request.entry.body) {
        info = info || part.content_type == mcx::mcptt_mime;
        location = location ||
                   (part.content_type == mcx::mcptt_location_mime && part.body.find("Report") != std::string::npos);
      }
    }
    const std::string label = std::string(command) == "chat" ? "TS 24.379 10.1.2.2.2.1 3)c)iii)" : "TS 24.379 10.1.1.2.2.1 "
                                                                                                    "(10.1.2.2.2.1 3)c)iii))";
    if (implicit)
      check(refer && info && location,
            (label + ": the REFER entry's hname body has the location-info with a <Report> (implicit floor request, "
                     "session established " + (session_implicit ? "with" : "without") + " one)").c_str());
    else
      check(refer && info && !location, (label + ": no implicit floor request: no location-info").c_str());
  }
  std::filesystem::remove(wav);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.1 p1 (on demand): "Upon receiving a request from an MCPTT user to establish an MCPTT adhoc
// group session, the MCPTT client shall determine whether the service configuration document contains [...] an
// <allow-adhoc-group-call-support> element and if [it] does not exist, or is set to a value of "false, then the MCPTT
// client: 1) should indicate to the MCPTT user that adhoc group calls are not allowed; and 2) shall skip the remainder
// of this procedure." Clause 17.2.5.1.1 (the on-demand rejoin) follows clause 17.2.2.1.1.
void test_adhoc_on_demand_service_support() {
  for (const bool supported : {false, true}) {
    auto c = harness::client([](mcx::Json &cfg) {
      cfg["server_address"] = "127.0.0.1";
      cfg["mcptt"]["adhoc_support"] = "service-config";
    });
    c->authorized_ = c->affiliated_ = c->registered_ = true;
    c->expires_ = std::time(nullptr) + 3600;
    c->service_adhoc_["mcptt"].supported = supported;
    bool refused = false;
    try {
      c->adhoc_call(bob);
    } catch (const std::exception &) {
      refused = true;
    }
    if (supported) {
      check(!refused && mcx::fake_sip::count("INVITE") == 1,
            "17.2.2.1.1: <allow-adhoc-group-call-support> true: the ad hoc INVITE sent");
      continue;
    }
    check(refused && mcx::fake_sip::count("INVITE") == 0,
          "TS 24.379 17.2.2.1.1 p1 2): <allow-adhoc-group-call-support> false: the procedure skipped (no INVITE)");
    check(c->status_.contains("last_call_failure") && c->status_["last_call_failure"].is_object(),
          "TS 24.379 17.2.2.1.1 p1 1): the user told that ad hoc group calls are not allowed");
    // The on-demand rejoin of an ad hoc call (clause 17.2.5.1.1 -> 17.2.2.1.1 p1).
    c->last_call_type_ = "adhoc";
    c->last_call_group_ = "sip:adhoc-1@mcx.test";
    c->session_uri_ = "sip:session-1@mcx.test";
    refused = false;
    try {
      c->group_call_command("rejoin");
    } catch (const std::exception &) {
      refused = true;
    }
    check(refused && mcx::fake_sip::count("INVITE") == 0,
          "TS 24.379 17.2.5.1.1 -> 17.2.2.1.1 p1 2): the ad hoc rejoin skipped without the service support");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.5.1.1: the rejoin follows "the procedures specified in clause 17.2.2.1.1", whose p3 10) c)
// iii): "if end-to-end security needs to be established for the MCPTT adhoc group session, the <end-to-end-security>
// element set to "true"" (as the call's own INVITE had it, adhoc_call).
void test_adhoc_rejoin_end_to_end_security() {
  auto c = ready_client(true);
  c->last_call_type_ = "adhoc";
  c->last_call_group_ = "sip:adhoc-1@mcx.test";
  c->session_uri_ = "sip:session-1@mcx.test";
  c->group_call_command("rejoin");
  const auto *invite = mcx::fake_sip::last("INVITE");
  std::string info;
  if (invite)
    for (const auto &part : invite->parts)
      if (part.content_type == mcx::mcptt_mime) info += part.body;
  check(invite && info.find("<end-to-end-security>true</end-to-end-security>") != std::string::npos,
        "TS 24.379 17.2.5.1.1 p2 -> 17.2.2.1.1 p3 10)c)iii): the ad hoc rejoin INVITE with <end-to-end-security> "
        "\"true\"");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.2: "1) may reject the SIP INVITE request if [...] a) MCPTT client does not have enough
// resources to handle the call; [...] 2) if the SIP INVITE request is rejected in step 1), shall respond [...] either
// with an appropriate reject code as specified in 3GPP TS 24.229 [4] and warning texts as specified in clause 4.4.2 or
// with SIP 480 (Temporarily unavailable) response not including warning texts if the user is authorised to restrict
// the reason for failure". The client busy in a chat group call refuses an ad hoc invitation: 486 with warning 103.
void test_adhoc_busy_rejection() {
  for (const bool restricted : {false, true}) {
    auto c = ready_client();
    if (restricted) {
      c->profile_loaded_ = true;
      c->profile_actions_.insert("allow-failure-restriction");
    }
    in_group_call(*c, "chat");
    McpttInfo info;
    info.session_type = "adhoc";
    info.request_uri = alice;
    info.calling_user = bob;
    info.calling_group = "sip:adhoc-1@mcx.test";
    auto m = server_request(*c, "INVITE", info, "adhoc-invite");
    m.remote_media = server_media(*c);
    const auto r = c->incoming(m);
    const auto warning = std::string(mcx::get_header(r.headers, "Warning"));
    if (restricted)
      check(r.status_code == 480 && warning.empty(),
            "TS 24.379 17.2.2.1.2 p3 2): <allow-failure-restriction>: the ad hoc invitation refused while busy is a "
            "480 without a warning text");
    else
      check(r.status_code == 486 && warning.find("\"103 ") != std::string::npos,
            "TS 24.379 17.2.2.1.2 p3 1)a), 2): the ad hoc invitation refused while busy carries a clause 4.4.2 "
            "warning text");
    check(c->dialog_ == "fake-dialog-in" && c->call_type_ == "chat", "17.2.2.1.2 2): the chat call goes on");
  }
}

} // namespace

//------------------------------------------------------------------------------
// TS 24.379 clause 6.3.3.3 (the acknowledged group call, the controlling function's side of what the client receives):
// step 1 a) ii): the SIP 200 (OK) to the group call request carries "the warning text set to "111 group call proceeded
// without all required group members""; then, "Upon receiving a SIP ACK", a SIP INFO request with "the Info-Package
// header field set to g.3gpp.mcptt-info" and "a <non-acknowledged-user> element containing the MCPTT ID of each of the
// invited members that have not sent a SIP 200 (OK) response". The client shows both (status "acknowledged_call") and
// answers the INFO 200 (OK); the group's priority state is not touched. Step 2 a): the SIP 480 with warning 112 is the
// call's failure. A call answered without warning 111 shows nothing.
void test_acknowledged_group_call() {
  const std::string carol = "sip:carol.mcptt@mcx.test";
  auto c = ready_client();
  c->group_call_command("call");
  auto dialog = c->dialog_;
  check(c->status_["acknowledged_call"].is_null(), "6.3.3.3: nothing shown before the answer");
  harness::answer_last("INVITE", harness::response(200, {{"Warning", "399 mcx.test \"111 group call proceeded without "
                                                                     "all required group members\""}}));
  c->call_state(dialog, SipCallState::confirmed, 200);
  drain(*c);
  check(c->status_["acknowledged_call"].value("proceeded_without_required", false),
        "TS 24.379 6.3.3.3 1)a)ii): the 2xx with warning 111 is shown: the call went ahead without required members");
  check(c->status_["acknowledged_call"]["non_acknowledged_users"].empty(), "6.3.3.3: no list before the SIP INFO request");
  check(!c->dialog_.empty() && c->status_["last_call_failure"].is_null(), "6.3.3.3 1): the call is established");
  McpttInfo info;
  info.request_uri = alice;
  info.calling_group = operations;
  info.non_acknowledged_users = {bob, carol};
  auto notice = server_request(*c, "INFO", info, dialog);
  notice.headers.push_back({"Info-Package", "g.3gpp.mcptt-info"});
  const auto corrections = c->status_.value("priority_corrections_received", 0u);
  check(c->incoming_clear(notice).status_code == 200, "TS 24.379 6.3.3.3: the SIP INFO request is answered 200 (OK)");
  check(c->status_["acknowledged_call"]["non_acknowledged_users"] == mcx::Json::array({bob, carol}),
        "TS 24.379 6.3.3.3, annex F.1.3 n): the <non-acknowledged-user> MCPTT IDs are shown");
  check(c->status_["acknowledged_call"].value("proceeded_without_required", false), "6.3.3.3: the warning stays shown");
  check(!c->emergency_ && !c->imminent_ && c->status_.value("priority_corrections_received", 0u) == corrections,
        "6.3.3.3: the list is no priority notice: the group's state is unchanged");
  // Not in the call's dialog, or without the info package: refused as any other INFO (clause 6.2.8.1.13).
  auto elsewhere = server_request(*c, "INFO", info, "another-dialog");
  elsewhere.headers.push_back({"Info-Package", "g.3gpp.mcptt-info"});
  check(c->incoming_clear(elsewhere).status_code == 403, "6.3.3.3: a list outside the call's dialog is refused");
  check(c->incoming_clear(server_request(*c, "INFO", info, dialog)).status_code == 403,
        "6.3.3.3: a list without the Info-Package g.3gpp.mcptt-info is refused");
  // For another user: refused.
  info.request_uri = bob;
  auto other = server_request(*c, "INFO", info, dialog);
  other.headers.push_back({"Info-Package", "g.3gpp.mcptt-info"});
  check(c->incoming_clear(other).status_code == 403, "6.3.3.3: a list addressed to another user is refused");

  // A call every required member acknowledged: no warning, nothing shown; the former call's list is gone.
  auto d = ready_client();
  d->status_["acknowledged_call"] = {{"proceeded_without_required", true}};
  d->group_call_command("call");
  dialog = d->dialog_;
  harness::answer_last("INVITE", harness::response(200));
  d->call_state(dialog, SipCallState::confirmed, 200);
  check(d->status_["acknowledged_call"].is_null(), "6.3.3.3: a 2xx without warning 111 shows nothing");

  // Step 2 a): abandoned.
  auto e = ready_client();
  e->group_call_command("call");
  harness::answer_last(
      "INVITE", harness::response(480, {{"Warning", "399 mcx.test \"112 group call abandoned due to required group "
                                                    "members not part of the group session\""}}));
  drain(*e);
  check(e->status_["last_call_failure"].value("status", 0) == 480 &&
            e->status_["last_call_failure"].value("warning", "").find("\"112 group call abandoned") != std::string::npos,
        "TS 24.379 6.3.3.3 2)a): the SIP 480 with warning 112 is the call's failure, shown with its warning");
  check(e->status_["acknowledged_call"].is_null(), "6.3.3.3 2): an abandoned call went ahead with nobody");
}

int main() {
  test_prearranged_invite_priority();
  test_floor_taken_preemptive_pending();
  test_media_rendering_per_burst();
  test_temporary_group_media_key();
  test_acknowledged_group_call();
  test_chat_invite_priority();
  test_group_media_plane_interaction();
  test_prearranged_reinvite_priority();
  test_chat_reinvite_priority();
  test_chat_pre_session_release();
  test_remote_selection_outcome();
  test_remote_selection_target();
  test_remote_selection_affiliation_subscription();
  test_remote_group_call_outcome();
  test_remote_group_call_over_pre_session();
  test_remote_group_call_not_affiliated();
  test_chat_pre_session_priority_info();
  test_regroup_storage_and_affiliation();
  test_adhoc_priority_request();
  test_adhoc_priority_response();
  test_adhoc_refused_media_plane();
  test_adhoc_pre_session_reinvite();
  test_adhoc_release();
  test_adhoc_pre_session_release();
  test_adhoc_terminating_priority();
  test_adhoc_terminating_security();
  test_broadcast_hierarchy_key_wait();
  test_adhoc_pre_session_offer();
  test_pre_session_modification();
  test_pre_session_release();
  test_regroup_removal_and_alias();
  test_adhoc_alert_alias();
  test_pre_session_refer_long_entry();
  test_pre_session_refer_location();
  test_adhoc_on_demand_service_support();
  test_adhoc_rejoin_end_to_end_security();
  test_adhoc_busy_rejection();
  return harness::finish("group_states");
}
