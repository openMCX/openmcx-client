//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// MCData communications over the media plane, terminating MCData client side: incoming standalone SDS, SDS session
// and FD invitations, received MSRP content, and the MSRP transfer loop (member functions of Client).
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 24.582 V19.0.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19),
// RFC 4975 (MSRP), RFC 4145 (SDP setup attribute), RFC 5547 (file transfer), RFC 3261 (SIP).

#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// TS 24.282 clauses 9.2.3.2.4, 9.2.4.2.4, 10.2.5.2.4 and 24.2.2.1.2: an incoming standalone SDS, SDS session or FD
// over the media plane (an IP connectivity INVITE goes to TS 24.282 clause 20.2.2). The server offers the MSRP stream:
// offered "actpass" or "passive", this client answers "active" and connects to it; offered "active", it answers
// "passive" and accepts the server's connection (TS 24.582 clause 6.1.1.3.1 2., RFC 6135 section 4, RFC 4145 section 4).
SipResponse Client::mcdata_media_invite(const SipMessage &invite) {
  SipResponse response;
  response.status_code = 200;
  const BodyPart *sdp = nullptr, *info_part = nullptr;
  for (const auto &part : invite.parts) {
    if (part.content_type.starts_with("application/sdp"))
      sdp = &part;
    else if (part.content_type == mcdata::info_mime)
      info_part = &part;
  }
  if (!sdp || !info_part) {
    response.status_code = 488;
    return response;
  }
  const auto service = get_header(invite.headers, "P-Asserted-Service");
  if (service == mcdata::ipconn_icsi || (!ipcon_dialog_.empty() && invite.dialog_id == ipcon_dialog_)) {
    // TS 24.282 clause 20.2.2: IP connectivity has its own media plane and state.
    const auto info = mcdata::parse_info(info_part->body);
    if (asserted_identity(invite) != mcdata_service() ||
        (invite.dialog_id != ipcon_dialog_ && (info.request_uri != mcdata_user() || info.calling_user.empty()))) {
      response.status_code = 403;
      return response;
    }
    return ipcon_incoming(invite, info, *sdp);
  }
  // TS 24.282 clauses 6.2.7.4 and 6.2.8.4.2: a re-INVITE in the dialog of the open session; the controlling function's
  // re-INVITE (clauses 6.3.7.1.1, 6.3.7.1.13, 6.3.7.1.21) carries no P-Asserted-Service and no <mcdata-request-uri>,
  // the dialog identifying the session.
  if (mcdata_media_ && invite.dialog_id == mcdata_media_dialog_)
    return mcdata_media_reinvite(mcdata::parse_info(info_part->body));
  const bool file_transfer = service == mcdata::fd_icsi; // TS 24.282 clause 10.2.5.2.4
  if (asserted_identity(invite) != mcdata_service() || (service != mcdata::sds_icsi && !file_transfer)) {
    response.status_code = 403;
    return response;
  }
  const auto info = mcdata::parse_info(info_part->body);
  if (info.request_uri != mcdata_user() || info.calling_user.empty()) {
    response.status_code = 403;
    return response;
  }
  if (mcdata_media_ && invite.dialog_id != mcdata_media_dialog_) {
    response.status_code = 486;
    return response;
  }
  if (mcdata_media_ && invite.dialog_id == mcdata_media_dialog_) return mcdata_media_reinvite(info);
  MsrpMedia offer;
  try {
    offer = parse_msrp_sdp(sdp->body);
  } catch (const std::exception &error) {
    event("mcdata_media_sdp_rejected", {{"reason", error.what()}});
    response.status_code = 488;
    return response;
  }
  if (auto refused = mcdata_media_accept_key(offer, info)) return *refused;
  Json offered = nullptr;
  if (file_transfer) {
    if (auto refused = mcdata_media_file_offer(invite, offer, info, offered)) return *refused;
  }
  // TS 24.282 clause 24.2.2.1.2: an ad hoc group SDS session is offered "a=sendrecv" (TS 24.282 clause 9.2.4.2.1),
  // a standalone SDS to an ad hoc group "a=sendonly".
  const bool adhoc = info.request_type == "adhoc-group-sds-session" || info.request_type == "adhoc-group-fd-session";
  const bool adhoc_session = info.request_type == "adhoc-group-sds-session" && offer.direction == "sendrecv";
  mcdata_media_session_state(invite, info, adhoc_session);
  const auto address = resolve_ipv4(cfg_.at("media").at("advertise"));
  mcdata_media_ = std::make_unique<msrp::Endpoint>();
  mcdata_media_on_pre_listener_ = false;
  mcdata_media_result_ = {{"from", info.calling_user},
                          {"group", info.calling_group},
                          {"state", "answering"},
                          {"file", file_transfer},
                          {"adhoc", adhoc},
                          {"session", mcdata_media_session_}};
  // The functional alias the user was reached through (as TS 24.282 clause 20.2.2 step 3B shows it).
  if (!info.called_functional_alias.empty()) mcdata_media_result_["called_alias"] = info.called_functional_alias;
  // TS 24.282 clauses 9.2.3.4.3 step c and 9.2.4.4.3 step d: the priority the controlling function applied.
  mcdata_media_result_["used_priority"] = info.used_priority ? Json(*info.used_priority) : Json(nullptr);
  mcdata_media_group_ = info.calling_group;
  mcdata_session_uri_ = contact_uri_of(get_header(invite.headers, "Contact")); // TS 24.282 clause 25.2 2)
  mcdata_media_peer_ = info.calling_group.empty() ? info.calling_user : std::string{};
  mcdata_media_select_key(info, adhoc);
  mcdata_media_offered_ = offered;
  try {
    mcdata_media_answer_offer(response, invite, offer, address, file_transfer, adhoc_session);
  } catch (const std::exception &error) {
    // No listening endpoint for an "active" offer (an msrps one without the client's credentials, say): the offered
    // media cannot be used (RFC 3261 section 13.3.1.3: 488).
    event("mcdata_media_sdp_rejected", {{"reason", error.what()}});
    mcdata_media_release_endpoint();
    mcdata_media_dialog_.clear();
    mcdata_media_result_ = nullptr;
    response = SipResponse{};
    response.status_code = 488;
    return response;
  }
  // TS 24.282 clause 9.2.3.2.4 steps 5, 7 and 8 (9.2.4.2.4 steps 6, 8 and 9 for a session; 10.2.5.2.4 6)b), d), e)
  // for a file): "timer" in Require, the service's media feature tag and ICSI in the Contact of the 200 (OK)
  response.headers.push_back({"Require", "timer"});
  response.contact_tags =
      file_transfer ? ";+g.3gpp.mcdata.fd;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata.fd\""
                    : ";+g.3gpp.mcdata.sds;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata.sds\"";
  event(file_transfer ? "mcdata_media_file_offered" : "mcdata_media_sds_offered",
        {{"from", info.calling_user}, {"group", info.calling_group}});
  return response;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.8.4.2 for a one-to-one session; clause 9.2.4.2.4 steps 4A and 4B for the
// in-progress emergency or imminent peril state of a group: a re-INVITE in the session's dialog.
SipResponse Client::mcdata_media_reinvite(const mcdata::Info &info) {
  SipResponse response;
  response.status_code = 200;
  // TS 24.282 clauses 6.2.7.4 9) and 6.2.8.4.2 4): an SDP answer (clause 9.2.4.2.2) with the media as established.
  response.local_sdp = mcdata_media_current_sdp();
  if (!info.calling_group.empty()) {
    mcdata_group_priority_received(info);
    // TS 24.282 clause 6.2.7.4 7)-8): the g.3gpp.mcdata media feature tag and the MCData ICSI in the Contact.
    response.contact_tags = ";+g.3gpp.mcdata;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata\"";
    if (mcdata_media_result_.is_object()) {
      mcdata_media_result_["emergency"] = mcdata_session_emergency_;
      mcdata_media_result_["imminent"] = mcdata_session_imminent_;
    }
    event("mcdata_group_priority_received", {{"from", info.calling_user},
                                             {"group", info.calling_group},
                                             {"emergency", mdeg_ == 2},
                                             {"imminent", mdig_ == 2}});
    return response;
  }
  // TS 24.282 clause 6.2.8.4.2 p2 1)-2): the states change only on a re-INVITE whose <emergency-ind> is set ("true":
  // 1), "false": 2)); one without it (another change of the session) leaves them as they are.
  if (!info.emergency.has_value()) {
    event("mcdata_session_reinvite_received", {{"from", info.calling_user}});
    return response;
  }
  const bool emergency = *info.emergency;
  mcdata_session_emergency_ = emergency;
  // TS 24.282 clause 6.2.8.4.2 1)-2): the peer's upgrade (MDEPP 2; its alert's originator kept for a cancel,
  // 6.2.8.3.8) or cancel (MDEPP 1; MDEPC 3 -> 1).
  mdepp_ = emergency ? 2 : 1;
  if (emergency && info.alert == true) mcdata_private_alert_originator_ = info.calling_user;
  if (!emergency) mcdata_private_alert_originator_.clear();
  // 2)a)iii)B): the cancel names this user as the originator of the emergency alert (a third-party cancel of its
  // alert, 6.2.8.3.8 3)b) at the peer): MDPEA 1
  if (!emergency && info.originated_by == mcdata_user()) mdpea_ = 1;
  mdepc_ = emergency ? (mdepc_ == 3 ? 3 : 1) : 1;
  if (emergency) mcdata_emergency_ = true;
  if (mcdata_media_result_.is_object()) mcdata_media_result_["emergency"] = emergency;
  // 2)a)iii)A): the originator of the cancelled emergency alert, shown to the user
  if (mcdata_media_result_.is_object() && !emergency && !info.originated_by.empty())
    mcdata_media_result_["alert_originated_by"] = info.originated_by;
  // 1)a), 2)a): the indication to the user, with i) the sender, ii) the alert and 2)a)iii)A) the originator of the
  // cancelled alert
  Json shown{{"from", info.calling_user}, {"emergency", emergency}};
  if (info.alert) shown["alert"] = *info.alert;
  if (!info.originated_by.empty()) shown["originated_by"] = info.originated_by;
  event("mcdata_session_emergency_received", shown);
  return response;
}

//------------------------------------------------------------------------------
// The SDP of the open media plane session as this client holds it: the answer it gave, or (a session it started)
// its media with the setup role the exchange gave it (RFC 4145 4.1: an answer is "active" or "passive").
std::string Client::mcdata_media_current_sdp() const {
  if (!mcdata_media_answer_.empty() || !mcdata_media_) return mcdata_media_answer_;
  MsrpMedia media;
  media.address = resolve_ipv4(cfg_.at("media").at("advertise"));
  media.port = mcdata_media_->port();
  media.path = mcdata_media_->local().text();
  media.setup = mcdata_media_role_.empty() ? "active" : mcdata_media_role_;
  media.direction = mcdata_media_session_ ? "sendrecv" : "sendonly";
  media.accept_types = {mcdata::signalling_mime, mcdata::payload_mime};
  return msrp_sdp(media, 1);
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 9.2.3.2.4 step 3, 9.2.4.2.4 step 3 and 10.2.5.2.4 step 3: the PCK offered with a one-to-one
// communication; 488 with warning 136 when the I_MESSAGE fails authentication. Empty when acceptable.
std::optional<SipResponse> Client::mcdata_media_accept_key(const MsrpMedia &offer, const mcdata::Info &info) {
  SipResponse response;
  response.status_code = 200;
  if (!offer.key_mgmt.empty()) {
    if (!info.calling_group.empty()) {
      response.status_code = 488;
      return response;
    }
    try {
      mcdata_accept_pck(offer.key_mgmt, info.calling_user);
    } catch (const std::exception &error) {
      ++mcdata_protection_failures_;
      event("mcdata_pck_rejected", {{"from", info.calling_user}, {"reason", error.what()}});
      response.status_code = 488;
      response.headers = {{"Warning", "399 mcx \"136 authentication of the MIKEY-SAKKE I_MESSAGE failed\""}};
      return response;
    }
  }
  return std::nullopt;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 10.2.5.2.4 steps 5 to 7: the file metadata is in the SDP file attributes,
// and the FD SIGNALLING PAYLOAD says whether the download is mandatory. Fills the offered file; the refusal, or
// empty when the file is received.
std::optional<SipResponse> Client::mcdata_media_file_offer(const SipMessage &invite, const MsrpMedia &offer,
                                                           const mcdata::Info &info, Json &offered) {
  SipResponse response;
  response.status_code = 200;
  const BodyPart *signalling = nullptr;
  for (const auto &part : invite.parts)
    if (part.content_type == mcdata::signalling_mime) signalling = &part;
  if (!signalling) {
    response.status_code = 488;
    return response;
  }
  mcdata::FdSignalling request;
  try {
    request = mcdata::decode_fd_signalling(signalling->body);
  } catch (const std::exception &error) {
    event("mcdata_media_file_rejected", {{"reason", error.what()}});
    response.status_code = 488;
    return response;
  }
  const auto metadata = "file-selector:" + offer.file_selector;
  const auto size = mcdata::metadata_size(metadata).value_or(0);
  offered = {{"message_id", mcdata::uuid_text(request.message)},
             {"conversation_id", mcdata::uuid_text(request.conversation)},
             {"from", info.calling_user},
             {"group", info.calling_group},
             {"name", mcdata::metadata_name(metadata)},
             {"bytes", size},
             {"sha256", mcdata::metadata_sha256(metadata)},
             {"mandatory", request.mandatory_download},
             {"completion_requested", request.completion_requested},
             {"application_id", request.application_id ? Json(*request.application_id) : Json(nullptr)},
             // TS 24.282 clause 10.2.5.2.4: "may process the Application metadata container"
             {"application_metadata",
              request.application_metadata ? Json(*request.application_metadata) : Json(nullptr)}};
  // TS 24.282 clause 11.2 auto-receive, or an explicit mandatory download; otherwise the
  // invitation is declined, since these clients have no interactive user.
  const auto fd_cfg = cfg_.at("mcdata").value("fd", Json::object());
  const auto automatic = fd_cfg.value("auto_receive_bytes", 0u);
  if (!request.mandatory_download && !(automatic && size && size <= automatic) && mcdata_media_user_accepted_)
    return std::nullopt; // TS 24.282 clause 10.2.5.2.4 7)d): the user accepted
  if (!request.mandatory_download && !(automatic && size && size <= automatic) && fd_cfg.value("ask_user", false)) {
    // TS 24.282 clause 10.2.5.2.4 7)a): "shall notify the user ... and wait for the user to accept, decline or
    // defer"; the INVITE is answered 180 (Ringing) meanwhile and completed by mcdata_media_file_answer.
    response.status_code = 180;
    response.deferred = true; // SipEngine: the INVITE stays open for the final answer (SipEngine::answer)
    mcdata_media_pending_invite_ = invite;
    // TS 24.282 clause 10.2.5.2.4 steps 5A to 5C come before the wait of step 7: the in-progress emergency or imminent
    // peril state of the group, or MDEPP 2 for an emergency private FD; kept to be restored on a CANCEL (6.2.8.4.1 2)).
    mcdata_media_pending_states_ = McdataPriorityStates{mdegc_, mdeg_, mdigc_, mdig_, mdepp_, mcdata_priority_group_,
                                                        mcdata_group_alert_originator_};
    if (!info.calling_group.empty() && (info.emergency == true || info.imminent_peril == true))
      mcdata_group_priority_received(info);
    else if (info.calling_group.empty() && info.emergency == true)
      mdepp_ = 2;
    offered["state"] = "offered";
    bounded_push(mcdata_media_files_, offered);
    event("mcdata_media_file_offered_to_user", {{"from", info.calling_user}, {"bytes", size}});
    return response;
  }
  if (!request.mandatory_download && !(automatic && size && size <= automatic)) {
    response.status_code = 480;
    response.headers = {{"Warning", "399 mcdata \"110 user declined the call invitation\""}};
    offered["state"] = "declined";
    bounded_push(mcdata_media_files_, offered);
    event("mcdata_media_file_declined", {{"from", info.calling_user}, {"bytes", size}});
    return response;
  }
  return std::nullopt;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 10.2.5.2.4 7)b)-d): the user's decision on the pending FD invitation: declined, 480 with the Warning
// "110 user declined the call invitation"; deferred, 480 with "231 user deferred the call invitation"; accepted, the
// 200 (OK) of steps 7)d)i)-vii).
void Client::mcdata_media_file_answer(const std::string &decision) {
  if (!mcdata_media_pending_invite_) throw std::runtime_error("no FD invitation waits for the user");
  const auto invite = *mcdata_media_pending_invite_;
  mcdata_media_pending_invite_.reset();
  mcdata_media_pending_states_.reset(); // answered: the states stay as the invitation set them (10.2.5.2.4 NOTE 2)
  SipResponse response;
  if (decision == "accept") {
    mcdata_media_user_accepted_ = true;
    try {
      response = mcdata_media_invite(invite);
    } catch (...) {
      mcdata_media_user_accepted_ = false;
      throw;
    }
    mcdata_media_user_accepted_ = false;
  } else {
    response.status_code = 480;
    response.headers = {{"Warning", decision == "defer" ? "399 mcdata \"231 user deferred the call invitation\""
                                                        : "399 mcdata \"110 user declined the call invitation\""}};
  }
  if (!mcdata_media_files_.empty() && mcdata_media_files_.back().value("state", "") == "offered")
    mcdata_media_files_.back()["state"] = decision == "accept" ? "accepted" : decision == "defer" ? "deferred"
                                                                                                  : "declined";
  sip_.answer(invite.dialog_id, response);
  event("mcdata_media_file_answered", {{"decision", decision}, {"status", response.status_code}});
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.8.4.1: the pending FD invitation was cancelled before this client answered it (the SIP engine
// sent the 200 (OK) to the CANCEL and the 487 (Request Terminated) to the INVITE): the priority states it changed are
// restored (step 2)) and the user's decision is no longer asked for.
bool Client::mcdata_media_pending_ended(std::string_view id, int code) {
  if (!mcdata_media_pending_invite_ || mcdata_media_pending_invite_->dialog_id != id) return false;
  mcdata_media_pending_invite_.reset();
  if (mcdata_media_pending_states_) {
    const auto &before = *mcdata_media_pending_states_;
    mdegc_ = before.mdegc;
    mdeg_ = before.mdeg;
    mdigc_ = before.mdigc;
    mdig_ = before.mdig;
    mdepp_ = before.mdepp;
    mcdata_priority_group_ = before.group;
    mcdata_group_alert_originator_ = before.alert_originator;
    mcdata_media_pending_states_.reset();
  }
  if (!mcdata_media_files_.empty() && mcdata_media_files_.back().value("state", "") == "offered")
    mcdata_media_files_.back()["state"] = "cancelled";
  event("mcdata_media_file_cancelled", {{"dialog", std::string(id)}, {"status", code}});
  return true;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.4.2.4 and clause 24.2.2.1.2: the session kind and the in-progress priority state the
// invitation brings.
void Client::mcdata_media_session_state(const SipMessage &invite, const mcdata::Info &info, bool adhoc_session) {
  mcdata_media_session_ =
      info.request_type == "one-to-one-sds-session" || info.request_type == "group-sds-session" || adhoc_session;
  // TS 24.282 clause 6.2.2.1 2), 3): the conversation of a session this client did not start is the one of the SDS
  // received in it (an existing unfinished conversation, kept), else a new one when this client sends first; never
  // the conversation of an earlier session (the invitation carries no SDS).
  mcdata_media_conversation_ = {};
  if (info.request_type == "group-sds-session" || adhoc_session) mcdata_session_group_ = info.calling_group;
  mcdata_session_adhoc_ = adhoc_session;
  if (!info.calling_group.empty() && (info.emergency || info.imminent_peril)) {
    // TS 24.282 clause 9.2.4.2.4 steps 4A and 4B: the group is in an in-progress priority state.
    mcdata_group_priority_received(info);
    // TS 24.282 clause 9.2.4.2.4 step 4A a iii: the emergency alert that came with the communication.
    if (info.alert == true) mcdata_alert_incoming(info, invite.parts);
    event("mcdata_group_priority_received", {{"from", info.calling_user},
                                             {"group", info.calling_group},
                                             {"emergency", mdeg_ == 2},
                                             {"imminent", mdig_ == 2},
                                             {"alert", info.alert == true}});
  } else if (info.emergency == true) {
    // TS 24.282 clause 6.2.8.4.2: the other party made this an emergency communication.
    mcdata_session_emergency_ = true;
    mcdata_emergency_ = true;
    mdepc_ = 3;
    mdepp_ = 2; // TS 24.282 clause 9.2.4.2.4 p2 4C)b) (10.2.5.2.4 p2 5C)b) for a file)
    event("mcdata_session_emergency_received", {{"from", info.calling_user}});
  }
}

//------------------------------------------------------------------------------
// TS 33.180 clause 8.3 and clause 8.4: the key (GMK or PCK) of the session; what this participant sends in a
// session is protected like what it receives.
void Client::mcdata_media_select_key(const mcdata::Info &info, bool adhoc) {
  mcdata_media_key_.reset();
  mcdata_media_security_group_.clear();
  if (adhoc) {
    // TS 24.282 clause 24.2.2.1.2 step 6: "if the <preconfigured-group-id> element received [...], shall use the
    // security related information from the group configuration associated with the received preconfigured group
    // identity": the GMK of that group (TS 33.180 clause 8.4); without the element the ad hoc group is in the clear.
    mcdata_adhoc_security_learned(info.calling_group, info.preconfigured_group);
    mcdata_media_security_group_ = client_rules::adhoc_key_group(info.preconfigured_group, {});
    if (mcdata_protected() && !mcdata_media_security_group_.empty()) {
      try {
        mcdata_media_key_ = gmk_for(mcdata_media_security_group_);
      } catch (const std::exception &error) {
        event("mcdata_media_key_unavailable",
              {{"group", info.calling_group}, {"key_group", mcdata_media_security_group_}, {"reason", error.what()}});
      }
    }
  }
  if (mcdata_protected() && !adhoc) {
    if (!info.calling_group.empty()) {
      try {
        mcdata_media_key_ = mcdata_gmk_for(info.calling_group);
      } catch (const std::exception &error) {
        // No GMK of the group yet: the session has no key, and protected media of it is refused when it arrives.
        event("mcdata_media_key_unavailable", {{"group", info.calling_group}, {"reason", error.what()}});
      }
    } else {
      expire_data_keys();
      for (const auto &[id, context] : mcdata_pcks_)
        if (context.peer == info.calling_user) mcdata_media_key_ = context.key;
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.3.2.2, clause 9.2.4.2.2 and clause 10.2.5.2.2: the SDP answer and the MSRP connection to the
// server's stream (TS 24.582 clauses 6.1.1.3.1 2. and 3., 6.1.2.3, 7.1.3.1). RFC 4145 section 4 with RFC 6135 section 4:
// an offer "actpass" or "passive" is answered "active", port 9 (the active endpoint does not listen), and this client
// connects and binds the connection; an offer "active" is answered "passive" with the port and MSRP URI of a listening
// endpoint, and the server connects to it (its binding SEND checked against the offer's a=path, mcdata_media_await);
// within the pre-established session (TS 24.582 clause 12.1) that endpoint is the session's own. The protocol is the
// offer's, "TCP/TLS/MSRP" for TLS (clause 9.2.3.2.2 1)b)): this client then the TLS client or server (RFC 4975 section
// 14) with its own credentials.
void Client::mcdata_media_answer_offer(SipResponse &response, const SipMessage &invite, const MsrpMedia &offer,
                                       const std::string &address, bool file_transfer, bool adhoc_session) {
  MsrpMedia answer;
  answer.address = address;
  answer.secure = offer.secure;
  const auto peer = msrp::parse_uri(offer.path);
  const bool passive = offer.setup == "active";
  const bool pre_listener = passive && mcdata_pre_ && mcdata_pre_->listener &&
                            invite.dialog_id == mcdata_pre_->dialog && mcdata_pre_->local.secure == offer.secure;
  if (pre_listener) {
    // TS 24.582 clause 12.1: the communication uses the session's MSRP media, its listener lent to it.
    mcdata_media_ = std::move(mcdata_pre_->listener);
    mcdata_media_on_pre_listener_ = true;
    mcdata_media_->set_callbacks(mcdata_media_callbacks(false));
    answer.port = mcdata_media_->port();
    answer.path = mcdata_media_->local().text();
  } else if (passive) {
    const auto tls = mcdata_msrp_tls(peer.host, offer.fingerprint);
    const auto local = mcdata_media_->listen(address, mcdata_media_callbacks(false), offer.secure ? &tls : nullptr);
    answer.port = local.port;
    answer.path = local.text();
  } else {
    answer.port = 9; // RFC 4145: the active endpoint does not listen
    answer.path = msrp::Uri{address, msrp::random_ident(), "tcp", 9, offer.secure}.text();
  }
  answer.setup = passive ? "passive" : "active";
  if (answer.secure) answer.fingerprint = mcdata_msrp_fingerprint(); // RFC 4975 section 14.4
  // TS 24.282 clause 9.2.4.2.2 step 1c: "a=sendrecv" for an SDS session (one-to-one, group, ad hoc); clause
  // 9.2.3.2.2 step 1d: "a=recvonly" for a standalone SDS or a file
  answer.direction = mcdata_media_session_ || adhoc_session ? "sendrecv" : "recvonly";
  answer.accept_types = {mcdata::signalling_mime, mcdata::payload_mime};
  if (file_transfer) {
    // TS 24.282 clause 10.2.5.2.2: the answer names the signalling type and repeats the file selector.
    answer.accept_types = {mcdata::signalling_mime};
    answer.file_selector = offer.file_selector;
    answer.file_transfer_id = offer.file_transfer_id; // RFC 5547 clause 8.2.2
  }
  mcdata_media_answer_ = msrp_sdp(answer, 1);
  response.local_sdp = mcdata_media_answer_;
  mcdata_media_dialog_ = invite.dialog_id;
  if (passive) {
    mcdata_media_await(peer, offer.fingerprint);
    return;
  }
  const auto local = msrp::parse_uri(answer.path);
  schedule([this, peer, local, fingerprint = offer.fingerprint] {
    if (!mcdata_media_) return;
    mcdata_media_role_ = "active";
    if (mcdata_media_result_.is_object()) mcdata_media_result_["msrp_role"] = "active";
    const auto tls = mcdata_msrp_tls(peer.host, fingerprint);
    try {
      mcdata_media_->connect(peer, local, mcdata_media_callbacks(false), peer.secure ? &tls : nullptr);
    } catch (const std::exception &error) {
      event("mcdata_media_failed", {{"reason", error.what()}});
    }
  });
}

//------------------------------------------------------------------------------
// RFC 6135 section 4 with TS 24.582 clauses 6.1.1.2.1 2.b, 6.1.1.3.1 2., 6.1.2.2.1 2.b and 7.1.2.1 2)b): this client is
// the passive endpoint; the peer of the SDP connects. RFC 4975 sections 5.4 and 7.3: only a connection whose first
// SEND names this session in To-Path and the peer's a=path in From-Path is the communication's (another is answered
// 481 and closed); what this client sends waits for it (mcdata_media_tick), at most mcdata_media_accept_limit.
void Client::mcdata_media_await(const msrp::Uri &peer, const std::string &fingerprint) {
  mcdata_media_role_ = "passive";
  mcdata_media_->expect_peer(peer, fingerprint); // RFC 4975 section 14.4: an msrps connector checked by it
  mcdata_media_accept_deadline_ = std::chrono::steady_clock::now() + mcdata_media_accept_limit;
  if (mcdata_media_result_.is_object()) mcdata_media_result_["msrp_role"] = "passive";
  event("mcdata_media_awaiting_connection",
        {{"peer", peer.text()}, {"local", mcdata_media_->local().text()}, {"secure", mcdata_media_->local().secure}});
}

//------------------------------------------------------------------------------
// Helper: the MSRP callbacks of the communication: received SENDs (mcdata_media_incoming), the failure, "sent" (a
// communication this client originated ends once its SENDs are answered, TS 24.582 clause 6.1.1.2.1), the refusal of
// a SEND (mcdata_media_tick).
msrp::Endpoint::Callbacks Client::mcdata_media_callbacks(bool originating) {
  msrp::Endpoint::Callbacks callbacks{
      [this](const msrp::Message &received) { mcdata_media_incoming(received); },
      [this](std::string_view reason) { event("mcdata_media_failed", {{"reason", std::string(reason)}}); },
      {},
      {},
      [this, originating](unsigned status, std::string_view comment) {
        mcdata_media_refused_ = McdataMsrpRefusal{status, std::string(comment), originating};
      }};
  if (originating) callbacks.sent = [this] { mcdata_media_acknowledged_ = true; };
  return callbacks;
}

//------------------------------------------------------------------------------
// RFC 4975 section 14: the client's credentials and trust for MSRP over TLS (the files of its SIP and HTTP flows).
msrp::TlsConfig Client::mcdata_msrp_tls(const std::string &peer_host, const std::string &fingerprint) const {
  const auto tls = cfg_.value("tls", Json::object());
  msrp::TlsConfig config;
  config.ca_file = tls.value("ca_file", std::string());
  config.cert_file = tls.value("cert_file", std::string());
  config.key_file = tls.value("key_file", std::string());
  config.expected_name = cfg_.value("mcdata", Json::object()).value("msrp_tls_name", peer_host);
  config.expected_fingerprint = fingerprint;
  return config;
}

//------------------------------------------------------------------------------
// RFC 8122 section 5: the fingerprint of the client's own certificate (tls.cert_file), for an msrps SDP.
std::string Client::mcdata_msrp_fingerprint() const {
  try {
    return msrp::certificate_fingerprint(cfg_.value("tls", Json::object()).value("cert_file", std::string()));
  } catch (const std::exception &) {
    return {};
  }
}

//------------------------------------------------------------------------------
// Helper: whether this client's MSRP offers are "TCP/TLS/MSRP" (mcdata.msrp_tls).
bool Client::mcdata_msrp_offer_tls() const { return cfg_.value("mcdata", Json::object()).value("msrp_tls", false); }

//------------------------------------------------------------------------------
// TS 24.582 clause 12.1: the pre-established session's listener, lent to the communication, goes back to the session
// once the communication's connection ends (the session keeps listening for the next one); any other endpoint is
// closed.
void Client::mcdata_media_release_endpoint() {
  if (mcdata_media_on_pre_listener_ && mcdata_media_ && mcdata_pre_ && !mcdata_pre_->listener) {
    mcdata_media_->disconnect();
    mcdata_media_->set_callbacks({[this](const msrp::Message &message) { mcdata_media_incoming(message); },
                                  [this](std::string_view reason) {
                                    event("mcdata_pre_session_msrp_failed", {{"reason", std::string(reason)}});
                                  },
                                  {}});
    mcdata_pre_->listener = std::move(mcdata_media_);
  }
  mcdata_media_on_pre_listener_ = false;
  mcdata_media_accept_deadline_ = {};
  mcdata_media_.reset();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.8.1.17: release the communication over the media plane (SIP BYE request) and return the
// communication states.
void Client::mcdata_media_close(const std::vector<SipHeader> &bye_headers) {
  if (mcdata_media_pre_) {
    // TS 24.282 clause 9.2.5.4.1.1: a communication within the pre-established session is left by a REFER "BYE",
    // also while it is still being established (the REFER accepted, no re-INVITE "establish-success" yet); the
    // session stays.
    mcdata_media_dialog_.clear();
    schedule([this, bye_headers] { mcdata_pre_leave(bye_headers); }); // the Reason of a release (24.2.3.2.1 8A))
  } else if (!mcdata_media_dialog_.empty()) {
    const auto dialog = mcdata_media_dialog_;
    mcdata_media_dialog_.clear();
    schedule([this, dialog, bye_headers] { sip_.bye(dialog, {}, bye_headers); });
  }
  mcdata_media_pre_ = false;
  mcdata_media_release_endpoint();
  ++mcdata_media_serial_; // the notifications of its messages now go by SIP MESSAGE (TS 24.282 clause 9.2.4.2.4)
  mcdata_media_pending_.clear();
  mcdata_media_role_.clear();
  mcdata_media_session_ = false;
  mcdata_session_emergency_ = false;
  mcdata_session_imminent_ = false;
  mcdata_session_group_.clear();
  mcdata_session_adhoc_ = false;
  mcdata_media_file_.clear();
  mcdata_media_offered_ = nullptr;
  mcdata_media_key_.reset();
  mcdata_media_security_group_.clear();
  mcdata_media_peer_.clear();
  mcdata_priority_released();
}

//------------------------------------------------------------------------------
// The priority states on the release of the communication, by the user or the server, granted or still being
// established: TS 24.282 clauses 6.2.8.1.17 and 6.2.8.1.18 (client_rules::priority_released).
void Client::mcdata_priority_released() {
  auto s = client_rules::priority_released({mdeg_, mdegc_, mdea_, mdig_, mdigc_, mdepc_, mdepp_, mdpea_});
  mdpea_ = s.mdpea; // TS 24.282 clause 6.2.8.1.18 1)c)
  mdeg_ = s.mdeg;
  mdegc_ = s.mdegc;
  mdea_ = s.mdea;
  mdig_ = s.mdig;
  mdigc_ = s.mdigc;
  mdepc_ = s.mdepc;
  mdepp_ = s.mdepp;
  if (mcdata_pre_) {
    mcdata_pre_->priority.clear();
    mcdata_pre_->before.reset();
  }
}

//------------------------------------------------------------------------------
// TS 24.582 clauses 6.1.1.3.2 and 6.1.2.6: the MCData bodies of a received MSRP SEND: an SDS NOTIFICATION, or an SDS
// message whose DATA PAYLOAD is verified (TS 33.180 clause 8.5.5) and opened (TS 33.180 clause 8.5.4).
void Client::mcdata_media_incoming(const msrp::Message &message) {
  if (message.content_type == mcdata::file_mime) return mcdata_media_file_received(message.body);
  auto bodies = message.parts();
  if (mcdata_signalling_key()) {
    std::vector<BodyPart> parts;
    for (const auto &[type, value] : bodies) parts.push_back({type, value});
    try {
      parts = mcdata_open_signalling(std::move(parts));
    } catch (const std::exception &error) {
      ++mcdata_signalling_refused_;
      event("mcdata_signalling_refused", {{"media", true}, {"reason", error.what()}});
      return;
    }
    bodies.clear();
    for (const auto &part : parts) bodies[part.content_type] = part.body;
  }
  const auto signalling = bodies.find(std::string(mcdata::signalling_mime));
  if (signalling == bodies.end()) return;
  try {
    if (mcdata::message_type(signalling->second) == mcdata::MessageType::SdsNotification) {
      // TS 24.582 clause 6.1.2.5: an in-band disposition notification of this session.
      const auto notice = mcdata::decode_sds_notification(signalling->second);
      bounded_push(mcdata_media_notifications_,
                   {{"from", notice.sender ? Json(*notice.sender) : Json(mcdata_media_result_.value("from", ""))},
                    {"type", static_cast<int>(notice.type)},
                    {"message_id", mcdata::uuid_text(notice.message)},
                    {"group", mcdata_media_group_}});
      event("mcdata_session_notification_received",
            {{"message_id", mcdata::uuid_text(notice.message)}, {"type", static_cast<int>(notice.type)}});
      return;
    }
    const auto sds = mcdata::decode_sds_signalling(signalling->second);
    // TS 24.282 clause 6.2.2.1 3): an SDS this client sends in the session continues the session's conversation, the
    // one of the first SDS received in it when this client has none yet (a session it did not start)
    if (mcdata_media_session_ && mcdata_media_conversation_ == mcdata::Uuid{} && sds.conversation != mcdata::Uuid{})
      mcdata_media_conversation_ = sds.conversation;
    Json received = {{"message_id", mcdata::uuid_text(sds.message)},
                     {"conversation_id", mcdata::uuid_text(sds.conversation)},
                     {"from", mcdata_media_result_.is_object() ? mcdata_media_result_.value("from", "") : ""},
                     {"group", mcdata_media_group_},
                     {"key_group", mcdata_media_security_group_},
                     {"payloads", Json::array()}};
    std::string data_body;
    if (const auto data = bodies.find(std::string(mcdata::payload_mime)); data != bodies.end())
      data_body = data->second;
    if (sds.sender) received["from"] = *sds.sender;
    received["authenticated"] = false;
    if (!data_body.empty() && (static_cast<std::uint8_t>(data_body[0]) & 0x80)) {
      try {
        data_body = mcdata_verify(data_body, received.at("from").get<std::string>());
        received["authenticated"] = true;
      } catch (const std::exception &error) {
        ++mcdata_signature_failures_;
        event("mcdata_signature_rejected", {{"from", received.at("from")}, {"reason", error.what()}, {"media", true}});
        return;
      }
    }
    // A protected DATA PAYLOAD (bit 7) is opened with the PCK of the peer or the GMK
    // of the group; one that cannot be opened is not rendered.
    if (!data_body.empty() && (static_cast<std::uint8_t>(data_body[0]) & 0x40)) {
      try {
        received["dppk_id"] = keying::payload_key_id(
            std::span(reinterpret_cast<const std::uint8_t *>(data_body.data()), data_body.size()));
        data_body = mcdata_open(data_body, mcdata_media_origin());
        received["protected"] = true;
      } catch (const std::exception &error) {
        ++mcdata_protection_failures_;
        event("mcdata_payload_undecryptable", {{"reason", error.what()}, {"media", true}});
        return;
      }
    } else if (mcdata_protected() && !mcdata_media_security_group_.empty()) {
      // TS 24.282 clause 24.2.2.1.2 step 6: a payload in the clear on an end-to-end protected ad hoc group is not
      // rendered.
      ++mcdata_protection_failures_;
      event("mcdata_payload_unprotected", {{"key_group", mcdata_media_security_group_}, {"media", true}});
      return;
    } else
      received["protected"] = false;
    const auto payload = data_body.empty() ? mcdata::DataPayload{} : mcdata::decode_data_payload(data_body);
    for (const auto &part : payload.payloads)
      received["payloads"].push_back(
          {{"content_type", static_cast<int>(part.type)},
           {"text", part.type == mcdata::ContentType::Text ? Json(part.data) : Json(nullptr)},
           {"bytes", part.data.size()}});
    if (sds.sender) received["from"] = *sds.sender; // any participant of a session may send
    received["disposition"] = static_cast<int>(sds.disposition);
    bounded_push(mcdata_media_received_, received);
    event("mcdata_media_sds_received",
          {{"message_id", received.at("message_id")}, {"bytes", message.body.size()}, {"from", received.at("from")}});
    // TS 24.582 clauses 6.1.1.3.2 and 6.1.2.6: the message is handled as one of the signalling plane (TS 24.282
    // clause 9.2.1.2), its disposition request by clause 9.2.1.3 (TDU1, the display indication); mcdata_notify sends
    // the notification in this session while it lasts (TS 24.582 clause 6.1.2.5), else by SIP MESSAGE (12.2.1.1).
    const auto id = mcdata::uuid_text(sds.message);
    if (mcdata_received_.contains(id)) return;
    Json kept = {{"message_id", id},
                 {"conversation_id", received.at("conversation_id")},
                 {"in_reply_to", sds.in_reply_to ? Json(mcdata::uuid_text(*sds.in_reply_to)) : Json(nullptr)},
                 {"from", received.at("from")},
                 {"group", mcdata_media_group_},
                 {"request_type", mcdata_media_session_ ? "sds-session" : "sds-media"},
                 {"application_id", sds.application_id ? Json(*sds.application_id) : Json(nullptr)},
                 {"disposition", static_cast<int>(sds.disposition)},
                 {"displayed", false},
                 {"notified", Json::array()},
                 {"date_time", sds.date_time},
                 {"protected", received.value("protected", false)},
                 {"dppk_id", received.value("dppk_id", Json(nullptr))},
                 {"authenticated", received.value("authenticated", false)},
                 {"plane", "media"},
                 {"session_serial", mcdata_media_session_ ? Json(mcdata_media_serial_) : Json(nullptr)}};
    mcdata::Info info;
    info.calling_user = received.at("from").get<std::string>();
    info.calling_group = mcdata_media_group_;
    if (!mcdata_sds_accepted(kept, sds, id, info)) return; // as on the signalling plane (TS 24.582 clause 6.1.2.6)
    mcdata_deliver_sds(kept, sds, payload, id, info);
  } catch (const std::exception &error) {
    event("mcdata_media_sds_discarded", {{"reason", error.what()}});
  }
}

//------------------------------------------------------------------------------
// TS 24.582 clause 7.1.3.2: the file is complete, so it is kept and its metadata checked.
void Client::mcdata_media_file_received(const std::string &transferred) {
  Json file = mcdata_media_offered_.is_object() ? mcdata_media_offered_ : Json::object();
  // RFC 5547: the size and hash describe what was transferred; a protected file is
  // then opened (TS 33.180 clause 8.5.4) and stored in clear.
  const auto expected_transfer = file.value("sha256", std::string{});
  const bool transfer_verified = expected_transfer.empty() || expected_transfer == sha256_hex(transferred);
  std::string contents = transferred;
  const bool adhoc = mcdata_media_result_.is_object() && mcdata_media_result_.value("adhoc", false);
  if (mcdata_protected() && (!adhoc || !mcdata_media_security_group_.empty())) {
    try {
      contents = mcdata_open_file(transferred, mcdata_media_origin());
      file["protected"] = true;
    } catch (const std::exception &error) {
      ++mcdata_protection_failures_;
      event("mcdata_file_undecryptable", {{"reason", error.what()}, {"media", true}});
      file["state"] = "undecryptable";
      bounded_push(mcdata_media_files_, file);
      mcdata_media_offered_ = nullptr;
      return;
    }
  }
  const auto directory = std::filesystem::path(cfg_.at("status_file").get<std::string>()).parent_path() / "media-files";
  std::filesystem::create_directories(directory);
  const auto name = file.value("name", std::string("file"));
  const auto target = directory / std::filesystem::path(name).filename();
  const bool saved = save_file(target, contents);
  const auto size = file.value("bytes", std::uint64_t{0});
  file["path"] = target.string();
  file["received_bytes"] = transferred.size();
  file["plain_bytes"] = contents.size();
  file["plain_sha256"] = sha256_hex(contents);
  file["hash_verified"] = expected_transfer.empty() ? Json(nullptr) : Json(transfer_verified);
  file["state"] = !saved                                                     ? "unsaved"
                  : transfer_verified && (!size || size == transferred.size()) ? "received"
                                                                               : "corrupt";
  bounded_push(mcdata_media_files_, file);
  event("mcdata_media_file_received",
        {{"message_id", file.value("message_id", "")}, {"bytes", contents.size()}, {"state", file.at("state")}});
  // TS 24.282 clause 12.2.1.1 with clause 6.2.3.2: the completion notification travels on the signalling plane.
  if (file.value("completion_requested", false) && !file.value("from", std::string{}).empty()) {
    try {
      mcdata_fd_notify(file, mcdata::FdNotificationType::Completed);
    } catch (const std::exception &error) {
      failure(std::string("FD completion notification: ") + error.what());
    }
  }
  mcdata_media_offered_ = nullptr;
}

//------------------------------------------------------------------------------
// TS 24.582 clauses 6.1.1.2.1 and 7.1.2.1: the MSRP loop: send the pending SDS or file once the connection is bound,
// and end a standalone transfer once its SEND is answered.
void Client::mcdata_media_tick() {
  // TS 24.282 clause 18.3.1.1 1)f): the MSRP listener of the pre-established session's "actpass" offer.
  if (mcdata_pre_ && mcdata_pre_->listener) mcdata_pre_->listener->poll();
  if (!mcdata_media_) return;
  mcdata_media_->poll();
  if (mcdata_media_accept_deadline_ != std::chrono::steady_clock::time_point{}) {
    if (mcdata_media_->connected()) {
      mcdata_media_accept_deadline_ = {};
      event("mcdata_media_connection_accepted",
            {{"local", mcdata_media_->local().text()}, {"secure", mcdata_media_->secure()}});
    } else if (std::chrono::steady_clock::now() > mcdata_media_accept_deadline_) {
      // RFC 6135 section 4: the active peer never bound a connection: the communication cannot go on (released, as on
      // a failed transfer, TS 24.282 clause 9.2.3.2.3).
      mcdata_media_accept_deadline_ = {};
      event("mcdata_media_failed", {{"reason", "no MSRP connection from the peer within " +
                                                   std::to_string(mcdata_media_accept_limit.count()) + " s"}});
      if (mcdata_media_result_.is_object()) mcdata_media_result_["state"] = "msrp-timeout";
      mcdata_media_close({{"Reason", "SIP;cause=480;text=\"transmission failed\""}});
      return;
    }
  }
  if (!mcdata_media_pending_.empty() && mcdata_media_->connected()) {
    // TS 24.582 clause 6.1.1.2.1: the payload follows the binding of the connection.
    mcdata_media_->send_parts(mcdata_seal_msrp(mcdata_media_pending_));
    mcdata_media_pending_.clear();
    mcdata_media_result_["state"] = "sent";
    event("mcdata_media_sds_delivered", {{"message_id", mcdata_media_message_id_}});
  }
  if (!mcdata_media_file_.empty() && mcdata_media_->connected()) {
    // TS 24.582 clause 7.1.2.1: the file is the body of the SEND, chunked as needed.
    mcdata_media_->send(std::string(mcdata::file_mime), mcdata_media_file_);
    mcdata_media_result_["state"] = "sent";
    event("mcdata_media_file_transferred",
          {{"message_id", mcdata_media_message_id_}, {"bytes", mcdata_media_file_.size()}});
    mcdata_media_file_.clear();
  }
  if (mcdata_media_refused_) {
    const auto refusal = *std::exchange(mcdata_media_refused_, std::nullopt);
    mcdata_media_send_failed(refusal);
    return;
  }
  if (mcdata_media_acknowledged_) {
    mcdata_media_acknowledged_ = false;
    // TS 24.582 clause 6.1.1.2.1: a standalone transfer ends once its SEND is answered; an SDS
    // session stays open until the user closes it (TS 24.282 clause 9.2.4).
    if (!mcdata_media_session_) {
      const bool file = mcdata_media_result_.is_object() && mcdata_media_result_.value("file", false);
      mcdata_media_result_["state"] = "delivered";
      // TS 24.282 clause 9.2.3.2.3, on the media plane's "successfully transferred" indication: a BYE with the
      // Reason SIP, cause 200, text "transmission succeeded" (RFC 3326)
      if (file)
        mcdata_media_close();
      else
        mcdata_media_close({{"Reason", "SIP;cause=200;text=\"transmission succeeded\""}});
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.582 clauses 6.1.1.2.1 p5, 6.1.2.5.1 p3 and 7.1.2.1 p4 (a non-200 MSRP response to a SEND: the error handled as
// RFC 4975 says, the user told that the message, notification or file could not be sent, the SIP session terminated)
// with TS 24.282 clauses 9.2.3.2.3 p7 (a standalone SDS), 9.2.4.2.3 p9 (an SDS session) and 10.2.5.2.3 p8 (a file):
// the media plane's "not sent successfully" indication releases the communication this client originated with a BYE
// whose Reason is SIP, cause 480, text "transmission failed" (RFC 3326). A refused SEND of a communication this client
// answered (an SDS or notification it sent in a session it was invited to) is reported to the user; the session stays.
void Client::mcdata_media_send_failed(const McdataMsrpRefusal &refusal) {
  mcdata_media_acknowledged_ = false;
  const bool file = mcdata_media_result_.is_object() && mcdata_media_result_.value("file", false);
  const bool session = mcdata_media_session_;
  if (mcdata_media_result_.is_object()) {
    mcdata_media_result_["state"] = "send-failed";
    mcdata_media_result_["msrp_status"] = refusal.status;
    mcdata_media_result_["msrp_comment"] = refusal.comment;
  }
  bounded_push(mcdata_media_send_failures_, {{"message_id", mcdata_media_message_id_},
                                             {"status", refusal.status},
                                             {"comment", refusal.comment},
                                             {"file", file},
                                             {"session", session},
                                             {"originating", refusal.originating}});
  event("mcdata_media_send_failed", {{"message_id", mcdata_media_message_id_},
                                     {"status", refusal.status},
                                     {"file", file},
                                     {"session", session}});
  // TS 24.582 clause 6.1.1.2.1 p5 2. / 6.1.2.5.1 p3 2. / 7.1.2.1 p4: the user is told
  failure(std::string(file ? "the file" : "the SDS message") + " could not be sent: MSRP " +
          std::to_string(refusal.status) + (refusal.comment.empty() ? "" : " " + refusal.comment));
  // TS 24.282 clauses 9.2.3.2.3 p7 1)-3), 9.2.4.2.3 p9 1)-3), 10.2.5.2.3 p8 1)-3) (TS 24.582 6.1.1.2.1 p5 3.)
  if (refusal.originating) mcdata_media_close({{"Reason", "SIP;cause=480;text=\"transmission failed\""}});
}

} // namespace mcx
