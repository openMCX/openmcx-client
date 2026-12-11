//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Ad hoc group calls: call setup, participant modification and the ad hoc group emergency alert (MCPTT client side).
//
// Specifications: TS 24.379 V19.7.0 (Rel-19).

#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.1: the MCPTT client originates an ad hoc group call (on-demand session) with a list of
// MCPTT IDs or functional aliases (step 11), participant criteria (step 12) or the group of an ad hoc group emergency
// alert (step 10 NOTE 1), optionally broadcast (step 9), emergency (step 15) or imminent peril (step 16).
// TS 24.379 clause 17.2.2.2.1: with an established pre-established session not in use (and
// mcptt.calls_over_pre_established, by default true), as for the other calls, the call is set up within it by a REFER
// (adhoc_pre_session_refer): the same command, the same choices (steps 7 to 11), but no broadcast ad hoc group call,
// which clause 17.2.2.2.1 does not have (it goes on demand).
void Client::adhoc_call(const std::string &arguments) {
  if (!authorized_ || !dialog_.empty()) throw std::runtime_error("ad hoc call requires authorized idle state");
  // adhoc [broadcast] [emergency|imminent] <MCPTT ID or functional alias>...
  //   or adhoc [emergency|imminent] criteria <criteria>
  bool info_broadcast = false, alert_group = false;
  std::vector<std::string> targets;
  std::istringstream words(arguments);
  std::string priority = "normal", criteria;
  for (std::string target; words >> target;) {
    if (targets.empty() && priority == "normal" && (target == "emergency" || target == "imminent"))
      priority = target;
    else if (targets.empty() && target == "broadcast")
      info_broadcast = true;
    else if (targets.empty() && target == "criteria") {
      std::getline(words >> std::ws, criteria);
      break;
    } else if (targets.empty() && target == "alert-group")
      alert_group = true;
    else
      targets.push_back(target);
  }
  require_profile({"allow-adhoc-group-call"});
  const bool over_pre_session = !info_broadcast && pre_session_usable();
  // TS 24.379 clause 17.2.2.1.1 p1 (on demand) and clause 17.2.2.2.1 p1 (over the session), steps 1) and 2).
  require_adhoc_service_support(over_pre_session);
  if (priority == "emergency") require_profile({"allow-emergency-adhoc-group-call"});
  // TS 24.379 clause 17.2.2.1.1 15): "or is originating an MCPTT adhoc group call and the MCPTT emergency state is
  // already set" the call is an emergency ad hoc group call (clause 6.2.8.1.21), when authorised (clause 6.2.8.1.24);
  // the state stays set until the user cancels it (annex G.1; clause 6.2.8.1.27 clears only the ad hoc call and group
  // states).
  if (priority == "normal" && emergency_state_) try {
      require_profile({"allow-emergency-adhoc-group-call"});
      priority = "emergency";
    } catch (const std::runtime_error &) {
    }
  if (priority == "imminent") require_profile({"allow-imminent-peril-adhoc-group-call"});

  // TS 24.379 clause 17.2.2.1.1 step 10 NOTE 1: a call following an ad hoc emergency alert names the alert's group.
  std::string alert_group_id;
  if (alert_group) {
    alert_group_id = !own_alert_group_.empty()        ? own_alert_group_
                     : received_adhoc_alerts_.empty() ? std::string{}
                                                      : received_adhoc_alerts_.begin().key();
    if (alert_group_id.empty()) throw std::runtime_error("no ad hoc emergency alert group known");
  } else if (targets.empty() && criteria.empty())
    throw std::runtime_error("ad hoc call requires MCPTT IDs or participant criteria");
  McpttInfo info;
  info.session_type = "adhoc";
  info.client_id = client_id();
  info.functional_alias = functional_alias_;
  // TS 24.379 clause 17.2.2.1.1 10) d) ii) and clause 17.2.2.2.1 12) c) ii): the application priority the user
  // requested.
  request_app_priority(info);
  if (info_broadcast) info.broadcast = true;
  adhoc_broadcast_ = info_broadcast;
  if (alert_group) {
    info.request_uri = alert_group_id;
    info.adhoc_emergency_alert_group = true;
  }
  std::vector<SipHeader> headers;
  if (priority != "normal") {
    // TS 24.379 clause 17.2.2.1.1 steps 15 and 16: <adhoc-emergency-ind> or <imminentperil-ind> with
    // Resource-Priority.
    McpttInfo level;
    if (priority == "emergency") {
      info.adhoc_emergency = true;
      level.emergency = true;
      emergency_state_ = true; // TS 24.379 clause 6.2.8.1.21 1)
    } else {
      info.imminent_peril = true;
      level.imminent_peril = true;
    }
    headers = priority_headers(level);
  }
  adhoc_priority_ = priority;
  // TS 24.379 clauses 6.2.8.1.21 3), 4) and 6.2.8.1.25 1) b), c): MEAGC 2 and MEAG 4, or MIAGC 2 and MIAG 4.
  adhoc_states_ = client_rules::adhoc_priority_requested({}, priority);
  adhoc_criteria_ = criteria;
  info.participant_criteria = criteria; // TS 24.379 clause 17.2.2.1.1 step 12
  // TS 24.379 clause 17.2.2.1.1 step 10 c) iii): with protected media, end-to-end security is requested; the 2xx names
  // the preconfigured group whose security related information keys the call (clause 17.4.2.2 11)).
  if (protected_media()) info.end_to_end_security = true;
  adhoc_security_group_.clear();
  auto parts = info_parts(info);
  if (!targets.empty()) parts.push_back({resource_lists_mime, resource_list_xml(targets)});
  // TS 24.379 clause 17.2.2.1.1 step 14: "if an implicit floor request is required".
  const auto implicit = implicit_choice();
  prepare_implicit_speech(implicit);
  local_.floor_priority.reset();
  local_.floor_ssrc = random_ssrc();
  local_.queueing = cfg_.at("mcptt").value("floor_queue", false);
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  call_type_ = "adhoc";
  call_group_.clear();
  status_["last_call_failure"] = nullptr;
  if (over_pre_session) {
    // TS 24.379 clause 17.2.2.2.1 steps 7 d), 8 e) ("may"): the REFER names the targets in its resource list (step 9
    // b): the alert's group), not in <mcptt-request-uri>.
    info.request_uri.clear();
    adhoc_refer::Request request;
    request.target = alert_group        ? adhoc_refer::Target::alert_group
                     : !criteria.empty() ? adhoc_refer::Target::criteria
                                         : adhoc_refer::Target::list;
    request.users = alert_group ? std::vector<std::string>{alert_group_id} : targets;
    request.info_xml = mcptt_info_xml(info);
    invite_with_implicit(implicit.requested, true,
                         [&] { dialog_ = adhoc_pre_session_refer(std::move(request), headers); });
    status_["call_state"] = "calling";
    event("adhoc_call_requested", {{"targets", targets}, {"priority", priority}, {"pre_established", true}});
    return;
  }
  invite_with_implicit(implicit.requested, true, [&] {
    dialog_ = sip_.invite(
        service(), offer_media(), with_talking_location(parts, implicit.requested),
        [this](const SipResponse &response) {
          if (response.status_code >= 200 && response.status_code < 300) {
            adhoc_states_ = client_rules::adhoc_priority_granted(adhoc_states_); // TS 24.379 clause 6.2.8.1.22
            // The server returns the generated ad hoc group identity (TS 24.379 clause 17.2.2.1.1, 2xx step 4).
            std::string preconfigured;
            for (const auto &part : response.parts)
              if (part.content_type == mcptt_mime) {
                const auto answer = parse_mcptt_info(part.body);
                call_group_ = answer.calling_group;
                preconfigured = answer.preconfigured_group_id;
              }
            remember_session(response.headers);
            // 2xx step 3: the security related information of the <preconfigured-group-id>; without it (or its GMK)
            // the protected call cannot be keyed and ends.
            if (protected_media() && !use_adhoc_security(preconfigured)) {
              call_failure(preconfigured.empty() ? "no preconfigured group for the end-to-end security of the ad hoc call"
                                                 : "no GMK of the ad hoc call's preconfigured group " + preconfigured,
                           {{"group", call_group_}, {"command", "adhoc"}});
              stop_protected_call("ad hoc group call without its group key");
            }
          } else if (response.status_code >= 300) {
            status_["last_call_failure"] = {{"status", response.status_code},
                                            {"warning", std::string(get_header(response.headers, "Warning"))}};
            adhoc_priority_ = "normal";
            adhoc_states_ = client_rules::adhoc_priority_refused(adhoc_states_); // TS 24.379 clause 6.2.8.1.23
            failure("ad hoc call setup: " + std::to_string(response.status_code));
          }
        },
        headers);
  });
  status_["call_state"] = "calling";
  event("adhoc_call_requested", {{"targets", targets}, {"priority", priority}});
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.3.1.1: the user releases the ad hoc group call (on-demand session) for all, as against
// leaving it ("hangup"): the BYE of clause 6.2.5.1 carries "a Reason SIP header according to IETF RFC 3326 [...] with
// the protocol set to SIP, the cause value set to 200 and the reason-text set to "User requested release"" (step 1);
// the priority conditions of clause 6.2.8.1.27 follow the call's end (end_call). Command: adhoc-release
// TS 24.379 clause 17.2.3.2.1: over the pre-established session, the REFER "BYE" of clause 6.2.5.2 with that Reason
// header field (adhoc_refer::release_refer_headers); the media plane as for a leave (TS 24.380 clause 6.2.4.7.2: no
// Floor Release), and the call ends on the 2xx (TS 24.380 clause 9.2.2.4.6), with clause 6.2.8.1.27 (end_call).
void Client::adhoc_release() {
  if (call_type_ != "adhoc" || dialog_.empty()) throw std::runtime_error("no ad hoc group call to release");
  if (call_over_pre_session()) {
    if (session_uri_.empty()) throw std::runtime_error("the ad hoc group call has no session identity yet");
    talking_ = requesting_ = live_talk_ = false;
    transmit_.clear();
    transmit_offset_ = 0;
    floor_timers_ = participant_timers();
    pre_session_leave(true);
    event("adhoc_release_requested", {{"group", call_group_}, {"pre_established", true}});
    return;
  }
  const auto dialog = dialog_;
  release();
  sip_.bye(dialog, {}, {{"Reason", "SIP;cause=200;text=\"User requested release\""}});
  event("adhoc_release_requested", {{"group", call_group_}});
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1A.1.1 and clause 12.1A.1.2: the MCPTT client originates or cancels an ad hoc group
// emergency alert (SIP MESSAGE) and tracks the ad hoc emergency alert state (AH-MEA). Command:
//   adhoc-alert <criteria>   or   adhoc-alert cancel [<originator> [<ad hoc group>]]
//   or   adhoc-alert modify <criteria> (adhoc_alert_modify)
// "adhoc-alert cancel <originator>" cancels the ad hoc group emergency alert another user originated (clause 12.1A.1.2
// 4) e)): its ad hoc group is the one named, else the one alert of that user this client was notified of (clause
// 12.1A.1.3 1), received_adhoc_alerts_).
void Client::adhoc_alert(const std::string &arguments) {
  if (!authorized_) throw std::runtime_error("ad hoc alert requires service authorization");
  if (arguments.starts_with("modify ") || arguments == "modify") return adhoc_alert_modify(arguments.substr(6));
  McpttInfo info;
  info.client_id = client_id();
  // TS 24.379 clauses 12.1A.1.1 4) d) and 12.1A.1.2 4) d): the active functional alias the user uses, if any.
  info.functional_alias = functional_alias_;
  const bool cancel = arguments == "cancel" || arguments.starts_with("cancel ");
  bool other_user = false;
  if (cancel) {
    std::istringstream words(arguments.substr(6));
    std::string originator, group, extra;
    words >> originator >> group >> extra;
    if (!extra.empty()) throw std::runtime_error("usage: adhoc-alert cancel [<originator> [<ad hoc group>]]");
    other_user = !originator.empty() && originator != user();
    // TS 24.379 clause 12.1A.1.2 (clause 6.2.8.1.19): a cancellation, of the user's own alert or of another user's, is
    // authorised by <allow-cancel-adhoc-group-emergency-alert>; unauthorised, 1) the user is told (the command fails)
    // and 2) nothing is sent.
    require_profile({"allow-cancel-adhoc-group-emergency-alert"});
    if (other_user) {
      if (group.empty()) {
        for (const auto &[alert_group, alert] : received_adhoc_alerts_.items())
          if (alert.value("initiator", std::string{}) == originator) {
            if (!group.empty()) throw std::runtime_error("several ad hoc alerts of that user: name the ad hoc group");
            group = alert_group;
          }
        if (group.empty()) throw std::runtime_error("no ad hoc alert of that user known: name the ad hoc group");
      }
      info.request_uri = group;           // step 4 a)
      info.originated_by = originator;    // step 4 e)
    } else {
      if (own_alert_group_.empty()) throw std::runtime_error("no ad hoc alert to cancel");
      info.request_uri = own_alert_group_; // step 4 a)
    }
    info.adhoc_alert = false; // step 4 b)
    // TS 24.379 clause 12.1A.1.2 7): "if the generated SIP MESSAGE request does not contain an <originated-by>
    // element", "AH-MEA 4: adhoc-emergency-alert-cancel-pending" until the receipt arrives. The AH-MEA state is that
    // of this user's own alert: another user's alert cancelled leaves it as it is (step 4 f) read with step 7), and
    // the receipt and 4xx rules of the clause apply only to a request without <originated-by>.
    if (!other_user) ah_mea_ = 4;
  } else {
    if (arguments.empty())
      throw std::runtime_error("usage: adhoc-alert <criteria> | adhoc-alert cancel [<originator> [<ad hoc group>]]");
    require_profile({"allow-activate-adhoc-group-emergency-alert"});
    info.adhoc_alert = true;
    info.participant_criteria = arguments;
    request_app_priority(info); // TS 24.379 clause 12.1A.1.1 4) e): the application priority the user requested
    ah_mea_ = 2;
  }
  auto parts = info_parts(info);
  if (!cancel && cfg_.at("mcptt").contains("emergency_location"))
    parts.push_back({mcptt_location_mime, emergency_alert_location_xml()});
  const auto boundary = "mcx-" + random_id();
  const auto [type, body] = message_body(parts, boundary);
  sip_.request(
      "MESSAGE", service(), type, body,
      {{"P-Preferred-Service", mcptt_icsi},
       {"Accept-Contact", "*;+g.3gpp.mcptt;require;explicit"},
       {"Accept-Contact", "*;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcptt\";require;explicit"}},
      [this, cancel, other_user](const SipResponse &response) {
        if (response.status_code < 200) return;
        status_["last_adhoc_alert_result"] = {{"status", response.status_code},
                                              {"warning", std::string(get_header(response.headers, "Warning"))}};
        if (response.status_code >= 300) {
          // TS 24.379 clause 12.1A.1.2: a refused cancellation leaves the alert initiated (only a request without
          // <originated-by>: another user's alert cancelled left this user's state as it was).
          if (!cancel) ah_mea_ = 1;
          if (cancel && !other_user && ah_mea_ == 4) ah_mea_ = 3;
          failure("ad hoc alert: " + std::to_string(response.status_code));
          return;
        }
        // TS 24.379 clause 12.1A.1.2: the 2xx leaves the cancellation pending; the receipt ends it.
        if (cancel) return;
        for (const auto &part : response.parts)
          if (part.content_type == mcptt_mime) own_alert_group_ = parse_mcptt_info(part.body).calling_group;
        if (response.parts.empty() && !response.body.empty())
          own_alert_group_ = parse_mcptt_info(response.body).calling_group;
        ah_mea_ = 3;
        // TS 24.379 annex G.1: "MCPTT adhoc emergency alert initiated" sets the MCPTT emergency state.
        emergency_state_ = true;
      });
  event("adhoc_alert_requested", {{"cancel", cancel},
                                  {"criteria", info.participant_criteria},
                                  {"group", info.request_uri},
                                  {"originated_by", info.originated_by}});
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1A.1.5: a "SIP MESSAGE request to modify participant criteria for ad hoc group emergency alert
// to participating MCPTT function" (out of dialog) for this user's initiated alert: P-Preferred-Service and
// Accept-Contact with the MCPTT ICSI (steps 1, 2), the mcptt-info with a) the ad hoc group, b) the client ID, c) i)
// <adhoc-alert-ind> "true", ii) <req-type> "ad-hoc-emergency-alert-participant-criteria-modification", iii) the
// functional alias in use, v) the new criteria in <call-participants-criterias>; the location when configured (step
// 5); to the participating function's PSI (steps 7, 8). The response arrives as a MESSAGE (clause 12.1A.1.6).
void Client::adhoc_alert_modify(const std::string &arguments) {
  std::string criteria = arguments;
  criteria.erase(0, criteria.find_first_not_of(' '));
  if (criteria.empty()) throw std::runtime_error("usage: adhoc-alert modify <criteria>");
  if (own_alert_group_.empty() || ah_mea_ != 3)
    throw std::runtime_error("no initiated ad hoc group emergency alert to modify");
  McpttInfo info;
  info.request_uri = own_alert_group_;  // step 4 a)
  info.client_id = client_id();         // step 4 b)
  info.adhoc_alert = true;              // step 4 c) i)
  info.service["req-type"] = "ad-hoc-emergency-alert-participant-criteria-modification"; // step 4 c) ii)
  info.functional_alias = functional_alias_; // step 4 c) iii)
  info.participant_criteria = criteria;      // step 4 c) v)
  auto parts = info_parts(info);
  if (cfg_.at("mcptt").contains("emergency_location")) // step 5
    parts.push_back({mcptt_location_mime, emergency_alert_location_xml()});
  const auto [type, body] = message_body(parts, "mcx-" + random_id());
  sip_.request(
      "MESSAGE", service(), type, body,
      {{"P-Preferred-Service", mcptt_icsi},
       {"Accept-Contact", "*;+g.3gpp.mcptt;require;explicit"},
       {"Accept-Contact", "*;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcptt\";require;explicit"}},
      [this, criteria](const SipResponse &response) {
        if (response.status_code < 200) return;
        status_["last_adhoc_alert_modify_result"] = {
            {"criteria", criteria},
            {"status", response.status_code},
            {"warning", std::string(get_header(response.headers, "Warning"))}};
      });
  event("adhoc_alert_modify_requested", {{"group", own_alert_group_}, {"criteria", criteria}});
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.6.1.1: the MCPTT client modifies the participant list or the participant criteria of an
// established ad hoc group call (re-INVITE). Command:
//   adhoc-modify add <MCPTT ID>... [remove <MCPTT ID>...]  or  adhoc-modify criteria <criteria>
void Client::adhoc_modify(const std::string &arguments) {
  if (call_type_ != "adhoc" || dialog_.empty() || !remote_ || status_.value("call_state", "") != "active")
    throw std::runtime_error("ad hoc modification requires an active ad hoc call");
  require_profile({"allow-to-modify-adhoc-group-call-participants-info"});
  if (priority_pending_) throw std::runtime_error("call modification already pending");
  McpttInfo info;
  info.session_type = "adhoc";
  info.client_id = client_id();
  info.calling_group = call_group_;
  std::vector<std::string> entries;
  std::istringstream words(arguments);
  std::string word, method;
  while (words >> word) {
    if (entries.empty() && method.empty() && word == "criteria") {
      std::getline(words >> std::ws, info.participant_criteria);
      break;
    }
    if (word == "add")
      method = "INVITE";
    else if (word == "remove")
      method = "BYE";
    else if (method.empty())
      throw std::runtime_error("usage: adhoc-modify add|remove <MCPTT ID>... or adhoc-modify criteria <criteria>");
    else
      entries.push_back(word + ";method=" + method);
  }
  if (entries.empty() == info.participant_criteria.empty())
    throw std::runtime_error("modify either the participant list or the criteria");
  // Step 1: the mcptt-info as the session is established: a list change of a call by criteria carries its criteria
  // (unchanged, so not a criteria change).
  const bool new_criteria = entries.empty();
  if (!new_criteria) info.participant_criteria = adhoc_criteria_;
  auto parts = info_parts(info);
  if (!entries.empty()) parts.push_back({resource_lists_mime, resource_list_xml(entries)});
  priority_pending_ = true;
  try {
    sip_.reinvite(call_reinvite_dialog(), call_reinvite_offer(), parts,
                  [this, new_criteria, criteria = info.participant_criteria](const SipResponse &response) {
      if (response.status_code < 200) return;
      priority_pending_ = false;
      if (new_criteria && response.status_code < 300) adhoc_criteria_ = criteria;
      status_["last_modify_result"] = {{"status", response.status_code},
                                       {"warning", std::string(get_header(response.headers, "Warning"))}};
      if (response.status_code >= 300) failure("ad hoc modification: " + std::to_string(response.status_code));
    });
  } catch (...) {
    priority_pending_ = false;
    throw;
  }
  event("adhoc_modify_requested", {{"entries", entries}, {"criteria", info.participant_criteria}});
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.1 p1 (on demand; clause 17.2.5.1.1, the rejoin, follows it) and clause 17.2.2.2.1 p1
// (over the pre-established session; clause 17.2.5.2.1 follows it): without
// <allow-adhoc-group-call-support> "true" in the MCPTT service configuration (client_rules::adhoc_service_allows), 1)
// the user is told that ad hoc group calls are not allowed (last_call_failure) and 2) the procedure is skipped.
void Client::require_adhoc_service_support(bool pre_established) {
  const auto found = service_adhoc_.find("mcptt");
  const auto supported = found == service_adhoc_.end() ? std::nullopt : std::optional<bool>(found->second.supported);
  if (client_rules::adhoc_service_allows(supported, cfg_.at("mcptt").value("adhoc_support", std::string("service-config"))))
    return;
  call_failure("ad hoc group calls are not allowed (service configuration)",
               {{"command", "adhoc"}, {"pre_established", pre_established}});
  event("adhoc_not_allowed", {{"pre_established", pre_established}});
  throw std::runtime_error("ad hoc group calls are not allowed (service configuration)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1: the SIP REFER request outside a dialog to the URI identifying the pre-established
// session (step 1) that sets up the ad hoc group call (adhoc_refer::setup_refer: steps 2 to 4, 6 to 9, 12, 15 to 17):
// the Resource-Priority of an emergency or imminent peril call (`headers`, clauses 6.2.8.1.21 5) and 6.2.8.1.25 1) d)),
// step 13 the location-info with an implicit floor request (with_talking_location), step 14 the SDP offer when an
// implicit floor request is asked for (the session's media, its ICE attributes and RTCP port; the client does not
// modify the session's parameters). To the URI of the session's INVITE (TS 37.579-1 table 5.5.2.12-1). The
// signalling protection of the bodies of the REFER is that of every request (protect_outgoing).
// The final response: 2xx: 1) the media plane (TS 24.380 clause 9.2.2.3.5: 'U: Pre-established session in use', the
// Connect follows), 2) the security related information of a received <preconfigured-group-id>, 3) the ad hoc group
// identity of <mcptt-calling-group-id>; 4xx to 6xx: 1) the user is told (last_call_failure), 2) clause 6.2.8.1.23.
std::string Client::adhoc_pre_session_refer(adhoc_refer::Request request, const std::vector<SipHeader> &headers) {
  auto &session = *pre_session_;
  const auto ids = sip_.dialog_identifiers(session.dialog);
  if (!ids) throw std::runtime_error("the pre-established session's dialog is gone");
  // As for the other calls over the session (pre_session_refer_call): the call's media are the session's; its remote
  // media come with the Connect.
  pre_session_implicit_ = local_.implicit_request;
  local_.floor_ssrc = session.local.floor_ssrc;
  if (local_.implicit_request) {
    auto offer = local_;
    offer.ice = session.local.ice;
    offer.rtcp_port = session.local.rtcp_port;
    request.sdp = make_sdp(offer, 1);
  }
  request.others = with_talking_location(std::move(request.others), local_.implicit_request);
  const auto content_id = random_id().substr(0, 16) + "@mcx";
  auto refer = adhoc_refer::setup_refer(request, *ids, content_id, sip_.contact_target());
  refer.headers.push_back(
      {"To", "<" + cfg_.at("mcptt").value("pre_established_uri", service() + ";mcptt-pre-established") + ">"});
  for (const auto &header : headers)
    if (header.name == "Resource-Priority") refer.headers.push_back(header);
  const auto call = "pre-call-" + random_id();
  adhoc_setup_.emplace();
  sip_.refer(session.uri, refer.parts, refer.headers, [this, call](const SipResponse &response) {
    if (dialog_ != call || !pre_session_) return;
    if (response.status_code / 100 == 2) {
      std::string received;
      for (const auto &part : response.parts)
        if (part.content_type == mcptt_mime) {
          const auto answer = parse_mcptt_info(part.body);
          if (!answer.calling_group.empty()) call_group_ = answer.calling_group; // 2xx step 3
          if (!answer.preconfigured_group_id.empty()) received = answer.preconfigured_group_id;
        }
      // 2xx step 2 (TS 24.379 clause 17.2.2.2.1 2)): the security related information of the received
      // <preconfigured-group-id>'s group configuration (client_rules::adhoc_key_group); a group whose GMK is not held,
      // or none, keys nothing (the Connect then leaves the call, adhoc_pre_session_security).
      adhoc_pre_session_key(received);
      status_["call_group"] = call_group_;
      pre_session_->control->call_refer_accepted(); // 2xx step 1 (TS 24.380 clause 9.2.2.3.5)
      event("pre_session_refer_accepted", {{"status", response.status_code}, {"group", call_group_}});
      // The Connect came before this 2xx (TS 24.379 clause 17.3.2.2.1, 2xx steps 1 to 3): its security check now.
      if (adhoc_setup_ && client_rules::adhoc_setup_answered(*adhoc_setup_)) adhoc_pre_session_security();
    } else if (response.status_code >= 300) {
      status_["last_call_failure"] = {{"status", response.status_code},
                                      {"warning", std::string(get_header(response.headers, "Warning"))}};
      adhoc_states_ = client_rules::adhoc_priority_refused(adhoc_states_); // 4xx-6xx step 2: clause 6.2.8.1.23
      failure("ad hoc call setup over the pre-established session: " + std::to_string(response.status_code));
      clear_call_state();
    }
    pre_session_status();
  });
  event("pre_session_refer_sent", {{"call", call}, {"targets", request.users}, {"adhoc", true}});
  return call;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1, 2xx step 2) (clause 17.2.5.2.1 follows it): the ad hoc group call over the
// pre-established session uses the security related information of the group configuration of the <preconfigured-
// group-id> the REFER's 2xx named (`received`; empty: none, the group that keyed the call so far is kept,
// client_rules::adhoc_key_group). With protected media, no such group, or one whose GMK is not held, keys nothing:
// adhoc_security_group_ empty (the security check on the later of the Connect and the 2xx then leaves the call).
void Client::adhoc_pre_session_key(const std::string &received) {
  if (!protected_media()) return;
  const auto group = client_rules::adhoc_key_group(received, adhoc_security_group_);
  if (group.empty() || !use_adhoc_security(group)) adhoc_security_group_.clear();
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.5.2.1: the user rejoins the ongoing ad hoc group call within the pre-established session: the
// REFER of clause 17.2.2.2.1 whose Refer-To is 1) the MCPTT session identity to rejoin with 2) the Content-Type and the
// hname "body" holding the MCPTT-Info (<session-type> "adhoc") in its headers portion (adhoc_refer::rejoin_refer;
// clause 6.6.2.1: the XML in the URI encrypted by the client under the CSK, as for the entry of the group call
// REFERs). No implicit floor request (TS 24.380 clause 6.2.1 item 2), so no SDP offer (step 14).
std::string Client::adhoc_pre_session_rejoin(const McpttInfo &info, const std::vector<SipHeader> &headers) {
  auto &session = *pre_session_;
  const auto ids = sip_.dialog_identifiers(session.dialog);
  if (!ids) throw std::runtime_error("the pre-established session's dialog is gone");
  pre_session_implicit_ = false;
  local_.floor_ssrc = session.local.floor_ssrc;
  const auto body = mcptt_info_xml(info);
  const auto in_uri = xml_protection() ? xmlsec::encrypt(body, xml_key(), mcptt_xml_profile()) : body;
  std::string priority; // clause 6.2.8.1.21 5) (a rejoin in the MCPTT emergency state)
  for (const auto &header : headers)
    if (header.name == "Resource-Priority") priority = header.value;
  auto refer = adhoc_refer::rejoin_refer(session_uri_, in_uri, body, *ids, sip_.contact_target(), priority);
  refer.headers.push_back(
      {"To", "<" + cfg_.at("mcptt").value("pre_established_uri", service() + ";mcptt-pre-established") + ">"});
  const auto call = "pre-call-" + random_id();
  adhoc_setup_.emplace();
  sip_.refer(session.uri, refer.parts, refer.headers, [this, call](const SipResponse &response) {
    if (dialog_ != call || !pre_session_) return;
    if (response.status_code / 100 == 2) {
      // Clause 17.2.5.2.1 follows clause 17.2.2.2.1: a <preconfigured-group-id> of the 2xx keys the call (2xx step 2);
      // without one, the group that keyed the call before it was left.
      std::string received;
      for (const auto &part : response.parts)
        if (part.content_type == mcptt_mime)
          if (const auto answer = parse_mcptt_info(part.body); !answer.preconfigured_group_id.empty())
            received = answer.preconfigured_group_id;
      adhoc_pre_session_key(received);
      pre_session_->control->call_refer_accepted();
      event("pre_session_refer_accepted", {{"status", response.status_code}, {"rejoin", true}});
      if (adhoc_setup_ && client_rules::adhoc_setup_answered(*adhoc_setup_)) adhoc_pre_session_security();
    } else if (response.status_code >= 300) {
      status_["last_call_failure"] = {{"status", response.status_code},
                                      {"warning", std::string(get_header(response.headers, "Warning"))}};
      adhoc_states_ = client_rules::adhoc_priority_refused(adhoc_states_); // clause 17.2.2.2.1 4xx-6xx step 2
      failure("ad hoc call rejoin over the pre-established session: " + std::to_string(response.status_code));
      clear_call_state();
    }
    pre_session_status();
  });
  event("pre_session_refer_sent", {{"call", call}, {"session_identity", session_uri_}, {"adhoc", true}, {"rejoin", true}});
  return call;
}

} // namespace mcx
