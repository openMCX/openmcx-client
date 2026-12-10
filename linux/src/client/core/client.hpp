//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The OpenMCX MC client (mcx-client): an MCPTT client (TS 24.379) with its floor participant
// (TS 24.380), and as configured an MCData client (TS 24.282, TS 24.582) and an MCVideo client
// (TS 24.281, TS 24.581), their key management and protection (TS 33.180), location reporting
// (TS 24.379 clause 13.3, TS 24.545), group and configuration management (TS 24.481, TS 24.484).
//
// The class is declared here; its member functions are defined in the files of this directory,
// one per topic.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19), TS 24.282 V19.7.0 (Rel-19),
// TS 24.582 V19.0.0 (Rel-19), TS 24.281 V19.6.0 (Rel-19), TS 24.581 V19.2.0 (Rel-19), TS 26.281 V19.0.0 (Rel-19),
// TS 33.180 V19.4.0 (Rel-19), TS 24.481 V19.3.0 (Rel-19), TS 24.482 V19.1.0 (Rel-19), TS 24.484 V19.6.0 (Rel-19),
// TS 24.545, RFC 3891.
#pragma once

#include "activation.hpp"
#include "adhoc_refer.hpp"
#include "client_rules.hpp"
#include "handoff.hpp"
#include "transport_key_config.hpp"
#include "mcx/floor.hpp"
#include "mcx/group_dynamic_data.hpp"
#include "mcx/http.hpp"
#include "mcx/ice.hpp"
#include "mcx/ipconn.hpp"
#include "mcx/key_client.hpp"
#include "mcx/key_documents.hpp"
#include "mcx/location.hpp"
#include "mcx/mcdata.hpp"
#include "mcx/media.hpp"
#include "mcx/msrp.hpp"
#include "mcx/protocol.hpp"
#include "mcx/mbms.hpp"
#include "mcx/multicast.hpp"
#include "mcx/pre_established.hpp"
#include "mcx/protected_call.hpp"
#include "mcx/runtime.hpp"
#include "mcx/seal_location.hpp"
#include "mcx/transmission.hpp"
#include "mcx/video.hpp"
#include "mcx/warning.hpp"
#include "mcx/xml_security.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace mcx {
// Set by SIGINT and SIGTERM (core/main.cpp): the run loop ends.
inline volatile std::sig_atomic_t stopping = 0;

//------------------------------------------------------------------------------
// The SIGINT and SIGTERM handler (OpenMCX process control, not 3GPP): ends the run loop.
inline void stop_signal(int /*signal_number*/) { stopping = 1; }

//------------------------------------------------------------------------------
// TS 24.379 clause 7.2.1AA, TS 24.282 clause 7.2.1AA and TS 24.281 clause 7.2.1AA: the SIP engine as an MCPTT
// client uses it, registering the MCData and MCVideo services it is configured for.
inline SipConfig client_sip_config(const Json &cfg, bool disable_tls) {
  auto config = sip_config(cfg, disable_tls);
  // TS 33.180 clause 6.1.1 (TS 33.310 clauses 6.1.1 and 6.1a): the CRL file checks the SIP core's chain as it checks
  // the HTTPS servers' ("tls.crl_file", read again at each TLS handshake).
  config.tls.crl_file = crl_file(cfg);
  // TS 24.379 clause 6.2.3.1.1 step 5: the 200 (OK) to an incoming INVITE says refresher=uas.
  config.uas_refresher = true;
  // TS 24.379 clause 6.2.3.1.1 step 2 (automatic commencement; clause 6.2.3.1.2 for group calls, clauses 6.2.3.2.1
  // and 6.2.3.2.2 for the 200 (OK) in manual commencement) and clause 6.2.3.2.1 step 2 (the 180 (Ringing)): the
  // option tag "timer" in a Require header field of the answers to an initial INVITE. Steps 3 and 4 (the
  // g.3gpp.mcptt tag and the MCPTT ICSI in Contact) are the engine's service tags; step 5 (Session-Expires,
  // refresher=uas) its session timer with uas_refresher.
  config.invite_provisional_headers.push_back({"Require", "timer"});
  config.invite_success_headers.push_back({"Require", "timer"});
  // TS 24.379 clause 7.2.1AA and TS 24.282 clause 7.2.1AA: the REGISTER Contact names each service the
  // client uses, MCData with its SDS, FD and IPCONN services, and their ICSIs. registration_features, when set,
  // is the whole REGISTER Contact (SipEngine::register_account): other_services below then only adds MCVideo to the
  // Contact of responses, so the MCVideo tag is registered once.
  if (cfg.contains("mcdata")) {
    std::string icsis = url_encode(mcptt_icsi);
    for (const char *icsi : {mcdata::icsi, mcdata::sds_icsi, mcdata::fd_icsi, mcdata::ipconn_icsi})
      icsis += "," + url_encode(icsi);
    std::string tags = ";+g.3gpp.mcptt;+g.3gpp.mcdata.sds;+g.3gpp.mcdata.fd;+g.3gpp.mcdata.ipconn";
    if (cfg.contains("mcvideo")) {
      tags += std::string(";+") + mcvideo_service.feature_tag;
      icsis += std::string(",") + mcvideo_service.icsi_encoded;
    }
    config.registration_features = tags + ";+g.3gpp.icsi-ref=\"" + icsis + "\"";
  }
  // TS 24.281 clause 7.2.1AA: a client that also uses MCVideo registers its tag and ICSI.
  if (cfg.contains("mcvideo")) config.other_services.push_back(&mcvideo_service);
  // TS 24.229 clauses 5.1.1.2.1 c), 5.1.3.1 and 5.1.4.1: "The UE shall include the media feature tags defined in RFC
  // 3840 [62] and RFC 5688 [120] for all supported streaming media types". RFC 3840 section 10 ties each tag to an SDP
  // media type (RFC 4566 section 5.14): "audio" (section 10.1) for MCPTT speech, "application" (section 10.2) for the
  // floor control stream ("m=application ... udp MCPTT", TS 24.380 clause 12.1.1), the MCVideo transmission control
  // stream (TS 24.581) and the MCData IP connectivity stream (TS 24.282 clause 20.2.0a), and with MCVideo "video"
  // (section 10.5); written as base tags in a Contact (section 9: no "+", no "sip.", no value for TRUE). Not "control"
  // (the SDP media type "control" of RFC 2327, removed by RFC 4566 section 8.2.1). Not "+sip.message" for MCData's MSRP
  // (m=message): RFC 4569 defines it, which TS 24.229 does not cite (Known limitations "Media feature tags").
  config.media_feature_tags = cfg.contains("mcvideo") ? ";audio;video;application" : ";audio;application";
  // TS 24.229 clause 5.1.3.1: "Upon generating an initial INVITE request, the UE shall include the Accept header field
  // with "application/sdp", the MIME type associated with the 3GPP IM CN subsystem XML body (see subclause 7.6.1) and
  // any other MIME type the UE is willing and capable to accept": the multipart bodies of the MC services' answers and
  // the info bodies of the services this client uses. An INVITE that names its own Accept keeps it.
  config.invite_accept =
      "application/sdp, application/3gpp-ims+xml, multipart/mixed, application/vnd.3gpp.mcptt-info+xml";
  if (cfg.contains("mcvideo")) config.invite_accept += ", application/vnd.3gpp.mcvideo-info+xml";
  if (cfg.contains("mcdata")) config.invite_accept += ", application/vnd.3gpp.mcdata-info+xml";
  // sip.access_network_info (off by default), for a test system: the P-Access-Network-Info header field value the
  // client inserts (SipConfig::access_network_info). TS 24.229 clause 5.1.2A.1.1 asks for it "if available to the UE
  // (as defined in the access technology specific annexes)", which no annex defines for plain IP or a VPN; the ETSI
  // test suite for TS 37.579 expects it in every request, the initial REGISTER included: its reading, not a 3GPP rule
  // (Known limitations "P-Access-Network-Info").
  if (const auto sip = cfg.value("sip", Json::object()); sip.contains("access_network_info")) {
    if (!sip.at("access_network_info").is_string() || sip.at("access_network_info").get<std::string>().empty())
      throw std::runtime_error("sip.access_network_info must be a non-empty string");
    config.access_network_info = sip.at("access_network_info").get<std::string>();
  }

  // sip.auth "aka" (TS 33.203): the ISIM keeps its sequence numbers (TS 33.102 annex C.2) next to the status file
  // unless sip.isim.sqn_file names another file.
  if (config.aka.enabled && config.aka.sqn_file.empty())
    config.aka.sqn_file =
        (std::filesystem::path(cfg.value("status_file", std::string("."))).parent_path() / "isim-sqn.json").string();

  // sip.outbound: RFC 5626, the SIP core reaches this client over its registration's connection, its instance being
  // the MC client ID (TS 24.379 clause 4.10), as the Android client does (a client behind NAT, or on the server's
  // computer). Off by default: a plain Contact the core connects to.
  if (cfg.at("sip").value("outbound", false)) config.outbound_instance = cfg.at("mcptt").at("client_id");
  return config;
}

//------------------------------------------------------------------------------
// Lab use only: append a PCK to the file MCX_PCK_KEYLOGFILE names (core/client.cpp).
void keylog_pck(const keying::KeyMessage &key, const std::string &user);

// The MC client: one MCPTT client with, as configured, its MCData and MCVideo clients (see the file header).
class Client {
  Json cfg_, status_;
  HttpClient http_;
  // IdMS (sign-in, code exchange, refresh): the configured CA and the system's, for an external IdMS (Keycloak, for
  // example) with a certificate of a public CA (HttpTrust::configured_and_system); the other common services the
  // configured CA only.
  HttpClient idms_http_;
  // KMS (key management client): direct, also with a home HTTP proxy, unless security.kms_via_proxy. TS 24.482 annex
  // A.2.1.2 sends every request but the IdMS's through the proxy, TS 33.180 clause 5.3.2 lets a KMS be used without
  // it, and no configuration item tells the UE which applies (spec conflict, Known limitations). security.kms_via_proxy
  // (false by default) sends the KMS requests through the proxy, as the ETSI test system for TS 37.579 expects (the
  // test suite's reading; maintainer decision 2026-11-03, a labelled exception to rule 7), with each MC service user's
  // TrK required: clause 5.3.2, "If the KMS does connect to and employ the use of the HTTP proxy, then for public
  // safety users the TrK shall be used as defined in clause 9.3.3".
  HttpClient kms_http_;
  Control control_;
  SipEngine sip_;
  std::unique_ptr<KeyClient> keys_;
  ProtectedCall protection_;
  std::string csk_upload_, key_subscription_;
  std::map<std::string, std::string> key_subscriptions_;
  // When the GKTP subscription is refreshed in its dialog (Unix seconds; 0: none due), key_refresh_time.
  std::int64_t key_refresh_at_ = 0;

  // The Expires of the xcap-diff subscriptions (RFC 5875; TS 24.481 clause 6.3.13.2.1 and TS 24.484 clause
  // 6.3.13.2.2 send the SUBSCRIBE "according to ... IETF RFC 5875" and set no value). RFC 5875 section 4.5: "The
  // default expiration time for subscriptions within this package is 3600 seconds"; RFC 6665 section 3.1.1 lets the
  // subscriber ask for another duration, so the values are local policy: subscriptions.group_documents_expires_s
  // (600 s by default), subscriptions.configuration_documents_expires_s and subscriptions.group_keys_expires_s (the
  // GKTP subscriptions; 3600 s each by default).
  unsigned subscription_expires(const char *key, unsigned fallback) const {
    const auto block = cfg_.find("subscriptions");
    if (block == cfg_.end()) return fallback;
    const auto value = block->find(key);
    if (value == block->end()) return fallback;
    if (!value->is_number_unsigned() || value->get<std::uint64_t>() > 4294967295ULL)
      throw std::invalid_argument(std::string("subscriptions.") + key + " must be 0 to 4294967295");
    return value->get<unsigned>();
  }

  unsigned group_documents_expires_s() const { return subscription_expires("group_documents_expires_s", 600); }

  unsigned configuration_documents_expires_s() const {
    return subscription_expires("configuration_documents_expires_s", 3600);
  }

  unsigned key_subscription_expires_s() const { return subscription_expires("group_keys_expires_s", 3600); }

  // ---- Protected calls and private call keys (core/protected_call.cpp) ----
  bool protected_media() const { return cfg_.value("security", Json::object()).value("protect_media", false); }

  bool protected_floor() const { return cfg_.value("security", Json::object()).value("protect_floor", false); }

  // mcptt.documents_on_notify: the MCPTT documents are read on the subscription NOTIFYs only (sign_in_documents).
  bool documents_on_notify() const {
    const auto &mcptt = cfg_.value("mcptt", Json::object());
    return mcptt.value("documents_on_notify", false) && mcptt.value("subscribe_configuration", true) &&
           !mcptt.value("group_from_profile", false);
  }

  bool private_media() const { return call_type_ == "private" || call_type_ == "ambient"; }

  // A private call without floor control (TS 24.379 clause 11.1.2): the SDP has no
  // m=application, both parties speak at once and no floor message is exchanged.
  // No floor control in the call: no media plane control channel (TS 24.379 clause 11.1.2), or one with
  // "mc_no_floor_ctrl" (TS 24.380 clauses 14.2.6, 14.3.7).
  // The end of the received media's rendering (reported "media_rendering" off), and a floor participant state's name.
  void media_rendering_ended();
  static const char *floor_state_name(FloorParticipantState state);
  bool no_floor() const { return local_.control == MediaControl::none || local_.no_floor_control; }

  // TS 24.380 clauses 14.2.7, 14.3.8 and 8.2 (client_rules::floor_ssrc_to_send, floor_ssrc_received): the SSRC of
  // the floor control messages this client sends in the call, and whether a received one's SSRC is this call's.
  // Multiplexed only when the server's SDP has "mc_floor_ssrc" and this client supports multiplexing (remote_ holds
  // the negotiated one, negotiated_media).
  std::uint32_t floor_ssrc_to_send() const {
    return client_rules::floor_ssrc_to_send(local_.floor_ssrc, remote_ ? remote_->floor_ssrc : 0);
  }
  bool floor_ssrc_received(std::uint32_t ssrc) const {
    return client_rules::floor_ssrc_received(ssrc, local_.floor_ssrc, remote_ ? remote_->floor_ssrc : 0);
  }
  // TS 24.379 clause 6.2.10: whether this MCPTT client supports multiplexing, mcptt.multiplex_support (default
  // true: its offers have "mc_floor_ssrc"). A capability of the client, not of the MCPTT user profile (TS 24.484 has
  // none).
  bool multiplex_supported() const { return cfg_.at("mcptt").value("multiplex_support", true); }
  // TS 24.380 clause 14.2.7: this client's media in an SDP offer (an INVITE, a re-INVITE): "mc_floor_ssrc" only when
  // multiplexing is supported (client_rules::offer_floor_ssrc). local_.floor_ssrc stays the SSRC this client sends
  // with when the session is not multiplexed (floor_ssrc_to_send).
  MediaDescription offer_media() const {
    auto offer = local_;
    offer.floor_ssrc = client_rules::offer_floor_ssrc(local_.floor_ssrc, multiplex_supported());
    return offer;
  }
  // TS 24.380 clause 14.3: this client's media in its answer to [offer], its fmtp parameters item by item
  // (client_rules::answer_floor_parameters): "mc_queueing" when queueing is supported (mcptt.floor_queue), the offer's
  // "mc_priority", "mc_floor_ssrc" only when the offer had it and multiplexing is supported; no "mc_granted",
  // "mc_implicit_request" or "mc_ssrc". local_.floor_ssrc stays the SSRC this client sends with.
  MediaDescription answer_media(const MediaDescription &offer) const {
    auto answer = local_;
    const auto parameters = client_rules::answer_floor_parameters(
        offer.control != MediaControl::none && local_.control != MediaControl::none, local_.floor_ssrc,
        cfg_.at("mcptt").value("floor_queue", false), local_.no_floor_control, offer.floor_ssrc, offer.floor_priority,
        multiplex_supported());
    answer.floor_ssrc = parameters.floor_ssrc;
    answer.queueing = parameters.queueing;
    answer.floor_priority = parameters.floor_priority;
    answer.granted = answer.implicit_request = false;
    answer.granted_audio_ssrc = 0;
    return answer;
  }

  // A private or ambient listening call is protected by its PCK, a group call by the GMK.
  bool media_key_ready() const { return private_media() ? protection_.private_ready() : protection_.group_ready(); }

  // RFC 7714 section 8.4: every SSRC this client gives a stream of its own (floor or transmission control, audio,
  // video) is new to the history of its MCPTT and MCVideo keys (ProtectedCall::issue_ssrc), so that no SRTP or SRTCP
  // stream under a shared master key (the CSK, a GMK) starts again with an SSRC issued before. Hides mcx::random_ssrc
  // in the member functions. Nor is it one negotiated for a call kept that has carried no packet yet, so has no
  // context (mcptt_floor_streams, mcvideo_floor_streams): RFC 7714 section 9.1 forms the SRTCP IV from the SSRC and
  // the index, so a new stream of this client on it would repeat the IVs of the other direction under the CSK.
  std::uint32_t random_ssrc() {
    auto reserved = mcptt_floor_streams();
    reserved.merge(mcvideo_floor_streams());
    std::uint32_t ssrc;
    do ssrc = mcx::random_ssrc();
    while (protection_.ssrc_taken(ssrc) || mcvideo_protection_.ssrc_taken(ssrc) || reserved.contains(ssrc));
    protection_.record_ssrc(ssrc);
    mcvideo_protection_.record_ssrc(ssrc);
    return ssrc;
  }

  // The floor control streams of the MCPTT calls kept, both directions (client_rules::call_floor_ssrcs): the call
  // under way and, during an announced transfer, the transferred user's call held (held_, TS 24.379 clause
  // 11.1.8.2.2), which goes on when it is resumed. They continue under a new CSK (csk_key_download).
  std::set<std::uint32_t> mcptt_floor_streams() const {
    auto ssrcs = client_rules::call_floor_ssrcs(local_.floor_ssrc,
                                                remote_ ? std::optional(remote_->floor_ssrc) : std::nullopt);
    if (held_)
      ssrcs.merge(client_rules::call_floor_ssrcs(
          held_->local.floor_ssrc, held_->remote ? std::optional(held_->remote->floor_ssrc) : std::nullopt));
    return ssrcs;
  }

  // The transmission control streams of the MCVideo call, both directions; none without a call.
  std::set<std::uint32_t> mcvideo_floor_streams() const {
    if (!mcvideo_call_) return {};
    return client_rules::call_floor_ssrcs(mcvideo_call_->local.floor_ssrc,
                                          mcvideo_call_->remote ? std::optional(mcvideo_call_->remote->floor_ssrc)
                                                                : std::nullopt);
  }

  // The PCK of each private call dialog (TS 33.180 clause 5.6), removed when the dialog ends.
  std::map<std::string, std::uint32_t> private_keys_;
  // A first-to-answer caller receives the PCK in the SDP answer (TS 33.180 clause 7.2.4).
  bool awaiting_answer_key_ = false;
  std::vector<std::string> answer_key_senders_;
  // Warning 136 as TS 24.379 table 4.4.2-2 and TS 24.281 table 4.4.2-2 spell it ("MIKEY-SAKKE"; the <release-reason>
  // value of annex F.1 keeps the schema's "MIKEY-SAKE").
  static constexpr const char *mikey_failed = "399 mcx \"136 authentication of the MIKEY-SAKKE I_MESSAGE failed\"";
  // TS 24.379 clauses 11.1.1.2.1.2 2) and 11.1.6.2.1.2 2) a) i): the warning text of table 4.4.2-2 with which a client
  // busy in another call (one private call at a time: <MaxCall> reached, step 1) a)) rejects a private, first-to-answer
  // or ambient listening INVITE: 124, the maximum number of private calls reached.
  static constexpr const char *busy_warning = "399 mcx \"124 maximum number of private calls reached\"";
  // TS 24.379 clause 17.2.2.1.2 1) c), 2) (clause 17.2.2.2.2 over the pre-established session): an ad hoc group call
  // invitation rejected for its content is answered with "an appropriate reject code [...] and warning texts as
  // specified in clause 4.4.2": 150 for an MCPTT-Info that names no ad hoc group, the user itself as the caller, or
  // both the emergency and the imminent peril indications; 100 with the reason when the media cannot be protected (no
  // security information for the <preconfigured-group-id>, step 7)).
  static constexpr const char *adhoc_invalid_warning =
      "399 mcx \"150 invalid combinations of data received in MIME body\"";
  // Clause 17.2.2.1.2 1) a), 2): an ad hoc group call invitation to a client busy in another call (it has not "enough
  // resources to handle the call"), the group call limit of one: 486 with warning 103.
  static constexpr const char *adhoc_busy_warning = "399 mcx \"103 maximum simultaneous MCPTT group calls reached\"";
  static constexpr const char *adhoc_security_warning =
      "399 mcx \"100 function not allowed due to no security information for the preconfigured group\"";

  std::optional<keying::KeyMessage> offer_private_key(const std::string &target);

  void bind_private_key(const std::optional<keying::KeyMessage> &key, bool initiator);

  keying::KeyMessage accept_private_key(const std::string &encoded, const std::string &expected_sender);

  bool answer_private_key(const MediaDescription &media);

  std::string gms_identity() const { return cfg_.at("security").at("gms_uri"); }
  // TS 24.484 clause 6.3.13.2.2 step b) 2): the configuration SUBSCRIBE goes to "the configured public service identity
  // for performing subscription proxy function of the CMS", for which no configuration item is defined (spec gap,
  // Known limitations "CMS subscription proxy PSI"): cms.subscription_psi, by default the MCPTT server's PSI (the
  // form used so far). The option follows the ETSI test system for TS 37.579, which names such a PSI (the test
  // suite's reading; maintainer decision 2026-11-03, a labelled exception to rule 7).
  std::string cms_subscription_psi() const {
    const auto cms = cfg_.value("cms", Json::object());
    if (!cms.contains("subscription_psi")) return service();
    const auto psi = cms.at("subscription_psi").get<std::string>();
    if (!psi.starts_with("sip:") || psi.find_first_of("\r\n<> ") != std::string::npos)
      throw std::runtime_error("cms.subscription_psi must be a SIP URI");
    return psi;
  }
  // TS 24.229 clause 5.1.1.3: the default public user identity, the configured SIP identity.
  std::string sip_identity() const { return cfg_.at("sip").at("identity"); }
  // TS 24.481 clause 6.3.13.2.1 step b: "the configured public service identity for performing subscription proxy
  // function of the GMS" (TS 24.483 clause 8.2.9 GMSURI, the <GMS-URI> of TS 24.484 clause 7.2.2.1 item 4):
  // gms.subscription_psi. Not configured: the subscription is refused here (throws), never sent to another PSI.
  std::string gms_subscription_psi() const {
    const auto gms = cfg_.value("gms", Json::object());
    if (!gms.contains("subscription_psi"))
      throw std::runtime_error("gms.subscription_psi (the GMS-URI) is not configured");
    return gms.at("subscription_psi").get<std::string>();
  }

  std::string xcap_root() const;

  void subscribe_keys();

  // TS 24.481 clause 6.3.13.2.1 and RFC 6665 section 4.1.2.2: the GKTP subscription refreshed by a re-SUBSCRIBE in its
  // dialog (the MCVideo one when mcvideo).
  void refresh_key_subscription(bool mcvideo);

  // TS 33.180 clauses 7.3.4, 7.3.5, 7.3.11 and 7.3.12: the group whose GMK keys a call on the group: the
  // preconfigured group of a regroup this client was told of (TS 24.379 clause 16), else the group itself.
  std::string key_group_of(const std::string &group) const;
  // TS 24.380 clause 13.3.3 item 2. A): the group whose GMK keys the media of a call on call_group: key_group_of,
  // except that a constituent MCPTT group of a temporary MCPTT group (its document's <on-network-regrouped>,
  // mcptt_temporary_of_) takes the temporary group's GMK when this client holds it; item 1. A) otherwise.
  std::string call_key_group_of(const std::string &call_group) const;

  // TS 33.180 clause 5.7 and annex E.6: the newest usable GMK whose MC group IDs include the group; throws if none.
  keying::KeyMessage gmk_for(const std::string &group) const;

  // The GMK of the group of a call (key_group_of) selected for the call's media; false when this client holds none.
  bool select_call_key(const std::string &call_group);

  // At the end of a call on another group: the selected group's GMK keys the media again.
  void restore_group_key();

  // TS 33.180 clauses 7.3.4 and 7.3.5 ("the GMK associated to the broadcast group"): the broadcast groups of the
  // hierarchy calls this client was invited to without holding their GMK. The client learns of such a group only from
  // the invitation (<mcptt-calling-group-id>, with its selected group in <associated-group-id>); the GMK is then
  // obtained through a GKTP subscription (TS 24.481 clause 6.3.13.2.1, update_key_subscriptions), kept for later calls
  // on the group. At most 16 groups.
  std::set<std::string> broadcast_key_groups_;
  // A broadcast hierarchy call invited before its broadcast group's GMK is held: answered 183 (Session Progress) at
  // once and taken again (incoming_group) when the key is installed; refused with 488 when the GKTP subscription is
  // refused or ended, or after broadcast_key_wait_ms.
  struct CallKeyWait {
    std::string key_group;
    SipMessage invite;
    std::int64_t deadline_ms = 0;
  };
  static constexpr std::int64_t broadcast_key_wait_ms = 10000;
  std::optional<CallKeyWait> call_key_wait_;
  // Starts the wait for the broadcast group's GMK; false when it cannot be asked for (the 488 of incoming_group).
  bool await_broadcast_key(const SipMessage &message, const std::string &broadcast_group);
  // The waiting call's key installed (or not: refused subscription; key_group empty: from tick, past the deadline).
  void call_key_wait_done(const std::string &key_group, bool installed);

  // TS 24.481 clause 6.3.13.2.1: one GKTP subscription for each further group whose GMK this client needs besides
  // the selected group's: the monitored groups and the preconfigured groups of the regroups it was told of. New ones
  // are subscribed, those no longer needed end (RFC 6665 section 4.1.2.3).
  void update_key_subscriptions();

  // The further GKTP subscriptions (update_key_subscriptions): group -> dialog, and when each dialog is refreshed
  // (Unix seconds; 0: none due, key_refresh_time).
  std::map<std::string, std::string> extra_key_subscriptions_;
  std::map<std::string, std::int64_t> extra_key_refresh_at_;

  // RFC 6665 section 4.1.2.2: a further GKTP subscription refreshed in its dialog; a failed refresh subscribes again.
  void refresh_extra_key_subscription(const std::string &dialog);

  // RFC 6665 section 4.1.2.1: when to refresh a GKTP subscription after its 2xx (Unix seconds).
  std::int64_t key_refresh_time(const SipResponse &response) const;

  // granted: told whether the subscription was granted (TS 24.379 clause 10.1.4.2.2 step 1 b), group_selection.cpp).
  void subscribe_affiliation(bool initial, std::function<void(bool)> granted = {});

  void refresh_affiliation_subscription(bool mcvideo);

  void subscription_granted(const SipResponse &response, std::int64_t &expires, std::int64_t &refresh_at) const;

  void transmit_floor(const FloorPacket &packet);

  void stop_protected_call(const std::string &reason);

  MediaDescription local_;
  std::optional<MediaDescription> remote_;
  UdpSocket audio_, floor_;
  // The sockets whose readability ends the run loop's SIP wait (client.cpp).
  std::vector<int> wake_sockets() const;
  // Live audio for the dispatcher (media.live, mcptt/live_audio.cpp; off unless configured): "ptt live" transmits
  // 16 kHz 16-bit mono PCM that arrives on a local UDP port, and every received frame is sent as PCM to another
  // local port; the dispatcher's web service bridges both to the browser. Without media.live the client behaves as
  // before.
  std::unique_ptr<UdpSocket> live_;
  std::deque<std::int16_t> live_in_;
  bool live_talk_ = false;
  std::string live_host_;
  std::uint16_t live_port_ = 0;

  // Received talk bursts for an agent (media.speech_dir, mcptt/speech_capture.cpp; off unless configured): the
  // speech of each received talk burst, written as a WAV file and reported (speech_received) when the burst ends.
  struct SpeechBurst {
    std::uint32_t ssrc = 0;
    std::string from;
    std::vector<std::int16_t> pcm;
    std::uint64_t last = 0; // when its last frame arrived
  };

