//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The SIP REFER requests of an MCPTT ad hoc group call over a pre-established session (MCPTT client side), kept apart
// from the Client class so that tests/test_adhoc_refer.cpp can check them: the call setup (TS 24.379 clause
// 17.2.2.2.1), the release (clause 17.2.3.2.1 with clause 6.2.5.2) and the rejoin (clause 17.2.5.2.1). The leave
// (clause 17.2.4.2.1) is the REFER "BYE" of clause 6.2.4.2 that every call over the session uses (pre_session_leave).
// The rejoin of a prearranged group call within the session (clause 10.1.1.2.4.2) has the same form of Refer-To and is
// here too (prearranged_rejoin_headers).
//
// Unlike the prearranged, chat and private call REFERs (clauses 10.1.2.2.2.1 step 3, 11.1.1.2.2.1 step 8), whose
// MCPTT-Info and SDP offer go in the hname "body" of the single resource list entry (mcx/refer.hpp), the ad hoc group
// call REFER carries them as bodies of the REFER itself (clause 17.2.2.2.1 steps 12, 13, 14 and 15; the participating
// function reads them so, clause 17.3.2.2.1 condition 2): the entries of its resource list hold only the two
// Accept-Contact header fields in the headers portion of their SIP URI (steps 7 b) and 9 b)).
//
// The same REFERs serve the MCVideo client (TS 24.281 clauses 22.2.2.2.1, 22.2.3.2.1 and 22.2.5.2.1, which follow TS
// 24.379 clauses 17.2.2.2.1, 17.2.3.2.1 and 17.2.5.2.1 with the MCVideo ICSI, media feature tag and mcvideo-info):
// each takes the service profile, MCPTT unless given.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.281 V19.6.0 (Rel-19), RFC 3261, RFC 3326, RFC 3515, RFC 4488, RFC 4538, RFC 2392, RFC 5366,
// RFC 3840, RFC 3841.

#pragma once

#include "mcx/protocol.hpp"
#include "mcx/refer.hpp"
#include "mcx/sip.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mcx::adhoc_refer {

//------------------------------------------------------------------------------
// What the user's ad hoc group call request names (TS 24.379 clause 17.2.2.2.1): a list of MCPTT IDs or functional
// aliases (step 7), the criteria for determining the participants (step 8), or the ad hoc group of an emergency alert
// (step 9).
enum class Target { list, criteria, alert_group };

//------------------------------------------------------------------------------
// The content of the setup REFER: the targets (list: the MCPTT IDs or functional aliases; alert_group: the ad hoc
// group identity learnt with the emergency alert), the MCPTT-Info (step 12, with the criteria of step 8 f), the
// <adhoc-grp-emg-alert-grp-ind> of step 9 d) and the priority indications of steps 10 and 11), the SDP offer of step 14
// (empty: none) and other bodies (the location-info of step 13).
struct Request {
  Target target = Target::list;
  std::vector<std::string> users;
  std::string info_xml;
  std::string sdp;
  std::vector<BodyPart> others;
};

//------------------------------------------------------------------------------
// A REFER to send: its header fields beyond those every request has, and its bodies (the SIP engine makes them one
// multipart/mixed body, TS 24.379 clause 6.5 steps 1 to 3).
struct Refer {
  std::vector<SipHeader> headers;
  std::vector<BodyPart> parts;
};

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1 step 17 (RFC 3840): the Contact with the g.3gpp.mcptt media feature tag and the
// g.3gpp.icsi-ref media feature tag of the MCPTT ICSI, for the client's contact address `target`.
inline std::string mcptt_contact(std::string_view target, const ServiceProfile &service = mcptt_service) {
  return "<" + std::string(target) + ">;+" + service.feature_tag + ";+g.3gpp.icsi-ref=\"" + service.icsi_encoded + "\"";
}

