//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCVideo client's call and request procedures that are not about the priority states: the rights
// of the MCVideo user profile the client checks before it sends anything (functional alias binding, TS 24.281
// clauses 20.4.2.1.2 and 20.4.2.1.3; ambient viewing, clause 15.2.1.1 p1 and p2); the remote change of a user's
// selected group, steps 1) and 1A) of clause 9.2.4.2.1; the reject code and warning text of a client busy in another
// call (clauses 9.2.1.2.1.2, 9.2.2.2.1.6, 15.2.1.2); manual commencement forced by Priv-Answer-Mode "Manual" (clause
// 10.2.2.2.2 8)c)); the functional alias in use in the group and ad hoc group emergency alerts and their
// cancellations (clauses 11.2.1.1, 11.2.1.2, 12.1A.1.1, 12.1A.1.2 4)d)); and the absence of any indication to the
// viewed-to user of an ambient viewing call (clauses 15.2.1.1 p6 3), 15.2.1.2 8), 15.2.1.3 p3 2), 15.2.1.4 p2 2)); the
// emergency alert cancellation the user asks for with "mcvideo-alert off": another user's alert and the group's
// in-progress emergency state, and the rights that allow them (clauses 11.2.1.2 p2 4) and 5), 6.2.8.1.6, 6.2.8.1.7);
// and the user's own selection of a group ("mcvideo-group", which TS 24.281 does not signal; with affiliate, clause
// 8.2.1.2).
//
// The Client is driven in-process (tests/client_harness.hpp): the user's request or the server's request, then what
// was sent, the answer and the events asserted. The indications the client gives its user are its event stream (a user
// interface presents it): an ambient viewing call the user is not to be told about reports its call events as
// "mcvideo_ambient_<kind>" (the MCPTT client's "ambient_<kind>", test_private_states.cpp), not as "mcvideo_<kind>".
//
// Specifications: TS 24.281 V19.6.0 (Rel-19), TS 24.484 V19.6.0 (Rel-19).

#include "client_harness.hpp"

