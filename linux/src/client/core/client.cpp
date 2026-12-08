//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The MC client: construction, start-up (profiles, group document, keys, SIP registration), the run loop, the
// periodic tick (timers, speech transmission, status) and the MCVideo user profile.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19), TS 24.281 V19.6.0 (Rel-19),
// TS 24.282 V19.7.0 (Rel-19), TS 24.481 V19.3.0 (Rel-19), TS 24.482 V19.1.0 (Rel-19), TS 24.484 V19.6.0 (Rel-19),
// TS 33.180 V19.4.0 (Rel-19).

#include "client.hpp"
#include <cstdlib>
#include <fstream>
#include <set>

#include <charconv>

#include <unistd.h>

namespace mcx {

//------------------------------------------------------------------------------
// Helper: stop the message store poll thread; it ends with its next poll and the process does not wait for it.
Client::~Client() {
  if (live_video_fd_ >= 0) ::close(live_video_fd_);
  if (store_channel_.running) *store_channel_.running = false;
  if (store_channel_.poller.joinable()) store_channel_.poller.detach();
}

//------------------------------------------------------------------------------
// Helper: the periodic work of the run loop: location, MCData and MCVideo ticks, key refresh, key and authorisation
// expiry, the floor participant's timers (TS 24.380 clause 11.1.1), speech transmission in 20 ms AMR-WB frames and
// the status file.
void Client::tick() {
  auto now = monotonic_ms();
  location_tick(now);
  mcdata_location_tick(now);
  mcvideo_location_tick(now);
  seal_tick(now);
  store_tick();
  if (mcdata_enabled()) mcdata_tick();
  if (mcvideo_enabled()) mcvideo_tick(now);
  // RFC 6665 section 4.1.2.2: the GKTP subscriptions are refreshed in their dialogs before they expire.
  if (keys_ && key_refresh_at_ && std::time(nullptr) >= key_refresh_at_) refresh_key_subscription(false);
  if (call_key_wait_) call_key_wait_done({}, false); // past its deadline only
  if (keys_)
    for (const auto &[dialog, at] : std::map(extra_key_refresh_at_))
      if (at && std::time(nullptr) >= at) refresh_extra_key_subscription(dialog);
  if (mcvideo_keys_ && mcvideo_key_refresh_at_ && std::time(nullptr) >= mcvideo_key_refresh_at_)
    refresh_key_subscription(true);
  if (mcvideo_keys_)
    for (const auto &[dialog, at] : std::map(mcvideo_extra_key_refresh_at_))
      if (at && std::time(nullptr) >= at) mcvideo_refresh_extra_key_subscription(dialog);
  configuration_subscription_tick();
  csk_renewal_tick();
  status_["protected_media"] = protected_media();
  status_["protected_floor"] = protected_floor();
  status_["protected_ready"] =
      (!protected_media() || media_key_ready()) && (!protected_floor() || protection_.floor_ready());
  if (remote_ && !status_["protected_ready"].get<bool>()) {
    stop_protected_call("protected call key expired or unavailable");
    return;
  }
  // RFC 6665 section 4.1.2.1: the affiliation status subscriptions are refreshed before the granted duration ends.
  if (subscription_refresh_at_ && std::time(nullptr) >= subscription_refresh_at_)
    refresh_affiliation_subscription(false);
  if (mcvideo_subscription_refresh_at_ && std::time(nullptr) >= mcvideo_subscription_refresh_at_)
    refresh_affiliation_subscription(true);
  if (subscription_expires_ && std::time(nullptr) >= subscription_expires_) {
    subscription_expires_ = 0;
    affiliated_ = false;
    release();
    if (!dialog_.empty()) sip_.bye(dialog_);
    schedule([this] { authorize(); });
  }
  if (authorized_ && std::time(nullptr) >= expires_) {
    authorized_ = affiliated_ = false;
    release();
    if (!dialog_.empty()) sip_.bye(dialog_);
    failure("service authorization expired");
  }
  // TS 33.180 annex B.12: the expired access token is no longer considered valid, and no request carries it again
  // (access_token()); the SIP bodies built from now on have none. The refresh token stays for a renewal.
  if (!token_.empty() && std::time(nullptr) > expires_) {
    token_.clear();
    event("access_token_expired", {{"expires_at", expires_}});
  }
  if (remote_ && !no_floor()) floor_participant_tick(now);
  speech_capture_tick(now);
  if (!held_rtp_.empty()) release_held_rtp(now);
  nat_keepalive_tick(now);
  if (talking_ && remote_ && now >= next_audio_) {
    if (live_talk_)
      live_speech_tick(now);
    else
      speech_tick(now);
  }
  if (now - last_save_ >= 200) save_status(now);
}

//------------------------------------------------------------------------------
// TS 24.380 clause 11.1.1 and clause 6.2.4: the floor participant's timers, their retransmissions and failures, the
// end of received media, and the end of this user's transmission once the floor is lost.
void Client::floor_participant_tick(std::uint64_t now) {
  const bool receiving = floor_timers_.remote_media_active();
  const bool awaiting_confirmation = floor_timers_.awaiting_user_confirmation();
  for (const auto &packet : floor_timers_.tick(now)) transmit_floor(packet);
  // TS 24.380 clause 6.2.4.9.13: T132 expired: the Floor Release is sent and "may indicate to the user that the floor
  // is no more available".
  if (awaiting_confirmation && !floor_timers_.awaiting_user_confirmation()) {
    status_["floor_unavailable"] = status_.value("floor_unavailable", 0u) + 1;
    floor_event("floor_unavailable");
  }
  for (const auto type : floor_timers_.take_failed()) {
    if (type == FloorType::QueuedFloorRequests) {
      // TS 24.380 clause 6.2.4.7.5: "shall provide a Queued Floor Requests timeout to the MCPTT client".
      auto &queued = status_["queued_requests"];
      if (!queued.is_object()) queued = Json::object();
      queued["state"] = "timeout";
      queued["timeouts"] = queued.value("timeouts", 0u) + 1;
      floor_event("queued_requests_timeout");
      continue;
    }
    if (type == FloorType::Request) {
      // TS 24.380 clause 6.2.4.4.6 step 1: "shall provide a floor request timeout notification to the user".
      status_["floor_request_timeouts"] = status_.value("floor_request_timeouts", 0u) + 1;
      floor_event("floor_request_timeout");
    }
    failure("floor procedure timeout for type " + std::to_string(static_cast<unsigned>(type)));
  }
  if (receiving && !floor_timers_.remote_media_active()) {
    // TS 24.380 clause 11.1.1: T103 expired, the RTP media "has completed".
    if (talkers_.size() <= 1) {
      receive_ssrc_ = 0;
      status_["floor_owner"] = "";
    }
    mix_talkers(true);
    media_rendering_ended();
  }
  const auto state = floor_timers_.state();
  if (state == FloorParticipantState::NoPermission || state == FloorParticipantState::PendingRelease) {
    // TS 24.380 clause 6.2.4: the floor ended without this user releasing it. Reported, so that no talk burst
    // ends silently.
    if (talking_) {
      const Json loss{{"state", state == FloorParticipantState::NoPermission ? "NoPermission" : "PendingRelease"},
                      {"last_message", last_floor_message_}};
      status_["last_floor_loss"] = loss;
      floor_event("floor_lost", loss);
    }
    // The talk burst staged for an implicit floor request still waiting for its answer (upgrade_implicit_begin: an
    // upgrade's re-INVITE with "mc_implicit_request") is kept: the participant stays in 'U: has no permission' until
    // the answer (TS 24.380 clause 6.2.4.2.2 step 4) and, once granted, sends it in 'U: has permission' until the
    // user releases (clauses 6.2.4.5.2, 6.2.4.5.3). Dropping it here made the grant end at once with Floor Release.
    const bool staged = implicit_offered_ && !talking_ && !requesting_;
    talking_ = requesting_ = false;
    if (!staged) transmit_.clear();
  }
}

//------------------------------------------------------------------------------
// Helper: the next 20 ms AMR-WB frame of this user's speech (SRTP-protected in a protected call, TS 33.180
// clause 7.5), or the end of the transmission when the file is exhausted.
void Client::speech_tick(std::uint64_t now) {
  if (transmit_offset_ >= transmit_.size()) {
    if (ambient_hidden() && !transmit_.empty())
      transmit_offset_ = 0; // keeps transmitting
    else
      release();
  } else {
    std::array<std::int16_t, 320> frame{};
    auto count = std::min<size_t>(320, transmit_.size() - transmit_offset_);
    std::copy_n(transmit_.begin() + transmit_offset_, count, frame.begin());
    transmit_offset_ += count;
    send_speech_frame(frame, transmit_offset_ <= 320, now);
  }
}

//------------------------------------------------------------------------------
// Helper: one 20 ms frame of this user's speech as AMR-WB (RFC 4867) in RTP to the call's media address,
// SRTP-protected in a protected call (TS 33.180 clause 7.5); the next frame is due 20 ms later.
void Client::send_speech_frame(const std::array<std::int16_t, 320> &frame, bool marker, std::uint64_t now) {
  RtpPacket rtp;
  rtp.payload_type = remote_->payload_type;
  rtp.sequence = sequence_++;
  rtp.timestamp = timestamp_;
  timestamp_ += 320;
  rtp.ssrc = audio_ssrc_;
  rtp.marker = marker;
  // TS 26.179 clause 4.1.3: the configured mode, within the peer's mode-set (RFC 4867 section 8.1).
  const auto mode = amr_wb_send_mode(cfg_.at("media").value("mode", 0), remote_->mode_set);
  rtp.payload = pack_amr_wb(codec_.encode(frame, mode), remote_->octet_aligned);
  auto bytes = encode_rtp(rtp);
  bool send = true;
  if (protected_media()) try {
      bytes = protection_.protect_media(bytes, user());
    } catch (const PacketKeyExpired &) {
      // TS 33.180 annex E.6.10: past the PCK's Expiry time the frame is not sent (never in the clear); the call
      // itself is left as it is.
      send = false;
      status_["media_key_expired_packets"] = status_.value("media_key_expired_packets", 0ULL) + 1;
    }
  if (send) {
    audio_.send(bytes, server_target(remote_->address, remote_->audio_port), remote_->audio_port);
    status_["sent_packets"] = status_["sent_packets"].get<unsigned>() + 1;
  }
  next_audio_ += 20;
  if (next_audio_ + 200 < now) next_audio_ = now + 20;
}

//------------------------------------------------------------------------------
// Lab use only, like SSLKEYLOGFILE: with the environment variable MCX_CSK_KEYLOGFILE set, each CSK the client holds
// (MCPTT, MCVideo, MCData) is appended once to that file as "CSK <MC service user ID> <CSK-ID> <hex key> <hex RAND>",
// so that a capture of its protected signalling (TS 33.180 clause 9.3) and transmission/floor control (clause 9.4)
// can be decrypted by a test system. Nothing is written without the variable.
namespace {
void keylog_csk(const std::optional<keying::KeyMessage> &csk, const std::string &user) {
  static std::set<std::pair<std::string, std::uint32_t>> logged;
  const char *file = std::getenv("MCX_CSK_KEYLOGFILE");
  if (!file || !*file || !csk || user.empty() || !logged.emplace(user, csk->csb_id).second) return;
  static const char *digits = "0123456789abcdef";
  auto hex = [](auto begin, auto end) {
    std::string out;
    for (auto it = begin; it != end; ++it) {
      const auto byte = static_cast<std::uint8_t>(*it);
      out += digits[byte >> 4];
      out += digits[byte & 15];
    }
    return out;
  };
  std::ofstream log(file, std::ios::app);
  log << "CSK " << user << ' ' << csk->csb_id << ' ' << hex(csk->key.begin(), csk->key.end()) << ' '
      << hex(csk->random.begin(), csk->random.end()) << '\n';
}
} // namespace

//------------------------------------------------------------------------------
// Lab use only, like MCX_CSK_KEYLOGFILE and SSLKEYLOGFILE: with the environment variable MCX_PCK_KEYLOGFILE set, each
// PCK the client binds (an MCVideo private call's, generated as the initiator or opened from the caller's I_MESSAGE;
// an MCData one-to-one PCK, made for a peer or accepted from one, TS 24.282 clause 6.6.3.2) is appended to that file as
// "PCK <MC service ID> <PCK-ID> <hex PCK> <hex RAND>", the line format of a test system's media key log, so that it can
// authenticate and decrypt the SRTP media (TS 33.180 clause 7.4.1) or the MCData Protected Payloads (clause 8.5.4)
// between two real clients. Nothing is written without the variable.
void keylog_pck(const keying::KeyMessage &key, const std::string &user) {
  const char *file = std::getenv("MCX_PCK_KEYLOGFILE");
  if (!file || !*file) return;
  static const char *digits = "0123456789abcdef";
  auto hex = [](const auto &bytes) {
    std::string out;
    for (const auto byte : bytes) {
      out += digits[static_cast<std::uint8_t>(byte) >> 4];
      out += digits[static_cast<std::uint8_t>(byte) & 15];
    }
    return out;
  };
  std::ofstream log(file, std::ios::app);
  log << "PCK " << user << ' ' << key.csb_id << ' ' << hex(key.key) << ' ' << hex(key.random) << '\n';
}

//------------------------------------------------------------------------------
// Helper: the status file (every 200 ms): the floor state, priorities, call, services, registration and
// authorisation, then the MCData and MCVideo parts; the received audio is saved with it.
void Client::save_status(std::uint64_t now) {
  if (std::getenv("MCX_CSK_KEYLOGFILE")) {
    keylog_csk(csk_, cfg_.contains("mcptt") ? user() : std::string());
    keylog_csk(mcvideo_csk_, cfg_.contains("mcvideo") ? mcvideo_user() : std::string());
    keylog_csk(mcdata_csk_, cfg_.contains("mcdata") ? mcdata_user() : std::string());
  }
  floor_and_priority_status();
  // A listened-to client shows no call (TS 24.379 clause 11.1.6.2.0); the "ambient" entry is
  // test instrumentation, not a user indication.
  const bool hidden = ambient_hidden();
  status_["call_type"] = hidden ? "" : call_type_;
  status_["call_group"] = call_group_;
  status_["private_peer"] = hidden ? "" : private_peer_;
  status_["ambient"] = !ambient_ ? Json(nullptr)
                                 : Json{{"type", ambient_->type},
                                        {"role", ambient_->role},
                                        {"peer", ambient_->peer},
                                        {"release_allowed", ambient_->release_allowed},
                                        {"null_alert", ambient_->null_alert},
                                        {"attached", !dialog_.empty() && dialog_ == ambient_->dialog},
                                        {"transmitting", hidden && talking_},
                                        {"connected", hidden && remote_.has_value()},
                                        // The floor participant state of the hidden call (protocol state only).
                                        {"floor_state", hidden ? status_.value("floor_state", "") : ""},
                                        {"floor_owner", hidden ? status_.value("floor_owner", "") : ""}};
  status_["last_ambient"] = last_ambient_;
  status_["first_to_answer"] = first_to_answer_;
  status_["private_emergency_state"] = mepc_name(mepc_);
  status_["private_priority_state"] = mepp_name(mepp_);
  status_["private_alert_state"] = mpea_name(mpea_);
  status_["private_alerts"] = private_alerts_;
  status_["adhoc_priority"] = adhoc_priority_;
  status_["adhoc_priority_states"] = {{"meagc", client_rules::meagc_name(adhoc_states_.meagc)},
                                      {"meag", client_rules::meag_name(adhoc_states_.meag)},
                                      {"miagc", client_rules::miagc_name(adhoc_states_.miagc)},
                                      {"miag", client_rules::miag_name(adhoc_states_.miag)}};
  status_["functional_alias"] = functional_alias_;
  status_["app_priority"] = app_priority_ ? Json(*app_priority_) : Json(nullptr);
  status_["adhoc_alert_state"] = ah_mea_ == 4   ? "AH-MEA 4: adhoc-emergency-alert-cancel-pending"
                                 : ah_mea_ == 3 ? "AH-MEA 3: adhoc-emergency-alert-initiated"
                                 : ah_mea_ == 2 ? "AH-MEA 2: adhoc-emergency-alert-confirm-pending"
                                                : "AH-MEA 1: no-adhoc-alert";
  status_["adhoc_alert_group"] = own_alert_group_;
  status_["received_adhoc_alerts"] = received_adhoc_alerts_;
  status_["callback_requests_sent"] = pccb_requesting_;
  status_["callback_requests_received"] = pccb_target_;
  status_["service_outcomes"] = service_outcomes_;
  status_["profile_actions"] = profile_actions_;
  status_["enforce_profile_ruleset"] = cfg_.at("mcptt").value("enforce_profile_ruleset", true);
  status_["requested_functional_aliases"] = requested_aliases_;
  status_["active_functional_aliases"] = active_aliases_;
  status_["takeover_possible_functional_aliases"] = takeover_possible_aliases_;
  status_["audio_ssrc"] = audio_ssrc_;
  // The call's floor control SSRCs (TS 24.380 clause 4.3.3.1): this client's, for the server's messages, and the
  // server's, for this client's; 0 when none is negotiated.
  status_["floor_ssrc"] = local_.floor_ssrc;
  status_["remote_floor_ssrc"] = remote_ ? remote_->floor_ssrc : 0;
  // The MCPTT call's dialog, and the MCVideo dialogs ended by this client whose end the SIP stack has not reported.
  status_["call_dialog"] = dialog_;
  status_["mcvideo_closing_dialogs"] = mcvideo_closing_.size();
  status_["floor_control"] = !no_floor();
  status_["pending_floor_confirmation"] = floor_timers_.awaiting_user_confirmation();
  status_["queued"] = floor_timers_.state() == FloorParticipantState::Queued;
  status_["registered"] = registered_;
  status_["sip_security"] = sip_security_status();
  status_["authorized"] = authorized_;
  status_["signed_in"] = signed_in_;
  status_["service_state"] = service_state();
  status_["sign_in_failures"] = sign_in_failures_;
  status_["token_expires_at"] = expires_;
  status_["token_renewals"] = token_renewals_;
  status_["token_refreshes"] = token_refreshes_;
  status_["token_refresh_refusals"] = refresh_refusals_;
  status_["password_logins"] = password_logins_;
  status_["browser_logins"] = browser_logins_;
  status_["location"] = location_status();
  status_["group_documents"] = group_documents_;
  if (mcdata_enabled()) status_["mcdata_location"] = mcdata_location_status();
  if (mcdata_enabled()) status_["msgstore"] = store_status_;
  status_["affiliated"] = affiliated_;
  status_["desired_affiliation"] = desired_affiliation_;
  status_["affiliations"] = affiliation_statuses_;
  status_["monitored_groups"] = monitored_groups_;
  status_["monitored"] = monitored_state_;
  status_["media_ready"] = remote_.has_value();
  status_["conference_subscription"] = conference_subscription_;
  status_["talking"] = talking_ && !hidden;
  status_["requesting_floor"] = requesting_;
  status_["received_samples"] = received_.size();
  // TS 24.379 clauses 7.2.3, 7.2.4, 9.2.1.3, 9.2.1.5 and 9.2.1.6: service_settings, settings_publication,
  // affiliation_command, group_dynamic_data and target_affiliations (core/settings_affiliation.cpp).
  procedures_status(mcptt_service);
  if (mcdata_enabled()) mcdata_status();
  if (mcvideo_enabled()) mcvideo_status();
  if (hidden) {
    // TS 24.379 clauses 11.1.6.2.0 and 11.1.6.2.1.2 6): the listened-to user is not shown the call nor its floor; the
    // floor participant state goes on (TS 24.380 clause 6.2.4) and is reported under "ambient" only.
    auto shown = status_;
    shown["floor_state"] = "NoPermission";
    shown["floor_owner"] = "";
    shown["requesting_floor"] = false;
    shown["queued"] = false;
    shown["pending_floor_confirmation"] = false;
    write_status(cfg_, shown);
  } else {
    write_status(cfg_, status_);
  }
  save_audio();
  last_save_ = now;
}

//------------------------------------------------------------------------------
// Helper: the floor participant state (TS 24.380 clause 6.2.4) and the priority state of the status file.
void Client::floor_and_priority_status() {
  status_["floor_state"] = floor_state_name(floor_timers_.state());
  talkers_status();
  status_["media_flow"] = media_flow_stopped_ ? "stopped" : "flowing";
  status_["floor_overridden"] = floor_overridden_;
  status_["floor_overriding"] = floor_overriding_;
  status_["queued_requests_pending"] = floor_timers_.queued_requests_pending();
  for (const auto *counter : {"floor_request_timeouts", "floor_unavailable"})
    if (!status_.contains(counter)) status_[counter] = 0;
  if (!status_.contains("media_rendering")) status_["media_rendering"] = false;
  if (!status_.contains("queued_requests")) status_["queued_requests"] = Json::object();
  status_["priority"] = emergency_ ? "emergency" : imminent_ ? "imminent" : "normal";
  status_["alerts"] = alerts_;
  // The group whose emergency alerts "alerts" lists: during a call on a monitored group that call's, else the
  // selected group's (a cancellation names it, TS 24.379 clause 12.1.1.2 step 4a).
  status_["alerts_group"] = selected_priority_.has_value() ? call_group_ : group();
  status_["alert_pending"] = alert_pending_;
  status_["priority_pending"] = priority_pending_;
  status_["negotiated_floor_priority"] =
      remote_ && remote_->floor_priority ? Json(*remote_->floor_priority) : Json(nullptr);
  status_["answer_mode"] = cfg_.at("mcptt").value("answer_mode", "auto");
  status_["group_id"] = group();
  status_["group"] = group();
  status_["imminent_group_state"] = imminent_group_states_;
  status_["emergency_state"] = emergency_state_; // TS 24.379 annex G.1
  // TS 24.379 annex G.5: this client's own emergency alert on the selected group ("MEA 2" is "alert_pending").
  status_["emergency_alert_state"] = own_alert_initiated_ ? "MEA 3: emergency-alert-initiated" : "MEA 1: no-alert";
  status_["adhoc_redirections"] = adhoc_redirections_; // TS 24.379 clause 17.2.7.1
  // TS 24.379 clause 17.2.2.1: the preconfigured group keying the ad hoc call, and those whose GMKs are wanted.
  status_["adhoc_security_group"] = adhoc_security_group_;
  status_["adhoc_security_groups"] = adhoc_security_groups_;
  // TS 33.180 clauses 7.3.4 and 7.3.5: the broadcast groups whose GMK was asked for on a hierarchy call invitation.
  status_["broadcast_key_groups"] = broadcast_key_groups_;
  // TS 24.379 clause 18.1.1: "sent" {target, group, status, warning, outcome, request} of this user's last trigger,
  // "received" {from, group, status, warning, floor_requested} of the last one received.
  status_["remote_floor"] = remote_floor_;
  // TS 24.379 clause 9A.2.1.3: whether this user's functional alias status subscription is in place ("active" from
  // its SUBSCRIBE until a NOTIFY ends it, else "none"); its last answer in functional_alias_subscription_result.
  status_["functional_alias_subscription"] = alias_status_dialog_.empty() ? "none" : "active"; // group -> MIG state (TS 24.379 clause 10.1.6.2) // the selected group (TS 24.379 clauses 9.2.1.2, 10.1.4.2.2 step 2)
  // TS 24.379 clause 9A.2.1.3 step 2a: the users of each followed alias, from its last per-functional alias NOTIFY.
  status_["alias_users"] = alias_users_;
  // TS 24.379 clause 10.1.4.2: "sent", this user's last remote group selection request and its outcome
  // ({target, group, status, warning, outcome, request[, from]}); "received", the last request received
  // ({from, group, affiliation_required, outcome}).
  status_["remote_selection"] = {{"sent", mcptt_procedures_.selection_result},
                                 {"received", mcptt_procedures_.selection}};
}

//------------------------------------------------------------------------------
// Helper: build the client from its configuration: the SIP engine with its callbacks (incoming requests, call
// states, negotiated media checked per TS 24.379 clause 6.2.1), the media sockets and the initial status.
Client::Client(Json cfg, bool disable_tls)
    : cfg_(std::move(cfg)),
      // http.connect_timeout_ms and http.timeout_ms (defaults 2 s and 15 s): a burst of activations and sign-ins
      // takes IdMS longer than the library's 5 s.
      http_(cfg_.at("tls").at("ca_file"),
            HttpTimeouts{cfg_.value("http", Json::object()).value("connect_timeout_ms", 2000L),
                         cfg_.value("http", Json::object()).value("timeout_ms", 15000L)},
            address_map(cfg_), HttpTrust::configured, crl_file(cfg_)),
      idms_http_(cfg_.at("tls").at("ca_file"),
                 HttpTimeouts{cfg_.value("http", Json::object()).value("connect_timeout_ms", 2000L),
                              cfg_.value("http", Json::object()).value("timeout_ms", 15000L)},
                 address_map(cfg_), HttpTrust::configured_and_system, crl_file(cfg_)),
      kms_http_(cfg_.at("tls").at("ca_file"),
                HttpTimeouts{cfg_.value("http", Json::object()).value("connect_timeout_ms", 2000L),
                             cfg_.value("http", Json::object()).value("timeout_ms", 15000L)},
                address_map(cfg_), HttpTrust::configured, crl_file(cfg_)),
      control_(cfg_.at("control_fifo")),
      sip_(client_sip_config(cfg_, disable_tls),
           {[this](const SipMessage &message) { return incoming(message); },
            [this](std::string_view id, SipCallState state, int code) {
              if (pre_session_state(id, state) || mcdata_pre_state(id, state) || mcvideo_pre_state(id, state)) return;
              if (mcvideo_closing(id, state) || mcvideo_call_state(id, state)) return;
              call_state(id, state, code);
            },
            [this](std::string_view dialog, const MediaDescription &media) {
              try {
                if (pre_session_media(dialog, media)) return;
              } catch (const std::exception &error) {
                failure(std::string("pre-established session media: ") + error.what());
                return;
              }
              if (mcvideo_closing_.contains(std::string(dialog))) return;
              try {
                if (mcvideo_pre_media(dialog, media)) return;
              } catch (const std::exception &error) {
                failure(std::string("MCVideo pre-established session media: ") + error.what());
                return;
              }
              // The media of the MCVideo call's dialog: a refusal ends that call (mcvideo_end_call and its own
              // dialog), never the MCPTT call of dialog_.
              try {
                if (mcvideo_media(dialog, media)) return;
              } catch (const std::exception &error) {
                failure(error.what());
                mcvideo_end_call(error.what());
                schedule([this, id = std::string(dialog)] { sip_.bye(id); });
                return;
              }
              try {
                check_remote(media, private_media());
                if (media.floor_priority && (!local_.floor_priority || *media.floor_priority > *local_.floor_priority))
                  throw std::runtime_error("invalid negotiated floor priority");
                if (awaiting_answer_key_ && !answer_private_key(media)) return;
                remote_ = negotiated_media(media);
                implicit_floor_answered(); // TS 24.380 clause 6.2.4.2.2, once the 200 (OK) is in as well
                schedule([this] { subscribe_conference(); });
              } catch (const std::exception &error) {
                failure(error.what());
                if (!dialog_.empty()) schedule([this] { sip_.bye(dialog_); });
              }
            },
            {},
            [this](std::string_view error) { failure(std::string(error)); },
            {}}), // no ACK callback
      local_(local_media(cfg_)), audio_(cfg_.at("media").at("bind"), local_.audio_port),
      floor_(cfg_.at("media").at("bind"), local_.floor_port) {
  // TS 24.482 annex A.2.1.2: with a home HTTP proxy, the requests of http_ (CMS, GMS, content server, message store,
  // location) go through it; the IdMS's and the KMS's stay direct.
  http_.use_proxy(http_proxy(cfg_));
  // TS 33.180 clause 5.3.2: each MC service user's pre-provisioned TrK and InK, checked at start; the status names which
  // are configured and the entries of no identity of this client (a mistyped URI). Clause 5.11.1 ("stored in a
  // protected state ... while not actively in use"): the keys are not kept in memory; the key management client reads
  // them for each KMS exchange.
  Json transport_status = Json::object();
  std::vector<std::string> identities{user()};
  if (cfg_.contains("mcdata")) identities.push_back(mcdata_user());
  if (cfg_.contains("mcvideo")) identities.push_back(mcvideo_user());
  const auto security = cfg_.value("security", Json::object());
  for (const auto &identity : identities) {
    const auto loaded = load_transport_keys(security, identity);
    transport_status[identity] = {{"trk", loaded.trk.has_value()}, {"ink", loaded.ink.has_value()}};
  }
  const auto unmatched = unmatched_transport_keys(security, identities);
  if (!unmatched.empty()) event("transport_keys_unmatched", {{"users", unmatched}});
  // security.kms_via_proxy (kms_http_ in client.hpp, kms_proxy in transport_key_config.hpp): refused at start without
  // a home HTTP proxy or a TrK for each MC service user.
  if (const auto kms_through = kms_proxy(security, http_proxy(cfg_), identities); !kms_through.empty())
    kms_http_.use_proxy(kms_through);
  local_.queueing = cfg_.at("mcptt").value("floor_queue", false);
  local_.protected_media = protected_media();
  if (cfg_.at("mcptt").contains("multicast"))
    throw std::runtime_error("mcptt.multicast is replaced by the MBMS procedures (the mbms block)");
  // mcptt.user_requested_priority: an application priority requested from the start (client_rules::application_priority
  // reads it, a number or its decimal string; absent or null: none).
  if (const auto &mcptt = cfg_.at("mcptt"); mcptt.contains("user_requested_priority")) {
    const auto &value = mcptt.at("user_requested_priority");
    if (!value.is_null())
      app_priority_ = client_rules::application_priority(
          value.is_number_unsigned() ? std::to_string(value.get<unsigned long>()) : value.get<std::string>());
  }
  open_live_audio();
  if (mcvideo_enabled()) open_live_video();
  floor_timers_ = participant_timers();
  status_ = {{"sip_transport", disable_tls ? "tcp" : "tls"},
             {"instance_id", random_id()},
             {"role", "client"},
             {"user_id", user()},
             {"call_state", "idle"},
             {"sent_packets", 0},
             {"received_packets", 0},
             {"floor_denials", 0},
             {"floor_queue_info_received", 0},
             {"transport_keys",
              {{"users", transport_status}, {"unmatched", unmatched}, {"protected_kms_exchange", "signed, TrK-wrapped keys"}}}};
  mbms_configure();
  if (mbms_enabled_)
    status_.update({{"multicast_joined", ""}, {"multicast_listening", false}, {"multicast_received_packets", 0}});
}

//------------------------------------------------------------------------------
// TS 24.484 clause 9.3.1A: the MCVideo client reads its MCVideo user profile, of the
// profile index in use.
void Client::read_mcvideo_profile() {
  const auto index = profile_index_;
  const auto path = "/org.3gpp.mcvideo.user-profile/users/" + xcap_segment(mcvideo_user()) +
                    "/mcvideo-user-profile-" + std::to_string(index) + ".xml";
  auto response = http_.request("GET", cms_xcap_root() + path, {},
                                {{"Authorization", bearer()}});
  if (response.status != 200 || !response.headers.contains("etag"))
    throw std::runtime_error("MCVideo user profile retrieval failed: " + std::to_string(response.status));
  const auto profile = parse_mcvideo_profile(response.body);
  if (profile.user_id != mcvideo_user() || profile.profile_index != index)
    throw std::runtime_error("MCVideo user profile of another user or index");
  mcvideo_profile_ = {{"user_id", profile.user_id}, {"profile_index", profile.profile_index},
                      {"groups", profile.groups},   {"private_call_targets", profile.private_call_targets},
                      {"actions", profile.actions}, {"etag", response.headers.at("etag")}};
  // TS 24.281 clause 6.2.8.3.9: the <PrivateCallKMSURI> of each <PrivateCallOnNetwork> entry.
  mcvideo_profile_["private_call_kms"] = profile.private_call_kms;
  // TS 24.484 clause 9.3.2.1 item 8 e) v): <MCVideo-group-call>/<Priority>, the configured priority of TS 24.581
  // clauses 14.2.3 and 14.2.6 (mcvideo_configured_priority).
  mcvideo_profile_["priority"] = profile.group_call_priority;
  // TS 24.484 clause 9.3.2.1 items 8 d) ii), 8 e) and 9 f): the target entries of the priority requests (TS 24.281
  // clauses 6.2.8.1.6, 6.2.8.1.8, 6.2.8.3.1.1, 6.2.8.3.1.3); an absent element is not listed.
  Json targets = Json::object();
  for (const auto &[name, entry] : {std::pair{"emergency_group_initiation", &profile.emergency_group_initiation},
                                    std::pair{"imminent_group_initiation", &profile.imminent_group_initiation},
                                    std::pair{"group_emergency_alert", &profile.group_emergency_alert},
                                    std::pair{"emergency_private_recipient", &profile.emergency_private_recipient},
                                    std::pair{"private_emergency_alert", &profile.private_emergency_alert}})
    if (entry->present) targets[name] = {{"entry_info", entry->entry_info}, {"uri", entry->uri}};
  mcvideo_profile_["targets"] = targets;
  // TS 24.281 clause 20.2.1.4: the functional aliases with location criteria, evaluated from the next position.
  mcvideo_alias_rules_.clear();
  mcvideo_alias_area_inside_.clear();
  Json located = Json::array();
  for (const auto &alias : profile.functional_aliases)
    if (alias.has_location_criteria()) {
      mcvideo_alias_rules_.push_back(alias);
      located.push_back({{"alias", alias.alias}, {"manual_deactivation_locked", alias.manual_deactivation_locked}});
    }
  mcvideo_profile_["location_functional_aliases"] = located;
  // TS 24.281 clauses 8.2.1.7.2 and 8.2.1.2: the affiliation rules of the <MCVideoGroupInfo> elements
  // (mcvideo/location_rules.cpp).
  take_mcvideo_profile_rules(response.body);
  // TS 24.281 clause 9.2.4.2.1 1): the users whose selected group this user may change, the <entry> elements of the
  // <RemoteGroupSelectionURIList> of the MCVideo user profile (TS 24.484 clause 9.3.2).
  mcvideo_profile_["remote_selection_targets"] =
      client_rules::parse_profile_uri_entries(response.body, "RemoteGroupSelectionURIList");
  status_["mcvideo_profile"] = mcvideo_profile_;
  event("document_retrieved", {{"resource", path}, {"bytes", response.body.size()}});
  event("mcvideo_profile_read", {{"groups", profile.groups.size()}, {"actions", profile.actions.size()}});
}

//------------------------------------------------------------------------------
// TS 24.484 clause 10.3.1A: the MCData client reads its MCData user profile, of the profile index in use; its
// ruleset holds the MCData rights (clause 10.3.2.1 item 11 b) that TS 24.282 has the client check.
void Client::read_mcdata_profile() {
  const auto index = profile_index_;
  const auto path = "/org.3gpp.mcdata.user-profile/users/" + xcap_segment(mcdata_user()) +
                    "/mcdata-user-profile-" + std::to_string(index) + ".xml";
  auto response = http_.request("GET", cms_xcap_root() + path, {},
                                {{"Authorization", bearer()}});
  if (response.status != 200 || !response.headers.contains("etag"))
    throw std::runtime_error("MCData user profile retrieval failed: " + std::to_string(response.status));
  const auto profile = parse_mcdata_profile(response.body);
  if (profile.user_id != mcdata_user() || profile.profile_index != index)
    throw std::runtime_error("MCData user profile of another user or index");
  mcdata_profile_actions_ = profile.actions;
  mcdata_profile_kms_ = profile.one_to_one_kms;
  mcdata_alert_entry_info_ = profile.group_alert_entry_info;
  mcdata_alert_entry_uri_ = profile.group_alert_uri;
  mcdata_emergency_entry_info_ = profile.emergency_group_entry_info; // TS 24.282 clause 6.2.8.1.8
  mcdata_emergency_entry_uri_ = profile.emergency_group_uri;
  mcdata_imminent_entry_info_ = profile.imminent_group_entry_info;
  mcdata_imminent_entry_uri_ = profile.imminent_group_uri;
  mcdata_private_alert_entry_info_ = profile.one_to_one_alert_entry_info; // TS 24.282 clause 6.2.8.3.1.3 2)
  mcdata_private_alert_entry_uri_ = profile.one_to_one_alert_uri;
  mcdata_profile_content_server_ = profile.content_server_uri; // TS 24.282 clauses 10.2.2.1 p2, 10.2.4.1 p2 2)a)
  mcdata_profile_loaded_ = true;
  take_mcdata_profile_rules(response.body); // TS 24.282 clauses 22.2.1.4 and 8.2.6.2 (mcdata/location_rules.cpp)
  status_["mcdata_profile"] = {{"user_id", profile.user_id},
                               {"profile_index", profile.profile_index},
                               {"actions", profile.actions},
                               {"content_server", profile.content_server_uri},
                               {"etag", response.headers.at("etag")}};
  event("document_retrieved", {{"resource", path}, {"bytes", response.body.size()}});
  event("mcdata_profile_read", {{"actions", profile.actions.size()}});
}

//------------------------------------------------------------------------------
// Helper: whether the MCVideo user profile read at start-up grants an action (an element of <actions> set to true,
// TS 24.484 clause 9.3.2).
bool Client::mcvideo_profile_allows(const std::string &action) const {
  const auto actions = mcvideo_profile_.find("actions");
  return actions != mcvideo_profile_.end() && actions->is_array() &&
         std::find(actions->begin(), actions->end(), action) != actions->end();
}

//------------------------------------------------------------------------------
// The client's life. TS 33.180 clause 5.1.3.1 steps A and B in parallel and clause 5.1.3.2.1: "the SIP REGISTER
// message shall not be delayed for lack of an access token", so the SIP registration starts first, without one
// (test view TS 37.579-1 table 5.3.2.2.1-1 steps 1 and 2), and the sign-in follows on the run loop (sign_in()). The
// service authorisation (TS 24.379 clause 7.2.2, or clause 7.2.1 with the token in a re-REGISTER) waits for both;
// until then the client is in the limited service state of TS 33.180 clause 5.1.1. Then the run loop until quit.
void Client::run() {
  sip_.set_body_filters(
      [this](const SipTransmission &transmission, std::vector<BodyPart> parts) {
        return protect_outgoing(transmission, std::move(parts));
      },
      [this](const SipTransmission &transmission, std::vector<BodyPart> parts) {
        return protect_incoming(transmission, std::move(parts));
      });
  sip_.start();
  register_and_authorize();
  schedule([this] { sign_in(); });
  while (!stopping) run_once();
  release();
  if (!dialog_.empty()) sip_.bye(dialog_);
  if (pre_session_) sip_.bye(pre_session_->dialog);
  for (int index = 0; index < 20; index++) sip_.poll(std::chrono::milliseconds(10));
  save_audio();
  sip_.stop();
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.1.3.1 step A and clause 5.1.1: user authentication (TS 24.482 clause 6.2.1), on the worker
// thread (request_tokens) so that the SIP registration goes on meanwhile; then the rest of the sign-in on the run loop
// (sign_in_documents). A failed or unreachable sign-in leaves the client registered in the limited service state
// (status "service_state"), and the sign-in is tried again after oauth.sign_in_retry_ms (15 s: default pending
// maintainer choice (no spec value)); a token already obtained is kept for the retry.
void Client::sign_in() {
  // Logged off: no attempt before "log-on" (log_on_command), which signs in again when no attempt succeeded.
  if (signed_in_ || stopping || logged_off_) return;
  if (!token_.empty()) return sign_in_documents();
  request_tokens([this](std::exception_ptr error) {
    if (error) return sign_in_failed(error_text(error));
    event("oidc_authenticated", {{"user_id", user()}});
    schedule_token_renewal();
    sign_in_documents();
  });
}

//------------------------------------------------------------------------------
// The sign-in once the access token is held: the MCPTT user profile (TS 24.484 clause 8.3.1A) and group document
// (TS 24.481 clause 6.3.3.2.2), the MCVideo and MCData user profiles, the service configurations, and key
// provisioning and the CSKs (TS 33.180 clause 5.3.3 and clause 5.4); then the service authorisation once registered.
// With mcptt.documents_on_notify the MCPTT documents are read only on the NOTIFY of the configuration and group
// document subscriptions (TS 37.579-1 tables 5.3.2.6.1-1 and 5.3.2.7.1-1), not before the service authorisation.
void Client::sign_in_documents() {
  try {
    // TS 33.180 clause 5.3.3: the identity keys of the MCPTT ID right after the access token, before any document is
    // read (test view: TS 37.579-1 table 5.3.2.3.1-1 steps 11-14 follow steps 9-10, and TS 37.579-2 table 5.1.3.2-1
    // lists them before steps 17-19). The KMS requests do not depend on the protection the service configuration
    // documents decide; only the CSKs do, and they wait for those documents (provision_for_protection).
    provision_identity_keys();
    if (documents_on_notify())
      profile_index_ = configured_profile_index();
    else
      load_user_documents();
    if (mcvideo_enabled()) read_mcvideo_profile();
    if (mcdata_enabled()) read_mcdata_profile();
    std::vector<std::string> services;
    // With mcptt.documents_on_notify the MCPTT document comes with the configuration subscription, unless there is none.
    if (!documents_on_notify() || !cfg_.at("mcptt").value("subscribe_configuration", true)) services.push_back("mcptt");
    if (mcvideo_enabled()) services.push_back("mcvideo");
    if (mcdata_enabled()) services.push_back("mcdata");
    if (!services.empty()) read_service_configurations(services);
    // A document that could not be read leaves its service's signalling protection unknown, which is not "false":
    // this attempt fails and the next one reads it again.
    for (const auto &service : services)
      if (!protection_of(service))
        throw std::runtime_error("the " + service + " service configuration document could not be read");
    // mcptt.documents_on_notify: the MCPTT service configuration document comes with the configuration
    // subscription, which goes before the service authorisation (start_authorization); the keys wait for it.
    awaiting_mcptt_configuration_ = documents_on_notify() && !protection_of("mcptt");
    if (!awaiting_mcptt_configuration_) provision_for_protection();
  } catch (const std::exception &error) {
    return sign_in_failed(error.what());
  }
  signed_in_ = true;
  status_.erase("sign_in_error");
  event("signed_in", {{"registered", registered_}});
  if (registered_) start_authorization();
}

//------------------------------------------------------------------------------
// The CSKs whenever protection needs them: media or floor protection, and XML confidentiality or integrity protection
// of any service (TS 24.379 clause 7.2.2 step 3, TS 24.281 and TS 24.282 clause 7.2.2 step 3); a KMS failure then
// ends this sign-in attempt rather than letting protected signalling go out in the clear (throws).
void Client::provision_for_protection() {
  if (protected_media() || protected_floor() || xml_protection() || integrity_protection() ||
      (mcvideo_enabled() && (mcvideo_xml_protection() || mcvideo_integrity_protection())) || mcdata_needs_csk())
    provision_keys();
  else if (!keys_)
    provision_identity_keys();
}

//------------------------------------------------------------------------------
// Signed in and registered: the service authorisation (TS 24.379 clause 7.2.2). With mcptt.documents_on_notify,
// first the configuration management subscription (TS 24.484 clause 6.3.13.2.2, authenticated by the access token),
// as the MCPTT service configuration document decides the protection of the authorisation (TS 24.379 clause
// 6.6.2.3.1); TS 37.579-2 table 5.1.3.2-1 runs the publication and both subscriptions in parallel, and TS 37.579-1
// table 5.3.2.5.1-1 NOTE 1 sends the PUBLISH after the documents are read. configuration_notified() goes on.
void Client::start_authorization() {
  if (!awaiting_mcptt_configuration_) return authorize();
  if (config_subscription_.empty()) return subscribe_configuration();
  // A later attempt (sign_in_failed) while the subscription stands: its refresh, which the CMS answers with a NOTIFY
  // of the documents' state (RFC 6665 clause 4.2.2).
  if (status_.value("configuration", Json::object()).value("subscription_status", 0) == 200)
    refresh_configuration_subscription();
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.1.1: a failed sign-in: the limited service state, and another attempt later.
void Client::sign_in_failed(const std::string &reason) {
  // The next attempt runs the whole sign-in again (sign_in returns at once while signed in), and nothing waits for the
  // MCPTT service configuration document meanwhile.
  signed_in_ = false;
  awaiting_mcptt_configuration_ = false;
  ++sign_in_failures_;
  status_["sign_in_error"] = reason;
  failure("sign-in: " + reason);
  const auto retry = cfg_.at("oauth").value("sign_in_retry_ms", 15000u);
  event("limited_service", {{"registered", registered_}, {"retry_ms", retry}});
  schedule_after(retry, [this] { sign_in(); });
}

//------------------------------------------------------------------------------
// RFC 3261 section 10.2: the SIP registration (TS 24.379 clause 7.2.1AA: with the feature tags of the client's
// services), at start-up and at log-on, then the service authorisation (TS 24.379 clause 7.2.2) once the user is
// signed in (TS 33.180 clause 5.1.3.2.1: the registration does not wait for the access token).
void Client::register_and_authorize() {
  sip_.register_account(register_expires(), [this](const SipResponse &response) { registration_answered(response); });
}

//------------------------------------------------------------------------------
// The outcome of a REGISTER (also of the engine's refreshes): registered, then authorised once signed in; the reg
// event subscription of TS 24.229 clause 5.1.1.3 when there is none (core/reg_event.cpp).
void Client::registration_answered(const SipResponse &response) {
  if (response.status_code < 200) return;
  if (response.status_code != 200) {
    failure("SIP registration: " + std::to_string(response.status_code));
    return;
  }
  registered_ = true;
  // RFC 3261 section 10.2.4: refreshes keep the Call-ID; a new registration (another process, or after a network
  // deregistration, SipEngine::registration_ended) has its own. The response's dialog ID is its Call-ID.
  if (!response.dialog_id.empty()) registration_call_id_ = response.dialog_id;
  registration_cseq_ = client_rules::cseq_number(get_header(response.headers, "CSeq"));
  // TS 24.229 clause 5.1.1.4.1: the duration of this registration, for the reregistration time of a shortened one
  // (core/reg_event.cpp): the expires parameter of the Contact or the Expires header field of the 200 (OK).
  {
    std::uint64_t granted = 0;
    // The Contact may list other bindings of the identity: the expires after this client's own address.
    const auto contact = std::string(get_header(response.headers, "Contact"));
    const auto own = contact.find(client_rules::contact_address(sip_.contact_target()));
    const auto at = own != std::string::npos ? contact.find(";expires=", own) : std::string::npos;
    const auto value = at != std::string::npos ? std::string_view(contact).substr(at + 9)
                                               : std::string_view(get_header(response.headers, "Expires"));
    (void)std::from_chars(value.data(), value.data() + value.size(), granted);
    if (granted) registration_duration_s_ = granted;
  }
  event("sip_registered", {{"signed_in", signed_in_}});
  if (signed_in_) schedule([this] { start_authorization(); });
  if (reg_subscription_.empty()) schedule([this] { reg_subscribe(); });
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.1.1: the service state of the status file: "full" when authorised, "limited" when registered
// with the SIP core but not (yet) authorised for the MC service, "none" before the registration.
std::string Client::service_state() const { return authorized_ ? "full" : registered_ ? "limited" : "none"; }

//------------------------------------------------------------------------------
// TS 24.379, TS 24.281 and TS 24.282 clause 6.2.8.1.15: the client reads the service configuration document of each
// of its services (TS 24.484 clauses 8.4.2.8, 9.4.2.8, 10.4.2.8) for the Resource-Priority values of its requests;
// all of them when none is named.
// A document that cannot be read leaves the service without them: its emergency and imminent peril requests fail.
void Client::read_service_configurations(std::vector<std::string> services) {
  if (services.empty()) {
    services.push_back("mcptt");
    if (mcvideo_enabled()) services.push_back("mcvideo");
    if (mcdata_enabled()) services.push_back("mcdata");
  }
  for (const auto &service : services) {
    const auto path = "/org.3gpp." + service + ".service-config/global/service-config.xml";
    try {
      auto response = http_.request("GET", cms_xcap_root() + path, {},
                                    {{"Authorization", bearer()}});
      if (response.status != 200) throw std::runtime_error("HTTP " + std::to_string(response.status));
      service_priorities_[service] = parse_service_resource_priorities(response.body);
      service_protection_[service] = parse_service_protection(response.body);
      service_adhoc_[service] = parse_service_adhoc(response.body);
      if (service == "mcdata") mcdata_tx_limits_ = parse_mcdata_tx_limits(response.body);
      event("document_retrieved", {{"resource", path}, {"bytes", response.body.size()}});
    } catch (const std::exception &error) {
      event("service_configuration_unavailable", {{"service", service}, {"reason", error.what()}});
    }
  }
  status_["service_configuration"] = service_priorities_;
  for (const auto &[service, protection] : service_protection_)
    status_["service_protection"][service] = {{"confidentiality", protection.confidentiality},
                                              {"integrity", protection.integrity}};
  status_["mcdata_tx_limits"] = {
      {"max_payload_size_sds_cplane_bytes", mcdata_tx_limits_.max_payload_size_sds_cplane
                                                ? Json(*mcdata_tx_limits_.max_payload_size_sds_cplane)
                                                : Json(nullptr)}};
  for (const auto &[service, adhoc] : service_adhoc_)
    status_["service_adhoc"][service] = {{"supported", adhoc.supported}, {"max_participants", adhoc.max_participants}};
}

//------------------------------------------------------------------------------
// Helper: the Resource-Priority values of a service by level, as JSON ("imminent_peril" as well, MCData's name).
Json Client::service_priorities(const std::string &service) const {
  Json out = Json::object();
  if (const auto found = service_priorities_.find(service); found != service_priorities_.end())
    for (const auto &[level, value] : found->second) out[level] = value;
  if (out.contains("imminent")) out["imminent_peril"] = out["imminent"];
  return out;
}

//------------------------------------------------------------------------------
// TS 24.484 clause 7.2.2.1: the profile index of <Default-user-profile> (mcptt.profile_index of the activation).
unsigned Client::configured_profile_index() const {
  const auto mcptt = cfg_.value("mcptt", nlohmann::json::object());
  const auto value = mcptt.value("profile_index", nlohmann::json());
  unsigned index = 1;
  if (value.is_number_unsigned()) index = value.get<unsigned>();
  if (value.is_string()) {
    try {
      index = static_cast<unsigned>(std::stoul(value.get<std::string>()));
    } catch (const std::exception &) {
      index = 1;
    }
  }
  return index >= 1 && index <= 255 ? index : 1;
}

//------------------------------------------------------------------------------
// TS 24.484 clause 8.3.1A and TS 24.481 clause 6.3.3.2.2: retrieve the MCPTT user profile and then the group
// document at start-up, keeping the profile's actions, groups, ETag and index.
void Client::load_user_documents() {
  const auto retrieve = [this](const std::string &base, const std::string &resource) {
    auto response = http_.request("GET", base + resource, {}, {{"Authorization", bearer()}});
    if (response.status != 200 || response.body.empty() || !response.headers.contains("etag"))
      throw std::runtime_error("MCPTT profile or group retrieval failed");
    event("document_retrieved", {{"resource", resource}, {"bytes", response.body.size()}});
    return response;
  };
  profile_index_ = configured_profile_index();
  const auto profile = retrieve(cms_xcap_root(), "/" + profile_document_path());
  profile_actions_ = parse_profile_actions(profile.body);
  take_profile_groups(profile.body);
  status_["configuration"]["etag"] = profile.headers.at("etag");
  profile_loaded_ = true;
  profile_index_ = parse_profile_index(profile.body);
  group_from_profile();
  // A user may belong to no group (an account activated without one): then there
  // is no group document to read and nothing to affiliate to.
  if (!group().empty())
    note_group_document(group(), retrieve(gms_xcap_root(), "/org.openmobilealliance.groups/global/byGroupID/" +
                                                              xcap_segment(group()))
                                     .body);
}

//------------------------------------------------------------------------------
// Helper: mcptt.group_from_profile (a dispatcher position, off unless configured): a configured group the user
// profile does not list among its groups (TS 24.484 clause 8.3.2) gives way to the profile's first group, or to
// none.
void Client::group_from_profile() {
  if (!cfg_.at("mcptt").value("group_from_profile", false) ||
      std::find(profile_groups_.begin(), profile_groups_.end(), group()) != profile_groups_.end())
    return;
  const auto chosen = profile_groups_.empty() ? std::string{} : profile_groups_.front();
  event("group_from_profile", {{"configured", group()}, {"group", chosen}});
  cfg_["mcptt"]["group_id"] = chosen;
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.3.3 and clause 5.4: key provisioning from the KMS (MCPTT, MCData and MCVideo identities) and
// the CSKs this client uploads at service authorisation.
void Client::provision_keys() {
  const auto key_warning = [](std::string_view text) { event("key_warning", {{"reason", text}}); };
  // The identity keys of the MCPTT ID provisioned at sign-in (provision_identity_keys) serve again: no second KMS
  // exchange; without them (no KMS reached then), they are provisioned now and a failure ends this attempt.
  if (!keys_) {
    keys_ = std::make_unique<KeyClient>(kms_http_, cfg_.at("security"), user());
    keys_->set_uid_form_detection(true); // TS 33.180 F.2.1.1: raw UID first (key_client.hpp)
    keys_->provision(access_token());
    status_["key_management"] = {{"kms_uri", cfg_.at("security").at("kms_uri")},
                                 {"home_kms_uri", cfg_.at("security").value("home_kms_uri", "")},
                                 {"own_kms", keys_->kms_uri_of(user())},
                                 {"uid_form", keys_->uid_form()}};
  }
  keys_->set_warning_handler(key_warning);
  // TS 24.282 clause 6.6: the MCData client signs and receives PCKs as its MCData ID.
  if (mcdata_protected() || mcdata_needs_csk() || mcdata_authenticates()) {
    mcdata_keys_ = std::make_unique<KeyClient>(kms_http_, cfg_.at("security"), mcdata_user(), user());
    mcdata_keys_->set_uid_form_detection(true); // TS 33.180 F.2.1.1: raw UID first (key_client.hpp)
    mcdata_keys_->set_warning_handler(key_warning);
    mcdata_keys_->provision(access_token());
  }
  if (mcdata_needs_csk()) {
    auto [csk, upload] = mcdata_keys_->make_csk(mcdata_service());
    mcdata_csk_ = csk;
    mcdata_csk_upload_ = std::move(upload);
  }
  // TS 24.281 clause 4.7 with TS 33.180 clause 9.4: the MCVideo client keys as its MCVideo ID, and
  // uploads its own CSK for transmission control at MCVideo service authorisation.
  if (mcvideo_enabled()) {
    mcvideo_keys_ = std::make_unique<KeyClient>(kms_http_, cfg_.at("security"), mcvideo_user(), user());
    mcvideo_keys_->set_uid_form_detection(true); // TS 33.180 F.2.1.1: raw UID first (key_client.hpp)
    mcvideo_keys_->set_warning_handler(key_warning);
    mcvideo_keys_->provision(access_token());
    auto [video_csk, video_upload] = mcvideo_keys_->make_csk(mcvideo_service_uri());
    mcvideo_protection_.set_floor(video_csk);
    mcvideo_csk_upload_ = std::move(video_upload);
    mcvideo_csk_ = video_csk;
    status_["mcvideo_csk_id"] = video_csk.csb_id;
  }
  auto [csk, upload] = keys_->make_csk(service());
  protection_.set_floor(csk);
  csk_upload_ = std::move(upload);
  csk_ = csk;
  status_["csk_id"] = csk.csb_id;
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.3.3 and annex D (test view TS 37.579-1 table 5.3.2.3.1-1 steps 11 to 14): KMS initialisation
// and key provisioning with the access token at sign-in, also without protected media or floor control; no CSK is
// made then. A KMS that cannot be reached leaves the unprotected client signed in.
void Client::provision_identity_keys() {
  const auto security = cfg_.value("security", Json::object());
  if (security.value("kms_uri", std::string{}).empty()) return;
  try {
    keys_ = std::make_unique<KeyClient>(kms_http_, security, user());
    keys_->set_uid_form_detection(true); // TS 33.180 F.2.1.1: raw UID first (key_client.hpp)
    keys_->provision(access_token());
    status_["key_management"] = {{"kms_uri", security.at("kms_uri")},
                                 {"home_kms_uri", security.value("home_kms_uri", "")},
                                 {"own_kms", keys_->kms_uri_of(user())},
                                 {"uid_form", keys_->uid_form()}};
  } catch (const std::exception &error) {
    keys_.reset();
    event("key_management_unavailable", {{"reason", error.what()}});
  }
}

//------------------------------------------------------------------------------
// openmcx-server prototype/resiprocate/PLAN.md phase 4: the sockets whose packets end the run loop's SIP wait: floor
// control and audio, the live audio input, the MCVideo call, the multicast, MBMS and MCVideo multicast sockets, the
// pre-established session's RTCP and the IP connectivity tunnel.
std::vector<int> Client::wake_sockets() const {
  std::vector<int> sockets{floor_.fd(), audio_.fd()};
  const auto add = [&sockets](const std::unique_ptr<UdpSocket> &socket) {
    if (socket) sockets.push_back(socket->fd());
  };
  add(live_);
  if (mcvideo_call_) {
    add(mcvideo_call_->audio);
    add(mcvideo_call_->video);
    add(mcvideo_call_->control);
  }
  add(multicast_socket_);
  add(mcvideo_multicast_socket_);
  for (const auto &[tmgi, bearer] : mbms_bearers_) add(bearer.socket);
  if (pre_session_) add(pre_session_->rtcp);
  add(ipcon_socket_);
  if (live_video_fd_ >= 0) sockets.push_back(live_video_fd_);
  return sockets;
}

//------------------------------------------------------------------------------
// Helper: the floor control packets waiting on the floor control socket (up to 32), ICE checks of a pre-established
// session aside (RFC 7983).
void Client::floor_poll() {
  for (int index = 0; index < 32; index++) {
    auto datagram = floor_.receive();
    if (!datagram) break;
    if (pre_session_stun(IceStream::Control, 1, *datagram)) continue;
    try {
      floor_packet(*datagram);
    } catch (const std::exception &error) {
      status_["floor_rejected_packets"] = status_.value("floor_rejected_packets", 0ULL) + 1;
      event("floor_rejected", {{"reason", error.what()}});
    }
  }
}

//------------------------------------------------------------------------------
// Helper: one pass of the run loop: SIP events (the wait ends early for a packet on a media socket, wake_sockets), the worker thread's results, due and scheduled tasks, control commands, floor and media packets,
// the MCVideo media and the periodic tick.
void Client::run_once() {
  const auto sockets = wake_sockets();
  sip_.poll(std::chrono::milliseconds(5), sockets);
  // The results of the worker thread (token grants) run as scheduled tasks.
  for (auto &task : handoff_.take()) pending_.push_back(std::move(task));
  for (auto due = timed_.begin(); due != timed_.end() && due->first <= monotonic_ms(); due = timed_.erase(due))
    pending_.push_back(std::move(due->second));
  auto tasks = std::move(pending_);
  pending_.clear();
  for (auto &fn : tasks) try {
      fn();
    } catch (const std::exception &error) {
      failure(error.what());
    }
  for (auto &line : control_.read()) try {
      command(line);
    } catch (const std::exception &error) {
      failure(error.what());
    }
  floor_poll();
  receive_live_audio();
  if (mcvideo_enabled()) receive_live_video();
  multicast_poll();
  mbms_poll();
  mcvideo_multicast_poll();
  // Again before the speech: a Floor Taken that arrived while the subchannels were served (joining one sends a SIP
  // request) names the SSRC of the speech behind it, which audio_packet would otherwise drop as unknown.
  floor_poll();
  for (int index = 0; index < 32; index++) {
    auto datagram = audio_.receive();
    if (!datagram) break;
    if (pre_session_stun(IceStream::Audio, 1, *datagram)) continue;
    try {
      audio_packet(*datagram);
    } catch (const std::exception &error) {
      status_["media_rejected_packets"] = status_.value("media_rejected_packets", 0ULL) + 1;
      event("media_rejected", {{"reason", error.what()}});
    }
  }
  if (mcvideo_enabled()) mcvideo_poll();
  pre_session_poll();
  try {
    tick();
  } catch (const std::exception &error) {
    stop_protected_call(error.what());
  }
}

} // namespace mcx
