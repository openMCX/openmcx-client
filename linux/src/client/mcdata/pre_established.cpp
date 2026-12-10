//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The MCData client's pre-established session (TS 24.282 clause 18.3): establishment by an INVITE to the
// participating MCData function (clause 18.3.2.1), release by either side (clauses 18.3.3.1.1 and 18.3.3.1.2),
// modification by the participating function (clause 18.3.4.1.2); and the SDS communications over it (clause 9.2.5):
// the REFER that starts a one-to-one or group standalone SDS over the media plane or SDS session (clauses
// 9.2.5.2.1.1 and 9.2.5.3.1.1), the participating function's re-INVITE that reports its outcome or offers a
// communication (clauses 9.2.5.2.1.2 and 9.2.5.3.1.2), and its release by a REFER "BYE" or the participating
// function's re-INVITE (clauses 9.2.5.4.1.1 and 9.2.5.4.1.2). The media plane is that of TS 24.582 clause 6.1
// (clause 12.1): answered "passive", the client connects, as the active MSRP endpoint, to the session's negotiated MSRP
// URI for each communication; answered "active", the participating function connects to the session's MSRP URI, on
// which the client listens for the session's lifetime (TS 24.582 clauses 6.1.1.2.1 2.b, 6.1.2.2.1 2.b, 7.1.2.1 2)b)).
//
// The emergency and imminent peril communications over the session: the REFER of an emergency one-to-one
// communication (clause 9.2.5.2.1.1 1a): an MCData-Info body of its own, clause 6.2.8.3.2) and of an emergency or
// imminent peril group communication (clause 9.2.5.3.1.1 3A)-3D): clauses 6.2.8.1.1, 6.2.8.1.2, 6.2.8.1.9,
// 6.2.8.1.12); the refusal of the REFER (clauses 6.2.8.1.5, 6.2.8.3.5); the grant in the re-INVITE "establish-success"
// (clause 9.2.5.3.1.1 0) -> 6.2.8.1.16; clause 9.2.5.2.1.1 3)); the release (clauses 6.2.8.1.17, 6.2.8.1.18); the
// user's cancel and upgrade of an emergency one-to-one communication by a re-INVITE in the session's dialog (clauses
// 9.2.5.2.1.3 -> 6.2.8.4.3, 9.2.5.2.1.4 -> 6.2.8.4.4, mcdata_session_priority) and the participating function's
// (clause 9.2.5.2.1.5 -> 6.2.8.4.2, mcdata_media_reinvite).
//
// Ad hoc group data communications within the session (TS 24.282 clauses 24.2.2.2.1 setup, 24.2.3.2.1 release,
// 24.2.4.2.1 leave, 24.2.5.2.1 rejoin; the REFERs of core/adhoc_refer.hpp): an SDS (standalone or session) to a list
// of users or by criteria, or to the ad hoc group of an ad hoc group emergency alert (step 10); an FD to a list of
// users, by criteria or to that group (steps 7, 13: the FD tags, ICSI and FD SIGNALLING PAYLOAD; the file then goes
// over the session's MSRP connection and the REFER "BYE" of clause 24.2.4.2.1 ends it, as a standalone SDS within the
// session); the REFER's 2xx establishes it (the media plane, TS 24.582 clause 12.1), the 2xx of the REFER "BYE" ends
// it. An ad hoc request naming only a known ad hoc group goes on demand (steps 8 d) / 9 d) give it only with a list or
// criteria).
//
// The SIP INFO of clause 6.2.8.1.13 within the session's dialog corrects the priority of the communication over it
// (mcdata_pre_request).
//
// Not implemented: ICE connectivity checks (the offer carries the host candidate of the MSRP listener, RFC 8839; a
// participating function that answers without ICE attributes turns ICE off, RFC 8839 section 4.2.3).
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 24.582 V19.0.0 (Rel-19), RFC 3515, RFC 4488, RFC 4538, RFC 2392,
// RFC 5366, RFC 4975, RFC 4145, RFC 8839, RFC 3261.

#include "../core/adhoc_refer.hpp"
#include "client.hpp"
#include "mcx/refer.hpp"

