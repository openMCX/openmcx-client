//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// The MCVideo client's pre-established session and the calls over it (decision D3 of the TS 24.281 step 6): the
// session (set up as TS 24.379 clause 8.2.1 sets up the MCPTT one, with the MCVideo ICSI and media: TS 24.281 clause
// 22.2.2.2 has an Editor's Note that the MCVideo establishment "will be defined in the future"), the ambient viewing
// call over it (clause 15.2.2.1), the ad hoc group call within it (clauses 22.2.2.2.1, 22.2.5.2.1), the release and
// leave of a call over it by REFER "BYE" (clauses 6.2.5.2, 15.2.2.3, 22.2.3.2.1, 22.2.4.2.1), the requests the
// participating function sends in its dialog (clauses 15.2.2.4, 22.2.2.2.1 re-INVITE with 6.2.8.1.24, 22.2.2.2.2)
// and the INVITE with Replaces that replaces it (clause 6.2.3.1.1 steps 6) and 9), clause 15.2.2.2 NOTE). See
// Client::McvideoPreSession for how the session and its calls hold their media.
//
// TS 24.581 defines no call control over a pre-established MCVideo session (TS 24.281 clauses 15.2.2.1 and 15.2.2.5,
// Editor's Notes): "interact with the media plane" has no message here. The call over the session is established on
// the final 2xx to its REFER and released on the 2xx to the REFER "BYE" or on the participating function's SIP INFO.
//
// Configuration (mcvideo): "pre_established" (false: the session commands are refused), "pre_established_uri" (the
// PSI identifying pre-established session set-up; default <service_uri>;mcvideo-pre-established),
// "pre_established_media" (the session's audio_port, video_port and control_port; default the call ports + 10) and
// "calls_over_pre_established" (true: ambient viewing and ad hoc group calls go over an established session not in
// use).
//
// Specifications: TS 24.281 V19.6.0 (Rel-19), TS 24.379 V19.7.0 (Rel-19), RFC 3515, RFC 4488, RFC 4538, RFC 3891,
// RFC 3326, RFC 2392, RFC 5366.

#include "client.hpp"

#include "adhoc_refer.hpp"