//------------------------------------------------------------------------------
// Helper: the header fields every ad hoc group call REFER over the session has (TS 24.379 clause 17.2.2.2.1): step 2
// Refer-Sub "false", step 3 Supported "norefersub", step 4 Require "multiple-refer" (added whatever the Refer-To
// names: the clause asks for it in every case), step 6 P-Preferred-Service, step 16 Target-Dialog and step 17 the
// Contact.
inline std::vector<SipHeader> refer_headers(std::string_view refer_to, const DialogIdentifiers &session,
                                            std::string_view contact_target,
                                            const ServiceProfile &service = mcptt_service) {
  auto headers = pre_established_refer_headers(refer_to, session, service);
  if (std::none_of(headers.begin(), headers.end(), [](const SipHeader &header) { return header.name == "Require"; }))
    headers.push_back({"Require", "multiple-refer"});
  headers.push_back({"Contact", mcptt_contact(contact_target, service)});
  return headers;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1, the SIP REFER request outside a dialog to the URI identifying the pre-established
// session (step 1, the caller's Request-URI) with `content_id` the Content-ID of the body the Refer-To names:
//   - steps 7 (list) and 9 (alert group): a) the Refer-To a "cid" URL (RFC 2392) pointing to the
//     application/resource-lists+xml body (RFC 5366), b) one <entry> per targeted user (9 b): a single entry, the ad
//     hoc group) whose "uri" has the two Accept-Contact header fields of i) and ii) in its headers portion (RFC 3261
//     section 19.1.1), c) the Content-ID on that body;
//   - step 8 (criteria): a) the Refer-To a "cid" URL pointing to the application/vnd.3gpp.mcptt-info+xml body, which
//     has the Content-ID (d) names "the application/resource-lists MIME body part", which a REFER by criteria does
//     not have: the body the Refer-To points to is meant) and f) the criteria; b) and c), the two Accept-Contact
//     header fields, have no URI to go in, so the REFER itself carries them;
//   - step 12: the MCPTT-Info body; step 13: the location-info body (others); step 14: the SDP offer when given;
//     step 15 (clause 6.5 step 4): the SDP offer first.
inline Refer setup_refer(const Request &request, const DialogIdentifiers &session, std::string_view content_id,
                         std::string_view contact_target, const ServiceProfile &service = mcptt_service) {
  if (request.info_xml.empty()) throw std::invalid_argument("an ad hoc group call REFER needs its MCPTT-Info");
  Refer refer;
  refer.headers = refer_headers(cid_refer_to(content_id), session, contact_target, service);
  if (!request.sdp.empty()) refer.parts.push_back({"application/sdp", request.sdp});
  BodyPart info{service.info_mime, request.info_xml};
  if (request.target == Target::criteria) {
    for (auto &header : refer_accept_contacts(service)) refer.headers.push_back(std::move(header));
    info.content_id = std::string(content_id);
    refer.parts.push_back(std::move(info));
  } else {
    if (request.users.empty()) throw std::invalid_argument("an ad hoc group call REFER needs its targets");
    if (request.target == Target::alert_group && request.users.size() != 1)
      throw std::invalid_argument("the REFER of a call following an ad hoc emergency alert names its one group");
    std::vector<ReferEntry> entries;
    for (const auto &user : request.users) entries.push_back({user, refer_accept_contacts(service), {}});
    refer.parts.push_back(refer_resource_list_part(entries, content_id, "mcx-entry"));
    refer.parts.push_back(std::move(info));
  }
  for (const auto &part : request.others) refer.parts.push_back(part);
  return refer;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.5.2.1 2): the Refer-To of the rejoin REFER: 1) the URI of the MCPTT session identity to rejoin,
// 2) with, in the headers portion of the SIP URI, a Content-Type header field "application/vnd.3gpp.mcptt-info+xml"
// and the hname "body" holding the MCPTT-Info (`info_xml`, with <session-type> "adhoc"), and, as the entries of the
// setup REFER have (clause 17.2.2.2.1 step 7 b)), the two Accept-Contact header fields.
inline std::string rejoin_refer_to(std::string_view session_identity, std::string_view info_xml,
                                   const ServiceProfile &service = mcptt_service) {
  if (session_identity.empty() || session_identity.find_first_of("?<>\r\n \t") != std::string_view::npos)
    throw std::invalid_argument("invalid MCPTT session identity to rejoin");
  if (info_xml.empty()) throw std::invalid_argument("the rejoin REFER needs its MCPTT-Info");
  std::string uri(session_identity);
  char separator = '?';
  const auto append = [&](std::string_view name, std::string_view value) {
    uri += separator;
    uri += escape_uri_header(name);
    uri += '=';
    uri += escape_uri_header(value);
    separator = '&';
  };
  for (const auto &header : refer_accept_contacts(service)) append(header.name, header.value);
  append("Content-Type", service.info_mime);
  append("body", info_xml);
  return "<" + uri + ">";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.5.2 6) and 7) with a body for the BYE asked for: the Refer-To of the release REFER, the MCPTT