namespace mcx {

namespace {

//------------------------------------------------------------------------------
// TS 24.282 clauses 9.2.5.2.1.1 step 9 and 9.2.5.3.1.1 step 8 (REFER), clause 18.3.2.1 step 3 (INVITE): the SDS media
// feature tag (and ICSI) of the Contact, on the engine's own contact target.
std::string sds_contact(const std::string &target) {
  return "<" + target + ">;+g.3gpp.mcdata.sds;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata.sds\"";
}

//------------------------------------------------------------------------------
// The MCData-Info part of a SIP message, as received (the incoming protection filter decrypted it): from the parts or a
// single body of that type; empty when there is none.
std::string info_body_of(const SipMessage &message) {
  for (const auto &part : message.parts)
    if (part.content_type == mcdata::info_mime) return part.body;
  if (message.content_type.substr(0, message.content_type.find(';')) == mcdata::info_mime) return message.body;
  return {};
}

//------------------------------------------------------------------------------
// Whether the SIP message carries an SDP body (an offer, in a re-INVITE or UPDATE).
bool has_sdp(const SipMessage &message) {
  for (const auto &part : message.parts)
    if (part.content_type.starts_with("application/sdp")) return true;
  return message.content_type.starts_with("application/sdp");
}

//------------------------------------------------------------------------------
// TS 24.282 clause 18.3.4.1.2 1): whether the SDP offer of a request modifying the pre-established session has a media
// stream whose media parameters and MSRP URI this client accepts: an "m=message" MSRP stream (TCP/MSRP or TCP/TLS/MSRP)
// with a port, a valid MSRP URI in its path and a setup role (parse_msrp_sdp), and, when it lists accept-types, an
// MCData one (clause 18.3.1.1 1)e)). True when the request carries no offer.
bool pre_offer_acceptable(const SipMessage &message) {
  std::string sdp;
  for (const auto &part : message.parts)
    if (part.content_type.starts_with("application/sdp")) sdp = part.body;
  if (sdp.empty() && message.content_type.starts_with("application/sdp")) sdp = message.body;
  if (sdp.empty()) return true;
  try {
    const auto media = parse_msrp_sdp(sdp);
    msrp::parse_uri(media.path);
    if (media.accept_types.empty()) return true;
    for (const auto &type : media.accept_types)
      if (type == mcdata::signalling_mime || type == mcdata::payload_mime || type == "*") return true;
    return false;
  } catch (const std::exception &) {
    return false;
  }
}

} // namespace

//------------------------------------------------------------------------------
// TS 24.282 clause 18.3.1.1 with TS 24.582 clause 12.1: the session's MSRP media in an offer of a communication over it
// (the REFER's SDP, clauses 9.2.3.2.1 and 9.2.4.2.1): its MSRP URI, "a=setup:actpass", the direction asked.
MsrpMedia Client::mcdata_pre_media(const std::string &direction) const {
  auto media = mcdata_pre_->local;
  media.direction = direction;
  media.setup = "actpass";
  return media;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 18.3.1.1 (an offer, "actpass") or clause 18.3.1.2 (an answer, "active": this client connects): the
// session's SDP, with the ICE attributes of the offer (clause 18.3.2.1 step 10, RFC 8839).
std::string Client::mcdata_pre_sdp(const std::string &setup) const {
  auto media = mcdata_pre_->local;
  media.setup = setup;
  return msrp_sdp(media, 1) + client_rules::msrp_ice_attributes(mcdata_pre_->ice_ufrag, mcdata_pre_->ice_password,
                                                                media.address, media.port);
}

//------------------------------------------------------------------------------
// TS 24.282 clause 18.3.2.1: "mcdata-pre-establish": ICE candidates gathered on the MCData interface (step 1: the MSRP
// listener's host candidate); an initial INVITE (step 2) to the participating function's PSI (1)), with the SDS media
// feature tag in Contact (3)), the two Accept-Contact header fields (4), 6)), the SDS ICSI in P-Preferred-Service
// (5)); the engine adds Supported "timer" and Session-Expires without a refresher (7), 8)); an MCData-Info body with
// <pre-established-session-ind> "true" in <anyExt> (9)) and the SDP offer of clause 18.3.1.1 (10)): "m=message",
// "a=sendrecv", its MSRP URI, the accepted types, "a=setup:actpass".
void Client::mcdata_pre_establish() {
  if (!mcdata_authorized_) throw std::runtime_error("a pre-established session requires MCData service authorisation");
  if (mcdata_pre_) throw std::runtime_error("an MCData pre-established session already exists");
  auto pre = std::make_unique<McdataPreSession>();
  const auto address = resolve_ipv4(cfg_.at("media").at("advertise"));
  pre->listener = std::make_unique<msrp::Endpoint>();
  // RFC 4145 section 4 ("actpass"): a participating function answering "active" connects here, once per communication
  // (TS 24.582 clause 12.1), so the listener stays for the session's lifetime (keep_listening); each communication
  // borrows it (mcdata_pre_connect, mcdata_media_answer_offer). "TCP/TLS/MSRP" with mcdata.msrp_tls: a TLS server with
  // the client's credentials (RFC 4975 section 14).
  const auto tls = mcdata_msrp_tls();
  const auto local = pre->listener->listen(
      address,
      {[this](const msrp::Message &message) { mcdata_media_incoming(message); },
       [this](std::string_view reason) { event("mcdata_pre_session_msrp_failed", {{"reason", std::string(reason)}}); },
       {}},
      mcdata_msrp_offer_tls() ? &tls : nullptr);
  pre->listener->keep_listening();
  pre->local.address = address;
  pre->local.port = local.port;
  pre->local.path = local.text();
  pre->local.secure = local.secure;
  // RFC 4975 section 14.4: the fingerprint of the client's certificate in an msrps offer
  if (local.secure) pre->local.fingerprint = mcdata_msrp_fingerprint();
  pre->local.setup = "actpass";                                              // TS 24.282 clause 18.3.1.1 1)f)
  pre->local.direction = "sendrecv";                                         // clause 18.3.1.1 1)c)
  pre->local.accept_types = {mcdata::signalling_mime, mcdata::payload_mime}; // clause 18.3.1.1 1)e)
  pre->ice_ufrag = random_id().substr(0, 8);
  pre->ice_password = random_id().substr(0, 24); // RFC 8839 section 5.4: at least 22 characters
  mcdata_pre_ = std::move(pre);
  const auto info = client_rules::mcdata_info_with_any_ext(
      mcdata::info_xml(mcdata::Info{}), "<pre-established-session-ind>true</pre-established-session-ind>");
  auto headers = mcdata_media_headers();
  for (auto &header : headers)
    if (header.name == "Contact") header.value = sds_contact(sip_.contact_target()); // clause 18.3.2.1 step 3
  try {
    mcdata_pre_->dialog = sip_.invite_sdp(
        mcdata_service(), mcdata_pre_sdp("actpass"), mcdata_seal_signalling({{mcdata::info_mime, info}}),
        [this](const SipResponse &raw) { mcdata_pre_answered(raw); }, headers);
  } catch (...) {
    mcdata_pre_.reset();
    throw;
  }
  event("mcdata_pre_session_requested", {{"dialog", mcdata_pre_->dialog}});
  mcdata_pre_status();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 18.3.2.1 ("Upon receiving a SIP 2xx response ... shall interact with the media plane", TS 24.582
// clause 12.1): the URI identifying the session (the Contact of the 2xx, clause 18.3.2.2 step 9 a) and the negotiated
// MSRP media; a failure ends the attempt.
void Client::mcdata_pre_answered(const SipResponse &raw) {
  const auto response = mcdata_opened_response(raw);
  if (response.status_code < 200 || !mcdata_pre_) return;
  if (response.status_code >= 300) {
    event("mcdata_pre_session_failed",
          {{"status", response.status_code}, {"warning", std::string(get_header(response.headers, "Warning"))}});
    mcdata_pre_.reset();
    mcdata_pre_status();
    return;
  }
  mcdata_pre_->uri = contact_uri_of(get_header(raw.headers, "Contact"));
  for (const auto &part : response.parts)
    if (part.content_type.starts_with("application/sdp")) mcdata_pre_->remote = parse_msrp_sdp(part.body);
  if (!mcdata_pre_->remote && response.content_type.starts_with("application/sdp"))
    mcdata_pre_->remote = parse_msrp_sdp(response.body);
  mcdata_pre_->state = "established";
  // RFC 4975 sections 5.4 and 7.3: answered "active", the connections to the session's listener are bound only by the
  // participating function's SEND from the answer's MSRP URI.
  if (mcdata_pre_->remote && mcdata_pre_->remote->setup == "active" && mcdata_pre_->listener)
    mcdata_pre_->listener->expect_peer(msrp::parse_uri(mcdata_pre_->remote->path), mcdata_pre_->remote->fingerprint);
  event("mcdata_pre_session_established",
        {{"session_uri", mcdata_pre_->uri},
         {"setup", mcdata_pre_->remote ? Json(mcdata_pre_->remote->setup) : Json(nullptr)}});
  mcdata_pre_status();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 18.3.3.1.1: "mcdata-pre-release": the procedure of clause 13.2.2.2.2.1, a BYE (in the session's
// dialog, to its URI); its end releases the media plane resources (mcdata_pre_state).
void Client::mcdata_pre_release() {
  if (!mcdata_pre_) throw std::runtime_error("no MCData pre-established session to release");
  if (!mcdata_pre_->communication.empty()) mcdata_pre_drop_media();
  mcdata_pre_->state = "releasing";
  sip_.bye(mcdata_pre_->dialog);
  mcdata_pre_status();
}

//------------------------------------------------------------------------------
// Whether a communication can start over the pre-established session: established, not in use, and answered
// "passive" (this client connects to the participating function's MSRP URI, TS 24.582 clause 6.1.1.2.1 2.a) or
// "active" (the participating function connects to the session's listener, 2.b).
bool Client::mcdata_pre_usable() const {
  return mcdata_pre_ && mcdata_pre_->state == "established" && mcdata_pre_->communication.empty() &&
         mcdata_pre_->remote &&
         (mcdata_pre_->remote->setup == "passive" ||
          (mcdata_pre_->remote->setup == "active" && mcdata_pre_->listener)) &&
         !mcdata_media_;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.5.2.1.1 (one-to-one) and clause 9.2.5.3.1.1 (group): the SIP REFER outside a dialog that starts
// a standalone SDS over the media plane or an SDS session within the pre-established session: the Request-URI the
// session's identity (1)); the Refer-To a cid URL of the resource list (2)), with its Content-ID; the list's single
// <entry> the called user or group (4) / 3)), whose hname "body" holds the SDP offer of clause 9.2.3.2.1 or 9.2.4.2.1
// (the session's MSRP media, a PCK I_MESSAGE for a one-to-one communication, clause 9.2.5.2.1.1 3)) and the
// MCData-Info (the <request-type>, <mcdata-client-id>, for a group <mcdata-request-uri>, the functional alias, the
// application priority); P-Preferred-Service the SDS ICSI (5) / 4)); Supported "norefersub" and Refer-Sub "false"
// (7) / 6), RFC 4488); Target-Dialog the session (8) / 7), RFC 4538); the SDS media feature tag in Contact (9) / 8)).
// Require "multiple-refer": RFC 5368 section 4 for a Refer-To naming a URI list. The XML bodies are confidentiality
// protected (TS 24.282 clause 6.5.2.3.1): the MCData-Info inside the entry, then the entry's "uri" with the list.
//
// A priority communication (priority "emergency" or "imminent", the states already moved by
// mcdata_session_priority_state, clauses 6.2.8.1.1, 6.2.8.1.9, 6.2.8.3.2): the indications are in the entry's
// MCData-Info, the one the participating function forwards (clause 9.2.5.1.1 9)a)), and in an MCData-Info body of the
// REFER itself (clause 9.2.5.2.1.1 1a)a) for a one-to-one communication; clauses 9.2.5.3.2.1 6A)-6B) have the
// participating function read "the" MCData-Info of the REFER for a group one); extra_parts (the location information
// of an emergency alert, clause 6.2.8.1.1 3)b)) go into the REFER's body (not into the entry: its URI, with the
// escaped and protected bodies, would exceed what a resource list entry carries); extra_headers (Resource-Priority,
// clause 9.2.5.3.1.1 3B), 3D)) into the REFER.
void Client::mcdata_pre_refer(const std::string &target, const mcdata::Info &info, const MsrpMedia &offer,
                              const std::vector<BodyPart> &extra_parts, const std::vector<SipHeader> &extra_headers,
                              const std::string &priority) {
  auto &pre = *mcdata_pre_;
  const auto ids = sip_.dialog_identifiers(pre.dialog);
  if (!ids || pre.uri.empty()) throw std::runtime_error("the pre-established session has no dialog identifiers");
  std::vector<BodyPart> entry_parts{{"application/sdp", msrp_sdp(offer, 1), random_id().substr(0, 16) + "@mcx"},
                                    {mcdata::info_mime, mcdata::info_xml(info), random_id().substr(0, 16) + "@mcx"}};
  auto entry_body = mcdata_seal_signalling(std::move(entry_parts));
  const ReferEntry entry{target, {}, std::move(entry_body)};
  const auto content_id = random_id().substr(0, 16) + "@mcx";
  std::vector<BodyPart> body{refer_resource_list_part(entry, content_id, "mcdata-entry")};
  if (!priority.empty()) body.push_back({mcdata::info_mime, mcdata::info_xml(info)});
  for (const auto &part : extra_parts) body.push_back(part);
  auto list = mcdata_encrypt_xml(std::move(body), mcdata_xml_key());
  std::vector<SipHeader> headers{{"Refer-To", cid_refer_to(content_id)},
                                 {"Refer-Sub", "false"},
                                 {"Supported", "norefersub"},
                                 {"Require", "multiple-refer"},
                                 {"Target-Dialog", target_dialog_value(*ids)},
                                 {"P-Preferred-Service", mcdata::sds_icsi},
                                 {"Contact", sds_contact(sip_.contact_target())}};
  for (const auto &header : extra_headers) headers.push_back(header);
  pre.communication = "requested";
  pre.last_state.clear();
  pre.priority = priority;
  pre.priority_group = !info.request_uri.empty();
  mcdata_media_pre_ = true;
  sip_.refer(pre.uri, list, headers, [this](const SipResponse &raw) {
    const auto response = mcdata_opened_response(raw);
    if (response.status_code < 200 || !mcdata_pre_) return;
    if (response.status_code < 300) {
      // TS 24.282 clause 9.2.5.2.1.1, final 2xx: the communication's outcome comes in the re-INVITE; 1) the
      // application priority the server applied.
      for (const auto &part : response.parts)
        if (part.content_type == mcdata::info_mime)
          if (const auto used = mcdata::parse_info(part.body).used_priority)
            mcdata_media_result_["used_priority"] = *used;
      event("mcdata_pre_refer_accepted", {{"status", response.status_code}});
      mcdata_pre_status();
      return;
    }
    mcdata_media_result_["status"] = response.status_code;
    mcdata_media_result_["warning"] = std::string(get_header(response.headers, "Warning"));
    mcdata_media_result_["state"] = "rejected";
    mcdata_pre_priority_refused(response); // TS 24.282 clauses 9.2.5.2.1.1 / 9.2.5.3.1.1 (4xx, 5xx, 6xx)
    mcdata_pre_drop_media();
    failure("communication over the pre-established session: " + std::to_string(response.status_code));
  });
  mcdata_media_result_["pre_established"] = true;
  event("mcdata_pre_refer_sent", {{"target", target}, {"request_type", info.request_type}});
  mcdata_pre_status();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 24.2.2.2.1: the SIP REFER outside a dialog that starts an ad hoc group SDS (standalone or session)
// within the pre-established session (clause 24.2.5.2.1: rejoins one, `rejoin_uri` its MCData session identity), or an
// ad hoc group FD (`fd_signalling` its FD SIGNALLING PAYLOAD, clause 6.2.2.3; steps 7, 8 b) i) C), D), 9 b) iii), iv),
// 13)): the Request-URI the session's identity (1)); the header fields and bodies of adhoc_refer::mcdata_setup_refer (a
// list, step 8, the criteria, step 9, or the ad hoc group of an emergency alert, step 10: `info` has
// <adhoc-grp-emg-alert-grp-ind> "true" and the group in <mcdata-request-uri>) or mcdata_rejoin_refer; 11) the
// MCData-Info `info` (the request type "adhoc-group-sds-session" or "adhoc-group-fd-session", in <request-type>: the
// clause's <session-type> is no element of the MCData-Info, D-129; <mcdata-client-id>; the functional alias and
// application priority of c) i), ii)); 12) the SDP offer `offer` (the session's MSRP media, clause 9.2.3.2.1,
// 9.2.4.2.1 or, with the file attributes, 10.2.5.2.1). The XML bodies are confidentiality protected (clause
// 6.5.2.3.1) and the FD SIGNALLING PAYLOAD sealed under the CSK (clause 6.6.3.2 p5); the MCData-Info in the rejoin's
// Refer-To is a header field value and stays as it is.
// On a 2xx (clause 24.2.2.2.1, "On receiving a final SIP 2xx response"): 1) the media plane (TS 24.582 clause 12.1:
// this client connects to the session's MSRP URI, mcdata_pre_connect); 3) the user is told the ad hoc group of its
// <mcdata-calling-group-id> (mcdata_adhoc_answered); its Contact names the communication's MCData session identity
// (with "isfocus": the clause names none, SPEC_DEFECTS_24282 D-128) for the release, leave and rejoin. On a 4xx, 5xx
// or 6xx: 1) the user is told of the failure.
void Client::mcdata_pre_adhoc_refer(const mcdata::Info &info, const std::vector<std::string> &participants,
                                    const MsrpMedia &offer, const std::string &rejoin_uri,
                                    const std::string &fd_signalling) {
  auto &pre = *mcdata_pre_;
  const auto ids = sip_.dialog_identifiers(pre.dialog);
  if (!ids || pre.uri.empty()) throw std::runtime_error("the pre-established session has no dialog identifiers");
  const auto info_xml = mcdata::info_xml(info);
  adhoc_refer::Refer refer;
  if (!rejoin_uri.empty()) {
    refer = adhoc_refer::mcdata_rejoin_refer(rejoin_uri, info_xml, info_xml, msrp_sdp(offer, 1), *ids,
                                             sip_.contact_target());
  } else {
    adhoc_refer::Request request;
    const bool alert_group = info.adhoc_alert_group == true && !info.request_uri.empty();
    request.target = alert_group            ? adhoc_refer::Target::alert_group
                     : participants.empty() ? adhoc_refer::Target::criteria
                                            : adhoc_refer::Target::list;
    request.users = alert_group ? std::vector<std::string>{info.request_uri} : participants;
    request.info_xml = info_xml;
    request.sdp = msrp_sdp(offer, 1);
    request.fd = !fd_signalling.empty();
    request.fd_signalling = fd_signalling;
    refer = adhoc_refer::mcdata_setup_refer(request, *ids, random_id().substr(0, 16) + "@mcx", sip_.contact_target());
  }
  // TS 24.282 clause 6.6.3.2 p5: the FD SIGNALLING PAYLOAD under the CSK when Data signalling protection is in use;
  // the XML bodies encrypted (clause 6.5.2.3.1)
  auto parts = mcdata_seal_signalling(std::move(refer.parts));
  pre.communication = "requested";
  pre.adhoc = true;
  pre.adhoc_fd = !fd_signalling.empty();
  pre.last_state.clear();
  pre.priority.clear();
  mcdata_media_pre_ = true;
  sip_.refer(pre.uri, parts, refer.headers, [this](const SipResponse &raw) {
    const auto response = mcdata_opened_response(raw);
    if (response.status_code < 200 || !mcdata_pre_ || !mcdata_pre_->adhoc) return;
    auto &session = *mcdata_pre_;
    mcdata_media_result_["status"] = response.status_code;
    mcdata_media_result_["warning"] = std::string(get_header(response.headers, "Warning"));
    if (response.status_code >= 300) {
      // TS 24.282 clause 24.2.2.2.1 (4xx, 5xx, 6xx) 1): the user is told of the failure.
      mcdata_media_result_["state"] = "rejected";
      mcdata_pre_drop_media();
      if (mcdata_pre_) mcdata_pre_->adhoc = false;
      failure("ad hoc group communication over the pre-established session: " + std::to_string(response.status_code));
      return;
    }
    const auto contact = std::string(get_header(raw.headers, "Contact"));
    session.communication_uri = contact.find("isfocus") != std::string::npos ? contact_uri_of(contact) : session.uri;
    try {
      mcdata_adhoc_answered(response); // 2xx 3): the ad hoc group identity
    } catch (const std::exception &error) {
      // The 2xx disagrees on the end-to-end security of the ad hoc group (clause 24.2.2.1.1 step 3): nothing is sent,
      // and the communication the server established over the session is left (a REFER "BYE", mcdata_media_close).
      mcdata_media_result_["state"] = "sdp-failed";
      failure(error.what());
      mcdata_media_close();
      return;
    }
    session.communication = "established";
    mcdata_session_uri_ = session.communication_uri;
    if (mcdata_adhoc_last_.is_object()) {
      mcdata_adhoc_last_["uri"] = session.communication_uri;
      mcdata_adhoc_last_["pre_established"] = true;
    }
    ++session.established;
    mcdata_media_dialog_ = session.dialog;
    schedule([this] { mcdata_pre_connect(); }); // 2xx 1): TS 24.582 clause 12.1
    event("mcdata_pre_adhoc_established", {{"session", session.communication_uri}, {"fd", session.adhoc_fd}});
    mcdata_pre_status();
  });
  mcdata_media_result_["pre_established"] = true;
  event("mcdata_pre_adhoc_refer_sent", {{"participants", participants},
                                        {"criteria", info.participant_criteria},
                                        {"rejoin", rejoin_uri},
                                        {"alert_group", info.adhoc_alert_group == true ? info.request_uri : ""},
                                        {"fd", !fd_signalling.empty()}});
  mcdata_pre_status();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.5.4.1.1: the user leaves the MCData communication within the pre-established session (or a
// standalone transfer ends, TS 24.582 clause 6.1.1.2.1): 1) the media plane released (TS 24.582 clause 8: the MSRP
// session and its connection, mcdata_media_close); 2)-9) a REFER outside a dialog to the session's identity (3)),
// Refer-Sub "false" (4)), Supported "norefersub" (5)), the Refer-To the MCData session identity (6)) with "method"
// "BYE" (7)), Target-Dialog the session (8)). The participating function's re-INVITE "terminated" completes it.
// An ad hoc group data communication (clauses 24.2.3.2.1 release, 24.2.4.2.1 leave): the same REFER
// (adhoc_refer::mcdata_bye_headers), with the release's 8A) Reason "User requested release" (`extra_headers` hold it:
// "sds-session close all", as the on-demand release of clause 24.2.3.1.1 3A)); on its 2xx the media plane resources
// are released (they are already: 1)) and the communication is over (no re-INVITE follows).
void Client::mcdata_pre_leave(const std::vector<SipHeader> &extra_headers) {
  if (!mcdata_pre_) return;
  auto &pre = *mcdata_pre_;
  const auto ids = sip_.dialog_identifiers(pre.dialog);
  if (!ids) return;
  const auto session = pre.communication_uri.empty() ? pre.uri : pre.communication_uri;
  std::vector<SipHeader> headers;
  if (pre.adhoc) {
    bool release = false;
    for (const auto &header : extra_headers)
      if (header.name == "Reason" && header.value.find("User requested release") != std::string::npos) release = true;
    headers = adhoc_refer::mcdata_bye_headers(session, *ids, sip_.contact_target(), release, pre.adhoc_fd);
  } else {
    headers = {{"Refer-To", bye_refer_to(session)},
               {"Refer-Sub", "false"},
               {"Supported", "norefersub"},
               {"Target-Dialog", target_dialog_value(*ids)},
               {"P-Preferred-Service", mcdata::sds_icsi},
               {"Contact", sds_contact(sip_.contact_target())}};
  }
  pre.communication = "releasing";
  sip_.refer(pre.uri, {}, headers, [this](const SipResponse &response) {
    if (response.status_code < 200 || !mcdata_pre_) return;
    if (response.status_code >= 300) {
      // The participating function refused the release: the communication is over on this side all the same.
      failure("release within the pre-established session: " + std::to_string(response.status_code));
      mcdata_pre_->communication.clear();
      mcdata_pre_->adhoc = false;
    } else if (mcdata_pre_->adhoc) {
      // TS 24.282 clauses 24.2.3.2.1 / 24.2.4.2.1 (2xx): the media plane (TS 24.582 clause 12.1); the communication
      // is over, the session stays.
      mcdata_pre_->communication.clear();
      mcdata_pre_->communication_uri.clear();
      mcdata_pre_->adhoc = false;
      ++mcdata_pre_->terminated;
    }
    event("mcdata_pre_leave_answered", {{"status", response.status_code}});
    mcdata_pre_status();
  });
  event("mcdata_pre_leave_sent", {{"session", session}, {"adhoc", pre.adhoc}});
  mcdata_pre_status();
}

//------------------------------------------------------------------------------
// TS 24.582 clauses 12.1 and 6.1.1.2.1 / 6.1.2.2.1 / 7.1.2.1: the communication is established. Answered "passive"
// (2.a): this client, the active endpoint, connects to the participating function's MSRP URI of the session's SDP
// answer, from the session's own MSRP URI, and binds the connection with an empty SEND. Answered "active" (2.b): the
// session's listener is lent to the communication and the participating function connects to it
// (mcdata_media_await). The pending SDS then goes (mcdata_media_tick).
void Client::mcdata_pre_connect() {
  if (!mcdata_pre_ || !mcdata_pre_->remote) return;
  const auto peer = msrp::parse_uri(mcdata_pre_->remote->path);
  const auto local = msrp::parse_uri(mcdata_pre_->local.path);
  if (mcdata_media_result_.is_object()) mcdata_media_result_["state"] = mcdata_media_session_ ? "open" : "connecting";
  if (mcdata_pre_->remote->setup == "active" && mcdata_pre_->listener) {
    mcdata_media_ = std::move(mcdata_pre_->listener);
    mcdata_media_on_pre_listener_ = true;
    mcdata_media_->set_callbacks(mcdata_media_callbacks(true));
    mcdata_media_await(peer, mcdata_pre_->remote->fingerprint);
    return;
  }
  mcdata_media_ = std::make_unique<msrp::Endpoint>();
  mcdata_media_on_pre_listener_ = false;
  mcdata_media_role_ = "active";
  if (mcdata_media_result_.is_object()) mcdata_media_result_["msrp_role"] = "active";
  const auto tls = mcdata_msrp_tls(peer.host, mcdata_pre_->remote->fingerprint);
  mcdata_media_->connect(peer, local, mcdata_media_callbacks(true), peer.secure ? &tls : nullptr);
}

//------------------------------------------------------------------------------
// The communication over the pre-established session ends on this side without signalling of its own (the
// participating function released it, or the session ended): its media plane resources released (TS 24.282 clause
// 9.2.5.4.1.2 1)ii), TS 24.582 clause 8); the session stays.
void Client::mcdata_pre_drop_media() {
  mcdata_media_dialog_.clear(); // no BYE and no REFER "BYE" from mcdata_media_close
  mcdata_media_pre_ = false;
  mcdata_media_close();
  if (mcdata_pre_) {
    mcdata_pre_->communication.clear();
    mcdata_pre_->communication_uri.clear();
    mcdata_pre_->adhoc = false;
  }
  mcdata_pre_status();
}

//------------------------------------------------------------------------------
// Requests in the pre-established session's dialog: re-INVITE (clauses 9.2.5.2.1.1, 9.2.5.3.1.1, 9.2.5.2.1.2,
// 9.2.5.3.1.2, 9.2.5.4.1.1, 9.2.5.4.1.2, 18.3.4.1.2), UPDATE (clause 18.3.4.1.2) and BYE (clause 18.3.3.1.2: 1) an
// MCData session using it is released, TS 24.582 clause 8; 2) none: clause 13.2.3.2.2, the 200 (OK) and the reason
// shown). Empty for other dialogs.
std::optional<SipResponse> Client::mcdata_pre_request(const SipMessage &message) {
  if (!mcdata_pre_ || message.dialog_id != mcdata_pre_->dialog) return std::nullopt;
  SipResponse response;
  response.status_code = 200;
  if (message.method == "BYE") {
    if (!mcdata_pre_->communication.empty()) {
      mcdata_media_result_["state"] = "released";
      mcdata_pre_drop_media();
      ++mcdata_pre_->terminated;
    }
    if (const auto reason = get_header(message.headers, "Reason"); !reason.empty() && mcdata_media_result_.is_object())
      mcdata_media_result_["release_reason"] = std::string(reason); // TS 24.282 clause 13.2.3.2.2 1)
    event("mcdata_pre_session_released_by_server", {{"reason", std::string(get_header(message.headers, "Reason"))}});
    return response;
  }
  if (message.method == "INVITE") return mcdata_pre_reinvite(message);
  if (message.method == "INFO" && get_header(message.headers, "Info-Package") == "g.3gpp.mcdata-info") {
    // TS 24.282 clause 6.2.8.1.13 within the session (the participating function's SIP INFO of clause 9.2.5: a
    // priority re-INVITE of this client corrected, clause 6.3.7.1.10; clause 9.2.5.2.2.1 2xx step 3): the
    // corrected indications of the communication over the session.
    if (mcdata_pre_->communication.empty() || asserted_identity(message) != mcdata_service()) {
      response.status_code = 403;
      return response;
    }
    const auto parts = message.parts.empty() ? parse_body_parts(message.content_type, message.body) : message.parts;
    for (const auto &part : parts)
      if (part.content_type == mcdata::info_mime) mcdata_priority_info(mcdata::parse_info(part.body));
    event("mcdata_pre_priority_info", {});
    mcdata_pre_status();
    return response;
  }
  if (message.method == "UPDATE") {
    // TS 24.282 clause 18.3.4.1.2: 1) an acceptable "m=message" offer, else 488; 2)-3) the 200 (OK) with the answer.
    if (!has_sdp(message)) return response;
    if (!pre_offer_acceptable(message)) {
      response.status_code = 488; // TS 24.282 clause 18.3.4.1.2 p1/1)
      event("mcdata_pre_session_modification_refused", {{"method", "UPDATE"}});
      return response;
    }
    response.local_sdp = mcdata_pre_sdp("active");
    event("mcdata_pre_session_modified", {{"method", "UPDATE"}});
    return response;
  }
  response.status_code = 405;
  return response;
}

//------------------------------------------------------------------------------
// The participating function's re-INVITE within the pre-established session, by its <mcdata-communication-state>:
//   establish-success / establish-fail  the outcome of this client's REFER (clauses 9.2.5.2.1.1, 9.2.5.3.1.1: the user
//                                       notified; on success the media plane, TS 24.582 clause 12.1; on failure the
//                                       state restored)
//   terminated                          the end of the communication this client left (clause 9.2.5.4.1.1)
//   establish-request                   a communication offered (clauses 9.2.5.2.1.2, 9.2.5.3.1.2): the procedures of
//                                       clause 9.2.3.2.4 (standalone) or 9.2.4.2.4 (session), mcdata_media_invite
//   terminate-request                   the communication released by the server (clause 9.2.5.4.1.2): 200 (OK), the
//                                       media plane resources released
//   none                                a modification of the session (clause 18.3.4.1.2)
// A re-INVITE without an SDP offer is answered with one in the 2xx (RFC 3261 section 13.3.1: "If the INVITE does not
// contain an offer, the UAS MUST include an offer in the 2xx"), the session's media as negotiated ("actpass"); with an
// offer, the answer is "active" (this client connects).
SipResponse Client::mcdata_pre_reinvite(const SipMessage &message) {
  auto &pre = *mcdata_pre_;
  SipResponse response;
  response.status_code = 200;
  const auto info_xml = info_body_of(message);
  const auto state = client_rules::mcdata_communication_state(info_xml);
  const bool offer = has_sdp(message);
  response.local_sdp = mcdata_pre_sdp(offer ? "active" : "actpass");
  if (!state.empty()) pre.last_state = state;
  if (state == "establish-request") {
    if (!pre.communication.empty()) {
      // TS 24.282 clause 9.2.5.2.1.2 1): the session has an MCData communication already (clause 6.2.8.4.2 deals
      // with its priority, not with a second communication).
      response.status_code = 486;
      response.local_sdp.reset();
      return response;
    }
    auto answer = mcdata_media_invite(message);
    if (answer.status_code / 100 == 2) {
      pre.communication = "established";
      pre.communication_uri = contact_uri_of(get_header(message.headers, "Contact"));
      ++pre.established;
      mcdata_media_pre_ = true;
      event("mcdata_pre_communication_offered", {{"session", pre.communication_uri}});
    }
    mcdata_pre_status();
    return answer;
  }
  if (state == "terminate-request") {
    // TS 24.282 clause 9.2.5.4.1.2: i) the 200 (OK); ii) the media plane resources of the communication released.
    if (!pre.communication.empty()) {
      mcdata_media_result_["state"] = "released";
      mcdata_pre_drop_media();
      ++pre.terminated;
    }
    event("mcdata_pre_communication_released", {{"by", "server"}});
    mcdata_pre_status();
    return response;
  }
  if (state == "establish-success" && pre.communication == "requested") {
    // TS 24.282 clause 9.2.5.3.1.1 0) (group: 6.2.8.1.16, the Resource-Priority noted, the 200 (OK) with the session's
    // media) and clause 9.2.5.2.1.1 3) (one-to-one): the priority the REFER requested, granted.
    if (!pre.priority.empty()) mcdata_pre_priority_granted(message, mcdata::parse_info(info_xml));
    // TS 24.282 clause 9.2.5.2.1.1 1)i) / 9.2.5.3.1.1 1)i): the user is notified of the successful establishment;
    // 5) / 4) the media plane (TS 24.582 clause 12.1).
    pre.communication = "established";
    const auto contact = std::string(get_header(message.headers, "Contact"));
    // The MCData session identity of the communication: the Contact naming a focus (as the participating function
    // names it to a terminating client, clause 9.2.5.2.2.2 3)iii)); otherwise the session's own identity.
    pre.communication_uri = contact.find("isfocus") != std::string::npos ? contact_uri_of(contact) : pre.uri;
    if (const auto used = mcdata::parse_info(info_xml).used_priority) mcdata_media_result_["used_priority"] = *used;
    ++pre.established;
    mcdata_media_dialog_ = pre.dialog;
    schedule([this] { mcdata_pre_connect(); });
    event("mcdata_pre_communication_established", {{"session", pre.communication_uri}});
    mcdata_pre_status();
    return response;
  }
  if (state == "establish-fail" && pre.communication == "requested") {
    // TS 24.282 clause 9.2.5.2.1.1 2)i): the user notified of the failure, the state variables restored (a group
    // communication too: clause 9.2.5.3.1.1 2)i) says only "notify"; its failed establishment is the release of a
    // communication "in the process of being established" of clause 6.2.8.1.17, which the restore covers).
    mcdata_media_result_["state"] = "rejected";
    mcdata_pre_restore_states();
    mcdata_pre_drop_media();
    event("mcdata_pre_communication_failed", {});
    mcdata_pre_status();
    return response;
  }
  if (state == "terminated") {
    // TS 24.282 clause 9.2.5.4.1.1 1)i): the user is notified of the successful termination.
    if (pre.communication == "releasing" || pre.communication == "established") {
      if (pre.communication == "established") mcdata_pre_drop_media();
      pre.communication.clear();
      pre.communication_uri.clear();
      ++pre.terminated;
    }
    event("mcdata_pre_communication_terminated", {});
    mcdata_pre_status();
    return response;
  }
  // TS 24.282 clause 18.3.4.1.2 (no communication) or a re-INVITE of the communication in use (its priority, clause
  // 6.2.8.4.2): the 200 (OK) with the session's media.
  if (!pre.communication.empty() && !info_xml.empty()) {
    auto answer = mcdata_media_reinvite(mcdata::parse_info(info_xml));
    answer.local_sdp = response.local_sdp;
    return answer;
  }
  if (pre.communication.empty() && !pre_offer_acceptable(message)) {
    response.status_code = 488; // TS 24.282 clause 18.3.4.1.2 p1/1)
    response.local_sdp.reset();
    event("mcdata_pre_session_modification_refused", {{"method", "INVITE"}});
    return response;
  }
  // TS 24.282 clause 18.3.4.1.2 p1/2)a), 3): the 200 (OK) with the answer of clause 18.3.1.2
  event("mcdata_pre_session_modified", {{"method", "INVITE"}, {"offer", offer}});
  return response;
}

//------------------------------------------------------------------------------
// The grant of the priority communication the REFER requested, by the participating function's re-INVITE
// "establish-success" within the pre-established session: group, TS 24.282 clause 9.2.5.3.1.1 0)a) -> 6.2.8.1.16
// (client_rules::pre_group_priority_granted); one-to-one, clause 9.2.5.2.1.1 3)a) (pre_private_priority_granted);
// 0)b) the Resource-Priority of the re-INVITE noted ("may" act on it: no further action).
void Client::mcdata_pre_priority_granted(const SipMessage &reinvite, const mcdata::Info &info) {
  auto &pre = *mcdata_pre_;
  if (const auto rp = get_header(reinvite.headers, "Resource-Priority"); !rp.empty())
    mcdata_media_result_["resource_priority"] = std::string(rp);
  client_rules::McdataPriorityStates s{mdeg_, mdegc_, mdea_, mdig_, mdigc_, mdepc_, mdepp_, mdpea_};
  s = pre.priority_group ? client_rules::pre_group_priority_granted(s, info.emergency, info.imminent_peril, info.alert)
                         : client_rules::pre_private_priority_granted(s, info.alert);
  mdpea_ = s.mdpea; // one-to-one: clause 9.2.5.2.1.1 3)a)iii)
  mdeg_ = s.mdeg;
  mdegc_ = s.mdegc;
  mdea_ = s.mdea;
  mdig_ = s.mdig;
  mdigc_ = s.mdigc;
  mdepc_ = s.mdepc;
  mdepp_ = s.mdepp;
  if (pre.priority_group) {
    if (pre.priority == "imminent") mcdata_session_imminent_ = mdigc_ == 3; // 2)b): denied, at the emergency level
    if (mdeg_ == 2) mcdata_session_emergency_ = true;
  } else if (mdepc_ == 3) {
    mcdata_session_emergency_ = true;
  }
  if (mcdata_media_result_.is_object()) {
    mcdata_media_result_["emergency"] = mcdata_session_emergency_;
    mcdata_media_result_["imminent"] = mcdata_session_imminent_;
  }
  event("mcdata_pre_priority_granted", {{"priority", pre.priority},
                                        {"group", pre.priority_group},
                                        {"states",
                                         {{"mdeg", mdeg_name(mdeg_)},
                                          {"mdegc", mdegc_name(mdegc_)},
                                          {"mdig", mdig_name(mdig_)},
                                          {"mdigc", mdigc_name(mdigc_)},
                                          {"mdepc", mdepc_name(mdepc_)}}}});
}

//------------------------------------------------------------------------------
// A SIP 4xx, 5xx or 6xx response to the REFER of a priority communication: TS 24.282 clause 9.2.5.3.1.1 1) -> 6.2.8.1.5
// (group, MDEGC 2 or 3, MDIGC 2 or 3), clause 9.2.5.2.1.1 1) -> 6.2.8.3.5 (one-to-one, MDEPC 2: 1) MDEPC 1, 2) MDEPP 3
// -> 1; 3) the REFER carried an emergency alert (MDPEA 2): MDPEA 1).
void Client::mcdata_pre_priority_refused(const SipResponse &response) {
  if (!mcdata_pre_ || mcdata_pre_->priority.empty()) return;
  if (mcdata_pre_->priority_group) {
    mcdata_priority_response(response);
  } else if (mdepc_ == 2 || mdepc_ == 3) {
    mdepc_ = 1;
    if (mdepp_ == 3) mdepp_ = 1;
    if (mdpea_ == 2) mdpea_ = 1;
  }
  mcdata_pre_->priority.clear();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.5.2.1.1 2)i): the state variables back to their values before the origination attempt.
void Client::mcdata_pre_restore_states() {
  if (!mcdata_pre_ || !mcdata_pre_->before) return;
  const auto &b = *mcdata_pre_->before;
  mdegc_ = b.mdegc;
  mdeg_ = b.mdeg;
  mdea_ = b.mdea;
  mdigc_ = b.mdigc;
  mdig_ = b.mdig;
  mdepc_ = b.mdepc;
  mdepp_ = b.mdepp;
  mdpea_ = b.mdpea;
  mcdata_emergency_ = b.emergency;
  mcdata_priority_group_ = b.group;
  mcdata_pre_->before.reset();
  mcdata_pre_->priority.clear();
}

//------------------------------------------------------------------------------
// The pre-established session's dialog: its end (the client's BYE answered, the participating function's BYE, the
// SIP core's) releases the session and any communication over it (TS 24.282 clauses 18.3.3.1.1 and 18.3.3.1.2, TS
// 24.582 clause 8). False for other dialogs.
bool Client::mcdata_pre_state(std::string_view dialog, SipCallState state) {
  if (!mcdata_pre_ || dialog != mcdata_pre_->dialog) return false;
  if (state == SipCallState::confirmed && mcdata_pre_->state == "establishing") {
    mcdata_pre_->state = "established";
  } else if (state == SipCallState::disconnected) {
    if (!mcdata_pre_->communication.empty()) mcdata_pre_drop_media();
    event("mcdata_pre_session_released", {{"dialog", mcdata_pre_->dialog}});
    if (mcdata_pre_->listener) mcdata_pre_->listener->close();
    mcdata_pre_.reset();
  }
  mcdata_pre_status();
  return true;
}

//------------------------------------------------------------------------------
// The pre-established session in status.json ("mcdata_pre_session"): its state and identity, the communication over
// it and the counts of communications established and terminated (the user's notifications, TS 24.282 clauses
// 9.2.5.2.1.1 and 9.2.5.4.1.1).
void Client::mcdata_pre_status() {
  if (!mcdata_pre_) {
    status_["mcdata_pre_session"] = nullptr;
    return;
  }
  const auto &pre = *mcdata_pre_;
  status_["mcdata_pre_session"] = {{"state", pre.state},
                                   {"uri", pre.uri},
                                   {"dialog", pre.dialog},
                                   {"communication", pre.communication},
                                   {"communication_uri", pre.communication_uri},
                                   {"adhoc", pre.adhoc},
                                   {"last_state", pre.last_state},
                                   {"established", pre.established},
                                   {"terminated", pre.terminated},
                                   {"setup", pre.remote ? Json(pre.remote->setup) : Json(nullptr)}};
}

} // namespace mcx
