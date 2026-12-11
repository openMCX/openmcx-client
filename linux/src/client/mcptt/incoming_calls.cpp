//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Incoming SIP requests in the clear: notifications, messages, INFO and the terminating group, private, first-to-answer,
// ambient listening and ad hoc group calls of the MCPTT client, with the hand-over to MCData and MCVideo.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.281 V19.6.0 (Rel-19), TS 24.282 V19.7.0 (Rel-19),
// TS 24.481 V19.3.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19), TS 23.379 V19.11.0 (Rel-19), RFC 3891.

#include "client.hpp"
#include "mcx/refer.hpp"

namespace mcx {

namespace {

//------------------------------------------------------------------------------
// RFC 5621: the body of the given type, the whole body or one part of a multipart/mixed body (a regroup notice
// also carries the MC service information of the request, TS 24.379 clause 16.2.2.4 step 3 d)); null when absent.
const std::string *body_of(const SipMessage &message, std::string_view mime) {
  if (message.content_type.starts_with(mime)) return &message.body;
  for (const auto &part : message.parts)
    if (part.content_type == mime) return &part.body;
  return nullptr;
}

} // namespace

//------------------------------------------------------------------------------
// Helper: dispatch an incoming SIP request (after XML protection checks) from the trusted core: MCVideo and MCData
// requests to their services; NOTIFY for the group key (TS 24.481 clause 6.3.13.2.1, TS 33.180 clause 5.7), the
// configuration, the conference event package (TS 24.379 clause 10.1.3.2) and the affiliation status (clause
// 9.2.1.3); MESSAGE for location, regroup (clause 16.2.1.3), private call
// services, ad hoc alerts (clause 12.1A.1.3) and priority notices; INFO for priority
// (clause 6.2.8.1.13, clause 6.2.8.3.7); INVITE for re-INVITE priority changes and new calls (group: clause
// 10.1.1.2.1.2 and clause 10.1.2.2.1.6); BYE release reasons. Every handler below runs inside this try block, so an
// exception from any of them answers 400.
SipResponse Client::incoming_clear(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  try {
    if (message.source_address != resolve_ipv4(cfg_.at("trusted_core"))) {
      response.status_code = 403;
      return response;
    }
    // TS 24.379 clauses 8.3.1.2 and 8.4.1.2: requests in the pre-established session's dialog.
    if (auto answer = pre_session_request(message)) return *answer;
    // TS 24.282 clauses 9.2.5, 18.3.3.1.2 and 18.3.4.1.2: requests in the MCData pre-established session's dialog.
    if (auto answer = mcdata_pre_request(message)) return *answer;
    // TS 24.281 clauses 15.2.2.4, 22.2.2.2.1 and 22.2.2.2.2: requests in the MCVideo pre-established session's dialog.
    if (auto answer = mcvideo_pre_request(message)) return *answer;
    if (message.method == "MESSAGE") return incoming_clear_message(message);
    if (message.method == "INFO") return incoming_clear_info(message);
    if (message.method == "NOTIFY") return incoming_clear_notify(message);
    if (message.method == "INVITE") return incoming_clear_invite(message);
    if (message.method == "OPTIONS") return response;
    if (message.method == "BYE") return incoming_clear_bye(message);
    response.status_code = 405;
    return response;
  } catch (const std::exception &error) {
    failure(error.what());
    response.status_code = 400;
    return response;
  }
}

//------------------------------------------------------------------------------
// Helper: dispatch a SIP MESSAGE from the trusted core (inside incoming_clear's try block): MCVideo and MCData
// messages to their services, location, regroup (TS 24.379 clause 16.2.1.3), private call
// services, ad hoc alerts (clause 12.1A.1.3) and priority notices.
SipResponse Client::incoming_clear_message(const SipMessage &message) {
  // TS 24.379 clause 14.3.2 and TS 24.281 clause 16.2.2: an MBMS bearer announcement (or MuSiK download) of the
  // MCPTT or the MCVideo participating function (core/mbms.cpp).
  for (const auto service : {MbmsService::Mcptt, MbmsService::Mcvideo}) {
    if (const auto *usage = mbms_usage_body(message, service)) return mbms_message(message, service, *usage, false);
    // TS 24.379 clause 14B.3.2 (TS 24.281 clause 16A.2.2): a 5G MBS session announcement.
    const std::string mbs_mime = mbs_usage_type(service).mime;
    for (const auto &part : message.parts)
      if (part.content_type == mbs_mime) return mbms_message(message, service, part.body, true);
    if (message.content_type == mbs_mime) return mbms_message(message, service, message.body, true);
  }
  // The MCVideo server's alerts (TS 24.281 clause 11.2) and in-call priority INFO (TS 24.281 clause 6.2.8.1.13),
  // before any MCPTT handling parses MCPTT information.
  // TS 24.281 clause 21.2.1.3 and clause 21.2.1.4: an MCVideo regroup notice from the MCVideo server.
  if (mcvideo_enabled() && body_of(message, regroup_mime_of(mcvideo_service))) return mcvideo_regroup_message(message);
  if (mcvideo_enabled() && message.from_uri == mcvideo_service_uri()) {
    if (auto handled = mcvideo_location_incoming(message)) return *handled;
    return mcvideo_message(message);
  }
  if (message.from_uri == service())
    if (auto handled = location_incoming(message)) return *handled;
  if (mcdata_enabled() && message.from_uri == mcdata_service()) {
    if (auto handled = mcdata_location_incoming(message)) return *handled;
    return mcdata_incoming(message);
  }
  // TS 24.379 clause 9.2.1.5: a MESSAGE with 1) the MCPTT ICSI in P-Asserted-Service and 2) an
  // application/vnd.3gpp.mcptt-affiliation-command+xml body: a negotiated-mode affiliation status change request.
  if (get_header(message.headers, "P-Asserted-Service") == mcptt_service.icsi &&
      carries_affiliation_command(mcptt_service, message))
    return affiliation_command_message(mcptt_service, message);
  // TS 24.379 clause 16.2.1.3 and clause 16.2.1.4: the regroup this user's group has been put into.
  if (body_of(message, regroup_mime)) return regroup_message(message);
  const auto info = message_info(message);
  // TS 24.379 clause 6.2.0.1 and 18.1.1.2: a "SIP MESSAGE request for emergency remote floor request trigger for
  // terminating client".
  if (info.service.contains("req-type") && info.service.at("req-type") == "emergency-remote-floor-request-trigger")
    return remote_floor_received(message, info);
  // TS 24.379 clause 17.2.7.1: a "SIP MESSAGE request with notification of ad hoc group call redirection" (clause
  // 6.2.0.1: <forwarding-reason> "migrated"; clause 6.3.3.1.26: the ad hoc group in <mcptt-calling-group-id>, the
  // migrated user's <partner-mcptt-id> and <primary-mcptt-id>): 1) the user is notified (event adhoc_call_redirected,
  // status adhoc_redirections), 2) the 200 (OK).
  if (const auto reason = info.service.find("forwarding-reason");
      reason != info.service.end() && reason->second == "migrated" && !info.service.contains("request-type")) {
    // Step 2) is unconditional: the request comes from the trusted core (incoming_clear), whatever its From.
    SipResponse response;
    response.status_code = 200;
    Json entry{{"group", info.calling_group},
               {"partner_id", info.partner_mcvideo_id},
               {"primary_id", info.primary_mcvideo_id},
               {"in_call", call_type_ == "adhoc" && call_group_ == info.calling_group}};
    adhoc_redirections_.push_back(entry);
    event("adhoc_call_redirected", entry);
    return response;
  }
  if (info.service.contains("request-type") || info.service.contains("response-type"))
    return private_service_received(message, info);
  // TS 24.379 clause 12.1A.1.6: the "SIP MESSAGE request for participant criteria modification response for ad hoc
  // group emergency alert": 1) the ad hoc group identity (<mcptt-calling-group-id>) and the criteria are stored, 2)
  // shown (status adhoc_alert_criteria, event), 3) answered 200 (OK).
  if (const auto resp = info.service.find("resp-type");
      resp != info.service.end() && resp->second == "ad-hoc-emergency-alert-participant-criteria-modification") {
    SipResponse response;
    response.status_code = 200;
    if (!info.calling_group.empty()) own_alert_group_ = info.calling_group;
    status_["adhoc_alert_criteria"] = {{"group", info.calling_group}, {"criteria", info.participant_criteria}};
    event("adhoc_alert_criteria_modified", status_["adhoc_alert_criteria"]);
    return response;
  }
  // TS 24.379 clause 12.1A.1.3: alert notification (or the receipt of our own alert).
  if (info.adhoc_alert) return adhoc_alert_message(message, info);
  return priority_notice(message);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 21.2.1.3 and clause 21.2.1.4: an MCVideo regroup notice from the MCVideo server.
SipResponse Client::mcvideo_regroup_message(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  if (message.from_uri != mcvideo_service_uri() || asserted_identity(message) != mcvideo_service_uri()) {
    response.status_code = 403;
    return response;
  }
  Regroup regroup;
  try {
    regroup = parse_regroup(*body_of(message, regroup_mime_of(mcvideo_service)), mcvideo_service);
  } catch (const std::exception &) {
    response.status_code = 403;
    return response;
  }
  schedule([this, regroup] { mcvideo_regroup_notified(regroup); });
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 16.2.1.3 and clause 16.2.1.4: the regroup this user's group has been put into.
SipResponse Client::regroup_message(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  Regroup regroup;
  try {
    regroup = parse_regroup(*body_of(message, regroup_mime));
  } catch (const std::exception &) {
    response.status_code = 403;
    return response;
  }
  // The participating function sends the notice; its P-Asserted-Identity is its own on a creation (TS 24.379 clause
  // 16.2.2.4 step 3f) but copied from the function that removed the regroup on a removal (clause 16.2.2.5 step 3f).
  if (message.from_uri != service() || (regroup.action != "remove" && asserted_identity(message) != service())) {
    response.status_code = 403;
    return response;
  }
  schedule([this, regroup] { regroup_notified(regroup); });
  return response;
}

//------------------------------------------------------------------------------
// Helper: a private call service request or response (call-back, TS 24.379 clause 11.1.5.2.2; transfer, clause
// 11.1.8.2.2) relayed by the MCPTT server, handled by service_message.
SipResponse Client::private_service_received(const SipMessage &message, const McpttInfo &info) {
  SipResponse response;
  response.status_code = 200;
  if (message.from_uri != service() || asserted_identity(message) != service()) {
    response.status_code = 403;
    return response;
  }
  if (info.request_uri != user() || info.calling_user.empty()) {
    response.status_code = 403;
    return response;
  }
  // TS 24.379 annex F.1.3 (clause 6.3.2.6 1) c) i)): the <forwarding-target-is-functional-alias> of a forwarding
  // request (xs:boolean), which the MCPTT-Info codec does not keep, read from the body (clause 11.1.1.2.1.1 14C) b) v),
  // c) v), e) ii) F); clause 11.1.1.2.2.1 8) c) ii) E) V), F) V), G) VI)).
  auto received = info;
  if (const auto body = body_of(message, mcptt_mime)) {
    auto value = std::string(client_rules::xml_element_content(*body, "forwarding-target-is-functional-alias"));
    std::erase_if(value, [](unsigned char c) { return std::isspace(c); });
    if (value == "true" || value == "1")
      received.service["forwarding-target-is-functional-alias"] = "true";
    else if (value == "false" || value == "0")
      received.service["forwarding-target-is-functional-alias"] = "false";
  }
  schedule([this, info = std::move(received)] { service_message(info); });
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1A.1.3: alert notification (or the receipt of our own alert).
SipResponse Client::adhoc_alert_message(const SipMessage &message, const McpttInfo &info) {
  SipResponse response;
  response.status_code = 200;
  if (message.from_uri != service() || asserted_identity(message) != service()) {
    response.status_code = 403;
    return response;
  }
  if (info.request_uri != user() || info.calling_group.empty()) {
    response.status_code = 403;
    return response;
  }
  if (info.adhoc_alert_received == true) {
    if (info.client_id != client_id()) {
      response.status_code = 403;
      return response;
    }
    // TS 24.379 clause 12.1A.1.3: the receipt of this user's alert, or of its cancellation (clause 12.1A.1.2),
    // which ends the alert.
    if (*info.adhoc_alert) {
      if (ah_mea_ == 2) ah_mea_ = 3;
      own_alert_group_ = info.calling_group;
    } else if (ah_mea_ == 4) {
      ah_mea_ = 1;
      own_alert_group_.clear();
      // TS 24.379 annex G.1: "MCPTT adhoc emergency alert cancelled (by initiator)" clears the MCPTT emergency state.
      emergency_state_ = false;
    }
  } else if (*info.adhoc_alert) {
    received_adhoc_alerts_[info.calling_group] = {{"initiator", info.calling_user},
                                                  {"criteria", info.participant_criteria}};
  } else {
    received_adhoc_alerts_.erase(info.calling_group);
    // TS 24.379 clause 12.1A.1.3 2) b): a cancellation whose <originated-by> is this user's MCPTT ID (this user's alert
    // cancelled by an authorised user, NOTE 2): "AH-MEA 1: no-adhoc-alert".
    if (!info.originated_by.empty() && info.originated_by == user() && ah_mea_ != 1) {
      ah_mea_ = 1;
      own_alert_group_.clear();
      event("own_adhoc_alert_cancelled", {{"group", info.calling_group}, {"from", info.calling_user}});
    }
  }
  event("adhoc_alert_notification", {{"group", info.calling_group}, {"active", *info.adhoc_alert}});
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.3 (an emergency alert or call notification, as a MESSAGE) and clause 6.2.8.1.13 (an
// INFO in the group call's dialog): the alert, emergency and imminent peril state of the selected group.
SipResponse Client::priority_notice(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  // TS 24.379 clause 6.2.8.1.13: an INFO in the group call's dialog (From: the dialog's remote party) with the
  // mcptt-info of clause 6.3.3.1.18 3) (only the priority indications, no <mcptt-request-uri> nor group) is about the
  // call's group; a MESSAGE comes from the participating function's PSI. A call over the pre-established session takes
  // the session's dialog for its own (clause 10.1.2.2.2.1 p8, pre_session_info).
  const bool in_call_info = message.method == "INFO";
  const bool call_dialog =
      message.dialog_id == dialog_ ||
      (call_over_pre_session() && pre_session_ && message.dialog_id == pre_session_->dialog);
  if (in_call_info ? (!call_dialog || get_header(message.headers, "Info-Package") != "g.3gpp.mcptt-info")
                   : (message.from_uri != service() || asserted_identity(message) != service())) {
    response.status_code = 403;
    return response;
  }
  auto info = message_info(message);
  if (in_call_info) {
    if (info.calling_group.empty()) info.calling_group = selected_priority_ ? call_group_ : group();
    if (info.request_uri.empty()) info.request_uri = user();
  }
  // The selected group's notices update the live state, or, during a call on a monitored group, that call's; the
  // selected group's then waits in selected_priority_, and other monitored groups keep their own.
  const bool monitored_call = selected_priority_.has_value();
  const bool live = info.calling_group == (monitored_call ? call_group_ : group());
  const bool waiting = !live && monitored_call && info.calling_group == group();
  const bool other = !live && !waiting && monitoring(info.calling_group);
  // TS 24.379 clauses 12.1.1.1 and 12.1.1.2: the receipt of this client's own alert request sent to a group that is
  // neither the selected nor a monitored one (the <EmergencyAlert> "DedicatedGroup" of clause 12.1.1.1 4) a) i) A)).
  const bool own_receipt_elsewhere = !live && !waiting && !other && info.alert_received == true &&
                                     info.client_id == client_id() && !alert_pending_group_.empty() &&
                                     info.calling_group == alert_pending_group_;
  if (info.request_uri != user() || (!live && !waiting && !other && !own_receipt_elsewhere)) {
    response.status_code = 403;
    return response;
  }
  // TS 24.379 clause 6.3.3.3 (its last list) and annex F.1.3 n): the controlling function's SIP INFO request in the
  // dialog of a group call that went ahead without all required members (2xx with warning 111), with a
  // <non-acknowledged-user> element for each "of the invited members that have not sent a SIP 200 (OK) response":
  // answered 200 (OK) and shown to the user. It carries no priority indication and changes no group state.
  if (in_call_info && !info.non_acknowledged_users.empty()) {
    if (!status_.contains("acknowledged_call") || !status_["acknowledged_call"].is_object())
      status_["acknowledged_call"] = Json::object();
    status_["acknowledged_call"]["non_acknowledged_users"] = info.non_acknowledged_users;
    event("non_acknowledged_users", {{"group", info.calling_group}, {"users", info.non_acknowledged_users}});
    return response;
  }
  if (info.broadcast == true) {
    response.status_code = 488;
    return response;
  }
  if ((info.alert_received == true || info.emergency_received == true) && info.client_id != client_id()) {
    response.status_code = 403;
    return response;
  }
  // TS 24.379 clause 10.1.6.2.2: a cancellation of the group's in-progress imminent peril state (a MESSAGE with
  // <imminentperil-ind> "false"): a) shown to the user with the group and the cancelling user (event and status
  // imminent_cancel_notification), b) the state "MIG 1: no-imminent-peril"; the 200 (OK) answers it.
  if (message.method == "MESSAGE" && info.imminent_peril == false && info.emergency != true) {
    imminent_group_states_[info.calling_group] = "MIG 1: no-imminent-peril";
    status_["imminent_cancel_notification"] = {{"group", info.calling_group}, {"from", info.calling_user}};
    event("imminent_cancel_notification", status_["imminent_cancel_notification"]);
  } else if (info.imminent_peril == true && info.emergency != true) {
    imminent_group_states_[info.calling_group] = "MIG 2: in-progress";
  }
  // TS 24.379 clause 12.1.1.2: the receipt completes the pending alert request of its group, whichever state the
  // group's notices update.
  // The receipt of an in-progress emergency group state cancellation sent with this user's alert cancellation (clause
  // 12.1.1.5 6), 2) and 3); <emergency-ind-rcvd>) completes the alert cancellation ("MEA 4") as well.
  if ((info.alert_received == true || (info.emergency_received == true && alert_pending_ == "cancel")) && info.alert &&
      info.calling_group == alert_pending_group_)
    alert_pending_.clear();
  // TS 24.379 clause 6.2.8.1.13 (an INFO in the dialog of this client's priority group call): 2) a) with the alert
  // "MEA 2: emergency-alert-confirm-pending" (a 2xx with warning 149, clause 6.2.8.1.4 1) b)), and 4) with "MEA 4:
  // Emergency-alert-cancel-pending" (a cancel without <originated-by>, clause 6.2.8.1.3): <alert-ind> "true" sets "MEA
  // 3: emergency-alert-initiated", "false" "MEA 1: no-alert".
  bool settled = false;
  if (in_call_info && info.alert && (alert_pending_ == "call" || alert_pending_ == "cancel")) {
    own_alert_initiated_ = *info.alert;
    if (*info.alert)
      alerts_.insert(user());
    else
      alerts_.erase(user());
    alert_pending_.clear();
    settled = true;
  }
  // TS 24.379 annex G.5 with clause 12.1.1.3 1) and 2) b): a notice never starts this client's own alert, even one in
  // this user's name; only a cancellation naming this user (or the receipt of its own cancel) ends it ("MEA 1").
  // TS 24.379 clause 12.1.1.3 2) b) with annex G.1: a cancellation whose <originated-by> is this user's MCPTT ID, sent
  // by another (authorised) user, sets "MEA 1: no-alert" and clears the MCPTT emergency state; the user is told
  // (2) a): the group, the originator and the cancelling user).
  // TS 24.379 clause 12.1.1.5 2) and 3): the controlling function's receipt of an in-progress emergency group state
  // cancellation (<emergency-ind-rcvd> "true", clause 12.1.3.3 2) h) to j)) carries the <alert-ind> of the alert
  // cancellation sent with it, without <alert-ind-rcvd>: it is this client's receipt as much as one with
  // <alert-ind-rcvd> (clauses 12.1.3.1 4) b) v), 12.1.3.2 2) h)).
  if (!settled && info.alert && (info.calling_group == group() || info.calling_group == alert_pending_group_)) {
    const bool receipt = info.alert_received == true || info.emergency_received == true;
    const auto effect = client_rules::alert_notice_effect(own_alert_initiated_, info.alert, info.emergency, receipt,
                                                          info.originated_by, info.calling_user, user());
    own_alert_initiated_ = effect.own_alert;
    if (effect.clear_emergency && emergency_state_) {
      emergency_state_ = false;
      event("emergency_state_cleared", {{"by", effect.cancelled_by_other ? "authorised-user" : "initiator"}});
    }
    if (effect.cancelled_by_other) {
      status_["own_alert_cancelled"] = {
          {"group", info.calling_group}, {"originator", info.originated_by}, {"from", info.calling_user}};
      event("own_alert_cancelled", status_["own_alert_cancelled"]);
    }
  }
  if (own_receipt_elsewhere) return response; // no group state of this client's to update
  if (!live) {
    auto &state = waiting ? *selected_priority_ : monitored_state_[info.calling_group];
    priority_into(state, info, message_location(message));
    event("monitored_priority", {{"group", info.calling_group}, {"state", state}});
    return response;
  }
  update_priority(info, message_location(message));
  // TS 24.379 clause 12.1.1.3 4) c) (and 2) c) ii), with <alert-ind> "false"): a notification with <emergency-ind>
  // "false" sets "MEGC 1: emergency-gc-capable".
  if (message.method == "MESSAGE" && info.emergency == false) emergency_call_granted_ = false;
  if (message.method == "INFO")
    status_["priority_corrections_received"] = status_.value("priority_corrections_received", 0u) + 1;
  return response;
}

//------------------------------------------------------------------------------
// Helper: dispatch a SIP INFO from the trusted core (inside incoming_clear's try block): MCVideo in-call INFO,
// private call priority (TS 24.379 clause 6.2.8.3.7), MCData release and priority (TS 24.282 clause 13.2.4.2,
// clause 6.2.8.1.13) and group call priority (TS 24.379 clause 6.2.8.1.13).
SipResponse Client::incoming_clear_info(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  if (mcvideo_call_ && !message.dialog_id.empty() && message.dialog_id == mcvideo_call_->dialog)
    return mcvideo_call_info(message);
  // TS 24.379 clause 6.2.8.3.7: the controlling function confirms or corrects alert state.
  if (call_type_ == "private") return private_priority_info(message);
  if (mcdata_enabled() && get_header(message.headers, "Info-Package") == mcdata::com_release_package) {
    // TS 24.282 clause 13.2.4.2 and clause 13.2.6.2.2: the release of a communication over the media plane.
    if (asserted_identity(message) != mcdata_service() || message.dialog_id.empty() ||
        (message.dialog_id != mcdata_media_dialog_ && message.dialog_id != ipcon_dialog_)) {
      response.status_code = 403;
      return response;
    }
    return mcdata_com_release_received(message);
  }
  // TS 24.282 clause 6.2.8.1.13 (group) names the package g.3gpp.mcdata-info, as the controlling function sends it
  // (clause 6.3.7.1.10 2)); clause 6.2.8.3.7 (one-to-one) writes g.3gpp.mcdatainfo (SPEC_DEFECTS_24282 D-137): both.
  if (const auto package = get_header(message.headers, "Info-Package");
      mcdata_enabled() && message.from_uri == mcdata_service() &&
      (package == "g.3gpp.mcdata-info" || package == "g.3gpp.mcdatainfo")) {
    // TS 24.282 clauses 6.2.8.1.13 and 6.2.8.3.7: the controlling function corrects the priority of this session.
    if (asserted_identity(message) != mcdata_service() || message.dialog_id != mcdata_media_dialog_ ||
        mcdata_media_dialog_.empty()) {
      response.status_code = 403;
      return response;
    }
    auto parts = message.parts.empty() ? parse_body_parts(message.content_type, message.body) : message.parts;
    for (const auto &part : parts)
      if (part.content_type == mcdata::info_mime) mcdata_priority_info(mcdata::parse_info(part.body));
    return response;
  }
  return priority_notice(message);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 6.2.8.1.13: an INFO in the MCVideo call's dialog, with TS 24.281 clause 13.2.2.4 for the
// <video-push-url> of a one-to-server video push.
SipResponse Client::mcvideo_call_info(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  const auto info = message_info(message, mcvideo_service);
  // TS 24.281 clause 13.2.2.4: a <video-push-url> in the g.3gpp.mcvideo-info package is stored.
  if (!info.video_push_url.empty() && mcvideo_call_->video_mode == "one-to-server video push" &&
      get_header(message.headers, "Info-Package") == "g.3gpp.mcvideo-info") {
    mcvideo_push_url_ = info.video_push_url;
    status_["mcvideo_push_url"] = mcvideo_push_url_;
    event("mcvideo_push_url", {{"url", mcvideo_push_url_}});
    return response;
  }
  // TS 24.281 clause 10.2.2.2.1 (and 10.2.2.2.4, 10.2.2.2.5): an INFO in a private call's dialog with the
  // g.3gpp.mcvideo-info package and one or more of <alert-ind>, <imminentperil-ind> and <emergency-ind> follows clause
  // 6.2.8.3.7; it is answered 200 (OK) (TS 24.229, RFC 6086 section 4.2.2).
  if (mcvideo_call_->type == "private" && get_header(message.headers, "Info-Package") == "g.3gpp.mcvideo-info" &&
      (info.alert || info.emergency || info.imminent_peril))
    mcvideo_private_alert_info(info);
  // TS 24.281 clause 6.2.8.1.13: the same INFO in the dialog of a priority group call (prearranged or chat).
  if ((mcvideo_call_->type == "prearranged" || mcvideo_call_->type == "chat") &&
      get_header(message.headers, "Info-Package") == "g.3gpp.mcvideo-info" &&
      (info.alert || info.emergency || info.imminent_peril))
    mcvideo_group_priority_info(info);
  mcvideo_note_call_priority(info);
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.3.7: the controlling function confirms or corrects alert state.
SipResponse Client::private_priority_info(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  // The INFO comes in the call's dialog (from the trusted core, incoming_clear); its From is the dialog's remote party,
  // not necessarily the server's PSI. TS 24.379 clause 6.3.3.1.18 3): its mcptt-info carries only <emergency-ind>,
  // <alert-ind> and <imminentperil-ind> (no <mcptt-request-uri>); RFC 6086 section 4.2.2: answered 200 (OK).
  if (message.dialog_id != dialog_ || get_header(message.headers, "Info-Package") != "g.3gpp.mcptt-info") {
    response.status_code = 403;
    return response;
  }
  const auto info = message_info(message);
  if (info.alert && (mpea_ == 2 || mpea_ == 4)) {
    mpea_ = *info.alert ? 3 : 1;
    if (*info.alert)
      private_alerts_.insert(user());
    else
      private_alerts_.erase(user());
  }
  status_["priority_corrections_received"] = status_.value("priority_corrections_received", 0u) + 1;
  return response;
}

//------------------------------------------------------------------------------
// Helper: dispatch a SIP NOTIFY from the trusted core (inside incoming_clear's try block): group documents, the
// configuration, the group key (TS 24.481 clause 6.3.13.2.1, TS 33.180 clause 5.7), the conference event package
// (TS 24.379 clause 10.1.3.2), MCData and MCVideo subscriptions and the affiliation status (clause 9.2.1.3).
SipResponse Client::incoming_clear_notify(const SipMessage &message) {
  // RFC 6665 section 4.1.2.3: a subscription the log-off ended gets "a final NOTIFY request", with or without state
  // ("subscribers need to be prepared to receive final NOTIFY requests both with and without state"): accepted until
  // the one that terminates it.
  if (!message.dialog_id.empty() && ending_subscriptions_.contains(message.dialog_id)) {
    if (get_header(message.headers, "Subscription-State").starts_with("terminated"))
      ending_subscriptions_.erase(message.dialog_id);
    SipResponse ok;
    ok.status_code = 200;
    return ok;
  }
  // TS 24.229 clause 5.1.1.3: this client's own reg event subscription. A reg NOTIFY on any other dialog (that of an
  // earlier process at this address, whose log-off left it with the S-CSCF) changes nothing: 481 (RFC 6665 section
  // 4.1.3), which also ends that subscription at the notifier (section 4.2.2).
  switch (client_rules::classify_reg_notify(get_header(message.headers, "Event"), message.dialog_id,
                                            reg_subscription_)) {
  case client_rules::RegNotify::current:
    return reg_notify(message);
  case client_rules::RegNotify::unknown: {
    event("reg_notify_rejected", {{"reason", "no subscription"}, {"call_id", message.call_id}});
    SipResponse unknown;
    unknown.status_code = 481;
    return unknown;
  }
  case client_rules::RegNotify::other_package:
    break;
  }
  if (get_header(message.headers, "Event") == "xcap-diff")
    if (auto handled = group_document_notify(message)) return *handled;
  if (get_header(message.headers, "Event") == "xcap-diff" && !config_subscription_.empty() &&
      message.dialog_id == config_subscription_) {
    SipResponse response;
    response.status_code = 200;
    // TS 24.481 clause 6.3.13.2.1 / TS 24.484 clause 6.3.13.2.2: the NOTIFY is handled "according to IETF RFC 5875";
    // it is accepted by its subscription's dialog (RFC 6665 section 4.1.3) over the SA or TLS session the UE requires
    // (TS 24.229 clause 5.1.2A.2). No P-Asserted-Identity is checked: no text asks the notifier for one (TS 24.229
    // table A.63 item 17B: n/a for an AS acting as terminating UA) and nothing in the network inserts one.
    schedule([this] { configuration_notified(); });
    // RFC 6665 section 4.1.3: on Subscription-State "terminated" the subscriber "MUST consider the subscription
    // terminated"; its documents are read as any NOTIFY's.
    if (get_header(message.headers, "Subscription-State").starts_with("terminated"))
      configuration_subscription_ended(std::string(get_header(message.headers, "Subscription-State")));
    return response;
  }
  if (mcvideo_enabled() && mcvideo_key_dialog(message.dialog_id))
    return mcvideo_key_notify(message);
  if (get_header(message.headers, "Event") == "xcap-diff") return group_key_notify(message);

  // The MCVideo call's own conference subscription (TS 24.281 clause 9.2.3).
  if (mcvideo_call_ && !message.dialog_id.empty() && message.dialog_id == mcvideo_call_->conference_subscription)
    return mcvideo_conference_notify(message);
  if (mcvideo_retired_subscriptions_.contains(message.dialog_id) &&
      asserted_identity(message) == mcvideo_service_uri()) {
    if (get_header(message.headers, "Subscription-State").starts_with("terminated"))
      mcvideo_retired_subscriptions_.erase(message.dialog_id);
    SipResponse ok;
    ok.status_code = 200;
    return ok;
  }
  // TS 24.282 clause 25.2: the MCData group session's conference event subscription.
  if (mcdata_enabled() && !message.dialog_id.empty() && message.dialog_id == mcdata_conference_dialog_)
    return mcdata_conference_notify(message);
  // TS 24.379 clause 9A.2.1.3: this user's functional alias status.
  if (!message.dialog_id.empty() && message.dialog_id == alias_status_dialog_) return alias_status_notify(message);
  // TS 24.379 clause 9A.2.1.3 step 2a: the users of a functional alias.
  if (!message.dialog_id.empty() && alias_user_dialogs_.contains(message.dialog_id))
    return alias_users_notify(message);
  if (get_header(message.headers, "Event") == "conference") return conference_notify(message);

  // TS 24.282 clause 22.2.1.3: this user's MCData functional alias status.
  if (mcdata_enabled() && !message.dialog_id.empty() && message.dialog_id == mcdata_alias_dialog_)
    return mcdata_alias_notify(message);
  if (mcdata_enabled() && !message.dialog_id.empty() &&
      (message.dialog_id == mcdata_subscription_ || message.dialog_id == mcdata_fetch_))
    return mcdata_affiliation_notify(message);
  // TS 24.282 clauses 7.2.4, 8.2.3 and 8.2.7: the settings subscription, those to other users' affiliation and to
  // group dynamic data.
  if (mcdata_enabled() && !message.dialog_id.empty() && mcdata_extra_subscriptions_.contains(message.dialog_id))
    return mcdata_extra_notify(message);
  if (mcvideo_enabled() && !message.dialog_id.empty() && message.dialog_id == mcvideo_subscription_)
    return mcvideo_affiliation_notify(message);
  // TS 24.281 clauses 7.2.4 and 8.2.1.3: the settings subscription and those to other users' affiliation.
  if (mcvideo_enabled() && !message.dialog_id.empty() &&
      mcvideo_procedures_.extra_subscriptions.contains(message.dialog_id))
    return extra_notify(mcvideo_service, message);
  if (mcvideo_enabled() && !message.dialog_id.empty() && mcvideo_alias_dialogs_.contains(message.dialog_id))
    return mcvideo_alias_notify(message);
  // TS 24.379 clauses 7.2.4, 9.2.1.3 and 9.2.1.6: the MCPTT settings subscription, those to other users' affiliation
  // and to group dynamic data (core/settings_affiliation.cpp).
  if (!message.dialog_id.empty() && mcptt_procedures_.extra_subscriptions.contains(message.dialog_id))
    return extra_notify(mcptt_service, message);
  return affiliation_notify(message);
}

//------------------------------------------------------------------------------
// TS 24.481 clause 6.3.13.2.1 and TS 33.180 clause 5.7: a group key notification (xcap-diff) on a key
// subscription: keep the GMK of its group (the selected group's, or one of update_key_subscriptions); the GMK of the
// group whose key the media uses now (that of the call's group during a call, else the selected group's) is
// selected (TS 33.180 clauses 7.3.4, 7.3.5, 7.3.11 and 7.3.12). The selected group's terminated subscription forgets
// its key.
SipResponse Client::group_key_notify(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  auto found = key_subscriptions_.find(message.dialog_id);
  // RFC 6665 section 4.1.3: a NOTIFY that matches no subscription: "MUST return a 481 (Subscription does not exist)
  // response" (the final NOTIFY of a subscription the subscriber ended is accepted, section 4.1.2.3).
  if (found == key_subscriptions_.end()) {
    event("group_key_notify_rejected", {{"reason", "no subscription"}, {"from_uri", message.from_uri}});
    response.status_code = 481;
    return response;
  }
  // TS 24.481 clause 6.3.13.2.1 / TS 24.484 clause 6.3.13.2.2: the NOTIFY is handled "according to IETF RFC 5875";
  // it is accepted by its subscription's dialog (RFC 6665 section 4.1.3) over the SA or TLS session the UE requires
  // (TS 24.229 clause 5.1.2A.2). No P-Asserted-Identity is checked: no text asks the notifier for one (TS 24.229
  // table A.63 item 17B: n/a for an AS acting as terminating UA) and nothing in the network inserts one.
  if (get_header(message.headers, "Subscription-State").starts_with("terminated")) {
    if (message.dialog_id == key_subscription_) {
      protection_.clear_group();
      status_["protected_ready"] = false;
      talking_ = requesting_ = false;
      transmit_.clear();
      if (!dialog_.empty()) schedule([this] { sip_.bye(dialog_); });
    }
    if (const auto extra = extra_key_subscriptions_.find(found->second);
        extra != extra_key_subscriptions_.end() && extra->second == message.dialog_id) {
      extra_key_refresh_at_.erase(message.dialog_id);
      extra_key_subscriptions_.erase(extra);
      // A broadcast group's GMK is asked for again only by its next invitation.
      broadcast_key_groups_.erase(found->second);
      schedule([this, group = found->second] { call_key_wait_done(group, false); });
    }
    key_subscriptions_.erase(found);
    return response;
  }
  const auto key_group = found->second;
  const bool selected = message.dialog_id == key_subscription_;
  if (selected && key_group != key_group_of(group())) return response;
  if (!keys_ || message.content_type != "application/xcap-diff+xml") {
    response.status_code = 400;
    return response;
  }
  auto document = keying::parse_gktp_xcap_diff(message.body, key_group, xcap_root());
  auto key = keys_->open_group(gms_identity(), key_group, document);

  // The GMK also protects MCData payloads for its MC group IDs (TS 33.180 clause 8.4).
  group_keys_[key.csb_id] = key;
  // With the keys of several groups held, expired keys (annex E.6.10) go first, so that the bound of 16 keeps the
  // usable ones.
  const auto now = static_cast<std::uint64_t>(std::time(nullptr));
  std::erase_if(group_keys_, [now](const auto &entry) {
    const auto &properties = entry.second.properties;
    return properties && properties->expiry_unix_seconds != 0 && properties->expiry_unix_seconds <= now;
  });
  while (group_keys_.size() > 16) group_keys_.erase(group_keys_.begin());
  const auto in_use = call_key_group_of(call_group_.empty() ? group() : call_group_);
  if (key_group == in_use) protection_.set_group(key);
  status_["group_key_notifications"] = status_.value("group_key_notifications", 0ULL) + 1;
  if (selected) {
    status_["group_key_id"] = key.csb_id;
    status_["protected_ready"] = true;
    if (desired_affiliation_ && !affiliated_) schedule([this] { affiliate(); });
  }
  event("group_key_installed", {{"group_id", key_group}, {"key_id", key.csb_id}, {"selected", key_group == in_use}});
  // TS 33.180 clauses 7.3.4 and 7.3.5: the broadcast hierarchy call that waited for this group's GMK is answered.
  if (call_key_wait_ && call_key_wait_->key_group == key_group)
    schedule([this, key_group] { call_key_wait_done(key_group, true); });
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.3.2: a conference event package NOTIFY for the active group call (participants and
// state), or the final NOTIFY of a retired conference subscription.
SipResponse Client::conference_notify(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  // RFC 6665 section 4.1.3: the subscription of an ended call lasts until the notifier terminates it, so its
  // NOTIFYs (a roster sent as the call was released) are accepted, and the final one ends it.
  const auto retired = retired_conferences_.find(message.dialog_id);
  if (retired != retired_conferences_.end()) {
    if (asserted_identity(message) != service() ||
        (!conference_service_from(message.from_uri) && message.from_uri != retired->second)) {
      response.status_code = 403;
      return response;
    }
    if (get_header(message.headers, "Subscription-State").starts_with("terminated"))
      retired_conferences_.erase(retired);
    return response;
  }
  // RFC 6665 section 4.1.3: a NOTIFY that matches no subscription.
  if (message.dialog_id != conference_subscription_) {
    event("conference_notify_rejected", {{"reason", "no subscription"}, {"from_uri", message.from_uri}});
    response.status_code = 481;
    return response;
  }
  if ((!conference_service_from(message.from_uri) && message.from_uri != session_uri_) ||
      asserted_identity(message) != service()) {
    status_["conference_wait_reason"] = "NOTIFY identity rejected";
    event("conference_notify_rejected",
          {{"reason", "identity"}, {"from_uri", message.from_uri}, {"session_uri", session_uri_}});
    response.status_code = 403;
    return response;
  }
  const auto info = message_info(message);
  if (info.request_uri != user() || info.calling_group != active_group()) {
    response.status_code = 403;
    return response;
  }
  const auto part = std::find_if(message.parts.begin(), message.parts.end(), [](const auto &candidate) {
    return candidate.content_type == "application/conference-info+xml";
  });
  if (part == message.parts.end()) {
    response.status_code = 400;
    return response;
  }
  const auto conference = parse_conference_info(part->body);
  if (conference.group_id != active_group() ||
      (!conference.session_uri.empty() && conference.session_uri != session_uri_)) {
    response.status_code = 403;
    return response;
  }
  // RFC 4575 sections 4.6 and 5.6 (TS 24.379 clause 10.1.3.4.1: "according to IETF RFC 4575"): a full document
  // replaces the participants; a partial one applies on top of them (a user "deleted" or disconnected leaves), only
  // with the next version: after a gap the current state is fetched again by refreshing the subscription.
  const bool partial = !conference.full && !conference.deleted;
  if (partial && (!conference_version_ || conference.version != *conference_version_ + 1)) {
    if (!conference_version_ || conference.version > *conference_version_) {
      event("conference_version_gap", {{"version", conference.version}});
      sip_.request_in_dialog(conference_subscription_, "SUBSCRIBE", {}, {},
                             {{"Event", "conference"}, {"Expires", "4294967295"},
                              {"Accept", "application/conference-info+xml"}});
    }
  } else if (!conference_version_ || conference.version > *conference_version_) {
    conference_version_ = conference.version;
    status_["conference_version"] = conference.version;
    if (!partial) conference_members_.clear();
    for (const auto &member : conference.users)
      if (member.state == "deleted" || member.status == "disconnected")
        conference_members_.erase(member.user_id);
      else
        conference_members_[member.user_id] = member.status;
    status_["conference_participants"] = Json::array();
    for (const auto &[id, endpoint] : conference_members_)
      if (endpoint == "connected") status_["conference_participants"].push_back(id);
  }
  if (get_header(message.headers, "Subscription-State").starts_with("terminated")) {
    conference_subscription_.clear();
    status_["conference_active"] = false;
  } else {
    status_["conference_active"] = true;
    status_["conference_wait_reason"] = "";
  }
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.3: the affiliation status of this client for the selected group, from the MCPTT
// server's presence NOTIFY.
SipResponse Client::affiliation_notify(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  if (message.dialog_id != subscription_ || message.from_uri != service() || asserted_identity(message) != service()) {
    response.status_code = 403;
    return response;
  }
  auto substate = get_header(message.headers, "Subscription-State");
  if (!substate.starts_with("active")) {
    // The subscription ended: this client no longer learns its affiliation status, which stays as last notified (the
    // server keeps the affiliations, clause 9.2.2.2.4), unless the server ended it for want of the resource (RFC 6665
    // section 4.1.3, "noresource" or "rejected": the service authorisation ended).
    if (substate.find("reason=noresource") != std::string_view::npos ||
        substate.find("reason=rejected") != std::string_view::npos)
      affiliated_ = false;
    if (substate.starts_with("terminated")) {
      subscription_.clear();
      event("affiliation_subscription_ended", {{"state", std::string(substate)}});
    }
    response.status_code = 200;
    return response;
  }
  if (get_header(message.headers, "Event") != "presence") {
    response.status_code = 489;
    return response;
  }
  // TS 24.379 clause 9.3.1.2: one tuple per client of the user; this client's is read (none: no group).
  auto affiliation = parse_affiliation(message.body, client_id());
  if (affiliation.user_id != user()) throw std::runtime_error("notification identity mismatch");
  affiliated_ = false;
  affiliation_statuses_ = Json::object();
  for (size_t index = 0; index < affiliation.groups.size(); index++) {
    auto state = index < affiliation.statuses.size() ? affiliation.statuses[index] : std::string{};
    if (state.empty()) state = "affiliated"; // the "status" attribute is optional (clause 9.3.1.2)
    affiliation_statuses_[affiliation.groups[index]] = state;
    if (affiliation.groups[index] == group() && client_rules::counts_as_affiliated(state)) affiliated_ = true;
  }
  event("affiliation_status", {{"affiliated", affiliated_}});
  // TS 24.379 clause 10.1.1.2.1.1 p5 3): the NOTIFY for the affiliation a remotely initiated call refused 403 "120"
  // asked for (its <p-id>, clause 9.3.1.2): A) whether the user is affiliated to the targeted group decides B) or 4).
  if (remote_call_affiliation_ && !affiliation.publication_id.empty()) {
    const auto targeted = remote_call_affiliation_->group;
    // A group left out of the per-user affiliation information is not affiliated (clause 9.3.1.2 7)).
    remote_call_affiliation_outcome(affiliation.publication_id, true,
                                    affiliation_statuses_.contains(targeted) &&
                                        client_rules::counts_as_affiliated(affiliation_statuses_.value(targeted, "")));
  }
  // TS 24.379 clause 10.1.4.2.2 step 1 c): the NOTIFY for the affiliation a remote group selection asked for.
  if (const auto &pending = mcptt_procedures_.selection_pending;
      pending.is_object() && !affiliation.publication_id.empty()) {
    const auto group = pending.value("group", std::string{});
    // A group left out of the per-user affiliation information is not affiliated (clause 9.3.1.2 7)).
    selection_affiliation_notified(mcptt_service, affiliation.publication_id,
                                   affiliation_statuses_.contains(group) &&
                                       client_rules::counts_as_affiliated(affiliation_statuses_.value(group, "")));
  }
  return response;
}

//------------------------------------------------------------------------------
// Helper: dispatch a SIP INVITE from the trusted core (inside incoming_clear's try block): the MCData media plane
// (TS 24.282 clause 9.2.3.2.4), MCVideo calls, re-INVITEs of the active call, RFC 3891 replacement and new private,
// ambient listening, ad hoc and group calls.
SipResponse Client::incoming_clear_invite(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  // TS 24.282 clause 9.2.3.2.4: the MCData media plane, offered by the MCData server.
  if (mcdata_enabled() && message.from_uri == mcdata_service()) return mcdata_media_invite(message);
  if (mcvideo_enabled() && message.from_uri == mcvideo_service_uri()) return mcvideo_invite(message);

  if (message.from_uri != service() || asserted_identity(message) != service() ||
      message.to_uri != cfg_.at("sip").at("identity").get<std::string>()) {
    response.status_code = 403;
    return response;
  }
  // The server released any ambient listening call before inviting us.
  if (message.dialog_id != dialog_) (void)yield_ambient();
  if (!dialog_.empty() && message.dialog_id == dialog_ && status_.value("call_state", "") == "active" &&
      call_type_ == "private")
    return private_call_reinvite(message);
  if (!dialog_.empty() && message.dialog_id == dialog_ && status_.value("call_state", "") == "active")
    return group_call_reinvite(message);
  // RFC 3891 (TS 24.379 clause 11.1.8.2.2): a transferred user's call replacing the
  // call that announced the transfer; the replaced call is ended.
  // RFC 3891 with TS 24.379 clauses 6.3.2.2.5.3 step 1 and 6.3.2.2.6.3 step 1 (TS 37.579-2 test 6.2.23): a call that
  // replaces the pre-established session (one without a call); answered as any call, it ends the session once
  // confirmed (RFC 3891 section 3).
  bool replaces_session = false;
  if (const auto replaces = get_header(message.headers, "Replaces"); !replaces.empty() && pre_session_)
    if (const auto ids = sip_.dialog_identifiers(pre_session_->dialog)) {
      try {
        replaces_session = replaces_names(parse_replaces(replaces), *ids);
      } catch (const std::exception &) {
        replaces_session = false;
      }
      if (replaces_session) {
        if (!dialog_.empty() || pre_session_->control->state() == PreEstablishedClientState::InUse) {
          response.status_code = 486;
          return response;
        }
        pre_session_replaced_by_ = message.dialog_id;
        event("pre_session_replace_offered", {{"session", pre_session_->dialog}, {"by", message.dialog_id}});
      }
    }
  if (const auto replaces = get_header(message.headers, "Replaces"); !replaces.empty() && !replaces_session) {
    const auto call_id = std::string(replaces.substr(0, replaces.find(';')));
    if (dialog_.empty() || call_id != dialog_ || call_type_ != "private") {
      response.status_code = 481;
      return response;
    }
    const auto replaced = dialog_;
    sip_.bye(replaced);
    call_state(replaced, SipCallState::disconnected, 200);
    replacing_call_ = true;
    event("private_call_replaced", {{"dialog", replaced}, {"by", message.dialog_id}});
  }
  if (auto invited = message_info(message);
      invited.session_type == "private" || invited.session_type == "first-to-answer")
    return incoming_private(message, invited);
  else if (invited.session_type == "ambient-listening")
    return incoming_ambient(message, invited);
  else if (invited.session_type == "adhoc")
    return incoming_adhoc(message, invited);
  return incoming_group(message);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.3: a re-INVITE for the existing private call. Items 1) and 2) apply only "if" its
// MCPTT-Info carries <emergency-ind> (the other party upgraded or cancelled the emergency private call); item 5)
// "shall accept the SIP re-INVITE request" whatever else it carries: a re-INVITE without <emergency-ind>, such as the
// transferring user's of clause 11.1.8.2.3 3) a) (<transfer-announced-ind> "true", item 5A)) or a hold (RFC 5359
// section 2.1), is accepted as well. Refused (488): one with no SDP offer to answer (items 6), 7)), or whose MCPTT-Info
// does not name this private call (another user, a group, a non-private session type, an imminent peril call).
SipResponse Client::private_call_reinvite(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  auto info = message_info(message);
  if (!message.remote_media || !remote_ || (!info.request_uri.empty() && info.request_uri != user()) ||
      (!info.session_type.empty() && info.session_type != "private" && info.session_type != "first-to-answer") ||
      !info.calling_group.empty() || info.imminent_peril) {
    response.status_code = 488;
    return response;
  }
  check_remote(*message.remote_media);
  if (client_rules::negotiated_floor_ssrc(message.remote_media->floor_ssrc, multiplex_supported()) !=
          remote_->floor_ssrc ||
      message.remote_media->audio_port != remote_->audio_port ||
      message.remote_media->floor_port != remote_->floor_port ||
      message.remote_media->payload_type != remote_->payload_type) {
    response.status_code = 488;
    return response;
  }
  update_private_priority(info);
  response.local_media = answer_media(*message.remote_media);
  // RFC 3264 section 6.1: the answer to a "sendonly" offer (a hold, RFC 5359 section 2.1) is "recvonly", to a
  // "recvonly" one "sendonly", to an "inactive" one "inactive".
  const auto &offered = message.remote_media->direction;
  response.local_media->direction = offered == "sendonly"   ? "recvonly"
                                     : offered == "recvonly" ? "sendonly"
                                     : offered == "inactive" ? "inactive"
                                                             : response.local_media->direction;
  name_transfer_dialog(response, message, info, true);
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.2.2.1.2: a re-INVITE in the active group call's dialog changing its emergency or imminent
// peril state; the media must stay as negotiated.
SipResponse Client::group_call_reinvite(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  auto info = message_info(message);
  if (!message.remote_media || !remote_ || info.request_uri != user() ||
      info.calling_group != (selected_priority_ ? call_group_ : group()) ||
      (info.session_type != "prearranged" && info.session_type != "chat") ||
      (info.broadcast == true && call_type_ != "broadcast") || (!info.emergency && !info.imminent_peril)) {
    response.status_code = 488;
    return response;
  }
  check_remote(*message.remote_media);
  if (client_rules::negotiated_floor_ssrc(message.remote_media->floor_ssrc, multiplex_supported()) !=
          remote_->floor_ssrc ||
      message.remote_media->audio_port != remote_->audio_port ||
      message.remote_media->floor_port != remote_->floor_port ||
      message.remote_media->payload_type != remote_->payload_type ||
      message.remote_media->octet_aligned != remote_->octet_aligned ||
      (message.remote_media->queueing && local_.queueing) != remote_->queueing) {
    response.status_code = 488;
    return response;
  }
  local_.floor_priority = message.remote_media->floor_priority;
  update_priority(info, message_location(message));
  // TS 24.379 clauses 10.1.1.2.1.6 3) b) ii) B) and 10.1.2.2.1.2 3) b) ii) B): <emergency-ind> "false", <alert-ind>
  // "false" and <originated-by> this user's MCPTT ID: "MEA 1: no-alert".
  if (info.emergency == false && info.alert == false && !info.originated_by.empty() && info.originated_by == user()) {
    own_alert_initiated_ = false;
    alert_pending_.clear();
  }
  response.local_media = answer_media(*message.remote_media);
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.2 and clause 10.1.2.2.1.6: the MCPTT client receives a prearranged, chat or
// broadcast group call; Answer-Mode "Manual" or the local manual setting rings.
SipResponse Client::incoming_group(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  auto info = message_info(message);

  // TS 24.379 clause 16.2.1.3 step 4 (clause 16.3.1.3 for a user regroup): a client told of a regroup is
  // affiliated with it and takes its calls without selecting it first.
  const bool via_regroup = regroups_.contains(info.calling_group) && info.calling_group != group();
  // TS 24.379 clause 10.1.1.2.1.2: a call on any group this client is affiliated to, a monitored one too.
  const bool via_monitor = !via_regroup && monitored_affiliated(info.calling_group);
  if (!authorized_ || (!affiliated_ && !via_regroup && !via_monitor) || !dialog_.empty() ||
      std::time(nullptr) >= expires_) {
    response.status_code = 486;
    return response;
  }
  // A broadcast hierarchy call arrives through the selected group, named in
  // <associated-group-id> (project profile for TS 23.379 clause 10.6.2.5.2).
  const bool via_hierarchy = info.broadcast == true && !info.associated_group.empty() &&
                             info.associated_group == group() && info.calling_group != group();
  if ((info.session_type != "prearranged" && info.session_type != "chat") || info.request_uri != user() ||
      (info.calling_group != group() && !via_hierarchy && !via_regroup && !via_monitor) || !message.remote_media) {
    response.status_code = 488;
    return response;
  }
  // Answer-Mode Auto or Manual, which the participating function sends to a group call invitee; another value is
  // ignored, as is the header field's absence (RFC 5373 section 2), and the local setting applies.
  const auto mode = answer_mode_value(get_header(message.headers, "Answer-Mode"));
  // TS 33.180 clauses 7.3.4 and 7.3.5 (a broadcast group's own GMK), 7.3.11 and 7.3.12 (a regroup's preconfigured
  // group's GMK) and 7.4.2: the call is keyed with the GMK of its group; a protected call whose GMK this client does
  // not hold is refused, not keyed with another group's. The broadcast group of a hierarchy call, known only from the
  // invitation, has its GMK asked for now; the call is answered once it is installed (await_broadcast_key).
  const auto key_call_group = via_hierarchy || via_regroup || via_monitor ? info.calling_group : group();
  if (protected_media() && !select_call_key(key_call_group)) {
    if (via_hierarchy && await_broadcast_key(message, info.calling_group)) {
      // RFC 3261 section 21.1.5: 183 (Session Progress) "conveys information about the progress of the call".
      // The SDP answer comes with the 200 (OK): the engine keeps the dialog for SipEngine::answer (deferred).
      response.status_code = 183;
      response.reason = "Session Progress";
      response.deferred = true;
      return response;
    }
    response.status_code = 488;
    return response;
  }
  local_.queueing = cfg_.at("mcptt").value("floor_queue", false);
  check_remote(*message.remote_media);
  local_.queueing = local_.queueing && message.remote_media->queueing;
  local_.floor_priority = message.remote_media->floor_priority;
  if (via_monitor) enter_monitored_call(info.calling_group);
  update_priority(info, message_location(message));
  // Test aid ("next-answer-floor-ssrc offered"): the answer allocates the SSRC the offer allocated, which a relay
  // refuses under the CSK (TS 24.380 clause 4.3.3.1, RFC 7714 section 8.4); once.
  local_.floor_ssrc =
      std::exchange(answer_offered_floor_ssrc_, false) ? message.remote_media->floor_ssrc : random_ssrc();
  dialog_ = message.dialog_id;
  local_.payload_type = message.remote_media->payload_type;
  local_.octet_aligned = message.remote_media->octet_aligned;
  call_type_ = info.session_type == "chat" ? "chat" : info.broadcast == true ? "broadcast" : "prearranged";
  call_group_ = via_hierarchy || via_regroup || via_monitor ? info.calling_group : std::string{};
  // TS 24.380 clause 6.2.4.2.3: the terminating floor participant of the call established "1. shall create an
  // instance of a 'Floor participant state transition diagram for basic operation'; and 2. shall enter the 'U: has no
  // permission' state" (as for a terminating private or ad hoc call): nothing of an earlier participant carries over.
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  // TS 24.379 clause 16.2.1.2 1): the regroup's in-progress emergency state, as its call says (clause 10.1.1.2.1.2 4)).
  if (info.emergency && regroups_.contains(info.calling_group)) {
    regroups_[info.calling_group]["emergency"] = *info.emergency;
    status_["regroups"] = regroups_;
  }
  status_["calling_functional_alias"] = info.functional_alias;
  response.local_media = answer_media(*message.remote_media);
  remember_session(message.headers);
  if (mode == "Manual" || cfg_.at("mcptt").value("answer_mode", "auto") == "manual") {
    pending_answer_ = response;
    response.status_code = 180;
    response.reason = "Ringing";
  }
  status_["call_state"] = pending_answer_ ? "ringing" : "answering";
  return response;
}

//------------------------------------------------------------------------------
// Helper: a BYE from the trusted core: keep the release reason of the MCData communication (TS 24.282 clause
// 13.2.3.2.2), the first-to-answer call (TS 24.379 clause 11.1.1.2.1.2), the ambient viewing call (TS 24.281 clause
// 15.4.3) or the ambient listening call (TS 24.379 clause 11.1.6.4.3) it ends.
SipResponse Client::incoming_clear_bye(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  // TS 24.282 clause 13.2.3.2.2: the reason the MCData server gives for releasing a communication.
  if (const auto reason = std::string(get_header(message.headers, "Reason")); !reason.empty()) {
    if (!mcdata_media_dialog_.empty() && message.dialog_id == mcdata_media_dialog_ && mcdata_media_result_.is_object())
      mcdata_media_result_["release_reason"] = reason_text(reason);
    if (!ipcon_dialog_.empty() && message.dialog_id == ipcon_dialog_ && ipcon_result_.is_object())
      ipcon_result_["release_reason"] = reason_text(reason);
  }
  // TS 24.379 clause 11.1.1.2.1.2: a first-to-answer invitee released as "not selected for call".
  if (message.dialog_id == dialog_ && first_to_answer_ && !message.body.empty())
    if (message_info(message).release_reason == "not selected for call") fta_not_selected_ = true;
  // TS 24.281 clause 15.4.3: likewise for the viewing user of an ambient viewing call.
  if (mcvideo_call_ && message.dialog_id == mcvideo_call_->dialog && !mcvideo_call_->ambient_type.empty() &&
      !message.body.empty())
    mcvideo_call_->release_reason = message_info(message, mcvideo_service).release_reason;
  // TS 24.379 clause 11.1.6.4.3: a server-initiated ambient release gives the listening user a reason.
  if (ambient_ && message.dialog_id == ambient_->dialog && !message.body.empty())
    ambient_->release_reason = message_info(message).release_reason;
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.2: the MCPTT client receives a private or first-to-answer call. Affiliation is not
// required. Priv-Answer-Mode "Auto" forces automatic commencement and
// "Manual" (sent for a first-to-answer call) forces manual commencement;
// otherwise Answer-Mode "Manual" or the local manual setting rings (clause 6.2.3.2.1).
SipResponse Client::incoming_private(const SipMessage &message, const McpttInfo &info) {
  SipResponse response;
  response.status_code = 200;
  const bool replacing = std::exchange(replacing_call_, false);
  if (!authorized_ || !dialog_.empty() || std::time(nullptr) >= expires_) {
    response.status_code = 486;
    // Steps 1) a) and 2) (8) c) for a first-to-answer call: 486): a client busy in another call rejects the INVITE
    // with "appropriate reject code [...] and warning texts as specified in clause 4.4.2", or "with SIP 480
    // (Temporarily unavailable) response not including warning texts if the user is authorised to restrict the
    // reason for failure according to <allow-failure-restriction>" (not a first-to-answer call: step 8) c)).
    if (!dialog_.empty()) {
      if (failure_restricted() && info.session_type != "first-to-answer")
        response.status_code = 480;
      else
        response.headers = {{"Warning", busy_warning}};
    }
    return response;
  }
  if (info.request_uri != user() || info.calling_user.empty() || info.calling_user == user() ||
      !info.calling_group.empty() || !message.remote_media || info.broadcast == true || info.imminent_peril ||
      info.emergency == false || (info.alert == true && info.emergency != true)) {
    response.status_code = 488;
    return response;
  }
  // RFC 5373 section 2: an answer-mode value other than Auto and Manual is ignored, like an absent header field.
  auto priv = answer_mode_value(get_header(message.headers, "Priv-Answer-Mode"));
  auto mode = answer_mode_value(get_header(message.headers, "Answer-Mode"));
  if (priv != "Auto" && priv != "Manual") priv.clear();
  if (mode != "Auto" && mode != "Manual") mode.clear();
  const bool first_to_answer = info.session_type == "first-to-answer";
  if (first_to_answer && priv != "Manual") {
    response.status_code = 400;
    return response;
  }
  local_.queueing = cfg_.at("mcptt").value("floor_queue", false);
  // TS 24.379 clause 11.1.2.2: an offer without a media-floor control section is a private call
  // without floor control, answered without one.
  local_.control = message.remote_media->control == MediaControl::none ? MediaControl::none : MediaControl::floor;
  // TS 24.380 clauses 14.2.6 and 14.3.7: an offer with "mc_no_floor_ctrl" is a call without floor control too; the
  // answer keeps the control channel and says "mc_no_floor_ctrl" (no floor control attributes).
  local_.no_floor_control = message.remote_media->no_floor_control;
  if (local_.no_floor_control) local_.floor_priority.reset();
  if (no_floor()) {
    local_.queueing = false;
    local_.audio_ssrc = random_ssrc();
  }
  try {
    check_remote(*message.remote_media, true);
  } catch (...) {
    local_.control = MediaControl::floor;
    local_.no_floor_control = false;
    throw;
  }
  // Step 4: a protected private call carries the PCK in the offer. A first-to-answer
  // invitation carries none; the invitee sends one in its answer (step 5).
  std::optional<keying::KeyMessage> key;
  if (protected_media() && first_to_answer != message.remote_media->key_mgmt.empty()) {
    response.status_code = 488;
    return response;
  }
  if (protected_media() && !first_to_answer) {
    try {
      key = accept_private_key(message.remote_media->key_mgmt, info.calling_user);
    } catch (const std::exception &error) {
      event("private_call_key_rejected", {{"calling_user", info.calling_user}, {"reason", error.what()}});
      response.status_code = 488;
      response.headers = {{"Warning", mikey_failed}};
      return response;
    }
  }
  adopt_incoming_private(message, info, key, first_to_answer);
  // TS 24.379 clause 11.1.1.2.1.1 14A) a), 14C) a): the answer mode and forwarding count of this call, for a transfer
  // or forwarding of it.
  private_answer_mode_ = !priv.empty() ? priv : !mode.empty() ? mode : "Auto";
  {
    const auto sequence = info.service.find("forwarding-sequence-number");
    private_forwarding_sequence_ =
        sequence == info.service.end() ? 0 : static_cast<unsigned>(std::stoul(sequence->second));
  }
  response.local_media = answer_media(*message.remote_media);
  name_transfer_dialog(response, message, info);
  remember_session(message.headers);

  // RFC 3891: the call replacing the current one is accepted without alerting.
  const bool manual =
      !replacing && (priv == "Manual" ||
                     (priv.empty() && (mode == "Manual" || cfg_.at("mcptt").value("answer_mode", "auto") == "manual")));
  if (manual) {
    pending_answer_ = response;
    response.status_code = 180;
    response.reason = "Ringing";
  }
  status_["call_state"] = manual ? "ringing" : "answering";
  if (!manual) callback_call_answered(); // TS 24.379 clause 11.1.5.2.3: the 200 (OK) is sent now
  event("private_call_incoming", {{"calling_user", info.calling_user},
                                  {"commencement", manual ? "manual" : "automatic"},
                                  {"forced", !priv.empty()},
                                  {"first_to_answer", first_to_answer}});
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.2: take the accepted private or first-to-answer call as this client's call: its
// media parameters, floor state, dialog, PCK and emergency priority.
void Client::adopt_incoming_private(const SipMessage &message, const McpttInfo &info,
                                    const std::optional<keying::KeyMessage> &key, bool first_to_answer) {
  local_.queueing = local_.queueing && message.remote_media->queueing;
  local_.floor_priority = message.remote_media->floor_priority;
  local_.floor_ssrc = random_ssrc();
  local_.payload_type = message.remote_media->payload_type;
  local_.octet_aligned = message.remote_media->octet_aligned;
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  dialog_ = message.dialog_id;
  call_type_ = "private";
  bind_private_key(key, false);
  first_to_answer_ = first_to_answer;
  private_peer_ = info.calling_user;
  saved_mepp_.reset();
  fta_not_selected_ = false;
  status_.erase("private_priority_restored");
  if (first_to_answer && info.emergency == true) saved_mepp_ = mepp_;
  private_emergency_offered_ = info.emergency == true;
  update_private_priority(info); // an emergency private call is in progress (MEPP 2)
  status_["calling_functional_alias"] = info.functional_alias;
  status_["called_functional_alias"] = info.called_functional_alias;
  incoming_request_uri_ = info.request_uri;
  // TS 24.379 annex F.1.3 w): the <uri-entry> of each entry of the <forwarding-other-list> (absent: none).
  incoming_forwarding_others_.clear();
  if (info.forwarding_other_list)
    for (const auto &entry : *info.forwarding_other_list) incoming_forwarding_others_.push_back(entry.uri);
  // TS 24.379 clause 11.1.5.2.3: a call from the user we asked to call back fulfils the request once its 200 (OK) is
  // sent (callback_call_answered: below for automatic commencement, on the user's answer for manual).
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.3.1.1 step 7a, clause 6.2.3.2.1 and clause 11.1.1.2.1.3 step 5A: the answer to a call
// announcing a transfer names this dialog (Call-ID, the caller's from-tag and our to-tag). It is the only MCPTT
// information a 200 (OK) of the MCPTT client carries; the invitation's is not echoed. An initial INVITE's to-tag is
// known once the stack answers (dialog_parts); a re-INVITE's dialog has its tags already (its 200 (OK) carries the
// to-tag this client set), and the stack's answer to a re-INVITE offer takes the parts only.
void Client::name_transfer_dialog(SipResponse &response, const SipMessage &message, const McpttInfo &info,
                                  bool reinvite) {
  if (info.service.contains("transfer-announced-ind") && info.service.at("transfer-announced-ind") == "true") {
    const auto value = [call_id = message.call_id](std::string_view local, std::string_view remote) {
      McpttInfo named;
      // TS 24.379 annex F.1.3 ad): "the Call-ID [...], the from-tag, and the to-tag [...] The delimiter [...] is the
      // semicolon (;)".
      named.service["replaces-header-value"] = call_id + ";" + std::string(remote) + ";" + std::string(local);
      return info_parts(named);
    };
    response.parts.clear();
    if (const auto ids = reinvite ? sip_.dialog_identifiers(message.dialog_id) : std::nullopt)
      response.parts = value(ids->local_tag, ids->remote_tag);
    else
      response.dialog_parts = value;
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.1.2: the MCPTT client receives an ambient listening call: always automatic
// commencement. A listened-to user (remote-init) gets no indication at all
// and transmits once the floor is granted; a listening user (local-init) is told.
SipResponse Client::incoming_ambient(const SipMessage &message, const McpttInfo &info) {
  SipResponse response;
  response.status_code = 200;
  if (!authorized_ || !dialog_.empty() || std::time(nullptr) >= expires_) {
    response.status_code = 486; // step 1a
    // Step 2) a) i): "an appropriate reject code [...] and warning texts as specified in clause 4.4.2"; ii): "a SIP
    // 480 (Temporarily unavailable) response not including warning texts if the user is authorised to restrict the
    // reason for failure according to <allow-failure-restriction>".
    if (!dialog_.empty()) {
      if (failure_restricted())
        response.status_code = 480;
      else
        response.headers = {{"Warning", busy_warning}};
    }
    return response;
  }
  const auto type = info.ambient_listening_type;
  if (info.request_uri != user() || info.calling_user.empty() || info.calling_user == user() ||
      !info.calling_group.empty() || !message.remote_media || (type != "remote-init" && type != "local-init") ||
      info.emergency || info.imminent_peril || info.alert || info.broadcast == true) {
    response.status_code = 488;
    return response;
  }
  if (answer_mode_value(get_header(message.headers, "Priv-Answer-Mode")) != "Auto") {
    response.status_code = 400;
    return response;
  }
  local_.queueing = cfg_.at("mcptt").value("floor_queue", false);
  check_remote(*message.remote_media, true);

  // TS 33.180 clause 7.2.5: an ambient listening call is protected as a private call.
  std::optional<keying::KeyMessage> key;
  if (protected_media()) {
    if (message.remote_media->key_mgmt.empty()) {
      response.status_code = 488;
      return response;
    }
    try {
      key = accept_private_key(message.remote_media->key_mgmt, info.calling_user);
    } catch (const std::exception &error) {
      event("private_call_key_rejected", {{"calling_user", info.calling_user}, {"reason", error.what()}});
      response.status_code = 488;
      response.headers = {{"Warning", mikey_failed}};
      return response;
    }
  }
  const bool listened_to = type == "remote-init";
  local_.queueing = local_.queueing && message.remote_media->queueing;
  local_.floor_priority = message.remote_media->floor_priority;
  local_.floor_ssrc = random_ssrc();
  local_.payload_type = message.remote_media->payload_type;
  local_.octet_aligned = message.remote_media->octet_aligned;
  local_.implicit_request = false;
  local_.direction = listened_to ? "sendonly" : "recvonly";
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  if (listened_to) {
    // TS 24.379 clause 6.4: the INVITE was an implicit request to grant the floor to this client.
    floor_timers_.expect_implicit_grant();
    transmit_ = ambient_audio();
    transmit_offset_ = 0;
  }
  dialog_ = message.dialog_id;
  call_type_ = "ambient";
  bind_private_key(key, false);
  private_peer_ = info.calling_user;

  // Steps 7 to 9: cache the role and type; the annex D.3 indication decides whether we may release.
  ambient_ =
      AmbientCall{message.dialog_id,
                  type,
                  listened_to ? "listened-to" : "listening",
                  info.calling_user,
                  get_header(message.headers, "Feature-Caps").find("g.3gpp.mcptt.ambient-listening-call-release") !=
                      std::string_view::npos,
                  get_header(message.headers, "Alert-Info") == "<file:///dev/null>",
                  ""};
  response.local_media = answer_media(*message.remote_media);
  status_["call_state"] = listened_to ? "idle" : "answering";
  event(listened_to ? "ambient_listened_to" : "ambient_listening_incoming",
        {{"calling_user", info.calling_user}, {"type", type}, {"null_alert", ambient_->null_alert}});
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.1.2: the MCPTT client receives an ad hoc group call; invited users are
// implicitly affiliated, so no prior affiliation is required.
SipResponse Client::incoming_adhoc(const SipMessage &message, const McpttInfo &info) {
  SipResponse response;
  response.status_code = 200;
  if (!authorized_ || !dialog_.empty() || std::time(nullptr) >= expires_) {
    response.status_code = 486;
    // Steps 1) a), 2): "an appropriate reject code [...] and warning texts as specified in clause 4.4.2 or with SIP
    // 480 (Temporarily unavailable) response not including warning texts if the user is authorised to restrict the
    // reason for failure".
    if (!dialog_.empty()) {
      if (failure_restricted())
        response.status_code = 480;
      else
        response.headers = {{"Warning", adhoc_busy_warning}};
    }
    return response;
  }
  // TS 24.379 clause 17.2.2.1.2 1) c), 2): an invitation refused for its content is answered with a reject code and a
  // clause 4.4.2 warning text. The inviting user's MCPTT ID is only displayed ("may", step 5b)): an INVITE without
  // <mcptt-calling-user-id> is not refused for it.
  if (info.request_uri != user() || info.calling_group.empty() ||
      (!info.calling_user.empty() && info.calling_user == user()) || !message.remote_media || info.emergency ||
      info.alert || info.imminent_peril == false || info.adhoc_emergency == false ||
      (info.adhoc_emergency && info.imminent_peril)) {
    response.status_code = 488;
    response.headers = {{"Warning", adhoc_invalid_warning}};
    return response;
  }
  adhoc_priority_ = info.adhoc_emergency == true ? "emergency" : info.imminent_peril == true ? "imminent" : "normal";
  // TS 24.379 clause 17.2.2.1.2 4) <adhoc-emergency-ind> "true": b) "MEAG 2: in-progress", c) "MIAGC 1" and "MIAG 1";
  // 5) <imminentperil-ind> "true": b) "MIAG 2: in-progress". The ad hoc group is new with the call.
  adhoc_states_ = {};
  if (adhoc_priority_ == "emergency") adhoc_states_.meag = 2;
  if (adhoc_priority_ == "imminent") adhoc_states_.miag = 2;
  adhoc_broadcast_ = info.broadcast == true;
  status_["adhoc_broadcast"] = adhoc_broadcast_;
  status_["calling_functional_alias"] = info.functional_alias;
  status_["called_functional_alias"] = info.called_functional_alias;
  // TS 24.379 clause 17.2.2.1.2 step 7: with a <preconfigured-group-id>, the security related information of that
  // group's configuration (its GMK) protects the call; a protected call without it cannot be keyed (488).
  call_group_ = info.calling_group;
  if (protected_media() && !use_adhoc_security(info.preconfigured_group_id)) {
    call_group_.clear();
    restore_group_key();
    response.status_code = 488;
    response.headers = {{"Warning", adhoc_security_warning}};
    return response;
  }
  // RFC 5373 section 2: an answer-mode value other than Auto and Manual is ignored.
  const auto mode = answer_mode_value(get_header(message.headers, "Answer-Mode"));
  local_.queueing = cfg_.at("mcptt").value("floor_queue", false);
  check_remote(*message.remote_media);
  local_.queueing = local_.queueing && message.remote_media->queueing;
  local_.floor_priority = message.remote_media->floor_priority;
  local_.floor_ssrc = random_ssrc();
  local_.payload_type = message.remote_media->payload_type;
  local_.octet_aligned = message.remote_media->octet_aligned;
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  dialog_ = message.dialog_id;
  call_type_ = "adhoc";
  call_group_ = info.calling_group;
  response.local_media = answer_media(*message.remote_media);
  remember_session(message.headers);
  const bool manual = mode == "Manual" || cfg_.at("mcptt").value("answer_mode", "auto") == "manual";
  if (manual) {
    pending_answer_ = response;
    response.status_code = 180;
    response.reason = "Ringing";
  }
  status_["call_state"] = manual ? "ringing" : "answering";
  event("adhoc_call_incoming", {{"group_id", info.calling_group}, {"calling_user", info.calling_user}});
  return response;
}

} // namespace mcx