namespace {

using harness::check;
using mcx::Client;
using mcx::McpttInfo;
using mcx::SipCallState;
using mcx::SipMessage;

const std::string alice = "sip:alice.mcvideo@mcx.test", bob = "sip:bob.mcvideo@mcx.test",
                  carol = "sip:carol.mcvideo@mcx.test", service = "sip:mcvideo@mcx.test",
                  vgroup = "sip:video@mcx.test", vfield = "sip:video-field@mcx.test",
                  alias = "sip:medic@mcx.test";

// The MCVideo rights of TS 24.484 clause 9.3.2 the tests grant, unless a test leaves one out.
const std::vector<std::string> all_rights = {"allow-functional-alias-binding-with-group",
                                             "allow-request-remote-initiated-ambient-viewing",
                                             "allow-request-locally-initiated-ambient-viewing",
                                             "allow-activate-emergency-alert",
                                             "allow-cancel-emergency-alert",
                                             "allow-activate-adhoc-group-emergency-alert",
                                             "allow-cancel-adhoc-group-emergency-alert"};

std::vector<std::string> without(const std::string &right) {
  auto rights = all_rights;
  std::erase(rights, right);
  return rights;
}

//------------------------------------------------------------------------------
// Helper: an MCVideo client, authorised and affiliated to its selected group, its MCVideo user profile read with the
// rights given (and, for the alert, the selected group as the <EmergencyAlert> DedicatedGroup, clause 6.2.8.1.6).
std::unique_ptr<Client> mcvideo_client(const std::vector<std::string> &rights = all_rights) {
  static unsigned instance = 0;
  const unsigned base = 41000 + static_cast<unsigned>(getpid() % 400) * 50 + (++instance % 8) * 6;
  auto c = harness::client([base](mcx::Json &cfg) {
    cfg["server_address"] = "127.0.0.1";
    cfg["mcvideo"] = {{"user_id", alice},
                      {"service_uri", service},
                      {"group_id", vgroup},
                      {"conference_auto_subscribe", false},
                      {"media", {{"audio_port", base}, {"video_port", base + 2}, {"control_port", base + 4}}}};
  });
  c->mcvideo_authorized_ = c->mcvideo_affiliated_ = true;
  c->mcvideo_selected_group_ = vgroup;
  c->preconfigured_use_only_[vgroup] = false;
  c->mcvideo_profile_ = {{"user_id", alice},
                         {"actions", rights},
                         {"targets", {{"group_emergency_alert", {{"entry_info", "DedicatedGroup"}, {"uri", vgroup}}}}}};
  return c;
}

// Helper: the user's request; whether it was refused.
template <class F> bool refused(F &&request) {
  try {
    request();
    return false;
  } catch (const std::exception &) {
    return true;
  }
}

// Helper: the kinds of the events the client writes to its event stream (mcx::event, stdout) while [run] runs.
template <class Run> std::vector<std::string> events_of(Run run) {
  std::ostringstream out;
  auto *previous = std::cout.rdbuf(out.rdbuf());
  try {
    run();
  } catch (...) {
    std::cout.rdbuf(previous);
    throw;
  }
  std::cout.rdbuf(previous);
  std::vector<std::string> kinds;
  std::istringstream lines(out.str());
  for (std::string line; std::getline(lines, line);) {
    try {
      kinds.push_back(mcx::Json::parse(line).value("event", ""));
    } catch (const std::exception &) {
    }
  }
  return kinds;
}

bool contains(const std::vector<std::string> &kinds, std::string_view kind) {
  return std::find(kinds.begin(), kinds.end(), kind) != kinds.end();
}

// The user indications of an MCVideo call: its invitation answered, its establishment, the permission to transmit
// and its end ("mcvideo_call_invited", "mcvideo_call_active", "mcvideo_transmission_granted", "mcvideo_call_ended"),
// and ringing ("mcvideo_call_ringing").
bool indicates_call(const std::vector<std::string> &kinds) {
  for (const auto *kind : {"mcvideo_call_invited", "mcvideo_call_active", "mcvideo_transmission_granted",
                           "mcvideo_call_ended", "mcvideo_call_ringing"})
    if (contains(kinds, kind)) return true;
  return false;
}

//------------------------------------------------------------------------------
// Helper: the server's media of an MCVideo call (transmission control, video).
mcx::MediaDescription server_media() {
  mcx::MediaDescription media;
  media.control = mcx::MediaControl::transmission;
  media.address = media.floor_address = "127.0.0.1";
  media.audio_port = 31000;
  media.rtcp_port = 31001;
  media.floor_port = 31002;
  media.floor_ssrc = 0x1234;
  media.audio_ssrc = 0x5678;
  mcx::VideoMedia video;
  video.port = 31004;
  video.rtcp_port = 31005;
  video.ssrc = 0x9abc;
  media.video = video;
  return media;
}

//------------------------------------------------------------------------------
// Helper: an initial INVITE of the MCVideo server (P-Asserted-Identity its PSI) with an mcvideo-info body and an offer.
SipMessage invite(const McpttInfo &info, const std::string &dialog, std::vector<mcx::SipHeader> headers = {}) {
  SipMessage m;
  m.method = "INVITE";
  m.dialog_id = dialog;
  m.call_id = dialog;
  m.request_uri = alice;
  m.from_uri = service;
  m.to_uri = alice;
  m.content_type = mcx::mcvideo_service.info_mime;
  m.body = mcx::service_info_xml(info, mcx::mcvideo_service);
  m.parts = {{m.content_type, m.body}};
  headers.push_back({"P-Asserted-Identity", "<" + service + ">"});
  m.headers = std::move(headers);
  m.remote_media = server_media();
  return m;
}

McpttInfo private_info(const std::string &session_type, const std::string &from = bob) {
  McpttInfo info;
  info.session_type = session_type;
  info.request_uri = alice;
  info.calling_user = from;
  return info;
}

//==============================================================================
// Functional alias binding (TS 24.281 clause 20.4.2.1)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clauses 20.4.2.1.2 p1 and 20.4.2.1.3 p1: "if the <allow-functional-alias-binding-with-group> element of
// the <ruleset> element is not present in the MCVideo user profile document [...] or is set to a value of "false",
// the MCVideo client shall inform the MCVideo user and shall exit this procedure." (The parser of the profile lists
// only the rights set to "true": "false" and absent are the same.)
void test_alias_binding_right() {
  for (const bool bind : {true, false}) {
    auto c = mcvideo_client(without("allow-functional-alias-binding-with-group"));
    c->mcvideo_aliases_.insert(alias);
    const bool was_refused = refused([&] { c->mcvideo_alias_binding(bind, alias, {vgroup}); });
    const bool told = c->status_.contains("mcvideo_not_authorised") &&
                      c->status_["mcvideo_not_authorised"].value("action", "") ==
                          "allow-functional-alias-binding-with-group";
    check(was_refused && told && mcx::fake_sip::count("MESSAGE") == 0,
          bind ? "TS 24.281 20.4.2.1.2 p1: no <allow-functional-alias-binding-with-group>: the user is informed and "
                 "the binding procedure exited (no SIP MESSAGE)"
               : "TS 24.281 20.4.2.1.3 p1: no <allow-functional-alias-binding-with-group>: the user is informed and "
                 "the unbinding procedure exited (no SIP MESSAGE)");

    auto d = mcvideo_client();
    d->mcvideo_aliases_.insert(alias);
    d->mcvideo_alias_binding(bind, alias, {vgroup});
    check(mcx::fake_sip::count("MESSAGE") == 1,
          bind ? "TS 24.281 20.4.2.1.2 p1: the right granted: the binding SIP MESSAGE is sent"
               : "TS 24.281 20.4.2.1.3 p1: the right granted: the unbinding SIP MESSAGE is sent");
  }
}

//==============================================================================
// Ambient viewing call rights (TS 24.281 clause 15.2.1.1 p1, p2)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.1 p1 (remote-init): "if the <allow-request-remote-initiated-ambient-viewing> element [...]
// is not present [...] or is set to a value of "false", the MCVideo client shall inform the MCVideo user and shall
// exit this procedure"; p2 the same for a locally initiated call and <allow-request-locally-initiated-ambient-viewing>.
// Each right decides its own type only.
void test_ambient_rights() {
  struct Case {
    const char *type, *right, *refused, *sent;
  };
  for (const auto &[type, right, refused_what, sent_what] :
       {Case{"remote-init", "allow-request-remote-initiated-ambient-viewing",
             "TS 24.281 15.2.1.1 p1: no <allow-request-remote-initiated-ambient-viewing>: the user is informed and the "
             "procedure exited (no INVITE)",
             "TS 24.281 15.2.1.1 p1: the right granted: the remote-init ambient viewing INVITE is sent"},
        Case{"local-init", "allow-request-locally-initiated-ambient-viewing",
             "TS 24.281 15.2.1.1 p2: no <allow-request-locally-initiated-ambient-viewing>: the user is informed and "
             "the procedure exited (no INVITE)",
             "TS 24.281 15.2.1.1 p2: the right granted: the local-init ambient viewing INVITE is sent"}}) {
    auto c = mcvideo_client(without(right));
    const bool was_refused = refused([&] { c->mcvideo_ambient_call(bob, type); });
    const bool told = c->status_.contains("mcvideo_not_authorised") &&
                      c->status_["mcvideo_not_authorised"].value("action", "") == right;
    check(was_refused && told && mcx::fake_sip::count("INVITE") == 0 && !c->mcvideo_call_, refused_what);

    auto d = mcvideo_client();
    d->mcvideo_ambient_call(bob, type);
    check(mcx::fake_sip::count("INVITE") == 1, sent_what);
  }
  // The other type's right does not authorise: only the remote-init right, a local-init call refused.
  auto e = mcvideo_client({"allow-request-remote-initiated-ambient-viewing"});
  check(refused([&] { e->mcvideo_ambient_call(bob, "local-init"); }) && mcx::fake_sip::count("INVITE") == 0,
        "TS 24.281 15.2.1.1 p2: the remote-init right alone does not authorise a locally initiated call");
}

//==============================================================================
// Remote change of the selected group (TS 24.281 clause 9.2.4.2.1 steps 1) and 1A))
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.4.2.1: "1) if: a) the <RemoteGroupSelectionURIList> element does not exist in the MCVideo user
// profile document with one or more <entry> elements [...]; or b) [it] exists [...] and the MCVideo ID of the targeted
// MCVideo user does not match with one of the <entry> elements [...] then: a) should indicate to the requesting MCVideo
// user that they are not authorised to change the selected MCVideo group of the targeted MCVideo user; and b) shall
// skip the rest of the steps of the present clause; 1A) shall determine whether the group document associated with the
// specific MCVideo group contains a <list-service> element that contains a <preconfigured-group-use-only> element. If
// [it] exists and is set to the value "true", then the MCVideo client: a) should indicate to the MCVideo user that
// calls are not allowed on the specific MCVideo group; and b) shall skip the remainder of this procedure".
void test_remote_selection_steps() {
  const auto selection_client = [](mcx::Json targets) {
    auto c = mcvideo_client();
    if (!targets.is_null()) c->mcvideo_profile_["remote_selection_targets"] = std::move(targets);
    c->preconfigured_use_only_[vfield] = false;
    return c;
  };
  const auto not_authorised = [](const Client &c) {
    return c.status_.contains("mcvideo_not_authorised") &&
           c.status_["mcvideo_not_authorised"].value("action", "") == "RemoteGroupSelectionURIList";
  };
  // 1) a): no list (the profile read without <RemoteGroupSelectionURIList>, or one without an <entry>).
  for (const auto &list : {mcx::Json(nullptr), mcx::Json::array()}) {
    auto c = selection_client(list);
    const bool was_refused = refused([&] { c->select_remote(mcx::mcvideo_service, bob, vfield); });
    check(was_refused && not_authorised(*c) && mcx::fake_sip::count("MESSAGE") == 0,
          "TS 24.281 9.2.4.2.1 1)b): no <RemoteGroupSelectionURIList> with an <entry>: the user told he is not "
          "authorised, the rest of the steps skipped (no SIP MESSAGE)");
  }
  // 1) b): a list without the targeted user.
  {
    auto c = selection_client({carol});
    const bool was_refused = refused([&] { c->select_remote(mcx::mcvideo_service, bob, vfield); });
    check(was_refused && not_authorised(*c) && mcx::fake_sip::count("MESSAGE") == 0,
          "TS 24.281 9.2.4.2.1 1)b): the targeted user not in <RemoteGroupSelectionURIList>: the user told, the rest "
          "of the steps skipped (no SIP MESSAGE)");
  }
  // 1A): the targeted user listed, the group preconfigured-use-only.
  {
    auto c = selection_client({bob, carol});
    c->preconfigured_use_only_[vfield] = true;
    const bool was_refused = refused([&] { c->select_remote(mcx::mcvideo_service, bob, vfield); });
    check(c->status_.value("mcvideo_call_not_allowed", "") == vfield,
          "TS 24.281 9.2.4.2.1 1A): the group document's <preconfigured-group-use-only> \"true\" determined: the user "
          "told that calls are not allowed on the group");
    check(was_refused && mcx::fake_sip::count("MESSAGE") == 0,
          "TS 24.281 9.2.4.2.1 1A)b): <preconfigured-group-use-only> \"true\": the remainder skipped (no SIP "
          "MESSAGE)");
  }
  // Authorised, an ordinary group: step 2) on.
  {
    auto c = selection_client({bob});
    c->select_remote(mcx::mcvideo_service, bob, vfield);
    const auto *sent = mcx::fake_sip::last("MESSAGE");
    check(sent && sent->body.find("group-selection-change-request") != std::string::npos &&
              sent->body.find(bob) != std::string::npos && !c->status_.contains("mcvideo_not_authorised"),
          "TS 24.281 9.2.4.2.1 1A): the target listed and no <preconfigured-group-use-only>: the group selection "
          "change request is sent (step 2))");
  }
}

//==============================================================================
// A client busy in another call (TS 24.281 clauses 9.2.1.2.1.2, 9.2.2.2.1.6, 15.2.1.2)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.1.2.1.2 (prearranged group call) and clause 9.2.2.2.1.6 (chat group emergency or imminent peril
// call): "1) may reject the SIP INVITE request if [...] a) the MCVideo client does not have enough resources to handle
// the call; [...] 2) if the SIP INVITE request is rejected in step 1), shall respond toward participating MCVideo
// function either with appropriate reject code as specified in 3GPP TS 24.229 [11] and warning texts as specified in
// clause 4.4.2 or with SIP 480 (Temporarily unavailable) response not including warning texts if the user is
// authorised to restrict the reason for failure". Clause 15.2.1.2 (ambient viewing call): "2) [...] a) shall respond
// [...] either with: i) an appropriate reject code [...] and warning texts as specified in clause 4.4.2; or ii) [480]".
// This client has one MCVideo call at a time; its user is not authorised to restrict the reason.
void test_busy_rejection() {
  struct Case {
    const char *session_type;
    bool emergency;
    int warn_code;
    const char *what;
  };
  for (const auto &[session_type, emergency, warn_code, what] :
       {Case{"prearranged", false, 103,
             "TS 24.281 9.2.1.2.1.2 p3 2): busy: the group call INVITE rejected with 486 and the clause 4.4.2 warning "
             "text 103"},
        Case{"chat", true, 103,
             "TS 24.281 9.2.2.2.1.6 p3 2): busy: the emergency chat group call INVITE rejected with 486 and the clause "
             "4.4.2 warning text 103"},
        Case{"ambient-viewing", false, 124,
             "TS 24.281 15.2.1.2 2)a)i): busy: the ambient viewing INVITE rejected with 486 and the clause 4.4.2 "
             "warning text 124"}}) {
    auto c = mcvideo_client();
    c->mcvideo_call_ = c->new_mcvideo_call(); // the call in progress
    c->mcvideo_call_->dialog = "first-call";
    c->mcvideo_call_->type = "private";
    c->mcvideo_call_->peer = carol;
    McpttInfo info;
    info.session_type = session_type;
    if (std::string(session_type) == "ambient-viewing") {
      info = private_info(session_type);
      info.ambient_listening_type = "local-init";
    } else {
      info.request_uri = alice;
      info.calling_group = vgroup;
      if (emergency) info.emergency = true;
    }
    const auto answer = c->mcvideo_invite(invite(info, "second-call"));
    const auto warning = mcx::get_header(answer.headers, "Warning");
    check(answer.status_code == 486 && mcx::client_rules::has_warning(warning, warn_code) &&
              c->mcvideo_call_ && c->mcvideo_call_->dialog == "first-call",
          what);
  }
}

//==============================================================================
// Priv-Answer-Mode "Manual" (TS 24.281 clause 10.2.2.2.2 8)c))
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 10.2.2.2.2: "8) shall perform the manual commencement procedures specified in clause 6.2.3.2.1 if
// [...] c) SIP INVITE request contains a Priv-Answer-Mode header field with the value of "Manual"" (clause 6.2.3.2.1:
// a SIP 180 (Ringing), the 200 (OK) once the user accepts). With the service setting automatic commencement (the
// default) and Answer-Mode "Auto", Priv-Answer-Mode "Manual" still rings; Priv-Answer-Mode "Auto" answers at once
// (7) c)).
void test_priv_answer_mode_manual() {
  {
    auto c = mcvideo_client();
    const auto answer = c->mcvideo_invite(
        invite(private_info("private"), "manual-call", {{"Priv-Answer-Mode", "Manual"}, {"Answer-Mode", "Auto"}}));
    check(answer.status_code == 180 && c->mcvideo_call_ && c->mcvideo_call_->state == "ringing" &&
              c->mcvideo_call_->pending_answer,
          "TS 24.281 10.2.2.2.2 8)c): Priv-Answer-Mode \"Manual\" (setting automatic, Answer-Mode Auto): manual "
          "commencement, 180 (Ringing) and the 200 (OK) held for the user");
  }
  {
    auto c = mcvideo_client();
    const auto answer = c->mcvideo_invite(invite(private_info("private"), "auto-call", {{"Priv-Answer-Mode", "Auto"}}));
    check(answer.status_code == 200 && c->mcvideo_call_ && c->mcvideo_call_->state != "ringing",
          "10.2.2.2.2 7)c): Priv-Answer-Mode \"Auto\": automatic commencement, 200 (OK) at once");
  }
}

//==============================================================================
// The functional alias in use in the emergency alerts (TS 24.281 clauses 11.2.1.1, 11.2.1.2, 12.1A.1.1, 12.1A.1.2)
//==============================================================================

bool has_alias(const mcx::fake_sip::Sent *sent) {
  return sent && sent->body.find("functional-alias-URI") != std::string::npos &&
         sent->body.find(alias) != std::string::npos;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 11.2.1.1 p4 (and clause 11.2.1.2 p2 for the cancellation): "4) shall include an
// application/vnd.3gpp.mcvideo-info+xml MIME body [...] with: [...] d) if the MCVideo client needs to include an
// active functional alias in the SIP MESSAGE request, the <anyExt> element with the <functional-alias-URI> element
// set to the URI of the used functional alias". Clauses 12.1A.1.1 p4 and 12.1A.1.2 p4, the ad hoc group emergency
// alert and its cancellation, the same 4)d). The alias used is the one the user selected among the activated ones
// (mcvideo_presented_alias); with none in use, the element is left out.
void test_alerts_carry_alias() {
  auto c = mcvideo_client();
  c->mcvideo_aliases_.insert(alias);
  c->mcvideo_alias_in_use_ = alias;
  c->mcvideo_alert(true);
  check(has_alias(mcx::fake_sip::last("MESSAGE")),
        "TS 24.281 11.2.1.1 4)d): the emergency alert carries the active functional alias in use in "
        "<anyExt><functional-alias-URI>");
  harness::answer_last("MESSAGE", harness::response(200));
  c->mcvideo_alert(false);
  check(mcx::fake_sip::count("MESSAGE") == 2 && has_alias(mcx::fake_sip::last("MESSAGE")),
        "TS 24.281 11.2.1.2 4)d): the emergency alert cancellation carries the functional alias in use in "
        "<anyExt><functional-alias-URI>");

  auto d = mcvideo_client();
  d->mcvideo_aliases_.insert(alias);
  d->mcvideo_alias_in_use_ = alias;
  d->mcvideo_adhoc_alert("all");
  check(has_alias(mcx::fake_sip::last("MESSAGE")),
        "TS 24.281 12.1A.1.1 4)d): the ad hoc group emergency alert carries the functional alias in use in "
        "<anyExt><functional-alias-URI>");
  d->mcvideo_adhoc_alert_group_ = "sip:adhoc-1@mcx.test"; // the identity the alert's 2xx gave
  d->mcvideo_adhoc_alert("cancel");
  check(mcx::fake_sip::count("MESSAGE") == 2 && has_alias(mcx::fake_sip::last("MESSAGE")),
        "TS 24.281 12.1A.1.2 4)d): the ad hoc group emergency alert cancellation carries the functional alias in use "
        "in <anyExt><functional-alias-URI>");

  // No functional alias in use: none included.
  auto e = mcvideo_client();
  e->mcvideo_alert(true);
  const auto *sent = mcx::fake_sip::last("MESSAGE");
  check(sent && sent->body.find("functional-alias-URI") == std::string::npos,
        "11.2.1.1 4)d): no functional alias in use: no <functional-alias-URI>");
}

//==============================================================================
// No indication to the viewed-to user of an ambient viewing call (TS 24.281 clauses 15.2.1.1 to 15.2.1.4)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.1, on the 200 (OK): "3) if this is a locally initiated ambient viewing call, shall not
// provide any indication to the user that the call has been successfully established". Clause 15.2.1.3 (the client
// releases the call): "2) if the cached ambient viewing client role is equal to "viewed-to MCVideo user", shall
// provide no indication that an ambient viewing call has been terminated". The remotely initiated call's originator
// (the viewing user) is told both.
void test_ambient_originating_hidden() {
  for (const auto *type : {"local-init", "remote-init"}) {
    const bool local = std::string(type) == "local-init";
    auto c = mcvideo_client();
    c->mcvideo_ambient_call(bob, type);
    const auto dialog = c->mcvideo_call_->dialog;
    const auto established = events_of([&] {
      harness::answer_last("INVITE",
                           harness::response(200, {{"Feature-Caps", "*;+g.3gpp.mcvideo.ambient-viewing-call-release"}}));
      c->mcvideo_call_state(dialog, SipCallState::confirmed);
    });
    if (local)
      check(!indicates_call(established) && contains(established, "mcvideo_ambient_call_active"),
            "TS 24.281 15.2.1.1 p6 3): the 200 (OK) of a locally initiated ambient viewing call: no indication that "
            "the call has been successfully established");
    else
      check(contains(established, "mcvideo_call_active"),
            "15.2.1.1: the viewing user (remote-init) is told the call is established");
    check(c->mcvideo_call_ && c->mcvideo_call_->ambient_role == (local ? "viewed-to" : "viewing"),
          "15.2.1.1: the ambient viewing client role cached");
    // The user's release (clause 15.2.1.3), allowed with the release capability of the 200 (OK).
    const auto ended = events_of([&] { c->mcvideo_hangup_command(); });
    check(mcx::fake_sip::count("BYE") == 1, "15.2.1.3: the BYE sent");
    if (local)
      check(!indicates_call(ended) && contains(ended, "mcvideo_ambient_call_ended"),
            "TS 24.281 15.2.1.3 p3 2): the viewed-to MCVideo user's release: no indication that the ambient viewing "
            "call has been terminated");
    else
      check(contains(ended, "mcvideo_call_ended"), "15.2.1.3: the viewing user is told the call has been terminated");
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.2 (an ambient viewing call received): "8) if the received SIP INVITE request includes an
// alert-info header field [...] set to a value of "<file:///dev/null>" shall not give any indication of the progress
// of the call to the MCVideo user". Clause 15.2.1.4 (the server releases the call, a BYE): "2) if the cached ambient
// viewing client role is equal to "viewed-to MCVideo user", shall provide no indication that an ambient viewing call
// has been terminated". The viewing user (local-init, no such Alert-Info) is shown the call.
void test_ambient_terminating_hidden() {
  for (const auto *type : {"remote-init", "local-init"}) {
    const bool remote = std::string(type) == "remote-init";
    auto c = mcvideo_client();
    auto info = private_info("ambient-viewing");
    info.ambient_listening_type = type;
    std::vector<mcx::SipHeader> headers = {{"Priv-Answer-Mode", "Auto"}};
    if (remote) headers.push_back({"Alert-Info", "<file:///dev/null>"});
    int status = 0;
    const auto progress = events_of([&] {
      status = c->mcvideo_invite(invite(info, "ambient-dialog", headers)).status_code;
      c->mcvideo_call_state("ambient-dialog", SipCallState::confirmed);
    });
    check(status == 200, "15.2.1.2 6): the ambient viewing call answered automatically");
    if (remote)
      check(!indicates_call(progress) && contains(progress, "mcvideo_ambient_call_active"),
            "TS 24.281 15.2.1.2 8): Alert-Info <file:///dev/null>: no indication of the progress of the call to the "
            "MCVideo user (neither the invitation answered nor the call established)");
    else
      check(contains(progress, "mcvideo_call_active"), "15.2.1.2: the viewing user (local-init) is shown the call");
    check(c->mcvideo_call_ && c->mcvideo_call_->ambient_role == (remote ? "viewed-to" : "viewing"),
          "15.2.1.2: the ambient viewing client role cached");
    const auto ended = events_of([&] { c->mcvideo_call_state("ambient-dialog", SipCallState::disconnected); });
    if (remote)
      check(!indicates_call(ended) && contains(ended, "mcvideo_ambient_call_ended") && !c->mcvideo_call_,
            "TS 24.281 15.2.1.4 p2 2): the BYE, viewed-to MCVideo user: no indication that the ambient viewing call "
            "has been terminated");
    else
      check(contains(ended, "mcvideo_call_ended"), "15.2.1.4: the viewing user is told the call has been terminated");
  }
}

//------------------------------------------------------------------------------
// MCVideo calls that are not ambient viewing calls are indicated as before (the hiding is the viewed-to user's only).
void test_ordinary_call_indicated() {
  auto c = mcvideo_client();
  const auto shown = events_of([&] {
    c->mcvideo_invite(invite(private_info("private"), "plain-call", {{"Priv-Answer-Mode", "Auto"}}));
    c->mcvideo_call_state("plain-call", SipCallState::confirmed);
  });
  check(contains(shown, "mcvideo_call_invited") && contains(shown, "mcvideo_call_active") &&
            !contains(shown, "mcvideo_ambient_call_active"),
        "a private call is indicated to the user (invitation answered, call established)");
}

//==============================================================================
// The emergency alert cancellation (TS 24.281 clause 11.2.1.2) asked for with mcvideo-alert off
//==============================================================================

// The <mcvideo-Params> of the last MESSAGE.
McpttInfo sent_message_info() {
  const auto *sent = mcx::fake_sip::last("MESSAGE");
  if (!sent) return {};
  for (const auto &part : sent->parts.empty() ? mcx::parse_body_parts(sent->content_type, sent->body) : sent->parts)
    if (part.content_type.starts_with(mcx::mcvideo_service.info_mime))
      return mcx::parse_service_info(part.body, mcx::mcvideo_service);
  return {};
}

//------------------------------------------------------------------------------
// TS 24.281 clause 11.2.1.2 p2: "4) shall include an application/vnd.3gpp.mcvideo-info+xml MIME body [...] with: a) the
// <mcvideo-request-uri> element set to the MCVideo group identity; b) the <alert-ind> element set to a value of
// "false"; c) if the MCVideo user is cancelling an MCVideo emergency alert originated by another MCVideo user, include
// the <originated-by> element set to the MCVideo ID of the MCVideo user who originated the MCVideo emergency alert";
// "5) if the MCVideo user has additionally requested the cancellation of the in-progress emergency state of the
// MCVideo group and this is an authorised request [...] as determined by clause 6.2.8.1.7, shall include an
// <emergency-ind> element set to a value of "false""; "7) if the generated SIP MESSAGE request does not contain an
// <originated-by> element [...], shall set the MCVideo emergency alert state to "MVEA 4: Emergency-alert-cancel-
// pending"". Clause 6.2.8.1.6 p3: the cancellation is authorised by <allow-cancel-emergency-alert>, whoever originated
// the alert; clause 6.2.8.1.7: the group's emergency cancellation by <allow-cancel-group-emergency>.
void test_alert_cancel_command() {
  auto rights = all_rights;
  rights.push_back("allow-cancel-group-emergency");
  auto c = mcvideo_client(rights);
  c->mcvideo_set_group_alert_state(3);
  c->mcvideo_command("mcvideo-alert off user=" + bob + " group=" + vfield + " emergency");
  auto sent = sent_message_info();
  check(mcx::fake_sip::count("MESSAGE") == 1 && sent.request_uri == vfield,
        "TS 24.281 11.2.1.2 p2 4)a): <mcvideo-request-uri> the group the user names (group=)");
  check(sent.alert == false, "TS 24.281 11.2.1.2 p2 4)b): <alert-ind> false");
  check(sent.originated_by == bob,
        "TS 24.281 11.2.1.2 p2 4)c): another user's alert cancelled (user=): <originated-by> that user's MCVideo ID");
  check(sent.emergency == false,
        "TS 24.281 11.2.1.2 p2 5): the group's in-progress emergency state cancelled too (emergency), authorised: "
        "<emergency-ind> false");
  check(c->mcvideo_group_alert_state_ == 3,
        "TS 24.281 11.2.1.2 p2 7): with <originated-by> the user's own MVEA state is left as it is (not MVEA 4)");

  // The user's own alert on the selected group: no <originated-by>, no <emergency-ind>, MVEA 4.
  c.reset();
  c = mcvideo_client(rights);
  c->mcvideo_set_group_alert_state(3);
  c->mcvideo_command("mcvideo-alert off");
  sent = sent_message_info();
  check(sent.request_uri == vgroup && sent.originated_by.empty() && !sent.emergency.has_value(),
        "TS 24.281 11.2.1.2 p2 4)c): the user's own alert (no user=): no <originated-by>, on the selected group");
  check(c->mcvideo_group_alert_state_ == 4,
        "TS 24.281 11.2.1.2 p2 7): without <originated-by>: MVEA 4: Emergency-alert-cancel-pending");

  // Without <allow-cancel-group-emergency> the alert cancellation goes without <emergency-ind>.
  c.reset();
  c = mcvideo_client();
  c->mcvideo_command("mcvideo-alert off user=" + bob + " emergency");
  sent = sent_message_info();
  check(mcx::fake_sip::count("MESSAGE") == 1 && sent.originated_by == bob && !sent.emergency.has_value(),
        "TS 24.281 6.2.8.1.7 2): <allow-cancel-group-emergency> not granted: an unauthorised request for the "
        "in-progress emergency group state cancellation, no <emergency-ind> (11.2.1.2 p2 5))");

  // Without <allow-cancel-emergency-alert> nothing is sent, the other user's alert as the user's own.
  c.reset();
  c = mcvideo_client(without("allow-cancel-emergency-alert"));
  check(refused([&] { c->mcvideo_command("mcvideo-alert off user=" + bob); }) && mcx::fake_sip::count("MESSAGE") == 0,
        "TS 24.281 6.2.8.1.6 p3: without <allow-cancel-emergency-alert> the cancellation of another user's alert is "
        "unauthorised: nothing sent");

  // The arguments go with off only, and user= names another user.
  c.reset();
  c = mcvideo_client(rights);
  check(refused([&] { c->mcvideo_command("mcvideo-alert on user=" + bob); }) &&
            refused([&] { c->mcvideo_command("mcvideo-alert off user=" + alice); }) &&
            refused([&] { c->mcvideo_command("mcvideo-alert off bogus"); }) && mcx::fake_sip::count("MESSAGE") == 0,
        "mcvideo-alert: user=, group= and emergency go with off; user= names another user");
}

//==============================================================================
// The user's own selection of a group (mcvideo-group)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 has no procedure for the user's selection of a group: the selected group is the client's own (clause
// 9.2.4.2.2 2) a) changes it at a remote request). The selection sends nothing; the requests on "the MCVideo group"
// then name the selected group (clause 11.2.1.2 p2 4)a)). With affiliate, a group the client is not affiliated to is
// affiliated by clause 8.2.1.2: the PUBLISH names "all MCVideo groups where the targeted MCVideo user indicates its
// interest" (p4 5)c)), the group selected before among them.
void test_local_group_selection() {
  auto c = mcvideo_client();
  c->mcvideo_groups_ = {vgroup};
  c->mcvideo_command("mcvideo-group " + vfield);
  c->mcvideo_status();
  check(c->status_.value("mcvideo_selected_group", std::string{}) == vfield && mcx::fake_sip::sent().empty() &&
            !c->mcvideo_affiliated_,
        "mcvideo-group: the selected group changed (status mcvideo_selected_group), nothing sent");
  c->mcvideo_command("mcvideo-alert off");
  check(sent_message_info().request_uri == vfield,
        "TS 24.281 11.2.1.2 p2 4)a): the cancellation names the group the user selected");
  c->mcvideo_command("mcvideo-group " + vgroup);
  check(c->mcvideo_group() == vgroup && c->mcvideo_affiliated_ && mcx::fake_sip::count("PUBLISH") == 0,
        "mcvideo-group: the group selected back, affiliated still, nothing sent");

  c.reset();
  c = mcvideo_client();
  c->mcvideo_groups_ = {vgroup};
  c->mcvideo_command("mcvideo-group " + vfield + " affiliate");
  const auto *publish = mcx::fake_sip::last("PUBLISH");
  check(publish && publish->body.find(vfield) != std::string::npos && publish->body.find(vgroup) != std::string::npos,
        "TS 24.281 8.2.1.2 p4 5)c): mcvideo-group affiliate: the PUBLISH names the group selected and the one "
        "selected before");
  check(c->mcvideo_group() == vfield, "mcvideo-group affiliate: the group selected");
  check(refused([&] { c->mcvideo_command("mcvideo-group"); }) &&
            refused([&] { c->mcvideo_command("mcvideo-group " + vfield + " bogus"); }),
        "mcvideo-group <group> [affiliate]");
}

} // namespace

int main() {
  test_alias_binding_right();
  test_ambient_rights();
  test_remote_selection_steps();
  test_busy_rejection();
  test_priv_answer_mode_manual();
  test_alerts_carry_alias();
  test_ambient_originating_hidden();
  test_ambient_terminating_hidden();
  test_ordinary_call_indicated();
  test_alert_cancel_command();
  test_local_group_selection();
  return harness::finish("mcvideo_calls");
}