  std::optional<SpeechBurst> speech_;
  AmrWbCodec codec_;
  FloorSequenceTracker floor_sequence_;
  FloorParticipantTimers floor_timers_;
  std::deque<std::function<void()>> pending_;
  std::string token_, dialog_, subscription_, auth_etag_, affiliation_etag_, wav_path_, session_uri_,
      conference_subscription_;
  // The group of the conference event subscription (its <mcptt-request-uri>, repeated when it is ended).
  std::string conference_group_;
  std::optional<std::uint32_t> conference_version_;
  // RFC 4575: the participants of the conference notifications (MCPTT ID -> endpoint status), a partial notification
  // applied on top of them.
  std::map<std::string, std::string> conference_members_;
  std::uint64_t conference_generation_ = 0;
  std::map<std::string, std::string> retired_conferences_;
  std::optional<SipResponse> pending_answer_;
  std::int64_t expires_ = 0, subscription_expires_ = 0, subscription_refresh_at_ = 0;
  std::int64_t mcvideo_subscription_expires_ = 0, mcvideo_subscription_refresh_at_ = 0;
  unsigned token_renewals_ = 0;
  std::uint64_t next_audio_ = 0, last_save_ = 0;
  std::vector<std::int16_t> transmit_, received_;
  // Received audio not yet written to received_wav (save_audio writes it only then).
  bool received_unsaved_ = false;
  // The last floor control message received, for the floor_lost event (TS 24.380 table 8.2.2.1-1).
  std::string last_floor_message_;
  size_t transmit_offset_ = 0;
  std::uint16_t sequence_ = 0;
  std::uint32_t timestamp_ = 0, audio_ssrc_ = 0, receive_ssrc_ = 0;
  // TS 24.380 clauses 8.2.9 and 6.2.4.5.8: the granted users whose media this client receives in a multi-talker
  // group call (Floor Taken with the I-bit: List of Granted Users, List of SSRCs, List of Functional Aliases, List of
  // Locations) or a dual floor (Floor Taken with the G-bit: the overriding talker next to the overridden one). Each
  // talker's audio is decoded with its own decoder and mixed (mcptt/live_audio.cpp); status "talkers".
  struct Talker {
    std::string user, functional_alias;
    std::uint32_t ssrc = 0;
    Json location;
    std::uint64_t packets = 0;
    std::unique_ptr<AmrWbCodec> codec;
    std::deque<std::vector<std::int16_t>> frames;
  };
  std::vector<Talker> talkers_;
  // TS 24.380 clauses 6.2.4.3.8 and 6.2.4.3.9: the user asked the server to stop the unicast media (status
  // "media_flow" "stopped"), or to resume it ("flowing").
  bool media_flow_stopped_ = false;
  // TS 24.379 clause 11.1.9.2.1: of the incoming private call this client may forward, the <mcptt-request-uri> (the
  // <forwarded-by-mcptt-id>, step 2) d) i) E)) and the <forwarding-other-list> entries (step 1A).
  std::string incoming_request_uri_;
  std::vector<std::string> incoming_forwarding_others_;
  // TS 24.380 clause 6.2.4.5.8 step 1b: "an indication that the participant is overridden without revoke".
  bool floor_overridden_ = false;
  // TS 24.380 clause 6.2.4.4.2 step 4: "an indication that the participant is overriding without revoke", stored on a
  // Floor Granted with the G-bit; removed by clauses 6.2.4.5.3 step 2 and 6.2.4.5.7 step 1b.
  bool floor_overriding_ = false;
  // TS 24.380 clause 6.2.4.5.3 step 1c: the Floor Granted included the G-bit (Dual floor); and whether the Floor
  // Release being sent carries it (client_rules::release_dual_floor, read by floor_message).
  bool granted_dual_ = false, release_dual_ = false;
  bool talking_ = false, requesting_ = false, registered_ = false, authorized_ = false, affiliated_ = false,
       desired_affiliation_ = true;
  bool emergency_ = false, imminent_ = false, priority_pending_ = false;
  // Current call type ("prearranged", "broadcast", "chat", "adhoc" or "private") and, for a private call, the peer MCPTT ID.
  std::string call_type_, private_peer_;
  // A private call set up as a first-to-answer call (TS 24.379 clause 11.1.1).
  bool first_to_answer_ = false;
  // Emergency private call states (TS 24.379 clause 6.2.8.3): MEPC (emergency
  // private call, annex G.11), MEPP (emergency private priority of this call, annex G.10)
  // and MPEA (private emergency alert, annex G.12), each held as its state number.
  int mepc_ = 1, mepp_ = 1, mpea_ = 1;
  // TS 24.379 annex G.1: the MCPTT emergency state (MES) of this client, set by originating an emergency group or
  // private call or an emergency alert, cleared by the user's cancellation of them.
  bool emergency_state_ = false;
  // TS 24.379 clause 18.1.1: this user's last emergency remote floor request trigger (sent) and the last received.
  Json remote_floor_ = {{"sent", nullptr}, {"received", nullptr}};
  // TS 24.380 clause 6.2.4.3.5: a floor priority for the next Floor Request in place of the configured one (the
  // emergency priority of a triggered request, clause 18.1.1.2 6)).
  std::optional<std::uint8_t> next_floor_priority_;
  // TS 24.380 clause 14.2.4: the INVITE of the call being set up offered "mc_granted".
  bool granted_offered_ = false;
  // TS 24.379 clause 11.1.1.2.1.2 step 3b: MEPP saved when invited to an emergency first-to-answer
  // call, restored if this client is cancelled or released as not selected.
  std::optional<int> saved_mepp_;
  bool fta_not_selected_ = false;
  // Ad hoc group call priority learned at setup: "normal", "emergency" or "imminent".
  std::string adhoc_priority_ = "normal";
  // TS 24.379 annex G.14 to G.18: the priority ad hoc group call states of this client's own ad hoc call (MEAGC, MEAG,
  // MIAGC, MIAG), set by clauses 6.2.8.1.21, 6.2.8.1.22, 6.2.8.1.23, 6.2.8.1.25, 6.2.8.1.26 and 6.2.8.1.27.
  client_rules::AdhocPriorityStates adhoc_states_;
  // TS 24.379 clauses 17.1, 17.2.2.1.1 (2xx step 3) and 17.2.2.1.2 step 7: the preconfigured groups whose security
  // related information (GMK, TS 33.180 clause 5.7) protects ad hoc group calls: those configured
  // (mcptt.adhoc_security_groups) and those named by a <preconfigured-group-id>; their GMKs are subscribed to
  // (update_key_subscriptions). adhoc_security_group_: the one of the ad hoc call in progress.
  std::set<std::string> adhoc_security_groups_;
  std::string adhoc_security_group_;
  // TS 24.379 clause 17.2.2.2.1 (2xx steps 1, 2) with clause 17.3.2.2.1 (2xx steps 1 to 3): over the pre-established
  // session, the participating function sends the Connect (the media plane) before the REFER's 200 (OK), which names
  // the <preconfigured-group-id>. adhoc_setup_: this client's ad hoc REFER (setup or rejoin) waiting for its Connect
  // and its 2xx (client_rules::AdhocPreSessionSetup); the security check (adhoc_pre_session_security) follows the
  // later of the two.
  std::optional<client_rules::AdhocPreSessionSetup> adhoc_setup_;
  void adhoc_pre_session_security();
  // TS 24.379 clause 17.2.2.2.1 2xx step 2): the GMK of the received <preconfigured-group-id>'s group.
  void adhoc_pre_session_key(const std::string &received);

  bool use_adhoc_security(const std::string &preconfigured);

  // TS 24.379 clause 17.2.7.1: the ad hoc group call redirections notified ({group, partner_id, primary_id, in_call}).
  Json adhoc_redirections_ = Json::array();
  // TS 24.379 clause 17.2.6.1.1 step 1: the participant criteria of the ad hoc call this client originated (or last
  // set), sent again with a change of its participant list.
  std::string adhoc_criteria_;
  bool adhoc_broadcast_ = false;
  // Functional aliases (TS 24.379 clause 9A): the alias presented on outgoing calls,
  // the last status-change request, and the alias a redirected call was made to.
  std::string functional_alias_, pending_called_alias_, mode_for_redirect_ = "auto";
  // The application priority the MCPTT user requested (TS 24.379 clauses 10.1.1.2.1.1 14) f), 10.1.2.2.2.1 3) c) ii)
  // E), 17.2.2.2.1 12) c) ii) and the like): sent as <user-requested-priority> in the MCPTT-Info of the requests those
  // clauses name; none: no request. mcptt.user_requested_priority at start, then the "app-priority" command.
  std::optional<unsigned> app_priority_;
  // Helper: `info` with this user's <user-requested-priority>, if one is requested (the clauses above).
  void request_app_priority(McpttInfo &info) const { info.user_requested_priority = app_priority_; }
  std::vector<std::string> requested_aliases_;
  // TS 24.379 clause 9A.2.1.3: the subscription to this user's functional alias status (its dialog, set up before
  // the first status change, clause 9A.2.1.1), whether it was answered, the status changes waiting for that answer,
  // the aliases the last NOTIFY listed active and those it offered for take-over, and the aliases the user asked to
  // take over before they were offered. Every PUBLISH lists the whole set wanted active (clause 9A.2.1.2 step 6 a):
  // aliases_wanted_ is the last one sent, the base of the next change until the NOTIFY of alias_publish_open_
  // (its p-id-fa) says what became of it; then the base is standing_aliases_, those the last NOTIFY lists "activated"
  // or "activating" (one listed "deactivating" is given up: listing it again activates it, clause 9A.2.2.2.3 step 12 a).
  std::string alias_status_dialog_;
  bool alias_status_answered_ = false;
  std::vector<std::string> pending_alias_commands_;
  std::set<std::string> active_aliases_, takeover_possible_aliases_, takeover_wanted_, aliases_wanted_,
      standing_aliases_;
  std::string alias_publish_open_;
  // TS 24.379 clause 9A.2.1.3 step 2a: the subscriptions to the users of a functional alias, dialog -> alias, and the
  // users each alias's last NOTIFY listed (status alias_users; the last answer in alias_follow_result).
  std::map<std::string, std::string> alias_user_dialogs_;
  Json alias_users_ = Json::object();
  // TS 24.379 clauses 9A.4.2.1.2 and 9A.4.2.1.3: the binding requests sent (status alias_binding_result).
  unsigned alias_binding_requests_ = 0;

  void alias_binding(bool bind, const std::string &alias, const std::vector<std::string> &groups);
  // Private call call-back entries (TS 24.379 clause 11.1.5, tables G.13-1 and G.13-2): requesting
  // side MCPTT ID -> "PCCB-I2/3/4" state, target side MCPTT ID -> request data.
  Json pccb_requesting_ = Json::object(), pccb_target_ = Json::object();

  //------------------------------------------------------------------------------
  // TS 24.379 clauses 11.1.7.2.2, 11.1.8.2.2 and 11.1.9.2.2: a private call placed for a remotely initiated
  // call, transfer or forwarding request; its outcome is reported back.
  struct ServiceFollowup {
    std::string kind, requester, target;
    bool reported = false;
    // The follow-up's own call has been placed: until then, the end of another call (the one in progress when the
    // request came, e.g. the call whose forwarding it is) is not its outcome.
    bool placed = false;
    // A remotely initiated group call's <ric-app-level-priority>, for the call placed again (TS 24.379 clause
    // 10.1.1.2.1.1 p5 4)).
    std::string priority;
  };

  std::optional<ServiceFollowup> followup_;

  //------------------------------------------------------------------------------
  // Ambient listening call (TS 24.379 clause 11.1.6.2): the cached ambient listening
  // type and client role, the peer, whether the server accepts our BYE (annex D.3
  // Feature-Caps), whether a null alert was received, and the release reason.
  struct AmbientCall {
    std::string dialog, type, role, peer;
    bool release_allowed = false, null_alert = false;
    std::string release_reason;
  };

  std::optional<AmbientCall> ambient_;
  Json last_ambient_ = nullptr;
  std::string ambient_source_;

  // ---- Implicit floor request (TS 24.379 clause 6.4, TS 24.380 clauses 6.2.4.2.2 and 14) ----
  // TS 24.380 clause 14.2.5: outside ambient listening, whether a call's INVITE is an implicit floor request "is an
  // implementation option": the call command's "implicit[=<WAV>]" or "no-implicit", or else
  // mcptt.implicit_floor_request (default false); the speech sent once the floor is granted is that WAV or
  // mcptt.implicit_wav.
  struct ImplicitChoice {
    bool requested = false;
    std::string wav;
  };

  std::optional<ImplicitChoice> next_implicit_;
  // The choice of the last private call, for its new INVITE after a 300 or a KMS redirect.
  ImplicitChoice redirect_implicit_;
  // The INVITE of the call being set up offered "mc_implicit_request" as this client's own floor request. local_
  // keeps it only for that INVITE, so that no later offer carries it (TS 24.380 clause 14.5). Cleared once the
  // 200 (OK) is handled (implicit_floor_answered).
  bool implicit_offered_ = false;
  // The dialog of the call being set up is confirmed: its 200 (OK) arrived.
  bool call_answered_ = false;
  // TS 24.380 clause 6.2.4.2.2 step 2: the floor control messages received before the 200 (OK) of a call offered
  // with an implicit floor request, handled once the request is accepted (step 4c).
  std::vector<Datagram> early_floor_;

  // The call command's implicit floor request choice, taken off its end (command()).
  std::string take_implicit_choice(const std::string &cmd);
  // The choice for the call being set up (consumed): the command's or the configured one.
  ImplicitChoice implicit_choice();
  // Sends the INVITE (invite) of a call with or without the implicit floor request (TS 24.379 clause 6.4); own:
  // the request is this client's floor request (false for a remotely initiated ambient listening call).
  void invite_with_implicit(bool implicit, bool own, const std::function<void()> &invite);
  // The talk burst of an implicit floor request: its WAV, sent once the floor is granted.
  void prepare_implicit_speech(const ImplicitChoice &choice);
  // TS 24.380 clause 6.2.4.2.2 steps 2 to 4: the 200 (OK) of a call offered with an implicit floor request.
  void implicit_floor_answered();

  // ---- Ambient listening and suspended calls (mcptt/call_suspension.cpp) ----
  bool ambient_listened_to() const { return ambient_ && ambient_->role == "listened-to"; }

  // This client is being listened to on its current dialog. TS 24.379 clause 11.1.6.2.0: its
  // user is given no indication of the call, so it presents as idle.
  void floor_event(std::string_view kind, const Json &detail = Json::object());
  bool ambient_hidden() const { return ambient_listened_to() && !dialog_.empty() && dialog_ == ambient_->dialog; }

  std::vector<std::int16_t> ambient_audio() const;

  //------------------------------------------------------------------------------
  // TS 24.379 clauses 11.1.6.2 and 11.1.8.2.3: a call's state, kept while the client places another call: a
  // listened-to client's ambient call, or a private call on hold for an announced transfer.
  struct CallSnapshot {
    MediaDescription local;
    std::optional<MediaDescription> remote;
    FloorParticipantTimers floor_timers;
    FloorSequenceTracker floor_sequence;
    std::vector<std::int16_t> transmit;
    size_t transmit_offset;
    std::uint32_t audio_ssrc, receive_ssrc;
    bool talking, requesting, first_to_answer;
    std::string dialog, call_type, call_group, private_peer, adhoc_priority;
    int mepc, mepp, mpea;
    Json call_state;
    // The call's session identity (TS 24.379 clause 11.1.1.2.1.1), which another call in between replaces.
    std::string session_uri;
  };

  // Idle for placing a call: a hidden ambient listening dialog does not count.
  bool call_idle() const { return dialog_.empty() || ambient_hidden(); }

  std::optional<CallSnapshot> yield_ambient();

  CallSnapshot suspend_call();

  void restore_ambient(CallSnapshot &&snapshot);

  void resume_call(CallSnapshot &&snapshot);

  // Places a call from a possibly listened-to client. Only a sent INVITE makes
  // the server release the ambient listening call, so a request that fails
  // before it is sent keeps the client in that call.
  template <typename Place> void place_call(Place &&place) {
    auto saved = yield_ambient();
    try {
      place();
    } catch (...) {
      if (saved && dialog_.empty()) restore_ambient(std::move(*saved));
      throw;
    }
  }

  // ---- Private call services, priority and emergency (mcptt/private_services.cpp, mcptt/priority.cpp) ----
  std::map<std::string, std::string> next_call_service_;
  // The Resource-Priority a remotely initiated call request asked the next call to carry
  // (<ric-app-level-priority>, TS 24.379 clause 10.1.5.2.2 step 2b, clause 11.1.7.2.2 step 3b).
  std::string next_call_priority_;
  // The KMS URI given for the next PCK to a target: the <PrivateCallKMSURI> of a forwarding request, the receiver KMS
  // selected after a KMS Redirect Response (TS 33.180 clause 5.2.8.2.5) or the private call command's kms= test aid;
  // forwarded_kms_source_ says which ("forwarding-request", "kms-redirect" or "command").
  std::pair<std::string, std::string> forwarded_kms_;
  std::string forwarded_kms_source_;
  // TS 24.484 clause 8.3.2.1 item 8 d) i) and clause 8.3.2.7: the <PrivateCallKMSURI> of each private call target of
  // the MCPTT user profile (parse_profile_private_call_kms; empty: none given), for TS 24.379 clause 6.2.8.3.9.
  std::map<std::string, std::string> private_call_kms_;
  // TS 24.379 clause 6.2.8.3.9 (on network): the KMS URI associated with an MCPTT ID, and where it came from
  // ("user-profile" or "initial-configuration").
  std::pair<std::string, std::string> private_call_target_kms(const std::string &target) const;
  // Clause 6.2.8.3.9 of TS 24.379, TS 24.281 and TS 24.282 (on network), shared by the MCPTT, MCVideo and MCData
  // clients: the KMS URI the user profile lists for the target (listed: by MC service ID) when not empty, else the
  // <kms> of the initial configuration, the KMS that serves this client's keys; with "user-profile" or
  // "initial-configuration".
  static std::pair<std::string, std::string> profile_target_kms(const std::map<std::string, std::string> &listed,
                                                                const KeyClient &keys, const std::string &target);
  // KMS Redirect Responses followed for the current private call (at most one), and
  // the KRR a response carries (TS 33.180 annex D.4).
  int krr_retries_ = 0;

  static std::optional<std::string> krr_body(const SipResponse &response);

  // Announced private call transfer (TS 24.379 clause 11.1.8.2.3), requesting side: the
  // call with the transferred user on hold, the target, and the target's dialog
  // (<replaces-header-value>) from the answer to the announcing call. Transferred
  // side: the Replaces value the next call carries (clause 11.1.1.2.1.1 step 14b1).
  // Target side: the incoming call replaces the current one (RFC 3891).
  std::optional<CallSnapshot> held_;
  // Test aid: the next group or chat call offers the previous call's floor SSRC ("next-floor-ssrc previous").
  bool reuse_floor_ssrc_ = false;
  // Test aid: the next group call answer allocates the offer's floor SSRC ("next-answer-floor-ssrc offered").
  bool answer_offered_floor_ssrc_ = false;
  // Test aid: the number of the last refresh-reinvite request.
  unsigned refresh_sequence_ = 0;
  // held_ is the transferred user's call with the requester, kept during a transfer (TS 24.379 clause 11.1.8.2.2).
  bool transfer_kept_ = false;
  std::string announced_target_, announced_replaces_, next_call_replaces_;
  // TS 24.379 clause 11.1.8.2.3 step 3: set while the announced transfer is one by re-INVITE (the roles of the calls
  // swapped), the <replaces-header-value> of the transfer before it (of the call now held).
  std::optional<std::string> announced_existing_;
  // TS 24.379 clause 11.1.1.2.1.1 14A) a), 14C) a), a1): the answer mode ("Auto" or "Manual") and the
  // <forwarding-sequence-number> of the latest private call, which a transfer or forwarding of it carries on in its
  // Priv-Answer-Mode and increments; next_priv_answer_mode_ is that Priv-Answer-Mode for the call being placed.
  std::string private_answer_mode_ = "Auto", next_priv_answer_mode_;
  unsigned private_forwarding_sequence_ = 0;
  // TS 24.379 clause 11.1.1.2.1.1 14C) b) to e) and clause 11.1.1.2.2.1 8) c) ii) E) to G) (annex F.1.2
  // mcpttIdListType): the <forwarding-immediate-list> and <forwarding-other-list> of a forwarded private call, each
  // <entry> as written. forwarding_lists_ is the cache of 14C) d) / 8) G) I): the lists of the private call request
  // last sent, kept until its final response (and past a 480 "175 call is forwarded", whose forwarding request
  // appends to them); next_forwarding_lists_ are the lists of the forwarded call about to be placed.
  struct ForwardingLists {
    std::vector<std::string> immediate, other;
  };
  ForwardingLists forwarding_lists_;
  std::optional<ForwardingLists> next_forwarding_lists_;
  // TS 24.379 clause 11.1.1.2.1.1 and clause 11.1.1.2.2.1 (480 "175 call is forwarded" 1), 2)): the waits for a
  // forwarding request, by the user whose forwarded call waits (each its own number; a forwarding request ends the
  // wait of its <forwarded-by-mcptt-id>, or every wait without one), and the <forwarded-by-mcptt-id> of the forwarding
  // request received during the private call last placed (a request that comes before the 480, clause 11.1.9.2.1 2),
  // has no order with it).
  std::map<std::string, unsigned> forwarding_waits_;
  std::string forwarding_request_by_;
  unsigned forwarding_wait_ = 0;
  bool replacing_call_ = false;
  // RFC 3891 (TS 24.379 clauses 6.3.2.2.5.3 step 1 and 6.3.2.2.6.3 step 1): the dialog of an incoming call whose
  // Replaces names the pre-established session; once it is confirmed the session is ended with a BYE.
  std::string pre_session_replaced_by_;
  Json service_outcomes_ = Json::object();
  // Ad hoc group emergency alert state (TS 24.379 clause 12.1A.1, annex G.20): "AH-MEA 1..3".
  int ah_mea_ = 1;
  // Granted <ruleset> actions from the retrieved user profile document.
  std::set<std::string> profile_actions_;
  bool profile_loaded_ = false;
  unsigned profile_index_ = 1;
  // TS 24.484 clauses 8.4, 9.4 and 10.4: the Resource-Priority values of the service configuration documents, by
  // service ("mcptt", "mcvideo", "mcdata") and level ("emergency", "imminent", "normal").
  std::map<std::string, std::map<std::string, std::string>> service_priorities_;
  // TS 24.379 and TS 24.281 clauses 6.6.2.3.1 and 6.6.3.3.1, TS 24.282 clauses 6.5.2.3.1 and 6.5.3.3.1: the
  // <signalling-protection> of each service configuration document read (an absent element is enabled); a service
  // without an entry has not been read, so whether its protection applies is not known.
  std::map<std::string, ServiceProtection> service_protection_;
  // TS 24.484 clause 9.4.2.1 item c: the ad hoc group call support of each service configuration read.
  std::map<std::string, ServiceAdhoc> service_adhoc_;
  // TS 24.484 clause 10.4.2.1 item 2: the <tx-and-rx-control> limits of the MCData service configuration (TS 24.282
  // clause 9.2.1.1 2): the plane of a standalone SDS by <max-payload-size-sds-cplane-bytes>).
  McDataTxRxLimits mcdata_tx_limits_;
  std::optional<ServiceProtection> protection_of(const std::string &service) const;
  void require_protection_known(const std::string &service, const std::vector<BodyPart> &parts) const;
  // mcptt.documents_on_notify: the sign-in waits for the MCPTT service configuration document of the configuration
  // subscription before its keys and the service authorisation (TS 37.579-2 table 5.1.3.2-1 steps 17-19).
  bool awaiting_mcptt_configuration_ = false;
  void provision_for_protection();
  void start_authorization();
  void refresh_configuration_subscription();
  void configuration_subscription_granted(const SipResponse &response);
  void configuration_subscription_ended(const std::string &reason);
  void configuration_subscription_tick();
  void read_service_configurations(std::vector<std::string> services = {});
  Json service_priorities(const std::string &service) const;
  // The MCVideo user profile document (TS 24.484 clause 9.3) as read at start-up.
  Json mcvideo_profile_ = Json::object();
  // Granted <ruleset> actions of the MCData user profile document (TS 24.484 clause 10.3) read at start-up: the
  // MCData rights the MCData client checks (TS 24.282 clause 6.2.8.1).
  std::set<std::string> mcdata_profile_actions_;
  bool mcdata_profile_loaded_ = false;

  void require_profile(std::initializer_list<const char *> actions) const;

  bool failure_restricted() const;
  void require_mcdata_profile(std::initializer_list<const char *> actions) const;
  void require_mcdata_group_priority(bool emergency, const std::string &group) const;

  // Ad hoc group emergency alerts (TS 24.379 clause 12.1A.1): the group of this user's own
  // alert, and the alerts received from others by group.
  std::string own_alert_group_;
  Json received_adhoc_alerts_ = Json::object();
  std::set<std::string> private_alerts_;

  static const char *mepc_name(int state);

  static const char *mepp_name(int state);

  static const char *mpea_name(int state);

  static bool info_pending(const SipResponse &response);

  void update_private_priority(const McpttInfo &info);

  // Group identity of the current call: the configured group, or the server
  // generated ad hoc group; the last ad hoc call is kept for rejoin.
  std::string call_group_, last_call_type_, last_call_group_;

  std::string active_group() const { return call_group_.empty() ? group() : call_group_; }

  std::set<std::string> alerts_;
  // TS 24.379 annex G.5: this client's own emergency alert on the selected group is initiated ("MEA 3"), entered by its
  // own request only (client_rules::own_alert_after_notice); alerts_ also lists the alerts the server notifies,
  // whatever their originator, the user's own MCPTT ID included (another client of the user, clause 12.1.3.4).
  bool own_alert_initiated_ = false;
  std::string alert_pending_;
  // The group of the pending alert request (its <mcptt-request-uri>), whose receipt completes it.
  std::string alert_pending_group_;
  // TS 24.379 clause 6.2.8.1.16: the priority of this client's REFER over the pre-established session ("emergency":
  // "MEGC 2: emergency-call-requested", "imminent": "MIGC 2: imminent-peril-call-requested"), until the re-INVITE the
  // participating function sends for it.
  std::string pre_refer_priority_;
  // TS 24.379 annex G.4: this client's emergency group call request granted ("MEGC 3: emergency-call-granted", its 2xx,
  // clause 6.2.8.1.4 1) c)); until then "MEGC 2: emergency-call-requested", whose release clause 6.2.8.1.17 1) governs.
  bool emergency_call_granted_ = false;

  // TS 24.379 clause 9.2.1.2: the groups monitored besides the selected one ("monitor"), affiliated in the same
  // PUBLISH, with each group's affiliation status from the server (clause 9.2.1.3) and the priority and emergency
  // alerts of each monitored group (clause 12.1.1.3), kept apart from the selected group's. During a call on a
  // monitored group the call's state is the live one and the selected group's waits in selected_priority_.
  std::vector<std::string> monitored_groups_;
  // TS 24.379 clause 9.2.1.5 3) b): the user is no longer interested in the selected group at this client (a
  // negotiated-mode de-affiliation accepted while other groups stay): it is left out of the affiliation PUBLISH until
  // the user affiliates or selects a group again.
  bool left_selected_ = false;
  // TS 24.379 clause 9.2.1.5 3) with clause 9.2.1.2 (mcptt/service.cpp).
  bool mcptt_change_affiliation(const std::vector<std::string> &affiliate, const std::vector<std::string> &leave);
  Json affiliation_statuses_ = Json::object(), monitored_state_ = Json::object();
  std::optional<Json> selected_priority_;

  bool monitoring(const std::string &group) const;

  bool monitored_affiliated(const std::string &group) const;

  void monitor_command(const std::string &cmd);

  Json live_priority() const;

  void set_live_priority(const Json &state);

  static void priority_into(Json &state, const McpttInfo &info, std::optional<EmergencyLocation> location);

  void enter_monitored_call(const std::string &group);

  void leave_monitored_call();

  static std::optional<EmergencyLocation> message_location(const SipMessage &message);

  EmergencyLocation configured_emergency_location() const;
  std::string emergency_alert_location_xml() const;
  static std::optional<std::string> emergency_information_report(const location::Reporter &reporter,
                                                                 location::Service service);

  void update_priority(const McpttInfo &info, std::optional<EmergencyLocation> location = {});

  // ---- Regroups (mcptt/regroup.cpp) ----
  // TS 24.379 clause 16: regroups this client has been told about, and the result of its
  // own last create or remove request.
  Json regroups_ = Json::object();
  Json regroup_result_ = Json::object();

  void regroup_notified(const Regroup &regroup);

  // TS 24.379 clause 10.1.1.2.1.1 step 14d and clause 10.1.2.2.1.1 step 13d (<associated-group-id>): the
  // constituent group a call on a group regroup is placed from, empty when the selected group is not a group regroup.
  std::string calling_constituent_;

  void regroup_command(const std::string &action, const std::string &tgi, const std::string &preconfigured,
                       const std::vector<std::string> &groups, const std::vector<std::string> &users = {});

  // ---- Priority changes and emergency alerts (mcptt/priority.cpp) ----
  void priority_response(const SipResponse &response);

  std::vector<SipHeader> priority_headers(const McpttInfo &info) const;

  void change_private_priority(bool enable, bool with_alert, const std::string &other_alert = {});

  // TS 24.379 clauses 6.2.8.1.14 and 6.2.8.3.8: "emergency cancel-other [alert [<originator>]]", the cancel of
  // another user's emergency in the call (and of that user's alert).
  void third_party_cancel(bool with_alert, std::string originator);