// session identity to release with the "method" SIP URI parameter "BYE", and, in the headers portion of the SIP URI
// (RFC 3261 section 19.1.1), the Content-Type "application/vnd.3gpp.mcptt-info+xml" and the hname "body" holding the
// MCPTT-Info (`info_xml`). Clause 11.1.1.2.2.1 p10 1)a)iv)D)I): the <release-reason> "in the SIP BYE request".
inline std::string bye_refer_to_with_body(std::string_view session_identity, std::string_view info_xml,
                                          const ServiceProfile &service = mcptt_service) {
  if (session_identity.empty() || session_identity.find_first_of("?<>\r\n \t") != std::string_view::npos)
    throw std::invalid_argument("invalid MCPTT session identity to release");
  if (info_xml.empty()) throw std::invalid_argument("the release REFER's BYE body needs its MCPTT-Info");
  return "<" + std::string(session_identity) + ";method=BYE?" + escape_uri_header("Content-Type") + "=" +
         escape_uri_header(service.info_mime) + "&" + escape_uri_header("body") + "=" + escape_uri_header(info_xml) + ">";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.5.2.1: the rejoin REFER: clause 17.2.2.2.1 with the Refer-To of rejoin_refer_to (the
// clarification of its steps 7 to 9) and, step 12 being kept, the MCPTT-Info as a body of the REFER as well
// (`body_info_xml`: the same document; the Refer-To's own copy may be encrypted, clause 6.6.2.1). A rejoin in the
// MCPTT emergency state is an emergency request (clause 17.2.2.2.1 step 10 -> clause 6.2.8.1.21: the MCPTT-Info's
// <adhoc-emergency-ind> "true" and 5) the `resource_priority` of clause 6.2.8.1.15).
inline Refer rejoin_refer(std::string_view session_identity, std::string_view uri_info_xml,
                          std::string_view body_info_xml, const DialogIdentifiers &session,
                          std::string_view contact_target, std::string_view resource_priority = {},
                          const ServiceProfile &service = mcptt_service) {
  Refer refer;
  refer.headers =
      refer_headers(rejoin_refer_to(session_identity, uri_info_xml, service), session, contact_target, service);
  if (!resource_priority.empty()) refer.headers.push_back({"Resource-Priority", std::string(resource_priority)});
  refer.parts.push_back({service.info_mime, std::string(body_info_xml)});
  return refer;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.4.2: the rejoin of an ongoing prearranged group call within the pre-established session:
// the REFER of clause 10.1.1.2.2.1 (clause 10.1.2.2.2.1) whose Refer-To, in place of the "cid" URL of steps 2 and 3,
// 1) is the URI of the MCPTT session identity to rejoin, 2) with the Content-Type "application/vnd.3gpp.mcptt-info+xml"
// and the hname "body" holding the MCPTT-Info (`info_xml`, <session-type> "prearranged") in its headers portion, and,
// as step 3 a) and b) give the entry, the two Accept-Contact header fields (rejoin_refer_to). The other header fields
// of clause 10.1.2.2.2.1: step 8 P-Preferred-Service, step 9 Supported "norefersub" and Refer-Sub "false", step 10
// Target-Dialog (pre_established_refer_headers; no Require "multiple-refer": the Refer-To names no resource list,
// RFC 5368). Step 1, the Request-URI, and step 11, the Contact with the g.3gpp.mcptt media feature tag, are the SIP
// engine's (the session's URI; contact_uri with the service tags); steps 5 and 7, the Resource-Priority, the caller's.
inline std::vector<SipHeader> prearranged_rejoin_headers(std::string_view session_identity, std::string_view info_xml,
                                                         const DialogIdentifiers &session) {
  return pre_established_refer_headers(rejoin_refer_to(session_identity, info_xml), session);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.3.2.1 with clause 6.2.5.2: the release REFER of the ad hoc group session for all: steps 4 and
// 5 Refer-Sub "false" and Supported "norefersub", steps 6 and 7 the Refer-To the MCPTT session identity with method
// "BYE", step 8 Target-Dialog, and 17.2.3.2.1 1) the Reason header field (RFC 3326) with protocol SIP, cause 200 and
// reason-text "User requested release" (as against the leave of clause 6.2.4.2, which has none).
inline std::vector<SipHeader> release_refer_headers(std::string_view session_identity,
                                                    const DialogIdentifiers &session,
                                                    const ServiceProfile &service = mcptt_service) {
  auto headers = pre_established_refer_headers(bye_refer_to(session_identity), session, service);
  headers.push_back({"Reason", "SIP;cause=200;text=\"User requested release\""});
  return headers;
}

} // namespace mcx::adhoc_refer
