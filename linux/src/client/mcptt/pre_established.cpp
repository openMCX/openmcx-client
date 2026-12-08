//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The MCPTT client's pre-established session: establishment (TS 24.379 clause 8.2.1), modification by the user
// (clause 8.3.1.1) or by the participating function (clause 8.3.1.2), release by either side (clauses 8.4.1.1 and
// 8.4.1.2), with ICE (clause 4.9, RFC 8445: the client is the controlling agent, as the offerer) on the client's
// speech and floor sockets and an RTCP socket, and the call setup control state machine of TS 24.380 clause 9.2.2.
// Calls over the session (REFER, Connect) build on this (conformance/pre-est-feat.md M2 and M3).
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19), TS 37.579-2 V18.1.0 (Rel-18), RFC 8445,
// RFC 8839, RFC 3311.

#include "../core/client.hpp"
#include "../core/adhoc_refer.hpp"

#include "mcx/refer.hpp"

#include <arpa/inet.h>

namespace mcx {

namespace {
//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.2.2.2.1 2) and 3) (prearranged: clause 10.1.1.2.2.1; private and ambient listening: clauses
// 11.1.1.2.2.1 8), 11.1.6.2.2.1) with RFC 5366: the resource list the Refer-To names, one <entry> per target whose
// "uri" is the target with the headers portion of refer_entry_uri (the Accept-Contact or answer mode header fields and
// the hname "body"). Built here rather than by refer_resource_list_part, which bounds every entry URI at 4096
// characters as it bounds a conference URI: the entry carrying the SDP offer, the MCPTT-Info and the location-info of
// an implicit floor request (3) c) i) to iii)), both XML bodies encrypted (clause 6.6.2.1), exceeds it, and the
// request was refused locally ("invalid conference URI"). RFC 3261 and RFC 5366 bound no URI; the participating
// function's parser (parse_pre_established_refer) bounds the entry's target only.
BodyPart pre_session_refer_list(const std::vector<ReferEntry> &entries, const std::string &content_id,
                                std::string_view boundary) {
  if (entries.empty() || entries.size() > 64) throw std::runtime_error("REFER resource list of 1 to 64 entries");
  std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><resource-lists "
                    "xmlns=\"urn:ietf:params:xml:ns:resource-lists\"><list>";
  for (const auto &entry : entries) out += "<entry uri=\"" + xml_escape(refer_entry_uri(entry, boundary)) + "\"/>";
  out += "</list></resource-lists>";
  if (out.size() > 65536) throw std::runtime_error("REFER resource list too large"); // the protocol body bound
  return {resource_lists_mime, out, content_id};
}
} // namespace

//------------------------------------------------------------------------------
// TS 24.379 clause 8.2.1 step 1 (RFC 8445 section 5.1.1.1): the client's ICE agent, controlling, with host
// candidates on its speech RTP, RTCP and floor control sockets.
std::unique_ptr<IceAgent> Client::pre_session_agent(const MediaDescription &local) {
  IceLocalSockets sockets{local.address, local.audio_port, local.rtcp_port,
                          local.control == MediaControl::none ? std::uint16_t{0} : local.floor_port};
  return std::make_unique<IceAgent>(true, sockets,
                                    [this](IceStream stream, unsigned component, std::span<const std::uint8_t> packet,
                                           const std::string &host, std::uint16_t port) {
                                      if (stream == IceStream::Control)
                                        floor_.send(packet, host, port);
                                      else if (component == 2 && pre_session_ && pre_session_->rtcp)
                                        pre_session_->rtcp->send(packet, host, port);
                                      else
                                        audio_.send(packet, host, port);
                                    });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.2.1: "pre-establish [implicit]": an initial INVITE to the PSI identifying pre-established session
// set-up (clause 6.3.1.1; mcptt.pre_established_uri) with an SDP offer only (steps 1 to 10; TS 37.579-1 table
// 5.3.3.4-1: Content-Type application/sdp): the client's speech and floor control media, an implicit floor request
// when asked (TS 24.379 clause 6.4), the RTCP port and the ICE candidates (RFC 8839). The SIP engine adds the
// feature tags, Accept-Contact, P-Preferred-Service, Supported "timer" and Session-Expires (steps 3 to 8).
void Client::pre_establish_command(const std::string &cmd) {
  if (!authorized_) throw std::runtime_error("pre-established session setup requires service authorisation");
  if (pre_session_) throw std::runtime_error("a pre-established session already exists");
  const auto &mcptt = cfg_.at("mcptt");
  const auto target = mcptt.value("pre_established_uri", service() + ";mcptt-pre-established");
  auto session = std::make_unique<PreSession>();
  session->local = local_;
  session->local.floor_priority.reset();
  session->local.floor_ssrc = random_ssrc();
  session->local.granted_audio_ssrc = 0;
  session->local.implicit_request = cmd.ends_with(" implicit");
  session->local.rtcp_port = static_cast<std::uint16_t>(local_.audio_port + 1);
  session->rtcp = std::make_unique<UdpSocket>(cfg_.at("media").value("bind", std::string("0.0.0.0")),
                                              session->local.rtcp_port);
  session->control = std::make_unique<PreEstablishedClient>(session->local.floor_ssrc);
  session->ice = pre_session_agent(session->local);
  session->local.ice = session->ice->local_description();
  pre_session_ = std::move(session);
  // TS 37.579-1 table 5.3.3.4-1: Accept "application/sdp" only (no MCPTT-Info is offered or expected).
  pre_session_->dialog = sip_.invite(
      target, pre_session_->local, {}, [this](const SipResponse &response) { pre_session_answered(response); },
      {{"Accept", "application/sdp"}});
  pre_session_status();
  event("pre_session_requested", {{"dialog", pre_session_->dialog}, {"implicit", pre_session_->local.implicit_request}});
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.2.1: the final response to the INVITE: a 2xx gives the URI identifying the session (its Contact,
// TS 24.379 clause 8.2.2 step 9 a); the negotiated media come with on_media (pre_session_media). A failure ends it
// and is recorded (TS 24.379 clause 8.2.2 step 5: 403 with warning text 100) even when the SIP engine reported the
// dialog's end first (it notifies the disconnected state before it dispatches the final response, so
// pre_session_state may already have cleared the session).
void Client::pre_session_answered(const SipResponse &response) {
  if (response.status_code >= 300) {
    status_["last_call_failure"] = {{"status", response.status_code},
                                    {"warning", std::string(get_header(response.headers, "Warning"))}};
    event("pre_session_failed", {{"status", response.status_code}});
    if (pre_session_ && pre_session_->state == "establishing") pre_session_.reset();
    pre_session_status();
    return;
  }
  if (!pre_session_) return;
  if (response.status_code / 100 == 2) pre_session_->uri = contact_uri_of(get_header(response.headers, "Contact"));
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.2.1 ("Upon receiving a SIP 2xx response ... shall interact with the media plane") and clauses
// 8.3.1.1 and 8.3.1.2: the session's negotiated media; the first answer starts the ICE checks (RFC 8445 section
// 6.1.4); new credentials in a later offer or answer restart them (section 9).
bool Client::pre_session_media(std::string_view dialog, const MediaDescription &media) {
  if (!pre_session_ || dialog != pre_session_->dialog) return false;
  const auto previous = pre_session_->remote && pre_session_->remote->ice ? pre_session_->remote->ice->ufrag
                                                                          : std::string{};
  // RFC 3264 section 8.2: a call over the session without floor control keeps the session's control channel.
  pre_session_->remote = session_media_keeping_control(media, pre_session_->remote);
  // TS 24.380 clause 4.3: the Acknowledge carries the SSRC of the participating function's "mc_floor_ssrc".
  pre_session_->control->set_ssrc(pre_session_->remote->floor_ssrc);
  if (media.ice && pre_session_->ice) {
    if (pre_session_->ice->state() == IceState::Gathered) {
      pre_session_->ice->start(*pre_session_->remote->ice);
    } else if (media.ice->ufrag != previous) {
      pre_session_->ice = pre_session_agent(pre_session_->local);
      pre_session_->local.ice = pre_session_->ice->local_description();
      pre_session_->ice->start(*media.ice);
    }
  }
  // TS 24.380 clause 14.3.4: the answer to this client's re-INVITE during its call over the session
  // (call_reinvite_dialog) answers the call's implicit floor request, as an on-demand call's answer does.
  if (call_over_pre_session() && remote_ && implicit_offered_) {
    remote_->implicit_request = media.implicit_request;
    remote_->granted = media.granted;
    remote_->granted_audio_ssrc = media.granted_audio_ssrc;
    remote_->floor_priority = media.floor_priority;
    implicit_floor_answered();
  }
  pre_session_status();
  return true;
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 10.1.1.2.1.3 to 10.1.1.2.1.5 and 11.1.1.2.1.4, 11.1.1.2.1.5: a re-INVITE during a call over the
// session goes in the session's dialog (to its remote target, the URI identifying the session, clause 8.2.2 step 9 a),
// there being no other: the participating function takes it, with MCPTT-Info, as the call's (clause 10.1.1.3.1.3).
std::string Client::call_reinvite_dialog() const {
  if (!call_over_pre_session()) return dialog_;
  if (!pre_session_ || pre_session_->state != "established")
    throw std::runtime_error("the pre-established session of the call is gone");
  return pre_session_->dialog;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.3 step 6, clause 10.1.1.2.1.4 step 7 (NOTE 2), clause 11.1.1.2.1.5 step 3 (NOTE): over
// the session the offer is the session's media as negotiated (its speech, floor control and RTCP ports, its floor
// SSRC and ICE attributes, the floor priority last negotiated, TS 24.380 clause 14.3.3); the implicit floor request
// is the call's (an upgrade's, TS 24.379 clause 6.4), not the session's own setting (clause 8.3.1.1).
MediaDescription Client::call_reinvite_offer() const {
  if (!call_over_pre_session() || !pre_session_) return offer_media();
  auto offer = pre_session_->local;
  offer.floor_ssrc = client_rules::offer_floor_ssrc(offer.floor_ssrc, multiplex_supported());
  offer.implicit_request = local_.implicit_request;
  offer.granted = false;
  offer.granted_audio_ssrc = 0;
  return offer;
}

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.2.2 (the session's dialog confirmed: 'U: Pre-established session not in use') and clause
// 9.2.2.3.3 (ended: 'Start-stop'; TS 24.379 clauses 8.4.1.1 step 4 and 8.4.1.2 step 2 a).
bool Client::pre_session_state(std::string_view dialog, SipCallState state) {
  if (!pre_session_ || dialog != pre_session_->dialog) return false;
  if (state == SipCallState::confirmed && pre_session_->state == "establishing") {
    pre_session_->state = "established";
    pre_session_->control->started();
    event("pre_session_established", {{"dialog", pre_session_->dialog}, {"session_uri", pre_session_->uri}});
  } else if (state == SipCallState::disconnected) {
    pre_session_->control->stopped();
    event("pre_session_released", {{"dialog", pre_session_->dialog}});
    pre_session_.reset();
    // TS 24.380 clause 4.1.2.3: releasing the session releases the call over it (TS 37.579-2 test 6.2.11 step 8).
    if (call_over_pre_session()) call_state(dialog_, SipCallState::disconnected, 200);
  }
  pre_session_status();
  return true;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.3.1.1: "pre-session-modify [implicit|explicit] [update]": the user modifies the session outside
// a call: an SDP offer with the session's media, asking (or no longer asking) for implicit floor control (TS 24.379
// clause 6.4; TS 37.579-2 test 5.4 step 4a1), in a re-INVITE or, with "update", an UPDATE (RFC 3311). The client keeps
// the previous media until the 200 (OK) (NOTE).
void Client::pre_session_modify_command(const std::string &cmd) {
  if (!pre_session_ || pre_session_->state != "established")
    throw std::runtime_error("no established pre-established session to modify");
  auto offer = pre_session_->local;
  if (cmd.find(" implicit") != std::string::npos) offer.implicit_request = true;
  if (cmd.find(" explicit") != std::string::npos) offer.implicit_request = false;
  const bool update = cmd.find(" update") != std::string::npos;
  auto done = [this, offer, update](const SipResponse &response) {
    event("pre_session_modified", {{"method", update ? "UPDATE" : "INVITE"}, {"status", response.status_code}});
    if (pre_session_ && response.status_code / 100 == 2) pre_session_->local.implicit_request = offer.implicit_request;
    pre_session_status();
  };
  if (update)
    sip_.update(pre_session_->dialog, offer, done);
  else
    sip_.reinvite(pre_session_->dialog, offer, {}, done);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.4.1.1: "pre-session-release": BYE in the session's dialog (steps 1 to 3); its end releases the
// media plane resources (step 4, pre_session_state).
void Client::pre_session_release_command() {
  if (!pre_session_) throw std::runtime_error("no pre-established session to release");
  pre_session_->state = "releasing";
  sip_.bye(pre_session_->dialog);
  pre_session_status();
}

//------------------------------------------------------------------------------
// TS 24.379 clause 8.3.1.2: an UPDATE or re-INVITE from the participating function modifying the session outside a
// call: 488 without an acceptable offer (step 1; parse_sdp refuses an offer without the MCPTT speech codec), otherwise
// 200 (OK) with the answer (step 2 a, clause 6.2.2): the session's media, the offered floor priority taken (TS 24.380
// clause 14.3.3) and the ICE attributes; no parameter the offer lacks (TS 24.380 clause 14.3.1). Clause 8.4.1.2: its
// BYE, with no call over the session, is answered 200 (OK) (step 2 b); the dialog's end releases the media plane
// resources. Clause 11.1.6.2.2.4: its INFO with a <release-reason> (pre_session_info).
std::optional<SipResponse> Client::pre_session_request(const SipMessage &message) {
  auto response = pre_session_request_response(message);
  // TS 24.380 clause 14.3.1 p1: the answer's fmtp attribute "shall not include parameters that were not present in
  // the associated SDP offer"; clauses 14.3.4 to 14.3.6 ("mc_granted", "mc_implicit_request", "mc_ssrc") are the
  // MCPTT server's, never this client's answer (client_rules::answer_floor_parameters): the session's own offer
  // (pre_session_->local, whose implicit floor request the answer copies) is not the offer being answered. Clause
  // 14.3.8: "mc_floor_ssrc" only when the offer had one.
  if (response && response->local_media && message.remote_media) {
    auto &answer = *response->local_media;
    answer.implicit_request = answer.granted = false;
    answer.granted_audio_ssrc = answer.granted_video_ssrc = 0;
    if (!message.remote_media->floor_ssrc) answer.floor_ssrc = 0;
  }
  return response;
}

std::optional<SipResponse> Client::pre_session_request_response(const SipMessage &message) {
  if (!pre_session_ || message.dialog_id != pre_session_->dialog) return std::nullopt;
  SipResponse response;
  response.status_code = 200;
  if (message.method == "BYE") return response;
  if (message.method == "INFO") return pre_session_info(message);
  if (message.method != "INVITE" && message.method != "UPDATE") {
    response.status_code = 405;
    return response;
  }
  const auto info_part = std::find_if(message.parts.begin(), message.parts.end(),
                                      [](const BodyPart &part) { return part.content_type == mcptt_mime; });
  // TS 24.379 clause 6.2.8.1.16 (clause 10.1.2.2.2.1, last paragraphs): a re-INVITE in the session targeted by this
  // client's REFER for an emergency or imminent peril call: the priority state the MCPTT-Info gives, and 200 (OK)
  // with an SDP answer "based upon the parameters already negotiated for the pre-established session" (step 4).
  // TS 24.379 clause 6.3.2.1.8.7 (clause 11.1.1.3.1.2, 2xx step 3): during this client's first-to-answer call over
  // the session, a re-INVITE whose offer carries the answering invitee's MIKEY-SAKKE I_MESSAGE: the PCK, 200 (OK)
  // with the session's media; the Connect follows (TS 37.579-2 test 6.2.22 steps 7 to 10B).
  if (message.method == "INVITE" && call_over_pre_session() && message.remote_media && first_to_answer_ &&
      awaiting_answer_key_ && !message.remote_media->key_mgmt.empty()) {
    if (!answer_private_key(*message.remote_media)) {
      response.status_code = 488;
      response.headers = {{"Warning", mikey_failed}};
      return response;
    }
    response.local_media = pre_session_->local;
    response.local_media->key_mgmt.clear();
    // TS 24.380 clause 14.3.3: the client returns the offered "mc_priority".
    response.local_media->floor_priority = message.remote_media->floor_priority;
    event("first_to_answer_key_reinvite", {{"pck_id", status_.value("private_key_id", Json(nullptr))}});
    return response;
  }
  // A private call's priority change by the other party (TS 24.379 clause 11.1.1.2.1.3, "covers both on-demand
  // session and pre-established sessions") sets the MEPP state, a group call's the group's priority state (clause
  // 10.1.2.2.1.2; clause 6.3.3.1.6 at the participating function). The offered floor priority is the call's (TS
  // 24.380 clause 14.3.3).
  // TS 24.379 clause 17.2.2.2.1 (re-INVITE steps 1 to 5): a re-INVITE in the session targeted by this client's REFER
  // for an emergency or imminent peril ad hoc group call: 1) clause 6.2.8.1.26 (the MCPTT-Info's <adhoc-emergency-ind>
  // and <imminentperil-ind>), 2) its Resource-Priority checked (reported), 3) to 5) 200 (OK) with an SDP answer based
  // upon the parameters already negotiated for the session. Any other re-INVITE during an ad hoc call over the session
  // is answered so as well, its states unchanged.
  if (message.method == "INVITE" && call_over_pre_session() && message.remote_media && call_type_ == "adhoc") {
    // Clause 6.2.8.1.26 applies to the re-INVITE whatever it carries: the participating function's (clause
    // 6.3.2.1.8.10) has an SDP offer and the Resource-Priority only, so no <adhoc-emergency-ind> or <imminentperil-ind>
    // (absent: the request granted, 1) a), 2) a)).
    // Re-INVITE step 1) for an emergency or imminent peril request (clause 6.2.8.1.26; 2) b) with its NOTE: the
    // imminent peril request denied, the call goes on at the emergency level), step 2) its Resource-Priority.
    const auto info = adhoc_priority_ != "normal" && info_part != message.parts.end() ? parse_mcptt_info(info_part->body)
                                                                                      : McpttInfo{};
    const auto outcome =
        client_rules::adhoc_priority_reinvite(adhoc_states_, adhoc_priority_, info.adhoc_emergency, info.imminent_peril,
                                              get_header(message.headers, "Resource-Priority"));
    adhoc_states_ = outcome.states;
    adhoc_priority_ = outcome.priority;
    local_.floor_priority = message.remote_media->floor_priority;
    pre_session_->local.floor_priority = message.remote_media->floor_priority;
    response.local_media = pre_session_->local;
    event("pre_session_priority_reinvite",
          {{"resource_priority", outcome.resource_priority.value_or("")},
           {"adhoc", true},
           {"meagc", client_rules::meagc_name(adhoc_states_.meagc)},
           {"miagc", client_rules::miagc_name(adhoc_states_.miagc)}});
    return response;
  }
  if (message.method == "INVITE" && call_over_pre_session() && message.remote_media) {
    // TS 24.379 clause 11.1.1.2.2.1 (re-INVITE steps): the re-INVITE in the session targeted by this client's REFER
    // for an emergency private call ("MEPC 2: emergency-pc-requested", clause 6.2.8.3.2).
    const bool private_emergency_refer = call_type_ == "private" && mepc_ == 2;
    if (info_part != message.parts.end() || !pre_refer_priority_.empty() || private_emergency_refer) {
      const auto info = info_part != message.parts.end() ? parse_mcptt_info(info_part->body) : McpttInfo{};
      if (private_emergency_refer) {
        // 2) a) i) "MEPP 2: in-progress" if not already set; ii) "MEPC 3: emergency-pc-granted"; iii) from "MPEA 2:
        // emergency-alert-confirm-pending": A) <alert-ind> "true" or none: "MPEA 3: emergency-alert-initiated"; B)
        // "false": "MPEA 1: no-alert".
        mepp_ = 2;
        mepc_ = 3;
        if (mpea_ == 2) {
          mpea_ = info.alert != false ? 3 : 1;
          if (mpea_ == 3)
            private_alerts_.insert(user());
          else
            private_alerts_.erase(user());
        }
        event("private_priority_status", {{"mepp", mepp_name(mepp_)}, {"alerts", private_alerts_}});
      } else if (call_type_ == "private") {
        update_private_priority(info);
        // Clause 11.1.1.2.1.3 5A) (over the session too): a <transfer-announced-ind> "true" names this dialog.
        name_transfer_dialog(response, message, info, true);
      } else if (const auto requested = std::exchange(pre_refer_priority_, std::string{}); !requested.empty()) {
        // TS 24.379 clause 6.2.8.1.16: the re-INVITE for this client's REFER of an emergency or imminent peril call.
        McpttInfo granted = info;
        if (requested == "emergency") {
          // 1) a) no <emergency-ind> or "true", and no <imminentperil-ind>: i) "MEG 2: in-progress", ii) "MEGC 3:
          // emergency-call-granted".
          if (info.emergency != false && !info.imminent_peril) {
            granted.emergency = true;
            emergency_call_granted_ = true;
          }
          // 1) b) from "MEA 2": i) <alert-ind> "true" or none: "MEA 3"; ii) "false": "MEA 1".
          if (alert_pending_ == "call") {
            alert_pending_.clear();
            own_alert_initiated_ = info.alert != false;
            if (own_alert_initiated_)
              alerts_.insert(user());
            else
              alerts_.erase(user());
            granted.alert.reset(); // this client's own alert, set above
          }
        } else if (info.imminent_peril != false) {
          granted.imminent_peril = true; // 2) a) <imminentperil-ind> "true" or none: ii) "MIG 2: in-progress"
        } else if (info.emergency == true) {
          granted.emergency = true; // 2) b) <imminentperil-ind> "false", <emergency-ind> "true": "MEG 2: in-progress"
        }
        update_priority(granted, parse_emergency_location_parts(message.parts));
      } else {
        update_priority(info, parse_emergency_location_parts(message.parts));
        // TS 24.379 clauses 10.1.1.2.1.6 3) b) ii) B) and 10.1.2.2.1.2 3) b) ii) B) ("covers both on-demand session
        // and pre-established sessions"): <originated-by> this user's MCPTT ID: "MEA 1: no-alert".
        if (info.emergency == false && info.alert == false && !info.originated_by.empty() &&
            info.originated_by == user()) {
          own_alert_initiated_ = false;
          alert_pending_.clear();
        }
      }
    }
    local_.floor_priority = message.remote_media->floor_priority;
    pre_session_->local.floor_priority = message.remote_media->floor_priority;
    response.local_media = pre_session_->local;
    event("pre_session_priority_reinvite",
          {{"resource_priority", std::string(get_header(message.headers, "Resource-Priority"))}});
    return response;
  }
  // TS 24.379 clause 10.1.1.2.2.2: a re-INVITE with MCPTT-Info offers a call over the session (manual commencement).
  if (message.method == "INVITE" && info_part != message.parts.end()) return pre_session_call_offer(message);
  if (!message.remote_media || message.remote_media->control != pre_session_->local.control) {
    response.status_code = 488;
    event("pre_session_offer_refused", {{"method", message.method}});
    return response;
  }
  auto answer = pre_session_->local;
  answer.floor_priority = message.remote_media->floor_priority;
  pre_session_->local.floor_priority = answer.floor_priority;
  response.local_media = answer;
  event("pre_session_offer_answered",
        {{"method", message.method},
         {"floor_priority", answer.floor_priority ? Json(*answer.floor_priority) : Json(nullptr)}});
  return response;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.2.4: a SIP INFO request in the session's dialog with the g.3gpp.mcptt-info package
// (annex J.2) whose MCPTT-Info has a <release-reason>: the participating function releasing the ambient listening
// call over the session (clause 11.1.6.3.2.3). 1) the listened-to user gets no indication; 2) the listening user is
// told the call is being terminated (event ambient_call_terminating, with the reason); 3) 200 (OK); 4) clause
// 11.1.6.2.2.5 follows when the media plane releases the call keeping the session (TS 24.380 clause 9.2.2.4.5, the
// Disconnect: pre_session_message, then call_state clears the cached role and type), the reason kept for it. Any
// other INFO in the session's dialog is refused (405) as before.
SipResponse Client::pre_session_info(const SipMessage &message) {
  SipResponse response;
  const auto package = std::string(get_header(message.headers, "Info-Package"));
  const auto reason = package == "g.3gpp.mcptt-info" ? message_info(message).release_reason : std::string();
  const bool ambient_over_session = ambient_ && call_over_pre_session() && ambient_->dialog == dialog_;
  const auto outcome =
      client_rules::ambient_release_info(package, reason, ambient_over_session ? ambient_->role : std::string());
  if (!outcome) {
    // TS 24.379 clause 10.1.2.2.2.1 p8 (chat) and clause 10.1.1.2.2.1 (prearranged, the same paragraph): "On receiving
    // a SIP INFO request where the Request-URI contains an MCPTT session ID identifying an ongoing group session, the
    // MCPTT client shall follow the actions specified in clause 6.2.8.1.13": a group call over the session has no
    // dialog of its own (its "pre-call-..." identifier), so the dialog of clause 6.2.8.1.13 ("within the dialog of the
    // SIP request for a priority group call") is the session's, in which the participating function sends the call's
    // requests (its re-INVITEs, clause 6.3.2.1.8.5). An INFO there with the g.3gpp.mcptt-info package and one or more
    // of <alert-ind>, <imminentperil-ind> and <emergency-ind> is answered 200 (OK) (1)) and settles the states (2) to
    // 4), priority_notice).
    if (package == "g.3gpp.mcptt-info" && call_over_pre_session() && call_type_ != "private" &&
        call_type_ != "ambient") {
      const auto info = message_info(message);
      if (info.alert || info.emergency || info.imminent_peril) return priority_notice(message);
    }
    response.status_code = 405;
    return response;
  }
  response.status_code = outcome->status;
  if (outcome->keep_reason) ambient_->release_reason = reason;
  if (outcome->indicate)
    event("ambient_call_terminating", {{"type", ambient_->type}, {"peer", ambient_->peer}, {"release_reason", reason}});
  else // no user indication (item 1), or no ambient call over the session: recorded only
    event("ambient_release_info", {{"role", ambient_over_session ? ambient_->role : ""}, {"release_reason", reason}});
  return response;
}

//------------------------------------------------------------------------------
// RFC 8445 section 7.3 with RFC 7983 section 7: a STUN datagram of the session's sockets goes to its ICE agent.
bool Client::pre_session_stun(IceStream stream, unsigned component, const Datagram &datagram) {
  if (!pre_session_ || !pre_session_->ice || !is_stun_packet(datagram.bytes)) return false;
  std::array<char, INET_ADDRSTRLEN> host{};
  inet_ntop(AF_INET, &datagram.source.sin_addr, host.data(), host.size());
  pre_session_->ice->receive(stream, component, datagram.bytes, host.data(), ntohs(datagram.source.sin_port));
  return true;
}

//------------------------------------------------------------------------------
// The session's RTCP socket (STUN only outside a call; the speech and floor sockets are read by run_once) and the ICE
// agent's timers; the ICE outcome is reported once.
void Client::pre_session_poll() {
  if (!pre_session_) return;
  if (pre_session_->rtcp)
    for (int index = 0; index < 32; ++index) {
      auto datagram = pre_session_->rtcp->receive();
      if (!datagram) break;
      (void)pre_session_stun(IceStream::Audio, 2, *datagram);
    }
  if (!pre_session_ || !pre_session_->ice) return;
  const auto before = pre_session_->ice->state();
  pre_session_->ice->tick();
  if (pre_session_->ice->state() != before && pre_session_->ice->state() != IceState::Checking) {
    event("pre_session_ice", {{"state", pre_session_->ice->state() == IceState::Completed ? "completed" : "failed"},
                              {"needs_updated_offer", pre_session_->ice->needs_updated_offer()}});
    pre_session_status();
  }
}

//------------------------------------------------------------------------------
// The status file's "pre_session": the session's state, URI, ICE state and whether it asks for implicit floor control.
void Client::pre_session_status() {
  if (!pre_session_) {
    status_["pre_session"] = nullptr;
    return;
  }
  const auto ice = !pre_session_->ice                                      ? "none"
                   : pre_session_->ice->state() == IceState::Completed     ? "completed"
                   : pre_session_->ice->state() == IceState::Failed        ? "failed"
                   : pre_session_->ice->state() == IceState::Checking      ? "checking"
                                                                           : "gathered";
  status_["pre_session"] = {{"state", pre_session_->state},
                            {"uri", pre_session_->uri},
                            {"dialog", pre_session_->dialog},
                            {"ice", ice},
                            {"implicit", pre_session_->local.implicit_request}};
}

//------------------------------------------------------------------------------
// Helper: an established pre-established session, not in use (TS 24.380 clause 9.2.2.3), that calls go over
// (mcptt.calls_over_pre_established, by default true).
bool Client::pre_session_usable() const {
  return pre_session_ && pre_session_->state == "established" && pre_session_->remote &&
         pre_session_->control->state() == PreEstablishedClientState::NotInUse &&
         cfg_.at("mcptt").value("calls_over_pre_established", true);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.2.1 (prearranged) with clause 10.1.2.2.2.1 (chat) steps 1 to 12, clause 11.1.1.2.2.1
// (private, steps 1 to 8): the REFER outside a dialog to the session's identity: Refer-To a cid URL naming the resource
// list whose single entry is the target (the group, or the called user), with the entry's header fields (the two
// Accept-Contact of a group call; the Answer-Mode or Priv-Answer-Mode of a private call) and the hname "body" holding
// the MCPTT-Info (clause 6.6.2.1: its sensitive content encrypted under the CSK) and, with_sdp, the SDP offer (the
// session's media: an implicit floor request, clause 6.4; a private call without floor control or protected end to
// end, clause 11.1.1.2.2.1 step 8 c i); Refer-Sub "false", Supported "norefersub", Require "multiple-refer",
// Target-Dialog, P-Preferred-Service (refer.hpp); To the URI of the session's INVITE (TS 37.579-1 table 5.5.2.12-1).
// The call's media are the session's. Returns the call's local identifier ("pre-call-..."), in place of a dialog.
std::string Client::pre_session_refer_call(const std::vector<std::string> &targets, std::vector<BodyPart> parts,
                                           std::vector<SipHeader> entry_headers, const std::vector<SipHeader> &headers,
                                           bool with_sdp) {
  auto &session = *pre_session_;
  const auto ids = sip_.dialog_identifiers(session.dialog);
  if (!ids) throw std::runtime_error("the pre-established session's dialog is gone");
  // The call's remote media come with the Connect (pre_session_connected), as an on-demand call's with its 200 (OK):
  // until then no floor participant runs (its 'U: has no permission' would drop the implicit request's speech).
  pre_session_implicit_ = local_.implicit_request;
  local_.floor_ssrc = session.local.floor_ssrc;
  auto offer = local_;
  offer.ice = session.local.ice;
  // TS 24.380 clause 14.2.6 p1: a private or first-to-answer call without floor control "using a pre-established
  // session" offers "mc_no_floor_ctrl" and none of the floor control related fmtp attributes; with TS 24.379 clause
  // 11.1.2.2 p2 2) ("the SDP parameters of the pre-established session") the offer keeps the session's media-floor
  // control section. "mc_floor_ssrc" (the SSRC "used by the answerer in the media floor control messages", 14.2.7) is
  // a floor control related attribute: a call without floor control has no floor control messages, so it is left out
  // too (14.2.6 over 14.2.7's "if multiplexing is supported"). A session established without a control section has
  // none to keep: the offer has no control section, as the session.
  if (offer.control == MediaControl::none && session.local.control != MediaControl::none) {
    offer.control = session.local.control;
    offer.floor_port = session.local.floor_port;
    offer.floor_address = session.local.floor_address;
    offer.floor_ssrc = 0;
    offer.no_floor_control = true;
    offer.floor_priority.reset();
    offer.implicit_request = offer.granted = offer.queueing = false;
    offer.granted_audio_ssrc = 0;
    offer.control_removed = false;
  }
  if (offer.ice && offer.control == MediaControl::none) offer.ice->control.clear();
  offer.rtcp_port = session.local.rtcp_port;

  if (xml_protection())
    for (auto &part : parts)
      if (mcptt_xml_part(part.content_type)) part.body = xmlsec::encrypt(part.body, xml_key(), mcptt_xml_profile());
  // Clause 11.1.1.2.2.1 step 9: a first-to-answer call has one entry per targeted user, each with the same body.
  std::vector<ReferEntry> entries;
  for (const auto &target : targets) {
    ReferEntry entry{target, entry_headers, {}};
    if (with_sdp) entry.body.push_back({"application/sdp", make_sdp(offer, 1), random_id().substr(0, 16) + "@mcx"});
    for (auto part : parts) {
      if (part.content_id.empty()) part.content_id = random_id().substr(0, 16) + "@mcx";
      entry.body.push_back(std::move(part));
    }
    entries.push_back(std::move(entry));
  }
  const auto content_id = random_id().substr(0, 16) + "@mcx";
  auto refer_headers = pre_established_refer_headers(cid_refer_to(content_id), *ids);
  const auto &mcptt = cfg_.at("mcptt");
  refer_headers.push_back({"To", "<" + mcptt.value("pre_established_uri", service() + ";mcptt-pre-established") + ">"});
  for (const auto &header : headers)
    if (header.name == "Resource-Priority") refer_headers.push_back(header); // clause 10.1.2.2.2.1 steps 5 and 7
  const auto call = "pre-call-" + random_id();
  // TS 24.379 clause 11.1.1.2.2.1: the user a private call's REFER calls (a 480 "175 call is forwarded" waits for
  // the forwarding request of the call).
  const auto called = call_type_ == "private" && targets.size() == 1 ? targets.front() : std::string{};
  sip_.refer(session.uri, {pre_session_refer_list(entries, content_id, "mcx-entry")}, refer_headers,
             [this, call, called](const SipResponse &response) {
               if (dialog_ != call || !pre_session_) return;
               if (response.status_code / 100 == 2) {
                 // TS 24.379 clause 11.1.6.2.2.3 step 1 b: an ambient listening call's release indicator.
                 if (ambient_ && ambient_->dialog == call)
                   ambient_->release_allowed =
                       get_header(response.headers, "Feature-Caps").find("g.3gpp.mcptt.ambient-listening-call-release") !=
                       std::string_view::npos;
                 // TS 24.380 clause 9.2.2.3.5: 'U: Pre-established session in use'; the Connect follows.
                 pre_session_->control->call_refer_accepted();
                 event("pre_session_refer_accepted", {{"status", response.status_code}});
                 // TS 24.379 clause 11.1.8.2.3 step 2 b): a call announcing a transfer over the session.
                 if (!called.empty()) announced_target_answered(called, response);
               } else if (response.status_code >= 300) {
                 status_["last_call_failure"] = {{"status", response.status_code},
                                                 {"warning", std::string(get_header(response.headers, "Warning"))}};
                 failure("call setup over the pre-established session: " + std::to_string(response.status_code));
                 const auto warning = get_header(response.headers, "Warning");
                 const bool forwarded =
                     response.status_code == 480 &&
                     (client_rules::has_warning(warning, 175) || client_rules::has_warning(warning, 191));
                 // TS 24.379 clause 11.1.7.2.2 (11.1.8.2.2, 11.1.9.2.2, 10.1.5.2.2): the follow-up's own call failed;
                 // not a follow-up that arrived during this call and has not placed its call yet. Clause 11.1.9.2.2
                 // (11.1.8.2.2, 11.1.7.2.2 the same): a 480 "175 call is forwarded" or "191 call forwarding due to
                 // migration" to it is a success.
                 if (followup_ && followup_->placed) report_followup(forwarded);
                 clear_call_state();
                 // TS 24.379 clause 11.1.1.2.2.1 (480 "175 call is forwarded" 1), 2)): wait for the forwarding
                 // request.
                 if (response.status_code == 480 && client_rules::has_warning(warning, 175))
                   await_forwarding_request(called);
               }
               pre_session_status();
             });
  event("pre_session_refer_sent", {{"call", call}, {"targets", targets}});
  return call;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.4.2: the user rejoins the ongoing prearranged group call within the pre-established
// session: the REFER outside a dialog of clause 10.1.1.2.2.1 (clause 10.1.2.2.2.1) to the session's identity (step 1)
// whose Refer-To is 1) the MCPTT session identity to rejoin with 2) the Content-Type and the hname "body" holding the
// MCPTT-Info, <session-type> "prearranged", in its headers portion (adhoc_refer::prearranged_rejoin_headers; clause
// 6.6.2.1: the XML in the URI encrypted under the CSK, as the entries of the group call REFERs have it); steps 5 and 7
// the Resource-Priority of `headers` (an emergency or imminent peril group state "MEG 2"/"MIG 2", clauses 6.2.8.1.2,
// 6.2.8.1.12); To the URI of the session's INVITE (TS 37.579-1 table 5.5.2.12-1). No SDP offer (step 3 c) i)): a
// rejoin is no implicit floor request (TS 24.380 clause 6.2.1 item 2) and the session's parameters stay. On the 2xx:
// the media plane (TS 24.380 clause 9.2.2.3.5, 'U: Pre-established session in use', the Connect follows); on a 4xx to
// 6xx: the user is told (last_call_failure).
std::string Client::pre_session_rejoin(const McpttInfo &info, const std::vector<SipHeader> &headers) {
  auto &session = *pre_session_;
  const auto ids = sip_.dialog_identifiers(session.dialog);
  if (!ids) throw std::runtime_error("the pre-established session's dialog is gone");
  pre_session_implicit_ = false;
  local_.floor_ssrc = session.local.floor_ssrc;
  const auto body = mcptt_info_xml(info);
  const auto in_uri = xml_protection() ? xmlsec::encrypt(body, xml_key(), mcptt_xml_profile()) : body;
  auto refer_headers = adhoc_refer::prearranged_rejoin_headers(session_uri_, in_uri, *ids);
  refer_headers.push_back(
      {"To", "<" + cfg_.at("mcptt").value("pre_established_uri", service() + ";mcptt-pre-established") + ">"});
  for (const auto &header : headers)
    if (header.name == "Resource-Priority") refer_headers.push_back(header); // clause 10.1.2.2.2.1 steps 5 and 7
  const auto call = "pre-call-" + random_id();
  sip_.refer(session.uri, {}, refer_headers, [this, call](const SipResponse &response) {
    if (dialog_ != call || !pre_session_) return;
    if (response.status_code / 100 == 2) {
      pre_session_->control->call_refer_accepted(); // 2xx step 1 (TS 24.380 clause 9.2.2.3.5)
      event("pre_session_refer_accepted", {{"status", response.status_code}, {"rejoin", true}});
    } else if (response.status_code >= 300) {
      status_["last_call_failure"] = {{"status", response.status_code},
                                      {"warning", std::string(get_header(response.headers, "Warning"))}};
      failure("call rejoin over the pre-established session: " + std::to_string(response.status_code));
      clear_call_state();
    }
    pre_session_status();
  });
  event("pre_session_refer_sent", {{"call", call}, {"session_identity", session_uri_}, {"rejoin", true}});
  return call;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.4.2 (clause 10.1.1.2.3.2, clause 17.2.4.2.1): the user leaves the call keeping the session:
// REFER outside a dialog to the session's identity with Refer-To the MCPTT session identity and method "BYE",
// Refer-Sub "false", Supported "norefersub", Target-Dialog (steps 2 to 10). release_for_all: TS 24.379 clause
// 17.2.3.2.1, the release of the ad hoc group session for all, the same REFER (clause 6.2.5.2 steps 2 to 9) with the
// Reason header field "SIP;cause=200;text="User requested release"" (adhoc_refer::release_refer_headers). On its 2xx:
// 'U: Pre-established session not in use' and the call ends (TS 24.380 clause 9.2.2.4.6).
//
// release_reason (TS 24.379 clause 11.1.1.2.2.1 p10 1)a)iv)D): the release of clause 11.1.3.1.2.1 -> clause 6.2.5.2,
// with "I) [...] in the SIP BYE request an application/vnd.3gpp.mcptt-info+xml MIME body containing a <release-reason>
// element"): the BYE is the one the REFER asks for, so the MCPTT-Info goes as the body of that BYE: the Content-Type and
// the hname "body" in the headers portion of the Refer-To URI (RFC 3261 section 19.1.1, RFC 3515 section 2.1; clause
// 6.6.2.1: the XML in the URI encrypted under the CSK, as a rejoin's is) - and as a body of the REFER as well. The
// call's MCPTT session identity is known from its Connect (TS 24.380 clause 9.2.2.3.5); a call released before it (the
// re-INVITE of a first-to-answer call comes first) is named by the pre-established session's identity.
void Client::pre_session_leave(bool release_for_all, const std::string &release_reason) {
  if (!pre_session_) return clear_call_state();
  const auto ids = sip_.dialog_identifiers(pre_session_->dialog);
  const bool connected = status_.value("call_state", "") == "active" && !session_uri_.empty();
  const auto identity = release_reason.empty() || connected ? session_uri_ : pre_session_->uri;
  if (!ids || identity.empty()) return clear_call_state();
  std::vector<BodyPart> parts;
  std::string refer_to = bye_refer_to(identity);
  if (!release_reason.empty()) {
    McpttInfo info;
    info.release_reason = release_reason;
    const auto body = mcptt_info_xml(info);
    const auto in_uri = xml_protection() ? xmlsec::encrypt(body, xml_key(), mcptt_xml_profile()) : body;
    refer_to = adhoc_refer::bye_refer_to_with_body(identity, in_uri);
    parts = {{mcptt_mime, in_uri}};
  }
  auto headers = release_for_all ? adhoc_refer::release_refer_headers(identity, *ids)
                                 : pre_established_refer_headers(refer_to, *ids);
  headers.push_back({"To", "<" + cfg_.at("mcptt").value("pre_established_uri", service() + ";mcptt-pre-established") +
                               ">"});
  const auto call = dialog_;
  sip_.refer(pre_session_->uri, parts, headers, [this, call, release_for_all](const SipResponse &response) {
    if (response.status_code < 200) return;
    if (pre_session_) pre_session_->control->leave_refer_accepted();
    event("pre_session_call_left", {{"status", response.status_code}, {"release_for_all", release_for_all}});
    if (dialog_ == call) call_state(call, SipCallState::disconnected, response.status_code);
    pre_session_status();
  });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.8.2.1 (on the response, step 2 a)) with clauses 11.1.3.1.2.1 and 6.2.5.2: the held call of an
// announced transfer, which went over the session (held in the session's dialog, clause 11.1.8.2.3 step 1), is left
// by the REFER "BYE" naming its MCPTT session identity, as pre_session_leave does for the current call. On its 2xx:
// 'U: Pre-established session not in use' (TS 24.380 clause 9.2.2.4.6).
void Client::pre_session_leave_held(const CallSnapshot &held) {
  if (!pre_session_ || held.session_uri.empty()) return;
  const auto ids = sip_.dialog_identifiers(pre_session_->dialog);
  if (!ids) return;
  auto headers = pre_established_refer_headers(bye_refer_to(held.session_uri), *ids);
  headers.push_back(
      {"To", "<" + cfg_.at("mcptt").value("pre_established_uri", service() + ";mcptt-pre-established") + ">"});
  sip_.refer(pre_session_->uri, {}, headers, [this, call = held.dialog](const SipResponse &response) {
    if (response.status_code < 200) return;
    if (pre_session_) pre_session_->control->leave_refer_accepted();
    event("pre_session_call_left", {{"status", response.status_code}, {"release_for_all", false}, {"held", call}});
    pre_session_status();
  });
}

//------------------------------------------------------------------------------
// TS 24.380 clauses 8.3 and 13.3.3: an Acknowledge on the session's control channel, protected as this client's
// floor control is.
void Client::pre_session_send(const PreEstablishedMessage &message) {
  if (!pre_session_ || !pre_session_->remote) return;
  auto bytes = encode_pre_established(message);
  if (protected_floor()) bytes = protection_.protect_floor(bytes);
  const auto &remote = *pre_session_->remote;
  floor_.send(bytes, server_target(remote.floor_address, remote.floor_port), remote.floor_port);
  event("pre_session_acknowledge_sent",
        {{"reason_code", static_cast<unsigned>(message.reason_code.value_or(PreEstablishedReasonCode::Accepted))}});
}

//------------------------------------------------------------------------------
// TS 24.380 clause 4.1.2.1: a datagram from the participating function's control port of the session: opened once
// (TS 24.380 clause 13.3.3), a pre-established session call control message goes to the state machine of clause
// 9.2.2; floor control of the call over the session to the floor participant (clause 6.2.4). False when the
// datagram is not the session's.
bool Client::pre_session_floor(const Datagram &datagram) {
  if (!pre_session_ || !pre_session_->remote) return false;
  const auto &remote = *pre_session_->remote;
  if (!sent_by_server(datagram.source, remote.floor_address, remote.floor_port)) return false;
  // An on-demand call's floor control is not the session's, though the server may send both from one control port:
  // the SSRC this client assigned (TS 24.380 clause 14.2.7) tells them apart. The session's own messages still
  // reach its state machine during the call: a Connect is acknowledged, 'Busy' (TS 24.380 clause 9.2.2.3.2 1.a, 2.).
  const auto ssrc = wire_ssrc(datagram.bytes, true);
  if (!dialog_.empty() && !call_over_pre_session() &&
      (ssrc != pre_session_->local.floor_ssrc || ssrc == local_.floor_ssrc))
    return false;
  if (ssrc != pre_session_->local.floor_ssrc) return true;
  const auto bytes = protected_floor() ? protection_.unprotect_floor(datagram.bytes) : datagram.bytes;
  if (is_pre_established_message(bytes)) {
    if (const auto message = decode_pre_established(bytes)) pre_session_message(*message);
    return true;
  }
  if (!call_over_pre_session() || !remote_) return true; // floor control outside a call: nothing to do
  auto packet = decode_floor(bytes);
  if (packet.ssrc == local_.floor_ssrc) floor_message(packet, false);
  return true;
}

//------------------------------------------------------------------------------
// TS 24.380 clauses 9.2.2.3.2, 9.2.2.4.2, 9.2.2.3.4 and 9.2.2.4.5: a Connect or Disconnect, acknowledged as the state
// machine says. A Connect to this client's own REFER confirms its call (TS 24.380 clause 4.1.2.2); a Connect without
// a call of this client offers one (automatic commencement: accepted, unless another call is ongoing: 'Busy'); a
// Disconnect in use ends the call over the session (clause 4.1.2.3).
void Client::pre_session_message(const PreEstablishedMessage &message) {
  auto &control = *pre_session_->control;
  event("pre_session_control_received",
        {{"type", message.type == PreEstablishedMessageType::Connect ? "Connect" : "Disconnect"},
         {"ack_required", message.ack_required},
         {"session_identity", message.session_identity}});
  if (message.type == PreEstablishedMessageType::Connect) {
    // This client's own call: shown as "calling", or set up without indication (own_setup_hidden_: a locally
    // initiated ambient listening call, a silent remotely initiated private call).
    const bool own_call = call_over_pre_session() && (status_.value("call_state", "") == "calling" || own_setup_hidden_ ||
                                                      std::exchange(pre_session_answering_, false));
    auto answer = own_call || dialog_.empty() ? PreEstablishedReasonCode::Accepted : PreEstablishedReasonCode::Busy;
    // TS 24.380 clause 9.2.2.3.2 with TS 24.379 clause 11.1.1.2.1.2 step 4: a private call offered by Connect with
    // end-to-end security brings the caller's PCK in the PCK I_MESSAGE field (TS 24.380 clause 8.3.3.10); one that
    // fails authentication is refused, 'MIKEY-SAKKE authentication failed' (TS 24.380 table 8.3.3.6-1).
    std::optional<keying::KeyMessage> key;
    if (!own_call && answer == PreEstablishedReasonCode::Accepted &&
        message.session_type == PreEstablishedSessionType::Private && protected_media()) {
      try {
        if (message.pck_i_message.empty()) throw std::runtime_error("private call Connect without a PCK I_MESSAGE");
        key = accept_private_key(key_mgmt_of(message.pck_i_message), message.inviting_user);
      } catch (const std::exception &error) {
        event("private_call_key_rejected", {{"calling_user", message.inviting_user}, {"reason", error.what()}});
        answer = PreEstablishedReasonCode::MikeyAuthenticationFailed;
      }
    }
    const auto outcome = control.receive_connect(message, answer);
    if (outcome.acknowledge) pre_session_send(*outcome.acknowledge);
    if (own_call || outcome.call_started) {
      pre_session_connected(message);
      if (key) bind_private_key(key, false);
    }
  } else if (message.type == PreEstablishedMessageType::Disconnect) {
    const auto outcome = control.receive_disconnect(message);
    if (outcome.acknowledge) pre_session_send(*outcome.acknowledge);
    // TS 24.380 clause 9.2.2.3.4: a Disconnect in place of the Connect: the call over the session failed.
    // Only the follow-up whose call this is: a forwarding request for this very call (TS 24.379 clause 11.1.9.2.2,
    // sent by the participating function as the call is forwarded, clause 11.1.1.3.2) comes before its Disconnect and
    // has not placed its own call yet.
    if (call_over_pre_session() && (status_.value("call_state", "") == "calling" || own_setup_hidden_) && followup_ &&
        followup_->placed)
      report_followup(false);
    // A copy: call_state takes a view, and ending the call clears dialog_. Without a current call over the session,
    // the held call of a transfer that went over it (TS 24.379 clauses 11.1.8.2.2 and 11.1.8.2.3) is the one ended.
    if (call_over_pre_session())
      call_state(std::string(dialog_), SipCallState::disconnected, 200);
    else if (held_ && held_->dialog.starts_with("pre-call-"))
      call_state(std::string(held_->dialog), SipCallState::disconnected, 200);
  }
  pre_session_status();
}

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.3.2 steps 1 b to d (and clause 4.1.2.2 for the originator): the call over the session is
// established: its session identity (the MCPTT Session Identity field), type and group, the session's media, and
// the floor participant created; the client then reports the call as for a confirmed dialog (the implicit floor
// request's outcome, the conference subscription).
void Client::pre_session_connected(const PreEstablishedMessage &connect) {
  if (call_over_pre_session()) {
    // The call this client set up over the session (TS 24.380 clause 9.2.2.3.5), or answered in it (clause
    // 9.2.2.3.6): its media are the session's, an implicit floor request of its REFER answered by the Connect.
    remote_ = pre_session_->remote;
    remote_->implicit_request = std::exchange(pre_session_implicit_, false);
    remote_->granted = false;
    if (local_.control == MediaControl::none) remote_->control = MediaControl::none;
    call_answered_ = !remote_->implicit_request;
    // TS 24.380 clause 9.3.2.4.10 step 1 g: a first-to-answer call's Connect names the user who answered.
    if (first_to_answer_ && !connect.invited_user.empty()) {
      private_peer_ = connect.invited_user;
      event("first_to_answer_answered", {{"called_party", private_peer_}, {"pre_established", true}});
    }
    // TS 24.379 clause 17.2.2.2.1 (2xx step 3): the ad hoc group identity, when the REFER's 2xx did not give it, as
    // the Connect's MCPTT Group Identity (TS 24.380 clause 8.3.3.4).
    if (call_type_ == "adhoc" && call_group_.empty()) call_group_ = connect.group_identity;
  } else {
    // A call offered to this client over the session (TS 24.379 clause 10.1.1.2.2.2 by Connect, automatic
    // commencement): it takes the session's media.
    dialog_ = "pre-call-" + random_id();
    remote_ = pre_session_->remote;
    remote_->implicit_request = remote_->granted = false;
    local_.floor_ssrc = pre_session_->local.floor_ssrc;
    floor_sequence_.reset();
    floor_timers_ = participant_timers();
    call_answered_ = true;
    call_type_ = connect.session_type == PreEstablishedSessionType::Chat    ? "chat"
                 : connect.session_type == PreEstablishedSessionType::Private ? "private"
                                                                              : "prearranged";
    call_group_ = connect.group_identity;
    if (call_type_ == "private") {
      private_peer_ = connect.inviting_user;
      first_to_answer_ = false;
      status_["calling_user"] = connect.inviting_user;
    }
    // TS 24.380 clause 8.3.3.2: Control Channel 0, the call has no floor control (a private call without floor
    // control, TS 24.379 clause 11.1.3.1.2.2): the speech stream only.
    const bool no_control = connect.media_streams && connect.media_streams->control_channel == 0;
    local_.control = no_control ? MediaControl::none : MediaControl::floor;
    if (no_control) {
      remote_->control = MediaControl::none;
      local_.audio_ssrc = pre_session_->local.audio_ssrc;
    }
    status_["call_type"] = call_type_;
    status_["call_group"] = call_group_;
    status_["inviting_user"] = connect.inviting_user;
  }
  session_uri_ = connect.session_identity;
  status_["session_uri"] = session_uri_;
  // TS 24.379 clause 11.1.7.2.2 ("upon completion of the procedures of clause 11.1.1.2.2.1"): the outcome of a
  // remotely initiated, transferred or forwarded private call set up over the session (report_followup).
  if (followup_ && call_type_ == "private" && followup_->target == private_peer_) report_followup(true);
  // TS 24.379 clause 10.1.5.2.2 p2 ("Upon completion of the procedures of [...] clause 10.1.1.2.2.1"): the outcome of
  // the group call placed over the session for a remotely initiated group call request (the on-demand call's is
  // reported on its final response, invite_group_call). A failure (the REFER refused, a Disconnect in place of the
  // Connect) is reported where it comes (pre_session_refer_call, pre_session_message).
  if (followup_ && followup_->placed && followup_->kind == "remote-group" &&
      (call_type_ == "prearranged" || call_type_ == "chat"))
    report_followup(true);
  event("pre_session_call_connected",
        {{"session_identity", connect.session_identity}, {"group", connect.group_identity}});
  call_state(dialog_, SipCallState::confirmed, 200);
  // TS 24.379 clause 17.2.2.2.1 (2xx step 2): the security related information comes with the REFER's 2xx, which the
  // participating function sends after the Connect (clause 17.3.2.2.1, 2xx steps 1 to 3): the check waits for it.
  if (call_type_ != "adhoc") return;
  if (adhoc_setup_ && !client_rules::adhoc_setup_connected(*adhoc_setup_)) return;
  adhoc_pre_session_security();
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1 (2xx step 2) with clause 17.2.2.1.1 step 10 c) iii): this client's protected ad hoc call
// over the session, once both its Connect and its REFER's 2xx (or, for a call offered by re-INVITE, clause 17.2.2.2.2,
// the offer) are in, is keyed with the GMK of the preconfigured group the controlling function named; without it (or
// its GMK) the call cannot be keyed and is left (clause 17.2.4.2.1), as the on-demand call ends.
void Client::adhoc_pre_session_security() {
  adhoc_setup_.reset();
  if (!protected_media() || !adhoc_security_group_.empty()) return;
  call_failure("no preconfigured group for the end-to-end security of the ad hoc call",
               {{"group", call_group_}, {"command", "adhoc"}, {"pre_established", true}});
  schedule([this, call = dialog_] {
    if (dialog_ == call) pre_session_leave();
  });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.2.2 with clause 10.1.1.2.1.2 ("the reader is assumed to replace occurrences of SIP INVITE
// request with SIP re-INVITE request"): a call offered in the session's dialog: the user is told and answers ("answer"
// or "reject", TS 24.379 clause 6.2.3.2: manual commencement, implied by a re-INVITE, NOTE 1 of TS 24.379 clause
// 6.3.2.2.6.3); the answer is the session's media. Busy with another call: 486 (clause 10.1.1.2.1.2). The Connect that
// follows the 200 (OK) gives the call its session identity (TS 24.380 clause 9.2.2.4.2, NOTE 4 of clause 6.3.2.2.6.3).
SipResponse Client::pre_session_call_offer(const SipMessage &message) {
  SipResponse response;
  if (!dialog_.empty() || !message.remote_media) {
    response.status_code = dialog_.empty() ? 488 : 486;
    return response;
  }
  const auto info = message_info(message, mcptt_service);
  const bool private_call = info.session_type == "private";
  // TS 24.379 clause 17.2.2.2.2: a re-INVITE offering an ad hoc group call: clause 17.2.2.1.2 read for the re-INVITE
  // (as incoming_adhoc): an offer naming no ad hoc group (<mcptt-calling-group-id>, step 8)), naming the user itself
  // as the caller, or with both the emergency and the imminent peril indications is refused (step 1) c)), and step 7:
  // with protected media, the security related information of the <preconfigured-group-id> (its GMK), else refused;
  // each with a reject code and a clause 4.4.2 warning text (step 2)). The inviting user's MCPTT ID
  // (<mcptt-calling-user-id>) is only displayed ("may", step 5b)): an offer without it is not refused for it. The
  // Connect that follows the 200 (OK) confirms the call (pre_session_connected); the conference event package
  // subscription after it is mcptt.conference_auto_subscribe's, as for every call ("may", clause 10.1.3.1).
  const bool adhoc = info.session_type == "adhoc";
  if (adhoc) {
    if (info.calling_group.empty() || (!info.calling_user.empty() && info.calling_user == user()) ||
        (info.adhoc_emergency == true && info.imminent_peril == true)) {
      response.status_code = 488;
      response.headers = {{"Warning", adhoc_invalid_warning}};
      event("adhoc_call_refused", {{"pre_established", true}, {"reason", "mcptt-info"}});
      return response;
    }
    call_group_ = info.calling_group;
    if (protected_media() && !use_adhoc_security(info.preconfigured_group_id)) {
      call_group_.clear();
      restore_group_key();
      response.status_code = 488;
      response.headers = {{"Warning", adhoc_security_warning}};
      event("adhoc_call_refused", {{"pre_established", true}, {"reason", "security"}});
      return response;
    }
  }
  // TS 24.379 clause 11.1.1.2.2.2 with clause 11.1.1.2.1.2 step 4: a private call's offer carries the caller's PCK.
  std::optional<keying::KeyMessage> key;
  if (private_call && protected_media()) {
    try {
      if (message.remote_media->key_mgmt.empty()) throw std::runtime_error("private call offer without a PCK");
      key = accept_private_key(message.remote_media->key_mgmt, info.calling_user);
    } catch (const std::exception &error) {
      event("private_call_key_rejected", {{"calling_user", info.calling_user}, {"reason", error.what()}});
      response.status_code = 488;
      response.headers = {{"Warning", mikey_failed}};
      return response;
    }
  }
  dialog_ = "pre-call-" + random_id();
  local_.floor_ssrc = pre_session_->local.floor_ssrc;
  floor_sequence_.reset();
  floor_timers_ = participant_timers();
  call_type_ = private_call ? "private"
               : adhoc ? "adhoc"
               : info.session_type == "chat" ? "chat" : info.broadcast == true ? "broadcast" : "prearranged";
  call_group_ = adhoc ? info.calling_group
                : private_call || info.calling_group == group() ? std::string{} : info.calling_group;
  if (adhoc) {
    adhoc_priority_ = info.adhoc_emergency == true ? "emergency" : info.imminent_peril == true ? "imminent" : "normal";
    adhoc_broadcast_ = info.broadcast == true;
    status_["adhoc_broadcast"] = adhoc_broadcast_;
  }
  auto answer = pre_session_->local;
  answer.floor_priority = message.remote_media->floor_priority;
  // TS 24.379 clause 11.1.3.1.2.2: an offer without a media-floor control section, a call without floor control.
  local_.control = message.remote_media->control;
  if (message.remote_media->control == MediaControl::none) {
    answer.control = MediaControl::none;
    answer.control_removed = message.remote_media->control_removed; // RFC 3264 section 6: one m-line per offered
    if (answer.ice) answer.ice->control.clear();
    local_.audio_ssrc = answer.audio_ssrc;
  } else if (message.remote_media->no_floor_control) {
    // TS 24.380 clauses 14.2.6 and 14.3.7: an offer with "mc_no_floor_ctrl" is a call without floor control; the
    // control channel stays (the Connect and Disconnect of the session, clause 9.2) and the answer says
    // "mc_no_floor_ctrl" with none of the floor control attributes. No floor participant runs (clause 9.2.2.3.2).
    local_.no_floor_control = answer.no_floor_control = true;
    answer.floor_priority.reset();
    answer.implicit_request = answer.granted = answer.queueing = false;
    answer.granted_audio_ssrc = 0;
    answer.floor_ssrc = 0;
    local_.audio_ssrc = answer.audio_ssrc;
  }
  if (private_call) {
    private_peer_ = info.calling_user;
    first_to_answer_ = false;
    bind_private_key(key, false);
  }
  SipResponse accepted;
  accepted.status_code = 200;
  accepted.local_media = answer;
  pending_answer_ = accepted;
  pre_session_reinvite_ = message.transaction_id;
  status_["call_state"] = "ringing";
  status_["calling_user"] = info.calling_user;
  status_["call_type"] = call_type_;
  if (private_call) {
    // TS 24.379 clause 11.1.1.2.1.2 step 7 (TS 37.579-2 table 6.2.11.3.2-1 step 1): the user is alerted, 180
    // (Ringing), then the user's answer.
    event("private_call_incoming",
          {{"calling_user", info.calling_user}, {"commencement", "manual"}, {"pre_established", true}});
    response.deferred = true;
    schedule([this, transaction = message.transaction_id] {
      if (pre_session_reinvite_ != transaction) return;
      SipResponse ringing;
      ringing.status_code = 180;
      ringing.reason = "Ringing";
      sip_.respond(transaction, ringing);
    });
    return response;
  }
  // TS 24.379 clause 17.2.2.2.2 with clause 17.2.2.1.2 9) a): a re-INVITE with an Answer-Mode "Auto" while the
  // client answers calls automatically: the automatic commencement procedures (clause 6.2.3.1.2), the 200 (OK) at
  // once. Without it (clause 6.3.2.2.6.3 NOTE 1: a re-INVITE "cannot include an Answer-Mode header field [...] so
  // Manual Answer is implied") or "Manual", the user's answer (step 10)).
  const bool automatic = adhoc && answer_mode_value(get_header(message.headers, "Answer-Mode")) == "Auto" &&
                         cfg_.at("mcptt").value("answer_mode", "auto") != "manual";
  if (adhoc)
    event("adhoc_call_incoming", {{"group_id", info.calling_group},
                                  {"calling_user", info.calling_user},
                                  {"pre_established", true},
                                  {"commencement", automatic ? "automatic" : "manual"}});
  event("group_call_incoming", {{"group", info.calling_group},
                                {"calling_user", info.calling_user},
                                {"commencement", automatic ? "automatic" : "manual"},
                                {"pre_established", true}});
  if (automatic) {
    // As the user's answer (answer_command): TS 24.380 clause 9.2.2.3.6, the 200 (OK) to the re-INVITE puts the
    // session in use; the Connect follows.
    pending_answer_.reset();
    pre_session_reinvite_.reset();
    pre_session_->control->call_reinvite_answered();
    pre_session_answering_ = true;
    status_["call_state"] = "answering";
    return accepted;
  }
  response.deferred = true; // TS 37.579-1 table 5.3.5.3-1 step 3a1: 100 (Trying), then the user's answer
  return response;
}

} // namespace mcx
