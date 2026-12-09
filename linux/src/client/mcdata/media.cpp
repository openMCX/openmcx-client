//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// MCData communications over the media plane, originating MCData client side: standalone SDS, SDS sessions (with
// their emergency and imminent peril priority) and FD over MSRP (member functions of Client).
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 24.582 V19.0.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19),
// RFC 4975 (MSRP), RFC 5547 (file transfer), RFC 3261 (SIP).

#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.3.2.1 step 2 and TS 33.180 clause 8.4: a one-to-one offer carries a new PCK when there is no
// security context with the peer; a group communication uses the GMK. TS 24.282 clause 24.2.2.1.1 with clause 24.1: an
// ad hoc group communication ("adhoc=<ad hoc group>") uses the GMK of the preconfigured group this client expects for
// it (mcdata_adhoc_key_group; its INVITE then asks for <end-to-end-security>, and the 2xx must name that group); it
// stays in the clear when there is none.
void Client::mcdata_media_protect(MsrpMedia &offer, const std::string &target, bool group, bool adhoc) {
  mcdata_media_key_.reset();
  mcdata_media_security_group_.clear();
  mcdata_media_peer_ = group || adhoc ? std::string{} : target;
  mcdata_krr_peer_ = mcdata_media_peer_;
  if (!mcdata_protected()) return;
  if (adhoc) {
    const auto key_group = mcdata_adhoc_key_group(target.substr(6));
    if (key_group.empty()) return;
    mcdata_media_key_ = gmk_for(key_group);
    mcdata_media_security_group_ = key_group;
    return;
  }
  if (group) {
    mcdata_media_key_ = mcdata_gmk_for(target);
    return;
  }
  auto [key, message] = mcdata_pck_for(target);
  mcdata_media_key_ = key;
  offer.key_mgmt = message;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.6.3.2: the DATA PAYLOAD sent over the media plane, protected with the PCK or GMK of the
// communication and optionally signed (TS 33.180 clauses 8.5.4 and 8.5.5).
std::string Client::mcdata_media_payload(const std::string &encoded) {
  return mcdata_sign(mcdata_media_key_ ? mcdata_seal(encoded, *mcdata_media_key_) : encoded);
}

//------------------------------------------------------------------------------
// Helper: who sent what arrives on the media plane: the peer of a one-to-one
// communication, or the group of a group one.
mcdata::Info Client::mcdata_media_origin() const {
  mcdata::Info info;
  info.calling_user = mcdata_media_peer_;
  info.calling_group = !mcdata_media_group_.empty() ? mcdata_media_group_ : mcdata_session_group_;
  info.preconfigured_group = mcdata_media_security_group_; // TS 24.282 clause 24.2.2.1.2 step 6: an ad hoc group's
  return info;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.3.2.3 steps 1 to 4: the media feature tags, ICSI and Contact of a SIP INVITE request for SDS.
std::vector<SipHeader> Client::mcdata_media_headers() const {
  // The contact is the engine's own, with the MCData feature
  // tags: it becomes the remote target of the dialog, so it has to name the user
  // and the transport the endpoint actually listens on.
  const auto contact =
      "<" + sip_.contact_target() + ">;+g.3gpp.mcdata.sds;+g.3gpp.icsi-ref=\"" + url_encode(mcdata::sds_icsi) + "\"";
  return {{"Accept-Contact", "*;+g.3gpp.mcdata.sds;require;explicit"},
          {"Accept-Contact", "*;+g.3gpp.icsi-ref=\"" + url_encode(mcdata::sds_icsi) + "\";require;explicit"},
          {"P-Preferred-Service", mcdata::sds_icsi},
          {"Contact", contact}};
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.3.2.1 step 1 with TS 24.582 clause 6.1.1.2.1: listen for the MSRP connection and build the
// "m=message" SDP offer ("a=sendonly", "a=setup:actpass").
MsrpMedia Client::mcdata_media_offer() {
  mcdata_media_ = std::make_unique<msrp::Endpoint>();
  const auto address = resolve_ipv4(cfg_.at("media").at("advertise"));
  const auto local = mcdata_media_->listen(
      address, {[this](const msrp::Message &message) { mcdata_media_incoming(message); },
                [this](std::string_view reason) { event("mcdata_media_failed", {{"reason", std::string(reason)}}); },
                [this] { mcdata_media_acknowledged_ = true; },
       {},
       [this](unsigned status, std::string_view comment) {
         mcdata_media_refused_ = McdataMsrpRefusal{status, std::string(comment), true};
       }});
  MsrpMedia media;
  media.address = address;
  media.port = local.port;
  media.path = local.text();
  media.setup = "actpass"; // TS 24.282 clause 9.2.3.2.1 step 1g
  media.direction = "sendonly";
  media.accept_types = {mcdata::signalling_mime, mcdata::payload_mime};
  return media;
}

//------------------------------------------------------------------------------
// TS 24.582 clause 6.1.1.2.1: the answer decides which endpoint connects.
void Client::mcdata_media_connect(const MsrpMedia &answer) {
  const auto peer = msrp::parse_uri(answer.path);
  if (answer.setup == "active") {
    mcdata_media_role_ = "passive"; // the peer connects to the listener we already hold
    return;
  }
  mcdata_media_role_ = "active";
  const auto local = msrp::parse_uri(mcdata_media_->local().text());
  mcdata_media_->connect(
      peer, local,
      {[this](const msrp::Message &message) { mcdata_media_incoming(message); },
       [this](std::string_view reason) { event("mcdata_media_failed", {{"reason", std::string(reason)}}); },
       [this] { mcdata_media_acknowledged_ = true; },
       {},
       [this](unsigned status, std::string_view comment) {
         mcdata_media_refused_ = McdataMsrpRefusal{status, std::string(comment), true};
       }});
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.4.2.3: an SDS session (one-to-one, group or ad hoc group) over the media plane, optionally an
// emergency or imminent peril communication; unlike a standalone SDS (TS 24.282 clause 9.2.3.2.3) it stays open, and
// any participant may send into it.
void Client::mcdata_open_session(const std::string &target, bool group, const std::string &priority, bool with_alert) {
  if (!mcdata_authorized_) throw std::runtime_error("an SDS session requires MCData service authorisation");
  if (mcdata_media_) throw std::runtime_error("an MCData media plane session is already open");
  // TS 24.282 clause 24.2.2.1.1: target "adhoc=<ad hoc group>" opens an ad hoc group SDS session, which is no
  // pre-arranged group communication (no group document check, no <mcdata-request-uri> of the target text: clause
  // 24.2.2.1.1 5)e)ii) puts the ad hoc group's identity there, clause 24.2.5.1.1 for a rejoin)
  const bool adhoc = target.starts_with("adhoc=");
  if (adhoc) group = false;
  if (adhoc) mcdata_require_adhoc_service(); // TS 24.282 clause 24.2.2.1.1 p1 1), 2) (24.2.5.1.1 follows it)
  if (group) mcdata_group_sds_allowed(target, 0, true, true); // TS 24.282 clause 9.2.4.2.3 8)a), a1); 11.1
  mcdata_media_retry_ = [this, target, group, priority, with_alert] {
    mcdata_open_session(target, group, priority, with_alert);
  };
  const bool emergency = priority == "emergency", imminent = priority == "imminent";

  if (adhoc && (emergency || imminent))
    throw std::runtime_error("ad hoc group emergency and imminent peril communications are not implemented");
  if (imminent && !group) throw std::runtime_error("imminent peril applies to group communications");

  // TS 24.282 clause 6.2.8.3.1.1 for a one-to-one communication, clause 6.2.8.1.8 for a group one.
  if (emergency && group)
    require_mcdata_group_priority(true, target); // TS 24.282 clause 6.2.8.1.8 1)
  else if (emergency)
    require_mcdata_profile({"allow-emergency-private-call"});
  if (imminent) require_mcdata_group_priority(false, target); // TS 24.282 clause 6.2.8.1.8 (imminent peril) 1)
  mcdata::Info info;
  info.request_type = adhoc ? "adhoc-group-sds-session" : group ? "group-sds-session" : "one-to-one-sds-session";
  info.client_id = client_id();
  if (group) info.request_uri = mcdata_last_group_ = target; // mcdata_last_group_: TS 24.282 clause 16.2.1.1 p3
  const auto participants = adhoc ? mcdata_adhoc_target(target.substr(6), info) : std::vector<std::string>{};
  // TS 24.282 clause 24.2.5.1.1 with 24.2.2.1.1 5)e)ii): a rejoin names the ad hoc group the session's 2xx gave
  if (adhoc && !mcdata_rejoin_uri_.empty() && info.request_uri.empty() && mcdata_adhoc_last_.is_object())
    info.request_uri = mcdata_adhoc_last_.value("group", std::string{});
  // TS 24.282 clauses 9.2.5.2.1.1 and 9.2.5.3.1.1: within the pre-established session when there is one to use, a
  // priority communication included (clauses 9.2.5.2.1.1 1a), 9.2.5.3.1.1 3A)-3D)); the states before the request are
  // kept for an "establish-fail" (clause 9.2.5.2.1.1 2)i)).
  // TS 24.282 clause 24.2.2.2.1 (24.2.5.2.1 for a rejoin): an ad hoc group SDS session within the session, for a list
  // of users or criteria (or a rejoin); one naming only a known ad hoc group goes on demand (see pre_established.cpp).
  const bool pre = mcdata_pre_usable() &&
                   (adhoc ? !mcdata_rejoin_uri_.empty() || !participants.empty() || !info.participant_criteria.empty() ||
                                info.adhoc_alert_group == true
                          : mcdata_rejoin_uri_.empty());
  if (pre)
    mcdata_pre_->before = McdataPreSession::States{mdegc_, mdeg_,   mdea_,
                                                   mdigc_, mdig_,   mdepc_,
                                                   mdepp_, mcdata_emergency_, mcdata_priority_group_, mdpea_};
  mcdata_session_priority_state(info, target, group, emergency, imminent, with_alert);
  auto offer = pre ? mcdata_pre_media("sendrecv") : mcdata_media_offer();
  offer.direction = "sendrecv"; // TS 24.282 clause 9.2.4.2.1 step 1c: an SDS session, one-to-one, group or ad hoc
  mcdata_media_protect(offer, target, group, adhoc);
  // TS 24.282 clause 24.2.2.1.1 step 7 c) iii): "if end-to-end security needs to be established for the MCData adhoc
  // group session, the <end-to-end-security> element set to "true"".
  if (adhoc && !mcdata_media_security_group_.empty()) info.end_to_end_security = true;
  std::vector<BodyPart> parts{{mcdata::info_mime, mcdata::info_xml(info)}};
  if (adhoc) {
    if (!participants.empty()) parts.push_back({resource_lists_mime, resource_list_xml(participants)});
  } else if (!group) {
    parts.push_back({resource_lists_mime, private_call_resource_list(target)});
  }
  if (with_alert && info.alert == true) {
    // TS 24.282 clause 6.2.5.1 (6.2.8.1.1 3)b), 6.2.8.3.2 3)b)): the location information that goes with an emergency
    // alert.
    parts.push_back({mcdata::location_mime, emergency_location_xml(mcdata_emergency_location(), true)});
  }
  auto headers = mcdata_media_headers();

  // TS 24.282 clauses 6.2.8.3.3, 6.2.8.1.2 and 6.2.8.1.12: the priority of the request.
  if (emergency || imminent) {
    for (const auto &header : mcdata_priority_headers(imminent ? "imminent_peril" : "emergency"))
      headers.push_back(header);
  } else if (group && !adhoc && (mcdata_priority_group_.empty() || mcdata_priority_group_ == target)) {
    // TS 24.282 clause 9.2.4.2.3 8)e)-f) with clauses 6.2.8.1.2 1) and 6.2.8.1.12: on a group in the in-progress
    // emergency (MDEG 2) or imminent peril (MDIG 2) state every communication of the user has that priority.
    if (mdeg_ == 2)
      for (const auto &header : mcdata_priority_headers("emergency")) headers.push_back(header);
    else if (mdig_ == 2)
      for (const auto &header : mcdata_priority_headers("imminent_peril")) headers.push_back(header);
  }
  mcdata_session_group_ = group ? target : std::string{};
  mcdata_session_adhoc_ = adhoc;
  mcdata_media_session_ = true;
  mcdata_media_conversation_ = mcdata::random_uuid(); // one conversation for the session
  mcdata_media_result_ = {{"target", target},       {"group", group ? target : std::string{}},
                          {"status", nullptr},      {"state", "inviting"},
                          {"session", true},        {"adhoc", adhoc},
                          {"emergency", emergency}, {"imminent", imminent},
                          {"priority", priority}};
  // TS 24.282 clause 24.2.5.1.1: a rejoin goes to the MCData session identity of the ad hoc group session
  const auto request_uri = mcdata_rejoin_uri_.empty() ? mcdata_service() : mcdata_rejoin_uri_;
  if (adhoc) mcdata_adhoc_last_ = {{"target", target}, {"criteria", info.participant_criteria}, {"uri", ""}};
  if (pre && adhoc) {
    mcdata_pre_adhoc_refer(info, mcdata_rejoin_uri_.empty() ? participants : std::vector<std::string>{}, offer,
                           mcdata_rejoin_uri_);
  } else if (pre) {
    // TS 24.282 clause 9.2.5.3.1.1 3B) / 3D): the Resource-Priority (clauses 6.2.8.1.2, 6.2.8.1.12) for a group in
    // the in-progress or confirm-pending state; clause 9.2.5.2.1.1 asks for none for a one-to-one communication, which
    // carries the emergency one of clause 6.2.8.3.3 as on demand (clause 9.2.4.2.3 7)d)).
    std::vector<SipHeader> priority_headers;
    for (const auto &header : headers)
      if (header.name == "Resource-Priority") priority_headers.push_back(header);
    std::vector<BodyPart> extra_parts;
    for (const auto &part : parts)
      if (part.content_type == mcdata::location_mime) extra_parts.push_back(part);
    mcdata_pre_refer(target, info, offer, extra_parts, priority_headers,
                     emergency ? "emergency" : imminent ? "imminent" : "");
  } else {
    mcdata_media_dialog_ = sip_.invite_sdp(
        request_uri, msrp_sdp(offer, 1), mcdata_seal_signalling(parts),
        [this](const SipResponse &raw) { mcdata_session_answered(raw); }, headers);
  }
  event("mcdata_session_opened",
        {{"target", target}, {"group", group}, {"adhoc", adhoc}, {"priority", priority}, {"pre_established", pre}});
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.8.3.2 (one-to-one emergency), clause 6.2.8.1.1 (emergency group, with an optional emergency
// alert) and clause 6.2.8.1.9 (imminent peril group): the priority of an SDS session request and the states it moves.
void Client::mcdata_session_priority_state(mcdata::Info &info, const std::string &target, bool group, bool emergency,
                                           bool imminent, bool with_alert) {
  if (emergency && !group) {
    // TS 24.282 clause 6.2.8.3.2: the request carries <emergency-ind> and the state moves to MDEPC 2.
    info.emergency = true;
    info.alert = false; // 4): no emergency alert requested
    if (with_alert) {
      if (mcdata_private_alert_authorised(target)) {
        // 3)a): an authorised emergency alert (clause 6.2.8.3.1.3): <alert-ind> "true", MDPEA 2; 3)b) the location
        // information goes with it (mcdata_open_session)
        info.alert = true;
        mdpea_ = 2;
      } else {
        // 3) not executed (an unauthorised alert): no <alert-ind>
        info.alert.reset();
        status_["mcdata_alert_not_allowed"] = {{"target", target}, {"reason", "TS 24.282 clause 6.2.8.3.1.3"}};
        event("mcdata_alert_not_allowed", {{"target", target}, {"reason", "TS 24.282 clause 6.2.8.3.1.3"}});
      }
    }
    mdepc_ = 2;
    if (mdepp_ != 2) mdepp_ = 3; // TS 24.282 clause 6.2.8.3.2 5)
    mcdata_session_emergency_ = true;
    mcdata_emergency_ = true;
  } else if (emergency) {
    mcdata_priority_group_ = target;
    // TS 24.282 clause 6.2.8.1.1: an emergency group communication, with the MCData emergency state set.
    info.emergency = true;
    // <alert-ind>: with the MCData emergency state clear (p2 3)a), 4)), or set and the alert state "MDEA 1: no-alert"
    // (p1 3)a), 4)), "true" for an alert the user asked for, "false" otherwise. With the state set and an alert of the
    // user's already outstanding (MDEA 2, 3 or 4) neither applies: no <alert-ind>, and the alert state is left alone.
    const bool alert_ind = !mcdata_emergency_ || mdea_ == 1;
    if (alert_ind)
      info.alert = with_alert;
    else
      info.alert.reset();
    mdegc_ = 2;
    if (mdeg_ != 2) mdeg_ = 4;
    mcdata_session_emergency_ = true;
    mcdata_emergency_ = true;
    if (with_alert && alert_ind) {
      // TS 24.282 clause 6.2.8.1.1 step 3: the alert needs its own authorisation (clause 6.2.8.1.6) and location.
      require_mcdata_profile({"allow-activate-emergency-alert"});
      mdea_ = 2; // MDEA 2: emergency-alert-confirm-pending
      mcdata_alert_group_ = target;
    }
  } else if (imminent) {
    mcdata_priority_group_ = target;
    // TS 24.282 clause 6.2.8.1.9: an imminent peril group communication; no MCData emergency state.
    info.imminent_peril = true;
    mdigc_ = 2;
    if (mdig_ != 2) mdig_ = 4;
    mcdata_session_imminent_ = true;
  }
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 9.2.3.2.3 and 10.2.5.2.3: the response to the INVITE of a standalone SDS or file over the media
// plane (what names it in the error): the MSRP connection on a 2xx, the release on a failure.
void Client::mcdata_media_answered(const SipResponse &raw, const char *what) {
  const auto response = mcdata_opened_response(raw);
  if (response.status_code < 200) return;
  mcdata_media_result_["status"] = response.status_code;
  mcdata_media_result_["warning"] = std::string(get_header(response.headers, "Warning"));
  if (response.status_code == 488 && mcdata_kms_redirect(response)) return;
  if (response.status_code >= 300) {
    mcdata_media_result_["state"] = "rejected";
    if (mcdata_media_priority_request_) { // TS 24.282 clause 10.2.5.2.3: 6.2.8.1.5 / 6.2.8.3.5
      mcdata_priority_response(response);
      if (mdepc_ == 2 || mdepc_ == 3) {
        mdepc_ = 1;                   // TS 24.282 clause 6.2.8.3.5 1)
        if (mdepp_ == 3) mdepp_ = 1; // TS 24.282 clause 6.2.8.3.5 2)
      }
      mcdata_media_priority_request_ = false;
    }
    mcdata_media_close();
    failure(std::string("media plane ") + what + ": " + std::to_string(response.status_code));
    return;
  }
  if (mcdata_media_priority_request_) { // TS 24.282 clause 10.2.5.2.3: 6.2.8.1.4 / 6.2.8.3.4
    if (mdepc_ == 2) {
      mdepp_ = 2; // TS 24.282 clause 6.2.8.3.4 1)
      mdepc_ = 3; // TS 24.282 clause 6.2.8.3.4 2)
    }
    mcdata_priority_response(response);
    mcdata_media_priority_request_ = false;
  }
  mcdata_krr_count_ = 0;
  try {
    mcdata_adhoc_answered(response); // before the MSRP connection: a 2xx that disagrees on the security sends nothing
    for (const auto &part : response.parts)
      if (part.content_type.starts_with("application/sdp")) {
        mcdata_media_connect(parse_msrp_sdp(part.body));
        mcdata_media_result_["state"] = "connecting";
      }
  } catch (const std::exception &error) {
    mcdata_media_result_["state"] = "sdp-failed";
    failure(error.what());
    mcdata_media_close();
  }
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.4.2.3: the response to an SDS session request: the MSRP connection on a 2xx (with the
// granted emergency condition, clause 6.2.8.3.4, and priority, clause 6.2.8.1.4), the release on a failure.
void Client::mcdata_session_answered(const SipResponse &raw) {
  const auto response = mcdata_opened_response(raw);
  if (response.status_code < 200) return;
  mcdata_media_result_["status"] = response.status_code;
  mcdata_media_result_["warning"] = std::string(get_header(response.headers, "Warning"));
  if (response.status_code == 488 && mcdata_kms_redirect(response)) return;
  if (response.status_code >= 300) {
    mcdata_media_result_["state"] = "rejected";
    mcdata_priority_response(response);
    mcdata_media_close();
    failure("SDS session: " + std::to_string(response.status_code));
    return;
  }
  try {
    mcdata_adhoc_answered(response); // before the MSRP connection, as for a standalone SDS
    for (const auto &part : response.parts)
      if (part.content_type.starts_with("application/sdp")) {
        mcdata_media_connect(parse_msrp_sdp(part.body));
        mcdata_media_result_["state"] = "open";
      }
    // TS 24.282 clause 25.2 2): the MCData session identity of the group session (the focus's Contact)
    mcdata_session_uri_ = contact_uri_of(get_header(raw.headers, "Contact"));
    if (mcdata_session_adhoc_ && mcdata_adhoc_last_.is_object()) mcdata_adhoc_last_["uri"] = mcdata_session_uri_;
    // TS 24.282 clause 6.2.8.3.4: the emergency condition is granted by the 2xx: 1) MDEPP 2, 2) MDEPC 3.
    if (mdepc_ == 2) {
      mdepp_ = 2;
      mdepc_ = 3;
    }
    mcdata_priority_response(response); // TS 24.282 clause 6.2.8.1.4
  } catch (const std::exception &error) {
    failure(error.what());
    mcdata_media_close();
  }
}

//------------------------------------------------------------------------------
// A re-INVITE inside an open session changes its priority: TS 24.282 clauses 6.2.8.4.4 and 6.2.8.4.3
// for a one-to-one communication, clauses 6.2.8.1.1, 6.2.8.1.3, 6.2.8.1.9 and 6.2.8.1.11
// for the emergency and imminent peril states of a group.
void Client::mcdata_session_priority(bool emergency, bool enable, bool with_alert) {
  if (!mcdata_media_ || !mcdata_media_session_ || mcdata_media_dialog_.empty())
    throw std::runtime_error("no MCData SDS session is open");
  const bool group = !mcdata_session_group_.empty();
  if (mcdata_session_adhoc_)
    throw std::runtime_error("ad hoc group emergency and imminent peril communications are not implemented");
  if (!emergency && !group) throw std::runtime_error("imminent peril applies to group communications");
  if (group) return mcdata_group_priority(emergency, enable, with_alert);
  if (enable)
    require_mcdata_profile({"allow-emergency-private-call"}); // TS 24.282 clause 6.2.8.3.1.1
  else
    require_mcdata_profile({"allow-cancel-private-emergency-call"}); // TS 24.282 clause 6.2.8.3.1.2
  if (enable == mcdata_session_emergency_)
    throw std::runtime_error(enable ? "the session is already an emergency communication"
                                    : "the session is not an emergency communication");
  mcdata::Info info;
  info.request_type = "one-to-one-sds-session";
  info.client_id = client_id();
  info.emergency = enable;
  if (enable) info.alert = false; // TS 24.282 clause 6.2.8.4.4 -> 6.2.8.3.2 4)
  bool sent_originated_by = false, keep_emergency = false;
  if (enable) {
    // TS 24.282 clause 6.2.8.4.4 with clause 6.2.8.3.2: 1) the MCData emergency state, MDEPC 2 and 5) MDEPP 3 unless 2
    mdepc_ = 2;
    if (mdepp_ != 2) mdepp_ = 3;
    mcdata_emergency_ = true;
    // 6.2.8.3.2 3): an emergency alert requested with the upgrade and authorised (clause 6.2.8.3.1.3): <alert-ind>
    // "true", MDPEA 2 and b) the location information
    if (with_alert && mcdata_private_alert_authorised(mcdata_media_result_.value("target", std::string{}))) {
      info.alert = true;
      mdpea_ = 2;
    } else if (with_alert) {
      info.alert.reset();
      event("mcdata_alert_not_allowed", {{"reason", "TS 24.282 clause 6.2.8.3.1.3"}});
    }
  } else if (mdepc_ != 3 && !mcdata_private_alert_originator_.empty()) {
    // TS 24.282 clause 6.2.8.4.3 3) -> 6.2.8.3.8: the peer's emergency (and its alert) cancelled by this user: 1)
    // <emergency-ind> "false", 2) MDEPP 3, 3) the alert only when its cancellation is authorised (6.2.8.3.1.3)
    mdepp_ = 3;
    if (with_alert && mcdata_private_alert_cancel_authorised()) {
      info.alert = false;                                   // 3)a)
      info.originated_by = mcdata_private_alert_originator_; // 3)b)
      sent_originated_by = true;
    } else if (with_alert) {
      status_["mcdata_alert_cancel_not_allowed"] = {{"reason", "TS 24.282 clause 6.2.8.3.1.3"}};
      event("mcdata_alert_cancel_not_allowed", {{"originated_by", mcdata_private_alert_originator_}});
    }
  } else if (mdpea_ == 1) {
    // TS 24.282 clause 6.2.8.3.6 p2 (MDPEA 1): 1) <emergency-ind> "false", 2) the MCData emergency state cleared, 3)
    // MDEPP 3
    mcdata_emergency_ = false;
    mdepp_ = 3;
  } else if (!with_alert) {
    mdepp_ = 3; // TS 24.282 clause 6.2.8.3.6 p4 (the communication only): 1), 2); the emergency state stays set
    keep_emergency = true;
  } else {
    // TS 24.282 clause 6.2.8.3.6 p6 (the alert as well): 2) authorised: a) <alert-ind> "false", b) MDPEA 4; 3) not
    // authorised: the user told; 4) MDEPP 3
    if (mcdata_private_alert_cancel_authorised()) {
      info.alert = false;
      mdpea_ = 4;
    } else {
      status_["mcdata_alert_cancel_not_allowed"] = {{"reason", "TS 24.282 clause 6.2.8.3.1.3"}};
      event("mcdata_alert_cancel_not_allowed", {{"originated_by", mcdata_user()}});
    }
    mdepp_ = 3;
    mcdata_emergency_ = false; // 5)
  }
  auto headers = mcdata_media_headers();

  // TS 24.282 clause 6.2.8.3.3: the emergency priority applies while the condition is requested or granted.
  for (const auto &header : mcdata_priority_headers()) headers.push_back(header);
  const bool emergency_request = enable;
  const auto offer = mcdata_media_->local();
  MsrpMedia media;
  media.address = resolve_ipv4(cfg_.at("media").at("advertise"));
  media.port = mcdata_media_->port();
  media.path = offer.text();
  media.setup = "actpass";
  media.direction = "sendonly";
  media.accept_types = {mcdata::signalling_mime, mcdata::payload_mime};
  // TS 24.282 clauses 6.2.8.4.3 5) / 6.2.8.4.4 4) (NOTE 1 / NOTE): within the pre-established session (clauses
  // 9.2.5.2.1.3, 9.2.5.2.1.4) the offer is the session's media as negotiated.
  const auto offer_sdp = mcdata_media_pre_ && mcdata_pre_ ? mcdata_pre_sdp("actpass") : msrp_sdp(media, 1);
  std::vector<BodyPart> parts{{mcdata::info_mime, mcdata::info_xml(info)}};
  if (enable && info.alert == true) // TS 24.282 clause 6.2.8.3.2 3)b), 6.2.5.1
    parts.push_back({mcdata::location_mime, emergency_location_xml(mcdata_emergency_location(), true)});
  sip_.reinvite_sdp(
      mcdata_media_dialog_, offer_sdp, mcdata_seal_signalling(parts),
      [this, emergency_request, sent_originated_by, keep_emergency](const SipResponse &raw) {
        const auto response = mcdata_opened_response(raw);
        if (response.status_code < 200) return;
        // TS 24.282 clause 6.2.8.4.3 (2xx) 4): the own alert's cancellation confirmed (MDPEA 4, no <originated-by>, no
        // warning 149): MDPEA 1
        if (!emergency_request && response.status_code < 300 && mdpea_ == 4 && !sent_originated_by &&
            !info_pending(response))
          mdpea_ = 1;
        mcdata_media_result_["emergency_status"] = response.status_code;
        mcdata_media_result_["emergency_warning"] = std::string(get_header(response.headers, "Warning"));
        if (response.status_code >= 300) {
          if (emergency_request) {
            if (mdpea_ == 2) mdpea_ = 1; // TS 24.282 clause 6.2.8.3.5 3)
            // TS 24.282 clause 6.2.8.4.4 p4 -> clause 6.2.8.3.5: 1) MDEPC 1; 2) MDEPP 3 -> MDEPP 1
            mdepc_ = mcdata_session_emergency_ ? 3 : 1;
            if (mdepp_ == 3) mdepp_ = 1;
          } else {
            // TS 24.282 clause 6.2.8.4.3, 4xx: 1) <emergency-ind> "true" in the body, or 3) no body: MDEPP 2 (the
            // communication stays an emergency one, NOTE 2)
            std::optional<mcdata::Info> body;
            for (const auto &part : response.parts)
              if (part.content_type == mcdata::info_mime) body = mcdata::parse_info(part.body);
            if (!body || body->emergency == true) mdepp_ = 2;
            // 2): <alert-ind> "true" in the body and no <originated-by> in the re-INVITE: MDPEA 3
            if (body && body->alert == true && !sent_originated_by) mdpea_ = 3;
            mdepc_ = mcdata_session_emergency_ ? 3 : 1;
          }
          failure("session emergency: " + std::to_string(response.status_code));
          return;
        }
        mcdata_session_emergency_ = emergency_request;
        mcdata_media_result_["emergency"] = emergency_request;
        mdepc_ = emergency_request ? 3 : 1; // TS 24.282 clause 6.2.8.3.4 2) / 6.2.8.4.3 (2xx) 3)
        mdepp_ = emergency_request ? 2 : 1; // TS 24.282 clause 6.2.8.3.4 1) / 6.2.8.4.3 (2xx) 2)
        if (!emergency_request && !keep_emergency) mcdata_emergency_ = false;
        if (emergency_request && mdpea_ == 2) mdpea_ = info_pending(response) ? 2 : 3; // 6.2.8.3.4 3)
        event("mcdata_session_emergency", {{"emergency", emergency_request}, {"state", mdepc_name(mdepc_)}});
      },
      headers);
  event("mcdata_session_emergency_requested", {{"emergency", emergency_request}});
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 6.2.8.1.1, 6.2.8.1.3, 6.2.8.1.9 and 6.2.8.1.11: the group counterpart: the in-progress emergency
// or imminent peril state of the group of this session is raised or cancelled with a re-INVITE.
void Client::mcdata_group_priority(bool emergency, bool enable, bool with_alert) {
  if (enable) require_mcdata_group_priority(emergency, mcdata_session_group_); // TS 24.282 clause 6.2.8.1.8
  // TS 24.282 clause 6.2.8.1.7: cancelling the group's emergency state is left to local policy (no profile right).
  if (!emergency && !enable) require_mcdata_profile({"allow-cancel-imminent-peril"}); // TS 24.282 clause 6.2.8.1.10
  if (emergency && enable && mdeg_ == 2) throw std::runtime_error("the group is already in an emergency state");
  if (emergency && !enable && mdeg_ != 2) throw std::runtime_error("the group is not in an emergency state");
  if (!emergency && enable && mdig_ == 2) throw std::runtime_error("the group is already in an imminent peril state");
  if (!emergency && !enable && mdig_ != 2) throw std::runtime_error("the group is not in an imminent peril state");
  mcdata::Info info;
  info.request_type = "group-sds-session";
  info.client_id = client_id();
  info.request_uri = mcdata_session_group_;
  const int mdea_before = mdea_; // TS 24.282 clause 6.2.7.2 p6 3)
  if (emergency) {
    info.emergency = enable;
    info.alert = false;
    if (enable) { // TS 24.282 clause 6.2.8.1.1
      // with the MCData emergency state set and an alert of the user's outstanding (not "MDEA 1"), neither step 3 nor
      // step 4 applies: no <alert-ind> (as in mcdata_session_priority_state)
      if (mcdata_emergency_ && mdea_ != 1) info.alert.reset();
      mdegc_ = 2;
      if (mdeg_ != 2) mdeg_ = 4;
      mcdata_emergency_ = true;
      // TS 24.282 clause 6.2.7.1 3)a) -> 6.2.8.1.1 step 3: an emergency alert the user asked for with the upgrade,
      // authorised (clause 6.2.8.1.6) and no alert of the user's own (MDEA 1): <alert-ind> "true", MDEA 2; the location
      // of the alert is the <Report> of clause 6.2.7.1 step 7. Otherwise step 4: <alert-ind> "false".
      if (with_alert && mdea_ == 1) {
        require_mcdata_profile({"allow-activate-emergency-alert"});
        info.alert = true;
        mdea_ = 2; // MDEA 2: emergency-alert-confirm-pending
        mcdata_alert_group_ = mcdata_session_group_;
      }
    } else if (mdegc_ != 3 && !mcdata_group_alert_originator_.empty()) {
      // TS 24.282 clause 6.2.7.2 3) -> 6.2.8.1.14: another user's emergency (and alert) cancelled by this user
      mdeg_ = 3;
      info.alert.reset();
      if (with_alert) {
        require_mcdata_profile({"allow-cancel-emergency-alert"}); // TS 24.282 clause 6.2.8.1.6
        info.alert = false;
        info.originated_by = mcdata_group_alert_originator_;
      }
    } else if (mdea_ == 1) { // TS 24.282 clause 6.2.8.1.3 p3 (the first case): MDEA 1
      info.alert.reset();       // p3 1): <emergency-ind> "false" only
      mdeg_ = 3;                // p3 3)
      mcdata_emergency_ = false; // p3 2)
    } else if (!with_alert) {
      // TS 24.282 clause 6.2.8.1.3 p4 (the second case): an alert is outstanding, only the communication is cancelled;
      // the MCData emergency state stays set (NOTE 3). 1) <emergency-ind> "false" only: no <alert-ind> "false", which
      // would cancel the alert at the controlling function (clause 6.3.7.1.1 4)b)ii)) while it stays outstanding here.
      info.alert.reset();
      mdeg_ = 3; // p4 2)
    } else {
      // TS 24.282 clause 6.2.8.1.3 p5 (the third case): the communication and the user's own alert are cancelled
      if (mcdata_alert_cancel_authorised()) { // p5 2), clause 6.2.8.1.6
        info.alert = false;                   // p5 2)a)
        mdea_ = 4;                            // p5 2)b)
        mcdata_emergency_ = false;            // p5 2)c)
      }
      mdeg_ = 3; // p5 4)
    }
  } else {
    info.imminent_peril = enable;
    if (enable) { // TS 24.282 clause 6.2.8.1.9
      mdigc_ = 2;
      if (mdig_ != 2) mdig_ = 4;
    } else { // TS 24.282 clause 6.2.8.1.11
      mdig_ = 3;
    }
  }
  auto headers = mcdata_media_headers();

  // TS 24.282 clauses 6.2.8.1.2 and 6.2.8.1.12: a cancellation carries the normal priority.
  const char *level = !enable ? "normal" : emergency ? "emergency" : "imminent_peril";
  for (const auto &header : mcdata_priority_headers(level)) headers.push_back(header);
  // the media this client already holds: within the pre-established session, the session's as negotiated
  std::string offer_sdp = mcdata_media_pre_ && mcdata_pre_ ? mcdata_pre_sdp("actpass") : mcdata_media_answer_;
  if (offer_sdp.empty()) {
    MsrpMedia media;
    media.address = resolve_ipv4(cfg_.at("media").at("advertise"));
    media.port = mcdata_media_->port();
    media.path = mcdata_media_->local().text();
    media.setup = "actpass";
    media.direction = "sendonly";
    media.accept_types = {mcdata::signalling_mime, mcdata::payload_mime};
    offer_sdp = msrp_sdp(media, 1);
  }
  sip_.reinvite_sdp(
      mcdata_media_dialog_, offer_sdp, mcdata_seal_signalling({{mcdata::info_mime, mcdata::info_xml(info)}}),
      [this, emergency, enable, mdea_before, originated_by = !info.originated_by.empty()](const SipResponse &raw) {
        const auto response = mcdata_opened_response(raw);
        if (response.status_code < 200) return;
        mcdata_media_result_["priority_status"] = response.status_code;
        mcdata_media_result_["priority_warning"] = std::string(get_header(response.headers, "Warning"));
        if (response.status_code >= 300) {
          if (enable) {
            mcdata_priority_response(response); // TS 24.282 clause 6.2.8.1.5
          } else {
            // TS 24.282 clauses 6.2.7.2 and 6.2.7.3 (4xx, 5xx, 6xx): the cancel was refused.
            std::optional<mcdata::Info> body;
            for (const auto &part : response.parts)
              if (part.content_type == mcdata::info_mime) body = mcdata::parse_info(part.body);
            if (emergency) {
              mdeg_ = 2; // TS 24.282 clause 6.2.7.2 p6 1)
              if (!originated_by && body && body->alert == true)
                mdea_ = 3; // TS 24.282 clause 6.2.7.2 p6 2): the own alert stays initiated
              else if (!originated_by && (!body || !body->alert.has_value()))
                mdea_ = mdea_before; // TS 24.282 clause 6.2.7.2 p6 3): MDEA reverts to its value before the cancel
            } else if (!body || body->imminent_peril == true) {
              mdig_ = 2; // 6.2.7.3 4xx
            }
          }
          failure("group priority: " + std::to_string(response.status_code));
          return;
        }
        if (enable) {
          mcdata_priority_response(response); // TS 24.282 clause 6.2.8.1.4
        } else if (emergency) {
          mdeg_ = 1;  // TS 24.282 clause 6.2.7.2 p4 2)
          mdegc_ = 1; // TS 24.282 clause 6.2.7.2 p4 3)
          // TS 24.282 clause 6.2.7.2 p4 4): the own alert's cancel granted (no <originated-by>, no warning 149)
          if (mdea_ == 4 && !originated_by && !info_pending(response)) {
            mdea_ = 1;
            mcdata_own_alerts_.erase(mcdata_session_group_); // TS 24.282 clause 16.2.1.2 p3
          }
          mcdata_session_emergency_ = false;
        } else {
          mdig_ = 1;
          mdigc_ = 1;
          mcdata_session_imminent_ = false;
        }
        mcdata_media_result_["emergency"] = mcdata_session_emergency_;
        mcdata_media_result_["imminent"] = mcdata_session_imminent_;
        event("mcdata_group_priority", {{"emergency", mdeg_ == 2},
                                        {"imminent", mdig_ == 2},
                                        {"state", emergency ? mdeg_name(mdeg_) : mdig_name(mdig_)}});
      },
      headers);
  event("mcdata_group_priority_requested", {{"emergency", emergency}, {"enable", enable}});
}

//------------------------------------------------------------------------------
// TS 24.582 clause 6.1.2.4: an SDS message inside an open session.
void Client::mcdata_session_send(const std::string &text, mcdata::DispositionRequest disposition,
                                 std::optional<mcdata::Uuid> in_reply_to, std::optional<std::uint8_t> application) {
  if (!mcdata_media_ || !mcdata_media_session_) throw std::runtime_error("no MCData SDS session is open");
  require_mcdata_profile({"allow-transmit-data"});
  // TS 24.282 clause 6.2.2.1 (DATA PAYLOAD) 2) with clause 6.6.3.2: end-to-end security required for a one-to-one
  // communication, the DATA PAYLOAD carries the Security parameters and Payload IE. A one-to-one session holding no
  // PCK (its INVITE carried no MIKEY I_MESSAGE this client could take, mcdata_media_session_state) cannot meet it: the
  // SDS is not sent, never sent in clear.
  if (mcdata_protected() && !mcdata_media_key_ && mcdata_session_group_.empty() && mcdata_media_group_.empty() &&
      !mcdata_session_adhoc_) {
    event("mcdata_session_sds_not_sent", {{"reason", "no PCK for the one-to-one session"}});
    throw std::runtime_error("end-to-end security is required and the one-to-one SDS session holds no PCK "
                             "(TS 24.282 clause 6.2.2.1): the SDS is not sent in clear");
  }
  mcdata::SdsSignalling signalling;
  signalling.date_time = static_cast<std::uint64_t>(std::time(nullptr));
  // TS 24.282 clause 6.2.2.1 2), 3) and table 15.2.9-1 (a UUID uniquely identifying the conversation, never the nil
  // UUID): the session's conversation, or a new one when this client has none yet (a session it did not start, no
  // SDS received in it)
  if (mcdata_media_conversation_ == mcdata::Uuid{}) mcdata_media_conversation_ = mcdata::random_uuid();
  signalling.conversation = mcdata_media_conversation_;
  signalling.message = mcdata::random_uuid();
  signalling.in_reply_to = in_reply_to; // TS 24.582 clause 6.1.1.2.2 1.e.
  signalling.disposition = disposition;
  signalling.application_id = application; // TS 24.282 clause 6.2.2.1 7)a)
  signalling.sender = mcdata_user(); // any participant may send, so the sender is named
  mcdata::DataPayload payload{{{mcdata::ContentType::Text, text}}};
  mcdata_media_->send_parts(
      mcdata_seal_msrp({{std::string(mcdata::signalling_mime), mcdata::encode(signalling)},
                        {std::string(mcdata::payload_mime), mcdata_media_payload(mcdata::encode(payload))}}));
  const auto id = mcdata::uuid_text(signalling.message);
  bounded_push(mcdata_media_sent_,
               {{"message_id", id}, {"text", text}, {"disposition", static_cast<int>(disposition)}});
  event("mcdata_session_sds_sent", {{"message_id", id}, {"disposition", static_cast<int>(disposition)}});
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 10.2.5.2.1 and 10.2.5.2.3 with TS 24.582 clause 7.1.2: offer the file on an MSRP
// stream, with its metadata in the SDP file attributes of RFC 5547.
void Client::mcdata_send_file_media(const std::string &target, bool group, const std::string &path, bool mandatory,
                                    bool completion, const std::optional<std::string> &application_metadata,
                                    const std::string &priority, const FdMediaIds &ids) {
  if (!mcdata_authorized_) throw std::runtime_error("file distribution requires MCData service authorisation");
  require_mcdata_profile({"allow-transmit-data"}); // TS 24.282 clause 11.1 step 1
  // TS 24.282 clause 10.2.5.2.3 8)a0) (one-to-one, 6.2.8.3.1.1), 9)c)-d) (group, 6.2.8.1.8): an emergency or imminent
  // peril file distribution
  const bool emergency = priority == "emergency", imminent = priority == "imminent";
  if (imminent && !group) throw std::runtime_error("imminent peril applies to group communications");
  if ((emergency || imminent) && target.starts_with("adhoc="))
    throw std::runtime_error("ad hoc group emergency and imminent peril communications are not implemented");
  if (emergency && group)
    require_mcdata_group_priority(true, target); // TS 24.282 clause 6.2.8.1.8 1)
  else if (emergency)
    require_mcdata_profile({"allow-emergency-private-call"});
  if (imminent) require_mcdata_group_priority(false, target); // TS 24.282 clause 6.2.8.1.8 (imminent peril) 1)
  if (mcdata_media_) throw std::runtime_error("an MCData media plane session is already open");
  std::ifstream file(path, std::ios::binary);
  if (!file) throw std::runtime_error("cannot read " + path);
  std::string contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  const auto name = std::filesystem::path(path).filename().string();
  const bool adhoc = target.starts_with("adhoc="); // TS 24.282 clause 24.2.2.1.1 step 6
  if (adhoc) mcdata_require_adhoc_service();       // TS 24.282 clause 24.2.2.1.1 p1 1), 2)
  if (group && !adhoc) mcdata_group_fd_allowed(target, contents.size()); // TS 24.282 clause 10.2.5.2.3 9)a), a1)
  if (!group) mcdata_one_to_one_fd_allowed(contents.size());             // TS 24.282 clause 11.1 4)
  MsrpMedia protection;
  mcdata_media_protect(protection, target, group, adhoc);
  const auto plain_bytes = contents.size();

  // RFC 5547: the size and hash selectors describe what is transferred, which for a
  // protected file is its series of Protected Payload messages.
  if (mcdata_media_key_) contents = mcdata_seal_file(contents, *mcdata_media_key_);
  const auto metadata =
      mcdata::file_metadata(name, contents.size(), "application/octet-stream", "", 0, sha256_hex(contents));
  mcdata::Info info;
  info.request_type = adhoc ? "adhoc-group-fd-session" : group ? "group-fd" : "one-to-one-fd";
  info.client_id = client_id();
  if (group) info.request_uri = mcdata_last_group_ = target; // mcdata_last_group_: TS 24.282 clause 16.2.1.1 p3
  // TS 24.282 clause 10.2.5.2.3 8)b)ii)B) / 9)b)iv): the functional alias in use, while it is active for the user.
  if (!mcdata_alias_in_use_.empty() && mcdata_aliases_active_.contains(mcdata_alias_in_use_))
    info.functional_alias = mcdata_alias_in_use_;
  const auto participants = adhoc ? mcdata_adhoc_target(target.substr(6), info) : std::vector<std::string>{};
  // TS 24.282 clause 24.2.2.1.1 step 6 e) ii) C): <end-to-end-security> "true" for a protected ad hoc group file.
  if (adhoc && !mcdata_media_security_group_.empty()) info.end_to_end_security = true;
  mcdata_media_priority_request_ = emergency || imminent;
  if (mcdata_media_priority_request_) mcdata_session_priority_state(info, target, group, emergency, imminent, false);
  mcdata::FdSignalling signalling; // TS 24.282 clause 6.2.2.3: no Payload IE, no metadata IE
  signalling.date_time = static_cast<std::uint64_t>(std::time(nullptr));
  // TS 24.282 clause 6.2.2.3 2), 3): a new conversation, or the existing one the file continues; 5) the InReplyTo
  // message ID of a reply; 6), 7): no application IE for the user, else a) the Application ID or b) the Extended
  // application ID of the intended application
  signalling.conversation = ids.conversation.value_or(mcdata::random_uuid());
  signalling.message = mcdata::random_uuid();
  signalling.in_reply_to = ids.in_reply_to;
  signalling.application_id = ids.application;
  signalling.extended_application_id = ids.extended_application;
  signalling.mandatory_download = mandatory;
  signalling.completion_requested = completion;
  signalling.application_metadata = application_metadata; // TS 24.282 clause 6.2.2.3 10)
  // TS 24.282 clause 24.2.2.2.1 (steps 7, 12, 13): an ad hoc group FD within the pre-established session when there is
  // one to use, for a list of users, criteria or the ad hoc group of an emergency alert (one naming only a known ad hoc
  // group goes on demand, as an SDS does): the offer is the session's MSRP media with the file attributes of clause
  // 10.2.5.2.1, and the file goes over the session's MSRP connection once the REFER is accepted.
  const bool pre = adhoc && mcdata_pre_usable() &&
                   (!participants.empty() || !info.participant_criteria.empty() || info.adhoc_alert_group == true);
  auto offer = pre ? mcdata_pre_media("sendonly") : mcdata_media_offer();
  offer.direction = "sendonly"; // TS 24.282 clause 10.2.5.2.1
  offer.key_mgmt = protection.key_mgmt;
  offer.accept_types = {mcdata::signalling_mime}; // TS 24.282 clause 10.2.5.2.1 step 1e
  offer.file_selector =
      metadata.substr(std::strlen("file-selector:"), metadata.find("\r\n") - std::strlen("file-selector:"));
  offer.file_date = "creation:\"" + mcdata::date_time_5322(static_cast<std::uint64_t>(std::time(nullptr))) + "\"";
  offer.file_description = name;
  offer.file_transfer_id = random_id(); // RFC 5547 clause 8.2.1: a new transfer in every offer
  mcdata_media_file_ = contents;
  mcdata_media_message_id_ = mcdata::uuid_text(signalling.message);
  std::vector<BodyPart> parts{{mcdata::info_mime, mcdata::info_xml(info)}};
  if (adhoc) {
    if (!participants.empty()) parts.push_back({resource_lists_mime, resource_list_xml(participants)});
  } else if (!group) {
    parts.push_back({resource_lists_mime, private_call_resource_list(target)});
  }
  parts.push_back({mcdata::signalling_mime, mcdata::encode(signalling)});
  auto headers = mcdata_fd_headers();
  headers.push_back({"Contact", "<" + sip_.contact_target() + ">;+g.3gpp.mcdata.fd;+g.3gpp.icsi-ref=\"" +
                                    url_encode(mcdata::fd_icsi) + "\""});
  // TS 24.282 clause 10.2.5.2.3 8)d) (6.2.8.3.3), 9)e)-f) (6.2.8.1.2, 6.2.8.1.12): the Resource-Priority
  if (emergency || imminent) {
    for (const auto &header : mcdata_priority_headers(imminent ? "imminent_peril" : "emergency")) headers.push_back(header);
  } else if (group && !adhoc && (mcdata_priority_group_.empty() || mcdata_priority_group_ == target)) {
    if (mdeg_ == 2)
      for (const auto &header : mcdata_priority_headers("emergency")) headers.push_back(header);
    else if (mdig_ == 2)
      for (const auto &header : mcdata_priority_headers("imminent_peril")) headers.push_back(header);
  }
  mcdata_media_result_ = {{"message_id", mcdata_media_message_id_},
                          {"target", target},
                          {"group", group ? target : std::string{}},
                          {"status", nullptr},
                          {"state", "inviting"},
                          {"file", true},
                          {"name", name},
                          {"bytes", contents.size()},
                          {"sha256", sha256_hex(contents)},
                          {"mandatory", mandatory},
                          {"adhoc", adhoc},
                          {"protected", mcdata_media_key_.has_value()},
                          {"plain_bytes", plain_bytes},
                          {"dppk_id", mcdata_media_key_ ? Json(mcdata_media_key_->csb_id) : Json(nullptr)}};
  if (pre) {
    mcdata_media_result_["pre_established"] = true;
    mcdata_pre_adhoc_refer(info, participants, offer, {}, mcdata::encode(signalling));
  } else {
    mcdata_media_dialog_ = sip_.invite_sdp(
        mcdata_service(), msrp_sdp(offer, 1), mcdata_seal_signalling(parts),
        [this](const SipResponse &raw) { mcdata_media_answered(raw, "FD"); },
        headers);
  }
  event("mcdata_media_file_sent", {{"message_id", mcdata_media_message_id_},
                                   {"target", target},
                                   {"bytes", contents.size()},
                                   {"mandatory", mandatory},
                                   {"pre_established", pre}});
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.3.2.3 with TS 24.582 clause 6.1.1.2: a standalone SDS message whose payload is text, sent over
// the media plane (the request built from the text).
void Client::mcdata_send_media_sds(const std::string &target, const std::string &text, bool group,
                                   std::optional<unsigned> priority, mcdata::DispositionRequest disposition) {
  SdsRequest request;
  request.type = target.starts_with("adhoc=") ? "ad-hoc-group-sds" : group ? "group-sds" : "one-to-one-sds";
  request.target = target;
  request.text = text;
  request.priority = priority;
  request.disposition = disposition;
  mcdata_send_media_sds(request);
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.1.1 p2/2): the plane of a one-to-one or group standalone SDS: the media plane when the payload
// (the Payload IE's contents less its content type octet, clause 9.2.2.3.1 NOTE 4) is larger than the
// <max-payload-size-sds-cplane-bytes> of the MCData service configuration, whatever its content type (TS 24.582 clause
// 6.1.1.2.3 1.b.i.: TEXT, BINARY, HYPERLINKS or LOCATION) and whether it goes to the user or an application (6.1.1.2.2
// 1.f.) or replies to another SDS (6.1.1.2.2 1.e.); otherwise the signalling control plane (clause 9.2.2.2.1).
void Client::mcdata_send_sds_on_plane(const SdsRequest &request) {
  const bool candidate = (request.type == "one-to-one-sds" || request.type == "group-sds") && !request.to_alias &&
                         !request.tamper_key && !request.tamper_signature;
  if (candidate && mcdata_tx_limits_.max_payload_size_sds_cplane &&
      request.text.size() > *mcdata_tx_limits_.max_payload_size_sds_cplane) {
    event("mcdata_sds_plane", {{"plane", "media"},
                               {"size", request.text.size()},
                               {"content_type", static_cast<int>(request.content)},
                               {"limit", *mcdata_tx_limits_.max_payload_size_sds_cplane}});
    return mcdata_send_media_sds(request);
  }
  mcdata_send_sds(request);
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.3.2.3 with TS 24.582 clause 6.1.1.2: a standalone SDS message whose payload travels over the
// media plane; the payload is sent once the MSRP connection is bound.
void Client::mcdata_send_media_sds(const SdsRequest &request) {
  if (!mcdata_authorized_) throw std::runtime_error("SDS requires MCData service authorisation");
  require_mcdata_profile({"allow-transmit-data"});
  if (mcdata_media_) throw std::runtime_error("an MCData media plane session is already open");
  mcdata_media_retry_ = [this, request] { mcdata_send_media_sds(request); };
  const auto &target = request.target;
  const bool adhoc = target.starts_with("adhoc="); // TS 24.282 clause 24.2.2.1.1 step 5
  if (adhoc) mcdata_require_adhoc_service();       // TS 24.282 clause 24.2.2.1.1 p1 1), 2)
  const bool group = request.type == "group-sds" || adhoc;
  mcdata::Info info;
  info.request_type = adhoc ? "adhoc-group-sds-session" : group ? "group-sds" : "one-to-one-sds";
  info.client_id = client_id();
  if (group && !adhoc) info.request_uri = mcdata_last_group_ = target; // TS 24.282 clause 9.2.3.2.3: the group, with no resource-lists
  // TS 24.282 clause 9.2.3.2.3 7)b)ii)B) / 8)b)iv)A): the functional alias in use, while it is active for the user.
  if (!mcdata_alias_in_use_.empty() && mcdata_aliases_active_.contains(mcdata_alias_in_use_))
    info.functional_alias = mcdata_alias_in_use_;
  // TS 24.282 clause 9.2.3.2.1: the application priority requested.
  info.user_requested_priority = request.priority;
  const auto participants = adhoc ? mcdata_adhoc_target(target.substr(6), info) : std::vector<std::string>{};
  mcdata::SdsSignalling signalling;
  signalling.date_time = static_cast<std::uint64_t>(std::time(nullptr));
  // TS 24.582 clause 6.1.1.2.2 1.c., 1.d.: a new Conversation ID (or the conversation replied to, TS 24.282 clause
  // 6.2.2.1 3)) and a new Message ID
  signalling.conversation = request.conversation.value_or(mcdata::random_uuid());
  signalling.message = mcdata::random_uuid();
  signalling.in_reply_to = request.in_reply_to;                       // TS 24.582 clause 6.1.1.2.2 1.e.
  signalling.application_id = request.application;                    // TS 24.582 clause 6.1.1.2.2 1.f.
  signalling.extended_application_id = request.extended_application; // TS 24.282 clause 6.2.2.1 7)b)
  signalling.application_metadata = request.metadata;                 // TS 24.282 clause 6.2.2.1 12)
  signalling.disposition = request.disposition;
  // TS 24.582 clause 6.1.1.2.3 1.a., 1.b.i., 1.b.ii.: one Payload IE of the request's content type
  mcdata::DataPayload payload{{{request.content, request.text}}};
  mcdata_media_message_id_ = mcdata::uuid_text(signalling.message);
  mcdata_media_pending_ = {{std::string(mcdata::signalling_mime), mcdata::encode(signalling)},
                           {std::string(mcdata::payload_mime), mcdata::encode(payload)}};
  // TS 24.282 clauses 9.2.5.2.1.1 and 9.2.5.3.1.1: within the pre-established session when there is one to use;
  // clause 24.2.2.2.1 for an ad hoc group of a list of users or criteria.
  const bool pre = mcdata_pre_usable() && (!adhoc || !participants.empty() || !info.participant_criteria.empty() ||
                                           info.adhoc_alert_group == true);
  // "a=sendonly": a standalone SDS (TS 24.282 clause 9.2.3.2.1)
  auto offer = pre ? mcdata_pre_media("sendonly") : mcdata_media_offer();
  mcdata_media_protect(offer, target, group && !adhoc, adhoc);
  // TS 24.282 clause 24.2.2.1.1 step 5 e) ii) C): <end-to-end-security> "true" for a protected ad hoc group SDS.
  if (adhoc && !mcdata_media_security_group_.empty()) info.end_to_end_security = true;
  mcdata_media_pending_[1].second = mcdata_media_payload(mcdata_media_pending_[1].second);
  std::vector<BodyPart> parts{{mcdata::info_mime, mcdata::info_xml(info)}};
  if (adhoc) {
    if (!participants.empty()) parts.push_back({resource_lists_mime, resource_list_xml(participants)});
  } else if (!group) {
    parts.push_back({resource_lists_mime, private_call_resource_list(target)});
  }
  mcdata_media_result_ = {{"message_id", mcdata_media_message_id_},
                          {"conversation_id", mcdata::uuid_text(signalling.conversation)},
                          {"in_reply_to", request.in_reply_to ? Json(mcdata::uuid_text(*request.in_reply_to))
                                                              : Json(nullptr)},
                          {"content_type", static_cast<int>(request.content)},
                          {"target", target},
                          {"group", group && !adhoc ? target : std::string{}},
                          {"status", nullptr},
                          {"state", "inviting"},
                          {"adhoc", adhoc},
                          {"protected", mcdata_media_key_.has_value()},
                          {"dppk_id", mcdata_media_key_ ? Json(mcdata_media_key_->csb_id) : Json(nullptr)}};
  if (pre && adhoc) {
    mcdata_pre_adhoc_refer(info, participants, offer, {});
  } else if (pre) {
    mcdata_pre_refer(target, info, offer);
  } else {
    mcdata_media_dialog_ = sip_.invite_sdp(
        mcdata_service(), msrp_sdp(offer, 1), mcdata_seal_signalling(parts),
        [this](const SipResponse &raw) { mcdata_media_answered(raw, "SDS"); },
        mcdata_media_headers());
  }
  event("mcdata_media_sds_sent",
        {{"message_id", mcdata_media_message_id_}, {"target", target}, {"pre_established", pre}});
}

} // namespace mcx