  // The private call in progress was offered as an emergency private call (TS 24.379 clause 6.2.8.3.8 applies).
  bool private_emergency_offered_ = false;

  void change_priority(bool emergency, bool enabled, const std::string &other_alert = {}, bool third_party = false,
                       bool own_alert = false);

  void require_priority_right(const std::string &request, const std::string &target) const;
  bool private_alert_authorised(const std::string &target);

  bool upgrade_implicit_begin();

  void upgrade_implicit_answered(int status_code);

  void remote_floor_command(const std::string &target, const std::string &group);

  SipResponse remote_floor_received(const SipMessage &message, const McpttInfo &info);

  // TS 24.379 clauses 10.1.1.2.1.1, 10.1.1.2.2.1 and 10.1.2.2.1.1: <preconfigured-group-use-only> of each group
  // document read (TS 24.481 clause 7.2.4.2), true for a group on which this user may not call.
  std::map<std::string, bool> preconfigured_use_only_;

  void note_group_document(const std::string &group, const std::string &document);
  // TS 24.481 clause 7.2.4.2: the floor settings (<multi-talker-control>, <mcptt-on-network-audio-cut-in>, ...) of
  // each group document read; status "group_floor_settings".
  std::map<std::string, GroupFloorSettings> group_floor_settings_;
  // The floor settings of the call's group (the selected group, or the call's other group): nullptr when unknown.
  const GroupFloorSettings *call_group_floor_settings() const;

  bool calls_allowed_on(const std::string &group);
  // TS 24.379 clause 12.1.1.1 p1 / TS 24.281 clause 11.2.1.1 p1: an emergency alert to a preconfigured-use-only group
  // is refused before anything is sent (status and event alert_not_allowed).
  void require_alerts_allowed_on(const std::string &group, const char *service);

  void call_failure(const std::string &reason, const Json &details);

  // TS 24.379 clause 10.1.6.2: the MCPTT imminent peril group state of each group whose in-progress imminent peril
  // state was cancelled outside a call, by this user (10.1.6.2.1) or notified (10.1.6.2.2): "MIG 1: no-imminent-peril",
  // "MIG 2: in-progress" or "MIG 3: cancel-pending" (annex G).
  Json imminent_group_states_ = Json::object();

  void imminent_state_cancel(const std::string &group);

  void change_alert(bool enabled, const std::string &origin = {}, const std::string &shown_group = {});

  // ---- MCPTT service authorisation, affiliation and helpers (mcptt/service.cpp) ----
  std::string user() const { return cfg_.at("mcptt").at("user_id"); }

  std::string group() const { return cfg_.at("mcptt").at("group_id"); }

  std::string client_id() const { return cfg_.at("mcptt").at("client_id"); }

  std::string service() const { return cfg_.at("mcptt").at("service_uri"); }

  bool conference_service_from(std::string_view uri) const;

  FloorParticipantTimers participant_timers() const;

  void remember_session(const std::vector<SipHeader> &headers);

  void schedule(std::function<void()> fn) { pending_.push_back(std::move(fn)); }

  std::multimap<std::uint64_t, std::function<void()>> timed_;

  void schedule_after(std::uint64_t delay_ms, std::function<void()> fn);

  void failure(const std::string &what);

  // The registration expiry the client asks for (RFC 3261 section 10.2.1.1): sip.register_expires, an hour by
  // default; a dispatcher position asks for less, so that a revoked credential ends its session at the next refresh.
  // With IMS AKA (sip.auth "aka") the default is 600 000 s, the value TS 24.229 clause 5.1.1.2.1 e) asks a UE for.
  unsigned register_expires() const {
    constexpr unsigned an_hour = 3600, ims_aka_default = 600000;
    const auto &sip = cfg_.at("sip");
    return sip.value("register_expires", sip.value("auth", "digest") == "aka" ? ims_aka_default : an_hour);
  }

  // TS 33.203 clause 7.1 rule 5: the status file's "sip_security": the IMS AKA SA_table of the set in use, or the
  // digest mechanism.
  Json sip_security_status() const {
    const auto status = sip_.security_status();
    if (!status)
      return {{"mechanism", cfg_.at("sip").value("auth", "digest") == "aka" ? "ims-aka" : "digest"},
              {"security_associations", false}};
    return {{"mechanism", "ims-aka"},
            {"security_associations", true},
            {"algorithm", status->algorithm},
            {"sec_mechanism", status->mechanism},
            {"alg", status->alg},
            {"ealg", status->ealg},
            {"port_uc", status->port_uc},
            {"port_us", status->port_us},
            {"port_pc", status->port_pc},
            {"port_ps", status->port_ps},
            {"spi_uc", status->spi_uc},
            {"spi_us", status->spi_us},
            {"spi_pc", status->spi_pc},
            {"spi_ps", status->spi_ps},
            {"associated_uris", status->associated_uris},
            {"service_routes", status->service_routes}};
  }

  // withdraw: the affiliation PIDF of the PUBLISH removing the affiliation (Expires 0), with an empty <status>.
  std::pair<std::string, std::string> publish_body(bool affiliation, bool withdraw = false);
  // TS 24.379 clauses 7.2.2 6) and 7.2.3 4): the poc-settings of this MCPTT client.
  std::string mcptt_poc_settings() const;

  std::pair<std::string, std::string> affiliation_subscribe_body();

  // ---- Service settings and the affiliation procedures towards other users, one implementation for MCPTT and MCVideo
  // (core/settings_affiliation.cpp): the settings-only PUBLISH and the settings subscription (TS 24.379 clauses 7.2.3
  // and 7.2.4, TS 24.281 clauses 7.2.3 and 7.2.4), the affiliation status determination of another user (TS 24.379
  // clause 9.2.1.3, TS 24.281 clause 8.2.1.3), the change for another user in mandatory mode (clauses 9.2.1.2 /
  // 8.2.1.2) and in negotiated mode (sending: clauses 9.2.1.4 / 8.2.1.4, receiving: 9.2.1.5 / 8.2.1.5), and the
  // subscription to group dynamic data (clauses 9.2.1.6 / 8.2.1.6). The state of one service:
  struct ServiceProcedures {
    std::string settings_subscription;                      // the poc-settings subscription's dialog (clause 7.2.4)
    Json service_settings = Json::object();                 // client ID -> settings last notified (clause 7.2.4)
    Json settings_result = nullptr;                         // the outcome of the last settings-only PUBLISH (7.2.3)
    std::map<std::string, std::string> extra_subscriptions; // dialog -> "poc-settings", "gdd:<group>" or a user's ID
    std::map<std::string, Affiliation> target_affiliations; // user's ID -> its client and groups last notified
    // user's ID -> client ID -> groups affiliated at that client, last notified (clause 9.2.1.3: "each MCPTT group at
    // the MCPTT client(s)", one <tuple> per client, clause 9.3.1.2 3))
    std::map<std::string, std::map<std::string, std::vector<std::string>>> target_client_groups;
    Json affiliation_command = nullptr;                    // a negotiated-mode request awaiting the user (9.2.1.5)
    std::map<std::string, std::string> gdd_dialogs;         // group -> its dynamic data subscription (9.2.1.6)
    Json gdd = Json::object();                              // group -> dynamic data last notified
    // The remote change of a selected group (TS 24.379 clause 10.1.4.2, TS 24.281 clause 9.2.4.2):
    // selection_result: this user's last request and its outcome; selection: the last request received, while it is
    // handled and after; selection_pending: the affiliation it waits for (the group and the PUBLISH's p-id).
    Json selection_result = nullptr, selection = nullptr, selection_pending = nullptr;
    unsigned selection_requests = 0;
  };
  ServiceProcedures mcptt_procedures_, mcvideo_procedures_;
  ServiceProcedures &procedures(const ServiceProfile &service);
  std::string service_key(const ServiceProfile &service, const std::string &name) const;
  std::string service_verb(const ServiceProfile &service, const std::string &verb) const;
  std::string service_user(const ServiceProfile &service) const;
  std::string service_psi(const ServiceProfile &service) const;
  bool service_authorized(const ServiceProfile &service) const;
  std::string service_poc_settings(const ServiceProfile &service);
  std::string &settings_etag(const ServiceProfile &service);
  bool change_affiliation(const ServiceProfile &service, const std::vector<std::string> &affiliate,
                          const std::vector<std::string> &leave);
  std::string client_filter_xml(const ServiceProfile &service) const;
  void service_publish(const ServiceProfile &service, const std::string &event_name, const std::vector<BodyPart> &parts,
                       std::vector<SipHeader> headers, std::function<void(const SipResponse &)> done);
  void settings_publish(const ServiceProfile &service, bool remove);
  SipResponse settings_notify(const ServiceProfile &service, const SipMessage &message);
  void settings_command(const ServiceProfile &service, const std::string &verb, std::istringstream &words);
  void target_affiliation_command(const ServiceProfile &service, const std::string &verb, std::istringstream &words);
  void gdd_command(const ServiceProfile &service, const std::string &verb, std::istringstream &words);
  SipResponse gdd_notify(const ServiceProfile &service, const SipMessage &message, const std::string &group);
  SipResponse extra_notify(const ServiceProfile &service, const SipMessage &message);
  static bool carries_affiliation_command(const ServiceProfile &service, const SipMessage &message);
  SipResponse affiliation_command_message(const ServiceProfile &service, const SipMessage &message);
  void affiliation_command_answer(const ServiceProfile &service, bool accept, const std::set<std::string> &only = {});
  // The commands of these procedures by verb without the service's prefix ("settings-publish", "gdd-subscribe", ...);
  // false for another verb.
  bool procedures_command(const ServiceProfile &service, const std::string &verb, std::istringstream &words);
  void procedures_status(const ServiceProfile &service);

  void authorize();
  // TS 24.379 clauses 7.2.1 and 7.2.2 step 3: the new CSK and its upload for a service authorisation (initial or
  // renewed) with protection enabled.
  // outlive_unix: the Expiry time of the CSK a renewal replaces, which the new CSK outlives (KeyClient::make_csk).
  void new_csk_upload(std::uint64_t outlive_unix = 0);
  // TS 24.379 clause 7.2.2 step 3: whether the MCPTT service authorisation carries a CSK (media or floor protection,
  // XML confidentiality or integrity protection).
  [[nodiscard]] bool mcptt_csk_required() const;
  // TS 33.180 annex E.6.10 with TS 24.379, TS 24.281 and TS 24.282 clause 7.2.2 step 3: an MCPTT, MCVideo or MCData
  // CSK the server has not renewed shortly before its Expiry time is replaced by a renewed service authorisation
  // (core/tokens.cpp).
  void csk_renewal_tick();
  // Whether a CSK is due for that renewal now (Unix seconds), and when one that could not be made is tried again.
  bool csk_renewal_due(const std::optional<keying::KeyMessage> &csk, const KeyClient *keys, std::int64_t now) const;
  std::int64_t csk_renewal_retry_at_ = 0;
  // TS 24.379 clause 7.2.1: the service authorisation in a REGISTER instead of the PUBLISH of clause 7.2.2, when
  // mcptt.authorise_by_register is set; the SIP core passes it to the server in a third-party REGISTER.
  [[nodiscard]] bool authorise_by_register() const;
  // TS 24.379 clauses 5.6, 7.2.1 and 7.2.2: <gw-mcptt-usage> of the service authorisation (mcptt.via_gateway_ue).
  [[nodiscard]] std::optional<bool> mcptt_gateway_usage() const;
  [[nodiscard]] std::pair<std::string, std::string> register_body();
  void register_authorization(std::function<void(const SipResponse &)> handler);
  // TS 24.282 and TS 24.281 clause 7.2.1: each MC service authorises in a REGISTER of its own on the one registration,
  // with its own information and CSK upload; the REGISTERs go one at a time (a registration has one transaction).
  void queue_register(std::string type, std::string body, std::function<void(const SipResponse &)> handler);
  void next_register();
  std::deque<std::function<void()>> register_queue_;
  bool register_busy_ = false;
  // The steps after a successful service authorisation (clause 7.2.2 or 7.2.1).
  void service_authorized();

  // Log-off and log-on (core/log_off.cpp): TS 24.379, TS 24.281 and TS 24.282 clause 7.2.1A step 4 (Expires 0), and
  // the return to service. logged_off_: after "log-off", until "log-on"; nothing authorises a service meanwhile.
  bool logged_off_ = false;
  void log_off_command();
  void end_service_subscriptions(bool send = true);
  void drop_service_state();
  void finish_log_off();
  void log_on_command();
  // RFC 3261 section 10.2 and TS 24.379 clause 7.2.2: SIP registration, then the service authorisation.
  void register_and_authorize();
  void registration_answered(const SipResponse &response);
  // TS 24.229 clauses 5.1.1.3, 5.1.1.5A and 5.1.1.7: the reg event subscription (core/reg_event.cpp).
  void reg_subscribe();
  void reg_subscription_granted(const SipResponse &response, std::uint64_t generation);
  void reg_schedule_refresh(std::uint64_t expires);
  void reg_refresh();
  SipResponse reg_notify(const SipMessage &message);
  void reg_event_document(const RegInfo &info);
  void reg_cancel();
  void network_deregistration(const std::string &reason);
  void reregister();

  // TS 33.180 clause 5.1.3.1 step A, in parallel with the registration, and the limited service state of clause
  // 5.1.1 while it has not succeeded.
  void sign_in();
  void sign_in_documents();
  void sign_in_failed(const std::string &reason);
  bool signed_in_ = false;
  unsigned sign_in_failures_ = 0;
  std::string service_state() const;

  // TS 24.379, TS 24.282 and TS 24.281 clause 7.2.2: the retries of a refused initial service authorisation of one
  // service. attempts counts the retries since the last success; generation changes with every authorisation
  // PUBLISH, so that a retry scheduled for an older one is dropped.
  struct AuthorizationRetry {
    unsigned attempts = 0;
    std::uint64_t generation = 0;
  };

  AuthorizationRetry authorization_retry_, mcdata_authorization_retry_, mcvideo_authorization_retry_;

  bool retry_authorization(AuthorizationRetry &retry, const std::string &service_name, const SipResponse &response,
                           std::function<void()> again);

  void affiliate();

  void subscribe_conference(bool force = false);

  void unsubscribe_conference();

  // ---- MCPTT XML integrity protection, core/xml_protection.cpp (TS 24.379 clause 6.6.3; TS 33.180 clause 9.3.5) ----
  static constexpr const char *signed_mime = "application/vnd.3gpp.mcptt-signed+xml";
  unsigned xml_signed_ = 0, xml_verified_ = 0;

  bool integrity_protection() const;

  static bool signable_part(const std::string &type);

  // ---- MCPTT XML confidentiality protection, core/xml_protection.cpp (TS 24.379 clause 6.6.2; TS 33.180
  // clause 9.3.4) ----
  // Every MCPTT message to and from this client's server has the XML elements and
  // attribute URIs of clause 4.8 encrypted under the CSK (the XPK). The MCData
  // service protects its own messages under the MCData CSK.
  std::optional<keying::KeyMessage> csk_;
  // TS 24.379 clause 7.2.2 step 3 (TS 24.281 likewise): the CSK that the upload in a renewed service authorisation
  // replaces, until the server answers it: still accepted for received XML (the server's requests protected before it
  // held the new CSK can arrive after the upload went out), never used to send. A key download (TS 33.180 clause
  // 9.2.1.4) puts the CSK it replaces here likewise (csk_key_download).
  std::optional<keying::KeyMessage> csk_replaced_, mcvideo_csk_replaced_;
  unsigned xml_encrypted_ = 0, xml_decrypted_ = 0, xml_refused_ = 0;

  bool xml_protection() const;

  // TS 24.281 clauses 6.6.2.3.1 and 6.6.3.3.1: the same from the MCVideo service configuration document.
  bool mcvideo_xml_protection() const;
  bool mcvideo_integrity_protection() const;

  static void require_xml_key(const keying::KeyMessage *csk, const char *service);

  bool unprotected_subscription(const SipTransmission &transmission, const std::vector<BodyPart> &parts) const;

  // TS 33.180 annex E.6.10: the CSK is not used as the XPK past its Expiry time (throws: nothing is protected or
  // opened with it).
  xmlsec::Key xml_key() const {
    keying::require_in_use(*csk_, static_cast<std::uint64_t>(std::time(nullptr)));
    return {csk_->key, csk_->csb_id, user()};
  }

  static bool mcptt_xml_part(const std::string &type);

  static const xmlsec::Profile &mcptt_xml_profile();

  bool mcdata_transmission(const SipTransmission &transmission) const;

  bool mcvideo_transmission(const SipTransmission &transmission) const;

  // TS 24.281 clauses 6.6.2.3.1 and 6.6.3.3.1: MCVideo signalling, under the MCVideo CSK and in the
  // MCVideo element names (clause 4.8); the same configuration switches it on as for MCPTT.
  // TS 33.180 annex E.6.10: not past the MCVideo CSK's Expiry time (as xml_key()).
  xmlsec::Key mcvideo_xml_key() const {
    keying::require_in_use(*mcvideo_csk_, static_cast<std::uint64_t>(std::time(nullptr)));
    return {mcvideo_csk_->key, mcvideo_csk_->csb_id, mcvideo_user()};
  }

  static bool mcvideo_xml_part(const std::string &type);

  static const xmlsec::Profile &mcvideo_xml_profile();

  std::vector<BodyPart> mcvideo_protect_outgoing(std::vector<BodyPart> parts);

  std::vector<BodyPart> protect_outgoing(const SipTransmission &transmission, std::vector<BodyPart> parts);

  std::vector<BodyPart> protect_incoming(const SipTransmission &, std::vector<BodyPart> parts);

  // ---- Incoming SIP requests (core/sip_dispatch.cpp) ----
  // TS 33.180 clause 9.5: signalling from the MCData server under this client's CSK is
  // opened before any procedure reads it; clear signalling is then refused.
  SipResponse incoming(const SipMessage &message);

  // ---- Group management client, core/group_management.cpp (TS 24.481 clauses 6.3.2 to 6.3.15) ----
  // XCAP writes to the GMS through the HTTP proxy, and SIP subscriptions to group
  // documents through the MCPTT service's PSI.
  std::map<std::string, std::vector<std::string>> group_doc_subscriptions_; // dialog -> groups
  unsigned xcap_seq_ = 0;
  Json group_documents_ = Json::object();

  std::string groups_xcap() const;
  // TS 24.484 clause 7.2.2.7 items 7 and 8: the <GMS-XCAP-root-URI> (endpoints.gms) and <CMS-XCAP-root-URI>
  // (endpoints.cms) of the initial MC UE configuration, used as given.
  std::string gms_xcap_root() const;
  std::string cms_xcap_root() const;

  void xcap_request(const std::string &method, const std::string &url, const std::string &content_type = {},
                    const std::string &body = {});

  // TS 24.481 clause 7.2.2: the MC service of a group document the client writes: MCPTT, an MCVideo group document
  // (clause 7.2.8: MCVideo <supported-services>, <mcvideo-mcvideo-id> in each <entry>) or an MCData one
  // (<mcdata-mcdata-id> in each <entry>, the MCData ICSI in <supported-services>).
  enum class GroupDocService { Mcptt, Mcvideo, Mcdata };

  static std::string group_document_xml(const std::string &group, const std::vector<std::string> &members,
                                        GroupDocService service = GroupDocService::Mcptt);

  void profile_command(const std::string &cmd);

  void group_management_command(const std::string &cmd);

  static std::string temporary_group_request_xml(const std::string &group_id, const std::string &groups, bool chat,
                                                 bool protect, GroupDocService service = GroupDocService::Mcptt);

  std::string group_documents_subscribe(const std::vector<std::string> &args);

  // TS 24.481 clause 6.3.13.2.1 (test view TS 37.579-1 table 5.3.2.7.1-1 steps 1b1 and 1c3): the subscription to the
  // group documents of the user's groups made at service authorisation (mcptt.subscribe_group_documents, on by
  // default), its dialog kept among group_doc_subscriptions_.
  std::string startup_group_subscription_;
  void subscribe_own_group_documents();

  void group_documents_resubscribe(const std::vector<std::string> &args);

  void group_documents_unsubscribe();

  // ---- Service configuration, core/group_management.cpp (TS 24.484 clause 6.3.13.2.2) ----
  // The CMC subscribes to its UE configuration, user profile and service configuration documents in one SUBSCRIBE
  // through the subscription proxy function of the CMS (whose PSI this client's MCPTT server provides), and reads
  // the documents again when it is notified.
  std::string config_subscription_;
  // When the configuration subscription ends unless refreshed (Unix seconds; 0: none), from the Expires of its last
  // 2xx (RFC 6665 sections 4.1.2.1 and 4.1.2.2).
  std::int64_t config_expires_at_ = 0;
  unsigned config_notifies_ = 0, config_refreshes_ = 0;

  // TS 24.484 clause 8.3.1A: the user's MCPTT user profile document, mcptt-user-profile-<index>.xml.
  std::string profile_document_path() const {
    return "org.3gpp.mcptt.user-profile/users/" + xcap_segment(user()) + "/mcptt-user-profile-" +
           std::to_string(profile_index_) + ".xml";
  }

  // TS 24.484 clause 7.2.2.1: the "user-profile-index" of <Default-user-profile>, as the activation gives it
  // (mcptt.profile_index); 1 when absent.
  unsigned configured_profile_index() const;

  // The groups of the user profile, <OnNetwork>/<MCPTTGroupInfo> (TS 24.484 clause 8.3.2): groups the user may
  // select besides the configured ones (the dispatcher's group picker).
  std::vector<std::string> profile_groups_;
  // TS 24.484 clause 8.3.2 (TS 24.379 clause 10.1.4.2.1 step 1): the users whose selected group this user may change,
  // the <uri-entry> values of <RemoteGroupSelectionURIList> of the user profile.
  std::vector<std::string> remote_selection_targets_;
  // The MCPTT user profile document last read (TS 24.484 clause 8.3.2), for the priority rights of TS 24.379 clause
  // 6.2.8 (require_priority_right).
  std::string profile_body_;

  void take_profile_groups(const std::string &profile);

  void subscribe_configuration();

  void configuration_notified();

  // TS 24.484 clause 8.2.1A: the MCPTT UE configuration document of this UE, and its retrieval.
  std::string ue_configuration_document_path() const;
  void read_ue_configuration();

  // TS 24.484 clause 8.4.1: the MCPTT service configuration document.
  static constexpr const char *service_configuration_document_path =
      "org.3gpp.mcptt.service-config/global/service-config.xml";

  std::optional<SipResponse> group_document_notify(const SipMessage &message);

  // ---- MCData message store client and message notification client, mcdata/message_store.cpp (TS 24.282 clauses
  // 21.2, 21.3.2) ----
  // The message store is reached at endpoints.msgstore (MCData-7) and the notification
  // server at endpoints.notification (MCData-10), both with the MCData access token.

  //------------------------------------------------------------------------------
  // TS 24.282 clauses 21.2.19 to 21.2.22: the notification channel of the message notification client.
  struct StoreChannel {
    std::string resource, channel_url, subscription;
    // The access token the poll thread uses, and its expiry (TS 33.180 annex B.12); under store_mutex_.
    std::string token;
    std::int64_t token_expires = 0;
    std::shared_ptr<std::atomic<bool>> running;
    std::thread poller;
  };

  StoreChannel store_channel_;
  std::mutex store_mutex_;

public:
  ~Client();

private:
  std::vector<Json> store_notifications_in_; // filled by the poll thread
  Json store_status_ = {{"objects", Json::object()},
                        {"notifications", Json::array()},
                        {"events", 0},
                        {"creation_cursor", "0"},
                        {"mod_seq", 0}};

  std::string msgstore_root() const;

  std::string store_url(const std::string &kind, const std::string &id) const;

  HttpResponse store_request(const std::string &method, const std::string &url, const Json &body = nullptr,
                             const std::string &content_type = "application/json", const std::string &raw = {});

  static std::string last_id(const std::string &url) { return url.substr(url.find_last_of('/') + 1); }

  void store_remember(const Json &object);

  void store_sync();

  void store_subscribe();

  void store_unsubscribe();

  void store_tick();

  void msgstore_command(std::istringstream &words);

  // mcdata-msgstore payload: an object's payload, kept as its size, hash and text.
  void msgstore_payload(const std::vector<std::string> &args);
  // mcdata-msgstore search (TS 24.282 clause 21.2.2.1).
  void msgstore_search(const std::vector<std::string> &args);
  // mcdata-msgstore folders: the folder hierarchy (TS 24.282 clause 21.2.23.1).
  void msgstore_folders();
  // mcdata-msgstore folder-search (TS 24.282 clause 21.2.11.1).
  void msgstore_folder_search(const std::vector<std::string> &args);
  // mcdata-msgstore folder: a folder's objects (TS 24.282 clause 21.2.18.1).
  void msgstore_folder(const std::vector<std::string> &args);
  // mcdata-msgstore folder-create (TS 24.282 clause 21.2.8.1).
  void msgstore_folder_create(const std::vector<std::string> &args);
  // mcdata-msgstore upload (TS 24.282 clause 21.2.15.1).
  void msgstore_upload(const std::vector<std::string> &args);
  // mcdata-msgstore retrieve (TS 24.282 clause 21.2.24.1).
  void msgstore_retrieve(const std::vector<std::string> &args);
  // mcdata-msgstore restart: the notification stream from an index (TS 24.282 clause 21.2.14A.1).
  void msgstore_restart(const std::vector<std::string> &args);

  void msgstore_control_command(std::istringstream &words);

  std::string mcdata_upload_by_reference(const std::string &object, const std::string &group, std::string &name,
                                         std::uint64_t &size, std::string &digest);

  // ---- Location procedures of the MCPTT client, core/location.cpp (TS 24.379 clauses 13.3, 12.1.1.4, 12.1.1.6) ----
  // The UE's position and radio identities are simulated: mcptt.location.position
  // ([latitude, longitude]) and the "location position|radio" commands.
  location::Reporter location_;
  std::string location_server_; // the P-Asserted-Identity of the configuration (clause 13.3.4.2 step 1)
  bool location_started_ = false, location_logon_pending_ = false;
  std::string location_alias_; // the functional alias whose change fired a report
  Json location_received_ = Json::array(), location_sent_ = Json::array(), area_notices_received_ = Json::array();

  bool location_emergency() const { return emergency_ || imminent_ || mepp_ == 2 || own_alert_initiated_; }

  void location_signal(location::Event event) {
    location_.signal(event, monotonic_ms());
    // TS 24.545 clause 7.4 <initial-log-on>: the log-on to the MCPTT service counts for the SEAL triggers too.
    if (event == location::Event::InitialLogOn) seal_reporter_.signal(event, monotonic_ms());
  }

  void send_location_report(location::Report report);
  // The location sent with an implicit floor request (core/location.cpp).
  std::vector<BodyPart> with_talking_location(std::vector<BodyPart> parts, bool implicit);

  static std::string utc_timestamp();

  std::optional<SipResponse> location_incoming(const SipMessage &message);

  void area_notice(const McpttInfo &info);

  // ---- SEAL location management client, core/seal_location.cpp (TS 24.545 V19.4.0 clauses 6.2.2 to 6.2.5, 6.2.20) ----
  // Besides the MCPTT location procedures, the client reports its position to the
  // SEAL location management server over HTTP, as that server configures it: it
  // reads its configuration (clause 6.2.2.2.1) and reports when a trigger of its <triggering-criteria> is met and
  // the minimum-report-interval timer allows it (clauses 6.2.2.1 and 6.2.2.2.2): periodically, on a change of the
  // serving NR cell or tracking area, on the distance travelled, on entering or leaving an area and on the
  // configuration's arrival. It answers the server's on-demand requests (clause 6.2.3.1), stops reporting when the
  // server cancels its triggers (clause 6.2.5.1) and asks for another user's location (clause 6.2.4.1). While
  // offline (a test aid standing in for a loss of connectivity) it stores the positions its triggers produce, and
  // when it is back it sends them in a history location result report (clause 6.2.20.2).

  //------------------------------------------------------------------------------
  // The long-poll channel on which the requests of the location management server arrive (TS 24.545 clauses 6.2.3.2
  // and 6.2.5.2), shared with the thread that polls it.
  struct SealChannel {
    std::mutex mutex;
    std::deque<std::string> received;
    std::string authorization; // the Authorization header field of the next poll
    std::atomic<bool> running{true}, offline{false};
  };

  //------------------------------------------------------------------------------
  // TS 24.545 clauses 6.2.2 to 6.2.5 and 6.2.20: the state of the SEAL location management client.
  struct SealClient {
    seal::Configuration config;
    bool started = false, offline = false, cancelled = false;
    std::vector<seal::Fix> stored;
    unsigned sent = 0, history_sent = 0, stored_total = 0, answered = 0;
    int last_status = 0;
    std::vector<std::string> last_triggers; // the trigger IDs of the last report sent
    Json by_trigger = Json::object();       // trigger ID -> reports that named it
    Json requested = Json::object();        // user -> the answer to "seal request"
    std::shared_ptr<SealChannel> channel;
  };

