//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// MCVideo sessions: regroups, ad hoc, ambient viewing and group calls, invitations, conference event package,
// transmission control and video media (TS 24.281 clauses 9.2, 15.2, 21, 22; TS 24.581 clause 6.2). Member functions
// of Client (declared in client.hpp).
//
// Specifications: TS 24.281 V19.6.0 (Rel-19), TS 24.581 V19.2.0 (Rel-19), TS 26.281 V19.0.0 (Rel-19),
// TS 23.281 V19.10.0 (Rel-19), TS 24.379 V19.7.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19), RFC 3264, RFC 4575, RFC 6184.

#include "client.hpp"

#include <cstring>

namespace mcx {

//------------------------------------------------------------------------------
// TS 24.281 clauses 21.2.1.1, 21.3.1.1 and 21.2.1.2: request or remove a group or user regroup using a preconfigured
// group: a SIP MESSAGE to the MCVideo server with the mcvideo-info and mcvideo-regroup bodies (<mcvideoregroup>); the
// response is kept in mcvideo_regroup_result.
void Client::mcvideo_regroup_command(const std::string &action, const std::string &tgi,
                                     const std::string &preconfigured, const std::vector<std::string> &groups,
                                     const std::vector<std::string> &users) {
  if (!mcvideo_authorized_) throw std::runtime_error("MCVideo regroup requires authorisation");
  if (tgi.empty()) throw std::runtime_error("a regroup needs its temporary group identity");
  Regroup regroup;
  regroup.action = action;
  regroup.regroup_uri = tgi;
  // TS 24.281 clause 21.2.1.2 step 9: a removal names only the regroup; its preconfigured group if known.
  regroup.preconfigured_group = action == "remove" && mcvideo_regroups_.contains(tgi)
                                    ? mcvideo_regroups_.at(tgi).value("preconfigured", std::string{})
                                    : preconfigured;
  regroup.groups = groups;
  regroup.users = users;
  McpttInfo info;
  info.client_id = client_id();
  const std::vector<BodyPart> parts{{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)},
                                    {regroup_mime_of(mcvideo_service), regroup_xml(regroup, mcvideo_service)}};
  const auto boundary = "mcx-" + random_id();
  mcvideo_regroup_result_ = {{"action", action}, {"regroup", tgi}, {"status", 0}, {"warning", ""}};
  status_["mcvideo_regroup_result"] = mcvideo_regroup_result_;
  sip_.request("MESSAGE", mcvideo_service_uri(), "multipart/mixed; boundary=" + boundary,
               multipart_body(parts, boundary), mcvideo_call_headers(),
               [this, action, tgi](const SipResponse &response) {
                 if (response.status_code < 200) return;
                 mcvideo_regroup_result_ = {{"action", action},
                                            {"regroup", tgi},
                                            {"status", response.status_code},
                                            {"warning", std::string(get_header(response.headers, "Warning"))}};
                 status_["mcvideo_regroup_result"] = mcvideo_regroup_result_;
                 event("mcvideo_regroup_result", mcvideo_regroup_result_);
               });
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 21.2.1.3 and 21.2.1.4: a notification of the creation or removal of a regroup using a
// preconfigured group: store or forget the regroup.
void Client::mcvideo_regroup_notified(const Regroup &regroup) {
  if (regroup.action == "create") {
    const auto seen = mcvideo_regroups_.contains(regroup.regroup_uri)
                          ? mcvideo_regroups_.at(regroup.regroup_uri).value("notifications", 0u)
                          : 0u;
    mcvideo_regroups_[regroup.regroup_uri] = {{"preconfigured", regroup.preconfigured_group},
                                              {"groups", regroup.groups},
                                              {"users", regroup.users},
                                              {"notifications", seen + 1}};
  } else {
    mcvideo_regroups_.erase(regroup.regroup_uri);
    // TS 24.281 clause 21.2.1.4 step 3: the client is de-affiliated from the removed regroup, so later
    // affiliation requests no longer name it.
    mcvideo_extra_groups_.erase(regroup.regroup_uri);
  }
  status_["mcvideo_regroups"] = mcvideo_regroups_;
  event("mcvideo_regroup_notification", {{"regroup", regroup.regroup_uri}, {"action", regroup.action}});
  // TS 33.180 clause 5.7: the GMK of a new regroup or temporary group, before a call on it.
  schedule([this] { mcvideo_update_key_subscriptions(); });
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.1.1: an ad hoc group call. The MCVideo users to call go in a resource-lists body (step 11),
// or the criteria in <call-participants-criteria> (step 12); the server returns the ad hoc group's identity in
// <mcvideo-calling-group-id> (2xx step 4). With priority "emergency" or "imminent": an MCVideo emergency (TS 24.281
// clause 6.2.8.1.19) or imminent peril (clause 6.2.8.1.23) ad hoc group call, authorised by clause 6.2.8.1.22.
void Client::mcvideo_adhoc_call(const std::vector<std::string> &targets, const std::string &criteria,
                                const std::string &priority, const std::string &rejoin_uri) {
  if (!mcvideo_authorized_) throw std::runtime_error("MCVideo call requires authorisation");
  if (mcvideo_call_) throw std::runtime_error("an MCVideo call is in progress");
  // A re-join (TS 24.281 clause 22.2.5.1.1) names the session, not its participants: steps 11) and 12) apply only to
  // a user's list or criteria.
  if (targets.empty() && criteria.empty() && rejoin_uri.empty())
    throw std::runtime_error("an ad hoc call needs MCVideo IDs or criteria");
  if (!priority.empty() && priority != "emergency" && priority != "imminent")
    throw std::runtime_error("an ad hoc call's priority is emergency or imminent");
  // TS 24.281 clause 6.2.8.1.22: <allow-emergency-adhoc-group-call> / <allow-imminent-peril-adhoc-group-call>.
  if (priority == "emergency")
    require_mcvideo_profile("allow-emergency-adhoc-group-call", "emergency ad hoc group call");
  if (priority == "imminent")
    require_mcvideo_profile("allow-imminent-peril-adhoc-group-call", "imminent peril ad hoc group call");
  // TS 24.281 clause 22.2.2.1.1: without <allow-adhoc-group-call-support> "true" in the <adhoc-group-call> of the
  // service configuration (absent: not supported, TS 24.484 clause 9.4.2.6), indicate that ad hoc group calls are not
  // allowed (step 1) and skip the procedure (step 2).
  const auto adhoc = service_adhoc_.find("mcvideo");
  if (adhoc == service_adhoc_.end() || !adhoc->second.supported) {
    event("mcvideo_adhoc_not_allowed");
    status_["mcvideo_adhoc_result"] = {{"status", 0}, {"reason", "ad hoc group calls not allowed"}};
    throw std::runtime_error("ad hoc group calls are not allowed (service configuration)");
  }
  mcvideo_call_ = new_mcvideo_call();
  const McvideoCallSetup setup{mcvideo_call_};
  auto &call = *mcvideo_call_;
  call.type = "adhoc";
  call.state = "calling";
  McpttInfo info;
  info.session_type = "adhoc";          // step 10a
  info.client_id = client_id();         // step 10c
  // Step 10b): the identity of the ad hoc group, when the client has one: on a re-join, the group of the session.
  if (!rejoin_uri.empty() && !mcvideo_rejoin_group_.empty()) {
    info.request_uri = mcvideo_rejoin_group_;
    call.group = mcvideo_rejoin_group_;
  }
  info.participant_criteria = criteria; // step 12
  call.adhoc_criteria = criteria;
  info.functional_alias = mcvideo_presented_alias();
  // Step 10 d) iii): with protected media, end-to-end security is requested ("if end-to-end security needs to be
  // established for the MCVideo adhoc group session, the <end-to-end-security> element set to "true""), the offer
  // RTP/SAVP (TS 33.180 clause 7.3); the 2xx names the preconfigured group whose GMK keys the video (clause 22.4.2.2,
  // 2xx step 3 in mcvideo_invite_answered). A re-join (clause 22.2.5.1.1) offers the same.
  if (protected_media()) {
    info.end_to_end_security = true;
    call.local.protected_media = true;
  }
  auto headers = mcvideo_call_headers();
  if (!priority.empty()) {
    // TS 24.281 clause 6.2.8.1.19 steps 2 and 5 (emergency: <adhoc-emergency-ind> "true") and clause 6.2.8.1.23 1) a)
    // and d) (imminent peril: <imminentperil-ind> "true"), with the Resource-Priority of clause 6.2.8.1.15.
    McpttInfo level;
    if (priority == "emergency") {
      info.adhoc_emergency = true;
      level.emergency = true;
    } else {
      info.imminent_peril = true;
      level.imminent_peril = true;
    }
    for (const auto &header : mcvideo_priority_headers(level)) headers.push_back(header);
    // Clause 6.2.8.1.19 steps 3 and 4 / 6.2.8.1.23 1) b) and c): "MVEAGC 2: emergency-call-requested" (or
    // "MVIAGC 2: imminent-peril-call-requested"), the ad hoc group "confirm-pending"; the call's priority is set by
    // the 2xx (clause 6.2.8.1.20) and dropped with a failure (clause 6.2.8.1.21, mcvideo_invite_answered).
    call.priority_requested = priority;
    status_["mcvideo_adhoc_priority_state"] = priority == "emergency" ? "MVEAGC 2: emergency-call-requested"
                                                                      : "MVIAGC 2: imminent-peril-call-requested";
    // The ad hoc group's states (annex G.14, G.17; under the empty identity until the 2xx names the group, a re-join
    // names it now): clause 6.2.8.1.19 1) the MCVideo emergency state set if clear, 3) "MVEAGC 2", 4) "MVEAG 4:
    // confirm-pending"; clause 6.2.8.1.23 1) (from "MVIAGC 1" and "MVEAG 1") b) "MVIAGC 2", c) "MVIAG 4:
    // confirm-pending".
    auto &states = mcvideo_adhoc_states(call.group);
    if (priority == "emergency") {
      mcvideo_set_emergency_state(true, "emergency ad hoc group call");
      states["emergency_call"] = "MVEAGC 2: emergency-call-requested";
      states["emergency"] = "MVEAG 4: confirm-pending";
    } else if (states["imminent_call"] == "MVIAGC 1: imminent-peril-gc-capable" &&
               states["emergency"] == "MVEAG 1: no-emergency") {
      states["imminent_call"] = "MVIAGC 2: imminent-peril-call-requested";
      states["imminent"] = "MVIAG 4: confirm-pending";
    }
  }
  // TS 24.281 clauses 22.2.2.2.1 and 22.2.5.2.1: within an established pre-established session, by REFER.
  if (mcvideo_pre_usable()) return mcvideo_pre_adhoc_refer(targets, criteria, info, headers, rejoin_uri);
  std::vector<BodyPart> parts{{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)}};
  if (!targets.empty()) parts.push_back({resource_lists_mime, resource_list_xml(targets)}); // step 11
  // Step 1): the participating function's PSI; TS 24.281 clause 22.2.5.1.1: on a re-join, the MCVideo session
  // identity to re-join.
  call.dialog = sip_.invite(
      rejoin_uri.empty() ? mcvideo_service_uri() : rejoin_uri, mcvideo_initial_offer(call), parts,
      [this, generation = call.generation](const SipResponse &response) {
        mcvideo_invite_answered(generation, response);
      },
      headers);
  event("mcvideo_adhoc_call_requested",
        {{"targets", targets}, {"criteria", criteria}, {"priority", priority}, {"rejoin", rejoin_uri}});
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.1: an ambient viewing call, remotely initiated (this user views the target) or locally
// initiated (the target views this user). Automatic commencement; the viewed-to client transmits
// (TS 24.281 clause 6.4): the originator of a local-init call asks in its offer, the terminating client of a remote-init call in its
// answer.
void Client::mcvideo_ambient_call(const std::string &target, const std::string &type) {
  if (!mcvideo_authorized_) throw std::runtime_error("MCVideo call requires authorisation");
  if (mcvideo_call_) throw std::runtime_error("an MCVideo call is in progress");
  if (target.empty() || target == mcvideo_user())
    throw std::runtime_error("ambient viewing requires another MCVideo ID");
  // TS 24.281 clause 15.2.1.1 p1 (remote-init) and p2 (local-init): the <allow-request-remote-initiated-ambient-viewing>
  // or <allow-request-locally-initiated-ambient-viewing> element of the <ruleset> absent or "false": "the MCVideo
  // client shall inform the MCVideo user and shall exit this procedure" (nothing sent).
  if (type == "local-init")
    require_mcvideo_profile("allow-request-locally-initiated-ambient-viewing", "locally initiated ambient viewing call");
  else
    require_mcvideo_profile("allow-request-remote-initiated-ambient-viewing", "remotely initiated ambient viewing call");
  // TS 24.281 clause 15.2.2.1: within an established pre-established session, the call is set up by REFER.
  if (mcvideo_pre_usable()) return mcvideo_pre_ambient_call(target, type);
  auto headers = mcvideo_call_headers();
  headers.push_back({"Priv-Answer-Mode", "Auto"}); // step 14
  mcvideo_call_ = new_mcvideo_call();
  const McvideoCallSetup setup{mcvideo_call_};
  auto &call = *mcvideo_call_;
  call.type = "private";
  call.peer = target;
  call.state = "calling";
  call.ambient_type = type;
  // TS 24.281 clause 15.2.1.1, step 4 of the 200 (OK) handling, known already: the originator's role.
  call.ambient_role = type == "local-init" ? "viewed-to" : "viewing";
  call.may_release = false; // until the 200 (OK) carries the release capability (TS 24.281 clause 15.2.1.3)
  // Steps 12 and 13 with TS 24.281 clause 6.4: the offer carries mc_implicit_request in both cases: an implicit
  // request of this client (local-init), or a request to grant the terminating client (remote-init).
  call.local.implicit_request = true;
  // The viewing user only receives video, the viewed-to user only sends it: TS 24.281 clause 6.2.1 step 3c sets the
  // direction on the video media ("a=recvonly" remote-init, "a=sendonly" local-init); the audio follows it.
  call.local.direction = type == "local-init" ? "sendonly" : "recvonly";
  if (call.local.video) call.local.video->direction = call.local.direction;
  McpttInfo info;
  info.session_type = "ambient-viewing"; // step 7
  info.ambient_listening_type = type;    // step 8: <ambient-viewing-type>
  info.client_id = client_id();
  const auto pck = mcvideo_offer_pck(target); // step 10
  call.dialog = sip_.invite(
      mcvideo_service_uri(), mcvideo_initial_offer(call),
      {{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)},
       {resource_lists_mime, private_call_resource_list(target)}}, // step 9
      [this, generation = call.generation](const SipResponse &response) {
        mcvideo_invite_answered(generation, response);
      },
      headers);
  if (pck) mcvideo_bind_pck(*pck, true);
  event("mcvideo_ambient_call_requested", {{"target", target}, {"type", type}});
}

//------------------------------------------------------------------------------
// TS 24.281 annex D.3: the g.3gpp.mcvideo.ambient-viewing-call-release feature-capability indicator in a Feature-Caps
// header field (TS 24.281 clause 15.2.1.3 step 1).
bool Client::ambient_release_capability(const std::vector<SipHeader> &headers) {
  return get_header(headers, "Feature-Caps").find("g.3gpp.mcvideo.ambient-viewing-call-release") !=
         std::string_view::npos;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.1 p6 3) ("if this is a locally initiated ambient viewing call, shall not provide any
// indication to the user that the call has been successfully established"), clause 15.2.1.2 8) (Alert-Info
// "<file:///dev/null>": "shall not give any indication of the progress of the call to the MCVideo user"), clauses
// 15.2.1.3 p3 2) and 15.2.1.4 p2 2) (the "viewed-to MCVideo user" is given "no indication that an ambient viewing
// call has been terminated"): the viewed-to user's ambient viewing call is not shown, as the MCPTT client hides the
// listened-to user's ambient listening call (TS 24.379 clause 11.1.6.2.0, Client::ambient_hidden).
bool Client::mcvideo_ambient_hidden() const {
  return mcvideo_call_ && !mcvideo_call_->ambient_type.empty() &&
         (mcvideo_call_->ambient_role == "viewed-to" || mcvideo_call_->null_alert);
}

//------------------------------------------------------------------------------
// Helper: a user indication of the MCVideo call ("mcvideo_<kind>"); that of a hidden ambient viewing call is no user
// indication and is reported as "mcvideo_ambient_<kind>" (as floor_event does for MCPTT).
void Client::mcvideo_call_event(std::string_view kind, const Json &detail) {
  if (!mcvideo_ambient_hidden()) return event(kind, detail);
  constexpr std::string_view prefix = "mcvideo_";
  if (kind.starts_with(prefix)) kind.remove_prefix(prefix.size());
  event("mcvideo_ambient_" + std::string(kind), detail);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.1.2.1.1: an on-demand prearranged group call to the configured group; with implicit, the
// INVITE also requests the permission to transmit (TS 24.281 clause 6.4, mc_implicit_request of
// TS 24.581 clause 14.2.5). TS 24.281 clause 9.2.2.2.1.1: with a chat group, the client joins the group's chat session instead.
void Client::mcvideo_group_call(bool implicit, const std::string &chat_group, const std::string &priority,
                                const std::string &target_group, bool alert) {
  if (!mcvideo_authorized_ || !mcvideo_affiliated_)
    throw std::runtime_error("MCVideo call requires authorisation and affiliation");
  if (mcvideo_call_) throw std::runtime_error("an MCVideo call is in progress");
  // TS 24.281 clause 6.2.8.1.8: an emergency or imminent peril group call needs its <ruleset> element.
  if (priority == "emergency") require_mcvideo_profile("allow-emergency-group-call", "emergency group call");
  if (priority == "imminent") require_mcvideo_profile("allow-imminent-peril-call", "imminent peril group call");
  // Clause 6.2.8.1.8 1) a) b): the <MCVideoGroupInitiation> entry of the profile and the targeted group.
  {
    const auto targeted = !chat_group.empty() ? chat_group : !target_group.empty() ? target_group : mcvideo_group();
    if (priority == "emergency") require_mcvideo_target("emergency_group_initiation", targeted, "emergency group call");
    if (priority == "imminent") require_mcvideo_target("imminent_group_initiation", targeted, "imminent peril group call");
  }
  // TS 24.281 clause 9.2.1.2.1.1: the group document of the called group (served to members only): a group with
  // <preconfigured-group-use-only> "true" is not called (steps 1 and 2: tell the user, skip the procedure), and a
  // temporary group's <on-network-temporary> names its constituent groups for <associated-group-id> (step 14 d) i)).
  const auto called = !chat_group.empty() ? chat_group : !target_group.empty() ? target_group : mcvideo_group();
  std::vector<std::string> constituents;
  {
    const auto document = http_.request("GET", groups_xcap() + "/global/byGroupID/" + xcap_segment(called), {},
                                        {{"Authorization", bearer()}});
    if (document.status == 200) {
      if (group_preconfigured_use_only(document.body)) {
        event("mcvideo_call_not_allowed", {{"group", called}, {"reason", "preconfigured-group-use-only"}});
        status_["mcvideo_call_not_allowed"] = called;
        throw std::runtime_error("calls are not allowed on the indicated group");
      }
      const auto &body = document.body;
      for (std::size_t at = body.find("constituent-MCPTT-group-ID>"); at != std::string::npos;
           at = body.find("constituent-MCPTT-group-ID>", at + 1)) {
        const auto start = at + std::strlen("constituent-MCPTT-group-ID>");
        if (start < 2 || body[at - 1] == '/') continue; // a closing tag
        const auto end = body.find('<', start);
        if (end != std::string::npos && end > start) constituents.push_back(body.substr(start, end - start));
      }
    }
  }
  // TS 24.281 clause 4.7.1 and TS 33.180 clause 5.7: the call's media need the called group's GMK; without it the
  // key is subscribed to (mcvideo_use_group_key) and the call placed once it arrives.
  if (protected_media() && !mcvideo_use_group_key(called)) {
    if (mcvideo_key_wait_) throw std::runtime_error("an MCVideo call is waiting for its group key");
    mcvideo_key_wait_ = McvideoKeyWait{mcvideo_key_group_of(called), monotonic_ms() + 10000,
                                       [this, implicit, chat_group, priority, target_group, alert] {
                                         mcvideo_group_call(implicit, chat_group, priority, target_group, alert);
                                       }};
    event("mcvideo_call_waiting_for_key", {{"group", called}});
    return;
  }
  mcvideo_call_ = new_mcvideo_call();
  const McvideoCallSetup setup{mcvideo_call_};
  auto &call = *mcvideo_call_;

  // A prearranged call to another group than the selected one, such as a regroup's
  // temporary group identity (TS 24.281 clause 21.2.1.3), names it in target_group.
  call.group = called;
  call.state = "calling";
  // TS 24.281 clause 4.7.1: a group call's media under the GMK of the called group (TS 33.180 clause 5.7: each group
  // has its own), offered as RTP/SAVP.
  if (protected_media()) {
    if (!mcvideo_use_group_key(called) || !mcvideo_protection_.group_ready())
      throw std::runtime_error("MCVideo group key unavailable for " + called);
    call.local.protected_media = true;
  }
  call.local.implicit_request = implicit;
  call.requesting = implicit;
  McpttInfo info;
  info.session_type = chat_group.empty() ? "prearranged" : "chat";
  call.type = info.session_type; // its re-INVITEs repeat it (TS 24.281 clause 9.2.2.2.1.5 step 4)
  info.request_uri = call.group;
  info.client_id = client_id();
  // TS 24.281 clauses 9.2.1.2.1.1 and 9.2.2.2.1.1: the activated functional alias this user presents.
  info.functional_alias = mcvideo_presented_alias();

  // TS 24.281 clause 9.2.1.2.1.1 step 14 d) i): a call on a group regroup names, in <associated-group-id>, the
  // constituent group it is placed from: this user's own group if it is one of them, else the first.
  {
    auto groups = mcvideo_regroups_.contains(call.group)
                      ? mcvideo_regroups_.at(call.group).value("groups", std::vector<std::string>{})
                      : std::vector<std::string>{};
    if (groups.empty()) groups = constituents; // a temporary group of the GMS (TS 24.481 clause 6.3.14)
    if (!groups.empty())
      info.associated_group =
          std::find(groups.begin(), groups.end(), mcvideo_group()) != groups.end() ? mcvideo_group() : groups.front();
  }
  // TS 24.281 clauses 6.2.8.1.1 and 6.2.8.1.9: an emergency or imminent peril group call. Clause 6.2.8.1.1 steps 2
  // and 3: with the user's emergency alert, when the alert is authorised (clause 6.2.8.1.6: <allow-activate-emergency-
  // alert> and the group targeted for alerts) and the MCVideo emergency alert state is "MVEA 1: no-alert", <alert-ind>
  // "true", "MVEA 2: emergency-alert-confirm-pending" and the location of the emergency alert trigger (clause 6.2.9.1);
  // without it (or unauthorised), "false" in "MVEA 1: no-alert"; in another alert state no <alert-ind>.
  //
  // TS 24.281 clauses 9.2.1.2.1.1 / 9.2.2.2.1.1 step 1 with clause 6.2.8.1.1 (first case, NOTE 1): while the MCVideo
  // emergency state is set (annex G.1), a group call the user originates (also one requested as an imminent peril
  // call) is an MCVideo emergency group call, when the user and the group are authorised for one (clause 6.2.8.1.8).
  // A broadcast group call keeps its own kind.
  bool in_emergency_state = false;
  if (mcvideo_emergency_state_ && priority != "emergency" && priority != "broadcast" &&
      mcvideo_profile_allows("allow-emergency-group-call")) {
    try {
      require_mcvideo_target("emergency_group_initiation", called, "emergency group call");
      in_emergency_state = true;
    } catch (const std::exception &) {
    }
  }
  std::vector<BodyPart> parts{{mcvideo_service.info_mime, {}}};
  if (priority == "emergency" || in_emergency_state) {
    info.emergency = true;
    bool authorised = false;
    if (alert) {
      authorised = mcvideo_profile_allows("allow-activate-emergency-alert");
      if (authorised) {
        try {
          require_mcvideo_target("group_emergency_alert", call.group, "emergency alert");
        } catch (const std::exception &) {
          authorised = false;
        }
      } else {
        event("mcvideo_not_authorised",
              {{"action", "allow-activate-emergency-alert"}, {"request", "emergency alert with a group call"}});
      }
    }
    if (mcvideo_group_alert_state_ == 1) info.alert = alert && authorised;
    if (info.alert == true) {
      call.group_alert = true;
      parts.push_back({mcvideo_service.location_mime, mcvideo_emergency_alert_location_xml()});
    }
  }
  // Clause 6.2.8.1.1, second case: an emergency group call the user requests sets the MCVideo emergency state.
  if (priority == "emergency") mcvideo_set_emergency_state(true, "emergency group call");
  using S = McvideoGroupState;
  if (info.emergency == true) {
    // Clause 6.2.8.1.1 1) (both cases): "MVEGC 1: emergency-gc-capable" -> "MVEGC 2: emergency-call-requested"; 4) the
    // group's "MVEG 3: confirm-pending" (annex G.3 numbers it "MVEG 4: confirm-pending") unless "MVEG 2: in-progress".
    if (mcvideo_group_state(S::mvegc, call.group) == 1) mcvideo_set_group_state(S::mvegc, call.group, 2);
    if (mcvideo_group_state(S::mveg, call.group) != 2) mcvideo_set_group_state(S::mveg, call.group, 4);
  }
  // Clause 6.2.8.1.9 1): with "MVIGC 1: imminent-peril-capable" and the group not in the in-progress emergency state
  // ("MVEG 2: in-progress"), a) <imminentperil-ind> "true" and "MVIGC 2: imminent-peril-call-requested", b) "MVIG 3:
  // confirm-pending" (annex G.7: "MVIG 4: confirm-pending") unless "MVIG 2: in-progress". Otherwise (NOTE) the call
  // has the group's priority without the indication.
  if (priority == "imminent" && !in_emergency_state && mcvideo_group_state(S::mvigc, call.group) == 1 &&
      mcvideo_group_state(S::mveg, call.group) != 2) {
    info.imminent_peril = true;
    mcvideo_set_group_state(S::mvigc, call.group, 2);
    if (mcvideo_group_state(S::mvig, call.group) != 2) mcvideo_set_group_state(S::mvig, call.group, 4);
  }
  // TS 24.281 clause 9.2.1.2.1.1: a broadcast group call (<broadcast-ind> true).
  if (priority == "broadcast") {
    info.broadcast = true;
    call.broadcast = true;
  }
  call.priority = in_emergency_state                              ? "emergency"
                  : priority.empty() || priority == "broadcast" ? "normal"
                                                                : priority;
  auto headers = mcvideo_call_headers();
  // TS 24.281 clauses 9.2.1.2.1.1 12) and 13) (9.2.2.2.1.1 11) and 12)) with clauses 6.2.8.1.2 and 6.2.8.1.12: the
  // emergency Resource-Priority also when the group is in "MVEG 2: in-progress" (another user's emergency), the
  // imminent peril one when it is in "MVIG 2: in-progress" or "MVIG 4: confirm-pending".
  {
    McpttInfo level;
    level.emergency =
        info.emergency == true || mcvideo_emergency_state_ || mcvideo_group_state(S::mveg, call.group) == 2;
    const int mvig = mcvideo_group_state(S::mvig, call.group);
    level.imminent_peril = info.imminent_peril == true || mvig == 2 || mvig == 4;
    for (const auto &header : mcvideo_priority_headers(level)) headers.push_back(header);
  }
  // TS 24.281 clause 9.2.1.2.4.1: a re-join sends this INVITE to the MCVideo session identity instead of the PSI.
  const auto request_uri = std::exchange(mcvideo_rejoin_target_, std::string());
  parts.front().body = service_info_xml(info, mcvideo_service);
  call.dialog = sip_.invite(
      request_uri.empty() ? mcvideo_service_uri() : request_uri, mcvideo_initial_offer(call), parts,
      [this, generation = call.generation](const SipResponse &response) {
        mcvideo_invite_answered(generation, response);
      },
      headers);
  if (call.group_alert) {
    mcvideo_set_group_alert_state(2);
    mcvideo_group_alert_generation_ = call.generation;
  }
  // Clauses 9.2.1.2.1.1 and 9.2.2.2.1.1: the final response performs clause 6.2.8.1.4 or 6.2.8.1.5 for the group.
  mcvideo_priority_generation_ = call.generation;
  mcvideo_priority_group_ = call.group;
  event("mcvideo_call_requested", {{"group", call.group}, {"alert", call.group_alert}});
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.1.2.4.1: re-join the last group session this user left: the group call INVITE of clause
// 9.2.1.2.1.1 with the session identity as its Request-URI, without an implicit transmission request.
//
// TS 24.281 clause 22.2.5.1.1: re-join the ad hoc group session this user left: the INVITE of clause 22.2.2.1.1 with
// the MCVideo session identity to re-join as its Request-URI.
void Client::mcvideo_rejoin_call() {
  if (mcvideo_rejoin_uri_.empty()) throw std::runtime_error("no MCVideo group session to re-join");
  if (mcvideo_rejoin_type_ == "adhoc") return mcvideo_adhoc_call({}, {}, {}, mcvideo_rejoin_uri_);
  mcvideo_rejoin_target_ = mcvideo_rejoin_uri_;
  try {
    if (mcvideo_rejoin_type_ == "chat")
      mcvideo_group_call(false, mcvideo_rejoin_group_);
    else
      mcvideo_group_call(false, {}, {}, mcvideo_rejoin_group_);
  } catch (...) {
    mcvideo_rejoin_target_.clear();
    throw;
  }
}

//------------------------------------------------------------------------------
// Helper: a private call, or one of the one-to-one video calls built on it (TS 24.281 clauses 12.2.2, 13.2.2, 15.2.1).
bool Client::one_to_one_video(const std::string &session_type) {
  return session_type == "private" || session_type == "one-to-one video pull" ||
         session_type == "one-to-one video push" || session_type == "ambient-viewing";
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 9.2.1.2.1.2 and 10.2.2.2.2: the MCVideo server invites this client to a group or private call
// (or one built on it); answered at once (automatic commencement, TS 24.281 clause 6.2.3) or after the user, with this
// client's MCVideo media.
SipResponse Client::mcvideo_invite(const SipMessage &message) {
  SipResponse response;
  if (asserted_identity(message) != mcvideo_service_uri()) {
    response.status_code = 403;
    return response;
  }
  // TS 24.281 clause 6.2.3.1.1 (clause 15.2.2.2 NOTE: the terminating client of an ambient viewing call; NOTE: a new
  // emergency call): an INVITE with a Replaces header field (RFC 3891) naming the pre-established session.
  bool replaces_pre = false;
  if (const auto replaces = get_header(message.headers, "Replaces"); !replaces.empty() && mcvideo_pre_)
    if (const auto ids = sip_.dialog_identifiers(mcvideo_pre_->dialog)) {
      try {
        replaces_pre = replaces_names(parse_replaces(replaces), *ids);
      } catch (const std::exception &) {
        replaces_pre = false;
      }
      if (replaces_pre && (mcvideo_call_ || !mcvideo_pre_->audio)) {
        response.status_code = 486; // the session carries a call
        return response;
      }
    }
  if (mcvideo_call_ && mcvideo_call_->dialog != message.dialog_id) {
    response.status_code = 486;
    // A client busy in another call rejects the invitation with "appropriate reject code [...] and warning texts as
    // specified in clause 4.4.2" (this client has one MCVideo call at a time): TS 24.281 clause 22.2.2.1.2 1) a), 2)
    // (ad hoc group call), clauses 9.2.1.2.1.2 p3 2) (prearranged group call) and 9.2.2.2.1.6 p3 2) (chat group
    // emergency or imminent peril call): "103 maximum simultaneous MCVideo group calls reached"; clauses 10.2.2.2.2 2)
    // (private call and the one-to-one video calls built on it) and 15.2.1.2 2) a) i) (ambient viewing call): "124
    // maximum number of private calls reached". The user is not authorised to restrict the reason (no SIP 480).
    std::string session_type;
    try {
      session_type = message_info(message, mcvideo_service).session_type;
    } catch (const std::exception &) {
    }
    response.headers = {{"Warning", one_to_one_video(session_type)
                                        ? busy_warning
                                        : "399 mcx \"103 maximum simultaneous MCVideo group calls reached\""}};
    return response;
  }
  const auto info = message_info(message, mcvideo_service);
  if (mcvideo_call_) { // a re-INVITE of this call
    mcvideo_note_priority(info);
    return mcvideo_answer_invite(message, info);
  }
  // A new call: refused (488, 136, ...) or failing, it leaves no call behind.
  mcvideo_adopt_invited_call(message, info);
  const McvideoCallSetup setup{mcvideo_call_};
  if (replaces_pre) {
    // Step 6): the SDP answer has "the parameters used for the pre-established session": the call takes the session's
    // media; step 9): the session is released once the call is established (mcvideo_call_state).
    mcvideo_pre_take_media(*mcvideo_call_);
    mcvideo_pre_->replaced_by = message.dialog_id;
    event("mcvideo_pre_session_replace_offered", {{"session", mcvideo_pre_->dialog}, {"by", message.dialog_id}});
  }
  auto answer = mcvideo_answer_invite(message, info);
  if (answer.status_code >= 300) {
    if (mcvideo_call_->pck_id) mcvideo_protection_.end_private(mcvideo_call_->pck_id);
    mcvideo_pre_return_media(*mcvideo_call_);
    mcvideo_call_.reset();
  }
  mcvideo_pre_status();
  return answer;
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 9.2.1.2.1.2 and 10.2.2.2.2 (continued): the answer to the INVITE of the call in mcvideo_call_.
SipResponse Client::mcvideo_answer_invite(const SipMessage &message, const McpttInfo &info) {
  SipResponse response;
  // TS 24.581 clauses 14.3.1 to 14.3.3 and 14.3.6: the answer carries only parameters of the offer: the offered
  // mc_priority returned as offered ("the MCVideo client ... shall return the value included in the SDP offer in the
  // SDP answer"), and queueing only if both sides queue.
  if (!message.remote_media || message.remote_media->control == MediaControl::floor || !message.remote_media->video ||
      (message.remote_media->control == MediaControl::none && !one_to_one_video(info.session_type))) {
    response.status_code = 488;
    return response;
  }
  // The server's transmission control SSRC for this client (mcvideo_media): an offer with one refused is rejected
  // with 488 (RFC 3261 section 13.3.1.3: "A UAS rejecting an offer contained in an INVITE SHOULD return a 488 (Not
  // Acceptable Here) response").
  if (message.remote_media->control != MediaControl::none &&
      floor_ssrc_refused(message.remote_media->floor_ssrc, mcvideo_call_->local.floor_ssrc,
                         mcvideo_call_->remote ? std::optional(mcvideo_call_->remote->floor_ssrc) : std::nullopt,
                         protected_floor() ? &mcvideo_protection_ : nullptr)) {
    response.status_code = 488;
    return response;
  }
  auto answer = mcvideo_call_->local;

  // TS 24.281 clause 4.7.1: protected media only with the matching key: the GMK in a group call.
  if (message.remote_media->protected_media)
    if (auto refused = mcvideo_accept_protection(message, info, answer)) return *refused;
  if (message.remote_media->control == MediaControl::none)
    answer.control = MediaControl::none; // TS 24.281 clause 10.2.3.1
  answer.floor_priority = message.remote_media->floor_priority;
  // TS 24.581 clause 14.3.6 gives the controlling function's answer only; the client, as for mc_priority (clause
  // 14.3.3), returns an offered mc_reception_priority unchanged, and has none in its answer otherwise (clause 14.3.1).
  answer.reception_priority = message.remote_media->reception_priority;
  answer.queueing = message.remote_media->queueing && mcvideo_call_->local.queueing;

  // RFC 3264 section 6.1: a sendonly offer is answered recvonly and a recvonly one sendonly
  // (the server's offers to the two parties of an ambient viewing call).
  if (message.remote_media->direction == "sendonly")
    answer.direction = "recvonly";
  else if (message.remote_media->direction == "recvonly")
    answer.direction = "sendonly";
  // The same for the video media (TS 24.281 clause 6.2.1 step 3c puts the ambient viewing direction there).
  if (answer.video && message.remote_media->video) {
    const auto &offered = message.remote_media->video->direction;
    answer.video->direction = offered == "sendonly" ? "recvonly" : offered == "recvonly" ? "sendonly" : answer.direction;
  }
  // TS 24.281 clause 12.2.2.2 step 1: the pulled callee requests the permission to transmit implicitly;
  // so does the viewed-to callee of a remote-init ambient viewing call (TS 24.281 clause 15.2.1.1 step 13).
  // TS 24.581 clause 14.3.1: "The SDP fmtp attribute shall not include parameters that were not present in the
  // associated SDP offer", and in an answer mc_implicit_request accepts the offerer's request (clause 14): the answer
  // carries it only when the offer did; otherwise the callee asks with a Transmission Request once the call is active.
  const bool callee_requests =
      (mcvideo_call_->video_mode == "one-to-one video pull" || mcvideo_call_->ambient_role == "viewed-to") &&
      answer.control != MediaControl::none;
  answer.implicit_request = callee_requests && message.remote_media->implicit_request;
  mcvideo_call_->request_on_active = callee_requests && !message.remote_media->implicit_request;
  answer.video->payload_type = message.remote_media->video->payload_type;
  mcvideo_call_->local = answer;
  // TS 24.581 clause 14.5: this client's later offers follow clause 14.2 again (the configured priorities), not the
  // values it returned in this answer.
  if (mcvideo_call_->local.control != MediaControl::none)
    mcvideo_call_->local.floor_priority = mcvideo_call_->local.reception_priority = mcvideo_offered_priority();
  mcvideo_call_->answered_offer = true;
  response.status_code = 200;
  response.local_media = answer;
  // TS 24.281 clauses 6.2.3.1.1 step 2 and 6.2.3.1.2 (automatic commencement, private and group calls) and
  // 6.2.3.2.1 step 2 (the 180 of manual commencement, a copy of this response): the option tag "timer" in Require.
  response.headers.push_back({"Require", "timer"});

  const auto answer_mode = answer_mode_value(get_header(message.headers, "Answer-Mode"));
  const bool setting_manual = cfg_.at("mcvideo").value("answer_mode", std::string("auto")) == "manual";
  bool manual = false;
  if (mcvideo_call_->type == "private") {
    // TS 24.281 clause 6.2.3: a private call rings unless automatic commencement applies (Priv-Answer-Mode
    // Auto forces it, clause 10.2.2.2.2 7) c); Answer-Mode Manual, or mcvideo.answer_mode manual, asks the user).
    // Clause 10.2.2.2.2 8) c): Priv-Answer-Mode "Manual" forces manual commencement, whatever the setting. TS 24.281
    // clause 15.2.1.2 step 6: an ambient viewing call is always answered automatically.
    const auto priv_answer_mode = answer_mode_value(get_header(message.headers, "Priv-Answer-Mode"));
    const bool forced = priv_answer_mode == "Auto";
    manual = mcvideo_call_->ambient_type.empty() &&
             (priv_answer_mode == "Manual" || (!forced && (answer_mode == "Manual" || setting_manual)));
  } else {
    // TS 24.281 clause 9.2.1.2.1.2 steps 7 and 8 (prearranged and chat group calls; clause 22.2.2.1.2 for an ad hoc
    // group call): Answer-Mode "Auto" is answered automatically (clause 6.2.3.1.2), the service setting being
    // automatic or this client allowing automatic commencement although it is manual (step 7 b)); Answer-Mode
    // "Manual" with manual commencement (clause 6.2.3.2.2), the setting being manual or this client allowing it
    // although it is automatic (step 8 b)). Without an Answer-Mode, the service setting decides.
    manual = answer_mode == "Manual" || (answer_mode.empty() && setting_manual);
  }
  if (manual) {
    mcvideo_call_->pending_answer = response;
    mcvideo_call_->state = "ringing";
    event("mcvideo_call_ringing", mcvideo_call_->type == "private" ? Json{{"from", mcvideo_call_->peer}}
                                                                    : Json{{"group", mcvideo_call_->group}});
    // As for MCPTT: the provisional response carries the same answer, sent as 200 later.
    auto ringing = response;
    if (mcvideo_call_->type == "private") {
      ringing.status_code = 180;
      ringing.reason = "Ringing";
    } else {
      // TS 24.281 clause 6.2.3.2.2: a group call's invitation may get a 183 (Session Progress) before the user's
      // acknowledgement, with the MCVideo feature tags in Contact (step 1, from the client's registration features)
      // and P-Answer-State "Unconfirmed" (step 2, RFC 4964).
      ringing.status_code = 183;
      ringing.reason = "Session Progress";
      ringing.headers.push_back({"P-Answer-State", "Unconfirmed"});
    }
    return ringing;
  }
  mcvideo_call_event("mcvideo_call_invited", {{"group", mcvideo_call_->group}});
  return response;
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 9.2.1.2.1.2 and 10.2.2.2.2: a new MCVideo call from the server's invitation: its dialog,
// group or peer, type, functional aliases, ambient viewing role (clause 15.2.1.2) or video mode, and priority.
void Client::mcvideo_adopt_invited_call(const SipMessage &message, const McpttInfo &info) {
  mcvideo_call_ = new_mcvideo_call();
  mcvideo_call_->dialog = message.dialog_id;
  mcvideo_call_->group = info.calling_group.empty() ? info.request_uri : info.calling_group;
  mcvideo_call_->state = "joining";
  mcvideo_call_->session_uri = contact_uri_of(get_header(message.headers, "Contact"));
  // The caller's functional alias and the alias this user was called by (TS 24.281 clause 10.2.2.2.2).
  mcvideo_call_->calling_alias = info.functional_alias;
  mcvideo_call_->called_alias = info.called_functional_alias;

  // TS 24.281 clause 22.2.2.1.2: an invitation to an ad hoc group call names its group in <mcvideo-calling-group-id>.
  if (info.session_type == "adhoc") {
    auto &call = *mcvideo_call_;
    call.type = "adhoc";
    // Step 3: the Resource-Priority header field, if included, is checked (kept with the call).
    call.resource_priority = std::string(get_header(message.headers, "Resource-Priority"));
    // Step 8: with a <preconfigured-group-id>, the security related information of that group's configuration (its
    // GMK, TS 33.180 clause 5.7) protects the call.
    call.security_group = info.preconfigured_group_id;
    // Steps 6, 7 and 9: the inviting user's MCVideo ID, functional alias and the ad hoc group identity are shown.
    event("mcvideo_adhoc_invitation", {{"group", call.group},
                                       {"from", info.calling_user},
                                       {"functional_alias", info.functional_alias},
                                       {"resource_priority", call.resource_priority},
                                       {"preconfigured_group", call.security_group}});
  }
  if (one_to_one_video(info.session_type)) {
    mcvideo_call_->type = "private";
    mcvideo_call_->group.clear();
    mcvideo_call_->peer = info.calling_user;
    // TS 24.281 annex G.10, G.11: a new private call starts in "MVEPP 1" and "MVEPC 1".
    mcvideo_set_private_priority_state(1);
    mcvideo_set_private_call_state(1);
    if (info.session_type == "ambient-viewing") {
      // TS 24.281 clause 15.2.1.2 steps 7 and 10: the type and this client's role. The viewed-to user of
      // a remote-init call gets no indication (steps 8 and 9, NOTE 4); may release only with
      // the release capability (TS 24.281 clause 15.2.1.3 step 1, annex D.3).
      mcvideo_call_->ambient_type = info.ambient_listening_type;
      mcvideo_call_->ambient_role = info.ambient_listening_type == "remote-init" ? "viewed-to" : "viewing";
      mcvideo_call_->may_release = ambient_release_capability(message.headers);
      // Step 8: Alert-Info "<file:///dev/null>": no indication of the call's progress (mcvideo_ambient_hidden).
      mcvideo_call_->null_alert = get_header(message.headers, "Alert-Info") == "<file:///dev/null>";
    } else if (info.session_type != "private") {
      // TS 24.281 clause 13.2.2.2 step 1: the user is shown that this is a video push call.
      mcvideo_call_->video_mode = info.session_type;
      event("mcvideo_video_mode", {{"session_type", info.session_type}, {"from", info.calling_user}});
    }
  }
  mcvideo_note_priority(info);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 4.7.1: protected media only with the matching key: the GMK in a group call, the caller's PCK
// in a one-to-one call (clause 10.2.2.2.2 step 3). The refusal (488), or empty with the answer protected.
std::optional<SipResponse> Client::mcvideo_accept_protection(const SipMessage &message, const McpttInfo &info,
                                                             MediaDescription &answer) {
  SipResponse response;
  if (one_to_one_video(info.session_type)) {
    // TS 24.281 clause 10.2.2.2.2 step 3 with TS 33.180 clause 7.4.1: the caller's PCK, authenticated as from the
    // calling MCVideo ID; a failure is 488 with warning 136.
    if (!mcvideo_call_->pck_id) {
      std::optional<keying::KeyMessage> key;
      try {
        if (message.remote_media->key_mgmt.empty() || !mcvideo_keys_)
          throw std::runtime_error("protected call without a PCK");
        key = mcvideo_keys_->accept_pck(info.calling_user, message.remote_media->key_mgmt).first;
      } catch (const std::exception &error) {
        event("mcvideo_private_call_key_rejected", {{"reason", error.what()}});
        mcvideo_end_call("key rejected");
        response.status_code = 488;
        response.headers = {{"Warning", mikey_failed}};
        return response;
      }
      mcvideo_bind_pck(*key, false);
    }
  } else if (mcvideo_call_->type == "adhoc") {
    // TS 24.281 clause 22.2.2.1.2 step 8 with TS 33.180 clause 5.7: an ad hoc group has no GMK of its own; protected
    // media are keyed with the GMK of the INVITE's <preconfigured-group-id>, without which (or its GMK) the
    // invitation cannot be accepted (RFC 3261 section 13.3.1.3: 488). A re-INVITE without the element keeps the
    // call's group.
    if (!mcvideo_use_adhoc_security(info.preconfigured_group_id)) {
      response.status_code = 488;
      return response;
    }
  } else if (const auto &key_group = mcvideo_call_->group;
             !mcvideo_use_group_key(key_group) || !mcvideo_protection_.group_ready()) {
    // TS 24.281 clause 4.7.1: the media of the call's group need that group's GMK.
    event("mcvideo_group_key_missing", {{"group_id", key_group}});
    response.status_code = 488;
    return response;
  }
  answer.protected_media = true;
  return std::nullopt;
}

//------------------------------------------------------------------------------
// Helper: the negotiated media of the call's dialog; transmission control packets that came before it are handled
// now.
bool Client::mcvideo_media(std::string_view dialog, const MediaDescription &media) {
  if (!mcvideo_call_ || mcvideo_call_->dialog != dialog) return false;
  if (media.control != mcvideo_call_->local.control || !media.video)
    throw std::runtime_error("MCVideo call without MCVideo media");
  // TS 24.581 clause 4.3.3.1: the server's SSRC for this client's transmission control messages; refused when it is
  // this client's own or, under the MCVideo CSK, one already used for another stream (mcx::floor_ssrc_refused, RFC
  // 7714 section 8.4, RFC 3711 section 9.1); the call's own SSRC again (a re-INVITE, a refresh) is the stream going
  // on. The refusal ends this MCVideo call and its dialog (the media callback in client.cpp), as check_remote does
  // for an MCPTT call.
  if (media.control != MediaControl::none &&
      (std::exchange(mcvideo_refuse_control_ssrc_, false) ||
       floor_ssrc_refused(media.floor_ssrc, mcvideo_call_->local.floor_ssrc,
                          mcvideo_call_->remote ? std::optional(mcvideo_call_->remote->floor_ssrc) : std::nullopt,
                          protected_floor() ? &mcvideo_protection_ : nullptr)))
    throw std::runtime_error("directional transmission control SSRC collision");
  mcvideo_call_->remote = media;
  // TS 24.581 clauses 14.3.3, 14.3.6 and 14.4: the negotiated maximum priorities. As answerer this client returned
  // the offered values (media is that offer). As offerer: an answer parameter the offer did not have is discarded
  // (clause 14.4), and the answer's value is at most the offered one (clause 12.1.2.2: "The value must be equal or
  // less than the value provided in the associated SDP offer"); absent, the default priority applies (NOTEs 1, 2).
  {
    auto &call = *mcvideo_call_;
    const bool answerer = std::exchange(call.answered_offer, false);
    const auto agreed = [answerer](std::optional<std::uint8_t> ours, std::optional<std::uint8_t> theirs) {
      return client_rules::negotiated_mc_priority(answerer, ours, theirs);
    };
    if (media.control == MediaControl::none) {
      call.negotiated_priority = call.negotiated_reception_priority = std::nullopt;
    } else {
      call.negotiated_priority = agreed(call.local.floor_priority, media.floor_priority);
      call.negotiated_reception_priority = agreed(call.local.reception_priority, media.reception_priority);
    }
    const auto json = [](const std::optional<std::uint8_t> &value) { return value ? Json(*value) : Json(nullptr); };
    event("mcvideo_priorities_negotiated", {{"transmission", json(call.negotiated_priority)},
                                            {"reception", json(call.negotiated_reception_priority)},
                                            {"answerer", answerer}});
  }
  // TS 24.581 clauses 11.1.1 and 11.2.1: the participant's timers, for a session with transmission control.
  if (media.control != MediaControl::none && !mcvideo_call_->timers) {
    mcvideo_call_->timers.emplace(mcvideo_timer_options());
    mcvideo_call_->receiving = false; // TS 24.581 clause 6.2.5.2: 'U: reception controller', no permission yet
    // TS 24.581 clause 6.2.4.2.2 step 4: a session set up with an implicit Transmission request that the answer
    // accepted (mc_implicit_request in both, TS 24.581 clause 14): 'U: pending request to transmit' with T100
    // running, whose expiry sends the Transmission Request. TS 24.581 clause 6.2.1 step 1: the INVITE is an implicit
    // Transmission request whenever one is negotiated: a group call set up with one, the pushing caller of a
    // one-to-one video push (TS 24.281 clause 13.2.2.1 step 2) and the locally initiated ambient viewing caller. The
    // pulled callee and the viewed-to callee of a remotely initiated ambient viewing call request implicitly in their
    // answer (TS 24.281 clauses 12.2.2.2 step 1 and 15.2.1.1 step 13), so the grant that follows finds them in 'U:
    // pending request to transmit' too. Not for the viewing user, whose implicit request asks to grant the other
    // party (TS 24.281 clause 6.4). A re-join is never an implicit request (clause 6.2.1 step 2): its INVITE has none.
    if (mcvideo_call_->local.implicit_request && media.implicit_request && mcvideo_call_->ambient_role != "viewing") {
      mcvideo_call_->timers->expect_implicit_request(
          {transmission::Type::Request, false, media.floor_ssrc, mcvideo_request_fields()}, monotonic_ms());
      mcvideo_call_->requesting = true;
    }
  }
  // TS 24.581 clause 14.4: "the offerer shall use the returned values from the "mc_audio_ssrc" and "mc_video_ssrc"
  // fmtp attribute of SDP answer even if [they] were not present in the associated offer": the SSRCs of the RTP
  // media once the implicit transmission request is granted (TS 24.281 clause 6.2.1 NOTEs 2 and 3; clause 12.1.2.2:
  // returned only when the answerer accepts the implicit request).
  if (media.control != MediaControl::none && mcvideo_call_->local.implicit_request && media.implicit_request) {
    if (media.granted_audio_ssrc) mcvideo_call_->answer_audio_ssrc = media.granted_audio_ssrc;
    if (media.granted_video_ssrc) mcvideo_call_->answer_video_ssrc = media.granted_video_ssrc;
  }
  // TS 24.581 clause 12.1.2.2 (with NOTEs 3 and 4): "mc_granted" in the answer grants the offerer the permission to
  // transmit: 'U: has permission to transmit' (T100 of the implicit request stopped, as by a Transmission Granted,
  // clause 6.2.4.4.6 steps 3 to 5), the RTP media sent with the SSRCs of the answer. Clause 14.4: "mc_granted" in an
  // answer to an offer without it (or to a later offer, clause 14.5) is discarded.
  if (std::exchange(mcvideo_call_->offered_granted, false) && media.granted && media.implicit_request &&
      mcvideo_call_->timers && !mcvideo_call_->granted) {
    auto &call = *mcvideo_call_;
    if (call.timers->state() == transmission::ParticipantState::NoPermission)
      call.timers->expect_implicit_request(
          {transmission::Type::Request, false, media.floor_ssrc, mcvideo_request_fields()}, monotonic_ms());
    call.timers->receive({transmission::Type::Granted, false, call.local.floor_ssrc, {}}, monotonic_ms());
    call.requesting = false;
    call.queue_position.reset();
    call.transmitter = mcvideo_user();
    call.audio_ssrc = call.answer_audio_ssrc;
    mcvideo_start_sending(call.answer_video_ssrc ? call.answer_video_ssrc : call.local.video->ssrc);
    mcvideo_call_event("mcvideo_transmission_granted", {{"video_ssrc", call.video_ssrc}, {"by", "sdp"}});
  }
  if (!mcvideo_call_->early_control.empty())
    schedule([this, generation = mcvideo_call_->generation] {
      if (!mcvideo_call_ || mcvideo_call_->generation != generation) return;
      auto held = std::move(mcvideo_call_->early_control);
      mcvideo_call_->early_control.clear();
      event("mcvideo_early_control", {{"packets", held.size()}});
      for (const auto &datagram : held) {
        if (!mcvideo_call_) break;
        try {
          mcvideo_control_packet(datagram);
        } catch (const std::exception &error) {
          event("mcvideo_control_rejected", {{"reason", error.what()}});
        }
      }
    });
  return true;
}

//------------------------------------------------------------------------------
// Helper: the SIP dialog of the call is confirmed (the call is active) or disconnected (the call ends).
bool Client::mcvideo_call_state(std::string_view dialog, SipCallState state) {
  if (!mcvideo_call_ || mcvideo_call_->dialog != dialog) return false;
  if (state == SipCallState::confirmed) {
    // TS 24.281 clause 6.2.3.1.1 step 9): the call whose INVITE had a Replaces naming the pre-established session is
    // established: the session is released (RFC 3891 section 3: once the new dialog is confirmed).
    if (mcvideo_pre_ && !mcvideo_pre_->replaced_by.empty() && mcvideo_pre_->replaced_by == dialog) {
      mcvideo_pre_->state = "releasing";
      event("mcvideo_pre_session_replaced", {{"session", mcvideo_pre_->dialog}, {"by", mcvideo_pre_->replaced_by}});
      sip_.bye(mcvideo_pre_->dialog);
      mcvideo_pre_status();
    }
    mcvideo_call_->state = "active";
    mcvideo_call_event("mcvideo_call_active", {{"group", mcvideo_call_->group}});
    // TS 24.281 clause 18.3.4.1: the MCVideo signalling event triggers of a non-emergency call.
    if (mcvideo_call_->priority == "normal")
      mcvideo_location_.signal(mcvideo_call_->type == "private" ? location::Event::PrivateCallNonEmergency
                                                                : location::Event::GroupCallNonEmergency,
                               monotonic_ms());
    if (mcvideo_call_->local.control == MediaControl::none) mcvideo_start_sending(mcvideo_call_->local.video->ssrc);
    if (std::exchange(mcvideo_call_->request_on_active, false) && !mcvideo_call_->granted)
      schedule([this] {
        try {
          if (mcvideo_call_ && !mcvideo_call_->granted && !mcvideo_call_->requesting) mcvideo_request_transmission();
        } catch (const std::exception &error) {
          event("mcvideo_transmission_request_failed", {{"reason", error.what()}});
        }
      });
    // TS 24.281 clause 9.2.3.2: at once, unless mcvideo.conference_auto_subscribe is false (the user subscribes with
    // mcvideo-conference-subscribe).
    if (cfg_.at("mcvideo").value("conference_auto_subscribe", true))
      schedule([this] { mcvideo_subscribe_conference(); });
  } else if (state == SipCallState::disconnected) {
    // A call to a functional alias may end in a 300, whose response comes after this.
    if (mcvideo_call_->to_alias)
      mcvideo_alias_call_ = {{"generation", mcvideo_call_->generation},
                             {"alias", mcvideo_call_->called_alias},
                             {"mode", mcvideo_call_->mode}};
    mcvideo_end_call("disconnected", true);
  }
  return true;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.3.2: SUBSCRIBE to the conference event package of the session.
void Client::mcvideo_subscribe_conference() {
  // The conference event package describes group sessions only.
  if (!mcvideo_call_ || mcvideo_call_->type == "private" || mcvideo_call_->session_uri.empty() ||
      !mcvideo_call_->conference_subscription.empty())
    return;
  auto headers = mcvideo_call_headers();
  headers.push_back({"Accept", "application/conference-info+xml"});
  // TS 24.281 clause 9.2.3.2 step 8: an <mcvideoinfo> body with the group as <mcvideo-request-uri>.
  McpttInfo info;
  info.request_uri = mcvideo_call_->group;
  info.client_id = client_id();
  mcvideo_call_->conference_subscription = sip_.subscribe(
      mcvideo_call_->session_uri, "conference", 4294967295u, headers,
      [this](const SipResponse &response) {
        if (response.status_code >= 300 && mcvideo_call_) {
          mcvideo_call_->conference_subscription.clear();
          event("mcvideo_conference_subscription_rejected", {{"status", response.status_code}});
        }
      },
      mcvideo_service.info_mime, service_info_xml(info, mcvideo_service));
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.3.2 with RFC 6665 section 4.1.2.3: the user ends the conference event subscription: a
// SUBSCRIBE in its dialog with Expires 0.
void Client::mcvideo_unsubscribe_conference() {
  if (!mcvideo_call_ || mcvideo_call_->conference_subscription.empty())
    throw std::runtime_error("no MCVideo conference subscription");
  const auto dialog = std::exchange(mcvideo_call_->conference_subscription, std::string());
  McpttInfo info;
  info.request_uri = mcvideo_call_->group;
  info.client_id = client_id();
  sip_.request_in_dialog(dialog, "SUBSCRIBE", mcvideo_service.info_mime, service_info_xml(info, mcvideo_service),
                         {{"Event", "conference"}, {"Expires", "0"}, {"Accept", "application/conference-info+xml"}},
                         [this](const SipResponse &response) {
                           event("mcvideo_conference_unsubscribed", {{"status", response.status_code}});
                         });
  event("mcvideo_conference_unsubscribing");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.3.2 with RFC 4575: the NOTIFY with a full or partial conference-info document from the
// session.
SipResponse Client::mcvideo_conference_notify(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  if (asserted_identity(message) != mcvideo_service_uri()) {
    response.status_code = 403;
    return response;
  }
  // RFC 6665 section 4.1.3: a NOTIFY for a subscription no longer known (its call has ended).
  if (!mcvideo_call_) {
    response.status_code = 481;
    return response;
  }
  auto &call = *mcvideo_call_;
  for (const auto &part :
       message.parts.empty() ? std::vector<BodyPart>{{message.content_type, message.body}} : message.parts) {
    if (part.content_type != "application/conference-info+xml") continue;
    const auto info = parse_conference_info(part.body);
    // RFC 4575 section 4.6: a partial notification applies only with the next version; after a gap (or an old one)
    // the current state is fetched again by refreshing the subscription.
    const bool partial = !info.full && !info.deleted;
    if (call.conference_version && info.version <= *call.conference_version) continue;
    if (partial && (!call.conference_version || info.version != *call.conference_version + 1)) {
      event("mcvideo_conference_version_gap", {{"version", info.version}});
      if (!call.conference_subscription.empty())
        sip_.request_in_dialog(call.conference_subscription, "SUBSCRIBE", {}, {},
                               {{"Event", "conference"}, {"Expires", "4294967295"},
                                {"Accept", "application/conference-info+xml"}});
      continue;
    }
    call.conference_version = info.version;
    if (info.full) {
      call.participants.clear();
      call.participant_aliases.clear();
    }
    for (const auto &user : info.users) {
      call.participant_aliases.erase(user.user_id);
      // RFC 4575 section 5.6: a user "deleted" from a partial notification leaves.
      if (user.state == "deleted" || user.status == "disconnected")
        call.participants.erase(user.user_id);
      else {
        call.participants[user.user_id] = user.status;
        // TS 24.281 clause 6.3.3.4 step 2 b) iii): the participant's functional alias.
        if (!user.functional_alias.empty()) call.participant_aliases[user.user_id] = user.functional_alias;
      }
    }
    event("mcvideo_conference_notified", {{"participants", call.participants.size()}, {"full", info.full}});
  }
  if (get_header(message.headers, "Subscription-State").starts_with("terminated")) call.conference_subscription.clear();
  return response;
}

//------------------------------------------------------------------------------
// Helper: end the MCVideo call: keep its figures in mcvideo_last_call_, drop its PCK and retire its conference
// subscription.
void Client::mcvideo_end_call(const std::string &reason, bool dialog_ended) {
  if (!mcvideo_call_) return;
  auto &call = *mcvideo_call_;
  // [dialog_ended]: the SIP stack reported the dialog's end; otherwise the dialog stays the MCVideo service's until it
  // does (mcvideo_closing_).
  if (!dialog_ended && !call.dialog.empty() && !call.over_pre) mcvideo_closing_.insert(call.dialog);
  // TS 24.281 clause 9.2.1.2.4.1: a group session can be re-joined while it goes on.
  if ((call.type == "prearranged" || call.type == "chat") && !call.session_uri.empty()) {
    mcvideo_rejoin_uri_ = call.session_uri;
    mcvideo_rejoin_group_ = call.group;
    mcvideo_rejoin_type_ = call.type;
  }
  // TS 24.281 clause 22.2.5.1.1: an ad hoc group session goes on for the others when this user leaves it (clause
  // 22.2.4.1.1, "hangup") or is removed from it (clause 22.2.4.1.2, "disconnected"), and can be re-joined; one the
  // user released for every participant (clause 22.2.3.1.1, "release") has ended.
  if (call.type == "adhoc") {
    if ((reason == "hangup" || reason == "disconnected") && !call.session_uri.empty()) {
      mcvideo_rejoin_uri_ = call.session_uri;
      mcvideo_rejoin_group_ = call.group;
      mcvideo_rejoin_type_ = call.type;
    } else if (mcvideo_rejoin_type_ == "adhoc" && mcvideo_rejoin_uri_ == call.session_uri) {
      mcvideo_rejoin_uri_.clear();
    }
  }
  mcvideo_last_call_ = {{"group", call.group},
                        {"type", call.type},
                        {"video_mode", call.video_mode},
                        {"ambient_type", call.ambient_type},
                        {"ambient_role", call.ambient_role},
                        {"release_reason", call.release_reason},
                        {"peer", call.peer},
                        {"generation", call.generation},
                        {"reason", reason},
                        {"frames_sent", call.sent},
                        {"frames_received", call.received},
                        {"sent_frames", call.sent_frames},
                        {"received_frames", call.received_frames},
                        {"undecoded", call.undecoded},
                        {"lost_units", call.depacketizer.lost_units()},
                        {"timeouts", call.timeouts},
                        {"protected", call.local.protected_media},
                        {"security_group", call.security_group}};
  // TS 24.581 clauses 6.2.4.7.2 and 6.2.5.3.5: the call's release stops every transmission participant timer.
  if (call.timers) call.timers->release();
  // TS 24.281 clause 6.2.8.1.25: the ad hoc group's priority states end with the call.
  if (call.type == "adhoc") mcvideo_adhoc_released(call.group);
  mcvideo_call_event("mcvideo_call_ended", {{"reason", reason}});
  if (call.pck_id) mcvideo_protection_.end_private(call.pck_id);
  if (!call.conference_subscription.empty()) mcvideo_retired_subscriptions_.insert(call.conference_subscription);
  // A call over the pre-established session (or the call replacing it, still unanswered) gives its media back.
  mcvideo_pre_return_media(call);
  mcvideo_call_.reset();
  // Back to the selected group's GMK (TS 33.180 clause 5.7) for the next call.
  if (protected_media()) mcvideo_use_group_key(mcvideo_group());
}

//------------------------------------------------------------------------------
// TS 24.581 clause 6.2.4.5.2: in 'U: has permission to transmit', send RTP media: the test pattern (or the pictures
// of mcvideo.live) with this SSRC, starting with an IDR picture so that receivers can decode at once.
void Client::mcvideo_start_sending(std::uint32_t ssrc) {
  auto &call = *mcvideo_call_;
  call.granted = true;
  call.video_ssrc = ssrc;
  if (!call.encoder) {
    call.encoder = std::make_unique<video::Encoder>(mcvideo_encoder_options());
    call.reference = std::make_unique<video::Decoder>();
  }
  call.encoder->request_key_frame();
  call.next_frame = monotonic_ms();
}

//------------------------------------------------------------------------------
// TS 24.581 clause 6.2.4: the transmission participant's messages to the transmission control server.
// A request (Transmission Request, Transmission end request, Queue Position Request, Receive Media Request, Media
// reception end request) starts its timer (TS 24.581 clauses 6.2.4.3.2 step 3, 6.2.4.5.3, 6.2.4.9.3 step 2,
// 6.2.5.3.3, 6.2.5.5.3 and 6.2.5.4.6 step 5).
void Client::mcvideo_send_control(transmission::Type type, std::vector<FloorField> fields) {
  auto &call = *mcvideo_call_;
  if (!call.remote) throw std::runtime_error("MCVideo call has no negotiated media yet");
  const transmission::Packet packet{type, false, call.remote->floor_ssrc, std::move(fields)};
  mcvideo_send_packet(packet);
  if (call.timers) {
    try {
      call.timers->send(packet, monotonic_ms());
    } catch (const std::exception &error) {
      // A request the timers' state does not expect (the server's view rules): sent, without a timer.
      event("mcvideo_timer_state", {{"message", static_cast<int>(type)}, {"reason", error.what()}});
    }
  }
}

void Client::mcvideo_send_packet(const transmission::Packet &packet) {
  auto &call = *mcvideo_call_;
  auto bytes = transmission::encode(packet);
  // TS 24.281 clause 4.7.1: transmission control is SRTCP under this client's CSK (CS-ID 8, TS 33.180 table E.1.3-1).
  if (protected_floor()) bytes = mcvideo_protection_.protect_floor(bytes);
  call.control->send(bytes, server_target(call.remote->floor_address, call.remote->floor_port), call.remote->floor_port);
}

//------------------------------------------------------------------------------
// TS 24.581 clauses 11.1.1 and 11.2.1: T100 to T104 and C100 to C104. The values are provisioned (TS 24.484 clause
// 9.4.2.7); mcvideo.transmission_timers gives them in ms ("t100" to "t104") and the counter limits ("c100" to "c104").
transmission::ParticipantTimerOptions Client::mcvideo_timer_options() const {
  transmission::ParticipantTimerOptions options;
  const auto &mv = cfg_.at("mcvideo");
  if (!mv.contains("transmission_timers")) return options;
  const auto &t = mv.at("transmission_timers");
  options.t100_request_ms = t.value("t100", options.t100_request_ms);
  options.t101_end_request_ms = t.value("t101", options.t101_end_request_ms);
  options.t102_queue_position_ms = t.value("t102", options.t102_queue_position_ms);
  options.t103_receive_request_ms = t.value("t103", options.t103_receive_request_ms);
  options.t104_receive_release_ms = t.value("t104", options.t104_receive_release_ms);
  options.c100_request = t.value("c100", options.c100_request);
  options.c101_end_request = t.value("c101", options.c101_end_request);
  options.c102_queue_position = t.value("c102", options.c102_queue_position);
  options.c103_receive_request = t.value("c103", options.c103_receive_request);
  options.c104_receive_release = t.value("c104", options.c104_receive_release);
  return options;
}

//------------------------------------------------------------------------------
// TS 24.581 clauses 6.2.4.4.3, 6.2.4.6.2, 6.2.4.9.7, 6.2.5.4.3 and 6.2.5.6.2: on expiry below the counter limit the
// request is sent again (the timers return it); at the limit (clauses 6.2.4.4.4, 6.2.4.6.3, 6.2.4.9.8, 6.2.5.4.4,
// 6.2.5.6.3) the user is given the timeout and the state follows the timers: 'U: has no permission to transmit',
// 'U: pending end of transmission' with a Transmission end request (T102, which the timers return), or 'terminated'.
void Client::mcvideo_timers_tick(std::uint64_t now) {
  auto &call = *mcvideo_call_;
  if (!call.timers || !call.remote) return;
  for (const auto &packet : call.timers->tick(now)) {
    mcvideo_send_packet(packet);
    event("mcvideo_control_resent", {{"message", static_cast<int>(packet.type)}});
  }
  for (const auto type : call.timers->take_failed()) {
    using transmission::Type;
    const char *what = type == Type::Request              ? "transmission request timeout"
                       : type == Type::EndRequest         ? "transmission end request timeout"
                       : type == Type::QueuePositionRequest ? "queued timeout"
                       : type == Type::ReceiveMediaRequest  ? "receive media request timeout"
                                                            : "receive media release timeout";
    call.timeouts.push_back(what);
    if (type == Type::Request || type == Type::EndRequest || type == Type::QueuePositionRequest) {
      call.requesting = false;
      call.queue_position.reset();
      if (call.granted) {
        call.granted = false;
        event("mcvideo_transmission_ended", {{"reason", what}});
      }
    } else {
      call.receiving = false;
    }
    event("mcvideo_timeout", {{"timeout", what}});
  }
}

//------------------------------------------------------------------------------
// TS 24.581 clause 6.2.4.9.3: in 'U: queued transmission' the user asks for its queue position: send Queue Position
// Request (step 1); T102 starts with C102 at 1 (step 2, the timers).
void Client::mcvideo_queue_position_request() {
  if (!mcvideo_call_ || mcvideo_call_->state != "active") throw std::runtime_error("no active MCVideo call");
  auto &call = *mcvideo_call_;
  const bool queued = call.timers ? call.timers->state() == transmission::ParticipantState::Queued
                                  : call.requesting && call.queue_position.has_value();
  if (!queued) throw std::runtime_error("no queued MCVideo transmission request");
  mcvideo_send_control(transmission::Type::QueuePositionRequest);
  event("mcvideo_queue_position_requested");
}

//------------------------------------------------------------------------------
// TS 24.581 clause 6.2.4.3.2: in 'U: has no permission to transmit', send Transmission Request.
void Client::mcvideo_request_transmission() {
  if (!mcvideo_call_ || mcvideo_call_->state != "active") throw std::runtime_error("no active MCVideo call");
  mcvideo_call_->requesting = true;
  mcvideo_send_control(transmission::Type::Request, mcvideo_request_fields());
  event("mcvideo_transmission_requested");
}

//------------------------------------------------------------------------------
// TS 23.281 clauses 7.7.1.3.7 and 7.7.1.3.6.3 with TS 24.581 clauses 9.2.22 and 9.2.24: ask the
// server to start or end another participant's transmission. The Remote ID is
// left out (it has no field ID in TS 24.581 table 9.2.3.1-1): the server knows the sender.
void Client::mcvideo_remote_transmission(const std::string &target, bool start) {
  if (!mcvideo_call_ || mcvideo_call_->state != "active") throw std::runtime_error("no active MCVideo call");
  if (target.empty() || target == mcvideo_user())
    throw std::runtime_error("remote transmission requires another MCVideo ID");
  mcvideo_remote_result_ = {{"request", start ? "transmit" : "cancel"}, {"target", target}};
  status_["mcvideo_remote_result"] = mcvideo_remote_result_;
  mcvideo_send_control(start ? transmission::Type::RemoteRequest : transmission::Type::RemoteCancelRequest,
                       {user_id_field(target)});
  event("mcvideo_remote_transmission_requested", {{"target", target}, {"start", start}});
}

//------------------------------------------------------------------------------
// TS 24.581 clause 6.2.4.5.3: the user ends the transmission ("mcvideo-end", or its older name "mcvideo-release"):
// send Transmission end request (TS 24.581 clause 9.2.20); the server answers with Transmission end response. On-network
// the transmission participant never sends Transmission Release (TS 24.581 clause 9.2.7): clause 6.2.4 has no state
// that sends it. T101 retransmission is not implemented. A pending or queued request is cancelled the same way
// (TS 24.581 clauses 6.2.4.4.7 and 6.2.4.9.4: "Send Transmission end request message").
void Client::mcvideo_end_transmission() {
  if (!mcvideo_call_ || (!mcvideo_call_->granted && !mcvideo_call_->requesting))
    throw std::runtime_error("not transmitting or requesting MCVideo");
  const bool cancelling = !mcvideo_call_->granted;
  mcvideo_call_->granted = false;
  mcvideo_call_->requesting = false;
  mcvideo_send_control(transmission::Type::EndRequest);
  event(cancelling ? "mcvideo_transmission_request_cancelled" : "mcvideo_transmission_ended");
}

//------------------------------------------------------------------------------
// TS 24.581 clauses 6.2.4 and 6.2.5: the transmission participant receives a transmission control message from the
// server (TS 24.581 clause 9.2).
void Client::mcvideo_control_packet(const Datagram &datagram) {
  auto &call = *mcvideo_call_;
  if (!call.remote) {
    if (call.early_control.size() < 8) call.early_control.push_back(datagram);
    return;
  }
  if (!sent_by_server(datagram.source, call.remote->floor_address, call.remote->floor_port)) return;
  const auto packet =
      transmission::decode(protected_floor() ? mcvideo_protection_.unprotect_floor(datagram.bytes) : datagram.bytes);
  if (!transmission::from_server(packet.type) || packet.ssrc != call.local.floor_ssrc) return;
  mcvideo_control_message(packet);
}

//------------------------------------------------------------------------------
// TS 24.581 clause 6.2: a transmission control message from the transmission control server, received by unicast or
// (TS 24.581 clause 10.3.3, mcvideo/multicast.cpp) over the MBMS subchannel.
void Client::mcvideo_control_message(const transmission::Packet &packet) {
  auto &call = *mcvideo_call_;
  using transmission::Field;
  // TS 24.581 clauses 6.2.4 and 6.2.5: a response stops its timer (e.g. 6.2.4.4.6, 6.2.4.6.4, 6.2.5.4.2, 6.2.5.4.5).
  // The state before the message decides the procedures that need it (clause 6.2.4.9.6: 'U: queued transmission').
  const bool was_queued = call.timers ? call.timers->state() == transmission::ParticipantState::Queued
                                      : call.requesting && call.queue_position.has_value();
  // TS 24.581 clauses 6.2.4.1 and 6.2.5.1: "If a transmission control message arrives in a state where there is no
  // specific procedure specified for received transmission control message, the transmission participant shall
  // discard the transmission control message and shall remain in the current state" (no acknowledgement either: step
  // 1 is part of the procedure). The procedures by state: Transmission Granted in 'U: pending request to transmit' and
  // 'U: queued transmission' (6.2.4.4.6, 6.2.4.9.9), Transmission Rejected in 'U: pending request to transmit'
  // (6.2.4.4.2), Queue Position Info in those two (6.2.4.4.5, 6.2.4.9.2), Transmission Revoked and the server's
  // Transmission End Request in 'U: has permission to transmit' (6.2.4.5.5, 6.2.4.5.7), Transmission End Response in
  // 'U: pending end of transmission' (6.2.4.6.4), Transmission cancel request notify in 'U: queued transmission'
  // (6.2.4.9.6); Receive Media Response in 'U: pending request to receive' (6.2.5.4.2, 6.2.5.4.5), Media reception end
  // request and Media reception override notify in 'U: has permission to receive' (6.2.5.5.5, 6.2.5.5.4), Media
  // reception end response in 'U: pending reception release' (6.2.5.6.4). In 'Call releasing' none (6.2.4.7.2 step 1,
  // 6.2.5.3.5 step 1). The general reception machine's 'U: reception controller' takes the Media Transmission
  // Notification and Transmission end notify (6.2.5.3.2, 6.2.5.3.4) whatever the basic machines' states.
  // Exceptions: a Transmission Granted in 'U: has no permission to transmit' (no TS 24.581 procedure, 6.2.4.3.3 is
  // Void) is the grant of a remotely initiated transmission (TS 23.281 clause 7.7.1.3.7): taken. One in 'U: has
  // permission to transmit' repeats the grant the participant holds (the grant of an implicit request in a re-INVITE,
  // TS 24.581 6.2.3 FFS, or of a remotely initiated ambient viewing call, whose answer already granted it): acknowledged
  // when asked, the state unchanged.
  if (call.timers) {
    using transmission::ParticipantState;
    using transmission::ReceptionState;
    using transmission::Type;
    const auto state = call.timers->state();
    const auto reception = call.timers->reception_state();
    bool procedure = state != ParticipantState::CallReleasing;
    switch (packet.type) {
    case Type::Granted:
      procedure = state == ParticipantState::PendingRequest || state == ParticipantState::Queued ||
                  state == ParticipantState::NoPermission || state == ParticipantState::HasPermission;
      break;
    case Type::QueuePositionInfo:
      procedure = state == ParticipantState::PendingRequest || state == ParticipantState::Queued;
      break;
    case Type::Rejected: procedure = state == ParticipantState::PendingRequest; break;
    case Type::Revoked:
    case Type::EndRequest: procedure = state == ParticipantState::HasPermission; break;
    case Type::EndResponse: procedure = state == ParticipantState::PendingEnd; break;
    case Type::CancelRequestNotify: procedure = state == ParticipantState::Queued; break;
    case Type::ReceiveMediaResponse: procedure = reception == ReceptionState::PendingRequest; break;
    case Type::ReceptionEndRequest:
    case Type::ReceptionOverrideNotification: procedure = reception == ReceptionState::HasPermission; break;
    case Type::ReceptionEndResponse: procedure = reception == ReceptionState::PendingRelease; break;
    default: break;
    }
    if (!procedure) {
      event("mcvideo_control_discarded", {{"message", static_cast<int>(packet.type)}});
      return;
    }
    call.timers->receive(packet, monotonic_ms());
  }
  // TS 24.581 clause 6.2 (e.g. 6.2.4.4.6, 6.2.4.6.4, 6.2.4.9.2, 6.2.5.4.5, 6.2.5.5.5), step 1 for every message the
  // server sends with the x bit set (clause 9.2.2.1): a Transmission control Ack (clause 9.2.31) with the Source field
  // '0' (the participant) and the Message Name and Message Type (clauses 9.2.3.18 and 9.2.3.10: the subtype with its
  // first bit zero) of the acknowledged message, read back from the message's own encoding.
  if (packet.ack_required && packet.type != transmission::Type::Ack) {
    auto plain = packet;
    plain.ack_required = false;
    const auto bytes = transmission::encode(plain);
    mcvideo_send_control(
        transmission::Type::Ack,
        {{static_cast<std::uint8_t>(Field::Source), {0, 0}},
         {static_cast<std::uint8_t>(Field::MessageName), {bytes[8], bytes[9], bytes[10], bytes[11], 0, 0}},
         {static_cast<std::uint8_t>(Field::MessageType), {static_cast<std::uint8_t>(bytes[0] & 0x0f), 0}}});
  }
  // TS 24.581 clauses 9.2.21 and 9.2.27: the transmitting user's identity and SSRCs in an end response or a reception
  // end request or response (an unknown audio SSRC is left out).
  const auto transmitter_fields = [](const std::string &user, std::optional<std::uint32_t> audio, std::uint32_t video) {
    std::vector<FloorField> fields;
    if (!user.empty()) fields.push_back(transmission::transmitting_user_field(user));
    if (audio) fields.push_back(audio_ssrc_field(*audio));
    fields.push_back(transmission::video_ssrc_field(video));
    return fields;
  };
  switch (packet.type) {
  case transmission::Type::Granted: {
    // TS 24.581 clauses 6.2.4.4.6 and 9.2.5: the SSRCs to transmit with.
    call.requesting = false;
    call.queue_position.reset();
    call.transmitter = mcvideo_user();
    // Without a (valid, clause 9.1.4 step 3) Video SSRC field: the SSRC already in use, else that of the SDP
    // answer (clause 14.4), else the one this client offered (TS 24.281 clause 6.2.1 step 3 e)).
    std::uint32_t ssrc = call.video_ssrc ? call.video_ssrc
                         : call.answer_video_ssrc ? call.answer_video_ssrc
                                                  : (call.local.video ? call.local.video->ssrc : 0);
    if (const auto *field = transmission::find(packet, Field::VideoSsrc)) ssrc = transmission::read_video_ssrc(*field);
    if (const auto *field = transmission::find(packet, Field::AudioSsrc)) call.audio_ssrc = read_audio_ssrc(*field);
    else if (!call.audio_ssrc) call.audio_ssrc = call.answer_audio_ssrc;
    mcvideo_start_sending(ssrc);
    mcvideo_call_event("mcvideo_transmission_granted", {{"video_ssrc", call.video_ssrc}});
    break;
  }
  case transmission::Type::ArbitrationTaken:
    if (const auto *field = transmission::find(packet, Field::TransmittingUserId))
      call.transmitter = transmission::read_transmitting_user(*field);
    call.granted = false;
    event("mcvideo_transmission_taken", {{"by", call.transmitter}});
    break;
  case transmission::Type::Rejected:
    call.granted = call.requesting = false;
    call.queue_position.reset();
    if (const auto *field = transmission::find(packet, Field::RejectCause))
      call.revoke_cause = read_reject_cause(*field).cause;
    event("mcvideo_transmission_rejected", {{"cause", call.revoke_cause}});
    break;
  case transmission::Type::RemoteResponse:
  case transmission::Type::RemoteCancelResponse: {
    // TS 24.581 clauses 9.2.23 and 9.2.25: the answer to a remote request, with its Result (TS 24.581 clause 9.2.3.17).
    const auto *field = transmission::find(packet, Field::Result);
    mcvideo_remote_result_["result"] = field ? Json(transmission::read_result(*field)) : Json();
    mcvideo_remote_result_["answered"] = packet.type == transmission::Type::RemoteResponse ? "transmit" : "cancel";
    status_["mcvideo_remote_result"] = mcvideo_remote_result_;
    event("mcvideo_remote_transmission_answered", mcvideo_remote_result_);
    break;
  }
  case transmission::Type::Revoked: {
    // TS 24.581 clause 6.2.4.5.5: stop sending media (step 3), then by the revoke reason (clause 9.2.10.2): cause #7
    // (queue the transmission) enters 'U: queued transmission' with a Queue Position Request (step 4b); any other
    // terminates the RTP stream with a Transmission End Request (step 4a), which the server answers with Transmission
    // End Response. T101/T102 retransmission is not implemented (as for mcvideo-end).
    if (const auto *field = transmission::find(packet, Field::RejectCause))
      call.revoke_cause = read_reject_cause(*field).cause;
    ++call.revocations;
    const bool was_granted = call.granted;
    call.granted = false;
    if (call.revoke_cause == 7) {
      call.requesting = true;
      mcvideo_send_control(transmission::Type::QueuePositionRequest);
    } else if (was_granted) {
      mcvideo_send_control(transmission::Type::EndRequest);
    }
    event("mcvideo_transmission_revoked", {{"cause", call.revoke_cause}, {"queued", call.revoke_cause == 7}});
    break;
  }
  case transmission::Type::EndRequest:
    // TS 24.581 clause 6.2.4.5.7: the server ends this participant's permission to transmit: inform the user (step 1),
    // stop sending media (step 3), send Transmission End Response (step 4, clause 9.2.21) and enter 'U: has no
    // permission to transmit' (step 5).
    ++call.revocations;
    call.granted = call.requesting = false;
    call.queue_position.reset();
    mcvideo_send_control(transmission::Type::EndResponse, transmitter_fields(mcvideo_user(), {}, call.video_ssrc));
    event("mcvideo_transmission_revoked", {{"by", "server"}});
    break;
  case transmission::Type::ReceptionEndRequest: {
    // TS 24.581 clause 6.2.5.5.5: the server ends the reception: inform the user (step 2), stop displaying (step 4) and
    // send Media reception end response (step 5) naming the stream (clause 9.2.27), as the request names it.
    std::string user = call.transmitter;
    std::optional<std::uint32_t> audio = call.transmitter_audio_ssrc;
    std::uint32_t video = call.transmitter_video_ssrc;
    if (const auto *field = transmission::find(packet, Field::TransmittingUserId))
      user = transmission::read_transmitting_user(*field);
    if (const auto *field = transmission::find(packet, Field::AudioSsrc)) audio = read_audio_ssrc(*field);
    if (const auto *field = transmission::find(packet, Field::VideoSsrc)) video = transmission::read_video_ssrc(*field);
    call.receiving = false;
    ++call.reception_ends;
    mcvideo_send_control(transmission::Type::ReceptionEndResponse, transmitter_fields(user, audio, video));
    event("mcvideo_reception_ended", {{"by", "server"}});
    break;
  }
  case transmission::Type::ReceptionOverrideNotification:
    // TS 24.581 clause 6.2.5.5.4: the reception is overridden: inform the user (step 1) and send Media reception end
    // request (step 3, clause 9.2.26) for the stream received; the server answers with Media reception end response.
    ++call.reception_ends;
    mcvideo_send_control(
        transmission::Type::ReceptionEndRequest,
        transmitter_fields(call.transmitter, call.transmitter_audio_ssrc, call.transmitter_video_ssrc));
    event("mcvideo_reception_overridden", {{"by", call.transmitter}});
    break;
  case transmission::Type::EndNotify:
    // TS 24.581 clause 6.2.5.3.4: inform the user that another user's transmission ended.
    event("mcvideo_transmission_end_notified", {{"by", call.transmitter}});
    break;
  case transmission::Type::MediaTransmissionNotification: {
    // TS 24.581 clause 6.2.5.3.2: the server announces another participant's transmission (on-network, clauses
    // 6.3.6.3.3 and 6.3.7.3.3, it replaces Transmission Arbitration Taken and Media Reception Notification).
    // Step 1, the Transmission control Ack, is sent above for every message that asks for one.
    ++call.reception_notifications;
    // Step 3: the transmitting user and its SSRCs; the user is the sender a protected group call's video is keyed by.
    if (const auto *field = transmission::find(packet, Field::TransmittingUserId))
      call.transmitter = transmission::read_transmitting_user(*field);
    if (const auto *field = transmission::find(packet, Field::AudioSsrc))
      call.transmitter_audio_ssrc = read_audio_ssrc(*field);
    if (const auto *field = transmission::find(packet, Field::VideoSsrc))
      call.transmitter_video_ssrc = transmission::read_video_ssrc(*field);
    // Step 7: the general reception machine stays in 'U: reception controller'; the transmission machine has no
    // procedure for it (clause 6.2.4.1): this client's own permission to transmit, if it has one, is unchanged.
    // Step 5: Reception Mode '0' (automatic, TS 24.581 clause 9.2.3.22) gives permission to receive at once (the
    // timers entered 'U: has permission to receive'); otherwise the user asks for it (clause 6.2.5.3.3), at once
    // unless mcvideo.auto_receive is false.
    const auto *mode = transmission::find(packet, Field::ReceptionMode);
    const bool automatic = mode && transmission::read_reception_mode(*mode);
    call.receiving = automatic;
    if (automatic) call.awaiting_key = true; // the relayed stream starts at an arbitrary picture
    event("mcvideo_transmission_taken", {{"by", call.transmitter}}); // step 2: notify the user
    event("mcvideo_reception_notified", {{"by", call.transmitter}, {"automatic", automatic}});
    if (!automatic && cfg_.at("mcvideo").value("auto_receive", true))
      mcvideo_send_control(transmission::Type::ReceiveMediaRequest, mcvideo_reception_fields());
    break;
  }
  case transmission::Type::MediaReceptionNotification:
    // TS 24.581 clauses 6.2.5.3.2 and 9.2.16: a new transmission; accepted at once unless mcvideo.auto_receive is false.
    ++call.reception_notifications;
    call.receiving = false;
    if (const auto *field = transmission::find(packet, Field::UserId)) call.transmitter = read_user_id(*field);
    event("mcvideo_reception_notified", {{"by", call.transmitter}});
    if (cfg_.at("mcvideo").value("auto_receive", true))
      mcvideo_send_control(transmission::Type::ReceiveMediaRequest, mcvideo_reception_fields());
    break;
  case transmission::Type::ReceiveMediaResponse:
    // TS 24.581 clauses 6.2.5.4.5 and 9.2.15: without a Reject Cause the reception is accepted.
    if (const auto *field = transmission::find(packet, Field::RejectCause)) {
      call.reception_reject_cause = read_reject_cause(*field).cause;
      call.receiving = false;
    } else {
      call.receiving = true;
      call.awaiting_key = true; // the relayed stream resumes at an arbitrary picture
    }
    event("mcvideo_reception_answered", {{"receiving", call.receiving}});
    break;
  case transmission::Type::ReceptionEndResponse:
    call.receiving = false;
    event("mcvideo_reception_ended");
    break;
  case transmission::Type::EndResponse: event("mcvideo_transmission_end_confirmed"); break;
  case transmission::Type::QueuePositionInfo:
    if (const auto *field = transmission::find(packet, Field::QueueInfo))
      call.queue_position = read_queue_info(*field).position;
    event("mcvideo_transmission_queued", {{"position", call.queue_position.value_or(0)}});
    break;
  case transmission::Type::CancelRequestNotify:
    // TS 24.581 clause 6.2.4.9.6: in 'U: queued transmission' the server removed this participant's request from the
    // queue. Step 1, the Transmission control Ack with Message Type '10' and Source '0' when the subtype asks for one,
    // is sent above; step 2: 'U: has no permission to transmit' (the timers stop T102 and change state): the request
    // is no longer pending or queued. In any other state the state diagram (clause 6.2.4.1) has no transition for it:
    // it changes nothing.
    if (!was_queued) break;
    call.requesting = false;
    call.queue_position.reset();
    ++call.queue_cancellations;
    event("mcvideo_transmission_request_cancelled", {{"by", "server"}});
    break;
  case transmission::Type::Idle:
  case transmission::Type::ArbitrationRelease:
    call.transmitter.clear();
    call.granted = false;
    break;
  default: break;
  }
  // TS 24.581 clause 6.2.5: with transmission control, this client receives in 'U: has permission to receive' only.
  if (call.timers) call.receiving = call.timers->reception_state() == transmission::ReceptionState::HasPermission;
}

//------------------------------------------------------------------------------
// TS 26.281 clauses 4.1.1 and 4.1.3 with RFC 6184: reassemble, decode and record each received H.264 picture.
void Client::mcvideo_video_packet(const Datagram &datagram, bool multicast) {
  auto &call = *mcvideo_call_;
  // Video over an MBMS subchannel (mcvideo/multicast.cpp) comes from the server's media address on any port.
  if (!call.remote || !call.remote->video ||
      !(multicast ? from_server_address(datagram.source, call.remote->address)
                  : sent_by_server(datagram.source, call.remote->address, call.remote->video->port)))
    return;
  // TS 24.581 clause 6.2.5.1: "If an RTP media packet arrives in a state where there is no specific procedure
  // specified for the RTP media packets [...] the transmission participant shall discard [...] the RTP media packet";
  // only 'U: has permission to receive' has one (clause 6.2.5.5.2), and the Media reception end request discards
  // what follows (clause 6.2.5.5.5 step 4), as does the call release (clause 6.2.5.3.5 step 2). Unicast reception with
  // transmission control (the timers); video over an MBMS subchannel follows clause 10.
  if (!multicast && call.timers && call.timers->reception_state() != transmission::ReceptionState::HasPermission) {
    ++call.rtp_discarded;
    return;
  }
  if (mcvideo_duplicate(datagram.bytes, multicast)) return;
  // TS 24.281 clause 4.7.1: SRTP under the GMK, keyed per sender: the user the server names as transmitting.
  // A private call's PCK needs no sender; a group call's GMK is keyed by the sender.
  const auto sender = call.type == "private" ? call.peer : call.transmitter;
  if (call.local.protected_media && sender.empty()) throw std::runtime_error("protected video from an unknown sender");
  const auto packet = decode_rtp(
      call.local.protected_media ? mcvideo_protection_.unprotect_media(datagram.bytes, sender) : datagram.bytes);
  if (packet.payload_type != call.local.video->payload_type) throw std::runtime_error("unexpected video payload type");

  // A new transmitting user is a new stream (TS 24.581 clause 9.2.5: its own SSRC, and its
  // own sequence numbers): start reassembling and decoding afresh.
  if (packet.ssrc != call.received_ssrc) {
    call.received_ssrc = packet.ssrc;
    call.depacketizer = video::Depacketizer{};
    call.decoder = std::make_unique<video::Decoder>();
    call.awaiting_key = true;
  }
  for (const auto &unit : call.depacketizer.push(packet.sequence, packet.timestamp, packet.marker, packet.payload)) {
    if (call.awaiting_key && !video::is_key_frame(unit)) {
      ++call.skipped_before_key;
      continue;
    }
    call.awaiting_key = false;
    forward_live_video(unit, packet.timestamp); // mcvideo.live_receive: to the client page
    const auto picture = call.decoder->decode(unit);
    if (!picture) {
      ++call.undecoded;
      continue;
    }
    ++call.received;
    if (call.received_frames.size() < 400)
      call.received_frames[std::to_string(packet.ssrc) + ":" + std::to_string(packet.timestamp)] =
          video::checksum(*picture);
  }
}

//------------------------------------------------------------------------------
// TS 26.281 clause 4.1.1: H.264 frames of the test pattern, or of mcvideo.live (15 per second unless configured), while
// granted, in RTP by RFC 6184.
void Client::mcvideo_tick(std::uint64_t now) {
  if (mcvideo_key_wait_) mcvideo_key_wait_done({}, false); // past its deadline only
  if (!mcvideo_call_) return;
  mcvideo_timers_tick(now);
  if (!mcvideo_call_) return;
  auto &call = *mcvideo_call_;
  if (!call.granted || !call.remote || !call.remote->video || !call.encoder || now < call.next_frame) return;
  const auto rate = call.encoder->options().frame_rate;
  call.next_frame = now + 1000 / rate;
  const auto timestamp = call.frame * (90000 / rate);
  const auto unit = call.encoder->encode(mcvideo_picture(call.encoder->options(), call.frame), now);
  ++call.frame;
  if (unit.empty()) return;
  for (const auto &payload : video::packetize(unit)) {
    RtpPacket rtp{
        call.remote->video->payload_type, payload.marker, call.sequence++, timestamp, call.video_ssrc, payload.bytes};
    auto bytes = encode_rtp(rtp);
    if (call.local.protected_media) try {
        bytes = mcvideo_protection_.protect_media(bytes, mcvideo_user());
      } catch (const PacketKeyExpired &) {
        // TS 33.180 annex E.6.10: past the PCK's Expiry time the packet is not sent (never in the clear); the call
        // itself is left as it is.
        status_["mcvideo_key_expired_packets"] = status_.value("mcvideo_key_expired_packets", 0ULL) + 1;
        continue;
      }
    call.video->send(bytes, server_target(call.remote->address, call.remote->video->port), call.remote->video->port);
  }
  ++call.sent;
  // The sender's own reconstruction: what a receiver must show for this timestamp.
  if (const auto local = call.reference->decode(unit); local && call.sent_frames.size() < 400)
    call.sent_frames[std::to_string(call.video_ssrc) + ":" + std::to_string(timestamp)] = video::checksum(*local);
}

//------------------------------------------------------------------------------
// Helper: read the call's transmission control, video and audio sockets.
void Client::mcvideo_poll() {
  for (int index = 0; mcvideo_call_ && index < 16; ++index) {
    auto datagram = mcvideo_call_->control->receive();
    if (!datagram) break;
    try {
      mcvideo_control_packet(*datagram);
    } catch (const std::exception &error) {
      event("mcvideo_control_rejected", {{"reason", error.what()}});
    }
  }
  for (int index = 0; mcvideo_call_ && index < 256; ++index) {
    auto datagram = mcvideo_call_->video->receive();
    if (!datagram) break;
    try {
      mcvideo_video_packet(*datagram);
    } catch (const std::exception &error) {
      event("mcvideo_video_rejected", {{"reason", error.what()}});
    }
  }
  for (int index = 0; mcvideo_call_ && index < 64; ++index)
    if (!mcvideo_call_->audio->receive()) break; // the audio component is not played
}

//------------------------------------------------------------------------------
// Helper: publish the MCVideo call's state in the status document.
void Client::mcvideo_call_status() {
  if (!mcvideo_call_) {
    // A finished call's figures stay only in mcvideo_last_call.
    for (const auto *key : {"mcvideo_transmitter",
                            "mcvideo_frames_sent",
                            "mcvideo_frames_received",
                            "mcvideo_sent_frames",
                            "mcvideo_received_frames",
                            "mcvideo_undecoded",
                            "mcvideo_queue_position",
                            "mcvideo_queue_cancellations",
                            "mcvideo_revocations",
                            "mcvideo_reject_cause",
                            "mcvideo_session_uri",
                            "mcvideo_participants",
                            "mcvideo_receiving",
                            "mcvideo_rtp_discarded",
                            "mcvideo_reception_notifications",
                            "mcvideo_reception_ends",
                            "mcvideo_transmitter_ssrcs",
                            "mcvideo_transmit_ssrcs",
                            "mcvideo_reception_reject_cause",
                            "mcvideo_skipped_before_key",
                            "mcvideo_call_type",
                            "mcvideo_peer",
                            "mcvideo_transmission_control",
                            "mcvideo_priority",
                            "mcvideo_video_mode",
                            "mcvideo_ambient_type",
                            "mcvideo_ambient_role",
                            "mcvideo_ambient_release",
                            "mcvideo_group",
                            "mcvideo_calling_functional_alias",
                            "mcvideo_called_functional_alias",
                            "mcvideo_participant_aliases",
                            "mcvideo_timeouts",
                            "mcvideo_tc_state",
                            "mcvideo_rc_state",
                            "mcvideo_call_protected",
                            "mcvideo_security_group"})
      status_.erase(key);
    status_["mcvideo_call_state"] = "idle";
    status_["mcvideo_transmitting"] = false;
  } else {
    const auto &call = *mcvideo_call_;
    status_["mcvideo_call_state"] = call.state;
    status_["mcvideo_call_type"] = call.type;
    status_["mcvideo_group"] = call.group; // the group, or the ad hoc group's identity
    // TS 33.180 clause 5.7: whether the video is protected, and the preconfigured group whose GMK keys an end-to-end
    // protected ad hoc group call (TS 24.281 clauses 22.2.2.1.1 2xx step 3, 22.2.2.1.2 step 8).
    status_["mcvideo_call_protected"] = call.local.protected_media;
    status_["mcvideo_security_group"] = call.security_group;
    status_["mcvideo_video_mode"] = call.video_mode;
    status_["mcvideo_ambient_type"] = call.ambient_type;
    status_["mcvideo_ambient_role"] = call.ambient_role;
    status_["mcvideo_ambient_release"] = call.may_release;
    status_["mcvideo_priority"] = call.priority;
    status_["mcvideo_transmission_control"] = call.local.control != MediaControl::none;
    status_["mcvideo_peer"] = call.peer;
    status_["mcvideo_transmitting"] = call.granted;
    status_["mcvideo_transmitter"] = call.transmitter;
    status_["mcvideo_frames_sent"] = call.sent;
    status_["mcvideo_frames_received"] = call.received;
    status_["mcvideo_sent_frames"] = call.sent_frames;
    status_["mcvideo_received_frames"] = call.received_frames;
    status_["mcvideo_undecoded"] = call.undecoded;
    status_["mcvideo_skipped_before_key"] = call.skipped_before_key;
    status_["mcvideo_queue_position"] = call.queue_position ? Json(*call.queue_position) : Json();
    status_["mcvideo_queue_cancellations"] = call.queue_cancellations;
    status_["mcvideo_revocations"] = call.revocations;
    status_["mcvideo_reject_cause"] = call.revoke_cause;
    status_["mcvideo_session_uri"] = call.session_uri;
    status_["mcvideo_receiving"] = call.receiving;
    status_["mcvideo_rtp_discarded"] = call.rtp_discarded;
    status_["mcvideo_reception_notifications"] = call.reception_notifications;
    status_["mcvideo_reception_ends"] = call.reception_ends;
    // The SSRCs this client transmits with (TS 24.581 clauses 6.2.4.4.6 step 2 and 14.4).
    status_["mcvideo_transmit_ssrcs"] = {{"audio", call.audio_ssrc}, {"video", call.video_ssrc}};
    status_["mcvideo_transmitter_ssrcs"] = {{"audio", call.transmitter_audio_ssrc},
                                            {"video", call.transmitter_video_ssrc}};
    status_["mcvideo_reception_reject_cause"] = call.reception_reject_cause;
    Json participants = Json::object();
    for (const auto &[id, state] : call.participants) participants[id] = state;
    status_["mcvideo_participants"] = participants;
    status_["mcvideo_calling_functional_alias"] = call.calling_alias;
    status_["mcvideo_called_functional_alias"] = call.called_alias;
    status_["mcvideo_participant_aliases"] = call.participant_aliases;
    // TS 24.581 clauses 6.2.4 and 6.2.5: the participant states the timers track, and the timeouts given to the user.
    status_["mcvideo_timeouts"] = call.timeouts;
    if (call.timers) {
      static const char *tc[] = {"U: has no permission to transmit", "U: pending request to transmit",
                                 "U: has permission to transmit",    "U: pending end of transmission",
                                 "U: queued transmission",           "Call releasing"};
      static const char *rc[] = {"U: reception controller",   "U: pending request to receive",
                                 "U: has permission to receive", "U: pending reception release",
                                 "U: terminated",              "Call releasing"};
      status_["mcvideo_tc_state"] = tc[static_cast<int>(call.timers->state())];
      status_["mcvideo_rc_state"] = rc[static_cast<int>(call.timers->reception_state())];
    }
  }
  status_["mcvideo_last_call"] = mcvideo_last_call_;
  // TS 24.281 annex G.14 to G.18: the ad hoc groups' priority states; clause 22.2.7.1: the redirections notified.
  status_["mcvideo_adhoc_groups"] = mcvideo_adhoc_groups_;
  status_["mcvideo_adhoc_redirections"] = mcvideo_adhoc_redirections_;
  status_["mcvideo_adhoc_security_groups"] = mcvideo_adhoc_security_groups_;
  if (live_video_fd_ >= 0) {
    const auto options = mcvideo_encoder_options();
    status_["mcvideo_live"] = {{"width", options.width},
                               {"height", options.height},
                               {"frame_rate", options.frame_rate},
                               {"pictures", live_video_frames_},
                               {"age_ms", live_video_at_ ? Json(monotonic_ms() - live_video_at_) : Json()}};
  }
}

} // namespace mcx