namespace mcx {
namespace {

// Helper: a Content-ID for a cid URL (RFC 2392).
std::string new_content_id() { return random_id().substr(0, 16) + "@mcx"; }

// Helper: the MCVideo information of a request (its application/vnd.3gpp.mcvideo-info+xml part), if any.
std::optional<McpttInfo> mcvideo_info_of(const SipMessage &message) {
  for (const auto &part : message.parts)
    if (part.content_type == mcvideo_service.info_mime) return parse_service_info(part.body, mcvideo_service);
  if (message.content_type == mcvideo_service.info_mime && !message.body.empty())
    return parse_service_info(message.body, mcvideo_service);
  return std::nullopt;
}

} // namespace

//------------------------------------------------------------------------------
// The session's ports (mcvideo.pre_established_media), by default those of the calls + 10.
Json Client::mcvideo_pre_ports() const {
  const auto &mcvideo = cfg_.at("mcvideo");
  if (mcvideo.contains("pre_established_media")) return mcvideo.at("pre_established_media");
  const auto &media = mcvideo.at("media");
  return {{"audio_port", media.at("audio_port").get<unsigned>() + 10},
          {"video_port", media.at("video_port").get<unsigned>() + 10},
          {"control_port", media.at("control_port").get<unsigned>() + 10}};
}

//------------------------------------------------------------------------------
// The PSI identifying pre-established session set-up (TS 24.281 clause 6.3.1.1 first item: "a public service identity
// of the participating MCVideo function that ... identif[ies] the pre-established session set-up").
std::string Client::mcvideo_pre_target() const {
  return cfg_.at("mcvideo").value("pre_established_uri", mcvideo_service_uri() + ";mcvideo-pre-established");
}

//------------------------------------------------------------------------------
// "mcvideo-pre-establish": as TS 24.379 clause 8.2.1, an initial INVITE to that PSI with an SDP offer only (Accept
// "application/sdp"): the MCVideo media of TS 24.281 clause 6.2.1 (audio, video and the transmission control
// channel) on the session's ports, without an implicit transmission request; the MCVideo P-Preferred-Service and
// Accept-Contact header fields as the client's calls have them (TS 24.281 clause 10.2.2.2.1 steps 4 to 6).
void Client::mcvideo_pre_establish() {
  if (!cfg_.at("mcvideo").value("pre_established", false))
    throw std::runtime_error("MCVideo pre-established sessions are not enabled (mcvideo.pre_established)");
  if (!mcvideo_authorized_) throw std::runtime_error("MCVideo pre-established session requires authorisation");
  if (mcvideo_pre_) throw std::runtime_error("an MCVideo pre-established session already exists");
  const auto ports = mcvideo_pre_ports();
  auto media = new_mcvideo_call(&ports);
  auto session = std::make_unique<McvideoPreSession>();
  session->local = media.local;
  session->local.implicit_request = session->local.granted = false;
  // With the MCVideo media protected (TS 33.180 clause 7.4) the session's media are, so that a call over it keeps
  // "the SDP parameters of the pre-established session" (TS 24.281 clause 15.2.2.1 p5 8)c), clause 22.2.2.2.1 12)):
  // the keys are the call's (its PCK or GMK).
  if (protected_media()) session->local.protected_media = true;
  session->audio = std::move(media.audio);
  session->video = std::move(media.video);
  session->control = std::move(media.control);
  mcvideo_pre_ = std::move(session);
  auto headers = mcvideo_call_headers();
  headers.push_back({"Accept", "application/sdp"});
  mcvideo_pre_->dialog = sip_.invite(
      mcvideo_pre_target(), mcvideo_pre_->local, {},
      [this](const SipResponse &response) {
        if (response.status_code >= 300) {
          mcvideo_last_call_ = {{"pre_session_failure", response.status_code},
                                {"warning", std::string(get_header(response.headers, "Warning"))}};
          event("mcvideo_pre_session_failed", {{"status", response.status_code}});
          if (mcvideo_pre_ && mcvideo_pre_->state == "establishing") mcvideo_pre_.reset();
        } else if (response.status_code / 100 == 2 && mcvideo_pre_) {
          // TS 24.379 clause 8.2.2 step 9 a): the Contact of the 200 (OK) is the URI identifying the session.
          mcvideo_pre_->uri = contact_uri_of(get_header(response.headers, "Contact"));
        }
        mcvideo_pre_status();
      },
      headers);
  event("mcvideo_pre_session_requested", {{"dialog", mcvideo_pre_->dialog}, {"target", mcvideo_pre_target()}});
  mcvideo_pre_status();
}

//------------------------------------------------------------------------------
// "mcvideo-pre-release": as TS 24.379 clause 8.4.1.1, a BYE in the session's dialog; a call over it ends with it.
void Client::mcvideo_pre_release() {
  if (!mcvideo_pre_) throw std::runtime_error("no MCVideo pre-established session");
  mcvideo_pre_->state = "releasing";
  sip_.bye(mcvideo_pre_->dialog);
  mcvideo_pre_status();
}

//------------------------------------------------------------------------------
// A call can go over the session: established, its media not held by a call, not being replaced, and the calls over
// it not switched off (mcvideo.calls_over_pre_established).
bool Client::mcvideo_pre_usable() const {
  return mcvideo_pre_ && mcvideo_pre_->state == "established" && mcvideo_pre_->audio && !mcvideo_pre_->uri.empty() &&
         mcvideo_pre_->replaced_by.empty() && cfg_.at("mcvideo").value("calls_over_pre_established", true);
}

//------------------------------------------------------------------------------
// The session's dialog confirmed (established) or ended (released; a call over it ends with it).
bool Client::mcvideo_pre_state(std::string_view dialog, SipCallState state) {
  if (!mcvideo_pre_ || dialog != mcvideo_pre_->dialog) return false;
  if (state == SipCallState::confirmed && mcvideo_pre_->state == "establishing") {
    mcvideo_pre_->state = "established";
    event("mcvideo_pre_session_established", {{"dialog", mcvideo_pre_->dialog}, {"session_uri", mcvideo_pre_->uri}});
  } else if (state == SipCallState::disconnected) {
    event("mcvideo_pre_session_released", {{"dialog", mcvideo_pre_->dialog}});
    const bool call_over = mcvideo_call_ && mcvideo_call_->over_pre;
    if (call_over) mcvideo_end_call("pre-established session released", true);
    mcvideo_pre_.reset();
  }
  mcvideo_pre_status();
  return true;
}

//------------------------------------------------------------------------------
// The session's negotiated media (its INVITE's answer, a later offer of the participating function); during a call
// over the session they are that call's too.
bool Client::mcvideo_pre_media(std::string_view dialog, const MediaDescription &media) {
  if (!mcvideo_pre_ || dialog != mcvideo_pre_->dialog) return false;
  if (!media.video || media.control != mcvideo_pre_->local.control)
    throw std::runtime_error("MCVideo pre-established session without MCVideo media");
  mcvideo_pre_->remote = media;
  if (mcvideo_call_ && mcvideo_call_->over_pre) mcvideo_call_->remote = media;
  mcvideo_pre_status();
  return true;
}

//------------------------------------------------------------------------------
// The new call takes the session's sockets and negotiated media (over: the call is over the session and gives them
// back at its end; otherwise, a call replacing the session, they go with it).
void Client::mcvideo_pre_take_media(McvideoCall &call) {
  auto &session = *mcvideo_pre_;
  const bool protected_media = call.local.protected_media;
  call.local = session.local;
  call.local.protected_media = call.local.protected_media || protected_media;
  call.remote = session.remote;
  call.audio = std::move(session.audio);
  call.video = std::move(session.video);
  call.control = std::move(session.control);
}

void Client::mcvideo_pre_return_media(McvideoCall &call) {
  if (!mcvideo_pre_ || mcvideo_pre_->audio || !call.audio) return;
  if (!call.over_pre && mcvideo_pre_->replaced_by != call.dialog) return;
  mcvideo_pre_->audio = std::move(call.audio);
  mcvideo_pre_->video = std::move(call.video);
  mcvideo_pre_->control = std::move(call.control);
  mcvideo_pre_->replaced_by.clear();
}

//------------------------------------------------------------------------------
// The To of a REFER over the session: the URI of the session's INVITE (TS 37.579-1 table 5.5.2.12-1, as for MCPTT).
std::vector<SipHeader> Client::mcvideo_pre_refer_headers(std::vector<SipHeader> headers) const {
  headers.push_back({"To", "<" + mcvideo_pre_target() + ">"});
  return headers;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.2.1 (the user's rights, p1 and p2, are checked by mcvideo_ambient_call): the SIP REFER request
// outside a dialog (p3, RFC 3515, RFC 4488):
//   p4 (end-to-end security): 1) to 7) the PCK for the invited user, its PCK-ID ("0001" purpose) and the signed
//      MIKEY-SAKKE I_MESSAGE with this user in IDRi (mcvideo_offer_pck, TS 33.180 clause 7.3), offered in 8)c);
//   p5 1) the Request-URI the URI identifying the session; 2) Refer-Sub "false"; 3) Supported "norefersub"; 4)
//      Require "multiple-refer" (3) and 4) run together in the clause: D-31); 6) P-Preferred-Service the MCVideo ICSI;
//      7) the Refer-To a cid URL (RFC 2392) naming the application/resource-lists+xml body (RFC 5366), whose
//      Content-ID it is; 8) a single <entry> whose "uri" is the target's MCVideo ID with, in the headers portion of
//      the SIP URI, a) the mcvideo-info (i) <session-type> "ambient-viewing", ii)/iii) <ambient-viewing-type>
//      "local-init" or "remote-init"), b) Priv-Answer-Mode "Auto" (RFC 5373) and c) with end-to-end security the SDP
//      of the session with the I_MESSAGE; d) a locally initiated call's implicit transmission request (clause 6.4):
//      the viewed-to user asks to transmit once the call is established (request_on_active, as the on-demand callee
//      does); 9) Target-Dialog identifying the session (RFC 4538).
// The client's role is known from the request (p8 3)): the viewed-to user of a locally initiated call is given no
// indication of the call's setup (p6 2)) nor of its establishment (p8 1)) (mcvideo_ambient_hidden).
void Client::mcvideo_pre_ambient_call(const std::string &target, const std::string &type) {
  auto &session = *mcvideo_pre_;
  const auto ids = sip_.dialog_identifiers(session.dialog);
  if (!ids) throw std::runtime_error("the MCVideo pre-established session's dialog is gone");
  mcvideo_call_.emplace();
  const McvideoCallSetup setup{mcvideo_call_};
  auto &call = *mcvideo_call_;
  call.generation = ++mcvideo_generation_;
  call.decoder = std::make_unique<video::Decoder>();
  mcvideo_pre_take_media(call);
  call.over_pre = true;
  call.dialog = "mcvideo-pre-call-" + random_id();
  call.type = "private";
  call.peer = target;
  call.state = "calling";
  call.ambient_type = type;
  call.ambient_role = type == "local-init" ? "viewed-to" : "viewing";
  call.may_release = false; // until the 2xx carries the release capability (clause 15.2.2.3 step 1 b))
  call.local.implicit_request = false;
  call.local.direction = type == "local-init" ? "sendonly" : "recvonly";
  if (call.local.video) call.local.video->direction = call.local.direction;
  call.request_on_active = type == "local-init"; // p5 8)d)
  McpttInfo info;
  info.session_type = "ambient-viewing";  // p5 8)a)i)
  info.ambient_listening_type = type;     // p5 8)a)ii), iii)
  const auto pck = mcvideo_offer_pck(target); // p4 1) to 7)
  std::vector<BodyPart> body;
  if (pck) {
    auto offer = call.local;
    offer.granted = false;
    body.push_back({"application/sdp", make_sdp(offer, 1), new_content_id()}); // p5 8)c)
  }
  auto info_xml = service_info_xml(info, mcvideo_service);
  if (mcvideo_xml_protection()) info_xml = xmlsec::encrypt(info_xml, mcvideo_xml_key(), mcvideo_xml_profile());
  body.push_back({mcvideo_service.info_mime, info_xml, new_content_id()});
  const ReferEntry entry{target, {{"Priv-Answer-Mode", "Auto"}}, body}; // p5 8)b)
  const auto content_id = new_content_id();
  const auto headers =
      mcvideo_pre_refer_headers(pre_established_refer_headers(cid_refer_to(content_id), *ids, mcvideo_service));
  sip_.refer(session.uri, {refer_resource_list_part(entry, content_id, "mcx-entry")}, headers,
             [this, generation = call.generation](const SipResponse &response) {
               mcvideo_pre_refer_answered(generation, response);
             });
  if (pck) mcvideo_bind_pck(*pck, true);
  event("mcvideo_pre_refer_sent", {{"call", call.dialog}, {"session_type", "ambient-viewing"}, {"target", target},
                                   {"ambient_type", type}});
  mcvideo_pre_status();
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.2.1 (the <allow-adhoc-group-call-support> check, p1, and the priority states of steps 14)
// and 15) are mcvideo_adhoc_call's): the SIP REFER request outside a dialog (p2) to the URI identifying the session
// (p3 1)), built by adhoc_refer::setup_refer with the MCVideo profile: 2) Refer-Sub "false", 3) Supported
// "norefersub", 4) Require "multiple-refer", 6) P-Preferred-Service the MCVideo ICSI, 7) (a list) the Refer-To a cid
// URL naming the resource list whose entries have, in the headers portion of their URI, b) i) and ii) the two
// Accept-Contact header fields, with c) its Content-ID; 8) (criteria) the Refer-To a cid URL naming the mcvideo-info
// body, which has the Content-ID (d): D-32), b) and c) the Accept-Contact header fields in the REFER, f) the criteria;
// 10) the mcvideo-info body (a) <session-type> "adhoc", b) <mcvideo-client-id>, c) i) the functional alias in use, iii)
// <end-to-end-security> "true" for protected media); 12) no SDP offer (the session's parameters stay, no implicit
// request); 13) the bodies as clause 6.5 says (the SIP engine's multipart/mixed); 14), 15) the Resource-Priority of
// a priority call (clauses 6.2.8.1.19, 6.2.8.1.23; `priority_headers`); 16) Target-Dialog; 17) the Contact with the
// g.3gpp.mcvideo and g.3gpp.icsi-ref media feature tags; 18) sent.
// TS 24.281 clause 22.2.5.2.1 (rejoin_uri): the same REFER whose Refer-To is 1) the MCVideo session identity to rejoin
// with 2) the Content-Type application/vnd.3gpp.mcvideo-info+xml and the hname "body" holding the mcvideo-info
// (<session-type> "adhoc") in the headers portion of its URI (adhoc_refer::rejoin_refer).
void Client::mcvideo_pre_adhoc_refer(const std::vector<std::string> &targets, const std::string &criteria,
                                     const McpttInfo &info, const std::vector<SipHeader> &priority_headers,
                                     const std::string &rejoin_uri) {
  auto &session = *mcvideo_pre_;
  const auto ids = sip_.dialog_identifiers(session.dialog);
  if (!ids) throw std::runtime_error("the MCVideo pre-established session's dialog is gone");
  auto &call = *mcvideo_call_;
  // The call's own ports (bound by new_mcvideo_call) give way to the session's.
  mcvideo_pre_take_media(call);
  call.over_pre = true;
  call.dialog = "mcvideo-pre-call-" + random_id();
  std::string resource_priority;
  for (const auto &header : priority_headers)
    if (header.name == "Resource-Priority") resource_priority = header.value;
  const auto info_xml = service_info_xml(info, mcvideo_service);
  adhoc_refer::Refer refer;
  if (!rejoin_uri.empty()) {
    const auto in_uri =
        mcvideo_xml_protection() ? xmlsec::encrypt(info_xml, mcvideo_xml_key(), mcvideo_xml_profile()) : info_xml;
    refer = adhoc_refer::rejoin_refer(rejoin_uri, in_uri, info_xml, *ids, sip_.contact_target(), resource_priority,
                                      mcvideo_service);
  } else {
    adhoc_refer::Request request;
    request.target = criteria.empty() ? adhoc_refer::Target::list : adhoc_refer::Target::criteria;
    request.users = targets;
    request.info_xml = info_xml;
    refer = adhoc_refer::setup_refer(request, *ids, new_content_id(), sip_.contact_target(), mcvideo_service);
    if (!resource_priority.empty()) refer.headers.push_back({"Resource-Priority", resource_priority});
  }
  sip_.refer(session.uri, refer.parts, mcvideo_pre_refer_headers(refer.headers),
             [this, generation = call.generation](const SipResponse &response) {
               mcvideo_pre_refer_answered(generation, response);
             });
  event("mcvideo_pre_refer_sent", {{"call", call.dialog},
                                   {"session_type", "adhoc"},
                                   {"targets", targets},
                                   {"criteria", criteria},
                                   {"rejoin", rejoin_uri},
                                   {"priority", call.priority_requested}});
  mcvideo_pre_status();
}

//------------------------------------------------------------------------------
// The final response to the REFER of a call over the session:
//   - a 4xx, 5xx or 6xx: the call fails (TS 24.281 clause 22.2.2.2.1 4xx steps 1) and 2): the user told, the priority
//     ad hoc call states reset by clause 6.2.8.1.21; mcvideo_invite_answered) and its media go back to the session;
//   - a 2xx: TS 24.281 clause 15.2.2.1 p6 (1) the media plane: none defined; 2) no indication of the setup to the
//     viewed-to user of a locally initiated call) and p8 (on the call's establishment, which no media plane message
//     tells here: 1) no indication for a locally initiated call, 2) an indication for a remotely initiated one, 3) and
//     4) the ambient viewing client role and type cached with the call); TS 24.281 clause 22.2.2.2.1 2xx steps 2) (the
//     <preconfigured-group-id>'s security information) and 3) (the <mcvideo-calling-group-id>), clause 15.2.2.3 step
//     1) b) (the release capability in the 2xx): mcvideo_invite_answered. The Contact of the 2xx is the MCVideo session
//     identity of the call, which the REFER "BYE" names (clause 6.2.5.2 step 6)).
void Client::mcvideo_pre_refer_answered(unsigned generation, const SipResponse &response) {
  if (response.status_code < 200) return;
  if (!mcvideo_call_ || mcvideo_call_->generation != generation || !mcvideo_call_->over_pre) return;
  event("mcvideo_pre_refer_answered", {{"status", response.status_code}});
  mcvideo_invite_answered(generation, response);
  if (response.status_code >= 300 || !mcvideo_call_ || mcvideo_call_->generation != generation) {
    mcvideo_pre_status();
    return;
  }
  auto &call = *mcvideo_call_;
  // The session's negotiated media are the call's: the participant's transmission control timers start with them.
  if (call.remote) {
    try {
      mcvideo_media(call.dialog, *call.remote);
    } catch (const std::exception &error) {
      event("mcvideo_pre_media_refused", {{"reason", error.what()}});
    }
  }
  mcvideo_call_state(call.dialog, SipCallState::confirmed);
  if (mcvideo_call_ && mcvideo_call_->generation == generation && !mcvideo_call_->ambient_type.empty())
    status_["mcvideo_pre_ambient_cache"] = {{"ambient_role", mcvideo_call_->ambient_role},
                                            {"ambient_type", mcvideo_call_->ambient_type}};
  mcvideo_pre_status();
}

//------------------------------------------------------------------------------
// TS 24.281 clause 6.2.5.2: the release of the call over the session: 1) the media plane (none defined); 2) a SIP
// REFER request outside a dialog (RFC 3515, RFC 4488) to 3) the URI identifying the session, with 4) Refer-Sub
// "false", 5) Supported "norefersub", 6) the Refer-To the MCVideo session identity to release (the Contact of the
// REFER's 2xx; before it, the session's own URI) 7) with the "method" SIP URI parameter "BYE", 8) Target-Dialog
// identifying the session; 9) sent. release_for_all: clause 22.2.3.2.1, the release of an ad hoc group session for
// every participant, the same REFER with 1) the Reason header field (RFC 3326) protocol SIP, cause 200, text "User
// requested release". Without it, clause 22.2.4.2.1 (leave an ad hoc group session; the clause cites a clause 6.2.4.2
// TS 24.281 does not have: the REFER "BYE" of TS 24.379 clause 6.2.4.2, which is this one). On the final response the
// call ends and its media go back to the session: clause 15.2.2.3 p3 (the viewed-to user given no indication of the
// end, mcvideo_ambient_hidden; the cached role and type cleared with the call); clause 6.2.8.1.25 (the ad hoc group's
// priority states, mcvideo_end_call).
void Client::mcvideo_pre_release_call(const std::string &reason, bool release_for_all) {
  auto &call = *mcvideo_call_;
  const auto ids = mcvideo_pre_ ? sip_.dialog_identifiers(mcvideo_pre_->dialog) : std::nullopt;
  const auto identity = !call.session_uri.empty() ? call.session_uri : mcvideo_pre_ ? mcvideo_pre_->uri : std::string{};
  if (!ids || identity.empty()) return mcvideo_end_call(reason, true);
  auto headers = release_for_all ? adhoc_refer::release_refer_headers(identity, *ids, mcvideo_service)
                                 : pre_established_refer_headers(bye_refer_to(identity), *ids, mcvideo_service);
  call.state = "releasing";
  sip_.refer(mcvideo_pre_->uri, {}, mcvideo_pre_refer_headers(std::move(headers)),
             [this, generation = call.generation, reason, release_for_all](const SipResponse &response) {
               if (response.status_code < 200) return;
               event("mcvideo_pre_call_released", {{"status", response.status_code},
                                                   {"release_for_all", release_for_all}});
               if (mcvideo_call_ && mcvideo_call_->generation == generation) {
                 if (!mcvideo_call_->ambient_type.empty()) status_.erase("mcvideo_pre_ambient_cache");
                 mcvideo_end_call(reason, true);
               }
               mcvideo_pre_status();
             });
  event("mcvideo_pre_release_sent", {{"session_identity", identity}, {"release_for_all", release_for_all}});
}

//------------------------------------------------------------------------------
// Requests of the participating function in the session's dialog:
//   - BYE: 200 (OK); the dialog's end releases the session (mcvideo_pre_state).
//   - INFO with a mcvideo-info <release-reason> (TS 24.281 clause 15.2.2.4): 1) the viewed-to user is given no
//     indication that the call is being terminated, 2) the viewing user is (mcvideo_call_event); 3) the 200 (OK); 4)
//     clause 15.2.2.5: the call released keeping the session (1), 2) the same indications, 3) the cached role and type
//     cleared with the call). Any call over the session ends so (the participating function's release of it: no media
//     plane message tells it here).
//   - re-INVITE (or UPDATE) during a call over the session (TS 24.281 clause 22.2.2.2.1, re-INVITE steps, for the REFER
//     of an emergency or imminent peril ad hoc group call): 1) clause 6.2.8.1.24, 2) the Resource-Priority checked
//     (kept with the call), 3) to 5) a 200 (OK) whose SDP answer is based on the parameters already negotiated for
//     the session.
//   - re-INVITE without a call over the session, with a mcvideo-info <session-type> "adhoc" (TS 24.281 clause
//     22.2.2.2.2): the invitation of clause 22.2.2.1.2 with the re-INVITE in place of the INVITE: the call is over the
//     session (its media), answered at once (automatic commencement).
//   - any other offer: a modification of the session, answered with the session's media.
std::optional<SipResponse> Client::mcvideo_pre_request(const SipMessage &message) {
  if (!mcvideo_pre_ || message.dialog_id != mcvideo_pre_->dialog) return std::nullopt;
  SipResponse response;
  response.status_code = 200;
  if (message.method == "BYE") return response;
  if (message.method == "INFO") {
    const auto info = mcvideo_info_of(message);
    if (!info || info->release_reason.empty() || !mcvideo_call_ || !mcvideo_call_->over_pre) return response;
    auto &call = *mcvideo_call_;
    call.release_reason = info->release_reason;
    mcvideo_call_event("mcvideo_call_releasing", {{"release_reason", info->release_reason}}); // 1), 2)
    schedule([this, generation = call.generation] {
      if (!mcvideo_call_ || mcvideo_call_->generation != generation) return;
      if (!mcvideo_call_->ambient_type.empty()) status_.erase("mcvideo_pre_ambient_cache"); // 15.2.2.5 3)
      mcvideo_end_call("released", true);
      mcvideo_pre_status();
    });
    return response; // 3)
  }
  if (message.method != "INVITE" && message.method != "UPDATE") {
    response.status_code = 405;
    return response;
  }
  if (!message.remote_media || !message.remote_media->video ||
      message.remote_media->control != mcvideo_pre_->local.control) {
    response.status_code = 488;
    return response;
  }
  const auto &offer = *message.remote_media;
  // The answer from the session's parameters (TS 24.581 clauses 14.3.1 to 14.3.3: the offered priorities returned,
  // queueing only if both sides queue, nothing the offer did not have).
  const auto session_answer = [&] {
    auto answer = mcvideo_pre_->local;
    answer.floor_priority = offer.floor_priority;
    answer.reception_priority = offer.reception_priority;
    answer.queueing = offer.queueing && mcvideo_pre_->local.queueing;
    answer.implicit_request = answer.granted = false;
    answer.granted_audio_ssrc = answer.granted_video_ssrc = 0;
    if (answer.video && offer.video) answer.video->payload_type = offer.video->payload_type;
    return answer;
  };
  std::optional<McpttInfo> info;
  try {
    info = mcvideo_info_of(message);
  } catch (const std::exception &) {
    response.status_code = 400;
    return response;
  }
  if (mcvideo_call_ && mcvideo_call_->over_pre) {
    auto &call = *mcvideo_call_;
    if (call.type == "adhoc" && !call.priority_requested.empty()) {
      // TS 24.281 clause 6.2.8.1.24 (the ad hoc group's states, under the empty identity until the 2xx named it).
      if (!call.group.empty() && mcvideo_adhoc_groups_.contains("")) {
        mcvideo_adhoc_groups_[call.group] = mcvideo_adhoc_groups_[""];
        mcvideo_adhoc_groups_.erase("");
      }
      auto &states = mcvideo_adhoc_states(call.group);
      const auto emergency_ind = info ? info->adhoc_emergency : std::nullopt;
      const auto imminent_ind = info ? info->imminent_peril : std::nullopt;
      std::string granted;
      if (states["emergency_call"] == "MVEAGC 2: emergency-call-requested" && emergency_ind.value_or(true) &&
          !imminent_ind) {
        // 1) a) i) "MVEAG 2: in-progress" if not already set; ii) "MVEAGC 3: emergency-call-granted".
        if (states["emergency"] != "MVEAG 2: in-progress") states["emergency"] = "MVEAG 2: in-progress";
        states["emergency_call"] = "MVEAGC 3: emergency-call-granted";
        granted = "emergency";
      }
      if (states["imminent_call"] == "MVIAGC 2: imminent-peril-call-requested") {
        if (imminent_ind.value_or(true)) {
          // 2) a) i) "MVIAGC 3: imminent-peril-call-granted"; ii) "MVIAG 2: in-progress".
          states["imminent_call"] = "MVIAGC 3: imminent-peril-call-granted";
          states["imminent"] = "MVIAG 2: in-progress";
          granted = "imminent";
        } else if (emergency_ind == true) {
          // 2) b) <imminentperil-ind> "false" with <adhoc-emergency-ind> "true": the emergency ad hoc group state
          // "MVEAG 2: in-progress" (the clause's "MEAG 2"; NOTE: the call goes on at the emergency level).
          states["emergency"] = "MVEAG 2: in-progress";
          granted = "emergency";
        }
      }
      if (!granted.empty()) {
        call.priority = granted;
        call.priority_requested.clear();
        status_["mcvideo_adhoc_priority_state"] =
            granted == "imminent" ? states["imminent_call"] : states["emergency_call"];
      }
      // 2) the Resource-Priority header field checked (RFC 4412; kept with the call, no further action here).
      call.resource_priority = std::string(get_header(message.headers, "Resource-Priority"));
      event("mcvideo_pre_priority_reinvite",
            {{"group", call.group}, {"resource_priority", call.resource_priority}, {"granted", granted}});
    }
    response.local_media = session_answer(); // 3), 4)
    return response;                         // 5)
  }
  if (info && info->session_type == "adhoc" && !mcvideo_call_ && mcvideo_pre_->audio) {
    // TS 24.281 clause 22.2.2.2.2 with clause 22.2.2.1.2.
    mcvideo_adopt_invited_call(message, *info);
    const McvideoCallSetup setup{mcvideo_call_};
    auto &call = *mcvideo_call_;
    mcvideo_pre_take_media(call);
    call.over_pre = true;
    call.dialog = "mcvideo-pre-call-" + random_id();
    auto answer = mcvideo_answer_invite(message, *info);
    if (answer.status_code >= 300 || call.pending_answer) {
      mcvideo_pre_return_media(call);
      mcvideo_call_.reset();
      if (answer.status_code < 300) {
        answer = SipResponse{};
        answer.status_code = 488; // no manual commencement within the session here
      }
      return answer;
    }
    schedule([this, generation = call.generation] {
      if (!mcvideo_call_ || mcvideo_call_->generation != generation) return;
      if (mcvideo_call_->remote) {
        try {
          mcvideo_media(mcvideo_call_->dialog, *mcvideo_call_->remote);
        } catch (const std::exception &error) {
          event("mcvideo_pre_media_refused", {{"reason", error.what()}});
        }
      }
      mcvideo_call_state(mcvideo_call_->dialog, SipCallState::confirmed);
      mcvideo_pre_status();
    });
    event("mcvideo_pre_adhoc_invited", {{"group", call.group}});
    return answer;
  }
  response.local_media = session_answer();
  return response;
}

//------------------------------------------------------------------------------
// Helper: the session in the status document (mcvideo_pre_session), null when there is none.
void Client::mcvideo_pre_status() {
  if (!mcvideo_pre_) {
    status_["mcvideo_pre_session"] = nullptr;
    return;
  }
  status_["mcvideo_pre_session"] = {{"dialog", mcvideo_pre_->dialog},
                                    {"session_uri", mcvideo_pre_->uri},
                                    {"state", mcvideo_pre_->state},
                                    {"in_use", !mcvideo_pre_->audio},
                                    {"replaced_by", mcvideo_pre_->replaced_by}};
}

} // namespace mcx