  SealClient seal_;
  // The triggers of the SEAL configuration, followed with the reporter of the MC location reporting: the trigger
  // criteria of TS 24.545 clause 7.4 mirror those of TS 24.379 annex F.3.3.
  location::Reporter seal_reporter_;

  void seal_status();

  void seal_start();

  void seal_open_channel();

  void seal_close_channel();

  void seal_send(const location::Report &report);

  void seal_demand(const std::string &document, std::uint64_t now);

  void seal_tick(std::uint64_t now);

  void seal_request(const std::string &target);

  void seal_online();

  void seal_command(const std::string &cmd);

  // ---- MCPTT location commands, timers and status (core/location.cpp) ----
  void location_command(const std::string &cmd);

  // Test aid "location position": this UE's position for location reporting.
  void location_position_command(std::istringstream &in, std::uint64_t now);
  // Test aid "location radio": this UE's radio dimension for location reporting.
  void location_radio_command(std::istringstream &in, std::uint64_t now);
  // "location request": the location information request's parts and targets (TS 24.379 clause 13.3.3.2).
  void location_request_parts(std::istringstream &in, std::vector<BodyPart> &parts, McpttInfo &info,
                              std::vector<std::string> &targets);
  // "location configure": the reporting configuration's parts and targets (TS 24.379 clause 13.3.2.2).
  void location_configure_parts(std::istringstream &in, std::vector<BodyPart> &parts,
                                std::vector<std::string> &targets);

  void location_tick(std::uint64_t now);

  Json location_status() const;

  // ---- Location procedures of the MCData client, core/location.cpp (TS 24.282 clause 17.3; area notices
  // clauses 16.2.1.4, 16.2.1.5) ----
  // The participating MCData function configures its own reporting; the UE's
  // position and radio identities are shared with the MCPTT side.
  location::Reporter mcdata_location_;
  std::string mcdata_location_server_;
  bool mcdata_location_logon_pending_ = false;
  Json mcdata_location_received_ = Json::array(), mcdata_location_sent_ = Json::array(),
       mcdata_area_notices_received_ = Json::array();

  EmergencyLocation mcdata_emergency_location() const;

  bool mcdata_location_emergency() const { return mcdata_emergency_ || mcdata_session_emergency_ || mdea_ == 3; }

  void mcdata_send_location(std::vector<BodyPart> parts, std::vector<SipHeader> headers, const std::string &target,
                            std::function<void(const SipResponse &)> done);

  void mcdata_send_location_report(location::Report report);
  location::Report mcdata_location_answer(const std::string &request_id, std::uint64_t now);

  std::optional<SipResponse> mcdata_location_incoming(const SipMessage &message);

  void mcdata_area_notice(const mcdata::Info &info);

  void mcdata_location_command(const std::string &cmd);

  void mcdata_location_tick(std::uint64_t now);

  Json mcdata_location_status() const;

  // ---- Incoming SIP requests in the clear and terminating calls (mcptt/incoming_calls.cpp) ----
  SipResponse incoming_clear(const SipMessage &message);

  // MESSAGE from the trusted core, by kind (run inside incoming_clear's try block).
  SipResponse incoming_clear_message(const SipMessage &message);
  // MCVideo regroup notice (TS 24.281 clause 21.2.1.3).
  SipResponse mcvideo_regroup_message(const SipMessage &message);
  // Regroup notice (TS 24.379 clause 16.2.1.3).
  SipResponse regroup_message(const SipMessage &message);
  // Private call service request or response, handed to service_message.
  SipResponse private_service_received(const SipMessage &message, const McpttInfo &info);
  // Ad hoc group emergency alert notification (TS 24.379 clause 12.1A.1.3).
  SipResponse adhoc_alert_message(const SipMessage &message, const McpttInfo &info);
  // Group alert, emergency and imminent peril notice, MESSAGE or INFO (TS 24.379 clause 12.1.1.3, 6.2.8.1.13).
  SipResponse priority_notice(const SipMessage &message);
  // INFO from the trusted core, by package and dialog.
  SipResponse incoming_clear_info(const SipMessage &message);
  // INFO in the MCVideo call's dialog (TS 24.281 clause 13.2.2.4, clause 6.2.8.1.13).
  SipResponse mcvideo_call_info(const SipMessage &message);
  // INFO in a priority private call's dialog (TS 24.379 clause 6.2.8.3.7).
  SipResponse private_priority_info(const SipMessage &message);
  // NOTIFY from the trusted core, by event package and subscription.
  SipResponse incoming_clear_notify(const SipMessage &message);
  // Group key notification (TS 24.481 clause 6.3.13.2.1, TS 33.180 clause 5.7).
  SipResponse group_key_notify(const SipMessage &message);
  // Conference event package NOTIFY of the group call (TS 24.379 clause 10.1.3.2).
  SipResponse conference_notify(const SipMessage &message);
  // Affiliation status NOTIFY (TS 24.379 clause 9.2.1.3).
  SipResponse affiliation_notify(const SipMessage &message);
  // INVITE from the trusted core: MCData, MCVideo, re-INVITE, replacement and new calls.
  SipResponse incoming_clear_invite(const SipMessage &message);
  // re-INVITE of the emergency private call (TS 24.379 clause 11.1.1.2.1.3).
  SipResponse private_call_reinvite(const SipMessage &message);
  // re-INVITE of the active group call (TS 24.379 clause 10.1.2.2.1.2).
  SipResponse group_call_reinvite(const SipMessage &message);
  // New group call (TS 24.379 clause 10.1.1.2.1.2, clause 10.1.2.2.1.6).
  SipResponse incoming_group(const SipMessage &message);
  // BYE from the trusted core: the release reasons it carries.
  SipResponse incoming_clear_bye(const SipMessage &message);

  SipResponse incoming_private(const SipMessage &message, const McpttInfo &info);

  // Take an accepted private or first-to-answer call as this client's call (TS 24.379 clause 11.1.1.2.1.2).
  void adopt_incoming_private(const SipMessage &message, const McpttInfo &info,
                              const std::optional<keying::KeyMessage> &key, bool first_to_answer);
  // Name this dialog in the answer to a call (or [reinvite]: a re-INVITE, clause 11.1.1.2.1.3 5A)) announcing a
  // transfer (TS 24.379 clause 6.2.3.2.1).
  void name_transfer_dialog(SipResponse &response, const SipMessage &message, const McpttInfo &info,
                            bool reinvite = false);

  SipResponse incoming_ambient(const SipMessage &message, const McpttInfo &info);

  SipResponse incoming_adhoc(const SipMessage &message, const McpttInfo &info);

  // ---- Ad hoc group calls, functional aliases, private call services and private calls (mcptt/adhoc.cpp,
  // mcptt/functional_alias.cpp, mcptt/private_services.cpp, mcptt/private_call.cpp) ----
  void adhoc_call(const std::string &arguments);

  void functional_alias_command(const std::string &arguments);
  void publish_functional_alias(const std::string &action, const std::vector<std::string> &aliases, bool take_over);

  void send_alias_publish(const std::string &action, const std::vector<std::string> &aliases,
                          const std::set<std::string> &listed, const std::string &expires, bool take_over);
  std::vector<std::string> settle_alias_outcomes(Json &last, const std::map<std::string, std::string> &statuses,
                                                 bool handled, std::set<std::string> &wanted);
  void alias_status_subscribe(bool fetch = false);

  void alias_status_command(const std::string &action, const std::vector<std::string> &arguments);
  SipResponse alias_status_notify(const SipMessage &message);
  void alias_users_command(const std::string &action, const std::vector<std::string> &arguments);
  SipResponse alias_users_notify(const SipMessage &message);

  void send_service_message(const std::string &target, McpttInfo info,
                            std::function<void(const SipResponse &)> done = {});

  void report_followup(bool success);

  void service_message(const McpttInfo &info);

  // Remotely initiated group call request at the target client (TS 24.379 clause 10.1.5.2.2).
  void remote_group_call_request(const McpttInfo &info, const std::string &from);
  // The group call of a remotely initiated group call request placed (or placed again, clause 10.1.1.2.1.1 p5 4)).
  void place_remote_group_call();
  // TS 24.379 clause 10.1.1.2.1.1 p5: the INVITE of a remotely initiated group call refused 403 "120 user is not
  // affiliated to this group": 1) the affiliation of clause 9.2.1.2, 2) its failure, 3) the NOTIFY that decides
  // whether 4) the session is initiated again. remote_call_affiliation_: the group and the PUBLISH's <p-id> it waits
  // for (none: nothing pending).
  void remote_call_affiliate(const std::string &group);
  void remote_call_affiliation_outcome(const std::string &publication_id, bool published, bool group_affiliated);
  struct RemoteCallAffiliation {
    std::string group, p_id;
  };
  std::optional<RemoteCallAffiliation> remote_call_affiliation_;
  // How long the NOTIFY of 3) is waited for (the clause sets no time; 64*T1, RFC 3261 Timer F).
  static constexpr std::uint64_t remote_call_affiliation_wait_ms = 32000;
  // Remotely initiated, transfer or forwarding private call request at the target (TS 24.379 clause 11.1.7.2.2).
  void private_call_service_request(const McpttInfo &info, const std::string &type, const std::string &from);
  // The forwarding lists of a forwarded call written into its MCPTT-Info <anyExt> (TS 24.379 clause 11.1.1.2.1.1 14C)
  // e) ii) C), D)).
  static void add_forwarding_lists(std::vector<BodyPart> &parts, const ForwardingLists &lists);
  // TS 24.379 clause 11.1.1.2.1.1 (on-demand) and clause 11.1.1.2.2.1 (REFER over the pre-established session), the
  // 480 "175 call is forwarded" to a private call to target: wait for the forwarding request (1)), and without one
  // the forwarding private call response "fail" (2) to 4)).
  void await_forwarding_request(const std::string &target);
  // TS 24.379 clause 11.1.5.2.3: the 200 (OK) to the call from the user asked to call back is sent.
  void callback_call_answered();
  // Response to this client's own private call service request (TS 24.379 clause 11.1.8.2.1).
  void service_response_received(const McpttInfo &info, const std::string &type);

  void announced_transfer(const std::string &target, const std::string &action);
  // TS 24.379 clause 11.1.8.2.3 step 3: the transfer announced by re-INVITE to the held user.
  void announce_to_held();
  // The current and the held call change places; replaces is the new current call's target dialog.
  void swap_held_call(std::string replaces, const std::string &state);

  // Ends the current call of a transfer (BYE, or REFER "BYE" over the pre-established session), and its held call.
  void end_transfer_call();
  void end_held_call(const CallSnapshot &held);

  void resume_held();

  void private_service_command(const std::string &cmd);

  void adhoc_alert(const std::string &arguments);

  void adhoc_modify(const std::string &arguments);

  void private_call(const std::string &arguments, bool to_alias = false);

  // MCPTT information, priority headers and resource list of a private call request (TS 24.379 clause 11.1.1.2.1.1).
  std::vector<BodyPart> private_call_parts(const std::string &target, bool to_alias, bool emergency, bool alert,
                                           std::vector<SipHeader> &headers);
  // Responses to a private call request (TS 24.379 clause 11.1.1.2.1.1).
  void private_call_response(const std::string &target, const SipResponse &response);
  // 2xx to a private call request: announced transfer, call-back and emergency state.
  void private_call_answered(const std::string &target, const SipResponse &response);
  // TS 24.379 clause 11.1.8.2.3 step 2 b): the target's <replaces-header-value> in the 2xx to the announcing call.
  void announced_target_answered(const std::string &target, const SipResponse &response);
  // 300 for a functional alias: call the selected MCPTT ID.
  void private_call_alias_redirect(const SipResponse &response);
  // 488 with a KMS Redirect Response (TS 33.180 clause 5.2.8.2.5): key the PCK again.
  void private_emergency_granted(const SipResponse &response);

  void private_emergency_refused();

  void private_call_kms_redirect(const std::string &target, const SipResponse &response);

  void first_to_answer_call(const std::string &arguments, bool to_alias = false);

  void ambient_call(const std::string &arguments);

  // ---- MCVideo client, mcvideo/service.cpp (TS 24.281), sharing this UE's SIP registration (clause 7.1).
  // Service authorisation by PUBLISH (clause 7.2.2) and affiliation (clause 8.2.1), in the
  // MCVideo namespaces, to the MCVideo server's PSI.
  bool mcvideo_enabled() const { return cfg_.contains("mcvideo"); }

  std::string mcvideo_user() const { return cfg_.at("mcvideo").at("user_id"); }

  std::string mcvideo_service_uri() const { return cfg_.at("mcvideo").at("service_uri"); }

  // The selected group: the configured one until the user selects another (mcvideo-group, mcvideo_select_group) or a
  // remote change of the selected group (TS 24.281 clause 9.2.4.2.2) replaces it.
  std::string mcvideo_selected_group_;
  void mcvideo_select_group(const std::string &group, bool affiliate);

  std::string mcvideo_group() const;

  // ---- MCVideo security, mcvideo/service.cpp (TS 24.281 clause 4.7, TS 33.180): its own key client, CSK and key
  // contexts, with the MCVideo CS-IDs, apart from the MCPTT ones.
  std::unique_ptr<KeyClient> mcvideo_keys_;
  ProtectedCall mcvideo_protection_{true};
  // TS 24.281 clause 6.6: the MCVideo CSK is also the XPK of MCVideo signalling protection.
  std::optional<keying::KeyMessage> mcvideo_csk_;
  std::string mcvideo_csk_upload_, mcvideo_key_subscription_;

  std::optional<keying::KeyMessage> mcvideo_offer_pck(const std::string &target);
  // TS 24.281 clause 6.2.8.3.9 (on network): the KMS URI associated with an MCVideo ID, and where it came from
  // ("user-profile" or "initial-configuration").
  std::pair<std::string, std::string> mcvideo_target_kms(const std::string &target) const;
  // TS 33.180 clause 5.2.8.2.5: the receiver KMS selected after a KMS Redirect Response, for the next PCK to that
  // target; the KRRs followed for the current call request, and the call to place again with the selected KMS.
  std::pair<std::string, std::string> mcvideo_redirect_kms_;
  unsigned mcvideo_krr_count_ = 0;
  bool mcvideo_krr_retry_ = false;
  std::function<void()> mcvideo_private_retry_;
  Json mcvideo_last_krr_ = nullptr;
  // TS 33.180 clause 5.2.8.2.5: on a 488 with a KMS Redirect Response to a private call INVITE, the KMS selection; true
  // when the call is placed again with the selected KMSs.
  bool mcvideo_kms_redirect(unsigned generation, const SipResponse &response);

  void mcvideo_bind_pck(const keying::KeyMessage &key, bool initiator);

  void mcvideo_subscribe_keys();

  std::string mcvideo_key_group_;
  std::int64_t mcvideo_key_refresh_at_ = 0;

  SipResponse mcvideo_key_notify(const SipMessage &message);

  // TS 33.180 clause 5.7 and TS 24.281 clause 4.7.1: the GMK of every MCVideo group the user may call or be called on
  // (its affiliated groups, regroups and temporary groups), each through its own GKTP subscription to the MCVideo
  // server (TS 24.481 clause 6.3.13.2.1); a group call's media use the key of the call's group.
  std::map<std::string, keying::KeyMessage> mcvideo_group_keys_;              // key group -> latest GMK
  std::map<std::string, std::string> mcvideo_extra_key_subscriptions_;       // key group -> dialog
  std::map<std::string, std::int64_t> mcvideo_extra_key_refresh_at_;        // dialog -> refresh time
  std::set<std::string> mcvideo_wanted_key_groups_;                          // groups called without a key yet
  std::set<std::string> mcvideo_closing_key_subscriptions_;                  // ended, until their final NOTIFY
  std::string mcvideo_key_group_of(const std::string &group) const;
  bool mcvideo_use_group_key(const std::string &group);
  void mcvideo_update_key_subscriptions();
  // TS 24.281 clauses 22.2.2.1.1 (2xx step 3) and 22.2.2.1.2 step 8 with TS 33.180 clause 5.7: the preconfigured
  // groups whose security related information keys end-to-end protected MCVideo ad hoc group calls: the configured
  // ones (mcvideo.adhoc_security_groups, else mcptt.adhoc_security_groups) and those a <preconfigured-group-id>
  // named; their GMKs are subscribed to (mcvideo_update_key_subscriptions).
  std::set<std::string> mcvideo_adhoc_security_groups_;
  std::vector<std::string> mcvideo_configured_adhoc_security_groups() const;
  bool mcvideo_use_adhoc_security(const std::string &preconfigured);
  // The group whose GMK keys the call in progress (or, without one, the selected group's).
  std::string mcvideo_call_key_group() const;
  void mcvideo_refresh_extra_key_subscription(const std::string &dialog);
  bool mcvideo_key_dialog(const std::string &dialog) const;
  // A group call asked for before its group's GMK is held (a chat group joined with implicit affiliation, a new
  // temporary group): it is placed once the key arrives, and fails if the key subscription is refused or ended.
  struct McvideoKeyWait {
    std::string key_group;
    std::int64_t deadline_ms = 0;
    std::function<void()> place;
  };
  std::optional<McvideoKeyWait> mcvideo_key_wait_;
  void mcvideo_key_wait_done(const std::string &key_group, bool installed);

  bool mcvideo_authorized_ = false, mcvideo_affiliated_ = false, mcvideo_status_known_ = false;
  bool mcvideo_desired_affiliation_ = true;
  std::string mcvideo_auth_etag_, mcvideo_affiliation_etag_, mcvideo_subscription_;
  std::string mcvideo_sent_pid_, mcvideo_received_pid_;
  std::set<std::string> mcvideo_groups_;
  // The groups this client asks to be affiliated to besides its configured group;
  // a PUBLISH carries the client's whole set (clause 8.2.1.2).
  std::set<std::string> mcvideo_extra_groups_;
  // The configured group, when the client left it on exit from its group geographic area (TS 24.281 clause 11.2.1.4
  // 2b) while other groups stay affiliated: left out of every PUBLISH until the area is entered again.
  bool mcvideo_left_selected_ = false;
  Json mcvideo_last_result_; // the outcome of the last authorisation or affiliation request

  void mcvideo_request(const std::string &event_name, const std::vector<BodyPart> &parts,
                       std::vector<SipHeader> headers, std::function<void(const SipResponse &)> done);

  void mcvideo_result(const std::string &action, const SipResponse &response);

  void mcvideo_authorize(const std::string &token = {}, std::uint64_t csk_outlive_unix = 0);

  // granted: told whether the subscription was granted (TS 24.281 clause 9.2.4.2.2 step 1 b), group_selection.cpp).
  void mcvideo_subscribe(std::function<void(bool)> granted = {});

  SipResponse mcvideo_affiliation_notify(const SipMessage &message);

  void mcvideo_affiliate(bool affiliate, const std::string &group = {});
  void mcvideo_publish_affiliation(bool affiliate, const std::vector<std::string> &added, const std::string &group);
  // TS 24.281 clauses 8.2.1.2 and 8.2.1.5 3): affiliate to the groups of `affiliate` not affiliated and de-affiliate
  // from the groups of `leave` affiliated, the rest of the affiliation kept, in one PUBLISH; false: nothing to change.
  bool mcvideo_change_affiliation(const std::vector<std::string> &affiliate, const std::vector<std::string> &leave);

  void mcvideo_command(const std::string &cmd);

  // "mcvideo-private": a private call with its options (TS 24.281 clause 10.2.2.2.1).
  void mcvideo_private_command(const std::string &argument, std::istringstream &words);
  // "mcvideo-adhoc-alert": ad hoc group emergency alert or its cancellation (TS 24.281 clause 12.1A.1.1).
  void mcvideo_adhoc_alert_command(const std::string &argument, std::istringstream &words);
  // "mcvideo-fa-bind", "mcvideo-fa-unbind": alias to group binding (TS 24.281 clause 20.4.2.1.2).
  void mcvideo_alias_binding_command(const std::string &verb, const std::string &argument, std::istringstream &words);
  // "mcvideo-regroup create|remove": regroup using a preconfigured group (TS 24.281 clause 21.2.1.1).
  void mcvideo_regroup_request_command(const std::string &argument, std::istringstream &words);
  // "mcvideo-adhoc": ad hoc group call to users or by criteria (TS 24.281 clause 22.2.2.1.1).
  void mcvideo_adhoc_command(const std::string &argument, std::istringstream &words);
  // TS 24.281 clause 22.2.6.1.1: mcvideo-adhoc-modify add|remove <MCVideo ID>... | criteria <criteria>.
  void mcvideo_adhoc_modify(const std::string &arguments);
  // "mcvideo-answer", "mcvideo-reject": answer a ringing call (TS 24.281 clause 10.2.2.2.2).
  void mcvideo_answer_command(const std::string &verb);
  // "mcvideo-receive", "mcvideo-stop-receiving": reception control requests (TS 24.581 clause 6.2.5).
  void mcvideo_reception_command(const std::string &verb);
  // "mcvideo-hangup": release the MCVideo call.
  void mcvideo_hangup_command();
  void mcvideo_adhoc_release_command();

  void mcvideo_status();

  // ---- MCVideo calls, mcvideo/call.cpp and mcvideo/session.cpp ----
  // The MCVideo group call (TS 24.281 clause 9.2.1) with transmission control (TS 24.581
  // clause 6.2) and H.264 video (TS 26.281). One MCVideo call at a time, beside MCPTT. The
  // client transmits the test pattern while it holds the permission to transmit, and
  // decodes what the media distribution function relays to it.

  //------------------------------------------------------------------------------
  // TS 24.281 clause 9.2.1 (group call), clauses 10.2.2, 12.2, 13.2 and 15.2.1 (private, video pull, video push
  // and ambient viewing calls), TS 24.581 clause 6.2: the state of the one MCVideo call.
  struct McvideoCall {
    std::string dialog, group, state = "idle", transmitter;
    std::string type = "prearranged", peer; // prearranged, chat or private; the other party of a private call
    // Functional aliases (TS 24.281 clause 20): the caller's, the alias this call was placed to or
    // received by, whether it was placed to an alias (answered by a 300), its
    // commencement mode for the call that follows the 300, and the participants' aliases.
    std::string calling_alias, called_alias, mode;
    bool to_alias = false;
    // The PCK of a protected one-to-one call (TS 33.180 clause 7.4.1), ended with the call.
    std::uint32_t pck_id = 0;
    std::map<std::string, std::string> participant_aliases;
    // A private call that is a one-to-one video push or pull (TS 24.281 clauses 13.2, 12.2): its
    // <session-type>. The pushing caller or the pulled callee transmits.
    std::string video_mode;
    // An ambient viewing call (TS 24.281 clause 15.2.1): its type ("remote-init" or
    // "local-init"), this client's role ("viewing" or "viewed-to"), whether the
    // release feature capability was received (annex D.3), and the server's
    // <release-reason> in a BYE.
    std::string ambient_type, ambient_role, release_reason;
    bool may_release = true;
    // TS 24.281 clause 15.2.1.2 step 8: the ambient viewing INVITE carried Alert-Info "<file:///dev/null>".
    bool null_alert = false;
    unsigned generation = 0;                   // matches a late INVITE response to this call
    std::string priority = "normal";           // emergency, imminent or normal, as the server last said (clause 4.6)
    // TS 24.281 clauses 6.2.8.3.2 to 6.2.8.3.7: the MCVideo private emergency alert state of a private call ("MVPEA 1:
    // no-alert" to "MVPEA 4: Emergency-alert-cancel-pending"), and the state before a pending cancellation (clause
    // 10.2.2.2.4, a refusal without a body reverts it).
    int alert_state = 1, alert_state_before = 1;
    // An emergency group call whose INVITE carried this user's emergency alert (<alert-ind> "true", TS 24.281 clause
    // 6.2.8.1.1 step 2): its final response sets the MCVideo emergency alert state (clauses 6.2.8.1.4, 6.2.8.1.5).
    bool group_alert = false;
    bool broadcast = false;                    // a broadcast group call (<broadcast-ind>, TS 24.281 clause 9.2.1.2.1.1)
    std::optional<SipResponse> pending_answer; // a ringing private call (manual commencement)
    std::string priority_requested;            // an emergency or imminent peril ad hoc call before its 2xx
    std::string adhoc_criteria;                // the participant criteria an ad hoc call was set up with
    bool modify_pending = false;               // an ad hoc participants modification awaits its response
    // TS 24.281 clause 22.2.2.1.2 step 8: the preconfigured group (<preconfigured-group-id>) whose security information
    // an invited ad hoc group call uses; step 3: the Resource-Priority of the invitation.
    std::string security_group, resource_priority;
    MediaDescription local;
    std::optional<MediaDescription> remote;
    std::unique_ptr<UdpSocket> audio, video, control;
    // The call is over the MCVideo pre-established session (mcvideo/pre_established.cpp): its dialog is a local
    // identifier ("mcvideo-pre-call-..."), its media are the session's, and its end gives them back to the session.
    bool over_pre = false;
    // Transmission control that arrives before the SDP answer: with a participating
    // server in the path, the grant of an implicit request (TS 24.581 clause 6.4) can
    // overtake the 200 (OK) the SIP core carries. Held until the answer names its source.
    std::vector<Datagram> early_control;
    bool granted = false, requesting = false;
    // TS 24.281 clause 12.2.2.2 step 1 (and clause 15.2.1.1 step 13 for the viewed-to client): the callee's request to
    // transmit, sent as a Transmission Request once the call is active when the offer had no mc_implicit_request to
    // accept (TS 24.581 clause 14.3.1: an answer has no fmtp parameter the offer had not).
    bool request_on_active = false;
    std::uint32_t video_ssrc = 0, frame = 0;
    // TS 24.581 clause 6.2.4.4.6 step 2: the Audio SSRC of the Transmitting User a Transmission Granted gave (this
    // client sends no audio RTP; kept for the status).
    std::uint32_t audio_ssrc = 0;
    // TS 24.581 clause 14.4: the "mc_audio_ssrc" and "mc_video_ssrc" of the SDP answer, the SSRCs to use when the
    // implicit transmission request is granted (TS 24.281 clause 6.2.1 NOTEs 2 and 3); 0 when the answer gave none.
    std::uint32_t answer_audio_ssrc = 0, answer_video_ssrc = 0;
    // TS 24.581 clause 14.2.4: the initial offer carried "mc_granted"; an "mc_granted" in the answer to another offer
    // is discarded (clause 14.4).
    bool offered_granted = false;
    // TS 24.581 clauses 14.3.3, 14.3.6 and 14.4: the negotiated maximum transmission and reception priorities this
    // client may request (Transmission Priority / Reception Priority fields, clauses 6.2.4.3.2 and 6.2.5.3.3); none
    // (the default priority, clause 12.1.2.2 NOTEs 1 and 2) when not negotiated. answered_offer: the last SDP
    // exchange of the call answered the server's offer (this client the answerer), so the media that follow are
    // that offer.
    std::optional<std::uint8_t> negotiated_priority, negotiated_reception_priority;
    bool answered_offer = false;
    std::uint32_t received_ssrc = 0; // the transmitting user's video SSRC being decoded
    // Decoding starts at an IDR picture: at a new stream, on joining late and on
    // resuming reception. Pictures before it are skipped, not undecodable.
    bool awaiting_key = true;
    unsigned skipped_before_key = 0;
    std::uint16_t sequence = 0;
    std::uint64_t next_frame = 0;
    std::unique_ptr<video::Encoder> encoder;
    std::unique_ptr<video::Decoder> decoder, reference;
    video::Depacketizer depacketizer;
    unsigned sent = 0, received = 0, undecoded = 0, revocations = 0;
    // RTP video discarded outside 'U: has permission to receive' (TS 24.581 clauses 6.2.5.1, 6.2.5.5.5 step 4).
    unsigned rtp_discarded = 0;
    std::optional<unsigned> queue_position; // from Queue Position Info (TS 24.581 clause 9.2.12)
    unsigned queue_cancellations = 0;       // queued requests the server cancelled (TS 24.581 clause 6.2.4.9.6)
    // TS 24.581 clauses 11.1.1 and 11.2.1: the transmission participant's timers T100 to T104 and counters C100 to
    // C104 (mcx::transmission::ParticipantTimers), for a call with transmission control once its media are
    // negotiated; and the timeouts given to the user (clauses 6.2.4.4.4, 6.2.4.6.3, 6.2.4.9.8, 6.2.5.4.4, 6.2.5.6.3).
    std::optional<transmission::ParticipantTimers> timers;
    std::vector<std::string> timeouts;
    // TS 24.281 clause 9.2.3: the session's focus URI and the conference event subscription to it.
    std::string session_uri, conference_subscription;
    std::map<std::string, std::string> participants; // MCVideo ID -> RFC 4575 status
    std::optional<std::uint32_t> conference_version; // RFC 4575 section 4.6: of the last notification applied
    // Reception control (TS 24.581 clause 4.1.1.2): transmissions announced by Media Transmission Notification
    // (on-network) or Media Reception Notification, and whether this client receives the current one.
    unsigned reception_notifications = 0;
    unsigned reception_ends = 0; // receptions ended or overridden by the server (TS 24.581 clauses 6.2.5.5.4, 6.2.5.5.5)
    bool receiving = true;
    // The transmitting user's SSRCs from the Media Transmission Notification (TS 24.581 clause 6.2.5.3.2 step 3).
    std::uint32_t transmitter_audio_ssrc = 0, transmitter_video_ssrc = 0;
    std::uint16_t reception_reject_cause = 0;
    std::uint16_t revoke_cause = 0;
    // "<SSRC>:<RTP timestamp>" -> checksum of the picture, sent or received.
    Json sent_frames = Json::object(), received_frames = Json::object();
  };

