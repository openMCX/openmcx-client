//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The control commands of the client: its own test and dispatcher interface, each starting an MCPTT procedure or
// handing the command to the MCData, MCVideo, location, group management or private call service commands.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19),
// TS 23.379 V19.11.0 (Rel-19), RFC 3261.

#include "client.hpp"
#include "mcx/refer.hpp"

namespace mcx {

namespace {
// The MCPTT commands of the procedures shared with MCVideo (core/settings_affiliation.cpp, procedures_command).
const std::set<std::string> mcptt_procedure_verbs{
    "settings-publish",      "settings-subscribe", "settings-resubscribe", "settings-unsubscribe",
    "affiliation-subscribe", "affiliation-unsubscribe", "affiliate-remote", "affiliation-accept",
    "affiliation-decline",   "gdd-subscribe",      "gdd-resubscribe",      "gdd-unsubscribe"};
} // namespace

//------------------------------------------------------------------------------
// TS 24.380 clause 14.2.5 (an implementation option): a call command ("call ...", "chat ...", "private ...",
// "private-fa ...", "first-to-answer[-fa] ...", "adhoc ...") may end in "implicit" or "implicit=<WAV>" (the INVITE
// is an implicit floor request; the WAV is sent once the floor is granted, mcptt.implicit_wav by default) or
// "no-implicit"; the word is taken off and kept for the call (next_implicit_). TS 24.380 clause 6.2.1 item 2: a
// "rejoin" is never an implicit floor request. Returns the command without the word.
std::string Client::take_implicit_choice(const std::string &cmd) {
  next_implicit_.reset();
  auto word = client_rules::implicit_word(cmd);
  if (word.rejoin) throw std::runtime_error("a rejoin is not an implicit floor request");
  if (!word.requested) return word.command;
  ImplicitChoice choice{*word.requested, word.wav};
  if (choice.requested && choice.wav.empty()) choice.wav = cfg_.at("mcptt").value("implicit_wav", std::string{});
  next_implicit_ = choice;
  return word.command;
}

//------------------------------------------------------------------------------
// Command entry point: signal the location reporting triggers of a call request (TS 24.379 clause 13.2.2), let a call
// request by a listened-to user end its ambient listening call (TS 23.379 clause 10.14.3.3, place_call()) and run
// the command, without its implicit floor request choice (take_implicit_choice).
void Client::command(const std::string &command_line) {
  const auto cmd = take_implicit_choice(command_line);
  // McpttSignallingEvent triggers (TS 24.379 annex F.3): a non-emergency group or private call.
  if (cmd == "call" || cmd == "rejoin" || cmd == "chat" || cmd == "call broadcast")
    location_signal(location::Event::GroupCallNonEmergency);
  if (cmd.starts_with("private ") && cmd.find("emergency") == std::string::npos)
    location_signal(location::Event::PrivateCallNonEmergency);
  // A call request by a listened-to user ends its ambient listening call.
  if (cmd == "call" || cmd.starts_with("call ") || cmd == "rejoin" || cmd == "chat" || cmd.starts_with("chat ") ||
      cmd.starts_with("private ") || cmd.starts_with("private-fa ") || cmd.starts_with("first-to-answer ") ||
      cmd.starts_with("first-to-answer-fa ") || cmd.starts_with("adhoc ") || cmd.starts_with("ambient ") ||
      cmd.starts_with("callback-fulfil "))
    place_call([&] { run_command(cmd); });
  else
    run_command(cmd);
}

//------------------------------------------------------------------------------
// Command: run one control command:
//   emergency|imminent on|off, imminent off <group>, emergency on|off alert (a group: emergency off alert, the
//     emergency and the user's own alert cancelled together, clauses 6.2.8.1.3 and 12.1.1.5 6)), alert on|off [<user>]:
//     priority changes and emergency alerts
//     (TS 24.379 clause 10.1.1.2.1.3 to clause 10.1.1.2.1.5, clause 11.1.1.2.1.4, clause 11.1.1.2.1.5, clause 12.1.1.1,
//     clause 12.1.1.2);
//   regroup create|users|remove: regroup using a preconfigured group (clause 16.2.1.1, clause 16.3.1.1,
//     clause 16.2.1.2);
//   priority <0..99>, answer-mode auto|manual, ambient-source <wav>|none: local settings;
//   group <group> [from=<group>]: select and affiliate to a group (clause 9.2.1.2), fetching its group document;
//   floor-confirm, queue-status, ptt <wav>, release: floor control (TS 24.380 clause 6.2.4.9.12, clause 6.2.4.9.9,
//     clause 6.2.4.3.5, clause 6.2.4.5.3); queued-requests [<MCPTT ID>...], media-stop, media-resume,
//     revoke-request <MCPTT ID>: queued floor request cancellation, unicast media flow control, floor revoke request
//     (clauses 6.2.4.7.4, 6.2.4.3.8, 6.2.4.3.9, 6.2.4.3.10);
//   answer, reject: answer a call in manual commencement mode (TS 24.379 clause 6.2.3.2);
//   call [broadcast] [emergency [alert]|imminent], chat [emergency [alert]|imminent], rejoin, call force: group call
//     (clause 10.1.1.2.1.1), chat group call (clause 10.1.2.2.1.1), rejoin by session identity; a call command may
//     end in implicit[=<WAV>] or no-implicit (take_implicit_choice);
//   pre-establish [implicit], pre-session-modify [implicit|explicit] [update], pre-session-release: the
//     pre-established session (clauses 8.2.1, 8.3.1.1, 8.4.1.1; mcptt/pre_established.cpp);
//   chat-join <group>: test aid for the server's refusals;
//   hangup: release the call (clause 10.1.1.2.3.1, clause 11.1.3.1.1.1, ambient clause 11.1.6.2.1.3);
//   affiliate, deaffiliate: affiliation status change (clause 9.2.1.2);
//   settings-publish [remove]: the PUBLISH for the MCPTT service settings only (clause 7.2.3);
//   settings-subscribe [fetch], settings-resubscribe, settings-unsubscribe: the MCPTT service settings (clause 7.2.4);
//   affiliation-subscribe <MCPTT ID> [fetch], affiliation-unsubscribe <MCPTT ID>: the affiliation status of another
//     user (clause 9.2.1.3); affiliate-remote <MCPTT ID> <group> affiliate|deaffiliate mandatory|negotiated: a change
//     for another user (clauses 9.2.1.2, 9.2.1.4); affiliation-accept [<group>...], affiliation-decline: the user's
//     answer to a negotiated-mode request (clause 9.2.1.5);
//   gdd-subscribe <group> [fetch] [status] [broadcast] [regroup] [call] [affiliated], gdd-resubscribe <group>,
//     gdd-unsubscribe <group>: the subscription to group dynamic data (clause 9.2.1.6);
//   options <SIP URI>: reachability probe (RFC 3261 section 11);
//   log-off, log-on: log off every MC service (clause 7.2.1A step 4 and NOTE 3) and de-register, then back;
//   quit; the other words go to the private call service, ad hoc, functional alias, MCData, MCVideo, SEAL, location,
//   profile and group management commands.
void Client::run_command(const std::string &cmd) {
  const auto verb = cmd.substr(0, cmd.find(' '));
  if (mcptt_procedure_verbs.contains(verb)) {
    // TS 24.379 clauses 7.2.3, 7.2.4, 9.2.1.2 to 9.2.1.6 (core/settings_affiliation.cpp).
    std::istringstream words(cmd.substr(verb.size()));
    procedures_command(mcptt_service, verb, words);
  } else if (cmd == "emergency off alert" && call_type_ != "private") {
    // TS 24.379 clause 6.2.8.1.3 (third case; clauses 10.1.1.2.1.4 2), 10.1.2.2.1.3) in a group call, clause 12.1.1.5
    // 6) with no call ongoing: the user cancels the group's emergency and, with it, this user's own emergency alert.
    change_priority(true, false, {}, false, true);
  } else if (cmd == "emergency on alert" || cmd == "emergency off alert") {
    if (call_type_ != "private") throw std::runtime_error("use 'alert on|off' for group emergency alerts");
    change_private_priority(cmd.starts_with("emergency on"), true);
  } else if (cmd == "emergency cancel-other" || cmd.starts_with("emergency cancel-other ")) {
    // TS 24.379 clauses 6.2.8.1.14, 6.2.8.3.8: emergency cancel-other [alert [<originator>]].
    std::istringstream words(cmd.substr(22));
    std::string word, originator;
    words >> word >> originator;
    if (!word.empty() && word != "alert") throw std::runtime_error("usage: emergency cancel-other [alert [<user>]]");
    third_party_cancel(word == "alert", originator);
  } else if (cmd == "emergency clear") {
    // TS 24.379 annex G.1, state-clearing event "MCPTT user manually clears the state": no signalling; an outstanding
    // emergency alert is cancelled with "alert off" / "adhoc-alert cancel", an emergency call by "emergency off".
    emergency_state_ = false;
    event("emergency_state_cleared", {{"by", "user"}});
  } else if (cmd == "emergency on" || cmd == "emergency off") {
    change_priority(true, cmd.ends_with("on"));
  } else if (cmd == "imminent on" || cmd == "imminent off") {
    change_priority(false, cmd.ends_with("on"));
  } else if (cmd.starts_with("imminent off ")) {
    imminent_state_cancel(cmd.substr(13)); // TS 24.379 clause 10.1.6.2.1, a named group with no call ongoing
  } else if (cmd == "alert on" || cmd == "alert off" || cmd.starts_with("alert off ")) {
    // alert off [<user> [<group>]]: the group the alert was shown for (the selected group or a monitored one).
    std::istringstream words(cmd.size() > 10 ? cmd.substr(10) : std::string{});
    std::string origin, shown;
    words >> origin >> shown;
    change_alert(cmd == "alert on", origin, shown);
  } else if (cmd.starts_with("regroup ")) {
    regroup_request_command(cmd);
  } else if (cmd.starts_with("priority ")) {
    floor_priority_command(cmd);
  } else if (cmd.starts_with("answer-mode ")) {
    answer_mode_command(cmd);
  } else if (cmd.starts_with("remote-floor ")) {
    // TS 24.379 clause 18.1.1.1: remote-floor <MCPTT ID> [<group>] (no group: the emergency private call).
    std::istringstream words(cmd.substr(13));
    std::string target, called;
    words >> target >> called;
    if (target.empty()) throw std::runtime_error("usage: remote-floor <MCPTT ID> [<group>]");
    remote_floor_command(target, called);
  } else if (cmd.starts_with("remote-select ")) {
    // TS 24.379 clause 10.1.4.2.1: remote-select <MCPTT ID> <group>.
    std::istringstream words(cmd.substr(14));
    std::string target, selected;
    words >> target >> selected;
    if (target.empty() || selected.empty()) throw std::runtime_error("usage: remote-select <MCPTT ID> <group>");
    select_remote(mcptt_service, target, selected);
  } else if (cmd.starts_with("group ")) {
    select_group(cmd);
  } else if (cmd == "floor-confirm") {
    if (!floor_timers_.confirm_queued_grant()) throw std::runtime_error("no queued floor grant awaiting confirmation");
    requesting_ = false;
    talking_ = true;
    next_audio_ = monotonic_ms();
  } else if (cmd == "queue-status") {
    send_floor(FloorType::QueuePositionRequest);
  } else if (cmd == "queued-requests" || cmd.starts_with("queued-requests ")) {
    queued_requests_command(cmd.substr(std::string_view("queued-requests").size())); // TS 24.380 clause 6.2.4.7.4
  } else if (cmd == "media-stop" || cmd == "media-resume") {
    media_flow_command(cmd == "media-resume"); // TS 24.380 clauses 6.2.4.3.8, 6.2.4.3.9
  } else if (cmd.starts_with("revoke-request ")) {
    revoke_request_command(cmd.substr(15)); // TS 24.380 clause 6.2.4.3.10
  } else if (cmd == "answer" || cmd == "reject") {
    answer_command(cmd);
  } else if (cmd == "call" || cmd == "rejoin" || cmd == "call emergency" || cmd == "call imminent" ||
             cmd == "call broadcast" || cmd == "call broadcast emergency" || cmd == "call broadcast imminent" ||
             cmd == "chat" || cmd == "chat emergency" || cmd == "chat imminent" || cmd == "call force" ||
             cmd == "call emergency alert" || cmd == "call broadcast emergency alert" || cmd == "chat emergency alert") {
    group_call_command(cmd);
  } else if (cmd == "pre-establish" || cmd.starts_with("pre-establish ")) {
    pre_establish_command(cmd);
  } else if (cmd.starts_with("pre-session-modify")) {
    pre_session_modify_command(cmd);
  } else if (cmd == "pre-session-release") {
    pre_session_release_command();
  } else if (cmd.starts_with("chat-join ")) {
    chat_join_command(cmd);
  } else if (cmd == "conference-subscribe") {
    subscribe_conference(true);
  } else if (cmd == "conference-unsubscribe") {
    unsubscribe_conference();
  } else if (cmd.starts_with("callback ") || cmd.starts_with("callback-cancel ") ||
             cmd.starts_with("callback-fulfil ") || cmd.starts_with("remote-call ") ||
             cmd.starts_with("remote-group-call ") || cmd.starts_with("transfer ") || cmd.starts_with("forward ")) {
    private_service_command(cmd);
  } else if (cmd.starts_with("ambient ")) {
    ambient_call(cmd.substr(8));
  } else if (cmd.starts_with("ambient-source ")) {
    const auto path = cmd.substr(15);
    if (path != "none") (void)read_wav(path);
    ambient_source_ = path == "none" ? std::string{} : path;
  } else if (cmd.starts_with("sds") || cmd.starts_with("mcdata-") || cmd.starts_with("fd-") ||
             cmd.starts_with("ipcon")) {
    mcdata_command(cmd);
  } else if (cmd.starts_with("adhoc-alert ")) {
    adhoc_alert(cmd.substr(12));
  } else if (cmd == "adhoc-release") {
    adhoc_release();
  } else if (cmd.starts_with("adhoc-modify ")) {
    adhoc_modify(cmd.substr(13));
  } else if (cmd.starts_with("adhoc ")) {
    adhoc_call(cmd.substr(6));
  } else if (cmd.starts_with("private ")) {
    private_call(cmd.substr(8));
  } else if (cmd.starts_with("private-fa ")) {
    private_call(cmd.substr(11), true);
  } else if (cmd.starts_with("first-to-answer-fa ")) {
    first_to_answer_call(cmd.substr(19), true);
  } else if (cmd.starts_with("fa ")) {
    functional_alias_command(cmd.substr(3));
  } else if (cmd.starts_with("first-to-answer ")) {
    first_to_answer_call(cmd.substr(16));
  } else if (cmd.starts_with("ptt ")) {
    ptt_command(cmd);
  } else if (cmd == "release") {
    if (!ambient_hidden()) release();
  } else if (cmd == "affiliation-subscription end" || cmd == "affiliation-subscription start") {
    // Test aid: end the MCPTT affiliation status subscription (an in-dialog SUBSCRIBE with Expires 0, the final NOTIFY
    // ends it here) or start a new one (TS 24.379 clause 9.2.1.3). The affiliations themselves stay (clause 9.2.2.2.4).
    if (cmd.ends_with("start")) {
      if (subscription_.empty()) subscribe_affiliation(false);
    } else if (!subscription_.empty()) {
      sip_.request_in_dialog(subscription_, "SUBSCRIBE", {}, {},
                             {{"Event", "presence"}, {"Expires", "0"}, {"P-Preferred-Service", mcptt_icsi}});
      subscription_refresh_at_ = 0;
    }
  } else if (cmd == "refresh-affiliation") {
    // Test aid: refresh the MCPTT (and MCVideo) affiliation status subscriptions now, as the timer does before the
    // granted duration ends (TS 24.379 clause 9.2.1.3, TS 24.281 clause 8.2.1.3).
    refresh_affiliation_subscription(false);
    if (mcvideo_enabled()) refresh_affiliation_subscription(true);
  } else if (cmd == "refresh-reinvite" || cmd.starts_with("refresh-reinvite ")) {
    // Test aid: a session refresh by re-INVITE (RFC 4028 section 7.4) with the current offer and no MC service
    // information, as a third-party client may send; the final status goes to last_refresh. Options change only the
    // offer of this request, never the call's own media description (local_): "hold" and "resume" offer sendonly
    // and sendrecv (RFC 5359 section 2.1); "floor-ssrc changed" offers a new floor control SSRC and "floor-ssrc
    // colliding" the server's own (remote_), both of which the server refuses (TS 24.380 clause 4.3.3.1), and
    // "floor-ssrc <number>" the given one (a relay refuses one used before under the CSK). After a
    // rejection the call goes on with its negotiated media (RFC 3261 section 14.1).
    if (dialog_.empty()) {
      failure("refresh-reinvite: no call");
    } else {
      auto offer = call_reinvite_offer();
      std::istringstream words(cmd.substr(std::string_view("refresh-reinvite").size()));
      for (std::string word; words >> word;) {
        if (word == "hold") {
          offer.direction = "sendonly";
        } else if (word == "resume") {
          offer.direction = "sendrecv";
        } else if (word == "floor-ssrc") {
          std::string kind;
          words >> kind;
          if (kind == "changed") {
            do offer.floor_ssrc = mcx::random_ssrc();
            while (offer.floor_ssrc == local_.floor_ssrc || (remote_ && offer.floor_ssrc == remote_->floor_ssrc));
          } else if (kind == "colliding" && remote_) {
            offer.floor_ssrc = remote_->floor_ssrc;
          } else if (!kind.empty() && kind.find_first_not_of("0123456789") == std::string::npos) {
            offer.floor_ssrc = static_cast<std::uint32_t>(std::stoul(kind));
          } else {
            throw std::runtime_error("refresh-reinvite floor-ssrc: changed, a number, or colliding once answered");
          }
        } else {
          throw std::runtime_error("refresh-reinvite: unknown option " + word);
        }
      }
      // Each request is numbered, so that its answer is told apart from an earlier one's in the status.
      const auto sequence = ++refresh_sequence_;
      status_["last_refresh_offer"] = {
          {"sequence", sequence}, {"floor_ssrc", offer.floor_ssrc}, {"direction", offer.direction}};
      sip_.reinvite(call_reinvite_dialog(), offer, {}, [this, sequence](const SipResponse &response) {
        if (response.status_code < 200) return;
        status_["last_refresh"] = {{"sequence", sequence}, {"status", response.status_code}};
        event("session_refresh_answered", {{"status", response.status_code}, {"sequence", sequence}});
      });
    }
  } else if (cmd == "mcvideo-refuse-control-ssrc") {
    // Test aid: the next MCVideo answer's transmission control SSRC is refused (mcvideo_media).
    mcvideo_refuse_control_ssrc_ = true;
  } else if (cmd == "next-answer-floor-ssrc offered") {
    // Test aid: the next group call answer allocates the offer's floor SSRC (incoming_group).
    answer_offered_floor_ssrc_ = true;
  } else if (cmd.starts_with("app-priority ")) {
    // TS 24.379 clauses 10.1.1.2.1.1 14) f), 10.1.2.2.2.1 3) c) ii) E), 11.1.1.2.1.1, 12.1.1.1 4) e), 12.1A.1.1,
    // 16.2.1.1, 16.3.1.1, 17.2.2.1.1, 17.2.2.2.1 12) c) ii) (client_rules::application_priority): "app-priority <n>"
    // requests the application priority n for the requests that follow (<user-requested-priority>), "app-priority
    // none" none.
    app_priority_ = client_rules::application_priority(cmd.substr(13));
    event("app_priority_set", {{"value", app_priority_ ? Json(*app_priority_) : Json(nullptr)}});
  } else if (cmd == "next-floor-ssrc previous") {
    // Test aid: the next group or chat call offers the floor SSRC of the previous call (invite_group_call).
    reuse_floor_ssrc_ = true;
  } else if (cmd == "hangup") {
    hangup_command();
  } else if (cmd == "affiliate") {
    if (!authorized_) throw std::runtime_error("authorization required");
    // TS 24.379 clause 9.2.1.7.3: not outside the group's permitted or mandatory geographic area.
    if (!affiliation_allowed_here(group())) throw std::runtime_error("outside the group's geographic area");
    desired_affiliation_ = true;
    left_selected_ = false;
    affiliate();
  } else if (cmd == "deaffiliate") {
    check_manual_deaffiliation({group()}); // TS 24.379 clause 9.2.1.2
    deaffiliate_command();
  } else if (cmd.starts_with("mbms ")) {
    mbms_command(cmd);
  } else if (cmd.starts_with("monitor ")) {
    monitor_command(cmd);
  } else if (cmd.starts_with("profile-revoke ") || cmd.starts_with("mcvideo-profile-set ")) {
    profile_command(cmd);
  } else if (cmd.starts_with("group-create ") || cmd.starts_with("group-delete ") || cmd.starts_with("group-member ") ||
             cmd.starts_with("group-subscribe ") || cmd.starts_with("group-resubscribe ") ||
             cmd == "group-unsubscribe" || cmd.starts_with("temporary-create ") ||
             cmd.starts_with("temporary-delete ")) {
    group_management_command(cmd);
  } else if (cmd.starts_with("seal ")) {
    seal_command(cmd);
  } else if (cmd.starts_with("location ")) {
    location_command(cmd);
  } else if (cmd.starts_with("mcvideo-")) {
    mcvideo_command(cmd);
  } else if (cmd.starts_with("options ")) {
    options_command(cmd);
  } else if (cmd == "log-off") {
    log_off_command();
  } else if (cmd == "log-on") {
    log_on_command();
  } else if (cmd == "quit")
    stopping = 1;
  else
    throw std::runtime_error("unknown client command");
}

//------------------------------------------------------------------------------
// Local setting: "priority <0..99>", the floor priority this client asks for (TS 24.380 clause 6.2.4.3.5).
void Client::floor_priority_command(const std::string &cmd) {
  const auto value = cmd.substr(9);
  std::size_t used = 0;
  const auto priority = std::stoul(value, &used);
  if (used != value.size() || priority > 99) throw std::runtime_error("floor priority must be 0..99");
  cfg_["mcptt"]["floor_priority"] = priority;
}

//------------------------------------------------------------------------------
// "answer-mode auto|manual": the commencement mode of incoming calls (TS 24.379 clause 6.2.3.2), an MCPTT service
// setting: once authorised, the new setting is sent to the server with the PUBLISH for the MCPTT service settings only
// (clause 7.2.3, "to ... update ... the MCPTT service settings"; item 4) a) the current answer mode).
void Client::answer_mode_command(const std::string &cmd) {
  if (!dialog_.empty()) throw std::runtime_error("answer mode requires idle state");
  const auto mode = cmd.substr(12);
  if (mode != "auto" && mode != "manual") throw std::runtime_error("answer mode must be auto or manual");
  cfg_["mcptt"]["answer_mode"] = mode;
  event("answer_mode", {{"mode", mode}});
  if (authorized_) settings_publish(mcptt_service, false);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 16.2.1.1, clause 16.3.1.1 and clause 16.2.1.2: the regroup command:
//   regroup create <temporary group> <preconfigured group> <group>[,<group>...]
//   regroup users <temporary group> <preconfigured group> <MCPTT ID>[,<MCPTT ID>...]
//   regroup remove <temporary group>
void Client::regroup_request_command(const std::string &cmd) {
  std::istringstream words(cmd);
  std::string verb, action, tgi, preconfigured, list;
  words >> verb >> action >> tgi >> preconfigured >> list;
  if ((action != "create" && action != "users" && action != "remove") || tgi.empty())
    throw std::runtime_error("usage: regroup create|users <tgi> <preconfigured> <groups|users> | regroup remove <tgi>");
  std::vector<std::string> entries;
  if (action != "remove") {
    if (preconfigured.empty() || list.empty())
      throw std::runtime_error("a regroup needs a preconfigured group and members");
    for (std::size_t start = 0; start <= list.size();) {
      const auto end = std::min(list.find(',', start), list.size());
      if (end > start) entries.push_back(list.substr(start, end - start));
      start = end + 1;
    }
  } else {
    // TS 24.379 clause 16.2.1.2 step 9: only the regroup and the action; the remover need not
    // have been told about the regroup.
    preconfigured = regroups_.contains(tgi) ? regroups_.at(tgi).value("preconfigured", std::string{}) : std::string{};
  }
  if (action == "users")
    regroup_command("create", tgi, preconfigured, {}, entries);
  else
    regroup_command(action, tgi, preconfigured, entries);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.2: "group <group> [from=<group>]" selects a group and affiliates to it, fetching its
// group document first.
void Client::select_group(const std::string &cmd) {
  if (!authorized_ || !dialog_.empty()) throw std::runtime_error("group selection requires authorized idle state");
  auto selected = cmd.substr(6);
  // Test aid: "group <tgi> from=<group>" names the constituent group a call
  // on a regroup is placed from, in place of the one used before it, and
  // "from=" names none, so that step 5a and step 6b can be exercised.
  std::optional<std::string> from;
  if (const auto at = selected.find(" from="); at != std::string::npos) {
    from = selected.substr(at + 6);
    selected = selected.substr(0, at);
  }
  // TS 24.379 clause 16.1: a regroup this client has been told about is used at once, with the
  // configuration of its preconfigured group; it has no document of its own.
  const bool regroup = regroups_.contains(selected);

  // TS 24.379 clause 10.1.1.2.1.1 step 14d (clause 10.1.2.2.1.1 step 13d for a chat group): a call on a group
  // regroup names the constituent group it is placed from, which is the group this client was using before it
  // moved to the regroup.
  if (regroup) {
    const auto groups = regroups_.at(selected).value("groups", std::vector<std::string>{});
    calling_constituent_ = std::find(groups.begin(), groups.end(), group()) != groups.end() ? group() : std::string{};
  } else {
    calling_constituent_.clear();
  }
  if (from) calling_constituent_ = *from;

  // The configured groups (mcptt.allowed_groups) and those of the user profile (TS 24.484 clause 8.3.2).
  const auto allowed = cfg_.at("mcptt").value("allowed_groups", std::vector<std::string>{group()});
  if (!regroup && std::find(allowed.begin(), allowed.end(), selected) == allowed.end() &&
      std::find(profile_groups_.begin(), profile_groups_.end(), selected) == profile_groups_.end())
    throw std::runtime_error("group is not provisioned for selection");
  const auto authorising = regroup ? regroups_.at(selected).value("preconfigured", selected) : selected;
  auto document =
      http_.request("GET",
                    groups_xcap() + "/global/byGroupID/" + xcap_segment(authorising),
                    {}, {{"Authorization", bearer()}});
  if (document.status != 200) throw std::runtime_error("group authorization retrieval failed");
  if (!regroup) note_group_document(selected, document.body);
  cfg_["mcptt"]["group_id"] = selected;
  // A monitored group selected is affiliated as the selected group from now on.
  std::erase(monitored_groups_, selected);
  monitored_state_.erase(selected);
  emergency_ = imminent_ = false;
  alerts_.clear();
  own_alert_initiated_ = false;
  alert_pending_.clear();
  status_["alert_locations"] = Json::object();
  desired_affiliation_ = true;
  left_selected_ = false;
  affiliated_ = false;
  session_uri_.clear();
  status_["session_uri"] = "";
  protection_.clear_group();
  status_["protected_ready"] = false;
  subscribe_keys();
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.3.2: "answer" or "reject" an incoming call in manual commencement mode.
void Client::answer_command(const std::string &cmd) {
  if (!pending_answer_ || dialog_.empty()) throw std::runtime_error("no incoming call awaiting answer");
  auto response = *pending_answer_;
  pending_answer_.reset();
  if (cmd == "reject") {
    // TS 24.379 clause 6.2.3.2.1 1) (private call) and clause 6.2.3.2.2 2) (group call: prearranged, chat, broadcast,
    // ad hoc): a declined invitation is answered 480 (Temporarily Unavailable) with the warning text "110 user
    // declined the call invitation" (clause 4.4).
    response = {};
    response.status_code = 480;
    response.headers = {{"Warning", "399 mcx \"110 user declined the call invitation\""}};
    // TS 24.379 clause 10.1.1.2.2.2: a call offered in the pre-established session is answered by its re-INVITE
    // transaction; declined, the session stays without a call.
    if (auto transaction = std::exchange(pre_session_reinvite_, std::nullopt)) {
      sip_.respond(*transaction, response);
      clear_call_state();
      return;
    }
  } else if (call_type_ == "private" && first_to_answer_ && protected_media() && response.local_media) {
    // TS 24.379 clause 11.1.1.2.1.2 step 5: the invitee encapsulates a PCK to the caller
    // in its SDP answer. The caller initiated the call (TS 33.180 annex E.1.3).
    const auto key = offer_private_key(private_peer_);
    response.local_media->key_mgmt = local_.key_mgmt;
    bind_private_key(key, false);
  }
  if (response.status_code / 100 == 2) callback_call_answered(); // TS 24.379 clause 11.1.5.2.3
  if (auto transaction = std::exchange(pre_session_reinvite_, std::nullopt)) {
    // TS 24.380 clause 9.2.2.3.6: the 200 (OK) to the re-INVITE puts the session in use; the Connect follows.
    sip_.respond(*transaction, response);
    if (pre_session_) pre_session_->control->call_reinvite_answered();
    pre_session_answering_ = true;
    status_["call_state"] = "answering";
    return;
  }
  sip_.answer(dialog_, response);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.1 and clause 10.1.2.2.1.1: "call [broadcast] [emergency [alert]|imminent]", "chat
// [emergency [alert]|imminent]", "rejoin" or "call force": build the MCPTT information and priority headers of a
// prearranged or chat group call, then invite. "emergency alert" also requests the emergency alert (clause 6.2.8.1.1
// 3)).
void Client::group_call_command(const std::string &cmd) {
  const bool chat = cmd.starts_with("chat");
  // Test aid: "call force" sends a normal call even while unaffiliated, to
  // exercise the server's 403 warning 120 path.
  const bool force = cmd == "call force";
  // Ad hoc members are implicitly affiliated, so rejoining one needs no group affiliation.
  // Chat joins and emergency or imminent peril calls may affiliate implicitly
  // (TS 24.379 clause 9.2.2.3.6); the server decides eligibility and rejects others with 120.
  const bool broadcast = cmd.starts_with("call broadcast");
  const bool with_alert = cmd.ends_with(" emergency alert");
  const bool emergency = cmd.ends_with(" emergency") || with_alert, imminent = cmd.ends_with(" imminent");
  // TS 24.379 clause 10.1.1.2.1.1 (6.2.8.1.1, 6.2.8.1.9 with clause 6.2.8.1.8): the priority call rights.
  if (emergency) require_priority_right("emergency-group", group());
  if (imminent) require_priority_right("imminent-group", group());
  const bool may_affiliate_implicitly = chat || emergency || imminent;
  if (!authorized_ ||
      (!affiliated_ && !may_affiliate_implicitly && !force && !(cmd == "rejoin" && last_call_type_ == "adhoc")) ||
      !dialog_.empty())
    throw std::runtime_error("call requires affiliation and idle state");
  // TS 24.379 clause 10.1.1.2.1.1 (prearranged; clause 10.1.1.2.2.1 over a pre-established session) and clause
  // 10.1.2.2.1.1 (chat): on a group whose document says <preconfigured-group-use-only> "true", 1) the user is told
  // that calls are not allowed (last_call_failure) and 2) nothing is sent. An ad hoc rejoin names no group document.
  if (!(cmd == "rejoin" && last_call_type_ == "adhoc") && !calls_allowed_on(group())) {
    call_failure("calls are not allowed on the preconfigured group", {{"group", group()}, {"command", cmd}});
    throw std::runtime_error("calls are not allowed on the preconfigured group " + group());
  }
  McpttInfo info;

  // TS 24.379 clause 10.1.2.2.1.1: initiating and joining a chat group call use the
  // same INVITE with session-type "chat"; the server never invites members.
  info.session_type = chat ? "chat" : "prearranged";
  info.request_uri = group();
  info.client_id = client_id();
  // TS 24.379 clause 10.1.1.2.1.1 14) f) (prearranged), clause 10.1.2.2.1.1 13) f) (chat), clause 10.1.2.2.2.1 3) c)
  // ii) E) (within the pre-established session, clause 10.1.1.2.2.1 for a prearranged call and clause 10.1.1.2.4.2 for
  // its rejoin), clause 17.2.2.2.1 12) c) ii) (an ad hoc rejoin within the session, clause 17.2.5.2.1): the application
  // priority the user requested.
  request_app_priority(info);

  // TS 24.379 clause 10.1.1.2.1.1 step 14d and clause 10.1.2.2.1.1 step 13d: the constituent group this call on a
  // regroup is placed from, in <associated-group-id>; the function of that group passes it on to the controlling
  // function in <mcptt-calling-group-id>.
  if (regroups_.contains(group())) info.associated_group = calling_constituent_;
  info.functional_alias = functional_alias_;
  // TS 24.379 clause 10.1.1.2.1.1 14) g): a call placed for a remotely initiated group call request (clause
  // 10.1.5.2.2).
  if (followup_ && !followup_->reported && followup_->kind == "remote-group" && followup_->target == group())
    info.remotely_initiated_call_request = true;
  // TS 24.379 clause 10.1.2.2.1.1: a chat join may carry emergency or imminent peril.
  // TS 24.379 clause 10.1.1.2.1.1 1): with this user's own emergency alert outstanding (the MCPTT emergency state set),
  // a group call is an emergency group call; an alert the server notifies in this user's name (another client of the
  // user, clause 12.1.3.4) is not this client's (client_rules::own_alert_after_notice).
  if (client_rules::group_call_emergency(emergency, chat, own_alert_initiated_)) {
    info.emergency = true;
    info.alert = false;
    emergency_state_ = true; // TS 24.379 clause 6.2.8.1.1 1): the MCPTT emergency state
  }
  if (imminent && !info.emergency) info.imminent_peril = true;
  // TS 24.379 clause 6.2.8.1.1 3): the emergency alert requested with the call, when authorised (clause 6.2.8.1.6) and
  // with no alert of this user's outstanding ("MEA 1: no-alert"): <alert-ind> true, "MEA 2:
  // emergency-alert-confirm-pending" (alert_pending_ "call") and the location of clause 6.2.9.1 (invite_group_call).
  // An unauthorised alert is left out and the call goes on (step 4: <alert-ind> false).
  if (with_alert) {
    try {
      require_priority_right("alert", group());
      if (own_alert_initiated_ || !alert_pending_.empty())
        throw std::runtime_error("an emergency alert of this user is already outstanding");
      info.alert = true;
    } catch (const std::runtime_error &error) {
      status_["emergency_alert_not_sent"] = error.what();
      event("emergency_alert_not_sent", {{"group", group()}, {"reason", error.what()}});
    }
  }

  // TS 24.379 clause 6.2.8.2: <broadcast-ind> true on an on-demand prearranged call,
  // optionally an emergency or imminent-peril one (local policy).
  if (broadcast) info.broadcast = true;
  auto headers = priority_headers(info);
  // A remotely initiated call's application priority replaces the normal value.
  if (auto priority = std::exchange(next_call_priority_, {});
      !priority.empty() && !info.emergency && !info.imminent_peril) {
    std::erase_if(headers, [](const SipHeader &header) { return header.name == "Resource-Priority"; });
    headers.push_back({"Resource-Priority", priority});
    event("ric_priority_applied", {{"target", group()}, {"resource_priority", priority}});
  }
  // TS 33.180 clauses 7.3.11 and 7.4.2: the call is keyed with the selected group's GMK (its preconfigured group's for
  // a regroup); without one, the answer is refused as before (check_remote).
  if (protected_media()) select_call_key(group());
  invite_group_call(cmd, chat, info, headers);
}

//------------------------------------------------------------------------------
// TS 24.481 clause 7.2.4.2: keep <preconfigured-group-use-only> of a group document read (TS 24.379 clauses
// 10.1.1.2.1.1, 10.1.2.2.1.1).
void Client::note_group_document(const std::string &group, const std::string &document) {
  note_group_areas(group, document); // TS 24.379 clause 9.2.1.7.3 (mcptt/location_rules.cpp)
  try {
    preconfigured_use_only_[group] = group_preconfigured_use_only(document);
  } catch (const std::exception &) {
    preconfigured_use_only_.erase(group);
  }
  // TS 24.481 clause 7.2.4.2: <multi-talker-control>, <mcptt-on-network-audio-cut-in> and their companions.
  try {
    const auto settings = parse_group_floor_settings(document);
    group_floor_settings_[group] = settings;
    status_["group_floor_settings"][group] = {{"multi_talker", settings.multi_talker},
                                              {"max_talkers", settings.max_talkers},
                                              {"audio_mixing_entity", settings.mixing_entity},
                                              {"audio_cut_in", settings.audio_cut_in},
                                              {"multi_talker_allowed", std::ranges::find(settings.multi_talker_allowed,
                                                                                         user()) !=
                                                                           settings.multi_talker_allowed.end()}};
  } catch (const std::exception &) {
    group_floor_settings_.erase(group);
  }
}

//------------------------------------------------------------------------------
// The floor settings of the group of the call (the call's other group, else the selected group): nullptr for a
// private call or a group whose document was not read.
const GroupFloorSettings *Client::call_group_floor_settings() const {
  if (call_type_ == "private" || call_type_ == "ambient") return nullptr;
  const auto found = group_floor_settings_.find(call_group_.empty() ? group() : call_group_);
  return found == group_floor_settings_.end() ? nullptr : &found->second;
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 10.1.1.2.1.1 and 10.1.2.2.1.1: "the MCPTT client shall determine whether the group document
// contains a <list-service> element that contains a <preconfigured-group-use-only> element" set to "true": from the
// document last read, else read now. A regroup (TS 24.379 clause 16.1) has no document of its own; a document this
// user cannot read leaves the decision to the server (warning 167).
bool Client::calls_allowed_on(const std::string &group) {
  if (group.empty() || regroups_.contains(group)) return true;
  if (!preconfigured_use_only_.contains(group)) {
    const auto document = http_.request("GET", groups_xcap() + "/global/byGroupID/" + xcap_segment(group), {},
                                        {{"Authorization", bearer()}});
    if (document.status != 200) return true;
    note_group_document(group, document.body);
  }
  return !preconfigured_use_only_.contains(group) || !preconfigured_use_only_.at(group);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.1 p1 (TS 24.281 clause 11.2.1.1 p1 for MCVideo): "Upon receiving a request from the [...]
// user to send an [...] emergency alert to the indicated [...] group shall determine whether the group document
// contains a <list-service> element that contains a <preconfigured-group-use-only> element. If [it] exists and is set
// to the value "true", then the [...] client: 1) should indicate to the [...] user that alerts are not allowed on the
// indicated group; and 2) shall skip the remainder of this procedure." The indication is the status and event
// alert_not_allowed {group, reason, service}; the request fails and nothing is sent. The group document is the one
// calls_allowed_on() reads; one that cannot be read leaves the decision to the server (403 with warning 168, TS
// 24.379 clause 4.4.2), so that an emergency alert is not lost to a group management server out of reach.
void Client::require_alerts_allowed_on(const std::string &group, const char *service) {
  bool allowed = true;
  try {
    allowed = calls_allowed_on(group);
  } catch (const std::exception &) {
    allowed = true;
  }
  if (allowed) return;
  const Json refusal = {{"group", group}, {"reason", "preconfigured-group-use-only"}, {"service", service}};
  status_["alert_not_allowed"] = refusal;
  event("alert_not_allowed", refusal);
  throw std::runtime_error("alerts are not allowed on the indicated group " + group);
}

//------------------------------------------------------------------------------
// TS 24.379 (e.g. clause 10.1.1.2.1.1 1) "should indicate to the MCPTT user"): a call of this user's that the client
// did not place, with the reason: status and event last_call_failure {reason, ...details, time_ms}.
void Client::call_failure(const std::string &reason, const Json &details) {
  Json failure = details.is_object() ? details : Json::object();
  failure["reason"] = reason;
  failure["time_ms"] = monotonic_ms();
  status_["last_call_failure"] = failure;
  event("last_call_failure", failure);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.1 and clause 10.1.2.2.1.1: set up the floor and media of a group call (an ad hoc
// rejoin by session identity: clause 17.2.5.1.1) and send its INVITE.
void Client::invite_group_call(const std::string &cmd, bool chat, McpttInfo &info,
                               const std::vector<SipHeader> &headers) {
  const unsigned maximum_priority =
      cfg_.at("mcptt").value("maximum_floor_priority", cfg_.at("mcptt").value("floor_priority", 0u));
  if (maximum_priority > 99) throw std::runtime_error("maximum floor priority must be 0..99");
  local_.floor_priority = static_cast<std::uint8_t>(maximum_priority);
  // Test aid ("next-floor-ssrc previous"): the call offers the floor SSRC of this client's previous call, which the
  // server refuses under the CSK (TS 24.380 clause 4.3.3.1, RFC 7714 section 8.4); once.
  const auto previous = local_.floor_ssrc;
  local_.floor_ssrc = std::exchange(reuse_floor_ssrc_, false) && previous ? previous : random_ssrc();
  local_.queueing = cfg_.at("mcptt").value("floor_queue", false);
  if (cmd == "rejoin" && session_uri_.empty()) throw std::runtime_error("no previous session identity");
  emergency_call_granted_ = false;
  const bool adhoc_rejoin = cmd == "rejoin" && last_call_type_ == "adhoc";
  // TS 24.379 clause 17.2.5.2.1: an ad hoc group call is rejoined within the pre-established session when one is
  // usable (as calls are set up over it), after the check of clause 17.2.2.2.1 (first paragraph).
  const bool adhoc_rejoin_over_pre_session = adhoc_rejoin && pre_session_usable();
  // TS 24.379 clause 17.2.5.1.1 (on demand) and clause 17.2.5.2.1 follow clauses 17.2.2.1.1 and 17.2.2.2.1, whose
  // first paragraph (steps 1) and 2)) skips the procedure without <allow-adhoc-group-call-support> "true".
  if (adhoc_rejoin) require_adhoc_service_support(adhoc_rejoin_over_pre_session);
  if (adhoc_rejoin) {
    // TS 24.379 clause 17.2.5.1.1: rejoin the ad hoc session by its session identity.
    info.session_type = "adhoc";
    info.request_uri = last_call_group_;
    // Clause 17.2.2.1.1 p3 10) c) iii) (clause 17.2.2.2.1 the same, for the REFER): "if end-to-end security needs to
    // be established for the MCPTT adhoc group session, the <end-to-end-security> element set to "true"", as for the
    // call's setup (adhoc_call).
    if (protected_media()) info.end_to_end_security = true;
    info.emergency.reset();
    info.alert.reset();
    info.imminent_peril.reset();
  }
  // TS 24.379 clause 10.1.1.2.1.1 step 16 and clause 10.1.2.2.1.1 step 15: "if an implicit floor request is
  // required"; TS 24.380 clause 6.2.1 item 2: never for a rejoin of an ongoing call.
  const auto implicit = cmd == "rejoin" ? ImplicitChoice{} : implicit_choice();
  prepare_implicit_speech(implicit);
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  call_type_ = adhoc_rejoin ? "adhoc" : chat ? "chat" : info.broadcast == true ? "broadcast" : "prearranged";
  call_group_ = adhoc_rejoin ? last_call_group_ : std::string{};
  auto parts = info_parts(info);
  // TS 24.379 clause 6.2.8.1.1 3) b): an emergency alert with the call carries the location of clause 6.2.9.1.
  const bool with_alert = info.alert == true;
  if (with_alert) parts.push_back({mcptt_location_mime, emergency_alert_location_xml()});
  // TS 24.379 clauses 10.1.1.2.2.1 and 10.1.2.2.2.1: with an established pre-established session not in use (and
  // mcptt.calls_over_pre_established, by default true), the call is set up over it with a REFER.
  if (adhoc_rejoin_over_pre_session) {
    // Clause 17.2.5.2.1 follows clause 17.2.2.2.1, whose step 10 applies to "an MCPTT adhoc group call [originated
    // while] the MCPTT emergency state is already set": clause 6.2.8.1.21 (<adhoc-emergency-ind> "true", MEAGC 2 and
    // MEAG 4, the emergency Resource-Priority). The emergency state is the user's (annex G.1); the call's own states
    // were reset when it was left (clause 6.2.8.1.27).
    std::vector<SipHeader> rejoin_headers;
    adhoc_priority_ = "normal";
    if (emergency_state_) {
      info.adhoc_emergency = true;
      McpttInfo level;
      level.emergency = true;
      rejoin_headers = priority_headers(level);
      adhoc_priority_ = "emergency";
      adhoc_states_ = client_rules::adhoc_priority_requested({}, "emergency");
    }
    invite_with_implicit(false, true, [&] { dialog_ = adhoc_pre_session_rejoin(info, rejoin_headers); });
    status_["last_call_failure"] = nullptr;
    status_["call_state"] = "calling";
    return;
  }
  // TS 24.379 clause 10.1.1.2.4.2: "Upon receiving a request from an MCPTT user to rejoin an ongoing MCPTT call within
  // the pre-established session", the REFER whose Refer-To is the MCPTT session identity to rejoin (as calls are set
  // up over a usable session, clause 10.1.1.2.2.1). A chat group call is joined, not rejoined (clause 10.1.2.2.2.1):
  // its "rejoin" stays the on-demand one of clause 10.1.1.2.4.1.
  if (cmd == "rejoin" && !adhoc_rejoin && last_call_type_ != "chat" && pre_session_usable()) {
    invite_with_implicit(false, true, [&] { dialog_ = pre_session_rejoin(info, headers); });
    status_["last_call_failure"] = nullptr;
    status_["call_state"] = "calling";
    return;
  }
  if (cmd != "rejoin" && !adhoc_rejoin && pre_session_usable()) {
    invite_with_implicit(implicit.requested, true, [&] {
      dialog_ = pre_session_refer_call({info.request_uri}, with_talking_location(parts, implicit.requested),
                                       refer_accept_contacts(), headers, local_.implicit_request);
    });
    // TS 24.379 clause 6.2.8.1.16 (clauses 10.1.1.2.2.1, 10.1.2.2.2.1): the REFER of an emergency ("MEGC 2") or
    // imminent peril ("MIGC 2") call; its alert "MEA 2: emergency-alert-confirm-pending" (clause 6.2.8.1.1 3)) until
    // the participating function's re-INVITE for it.
    pre_refer_priority_ = info.emergency == true ? "emergency" : info.imminent_peril == true ? "imminent" : "";
    if (with_alert) {
      alert_pending_ = "call";
      alert_pending_group_ = info.request_uri;
    }
    status_["last_call_failure"] = nullptr;
    status_["call_state"] = "calling";
    return;
  }
  const bool emergency_request = info.emergency == true, imminent_request = info.imminent_peril == true;
  const bool remotely_initiated = info.remotely_initiated_call_request == true;
  invite_with_implicit(implicit.requested, true, [&] {
    dialog_ = sip_.invite(
        cmd == "rejoin" ? session_uri_ : service(), offer_media(), with_talking_location(parts, implicit.requested),
        [this, emergency_request, imminent_request, remotely_initiated,
         group = info.request_uri](const SipResponse &response) {
          // TS 24.379 clauses 6.2.8.1.4 and 6.2.8.1.5: the alert sent with the call is initiated ("MEA 3") on a 2xx,
          // and back to "MEA 1: no-alert" on a refusal.
          // TS 24.379 clause 6.2.8.1.4 1) b): a 2xx with warning 149 (the SIP INFO request of clause 6.2.8.1.13
          // pending) leaves the alert "MEA 2"; the INFO settles it (priority_notice).
          if (emergency_request && response.status_code >= 200 && response.status_code < 300)
            emergency_call_granted_ = true; // clause 6.2.8.1.4 1) c): "MEGC 3: emergency-call-granted"
          if (response.status_code >= 200 && alert_pending_ == "call" &&
              !(response.status_code < 300 && info_pending(response))) {
            alert_pending_.clear();
            if (response.status_code < 300) {
              alerts_.insert(user());
              own_alert_initiated_ = true;
            }
          }
          if (response.status_code >= 200 && response.status_code < 300) {
            remember_session(response.headers);
            // TS 24.379 clause 6.3.3.3 step 1 a) ii): a 2xx with warning "111 group call proceeded without all
            // required group members" (table 4.4.2-2: the required members "did not respond within the acknowledged
            // call time, but the call still went ahead"): shown to the user; the members that have not answered follow
            // in a SIP INFO request when the user profile allows it (priority_notice).
            if (client_rules::has_warning(get_header(response.headers, "Warning"), 111)) {
              status_["acknowledged_call"] = {{"proceeded_without_required", true},
                                              {"non_acknowledged_users", Json::array()}};
              event("call_proceeded_without_required", {{"group", group}});
            }
            // TS 24.379 clause 6.2.8.1.4: a 2xx to the request for an emergency group call ("MEGC 2") sets 1)a) the
            // group's emergency state "MEG 2: in-progress" and 1)d) no imminent peril; to an imminent peril group call
            // without warning 149, 2)b) "MIG 2: in-progress". Whatever the response's mcptt-info says, which follows
            // (priority_response).
            if (emergency_request || (imminent_request && get_header(response.headers, "Warning").find("\"149 ") ==
                                                              std::string_view::npos)) {
              McpttInfo granted;
              if (emergency_request)
                granted.emergency = true;
              else
                granted.imminent_peril = true;
              update_priority(granted, std::nullopt);
              imminent_group_states_[active_group()] =
                  emergency_request ? "MIG 1: no-imminent-peril" : "MIG 2: in-progress";
            }
            priority_response(response);
          } else if (response.status_code >= 300) {
            status_["last_call_failure"] = {{"status", response.status_code},
                                            {"warning", std::string(get_header(response.headers, "Warning"))}};
            failure("call setup: " + std::to_string(response.status_code));
          }
          // TS 24.379 clause 10.1.1.2.1.1 p5: a 403 "120 user is not affiliated to this group" to the INVITE sent with
          // <remotely-initiated-call-request-ind> "true": the affiliation (1)), whose outcome decides whether the
          // session is initiated again (4)) or the rest skipped (2) A), 3) B)); the remotely initiated call's outcome
          // waits for it (remote_call_affiliate).
          if (response.status_code == 403 && remotely_initiated && followup_ && !followup_->reported &&
              followup_->kind == "remote-group" &&
              client_rules::has_warning(get_header(response.headers, "Warning"), 120)) {
            schedule([this, group] { remote_call_affiliate(group); });
            return;
          }
          // TS 24.379 clause 10.1.5.2.2: report the outcome of a remotely initiated group call.
          if (response.status_code >= 200 && followup_ && followup_->kind == "remote-group")
            report_followup(response.status_code < 300);
        },
        headers);
  });
  if (with_alert) {
    alert_pending_ = "call";
    alert_pending_group_ = info.request_uri;
  }
  status_["last_call_failure"] = nullptr;
  status_["acknowledged_call"] = nullptr;
  status_["call_state"] = "calling";
}

//------------------------------------------------------------------------------
// Test aid: join another provisioned chat group while staying affiliated to
// the selected group (TS 24.379 clause 10.1.2.2.1.1), to exercise the server's
// implicit affiliation checks such as the N2 limit (486, warning 102). An
// accepted join is released at once; the outcome is last_call_failure.
// "chat-join <group> emergency|imminent" makes it an emergency or imminent peril request (clause 10.1.2.2.1.1),
// which the N2 limit spares only when authorised (clause 10.1.2.3.1.1 NOTE 5).
void Client::chat_join_command(const std::string &cmd) {
  auto target_group = cmd.substr(10);
  const bool emergency = target_group.ends_with(" emergency"), imminent = target_group.ends_with(" imminent");
  if (emergency || imminent) target_group = target_group.substr(0, target_group.rfind(' '));
  const auto allowed = cfg_.at("mcptt").value("allowed_groups", std::vector<std::string>{group()});
  if (std::find(allowed.begin(), allowed.end(), target_group) == allowed.end())
    throw std::runtime_error("group is not provisioned for selection");
  if (!authorized_ || !dialog_.empty()) throw std::runtime_error("chat join requires authorized idle state");
  McpttInfo info;
  info.session_type = "chat";
  info.request_uri = target_group;
  info.client_id = client_id();
  if (emergency) {
    info.emergency = true;
    info.alert = false;
  }
  if (imminent) info.imminent_peril = true;
  const auto headers = priority_headers(info);
  local_.floor_priority.reset();
  local_.floor_ssrc = random_ssrc();
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  status_["last_call_failure"] = nullptr;
  dialog_ = sip_.invite(
      service(), offer_media(), info_parts(info),
      [this](const SipResponse &response) {
        if (response.status_code >= 300) {
          status_["last_call_failure"] = {{"status", response.status_code},
                                          {"warning", std::string(get_header(response.headers, "Warning"))}};
          failure("chat join: " + std::to_string(response.status_code));
        } else if (response.status_code >= 200 && !dialog_.empty()) {
          status_["last_call_failure"] = {{"status", response.status_code}, {"warning", ""}};
          // Not from within the SIP engine's handling of the 200 (OK): the BYE goes once that has returned.
          schedule([this, id = dialog_] {
            if (dialog_ == id) sip_.bye(id);
          });
        }
      },
      headers);
  status_["call_state"] = "calling";
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.3.5: "ptt <wav>" requests the floor and transmits the file once granted (without floor
// control, TS 24.379 clause 11.1.2: at once); "ptt live" transmits the dispatcher's microphone (media.live).
// "ptt preempt <wav>" / "ptt preempt live": the user "explicitly requests to pre-empt the current RTP media packets'
// sender" (clause 6.2.1 NOTE): the Floor Request asks for the highest floor priority permitted in the call (the
// negotiated "mc_priority", floor_message), a request with pre-emptive floor priority (clause 6.2.4.4.11 item 7.).
void Client::ptt_command(const std::string &cmd) {
  if (!remote_ || status_.value("call_state", "") != "active") throw std::runtime_error("PTT requires active call");
  if (talking_ || requesting_) throw std::runtime_error("PTT already active");
  const bool preempt = cmd.starts_with("ptt preempt ");
  const auto source = cmd.substr(preempt ? 12 : 4);
  if (source == "live") {
    start_live_transmission();
  } else {
    wav_path_ = source;
    transmit_ = read_wav(wav_path_);
  }
  transmit_offset_ = 0;
  if (no_floor()) {
    // TS 24.379 clause 11.1.2: nothing to request; speak at once with the announced SSRC.
    audio_ssrc_ = local_.audio_ssrc;
    talking_ = true;
    next_audio_ = monotonic_ms();
    event("speech_started", {{"floor_control", false}});
    return;
  }
  requesting_ = true;
  if (preempt) next_floor_priority_ = 255; // capped by the negotiated priority (floor_message)
  floor_timers_.set_next_request_preemptive(preempt);
  send_floor(FloorType::Request);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.3.1, clause 11.1.3.1.1.1 and, for an ambient listening call, clause 11.1.6.2.1.3:
// "hangup" releases the floor and the call.
void Client::hangup_command() {
  if (call_type_ == "ambient" && ambient_) {
    // TS 24.379 clause 11.1.6.2.1.3 step 1: release only with the server's annex D.3 indication. A
    // remotely initiated call is invisible to its listened-to user: no-op.
    if (!ambient_->release_allowed) {
      if (ambient_hidden()) return;
      throw std::runtime_error("ambient listening call release not permitted");
    }
    // TS 24.379 clause 11.1.6.2.2.3 step 2 (clause 6.2.5.2): over the session, REFER "BYE".
    if (call_over_pre_session()) {
      talking_ = requesting_ = live_talk_ = false;
      transmit_.clear();
      transmit_offset_ = 0;
      floor_timers_ = participant_timers();
      return pre_session_leave();
    }
    if (!ambient_hidden()) release();
    if (!dialog_.empty()) sip_.bye(dialog_);
    floor_timers_.release_call(); // TS 24.380 clause 6.2.4.7.2 1. and 3. (below)
    return;
  }
  // TS 24.379 clause 10.1.1.2.3.2: a call over the pre-established session is left by REFER "BYE" (clause 6.2.4.2).
  // TS 24.380 clause 6.2.4.7.2: the leaving floor participant stops sending floor control messages and media, and
  // sends no Floor Release (which would end a broadcast group call first, TS 24.379 clause 4.12).
  if (call_over_pre_session()) {
    talking_ = requesting_ = live_talk_ = false;
    transmit_.clear();
    transmit_offset_ = 0;
    floor_timers_ = participant_timers();
    return pre_session_leave();
  }
  release();
  if (!dialog_.empty()) sip_.bye(dialog_);
  // TS 24.380 clause 6.2.4.7.2 ('MCPTT call release - 1', the call is going to be released): "1. shall stop sending
  // floor control messages and stop all running timers" (the T100 of the Floor Release just sent included) and "3.
  // shall enter the 'Releasing' state" until the BYE completes (clause 6.2.4.8.2, clear_call_state).
  floor_timers_.release_call();
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.2: "monitor <group>... | monitor none" sets the groups affiliated besides the selected one;
// the next PUBLISH lists them all (the affiliation status change procedure names every group the client wants).
// Each must be one this client may select. With protected media each monitored group's GMK is subscribed to
// (update_key_subscriptions), as a call on it is keyed with it (TS 33.180 clause 7.4.2).
void Client::monitor_command(const std::string &cmd) {
  if (!authorized_) throw std::runtime_error("authorization required");
  std::istringstream words(cmd.substr(8));
  std::vector<std::string> groups;
  bool none = false;
  const auto allowed = cfg_.at("mcptt").value("allowed_groups", std::vector<std::string>{group()});
  for (std::string candidate; words >> candidate;) {
    if (candidate == "none") {
      none = true;
      continue;
    }
    if (candidate == group() || std::find(groups.begin(), groups.end(), candidate) != groups.end()) continue;
    if (std::find(allowed.begin(), allowed.end(), candidate) == allowed.end() &&
        std::find(profile_groups_.begin(), profile_groups_.end(), candidate) == profile_groups_.end())
      throw std::runtime_error("group is not provisioned for selection: " + candidate);
    groups.push_back(candidate);
  }
  if (none && !groups.empty()) throw std::runtime_error("usage: monitor <group>... | monitor none");
  if (groups.size() > 16) throw std::runtime_error("at most 16 groups are monitored");
  if (selected_priority_ && std::find(groups.begin(), groups.end(), call_group_) == groups.end())
    throw std::runtime_error("the call's group stays monitored until the call ends");
  // TS 24.379 clause 9.2.1.2 (third paragraph): a monitored group left out is a manual de-affiliation, suppressed for a
  // group a rule affiliated while its manual de-affiliation is locked.
  std::vector<std::string> dropped;
  for (const auto &monitored : monitored_groups_)
    if (std::find(groups.begin(), groups.end(), monitored) == groups.end()) dropped.push_back(monitored);
  check_manual_deaffiliation(dropped);
  monitored_groups_ = groups;
  for (auto entry = monitored_state_.begin(); entry != monitored_state_.end();)
    entry = std::find(groups.begin(), groups.end(), entry.key()) == groups.end() ? monitored_state_.erase(entry)
                                                                                 : std::next(entry);
  event("monitored_groups", {{"groups", monitored_groups_}});
  update_key_subscriptions();
  if (desired_affiliation_) affiliate();
}

//------------------------------------------------------------------------------
// Helper: a group monitored besides the selected one, and one the server has affiliated (TS 24.379 clause 9.2.1.3).
bool Client::monitoring(const std::string &candidate) const {
  return !candidate.empty() && candidate != group() &&
         std::find(monitored_groups_.begin(), monitored_groups_.end(), candidate) != monitored_groups_.end();
}

bool Client::monitored_affiliated(const std::string &candidate) const {
  return monitoring(candidate) && affiliation_statuses_.contains(candidate) &&
         client_rules::counts_as_affiliated(affiliation_statuses_.value(candidate, std::string{}));
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.2: "deaffiliate" ends the call and withdraws the affiliation (PUBLISH, Expires 0).
void Client::deaffiliate_command() {
  desired_affiliation_ = false;
  if (!ambient_hidden()) {
    release();
    if (!dialog_.empty()) sip_.bye(dialog_);
  }
  auto [type, body] = publish_body(true, true); // an empty <status>: no group is left
  sip_.publish(service(), type, body,
               {{"P-Preferred-Service", mcptt_icsi},
                {"Event", "presence"},
                {"Expires", "0"},
                {"SIP-If-Match", affiliation_etag_}},
               [this](const SipResponse &response) {
                 if (response.status_code == 200) {
                   affiliated_ = false;
                   affiliation_etag_.clear();
                 }
               });
}

//------------------------------------------------------------------------------
// RFC 3261 section 11: "options <SIP URI>", a reachability probe.
void Client::options_command(const std::string &cmd) {
  // A reachability probe (RFC 3261 section 11) through the SIP core, for example of an
  // MC service server's PSI; the final status is recorded under "options".
  const auto target = cmd.substr(8);
  if (!target.starts_with("sip:") || target.find_first_of(" <>\r\n") != std::string::npos)
    throw std::runtime_error("options needs a SIP URI");
  sip_.request("OPTIONS", target, {}, {}, {}, [this, target](const SipResponse &response) {
    if (response.status_code >= 200) status_["options"][target] = response.status_code;
  });
}

} // namespace mcx