  std::optional<McvideoCall> mcvideo_call_;
  // Live video for an agent (mcvideo.live, mcvideo/live_video.cpp; off unless configured): I420 pictures of the
  // configured size written to a FIFO are transmitted in place of the test pattern, the latest one at each frame.
  int live_video_fd_ = -1;
  std::vector<std::uint8_t> live_video_partial_;
  std::optional<video::Frame> live_video_frame_;
  unsigned live_video_frames_ = 0;
  std::uint64_t live_video_at_ = 0;
  // Received video for the client page (mcvideo.live_receive, mcvideo/live_video.cpp; off unless configured): each
  // received H.264 picture, from an IDR picture on, goes to a local UDP port for the browser to decode.
  std::unique_ptr<UdpSocket> live_receive_;
  std::string live_receive_host_;
  std::uint16_t live_receive_port_ = 0;
  unsigned live_receive_dropped_ = 0;
  // The dialogs of MCVideo calls this client ended (mcvideo_end_call) before the SIP stack reported their end: they
  // stay the MCVideo service's until it does, so that a late state (the CONFIRMED of an answer refused in its media
  // callback) or media of theirs never reaches the MCPTT call.
  std::set<std::string> mcvideo_closing_;

  // A state or the media of an MCVideo dialog in mcvideo_closing_ is consumed; its DISCONNECTED ends the entry.
  bool mcvideo_closing(std::string_view dialog, SipCallState state) {
    const auto found = mcvideo_closing_.find(std::string(dialog));
    if (found == mcvideo_closing_.end()) return false;
    if (state == SipCallState::disconnected) mcvideo_closing_.erase(found);
    return true;
  }
  // Test aid ("mcvideo-refuse-control-ssrc"): the next MCVideo answer's transmission control SSRC is refused as if
  // already used under the CSK (mcvideo_media), to exercise the refusal while an MCPTT call goes on; once.
  bool mcvideo_refuse_control_ssrc_ = false;

  // Helper: while a new call in mcvideo_call_ is set up (offer, keys, INVITE), a throw drops it again, so that a
  // failed attempt does not leave "an MCVideo call is in progress" behind.
  struct McvideoCallSetup {
    std::optional<McvideoCall> &call;
    int exceptions = std::uncaught_exceptions();

    explicit McvideoCallSetup(std::optional<McvideoCall> &held) : call(held) {}

    McvideoCallSetup(const McvideoCallSetup &) = delete;
    McvideoCallSetup &operator=(const McvideoCallSetup &) = delete;

    ~McvideoCallSetup() {
      if (std::uncaught_exceptions() > exceptions) call.reset();
    }
  };

  // ---- MCVideo pre-established session (mcvideo/pre_established.cpp; decision D3 of the TS 24.281 step 6) ----
  // TS 24.281 defines the calls over a pre-established session (clauses 6.2.5.2, 15.2.2, 22.2.x.2) but not the session
  // itself (clause 22.2.2.2 Editor's Note) nor its media plane call control (clauses 15.2.2.1 and 15.2.2.5 Editor's
  // Notes, TS 24.581 has none): the session is set up as TS 24.379 clause 8.2.1 does it, with the MCVideo ICSI and the
  // MCVideo media of TS 24.281 clause 6.2.1, on ports of its own (mcvideo.pre_established.media; by default the call
  // ports + 10), so that on-demand calls go on beside it. A call over it takes its sockets and negotiated media (the
  // MCVideo call in mcvideo_call_, McvideoCall::over_pre) and gives them back at its end. The call is established when
  // the final 2xx to its REFER comes (the participating function answers the REFER once the controlling function has
  // answered the call, TS 24.281 clause 22.3.2.2.1 2xx steps; the Contact of that 2xx is the MCVideo session identity,
  // as the 2xx of an on-demand call's INVITE gives it) and ends on the 2xx to the REFER "BYE" of clause 6.2.5.2 or on
  // a SIP INFO with a <release-reason> in the session's dialog (clause 15.2.2.4).
  struct McvideoPreSession {
    std::string dialog, uri, state = "establishing"; // "establishing", "established", "releasing"
    MediaDescription local;
    std::optional<MediaDescription> remote;
    std::unique_ptr<UdpSocket> audio, video, control; // none while a call holds them
    std::string replaced_by; // the dialog of an INVITE with Replaces naming the session (TS 24.281 6.2.3.1.1 9))
  };
  std::unique_ptr<McvideoPreSession> mcvideo_pre_;
  [[nodiscard]] Json mcvideo_pre_ports() const;
  [[nodiscard]] std::string mcvideo_pre_target() const;
  // "mcvideo-pre-establish" / "mcvideo-pre-release".
  void mcvideo_pre_establish();
  void mcvideo_pre_release();
  [[nodiscard]] bool mcvideo_pre_usable() const;
  bool mcvideo_pre_state(std::string_view dialog, SipCallState state);
  bool mcvideo_pre_media(std::string_view dialog, const MediaDescription &media);
  // A request in the session's dialog (TS 24.281 clauses 15.2.2.4, 22.2.2.2.1 re-INVITE, 22.2.2.2.2); none when not.
  std::optional<SipResponse> mcvideo_pre_request(const SipMessage &message);
  // The new call in mcvideo_call_ takes the session's media (its sockets, local and remote media).
  void mcvideo_pre_take_media(McvideoCall &call);
  void mcvideo_pre_return_media(McvideoCall &call);
  // TS 24.281 clause 15.2.2.1: an ambient viewing call over the session; clauses 22.2.2.2.1 and 22.2.5.2.1: an ad hoc
  // group call over it (from a list, criteria, or rejoined by its session identity).
  void mcvideo_pre_ambient_call(const std::string &target, const std::string &type);
  void mcvideo_pre_adhoc_refer(const std::vector<std::string> &targets, const std::string &criteria,
                               const McpttInfo &info, const std::vector<SipHeader> &priority_headers,
                               const std::string &rejoin_uri);
  void mcvideo_pre_refer_answered(unsigned generation, const SipResponse &response);
  // TS 24.281 clause 6.2.5.2 (release; clause 15.2.2.3 for an ambient viewing call; clause 22.2.3.2.1 with the Reason
  // for the release of an ad hoc group session for all) and clause 22.2.4.2.1 (leave): the REFER "BYE".
  void mcvideo_pre_release_call(const std::string &reason, bool release_for_all);
  void mcvideo_pre_status();
  std::vector<SipHeader> mcvideo_pre_refer_headers(std::vector<SipHeader> headers) const;

  Json mcvideo_last_call_;
  // Conference subscriptions of ended calls: their final NOTIFY is still answered 200.
  std::set<std::string> mcvideo_retired_subscriptions_;
  // RFC 6665 section 4.1.2.3: the subscriptions the log-off ended, until their final NOTIFY.
  std::set<std::string> ending_subscriptions_;
  // The reg event subscription's dialog, its document version (RFC 3680 section 5.2), the generation of the
  // subscription and the tokens of its refresh and of a reregistration asked by the network.
  std::string reg_subscription_;
  std::optional<std::string> reg_version_;
  std::uint64_t reg_generation_ = 0, reg_refresh_token_ = 0, reg_reregister_token_ = 0, reg_valid_until_ = 0;
  // The initial subscription's duration and whether a NOTIFY gave the expiry since the last SUBSCRIBE (TS 24.229
  // clause 5.1.1.3); the duration of the previous registration (clause 5.1.1.4.1), from its 200 (OK).
  std::uint64_t reg_duration_s_ = 0, registration_duration_s_ = 0;
  bool reg_notify_expiry_ = false;
  // The Call-ID of this client's current registration (its REGISTER's, from the 200 (OK)): a reginfo <contact> with
  // another callid (RFC 3680 section 5.1) is not "belonging to this UE" (TS 24.229 clause 5.1.1.7).
  std::string registration_call_id_;
  // The CSeq of that REGISTER: a reginfo <contact> of this client's binding with a lower cseq describes an earlier
  // registration of it (client_rules::stale_reg_contact).
  std::uint64_t registration_cseq_ = 0;
  // Emergency alerts (TS 24.281 clause 11.2): this user's, and those received by origin.
  bool mcvideo_alerting_ = false;
  Json mcvideo_alerts_ = Json::object(), mcvideo_alert_result_;
  // The MCVideo emergency alert state (TS 24.281 annex G.5) of this user's emergency alert, sent with an emergency
  // group call or alone (clause 11.2.1): 1 "MVEA 1: no-alert", 2 "MVEA 2: emergency-alert-confirm-pending", 3 "MVEA 3:
  // emergency-alert-initiated", 4 "MVEA 4: Emergency-alert-cancel-pending"; mcvideo_alerting_ is true in 3 and 4.
  int mcvideo_group_alert_state_ = 1;
  // The generation of the emergency group call whose INVITE carried that alert: its final response sets the state
  // even when the failed INVITE's dialog has ended the call first (SipCallState::disconnected comes first).
  unsigned mcvideo_group_alert_generation_ = 0;
  void mcvideo_set_group_alert_state(int state);
  // The MCVideo emergency state (TS 24.281 annex G.1): set by an emergency alert or an emergency group or private
  // call the user initiates, cleared only by the cancellation of that alert or call (by its initiator, or of the alert
  // by an authorised user) or by the user clearing it manually; the release of the call does not clear it. While it
  // is set, every group call the user originates is an emergency group call (clause 6.2.8.1.1, NOTE 1).
  bool mcvideo_emergency_state_ = false;
  void mcvideo_set_emergency_state(bool set, const char *cause);

  std::vector<SipHeader> mcvideo_priority_headers(const McpttInfo &info) const;

  void mcvideo_note_priority(const McpttInfo &info);
  // TS 24.581 clauses 6.2.4.3.2 step 2b and 6.2.5.3.3 step 1b: the Transmission Indicator of a broadcast, emergency or
  // imminent peril call (none for a normal call).
  std::vector<FloorField> mcvideo_indicator_fields() const;
  // TS 24.581 clauses 6.2.4.3.2 / 6.2.4.4.3 and 6.2.5.3.3 / 6.2.5.4.3: the fields of a Transmission Request and of a
  // Receive Media Request: the Transmission Indicator and the requested priority, capped by the negotiated one.
  std::vector<FloorField> mcvideo_request_fields() const;
  std::vector<FloorField> mcvideo_reception_fields() const;
  // TS 24.581 clauses 14.2.3 and 14.2.6 with TS 24.484 clause 9.3.2.1 item 8 e) v): the configured priority of the
  // user (MCVideo user profile <MCVideo-group-call>/<Priority>; 0, the default priority, when absent), and the value
  // the client offers in "mc_priority" / "mc_reception_priority" (none when it is the default).
  unsigned mcvideo_configured_priority() const;
  std::optional<std::uint8_t> mcvideo_offered_priority() const;

  // own_alert: with the user's own emergency alert (an upgrade with an alert, clause 6.2.8.3.2 3); a cancellation of
  // the alert as well, clause 6.2.8.3.6) in a private call.
  void mcvideo_change_priority(bool emergency, bool enabled, const std::string &cancel_alert_of = {},
                               bool own_alert = false);
  // TS 24.281 clause 6.2.8.3.1.3: whether this is an authorised request for an MCVideo emergency alert to the user.
  bool mcvideo_private_alert_authorised(const std::string &target);
  // The MCVideo private emergency alert state of the private call (1 to 4), in the status document.
  void mcvideo_set_private_alert_state(int state);
  // TS 24.281 clause 6.2.8.3.7: an INFO of the controlling function in the dialog of a priority private call.
  void mcvideo_private_alert_info(const McpttInfo &info);
  // TS 24.281 clauses 6.2.8.3.4, 6.2.8.3.5 (upgrade) and 10.2.2.2.4 (cancellation): the private emergency alert state
  // after the final response to a re-INVITE of the private call.
  void mcvideo_private_alert_answer(const SipResponse &response, bool upgrade, bool alert_requested, bool third_party);

  // TS 24.281 clauses 11.2.1.1 and 11.2.1.2: the user's emergency alert or its cancellation; a cancellation of another
  // user's alert ([originated_by]), on [group] (the selected group when empty), with the group's in-progress emergency
  // state ([cancel_emergency]).
  void mcvideo_alert(bool enabled, const std::string &originated_by = {}, const std::string &group = {},
                     bool cancel_emergency = false);
  // The <originated-by> of the last emergency alert (cancellation) MESSAGE sent (empty: none, this user's own alert).
  std::string mcvideo_alert_sent_originated_by_;

  // TS 24.281 clause 9.2.5.2 (annex G.7): the MCVideo imminent peril group state of each group with one known
  // ("MVIG 1: no-imminent-peril", "MVIG 2: in-progress", "MVIG 3: cancel-pending", "MVIG 4: confirm-pending"), from the
  // imminent peril indications received and this user's requests and cancellations.
  Json mcvideo_imminent_groups_ = Json::object();
  void mcvideo_set_imminent_state(const std::string &group, int state);
  // TS 24.281 annex G.3, G.4 and G.8: per MCVideo group, the MCVideo emergency group state (MVEG, "MVEG 1:
  // no-emergency" to "MVEG 4: confirm-pending"), the MCVideo emergency group call state (MVEGC 1 to 3) and the MCVideo
  // imminent peril group call state (MVIGC 1 to 3), in the status document (mcvideo_emergency_groups,
  // mcvideo_emergency_group_calls, mcvideo_imminent_group_calls); a group without an entry is in the initial state 1.
  // The MCVideo imminent peril group state (annex G.7, MVIG 1 to 4) is mcvideo_imminent_groups_ above.
  enum class McvideoGroupState { mveg, mvegc, mvig, mvigc };
  Json mcvideo_emergency_groups_ = Json::object(), mcvideo_emergency_group_calls_ = Json::object(),
       mcvideo_imminent_group_calls_ = Json::object();
  int mcvideo_group_state(McvideoGroupState which, const std::string &group) const;
  void mcvideo_set_group_state(McvideoGroupState which, const std::string &group, int state);
  // TS 24.281 annex G.10 and G.11: the MCVideo emergency private priority state (MVEPP 1 to 4) and the MCVideo
  // emergency private call state (MVEPC 1 to 3) of the current (or last) private call, in the status document
  // (mcvideo_private_priority_state, mcvideo_private_call_state); a new private call starts in state 1.
  int mcvideo_mvepp_ = 1, mcvideo_mvepc_ = 1;
  void mcvideo_set_private_priority_state(int state);
  void mcvideo_set_private_call_state(int state);
  // The group or private call request whose final response is outstanding (clauses 6.2.8.1.4, 6.2.8.1.5, 6.2.8.3.4,
  // 6.2.8.3.5): its generation and its group (empty: a private call); the call may have ended before the response.
  unsigned mcvideo_priority_generation_ = 0;
  std::string mcvideo_priority_group_;
  // TS 24.281 clauses 6.2.8.1.4 / 6.2.8.1.5 (from clauses 9.2.1.2.1.1, 9.2.1.2.1.3, 9.2.2.2.1.1, 9.2.2.2.1.4): the
  // final response to a request for a group call on [group] while its MVEGC or MVIGC is requested or granted.
  void mcvideo_group_priority_answer(const std::string &group, const SipResponse &response);
  // TS 24.281 clauses 6.2.8.3.4 / 6.2.8.3.5 (from clauses 10.2.2.2.1, 10.2.2.2.5): the final response to a request for
  // an MCVideo emergency private call.
  void mcvideo_private_priority_answer(const SipResponse &response);
  // TS 24.281 clauses 9.2.1.2.1.2, 9.2.1.2.1.6, 9.2.2.2.1.2, 9.2.2.2.1.6 (group) and 10.2.2.2.2, 10.2.2.2.3 (private
  // call): the priority states set by the indications of a received INVITE or re-INVITE of the MCVideo call.
  void mcvideo_invited_priority(const McpttInfo &info);
  // TS 24.281 clause 6.2.8.1.13: a SIP INFO request in the dialog of a priority group call.
  void mcvideo_group_priority_info(const McpttInfo &info);
  // TS 24.281 clauses 6.2.8.1.17 and 6.2.8.1.18: the user releases a priority group or private call in progress or
  // being established.
  void mcvideo_priority_released();
  // The call's priority (emergency, imminent peril or normal) as a received request indicates it (the Transmission
  // Indicator, TS 24.581), without the state changes of mcvideo_invited_priority.
  void mcvideo_note_call_priority(const McpttInfo &info);
  // TS 24.281 clauses 11.2.1.2 (the <alert-ind-rcvd> receipt of this client's emergency alert or its cancellation)
  // and 11.2.1.3 (an emergency notification about a group): the MCVideo emergency alert state and the group states.
  void mcvideo_alert_notification(const McpttInfo &info);
  // The MCVideo emergency alert state before an in-progress emergency group state cancellation (TS 24.281 clauses
  // 9.2.1.2.1.4 and 9.2.2.2.1.3, 4xx step 3: it reverts to it).
  int mcvideo_group_alert_before_ = 1;
  // TS 24.281 annex G.14, G.15, G.17 and G.18: per ad hoc group this client takes part in, the MCVideo emergency
  // adhoc group state (MVEAG), imminent peril adhoc group state (MVIAG) and the call states MVEAGC and MVIAGC, set by
  // clause 22.2.2.1.2 steps 4 and 5 (and clauses 6.2.8.1.24, 6.2.8.1.25 for an ongoing call and its release).
  Json mcvideo_adhoc_groups_ = Json::object();
  void mcvideo_adhoc_priority(const McpttInfo &info);
  void mcvideo_adhoc_released(const std::string &group);
  Json &mcvideo_adhoc_states(const std::string &group);
  // TS 24.281 clause 22.2.7.1: the notifications of ad hoc group call redirection received (shown to the user).
  Json mcvideo_adhoc_redirections_ = Json::array();
  // TS 24.281 clause 9.2.5.2.1: cancel the in-progress imminent peril state of a group without an ongoing call
  // (SIP MESSAGE); with this client's call on the group, the re-INVITE of clause 9.2.1.2.1.5 instead.
  void mcvideo_imminent_cancel(const std::string &group);

  SipResponse mcvideo_message(const SipMessage &message);

  unsigned mcvideo_generation_ = 0;

  void mcvideo_invite_answered(unsigned generation, const SipResponse &response);

  // ports: the "audio_port", "video_port" and "control_port" to bind; mcvideo.media when none (the pre-established
  // session's own: mcvideo_pre_ports).
  McvideoCall new_mcvideo_call(const Json *ports = nullptr);
  // TS 24.581 clauses 14.2.4 and 14.5: the SDP offer of the call's initial INVITE (call.local with "mc_granted" when a
  // grant in the 200 (OK) is acceptable); sets call.offered_granted.
  MediaDescription mcvideo_initial_offer(McvideoCall &call) const;

  static std::string contact_uri_of(std::string_view contact);

  std::vector<SipHeader> mcvideo_call_headers() const;

  void mcvideo_private_call(const std::string &target, std::string mode, bool no_control = false,
                            bool emergency = false, const std::string &session_type = "private", bool to_alias = false,
                            const std::string &called_alias = {}, bool implicit = false, bool alert = false);

  void mcvideo_server_call(const std::string &session_type, const std::string &url = {});

  // ---- MCVideo functional aliases, mcvideo/functional_alias.cpp (TS 24.281 clause 20). The aliases the server confirmed
  // active for this user, the one presented in calls, and the last change's result.
  std::set<std::string> mcvideo_aliases_;
  // TS 24.281 clause 20.2.1.2 step 6 a): every PUBLISH lists the whole set wanted active; the last one sent is the base
  // of the next change until the NOTIFY with its p-id-fa (or, without a status subscription, its answer) arrives; then
  // the base is mcvideo_aliases_standing_, those the last NOTIFY lists "activated" or "activating" (one listed
  // "deactivating" is given up: listing it again activates it, clause 20.2.2.2.3 step 12 a).
  std::set<std::string> mcvideo_aliases_wanted_, mcvideo_aliases_standing_;
  std::string mcvideo_alias_publish_open_;
  // TS 24.281 clause 20.2.1.2 step 6 d): the aliases this user's status NOTIFY offered as "take-over-possible", and
  // those the user asked to take over before they were offered.
  std::set<std::string> mcvideo_takeover_possible_, mcvideo_takeover_wanted_;
  std::string mcvideo_alias_in_use_;
  Json mcvideo_fa_result_ = nullptr, mcvideo_redirect_ = nullptr;
  // A call placed to an alias, until its final response: generation, alias and mode.
  Json mcvideo_alias_call_ = Json::object();

  std::string mcvideo_presented_alias() const;

  // by_location: the change TS 24.281 clause 20.2.1.4 starts when a location criterion is met (not the user's).
  void mcvideo_functional_alias(const std::string &action, const std::vector<std::string> &aliases,
                                bool by_location = false);
  // TS 24.281 clause 20.2.1.4 with TS 24.484 clause 9.3.2.1 item 10: the functional aliases of the MCVideo user profile
  // with location criteria, whether the position was inside each criterion's area at the last position (by alias,
  // criterion and area; none before the first position), and the aliases activated by a location criterion.
  std::vector<McvideoProfile::FunctionalAlias> mcvideo_alias_rules_;
  std::map<std::string, bool> mcvideo_alias_area_inside_;

  // MCPTT location rules (mcptt/location_rules.cpp): TS 24.379 clause 9A.2.1.4 (functional aliases), clause 9.2.1.7.2
  // (the user profile's affiliation rules) and clause 9.2.1.7.3 (the group documents' geographic areas). Where the
  // client was in each rule's areas at the last position (none before the first), the last position, the areas of
  // the group documents read, the groups left for being outside their mandatory area, and those a rule affiliated.
  McpttProfileRules mcptt_location_rules_;
  std::map<std::string, bool> mcptt_rule_area_inside_;
  std::optional<location::Point> mcptt_last_position_;
  std::map<std::string, GroupGeographicAreas> group_areas_;
  std::set<std::string> area_left_groups_, rule_affiliated_groups_;
  // TS 24.379 clause 9A.2.1.2 (third paragraph): the functional aliases a location area trigger activated (clause
  // 9A.2.1.4), whose manual deactivation <manual-deactivation-not-allowed-if-location-criteria-met> may lock.
  std::set<std::string> mcptt_aliases_by_location_;
  void check_manual_alias_deactivation(const std::vector<std::string> &aliases);
  void take_profile_rules(const std::string &profile);
  bool rule_area_crossed(const std::string &key, const std::vector<location::Area> &areas, bool entry, double lat,
                         double lon);
  void mcptt_location_rules(const location::Point &position);
  bool rule_aliases_met(const McpttAffiliationRule &rule) const;
  void affiliation_rules_aliases_changed(const std::set<std::string> &before);
  void apply_affiliation_rules(const std::map<std::string, std::pair<bool, bool>> &fulfilled, const char *trigger);
  void note_group_areas(const std::string &group, const std::string &document);
  bool affiliation_allowed_here(const std::string &group) const;
  void mcptt_group_areas();
  void check_manual_deaffiliation(const std::vector<std::string> &groups) const;
  std::set<std::string> mcvideo_aliases_by_location_;
  void mcvideo_alias_location(const location::Point &position);

  // MCVideo rules based affiliation (mcvideo/location_rules.cpp): TS 24.281 clause 8.2.1.7.2 (the user profile's
  // affiliation rules, evaluated on a functional alias change, clause 20.2.1.3, and on the position for their location
  // criteria), clause 8.2.1.7.3 (the group documents' geographic areas) and clause 8.2.1.2 (the manual de-affiliation
  // lock). Where the client was in each rule's areas at the last position (none before the first), the last position,
  // the areas of the MCVideo group documents read, the groups left for being outside their mandatory area, and those a
  // rule affiliated.
  McpttProfileRules mcvideo_location_rules_;
  std::map<std::string, bool> mcvideo_rule_area_inside_;
  std::optional<location::Point> mcvideo_last_position_;
  std::map<std::string, GroupGeographicAreas> mcvideo_group_areas_;
  std::set<std::string> mcvideo_area_left_groups_, mcvideo_rule_affiliated_groups_;
  void take_mcvideo_profile_rules(const std::string &profile);
  bool mcvideo_rule_area_crossed(const std::string &key, const std::vector<location::Area> &areas, bool entry,
                                 double lat, double lon);
  void mcvideo_location_rules(const location::Point &position);
  bool mcvideo_rule_aliases_met(const McpttAffiliationRule &rule) const;
  void mcvideo_rules_aliases_changed(const std::set<std::string> &before);
  void mcvideo_aliases_changed(const std::set<std::string> &before);
  void mcvideo_apply_affiliation_rules(const std::map<std::string, std::pair<bool, bool>> &fulfilled,
                                       const char *trigger);
  bool mcvideo_affiliation_allowed_here(const std::string &group) const;
  void mcvideo_group_areas();
  void mcvideo_check_manual_deaffiliation(const std::vector<std::string> &groups);

  // TS 24.281 clause 20.2.1.3: status determination subscriptions, by dialog: the alias followed, or
  // empty for this user's own aliases. mcvideo_alias_users holds, per alias, the users
  // the last per-functional alias NOTIFY named; mcvideo_fa_notified the last p-id-fa.
  std::map<std::string, std::string> mcvideo_alias_dialogs_;
  Json mcvideo_alias_users_ = Json::object(), mcvideo_fa_notified_ = nullptr;
  bool mcvideo_alias_status_known_ = false;

  void mcvideo_alias_subscribe(const std::string &alias, bool fetch);

  void mcvideo_alias_unsubscribe(const std::string &alias);

  SipResponse mcvideo_alias_notify(const SipMessage &message);

  // ---- MCVideo ad hoc group emergency alert, mcvideo/location.cpp (TS 24.281 clause 12.1A.1): the alert state of
  // annex G.20
  // (1 none, 2 confirm pending, 3 initiated), this user's alert's ad hoc group, the
  // alerts received by ad hoc group identity, and the last response.
  int mcvideo_ah_mea_ = 1;
  std::string mcvideo_adhoc_alert_group_;
  // TS 24.281 clause 12.1A.1.5: the ad hoc group emergency alert's participant criteria as last confirmed.
  std::string mcvideo_adhoc_alert_criteria_;
  // TS 24.281 clause 12.1A.1.4: mcvideo-adhoc-alert modify <criteria>.
  void mcvideo_adhoc_alert_modify(const std::string &criteria);
  Json mcvideo_adhoc_alerts_ = Json::object(), mcvideo_adhoc_alert_result_ = nullptr;

  void mcvideo_adhoc_alert(const std::string &arguments);

  // ---- Location procedures of the MCVideo client, mcvideo/location.cpp (TS 24.281 clauses 18.3, 6.2.9). The
  // participating MCVideo function configures its own reporting; the UE's position
  // and radio identities are shared with the MCPTT and MCData sides.
  location::Reporter mcvideo_location_;
  std::string mcvideo_location_server_;
  bool mcvideo_location_logon_pending_ = false;
  Json mcvideo_location_received_ = Json::array(), mcvideo_location_sent_ = Json::array(),
       mcvideo_area_notices_received_ = Json::array(), mcvideo_location_result_ = nullptr;
  std::string mcvideo_location_request_;

  bool mcvideo_location_emergency() const;
  bool mcvideo_emergency_alert_location_available() const;
  std::string mcvideo_emergency_alert_location_xml() const;

  void mcvideo_send_location_report(location::Report report);

  std::optional<SipResponse> mcvideo_location_incoming(const SipMessage &message);

  void mcvideo_area_notice(const McpttInfo &info);

  void mcvideo_area_affiliation(const std::string &group, bool entered);

  void mcvideo_location_command(const std::string &cmd);

  void mcvideo_location_tick(std::uint64_t now);

  Json mcvideo_location_status() const;

  // ---- Remote change of the selected group, core/group_selection.cpp (TS 24.379 clause 10.1.4.2, TS 24.281 clause
  // 9.2.4.2), one implementation for MCPTT and MCVideo; the state is the service's ServiceProcedures.
  std::vector<SipHeader> service_message_headers(const ServiceProfile &service) const;

  void select_remote(const ServiceProfile &service, const std::string &target, const std::string &group);

  void selection_requested(const ServiceProfile &service, const McpttInfo &info);

  void selection_outcome(const ServiceProfile &service, const McpttInfo &info);

  void selection_affiliated(const ServiceProfile &service, bool affiliated);

  void selection_answer(const ServiceProfile &service, bool success);

  bool selection_affiliate(const ServiceProfile &service, const std::string &group);

  void selection_publish(const ServiceProfile &service, const std::string &group);

  bool selection_subscribed(const ServiceProfile &service) const;

  void selection_subscribe(const ServiceProfile &service, const std::string &group);

  bool selection_apply(const ServiceProfile &service, const std::string &group);

  void selection_affiliation_notified(const ServiceProfile &service, const std::string &publication_id,
                                      bool group_affiliated);

  std::string mcptt_sent_pid_; // the p-id of this client's last MCPTT affiliation PUBLISH (clause 9.2.1.2)

  // TS 24.281 clauses 20.4.2.1.2 and 20.4.2.1.3: a SIP MESSAGE with <request-type> "fa-group-binding-req",
  // <binding-ind>, the alias in <binding-fa-uri> or <unbinding-fa-uri>, and the groups
  // in a resource-lists body. A binding names an alias this client activated. The
  // result, with any Warning, is kept in mcvideo_binding_result.
  Json mcvideo_binding_result_ = nullptr;
  unsigned mcvideo_binding_requests_ = 0;

  void mcvideo_alias_binding(bool bind, const std::string &alias, const std::vector<std::string> &groups);

  // ---- MCVideo sessions, transmission control and video media (mcvideo/session.cpp) ----
  void mcvideo_regroup_command(const std::string &action, const std::string &tgi, const std::string &preconfigured,
                               const std::vector<std::string> &groups, const std::vector<std::string> &users);

  // TS 24.281 clauses 21.2.1.3, 21.2.1.4, 21.3.1.3 and 21.3.1.4: the regroups this user is told about,
  // by temporary group identity.
  Json mcvideo_regroups_ = Json::object(), mcvideo_regroup_result_;

  void mcvideo_regroup_notified(const Regroup &regroup);

  // [rejoin_uri]: TS 24.281 clause 22.2.5.1.1, the INVITE re-joins the ongoing ad hoc session of that identity.
  void mcvideo_adhoc_call(const std::vector<std::string> &targets, const std::string &criteria,
                          const std::string &priority = {}, const std::string &rejoin_uri = {});

  void mcvideo_ambient_call(const std::string &target, const std::string &type);
  // TS 24.281 clauses 15.2.1.1 p6 3), 15.2.1.2 8), 15.2.1.3 p3 2) and 15.2.1.4 p2 2): whether the MCVideo call is an
  // ambient viewing call this user gets no indication of (the viewed-to user, or an INVITE with Alert-Info
  // "<file:///dev/null>"); its call events are then reported as "mcvideo_ambient_<kind>", not as user indications.
  bool mcvideo_ambient_hidden() const;
  void mcvideo_call_event(std::string_view kind, const Json &detail = Json::object());

  static bool ambient_release_capability(const std::vector<SipHeader> &headers);

  // TS 24.281 clause 13.2.2.4: the <video-push-url> of the server's recording, from its SIP INFO.
  std::string mcvideo_push_url_;

  // TS 24.281 clauses 9.2.1.2.4.1 and 22.2.5.1.1: the last group or ad hoc group session this user left (its session
  // identity, group and type), for a re-join.
  std::string mcvideo_rejoin_uri_, mcvideo_rejoin_group_, mcvideo_rejoin_type_, mcvideo_rejoin_target_;
  // TS 24.281 clauses 7.2.2 6) and 7.2.3 4) (mcvideo/settings_affiliation.cpp): the poc-settings of this MCVideo
  // client. The settings and other-user affiliation procedures are mcvideo_procedures_ (core/settings_affiliation.cpp).
  std::string mcvideo_poc_settings();
  std::string mcvideo_client_filter();
  void mcvideo_rejoin_call();
  void mcvideo_group_call(bool implicit = false, const std::string &chat_group = {}, const std::string &priority = {},
                          const std::string &target_group = {}, bool alert = false);

  static bool one_to_one_video(const std::string &session_type);

  SipResponse mcvideo_invite(const SipMessage &message);

  SipResponse mcvideo_answer_invite(const SipMessage &message, const McpttInfo &info);

  // New MCVideo call from the server's invitation (TS 24.281 clause 10.2.2.2.2).
  void mcvideo_adopt_invited_call(const SipMessage &message, const McpttInfo &info);
  // Media protection of an invitation (TS 24.281 clause 4.7.1); the refusal, empty when the answer is protected.
  std::optional<SipResponse> mcvideo_accept_protection(const SipMessage &message, const McpttInfo &info,
                                                       MediaDescription &answer);

  bool mcvideo_media(std::string_view dialog, const MediaDescription &media);

  bool mcvideo_call_state(std::string_view dialog, SipCallState state);

  void mcvideo_subscribe_conference();
  void mcvideo_unsubscribe_conference();

  SipResponse mcvideo_conference_notify(const SipMessage &message);

  void mcvideo_end_call(const std::string &reason, bool dialog_ended = false);

  void mcvideo_start_sending(std::uint32_t ssrc);

  void mcvideo_send_control(transmission::Type type, std::vector<FloorField> fields = {});
  // Helper: encode, protect and send one transmission control packet to the server (no timer registration).
  void mcvideo_send_packet(const transmission::Packet &packet);
  // TS 24.581 clauses 11.1.1 and 11.2.1: the timer values (mcvideo.transmission_timers, in ms, and counter limits).
  transmission::ParticipantTimerOptions mcvideo_timer_options() const;
  // TS 24.581 clauses 6.2.4 and 6.2.5: the timers' resends and give-ups, from mcvideo_tick.
  void mcvideo_timers_tick(std::uint64_t now);
  // TS 24.581 clause 6.2.4.9.3: mcvideo-queue-position, the user asks for the queue position.
  void mcvideo_queue_position_request();

  void mcvideo_request_transmission();

  void mcvideo_remote_transmission(const std::string &target, bool start);

  Json mcvideo_remote_result_;

  void mcvideo_end_transmission();

  void mcvideo_control_packet(const Datagram &datagram);

  void mcvideo_video_packet(const Datagram &datagram, bool multicast = false);

  // The MBMS subchannel a Map Group To Bearer message associated with a group (TS 24.380 clause 10.3.2, TS 24.581
  // clause 10.3.2): the bearer's service and TMGI, and the subchannel.
  struct MbmsMapping {
    MbmsService service = MbmsService::Mcptt;
    std::string tmgi;
    MbmsSubchannel subchannel;
    // The participating function's SSRC (the Map Group To Bearer header's): the media control messages over the
    // subchannel carry it.
    std::uint32_t ssrc = 0;
  };

  // ---- MCVideo media over an MBMS subchannel (mcvideo/multicast.cpp): TS 24.581 clauses 10.3.2 to 10.3.4 ----
  // The subchannels mapped to MCVideo groups, and the one joined for the active group call (its video port), with the
  // session, group and TMGI of its reports and the stream's last SSRC and sequence number.
  std::map<std::string, MbmsMapping> mbms_video_mappings_;
  std::unique_ptr<UdpSocket> mcvideo_multicast_socket_;
  std::string mcvideo_multicast_session_, mcvideo_multicast_group_, mcvideo_multicast_tmgi_;
  client_rules::RtpReceiveWindow mcvideo_rtp_window_;
  [[nodiscard]] bool mcvideo_mappable() const;
  void mcvideo_mbms_mapped(const std::string &tmgi, const SubchannelMessage &message);
  void mcvideo_mbms_unmapped(const SubchannelMessage &message);
  void mcvideo_multicast_join();
  void mcvideo_multicast_leave(bool report);
  void mcvideo_multicast_report(bool listening);
  void mcvideo_multicast_poll();
  [[nodiscard]] bool mcvideo_duplicate(std::span<const std::uint8_t> bytes, bool multicast);
  void mcvideo_mbms_control_packet(const Datagram &datagram);
  void mcvideo_control_message(const transmission::Packet &packet);

  void mcvideo_tick(std::uint64_t now);

  void mcvideo_poll();

  void mcvideo_call_status();

  // ---- MCData client, mcdata/service.cpp (TS 24.282), sharing this UE's SIP registration (clause 7.1).
  bool mcdata_enabled() const { return cfg_.contains("mcdata"); }

  std::string mcdata_user() const { return cfg_.at("mcdata").at("user_id"); }

  std::string mcdata_service() const { return cfg_.at("mcdata").at("service_uri"); }

  std::string mcdata_group() const { return cfg_.at("mcdata").at("group_id"); }

  bool mcdata_authorized_ = false, mcdata_affiliated_ = false;
  std::string mcdata_auth_etag_, mcdata_affiliation_etag_;
  // Affiliation status determination (clause 8.2.3): the subscription dialog, the groups the
  // last NOTIFY reported as affiliated, whether one has arrived, the last p-id sent
  // and received, and a one-off fetch (Expires 0) with its result.
  std::string mcdata_subscription_, mcdata_fetch_, mcdata_sent_pid_, mcdata_received_pid_;
  std::set<std::string> mcdata_groups_;
  bool mcdata_status_known_ = false, mcdata_desired_affiliation_ = true;
  Json mcdata_fetch_result_ = nullptr;

  // ---- MCData payload protection, mcdata/protection.cpp (TS 33.180 clause 8, TS 24.282 clause 6.6). One-to-one
  // payloads use a PCK shared with the peer MCData ID (the security context of TS 24.282
  // clause 9.2.2.2.1 step 2c); group payloads use the GMK of the group (TS 33.180 clause 8.4).
  bool mcdata_protected() const { return mcdata_enabled() && cfg_.at("mcdata").value("protect_payload", false); }

  bool mcdata_authenticates() const;

  unsigned mcdata_signed_ = 0, mcdata_verified_ = 0, mcdata_signature_failures_ = 0;

  std::string mcdata_sign(const std::string &message);

  std::string mcdata_verify(const std::string &message, const std::string &sender);

  bool mcdata_protects_signalling() const;

  std::optional<keying::KeyMessage> mcdata_csk_;
  std::string mcdata_csk_upload_;
  bool mcdata_csk_accepted_ = false;
  // TS 24.282 clause 7.2.2 step 3: the MCData CSK that the upload in a renewed service authorisation (or a key
  // download) replaces: still accepted for what is received (the server's requests protected under it before it held
  // the new CSK can arrive after the upload went out), within its Expiry time, never used to send; until the server
  // answers and, after a 200 (OK), until mcdata_csk_replaced_until_ (Unix seconds; 0: no answer yet;
  // client_rules::replaced_csk_accepted).
  std::optional<keying::KeyMessage> mcdata_csk_replaced_;
  std::int64_t mcdata_csk_replaced_until_ = 0;
  // The replaced MCData CSK while it is accepted, if id is its CSK-ID (nullptr otherwise).
  const keying::KeyMessage *mcdata_replaced_csk(std::optional<std::uint32_t> id) const;
  // The MCData CSK or the replaced one, by its CSK-ID, for received content (nullptr: neither).
  const keying::KeyMessage *mcdata_receiving_csk(std::uint32_t id) const;
  unsigned mcdata_signalling_sealed_ = 0, mcdata_signalling_opened_ = 0, mcdata_signalling_refused_ = 0;

  const keying::KeyMessage *mcdata_signalling_key() const;

  bool mcdata_protects_xml() const;

  unsigned mcdata_xml_encrypted_ = 0, mcdata_xml_decrypted_ = 0;

  std::optional<xmlsec::Key> mcdata_xml_key(bool uploading = false) const;

  // TS 24.282 clause 6.5.3: integrity protection of the MCData XML MIME bodies under the MCData CSK.
  bool mcdata_integrity_protection() const;

  bool mcdata_needs_csk() const;

  // TS 24.379, TS 24.281 and TS 24.282 clause 7.2.5: a CSK key download from a participating function, or nothing
  // when the request is not one.
  std::optional<SipResponse> csk_key_download(const SipMessage &message);

  std::optional<xmlsec::Key> mcdata_integrity_key(bool uploading = false) const;

  void require_mcdata_csk_in_use() const;

  std::vector<BodyPart> mcdata_sign_outgoing(std::vector<BodyPart> parts);

  static const xmlsec::Profile &mcdata_xml_profile();

  static bool mcdata_xml_part(const std::string &type);

  std::vector<BodyPart> mcdata_encrypt_xml(std::vector<BodyPart> parts, const std::optional<xmlsec::Key> &key);

  std::vector<BodyPart> mcdata_decrypt_xml(std::vector<BodyPart> parts);

  SipResponse mcdata_opened_response(const SipResponse &raw);

  std::vector<BodyPart> mcdata_seal_signalling(std::vector<BodyPart> parts);

  std::vector<std::pair<std::string, std::string>>
  mcdata_seal_msrp(std::vector<std::pair<std::string, std::string>> parts);

  std::vector<BodyPart> mcdata_open_signalling(std::vector<BodyPart> parts);

  std::unique_ptr<KeyClient> mcdata_keys_;

  //------------------------------------------------------------------------------
  // TS 33.180 clause 8.3: a PCK of one-to-one MCData communications, with its peer and expiry.
  struct DataKey {
    keying::KeyMessage key;
    std::string peer;
    std::uint64_t expires = 0;
    std::string kms; // the KMS URI the PCK is keyed to (IDRkmsr, TS 24.282 clause 6.2.8.3.9)
  };
  // TS 24.282 clause 6.2.8.3.9: the <MCData-ID-KMSURI> of each <One-to-One-CommunicationListEntry> of the MCData
  // user profile; TS 33.180 clause 5.2.8.2.5: the receiver KMS a KMS Redirect Response selected for a target, the
  // media plane request to send again with it, and the responses taken so far.
  std::map<std::string, std::string> mcdata_profile_kms_;
  std::string mcdata_alert_entry_info_, mcdata_alert_entry_uri_; // <GroupEmergencyAlert> (TS 24.282 6.2.8.1.6)
  // <MCDataGroupInitiation> entries of <MCData-group-call> (TS 24.282 6.2.8.1.8 1)a), 1)b)): emergency, imminent peril
  std::string mcdata_emergency_entry_info_, mcdata_emergency_entry_uri_;
  std::string mcdata_imminent_entry_info_, mcdata_imminent_entry_uri_;
  // <One-To-One-EmergencyAlert> entry (TS 24.282 6.2.8.3.1.3 2)) and the MCData private emergency alert state
  // (annex G.4: MDPEA 1 no-alert, 2 confirm-pending, 3 initiated, 4 cancel-pending)
  std::string mcdata_private_alert_entry_info_, mcdata_private_alert_entry_uri_;
  int mdpea_ = 1;
  bool mcdata_private_alert_authorised(const std::string &target) const;
  bool mcdata_private_alert_cancel_authorised() const;
  std::pair<std::string, std::string> mcdata_redirect_kms_;
  std::function<void()> mcdata_media_retry_;
  unsigned mcdata_krr_count_ = 0;
  // The target of the one-to-one media plane request in flight whose I_MESSAGE a KMS Redirect Response answers: kept
  // apart from mcdata_media_peer_, which the end of the dialog clears before the 488 reaches its handler.
  std::string mcdata_krr_peer_;
  std::pair<std::string, std::string> mcdata_target_kms(const std::string &target) const;
  // TS 24.282 clause 11.1 2), 5), 10), 9.2.2.2.1 3)a), 9.2.3.2.3, 9.2.4.2.3 8)a1): a group SDS the group document
  // does not allow is refused before anything is sent.
  void mcdata_group_sds_allowed(const std::string &group, std::size_t size, bool media_plane, bool session);
  void mcdata_group_fd_allowed(const std::string &group, std::uint64_t size);
  void mcdata_alert_authorised(const std::string &group);
  // TS 24.282 clause 6.2.8.1.6 (with 6.2.8.1.3 p5 2), 3)): may this user cancel its own emergency alert? False, with the
  // user told (status mcdata_alert_cancel_not_authorised and an event), when the profile does not allow it.
  bool mcdata_alert_cancel_authorised();
  // TS 24.282 clause 24.2.2.1.1 p1: the MCData service configuration allows ad hoc group data communications.
  void mcdata_require_adhoc_service();
  void mcdata_regroup_command(std::istringstream &words);
  std::string mcdata_media_current_sdp() const;
  void mcdata_conference_subscribe(bool fetch);
  void mcdata_adhoc_determine_command(std::istringstream &words);
  void mcdata_adhoc_rejoin();
  void mcdata_adhoc_modify(std::istringstream &words);
  void mcdata_adhoc_alert_command(std::istringstream &words);
  SipResponse mcdata_adhoc_alert_received(const mcdata::Info &info);
  void mcdata_conference_unsubscribe();
  SipResponse mcdata_conference_notify(const SipMessage &message);
  void mcdata_emergency_cancel_command(std::istringstream &words);
  SipResponse mcdata_emergency_cancel_received(const mcdata::Info &info);
  void mcdata_fa_binding(bool bind, const std::string &alias, const std::vector<std::string> &groups);
  Json mcdata_fa_binding_result_ = nullptr; // TS 24.282 clause 22.4.2.1: the outcome of the last binding request
  std::optional<SipResponse> mcdata_regroup_received(const std::vector<BodyPart> &parts);
  // TS 24.282 clause 9.2.2.2.1 3)b)iii) (C8): the temporary groups a constituent group's document names
  // (<on-network-regrouped>), whose GMK is subscribed to (TS 33.180 clause 5.7), and the constituent group named in
  // <associated-group-id> for an SDS to a temporary group.
  std::set<std::string> mcdata_temporary_groups_;
  // TS 24.481 clause 6.3.14.3: the temporary MCPTT group each group document names in <on-network-regrouped>
  // (constituent -> temporary group ID); its GMK keys the constituent's calls (call_key_group_of, TS 24.380 clause
  // 13.3.3 item 2. A)) and is subscribed to (update_key_subscriptions).
  std::map<std::string, std::string> mcptt_temporary_of_;
  // TS 24.282 clause 23: the regroups using a preconfigured group this client knows (temporary group identity ->
  // {preconfigured, groups, users}) and the result of its last regroup request
  Json mcdata_regroups_ = Json::object(), mcdata_regroup_result_ = nullptr;
  std::string mcdata_associated_group(const std::string &group);
  bool mcdata_kms_redirect(const SipResponse &response);

  std::map<std::uint32_t, DataKey> mcdata_pcks_;
  std::map<std::uint32_t, keying::KeyMessage> group_keys_;
  unsigned mcdata_protected_sent_ = 0, mcdata_protected_received_ = 0, mcdata_protection_failures_ = 0;

  keying::KeyParameterWireProfile payload_profile() const;

  void expire_data_keys();

  std::uint64_t data_pck_end(const keying::KeyMessage &key) const;

  std::pair<keying::KeyMessage, std::string> mcdata_pck_for(const std::string &peer);

  keying::KeyMessage mcdata_gmk_for(const std::string &group) const;

  std::string mcdata_protected_payload(const std::string &message, const keying::KeyMessage &key) const;

  std::string mcdata_seal(const std::string &message, const keying::KeyMessage &key);

  void mcdata_accept_pck(const std::string &encoded, const std::string &sender);

  const keying::KeyMessage &mcdata_dppk(std::uint32_t id, const mcdata::Info &info);

  std::string mcdata_open(const std::string &body, const mcdata::Info &info);

  // A file is protected as a series of Protected Payload messages sharing one Payload
  // ID, numbered by the Payload sequence number (TS 33.180 table 8.5.4.1-1 NOTE 2),
  // since one message holds at most 65535 octets. TS 24.282 table 15.2.2-1 has no
  // type for file data: this implementation uses FD SIGNALLING PAYLOAD with bit 7.
  static constexpr std::uint8_t protected_file_type = 0x42;

  std::string mcdata_seal_file(const std::string &contents, const keying::KeyMessage &key);

  std::string mcdata_open_file(const std::string &data, const mcdata::Info &info);

  // ---- MCData service authorisation, affiliation and standalone SDS (mcdata/service.cpp) ----
  // Received SDS messages by Message ID, oldest first for bounded status output.
  std::map<std::string, Json> mcdata_received_;
  std::deque<std::string> mcdata_received_order_;
  // Timer TDU1 (delivery and read, TS 24.282 annex F.2.3) per Message ID.
  std::map<std::string, std::uint64_t> mcdata_tdu1_;
  Json mcdata_notifications_ = Json::array(), mcdata_sent_ = Json::array(), mcdata_last_result_ = nullptr;
  unsigned mcdata_discarded_ = 0;
  // File distribution: files this client offered and received, and timer TDU2
  // (FD non-mandatory download timer, annex F.2.3) per Message ID.
  Json mcdata_files_sent_ = Json::array(), mcdata_fd_last_result_ = nullptr, mcdata_file_notifications_ = Json::array();
  Json mcdata_deferred_list_ = nullptr; // TS 24.282 clause 11.3.2.2: the last list of deferred communications
  // The media storage function URI learned by discovery (clause 10.2.1.3) and the outcome.
  std::string mcdata_discovered_content_server_;
  Json mcdata_discovery_result_ = nullptr;
  std::map<std::string, Json> mcdata_files_;
  std::deque<std::string> mcdata_files_order_;
  std::map<std::string, std::uint64_t> mcdata_tdu2_;
  // Local storage for received messages (clause 6.2.3.1 step 4): when full, a message is
  // not delivered to the user or application and UNDELIVERED is reported.
  std::optional<std::size_t> mcdata_storage_limit_;
  Json mcdata_undelivered_ = Json::array();

  static void bounded_push(Json &list, Json entry);

  std::vector<SipHeader> mcdata_sds_headers() const;

  void mcdata_request(const std::string &event_name, std::vector<BodyPart> parts, std::vector<SipHeader> headers,
                      std::function<void(const SipResponse &)> done, const std::string &method = "PUBLISH");

  void mcdata_authorize(std::uint64_t csk_outlive_unix = 0);

  std::string mcdata_status_subscribe(const std::string &target, bool fetch);

  void mcdata_subscribe();

  SipResponse mcdata_affiliation_notify(const SipMessage &request);

  void mcdata_affiliate(bool affiliate);

  // ---- MCData service settings and affiliation procedures, mcdata/settings_affiliation.cpp (TS 24.282 clauses 7.2.3,
  // 7.2.4, 8.2.2-8.2.5, 8.2.7).
  // The groups the user joined (clause 8.2.2) besides the configured one, and those it left (kept out of every
  // PUBLISH until joined again).
  std::set<std::string> mcdata_extra_groups_, mcdata_left_groups_;
  // The selected MCData user profile (mcdata-profile; the configuration's profile_index otherwise), the service
  // settings subscription, the settings cached per client (clause 7.2.4) and the result of the last settings PUBLISH.
  std::optional<unsigned> mcdata_profile_index_;
  std::string mcdata_settings_subscription_;
  Json mcdata_service_settings_ = Json::object();
  Json mcdata_settings_result_ = nullptr;
  // Subscriptions besides the client's own affiliation status: dialog -> "poc-settings", "gdd:<group>" or the targeted
  // MCData ID; the targeted users' affiliations (client ID, groups) for a mandatory-mode change; a received
  // negotiated-mode request (clause 8.2.5) awaiting the user's answer.
  std::map<std::string, std::string> mcdata_extra_subscriptions_;
  std::map<std::string, Affiliation> mcdata_target_affiliations_;
  Json mcdata_affiliation_command_;
  // Group dynamic data (clause 8.2.7): the subscription dialog per group and what was notified.
  std::map<std::string, std::string> mcdata_gdd_dialogs_;
  Json mcdata_gdd_ = Json::object();

  std::string mcdata_poc_settings() const;
  std::string mcdata_client_filter() const;
  void mcdata_settings_publish(bool remove);
  SipResponse mcdata_settings_notify(const SipMessage &message);
  void mcdata_settings_command(const std::string &verb, std::istringstream &words);
  void mcdata_target_affiliation_command(const std::string &verb, std::istringstream &words);
  void mcdata_gdd_command(const std::string &verb, std::istringstream &words);
  SipResponse mcdata_extra_notify(const SipMessage &message);
  std::optional<SipResponse> mcdata_affiliation_command_message(const SipMessage &message,
                                                                const std::vector<BodyPart> &parts);
  void mcdata_affiliation_command_answer(bool accept, const std::set<std::string> &only = {});
  std::vector<std::string> mcdata_interest(const std::vector<std::string> &added) const;
  bool mcdata_change_affiliation(const std::vector<std::string> &affiliate, const std::vector<std::string> &leave);
  void mcdata_publish_affiliation(const std::vector<std::string> &added, bool none = false);

  //------------------------------------------------------------------------------
  // TS 24.282 clause 9.2.2.2.1 with clause 6.2.2.1: a standalone SDS message over the signalling control plane.
  // type is "one-to-one-sds" (target: MCData ID, or a functional alias with
  // to_alias), "group-sds" (target: group) or "ad-hoc-group-sds" (target:
  // comma-separated MCData IDs or aliases, "criteria=<criteria>" or "group=<ad hoc group>").
  struct SdsRequest {
    std::string type, target, text;
    mcdata::DispositionRequest disposition = mcdata::DispositionRequest::None;
    std::optional<std::uint8_t> application;
    std::optional<mcdata::Uuid> conversation, in_reply_to;
    std::optional<unsigned> priority;
    bool to_alias = false;                                   // <call-to-functional-alias-ind>
    std::string called_alias;                                // <called-functional-alias-URI> after a 300 redirect
    mcdata::ContentType content = mcdata::ContentType::Text; // ENHANCED STATUS for clause 14.2.1.1
    // TS 24.282 clause 6.2.2.1 (SDS SIGNALLING PAYLOAD) steps 7b and 12: the Extended application ID and the
    // Application metadata container; the Payload data of a non-text payload (clause 15.2.13) is in text as given.
    std::optional<std::string> extended_application, metadata;
    bool tamper_key = false;                                 // test aid: send an altered I_MESSAGE with a new PCK
    bool tamper_signature = false;                           // test aid: send a payload whose signature is altered
  };

  // Enhanced status (TS 24.282 clause 14.2): the operational values of each group, from its group
  // document, and the statuses received from other members.
  std::map<std::string, EnhancedStatusValues> mcdata_enhanced_values_;
  Json mcdata_enhanced_status_ = Json::array();

  const EnhancedStatusValues &mcdata_group_status_values(const std::string &group, bool refresh);

  void mcdata_send_enhanced_status(const std::string &group, const std::string &id, bool force = false,
                                   mcdata::DispositionRequest disposition = mcdata::DispositionRequest::None);
  // TS 24.282 clause 9.2.3.2.3 with TS 24.582 clauses 6.1.1.2.2 and 6.1.1.2.3: a standalone SDS over the media plane
  // with what an SDS request carries (any payload content type, Application ID, Extended application ID, metadata,
  // conversation and InReplyTo); group: request.type "group-sds".
  void mcdata_send_media_sds(const SdsRequest &request);
  // TS 24.282 clause 9.2.1.1 p2/2): a one-to-one or group standalone SDS over the signalling control plane (2)a)), or
  // over the media plane when its payload is larger than <max-payload-size-sds-cplane-bytes> (2)b)).
  void mcdata_send_sds_on_plane(const SdsRequest &request);

  std::vector<std::string> mcdata_adhoc_target(const std::string &spec, mcdata::Info &info) const;

  void mcdata_adhoc_answered(const SipResponse &response);

  // TS 24.282 clauses 24.1, 24.2.2.1.1, 24.2.2.1.2 and 24.2.7.2 with TS 33.180 clause 8.4: the end-to-end security of
  // ad hoc group data communications. mcdata_adhoc_security_: the preconfigured group of each ad hoc group this client
  // was told (a determination, a 2xx, a received communication); mcdata_adhoc_key_groups_: those groups, whose GMK is
  // subscribed to (update_key_subscriptions) with the configured ones (mcdata.adhoc_security_groups);
  // mcdata_media_security_group_: the one of the media plane communication in progress.
  std::map<std::string, std::string> mcdata_adhoc_security_;
  std::set<std::string> mcdata_adhoc_key_groups_;
  std::string mcdata_media_security_group_;
  std::vector<std::string> mcdata_adhoc_security_groups() const;
  // The preconfigured group this client protects a communication to the ad hoc group spec with, or empty.
  std::string mcdata_adhoc_key_group(const std::string &spec) const;
  void mcdata_adhoc_security_learned(const std::string &group, const std::string &preconfigured);
  // Ad hoc group determination (clause 24.2.7.2); determined: called with the ad hoc group identity of the 2xx.
  void mcdata_adhoc_determine(const std::string &spec, std::function<void(const std::string &)> determined);

  void mcdata_send_sds(const SdsRequest &request);

  // PCK or GMK protection of an SDS DATA PAYLOAD (TS 24.282 clause 6.6.3.2); the key's identifier, empty if none.
  // adhoc_key_group: the preconfigured group of the ad hoc group an ad hoc group SDS goes to (empty: none).
  std::optional<std::uint32_t> mcdata_protect_sds(const SdsRequest &request, std::vector<BodyPart> &parts,
                                                  std::string &data, const std::string &adhoc_key_group);
  // Response to a standalone SDS, with the retry to a functional alias's selected MCData ID.
  void mcdata_sds_response(const std::string &id, const SdsRequest &retry, const SipResponse &response);

  // ---- MCData media plane, mcdata/media.cpp (TS 24.282 clause 9.2.3 with TS 24.582 clause 6.1): standalone SDS
  // whose payload travels over MSRP instead of the signalling control plane.
  std::unique_ptr<msrp::Endpoint> mcdata_media_;
  std::string mcdata_media_dialog_, mcdata_media_role_;
  Json mcdata_media_result_ = nullptr, mcdata_media_received_ = Json::array(),
       mcdata_media_notifications_ = Json::array(), mcdata_media_send_failures_ = Json::array();
  // What this client will send once the MSRP connection is bound.
  std::vector<std::pair<std::string, std::string>> mcdata_media_pending_;
  std::string mcdata_media_message_id_;
  bool mcdata_media_acknowledged_ = false, mcdata_media_session_ = false;
  // RFC 4975 section 7.1.1 with TS 24.582 clauses 6.1.1.2.1 5., 6.1.2.5.1 3., 7.1.2.1 4.: a non-200 MSRP response to a
  // SEND of this client (its status and comment; whether this client originated the communication), handled by
  // mcdata_media_tick
  struct McdataMsrpRefusal {
    unsigned status = 0;
    std::string comment;
    bool originating = false;
  };
  std::optional<McdataMsrpRefusal> mcdata_media_refused_;
  void mcdata_media_send_failed(const McdataMsrpRefusal &refusal);
  // RFC 6135 section 4 with TS 24.582 clauses 6.1.1.2.1 2.b, 6.1.1.3.1 2., 6.1.2.2.1 2.b and 7.1.2.1 2)b): this client
  // the passive MSRP endpoint; the time by which the peer's connection has to be bound (mcdata_media_tick), and
  // whether mcdata_media_ is the pre-established session's listener, lent to the communication over it (TS 24.582
  // clause 12.1), which goes back to the session when the communication ends (mcdata_media_release_endpoint).
  std::chrono::steady_clock::time_point mcdata_media_accept_deadline_{};
  bool mcdata_media_on_pre_listener_ = false;
  static constexpr std::chrono::seconds mcdata_media_accept_limit{15};
  // The MSRP endpoint callbacks of a communication this client originated (a "sent" acknowledgement, a refusal that
  // releases it) or answered.
  msrp::Endpoint::Callbacks mcdata_media_callbacks(bool originating);
  // RFC 4975 section 14: the TLS of an msrps connection, with the client's own credentials (tls.cert_file,
  // tls.key_file, the ones of its SIP and HTTP flows) and trust (tls.ca_file): the TLS server of a connection it
  // accepts, the TLS client of one it opens, checking the name mcdata.msrp_tls_name (default: the peer's host).
  // fingerprint: the "a=fingerprint" of the peer's SDP (RFC 4975 section 14.4, RFC 8122): the peer's certificate is
  // checked by it instead of by name.
  msrp::TlsConfig mcdata_msrp_tls(const std::string &peer_host = {}, const std::string &fingerprint = {}) const;
  // RFC 8122 section 5 (RFC 4975 section 14.4): the fingerprint of the client's certificate, for its msrps SDP; empty
  // without one.
  std::string mcdata_msrp_fingerprint() const;
  // Whether this client offers MSRP over TLS ("TCP/TLS/MSRP", mcdata.msrp_tls; default TCP/MSRP).
  bool mcdata_msrp_offer_tls() const;
  // This client the passive endpoint of the open communication: the peer (the SDP's a=path) is expected to connect.
  void mcdata_media_await(const msrp::Uri &peer, const std::string &fingerprint = {});
  // The communication's MSRP endpoint released: the pre-established session's listener goes back to the session (its
  // connection ended), any other is closed.
  void mcdata_media_release_endpoint();
  // The media plane communications closed so far: a received message of the open SDS session carries the current
  // value, so that its disposition notification goes in that session (TS 24.582 clause 6.1.2.5).
  std::uint64_t mcdata_media_serial_ = 0;
  // MCData emergency private communication state (TS 24.282 annex G.4.11) of the open session, and
  // whether this client asked for the emergency condition.
  int mdepc_ = 1;
  int mdepp_ = 1; // TS 24.282 annex G.4.10: the MCData emergency private priority state (MDEPP) of the session
  bool mcdata_session_emergency_ = false;
  // The priority states of a group SDS session (TS 24.282 annex G.4): the emergency and imminent peril group
  // communication states of this client (MDEGC annex G.4.5, MDIGC annex G.4.8) and the in-progress states of the
  // group itself as this client knows them (MDEG annex G.4.3, MDIG annex G.4.6).
  int mdegc_ = 1, mdeg_ = 1, mdigc_ = 1, mdig_ = 1;
  std::string mcdata_priority_group_; // the group MDEG and MDIG are the states of (empty: none known)
  bool mcdata_media_priority_request_ = false; // the open FD over the media plane is a priority request (10.2.5.2.3)
  // the MCData ID of the user whose emergency alert a received priority request announced (6.2.7.4 1), 6.2.8.4.2 1)):
  // the <originated-by> of a third-party cancel (6.2.8.1.14, 6.2.8.3.8)
  std::string mcdata_group_alert_originator_, mcdata_private_alert_originator_;
  Json mcdata_emergency_cancel_ = nullptr; // TS 24.282 clause 6.2.7.5: the pending cancel {group, alert, client_id}
  // TS 24.282 clause 25.2: the MCData session identity of the open group session (its focus's Contact) and the
  // conference event subscription to it ({participants, version, status})
  std::string mcdata_session_uri_, mcdata_conference_dialog_;
  Json mcdata_conference_ = nullptr;
  // TS 24.282 clause 24: the result of an ad hoc group determination (24.2.7.2), the last ad hoc group session
  // {uri, target, criteria} for a rejoin (24.2.5.1.1) and the Request-URI of one being rejoined
  Json mcdata_adhoc_determined_ = nullptr, mcdata_adhoc_last_ = nullptr;
  std::string mcdata_rejoin_uri_;
  // TS 24.282 clause 16.2A and annex G.4.13: this user's ad hoc group emergency alert {group, criteria, client_id,
  // state} and its state AH-MEA; the ad hoc alerts received
  Json mcdata_adhoc_alert_ = nullptr;
  int mcdata_ah_mea_ = 1;
  Json mcdata_adhoc_alerts_ = Json::array();
  bool mcdata_session_imminent_ = false;
  std::string mcdata_session_group_;  // the group of an open group SDS session
  bool mcdata_session_adhoc_ = false; // that group is an ad hoc group (clause 24)

  // ---- MCData emergency and imminent peril states (mcdata/priority.cpp) ----
  static const char *mdepc_name(int state);

  static const char *mdegc_name(int state);

  static const char *mdeg_name(int state);

  static const char *mdigc_name(int state);

  static const char *mdig_name(int state);

  std::vector<SipHeader> mcdata_priority_headers(const char *level = "emergency") const;

  void mcdata_priority_response(const SipResponse &response);
  // TS 24.282 clauses 6.2.8.1.17 and 6.2.8.1.18: the priority states on the release of a communication.
  void mcdata_priority_released();

  void mcdata_priority_info(const mcdata::Info &info);

  void mcdata_group_priority_received(const mcdata::Info &info, bool in_session = true);

  // ---- MCData media plane, originating side (mcdata/media.cpp) ----
  // File distribution over the media plane (TS 24.282 clause 10.2.5 with TS 24.582 clause 7.1): the
  // file itself travels in MSRP SEND requests, so it is held until the connection
  // is bound, and what arrives is kept beside the other artifacts.
  // The DPPK of the open media plane communication (TS 24.282 clause 9.2.3.2.1 step 2,
  // clause 9.2.4.2.1 step 2, clause 10.2.5.2.1 step 2) and the other party of a one-to-one one.
  std::optional<keying::KeyMessage> mcdata_media_key_;
  std::string mcdata_media_peer_;

  void mcdata_media_protect(MsrpMedia &offer, const std::string &target, bool group, bool adhoc);

  std::string mcdata_media_payload(const std::string &encoded);

  mcdata::Info mcdata_media_origin() const;

  std::string mcdata_media_file_;                   // the file this client is sending
  Json mcdata_media_files_ = Json::array();         // files received over the media plane
  Json mcdata_group_notifications_ = Json::array(); // in-progress state notifications (clause 6.3.7.1.2)
  Json mcdata_media_offered_ = nullptr;             // the file being offered to this client
  // TS 24.282 clause 10.2.5.2.4 7)a): an FD INVITE (non-mandatory download) waiting for the user's decision, and the
  // decision taken (accept) while the invitation is answered
  std::optional<SipMessage> mcdata_media_pending_invite_;
  bool mcdata_media_user_accepted_ = false;
  // TS 24.282 clause 6.2.8.4.1 2): the priority states as they were before the pending FD invitation changed them
  // (clause 10.2.5.2.4 steps 5A to 5C), restored when the invitation is cancelled before it is answered.
  struct McdataPriorityStates {
    int mdegc, mdeg, mdigc, mdig, mdepp;
    std::string group, alert_originator;
  };
  std::optional<McdataPriorityStates> mcdata_media_pending_states_;
  mcdata::Uuid mcdata_media_conversation_{};
  std::string mcdata_media_answer_; // repeated when a re-INVITE arrives
  Json mcdata_media_sent_ = Json::array();
  std::string mcdata_media_group_; // the calling group of a received media plane SDS

  std::vector<SipHeader> mcdata_media_headers() const;

  MsrpMedia mcdata_media_offer();

  void mcdata_media_connect(const MsrpMedia &answer);

  void mcdata_open_session(const std::string &target, bool group, const std::string &priority = "normal",
                           bool with_alert = false);

  // Priority of an SDS session request and the states it moves (TS 24.282 clause 6.2.8.3.2, 6.2.8.1.1, 6.2.8.1.9).
  void mcdata_session_priority_state(mcdata::Info &info, const std::string &target, bool group, bool emergency,
                                     bool imminent, bool with_alert);
  // Response to an SDS session request (TS 24.282 clause 9.2.4.2.3).
  void mcdata_session_answered(const SipResponse &raw);

  void mcdata_media_answered(const SipResponse &raw, const char *what);

  void mcdata_session_priority(bool emergency, bool enable, bool with_alert = false);

  void mcdata_group_priority(bool emergency, bool enable, bool with_alert = false);

  // TS 24.582 clause 6.1.2.4 with 6.1.1.2.2 1.e. (the Reply ID IE of an SDS in reply to another one) and TS 24.282
  // clause 6.2.2.1 7)a) (an SDS for an application: its Application ID IE)
  void mcdata_session_send(const std::string &text, mcdata::DispositionRequest disposition,
                           std::optional<mcdata::Uuid> in_reply_to = std::nullopt,
                           std::optional<std::uint8_t> application = std::nullopt);
  // Lab use only: forget the PCK contexts (TS 33.180 clause 8.5.2) shared with one user, or all of them, so that the
  // next one-to-one payload to that user starts a new security context with an I_MESSAGE (TS 24.282 clause 9.2.2.2.1
  // 2)c)); a bench peer whose counterpart was restarted and lost its PCKs
  void mcdata_forget_pcks(const std::string &peer);

  // The identities of an FD over the media plane (TS 24.282 clause 6.2.2.3 3), 5), 7)): the conversation and message
  // it continues or replies to, the application it is for.
  struct FdMediaIds {
    std::optional<mcdata::Uuid> conversation, in_reply_to;
    std::optional<std::uint8_t> application;
    std::optional<std::string> extended_application;
  };
  void mcdata_send_file_media(const std::string &target, bool group, const std::string &path, bool mandatory,
                              bool completion, const std::optional<std::string> &application_metadata = {},
                              const std::string &priority = "normal", const FdMediaIds &ids = {});
  // reply=<received message ID>: the conversation of a received SDS or file, and the message replied to
  void mcdata_reply_ids(const std::string &id, std::optional<mcdata::Uuid> &conversation,
                        std::optional<mcdata::Uuid> &in_reply_to) const;
  static std::string mcdata_extended_application_option(const std::string &value);

  void mcdata_send_media_sds(const std::string &target, const std::string &text, bool group = false,
                             std::optional<unsigned> priority = std::nullopt,
                             mcdata::DispositionRequest disposition = mcdata::DispositionRequest::None);

  // ---- MCData communication release (mcdata/release.cpp) ----
  // TS 24.282 clause 13 over the media plane: what this client learned about the release of
  // its communication, as originator or as the authorised user who announced it.
  Json mcdata_release_ = Json::object();

  static std::string reason_text(const std::string &header);

  std::size_t mcdata_remaining_bytes() const;

  void mcdata_com_release_send(const std::string &dialog, const std::vector<BodyPart> &parts, const std::string &reason,
                               const std::string &action);

  void mcdata_release_command(std::istringstream &words);

  SipResponse mcdata_com_release_received(const SipMessage &request);

  // ---- MCData IP connectivity (mcdata/ipconn.cpp) ----
  // IP connectivity (TS 24.282 clause 20 with TS 24.582 clause 13). This client is also the
  // IP application of TS 24.582 clause 13.1.1: a minimal IPv4 endpoint at the configured tunnel
  // address that answers ICMP echo, so that real IP packets cross the tunnel
  // without a TUN device or extra container privileges.
  std::unique_ptr<UdpSocket> ipcon_socket_;
  std::string ipcon_dialog_, ipcon_local_sdp_;
  ipconn::TunnelMedia ipcon_peer_;
  Json ipcon_result_ = nullptr;
  Json ipcon_pings_ = Json::array();
  std::map<std::uint32_t, std::uint64_t> ipcon_outstanding_; // identifier << 16 | sequence -> sent at
  std::uint64_t ipcon_sent_ = 0, ipcon_received_ = 0, ipcon_dropped_ = 0, ipcon_echo_answered_ = 0;

  std::string ipcon_address() const;

  std::vector<SipHeader> ipcon_headers() const;

  void ipcon_bind();

  void ipcon_reset();

  void ipcon_open(const std::string &target, bool to_alias, const std::string &called_alias = {});

  SipResponse ipcon_incoming(const SipMessage &request, const mcdata::Info &info, const BodyPart &sdp);

  void ipcon_close(const std::vector<SipHeader> &bye_headers = {});

  void ipcon_transmit(const std::vector<std::uint8_t> &packet);

  void ipcon_ping(const std::string &destination, unsigned count, std::size_t size);

  void ipcon_tick();

  // ---- MCData media plane, terminating side and MSRP transfer (mcdata/media_session.cpp) ----
  SipResponse mcdata_media_invite(const SipMessage &invite);
  void mcdata_media_file_answer(const std::string &decision);
  bool mcdata_media_pending_ended(std::string_view id, int code);
  void mcdata_one_to_one_fd_allowed(std::uint64_t size);

  // re-INVITE in the media plane session's dialog: priority state (TS 24.282 clause 6.2.8.4.2, 9.2.4.2.4).
  SipResponse mcdata_media_reinvite(const mcdata::Info &info);
  // PCK offered with a one-to-one communication (TS 24.282 clause 9.2.3.2.4 step 3); the refusal, empty if accepted.
  std::optional<SipResponse> mcdata_media_accept_key(const MsrpMedia &offer, const mcdata::Info &info);
  // FD over the media plane offered (TS 24.282 clause 10.2.5.2.4); the refusal, empty if received.
  std::optional<SipResponse> mcdata_media_file_offer(const SipMessage &invite, const MsrpMedia &offer,
                                                     const mcdata::Info &info, Json &offered);
  // Session kind and in-progress priority state of an invitation (TS 24.282 clause 9.2.4.2.4).
  void mcdata_media_session_state(const SipMessage &invite, const mcdata::Info &info, bool adhoc_session);
  // GMK or PCK protecting the session.
  void mcdata_media_select_key(const mcdata::Info &info, bool adhoc);
  // SDP answer and MSRP connection to the offered stream.
  void mcdata_media_answer_offer(SipResponse &response, const SipMessage &invite, const MsrpMedia &offer,
                                 const std::string &address, bool file_transfer, bool adhoc_session);

  void mcdata_media_close(const std::vector<SipHeader> &bye_headers = {});

  void mcdata_media_incoming(const msrp::Message &message);

  void mcdata_media_file_received(const std::string &transferred);

  void mcdata_media_tick();

  // ---- MCData pre-established session, mcdata/pre_established.cpp (TS 24.282 clause 18.3; SDS over it, clause
  // 9.2.5; its media plane, TS 24.582 clause 12): one session at a time, established by "mcdata-pre-establish" and
  // released by "mcdata-pre-release". While it is established and not in use, a standalone SDS over the media plane
  // or an SDS session (one-to-one or group, normal priority) goes over it: a REFER, the participating function's
  // re-INVITE, then the MSRP connection to the session's negotiated MSRP URI.
  struct McdataPreSession {
    // the INVITE dialog; the URI identifying the session (Contact of the 2xx); establishing, established, releasing
    std::string dialog, uri;
    std::string state = "establishing";
    std::unique_ptr<msrp::Endpoint> listener; // the MSRP URI offered with "a=setup:actpass" (clause 18.3.1.1 1)f))
    MsrpMedia local;                          // the offer (clause 18.3.1.1)
    std::optional<MsrpMedia> remote;          // the participating function's answer
    std::string ice_ufrag, ice_password;      // RFC 8839: the offer's ICE credentials (clause 18.3.2.1 10))
    // The MCData communication using the session: "" (none), "requested" (REFER accepted), "established",
    // "releasing" (REFER "BYE" sent); its MCData session identity (the Refer-To of the REFER "BYE", clause 9.2.5.4.1.1
    // step 6) and the last <mcdata-communication-state> received.
    std::string communication, communication_uri, last_state;
    unsigned established = 0, terminated = 0; // communications established and terminated, for the user (MMI)
    // The priority of the communication the sent REFER requested (TS 24.282 clauses 9.2.5.2.1.1 1a), 9.2.5.3.1.1
    // 3A)/3C)): "" (none), "emergency" or "imminent"; group or one-to-one; the priority states before the REFER
    // (restored on "establish-fail", clause 9.2.5.2.1.1 2)i)).
    std::string priority;
    bool priority_group = false;
    struct States {
      int mdegc, mdeg, mdea, mdigc, mdig, mdepc, mdepp;
      bool emergency;
      std::string group;
      int mdpea = 1; // TS 24.282 annex G.4.12 (clause 9.2.5.2.1.1 2)i): restored with the others)
    };
    std::optional<States> before;
    // TS 24.282 clause 24.2.2.2.1: the communication is an ad hoc group data communication (its REFER's 2xx
    // establishes it, its release or leave is answered by the 2xx of the REFER "BYE", clauses 24.2.3.2.1 and
    // 24.2.4.2.1; no re-INVITE of clause 9.2.5.1.2 follows either); adhoc_fd: an FD (clause 24.2.2.2.1 steps 7, 13).
    bool adhoc = false, adhoc_fd = false;
  };

  std::unique_ptr<McdataPreSession> mcdata_pre_;
  bool mcdata_media_pre_ = false; // the open media plane communication uses the pre-established session

  void mcdata_pre_establish();
  void mcdata_pre_answered(const SipResponse &raw);
  void mcdata_pre_release();
  [[nodiscard]] bool mcdata_pre_usable() const;
  MsrpMedia mcdata_pre_media(const std::string &direction) const;
  std::string mcdata_pre_sdp(const std::string &setup) const;
  void mcdata_pre_refer(const std::string &target, const mcdata::Info &info, const MsrpMedia &offer,
                        const std::vector<BodyPart> &extra_parts = {}, const std::vector<SipHeader> &extra_headers = {},
                        const std::string &priority = {});
  void mcdata_pre_priority_granted(const SipMessage &reinvite, const mcdata::Info &info);
  void mcdata_pre_priority_refused(const SipResponse &response);
  void mcdata_pre_restore_states();
  void mcdata_pre_adhoc_refer(const mcdata::Info &info, const std::vector<std::string> &participants,
                              const MsrpMedia &offer, const std::string &rejoin_uri,
                              const std::string &fd_signalling = {});
  void mcdata_pre_leave(const std::vector<SipHeader> &extra_headers = {});
  void mcdata_pre_connect();
  void mcdata_pre_drop_media();
  std::optional<SipResponse> mcdata_pre_request(const SipMessage &message);
  SipResponse mcdata_pre_reinvite(const SipMessage &message);
  bool mcdata_pre_state(std::string_view dialog, SipCallState state);
  void mcdata_pre_status();

  // ---- MCData file distribution over HTTP, mcdata/file_distribution.cpp (TS 24.282 clauses 10.2.2 to 10.2.4).
  static std::string sha256_hex(const std::string &data);

  static bool save_file(const std::filesystem::path &target, const std::string &contents);

  std::string mcdata_content_server() const;

  void mcdata_discover_content_server(const std::string &group);
  void mcdata_request_deferred_list();
  SipResponse mcdata_deferred_list_received(const BodyPart &signalling, const mcdata::Info &info);

  std::string mcdata_upload(const std::string &path, const std::string &group, std::string &name, std::uint64_t &size,
                            std::string &digest, const keying::KeyMessage *key = nullptr);

  bool mcdata_download(Json &file);

  void mcdata_fd_notify(Json &file, mcdata::FdNotificationType type);

  std::vector<SipHeader> mcdata_fd_headers() const;

  //------------------------------------------------------------------------------
  // TS 24.282 clause 10.2.4.2.1: a file distribution request using HTTP, as the user asks for it.
  struct FdRequest {
    std::string target, path, called_alias, url_override, store_object;
    bool group = false, mandatory = false, completion = false, to_alias = false;
    std::optional<std::uint8_t> application;
    std::optional<mcdata::Uuid> conversation, in_reply_to; // TS 24.282 clause 6.2.2.2 3), 5)
    std::optional<std::string> extended_application;     // 6.2.2.2 7)b): the Extended application ID IE contents
    std::uint64_t available_for = 0; // seconds; 0 leaves the availability to the server
    std::optional<std::string> application_metadata; // TS 24.282 clause 6.2.2.2 12), 15.2.28
    std::string description; // TS 24.282 clause 15.2.17: the file-description ("" for the file name)
  };
  static std::uint64_t mcdata_file_mtime(const std::string &path);

  void mcdata_send_file(const FdRequest &request);

  void mcdata_cancel_file(const std::string &id, mcdata::TerminationType type = mcdata::TerminationType::Request,
                          std::optional<mcdata::ExtensionResponse> extension = {}, const std::string &reason = {});

  void mcdata_file_incoming(const mcdata::Info &info, const mcdata::FdSignalling &request);

  void mcdata_file_accept(const std::string &id);

  void mcdata_file_decision(const std::string &id, const std::string &action);

  // ---- MCData emergency alert, functional aliases and disposition notifications (mcdata/alert.cpp) ----
  // MCData emergency alert (TS 24.282 clause 16.2.1): MDEA state (annex G.4.1) and MCData emergency state
  // (annex G.4.2), alerts of other users by group and originator, and the last request outcome.
  int mdea_ = 1;
  bool mcdata_emergency_ = false;
  std::string mcdata_alert_group_;
  // TS 24.282 clause 16.2.1.1 p3: the MCData group of the most recent communication or affiliation request since the
  // MCData service was last acquired; clause 16.2.1.2 p3: the groups of this user's outstanding emergency alerts.
  std::string mcdata_last_group_;
  // TS 24.282 clauses 9.2.1.2 3)-4), 10.2.1.2.2 1)-2): the conversation threads by Conversation ID.
  Json mcdata_conversations_ = Json::object();
  Json mcdata_thread(const mcdata::Uuid &conversation, const mcdata::Uuid &message,
                     const std::optional<mcdata::Uuid> &in_reply_to);
  // TS 24.484 clause 10.3.2.1 item 9 i: the <MCDataContentServerURI> of the MCData user profile ("" when absent).
  std::string mcdata_profile_content_server_;
  std::set<std::string> mcdata_own_alerts_;
  Json mcdata_alerts_received_ = Json::object(), mcdata_alert_last_result_ = nullptr,
       mcdata_alert_receipts_ = Json::array();
  // Cancellations of other users' alerts (with <originated-by>) awaiting their receipt, by group: the receipt
  // procedure of TS 24.282 clause 16.2.1.2 is for the client's own alert only.
  std::map<std::string, int> mcdata_third_party_cancels_;

  static const char *mdea_name(int state);

  void mcdata_alert(bool activate, std::string group, const std::string &originator);

  void mcdata_alert_incoming(const mcdata::Info &info, const std::vector<BodyPart> &parts);

  // TS 24.282 clause 22.2.1.2: functional alias status change. The published list is the full set
  // of aliases wanted active; an empty set is Expires 0. Its base is mcdata_aliases_standing_, those the last NOTIFY
  // lists "activated" or "activating" (one listed "deactivating" is given up: listing it again activates it, clause
  // 22.2.2.2.3 step 12 a); mcdata_aliases_active_ are those usable ("activated", or "deactivating" while still active).
  // While a change awaits its NOTIFY (mcdata_alias_publish_open_, its p-id-fa), the base of the next one is the set it
  // listed, mcdata_aliases_wanted_ (TS 24.282 clause 22.2.1.2 step 6 a).
  std::set<std::string> mcdata_aliases_wanted_, mcdata_aliases_active_, mcdata_aliases_standing_;
  std::string mcdata_alias_publish_open_;
  std::string mcdata_alias_in_use_;
  Json mcdata_fa_last_result_ = nullptr;
  // TS 24.282 clause 22.2.1.3: the subscription to this user's functional alias status (its dialog, whether it was
  // answered and the changes waiting for it), the aliases offered for take-over and those the user asked to take over.
  std::string mcdata_alias_dialog_;
  bool mcdata_alias_answered_ = false;
  int mcdata_alias_subscription_result_ = 0;
  std::vector<std::pair<std::string, std::vector<std::string>>> mcdata_pending_alias_changes_;
  std::set<std::string> mcdata_takeover_possible_, mcdata_takeover_wanted_;
  // TS 24.282 clause 22.2.1.3 p6: the status of the MCData user for each functional alias the last NOTIFY of the
  // subscription named (activating, activated, deactivating, take-over-possible), by alias.
  std::map<std::string, std::string> mcdata_alias_statuses_;

  // MCData location rules (mcdata/location_rules.cpp): TS 24.282 clause 22.2.1.4 (functional aliases) and clause
  // 8.2.6.2 (the MCData user profile's affiliation rules). Where the client was in each rule's areas at the last
  // position (none before the first), the last position, the groups a rule affiliated, the aliases a location criterion
  // activated and those the profile locks against a manual deactivation.
  McpttProfileRules mcdata_location_rules_;
  std::map<std::string, bool> mcdata_rule_area_inside_;
  std::optional<location::Point> mcdata_last_position_;
  std::set<std::string> mcdata_rule_affiliated_groups_, mcdata_aliases_by_location_, mcdata_alias_locks_;
  void take_mcdata_profile_rules(const std::string &profile);
  bool mcdata_rule_area_crossed(const std::string &key, const std::vector<location::Area> &areas, bool entry,
                                double lat, double lon);
  void mcdata_location_rules(const location::Point &position);
  bool mcdata_rule_aliases_met(const McpttAffiliationRule &rule) const;
  void mcdata_rules_aliases_changed(const std::set<std::string> &before);
  void mcdata_apply_affiliation_rules(const std::map<std::string, std::pair<bool, bool>> &fulfilled,
                                      const char *trigger);
  void mcdata_check_manual_deaffiliation(const std::vector<std::string> &groups) const;
  void mcdata_check_manual_alias_deactivation(const std::vector<std::string> &aliases) const;

  void mcdata_functional_alias(const std::string &action, const std::vector<std::string> &aliases);

  void mcdata_publish_functional_alias(const std::string &action, const std::vector<std::string> &aliases);

  void mcdata_alias_subscribe();

  SipResponse mcdata_alias_notify(const SipMessage &message);

  void mcdata_notify(Json &received, mcdata::DispositionNotification type);

  void mcdata_display(const std::string &id);

  // ---- MCData incoming requests, commands and status (mcdata/dispatch.cpp) ----
  SipResponse mcdata_incoming(const SipMessage &message);

  // In-progress emergency state or emergency alert of a group (TS 24.282 clause 6.3.7.1.2, 16.2.1.3); empty if none.
  std::optional<SipResponse> mcdata_group_state_received(const std::vector<BodyPart> &parts);
  // Media storage discovery response (TS 24.282 clause 10.2.1.3); empty if none.
  std::optional<SipResponse> mcdata_discovery_received(const std::vector<BodyPart> &parts);
  // FD request using HTTP at the terminating client (TS 24.282 clause 10.2.4.2.2).
  SipResponse mcdata_fd_request_received(const std::vector<BodyPart> &parts, const BodyPart &signalling,
                                         const mcdata::Info &info);
  // FD notifications, possibly aggregated (TS 24.282 clause 12.2.1.2).
  SipResponse mcdata_fd_notifications_received(const std::vector<const BodyPart *> &signalling_parts,
                                               const mcdata::Info &info);
  // The server's FD HTTP termination messages (TS 24.282 clause 6.3.6.1, clause 13.2.4.5.2).
  SipResponse mcdata_fd_termination_received(const SipMessage &message, const BodyPart &signalling,
                                             const mcdata::Info &info);
  // FD network notification: the file is no longer available (TS 24.282 clause 12.4.4).
  SipResponse mcdata_fd_unavailable_received(const BodyPart &signalling, const mcdata::Info &info);
  // SDS notifications, possibly aggregated (TS 24.282 clause 12.2.1.2).
  SipResponse mcdata_sds_notifications_received(const std::vector<const BodyPart *> &signalling_parts,
                                                const mcdata::Info &info);
  // Standalone SDS at the terminating client (TS 24.282 clause 9.2.2.2.2, clause 9.2.1.2).
  SipResponse mcdata_sds_received(const std::vector<BodyPart> &parts, const BodyPart &data, const BodyPart &signalling,
                                  const mcdata::Info &info);
  // PCK, signature and decryption of a received DATA PAYLOAD; the failure response, empty when open.
  std::optional<SipResponse> mcdata_open_sds_payload(const std::vector<BodyPart> &parts, const mcdata::Info &info,
                                                     std::string &data_body, std::optional<std::uint32_t> &dppk,
                                                     bool &authenticated);
  // Enhanced status payloads (TS 24.282 clause 14.2.1.2); false when the message is discarded.
  bool mcdata_render_enhanced_status(const mcdata::DataPayload &payload, const std::string &id,
                                     const mcdata::Info &info);
  // Keep a received SDS and answer its disposition request (TS 24.282 clause 9.2.1.3).
  bool mcdata_sds_accepted(Json &received, const mcdata::SdsSignalling &sds, const std::string &id,
                           const mcdata::Info &info);
  void mcdata_deliver_sds(Json &received, const mcdata::SdsSignalling &sds, const mcdata::DataPayload &payload,
                          const std::string &id, const mcdata::Info &info);

  void mcdata_tick();

  void mcdata_command(const std::string &cmd);

  // "fd-send": FD using HTTP (TS 24.282 clause 10.2.4.2.1).
  void mcdata_fd_send_command(std::istringstream &words);
  // "sds-session": SDS session over the media plane (TS 24.282 clause 9.2.4.2.3).
  void mcdata_sds_session_command(std::istringstream &words);
  // "fd-media": FD over the media plane (TS 24.282 clause 10.2.5).
  void mcdata_fd_media_command(std::istringstream &words);
  // "sds-status": send an enhanced status (TS 24.282 clause 14.2.1.1).
  void mcdata_sds_status_command(std::istringstream &words);
  // "sds-status-values": a group's operational values, into status.json.
  void mcdata_sds_status_values_command(std::istringstream &words);
  // "ipcon": open or close IP connectivity (TS 24.282 clause 20).
  void mcdata_ipcon_command(std::istringstream &words);
  // "ipcon-ping": the built-in IP application.
  void mcdata_ipcon_ping_command(std::istringstream &words);
  // "sds-media": standalone SDS over the media plane (TS 24.282 clause 9.2.3).
  void mcdata_sds_media_command(std::istringstream &words);
  // "fd-release-intent": announce the release of a file (TS 24.282 clause 13.2.6.3.2.1).
  void mcdata_fd_release_intent_command(std::istringstream &words);
  // "fd-extension-response": answer an extension request (TS 24.282 clause 13.2.6.3.2.3).
  void mcdata_fd_extension_response_command(std::istringstream &words);
  // "fd-cancel", "fd-release", "fd-extend": FD HTTP termination requests.
  void mcdata_fd_cancel_command(const std::string &verb, std::istringstream &words);
  // "mcdata-affiliation-status": fetch, subscribe or unsubscribe (TS 24.282 clause 8.2.3).
  void mcdata_affiliation_status_command(std::istringstream &words);
  // "mcdata-storage": the received messages the client can hold.
  void mcdata_storage_command(std::istringstream &words);
  // "sds-reply": an SDS in the same conversation.
  void mcdata_sds_reply_command(std::istringstream &words);
  // "mcdata-alert": emergency alert or its cancellation (TS 24.282 clause 16.2.1.1).
  void mcdata_alert_command(std::istringstream &words);
  // "mcdata-fa": functional alias status change or use (TS 24.282 clause 22.2.1.2).
  void mcdata_fa_command(std::istringstream &words);
  // "sds", "sds-group", "sds-adhoc", "sds-fa": standalone SDS (TS 24.282 clause 9.2.1.1).
  void mcdata_sds_command(const std::string &verb, std::istringstream &words);

  void mcdata_status();

  // ---- MCPTT call state, floor participant messages and media (mcptt/call_media.cpp) ----
  void check_remote(const MediaDescription &media, bool private_call = false);
  // TS 24.380 clause 14.4: the negotiated media of an SDP answer (or offer) without the parameters this client did
  // not offer.
  MediaDescription negotiated_media(MediaDescription media) const;

  void call_state(std::string_view id, SipCallState state, int code);

  // Clear the state of this client's ended MCPTT call (TS 24.380 clause 6.2.2).
  void clear_call_state();

  void send_floor(FloorType type);
  // TS 24.380 clauses 6.2.4.7.4, 6.2.4.3.8 to 6.2.4.3.10: the verbs "queued-requests [<MCPTT ID>...]",
  // "media-stop", "media-resume" and "revoke-request <MCPTT ID>" (mcptt/call_media.cpp).
  void queued_requests_command(const std::string &arguments);
  void media_flow_command(bool resume);
  void revoke_request_command(const std::string &user);
  // The session was initiated as a broadcast group call (TS 24.380 clause 6.2.4.6.4 step 6).
  bool broadcast_session() const;
  // TS 24.380 clauses 8.2.9, 6.2.4.5.8: the talkers of a Floor Taken; clauses 6.2.4.x.7/9/10/14: Floor Release Multi
  // Talker; clauses 6.2.4.7.6, 6.2.4.9.15: Queued Floor Requests.
  void floor_taken_talkers(const FloorPacket &packet, const std::string &previous_owner, std::uint32_t previous_ssrc);
  void floor_release_multi_talker(const FloorPacket &packet);
  void queued_floor_requests_received(const FloorPacket &packet, FloorParticipantState state_before);
  void talkers_status();
  // A received talker's 20 ms frame, mixed with the other talkers' (mcptt/live_audio.cpp); flush: mix what is there.
  void mix_talkers(bool flush);
  // Received audio (one talker's, or the mix): to the live output or the received audio buffer.
  void deliver_received_audio(const std::vector<std::int16_t> &pcm);
  // The Floor Request, Floor Release or Floor Queue Position Request that send_floor() sends.
  FloorPacket floor_message(FloorType type) const;

  void release(std::optional<std::uint16_t> revoke_indicator = std::nullopt);
  void has_permission_floor_idle(const FloorPacket &packet);

  void save_audio();

  // Whether a media or floor control packet comes from the server's SDP address and port (media.server_source).
  bool sent_by_server(const sockaddr_in &source, const std::string &address, std::uint16_t port) const;
  // Where to send to the server's SDP address and port: with media.server_source "port", the address the server's
  // packets on that port came from, once one has (so that replies follow the server's flow through a NAT).
  std::string server_target(const std::string &address, std::uint16_t port) const;
  // media.server_source "port": the address each server port's packets came from.
  mutable std::map<std::uint16_t, std::string> server_sources_;
  void floor_packet(const Datagram &datagram);

  void floor_message(FloorPacket packet, bool multicast);

  static bool from_server_address(const sockaddr_in &source, const std::string &address);

  void audio_packet(const Datagram &datagram, bool multicast = false);

  // ---- MBMS usage (core/mbms.cpp): TS 24.379 clause 14.3, TS 24.281 clause 16.2, TS 24.380 clause 10.3 ----
  // An announced bearer (by TMGI): its service, <announcement>, SDP, the MBMS public service identity that announced
  // it, the host group and port of its general purpose subchannel and, while the emulated MBMS interface can receive
  // it, the socket joined to it; whether "listening" was reported last, and accepted.
  struct MbmsBearer {
    MbmsService service = MbmsService::Mcptt;
    MbmsAnnouncement announcement;
    std::string sdp, psi, general_purpose_address;
    std::uint16_t general_purpose_port = 0;
    std::unique_ptr<UdpSocket> socket;
    bool reported_listening = false, accepted = false;
    // TS 24.379 clause 14B.3.2: a 5G MBS session (keyed by its MBS session ID) rather than an MBMS bearer, its mode
    // and whether the server wants UE session join notifications (clause 14B.3.5).
    bool mbs = false;
    std::string mode;
    std::optional<bool> report_join;
    // TS 24.379 clause 14.3.2 step 1 f: the MSCCK of the general purpose subchannel's "a=key-mgmt", whose SRTCP
    // protects the bearer's subchannel control messages (TS 24.380 clause 13.3.3); none when they are clear.
    std::unique_ptr<ProtectedCall> mscck;
  };
  bool mbms_enabled_ = false;
  std::string mbms_interface_ = "0.0.0.0";
  // The emulated MBMS interface: the MBMS service areas the UE is in, the TMGIs with bad radio conditions ("all":
  // every bearer).
  std::set<std::string> mbms_areas_, mbms_bad_;
  std::map<std::string, MbmsBearer> mbms_bearers_;
  // Bearers whose announcement was cancelled after "listening" was reported: service and PSI to report to.
  std::map<std::string, std::tuple<MbmsService, std::string, bool>> mbms_cancelled_;
  // TS 24.379 clause 14.3.4 (TS 24.281 clause 16.2.4): the MuSiK of each service's key download, whose SRTCP protects
  // the floor (transmission) control over the subchannels (TS 33.180 clause 9.2.2).
  std::unique_ptr<ProtectedCall> mbms_musik_, mcvideo_mbms_musik_;
  [[nodiscard]] std::vector<std::uint8_t> mbms_open_control(std::span<const std::uint8_t> bytes, const MbmsBearer &bearer);
  [[nodiscard]] static std::uint8_t mbms_mki_purpose(std::span<const std::uint8_t> bytes);
  // TS 24.379 clause 14.3.3.1: the bearers reported as about to be suspended.
  std::set<std::string> mbms_suspending_;
  void mbms_suspension_report(const std::string &tmgi, bool suspending);
  void mbms_group_dynamic_data(MbmsService service, std::span<const std::uint8_t> bytes);
  void mbms_paged(const SubchannelMessage &message);
  void mbms_configure();
  [[nodiscard]] const std::string *mbms_usage_body(const SipMessage &message, MbmsService service) const;
  SipResponse mbms_message(const SipMessage &message, MbmsService service, const std::string &body, bool mbs);
  void mbms_update();
  void mbms_report(MbmsService service, const std::string &psi, bool listening, const std::vector<std::string> &tmgis,
                   bool mbs = false);
  [[nodiscard]] static BodyPart mbms_status_part(MbmsService service, bool mbs, const MbmsListeningStatus &status);
  void mbs_join_notification(const std::string &session, bool join, const std::string &mcptt_session = {});
  void mbms_poll();
  void mbms_subchannel_message(const std::string &tmgi, const SubchannelMessage &message);
  void mbms_command(const std::string &cmd);
  void publish_mbms();

  // ---- MCPTT media over an MBMS subchannel (mcptt/multicast.cpp): TS 24.380 clauses 10.3.2 to 10.3.4 ----
  // The subchannels the Map Group To Bearer messages on the general purpose subchannels associated with groups
  // (TS 24.380 clause 10.3.2), by group URI. While the call of a mapped group is active the client has joined its
  // subchannel (multicast_socket_) and keeps the window of sequence numbers received so that a packet that arrives
  // both by unicast and over the subchannel is kept once; the packets that come ahead of a gap wait a little for the
  // ones the radio still delays (held_rtp_).
  std::map<std::string, MbmsMapping> mbms_mappings_;
  std::unique_ptr<UdpSocket> multicast_socket_;
  client_rules::RtpReceiveWindow rtp_window_;
  struct HeldRtp {
    std::uint64_t since;
    Datagram datagram;
    bool multicast;
  };
  std::vector<HeldRtp> held_rtp_;
  bool releasing_held_rtp_ = false;
  // The session, group and TMGI of the joined subchannel's listening status reports (TS 24.379 clause 14.3.3.2).
  std::string multicast_session_, multicast_group_, multicast_tmgi_;
  // TS 24.380 clause 10.3.3: the message sequence numbers of the floor control messages over the joined subchannel.
  FloorSequenceTracker mbms_floor_sequence_;
  void mbms_floor_packet(const Datagram &datagram);

  void multicast_join();

  void multicast_leave(bool report);

  void multicast_report(bool listening);

  void multicast_poll();

  void mbms_mapped(const std::string &tmgi, const SubchannelMessage &message);

  void mbms_unmapped(const SubchannelMessage &message);

  [[nodiscard]] bool duplicate_rtp(std::span<const std::uint8_t> packet, bool multicast);

  // Reordering and loss concealment of the speech received by unicast (media.reorder_ms, default 160; 0: off): how
  // long a packet that comes ahead of a gap waits for the missing ones, the last packet decoded, and the silence in
  // place of the lost ones.
  [[nodiscard]] std::uint64_t unicast_reorder_ms() const;
  struct DecodedRtp {
    std::uint32_t ssrc;
    std::uint16_t sequence;
    std::uint32_t timestamp;
  };
  std::optional<DecodedRtp> last_decoded_rtp_;
  void conceal_lost_speech(std::span<const std::uint8_t> packet, const std::string &sender, std::uint64_t now);

  // RFC 6263 keepalives of a client behind a NAT (media.nat_keepalive_s, off unless configured), which open and keep
  // the NAT's bindings of its speech and floor control ports, for a server that latches to them (RFC 4961).
  std::string keepalive_dialog_;
  std::uint64_t next_keepalive_ = 0;
  unsigned keepalives_sent_ = 0;
  void nat_keepalive_tick(std::uint64_t now);

  [[nodiscard]] bool hold_rtp(const Datagram &datagram, bool multicast);

  void release_held_rtp(std::uint64_t now, bool all = false);

  void kept_rtp(std::span<const std::uint8_t> packet);

  // ---- Live audio for the dispatcher (mcptt/live_audio.cpp, media.live) ----
  void open_live_audio();
  // "ptt live": transmit the microphone frames of media.live until "release".
  void start_live_transmission();
  // A received frame to the dispatcher's service, as 16-bit little-endian PCM.
  void forward_live_audio(const std::vector<std::int16_t> &pcm);
  // Microphone PCM from the dispatcher's service.
  void receive_live_audio();
  // The next 20 ms frame of the microphone, silence when none has arrived.
  void live_speech_tick(std::uint64_t now);

  // ---- Received talk bursts for an agent (mcptt/speech_capture.cpp, media.speech_dir) ----
  // Keep a received speech frame of the talker; a new talker ends the burst before.
  void capture_speech(const std::vector<std::int16_t> &pcm, std::uint32_t ssrc, const std::string &from,
                      std::uint64_t now);
  // End the burst when the floor passed on or went idle, or after a gap without floor control.
  void speech_capture_tick(std::uint64_t now);
  // Write the burst as a WAV file and report it (speech_received).
  void end_speech(const char *reason);

  // ---- Live video for an agent (mcvideo/live_video.cpp, mcvideo.live) ----
  // Open the FIFO of mcvideo.live; without mcvideo.live nothing.
  void open_live_video();
  // Read the pictures written to the FIFO; the latest complete one is transmitted.
  void receive_live_video();
  // The encoder settings: mcvideo.live's picture size, frame rate and bit rate, else the defaults.
  video::EncoderOptions mcvideo_encoder_options() const;
  // The picture to transmit next: the latest live picture, or without mcvideo.live the test pattern.
  video::Frame mcvideo_picture(const video::EncoderOptions &options, std::uint32_t index) const;
  // mcvideo.live_receive: a received picture (an access unit) to the client page's service.
  void forward_live_video(const video::AccessUnit &unit, std::uint32_t timestamp);

  // ---- Control commands (core/commands.cpp) ----
  void command(const std::string &command_line);

  void run_command(const std::string &cmd);

  // "regroup create|users|remove ..." (TS 24.379 clause 16.2.1.1, clause 16.2.1.2).
  void regroup_request_command(const std::string &cmd);
  // "priority <0..99>": the floor priority asked for.
  void floor_priority_command(const std::string &cmd);
  // "answer-mode auto|manual": the commencement mode of incoming calls.
  void answer_mode_command(const std::string &cmd);
  // "group <group> [from=<group>]": select and affiliate to a group (TS 24.379 clause 9.2.1.2).
  void select_group(const std::string &cmd);
  // "answer" or "reject" a call awaiting manual commencement (TS 24.379 clause 6.2.3.2).
  void answer_command(const std::string &cmd);
  // "call ...", "chat ...", "rejoin": MCPTT information and priority of a group call (TS 24.379 clause 10.1.1.2.1.1).
  void group_call_command(const std::string &cmd);
  // Floor and media set-up and the INVITE of a group call.
  void invite_group_call(const std::string &cmd, bool chat, McpttInfo &info, const std::vector<SipHeader> &headers);
  // ---- Pre-established session (mcptt/pre_established.cpp): TS 24.379 clause 8, TS 24.380 clause 9.2 ----
  // TS 24.379 clause 8.2.1: the client's pre-established session: its dialog, the URI identifying it (the Contact of
  // the 200 (OK)), its media on the client's speech and floor sockets plus an RTCP socket, its ICE agent (clause 4.9:
  // the controlling agent, as the offerer) and the call setup control state machine of TS 24.380 clause 9.2.2.
  struct PreSession {
    std::string dialog, uri;
    MediaDescription local;
    std::optional<MediaDescription> remote;
    std::unique_ptr<UdpSocket> rtcp;
    std::unique_ptr<IceAgent> ice;
    std::unique_ptr<PreEstablishedClient> control;
    std::string state = "establishing"; // "establishing", "established", "releasing"
  };
  std::unique_ptr<PreSession> pre_session_;
  bool pre_session_implicit_ = false; // the call's REFER carried an implicit floor request (TS 24.379 clause 6.4)
  // TS 24.379 clause 10.1.1.2.2.2: a call offered by re-INVITE in the session (manual commencement) waits for the
  // user's answer by this transaction; the call is "answering" until the Connect gives its session identity.
  std::optional<std::string> pre_session_reinvite_;
  bool pre_session_answering_ = false;
  // This client's own call being set up without any indication to its user: a locally initiated ambient listening call
  // (TS 24.379 clause 11.1.6.2.0, listened-to MCPTT user) or the private call a remotely initiated private call request
  // with <notify-remote-user> "false" asked for (clause 11.1.7.2.2 3) a), 4) a)). Its call state stays "idle"; the
  // pre-established session's Connect to it is still this client's own call (TS 24.380 clause 9.2.2.3.5). Until the
  // call is established or ends.
  bool own_setup_hidden_ = false;
  // The next private call is the one of a remotely initiated private call request with <notify-remote-user> "false".
  bool next_call_silent_ = false;
  SipResponse pre_session_call_offer(const SipMessage &message);
  // "pre-establish [implicit]" (TS 24.379 clause 8.2.1); "pre-session-modify [implicit|explicit] [update]"
  // (clause 8.3.1.1); "pre-session-release" (clause 8.4.1.1).
  void pre_establish_command(const std::string &cmd);
  void pre_session_modify_command(const std::string &cmd);
  void pre_session_release_command();
  void pre_session_answered(const SipResponse &response);
  std::unique_ptr<IceAgent> pre_session_agent(const MediaDescription &local);
  // TS 24.379 clauses 8.3.1.2 and 8.4.1.2: a request in the session's dialog; nothing when it is not.
  std::optional<SipResponse> pre_session_request(const SipMessage &message);
  std::optional<SipResponse> pre_session_request_response(const SipMessage &message);
  // TS 24.379 clause 11.1.6.2.2.4: a SIP INFO request with a <release-reason> in the session's dialog.
  SipResponse pre_session_info(const SipMessage &message);
  // TS 24.380 clauses 9.2.2.2.2 and 9.2.2.3.3: the session's dialog confirmed or ended; false when it is not.
  bool pre_session_state(std::string_view dialog, SipCallState state);
  bool pre_session_media(std::string_view dialog, const MediaDescription &media);
  // TS 24.379 clause 4.9 (RFC 8445 section 7.3, RFC 7983): a STUN datagram of a socket of the session.
  bool pre_session_stun(IceStream stream, unsigned component, const Datagram &datagram);
  void pre_session_poll();
  void pre_session_status();
  // Calls over the session (TS 24.379 clauses 10.1.1.2.2, 10.1.2.2.2, 6.2.4.2; TS 24.380 clause 9.2.2).
  [[nodiscard]] bool pre_session_usable() const;
  [[nodiscard]] bool call_over_pre_session() const { return dialog_.starts_with("pre-call-"); }
  // TS 24.379 clauses 10.1.1.2.1.3 to 10.1.1.2.1.5, 10.1.2.2.1.3 to 10.1.2.2.1.5, 11.1.1.2.1.4 and 11.1.1.2.1.5 ("This
  // clause covers both on-demand session and pre-established sessions"): the dialog of a re-INVITE the client sends
  // during a call: the call's own, or for a call over the pre-established session, which has no dialog of its own
  // (its "pre-call-..." identifier), the session's, sent to its remote target, the URI identifying the session (the
  // Contact of its 200 (OK), clause 8.2.2 step 9 a). Throws when the session is gone.
  [[nodiscard]] std::string call_reinvite_dialog() const;
  // The SDP offer of that re-INVITE: offer_media() in the call's own dialog (clause 6.2.1); in the session's "based
  // upon the parameters already negotiated for the pre-established session" (clause 10.1.1.2.1.3 step 6, clause
  // 10.1.1.2.1.4 step 7; NOTE 2: the same speech and floor control media-level sections), with the call's implicit
  // floor request (clause 6.4) and the session's ICE attributes.
  [[nodiscard]] MediaDescription call_reinvite_offer() const;
  std::string pre_session_refer_call(const std::vector<std::string> &targets, std::vector<BodyPart> parts,
                                     std::vector<SipHeader> entry_headers, const std::vector<SipHeader> &headers,
                                     bool with_sdp);
  // TS 24.379 clause 10.1.1.2.4.2: the rejoin of the ongoing prearranged group call `session_uri_` within the
  // pre-established session (REFER). Returns the call's local identifier ("pre-call-...").
  std::string pre_session_rejoin(const McpttInfo &info, const std::vector<SipHeader> &headers);
  // TS 24.379 clause 6.2.4.2 (leave) and, release_for_all, clause 6.2.5.2 with the Reason of clause 17.2.3.2.1 1)
  // (the release of an ad hoc group session for all).
  void pre_session_leave(bool release_for_all = false, const std::string &release_reason = {});
  // The same REFER "BYE" for the held call of a transfer (TS 24.379 clause 11.1.8.2.1), which was over the session.
  void pre_session_leave_held(const CallSnapshot &held);
  // TS 24.379 clauses 17.2.2.2.1 and 17.2.5.2.1: an ad hoc group call over the pre-established session (REFER), set
  // up from a list, criteria or an emergency alert's group, or rejoined by its session identity. Returns the call's
  // local identifier ("pre-call-...").
  std::string adhoc_pre_session_refer(adhoc_refer::Request request, const std::vector<SipHeader> &headers);
  std::string adhoc_pre_session_rejoin(const McpttInfo &info, const std::vector<SipHeader> &headers = {});
  // TS 24.379 clauses 17.2.2.2.1 and 17.2.2.1.1 (first paragraph): whether the MCPTT service configuration allows ad
  // hoc group calls (<allow-adhoc-group-call-support>); refuses (throws) after telling the user when it does not.
  void require_adhoc_service_support(bool pre_established);
  bool pre_session_floor(const Datagram &datagram);
  void pre_session_message(const PreEstablishedMessage &message);
  void pre_session_connected(const PreEstablishedMessage &connect);
  void pre_session_send(const PreEstablishedMessage &message);
  // "chat-join <group>": test aid for the server's implicit affiliation checks.
  void chat_join_command(const std::string &cmd);
  // "ptt <wav>": request the floor and transmit (TS 24.380 clause 6.2.4.3.5).
  void ptt_command(const std::string &cmd);
  // "hangup": release the call.
  void hangup_command();
  void adhoc_release();
  void adhoc_alert_modify(const std::string &arguments);
  // "deaffiliate": end the call and withdraw the affiliation (TS 24.379 clause 9.2.1.2).
  void deaffiliate_command();
  // "options <SIP URI>": reachability probe (RFC 3261 section 11).
  void options_command(const std::string &cmd);

  // ---- The periodic tick (core/client.cpp) ----
  void tick();

  // Floor participant timers and the end of transmission (TS 24.380 clause 11.1.1).
  void floor_participant_tick(std::uint64_t now);
  // The next 20 ms speech frame, or the end of the transmission.
  void speech_tick(std::uint64_t now);
  // One 20 ms speech frame as AMR-WB in RTP to the call's media address.
  void send_speech_frame(const std::array<std::int16_t, 320> &frame, bool marker, std::uint64_t now);
  // The status file and the received audio, every 200 ms.
  void save_status(std::uint64_t now);
  // Floor participant and priority state of the status file.
  void floor_and_priority_status();

  // ---- Start-up steps and one pass of the run loop (core/client.cpp; run() is public) ----
  // MCPTT user profile and group document at start-up (TS 24.484 clause 8.3.1A).
  void load_user_documents();
  // mcptt.group_from_profile: the configured group gives way to one of the user profile.
  void group_from_profile();
  // KMS key provisioning and the CSKs (TS 33.180 clause 5.3.3, clause 5.4).
  void provision_keys();
  void provision_identity_keys();
  // One pass of the run loop.
  void run_once();
  // The floor control packets waiting (run_once serves them twice a pass).
  void floor_poll();

public:
  // ---- Construction, start-up (core/client.cpp) ----
  explicit Client(Json cfg, bool disable_tls);

  void read_mcvideo_profile();
  void read_mcdata_profile();

  bool mcvideo_profile_allows(const std::string &action) const;
  // TS 24.281 clauses 6.2.8.1.6 to 6.2.8.1.10, 6.2.8.1.22, 6.2.8.1.27 and 6.2.8.3.1: refuses (throws) a user request
  // whose action the MCVideo user profile does not grant; the procedure is then skipped and the user told
  // (mcvideo_not_authorised event, status mcvideo_not_authorised).
  void require_mcvideo_profile(const char *action, const char *what);
  // TS 24.281 clauses 6.2.8.1.6 2), 6.2.8.1.8 1) a) b) and 6.2.8.3.1.1 1) a) b): refuses (throws) a priority request
  // whose target the "entry-info" and <uri-entry> of the profile's target entry (entry: emergency_group_initiation,
  // imminent_group_initiation, group_emergency_alert or emergency_private_recipient) do not allow.
  void require_mcvideo_target(const char *entry, const std::string &target, const char *what);

  // ---- IdMS sign-in and token renewal (core/tokens.cpp) ----
  // Logs in at the IdMS and takes the access token, once its identity matches this client.
  // Refresh tokens (TS 33.180 annex B.4.2.5, annex B.5): the IdMS's refresh token renews the access
  // token without the password. With oauth.refresh_token_file (an activated device),
  // the token and the authentication's nonce are kept there, owner-only, across
  // restarts, and the configuration need not hold the password.
  std::string refresh_token_, auth_nonce_;
  bool refresh_loaded_ = false;
  unsigned token_refreshes_ = 0, password_logins_ = 0, browser_logins_ = 0;
  // Refusals of the refresh grant in a row; the second is final (client_rules::refresh_refusal_final).
  unsigned refresh_refusals_ = 0;

  void load_refresh_state();

  void keep_refresh_state(const Json &tokens);

  // TS 24.482 clause 6.2.1 and TS 33.180 annexes B.4 and B.5: one token grant, run on a worker thread (grant_tokens
  // touches no client state): the IdMS settings and refresh state it starts from, and what it brings back.
  struct TokenGrant {
    Json oauth;
    std::string refresh_token, nonce;
    unsigned refusals = 0;
    std::int64_t expires = 0;
    Json tokens;
    enum class Kind { none, refresh, browser, password } kind = Kind::none;
    bool authorization_used = false, refresh_cleared = false;
    std::exception_ptr error;
  };

  static TokenGrant grant_tokens(const HttpClient &idms, TokenGrant grant);

  void take_token_grant(const TokenGrant &grant);

  // The run loop's side of the token grant: done(nullptr) once the access token is taken, done(error) otherwise.
  void request_tokens(std::function<void(std::exception_ptr)> done);

  void take_tokens(const Json &tokens);
  // The ID token's identities were checked at sign-in (take_tokens): a refresh without an ID token keeps them.
  bool identity_checked_ = false;

  // TS 33.180 annex B.12: the access token for a request while expires_in says it is valid; throws once it has
  // expired, or before there is one ("no client requests shall be made using the expired token").
  const std::string &access_token() const;
  // RFC 6750 section 2.1 (TS 33.180 annex B.10): the Authorization header field value of the access token.
  std::string bearer() const { return "Bearer " + access_token(); }

  // The worker thread of the token grants and its hand-off to the run loop (run_once). Declared after the HTTP
  // clients: it is destroyed (and its job waited for) first.
  Handoff handoff_;
  BackgroundJob token_job_{handoff_};

  void schedule_token_renewal();

  void renew_token();

  void reauthorize(std::uint64_t csk_outlive_unix = 0);

  void authorization_lost(const std::string &what, const SipResponse &response);

  // ---- The run loop (core/client.cpp) ----
  void run();
};
} // namespace mcx
