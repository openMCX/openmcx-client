//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// MCVideo client: media security keys, service authorisation, affiliation, test commands and status
// (TS 24.281 clauses 4.7, 7.2, 8.2.1). Member functions of Client (declared in client.hpp).
//
// Specifications: TS 24.281 V19.6.0 (Rel-19), TS 24.581 V19.2.0 (Rel-19), TS 24.481 V19.3.0 (Rel-19),
// TS 33.180 V19.4.0 (Rel-19), RFC 5875.

#include "client.hpp"

#include <cstdlib>
#include <fstream>

namespace mcx {

//------------------------------------------------------------------------------
// Lab use only, like MCX_CSK_KEYLOGFILE (core/client.cpp) and SSLKEYLOGFILE: with the environment variable
// MCX_PCK_KEYLOGFILE set, each MCVideo PCK the client binds to a call (generated as the initiator, or opened from the
// caller's I_MESSAGE) is appended to that file as "PCK <MCVideo ID> <PCK-ID> <hex PCK> <hex RAND>", so that a test
// system can authenticate and decrypt the call's SRTP media (TS 33.180 clause 7.4.1) between two real clients. Nothing
// is written without the variable.
namespace {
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
} // namespace

//------------------------------------------------------------------------------
// Helper: the MCVideo selected group: the one a remote change set (TS 24.281 clause 9.2.4.2.2), else the configured
// one.
std::string Client::mcvideo_group() const {
  return mcvideo_selected_group_.empty() ? cfg_.at("mcvideo").at("group_id").get<std::string>()
                                         : mcvideo_selected_group_;
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 10.2.2.2.1 step 8 and 15.2.1.1 with TS 33.180 clause 7.4.1: a one-to-one call's media under a
// PCK the caller generates for the called MCVideo ID, offered in a=key-mgmt; its streams take the MCVideo private call
// CS-IDs 2 (initiator) and 3 (receiver) of TS 33.180 table E.1.3-1.
// Step 8 d): "shall encrypt the PCK to a UID associated to the MCVideo client using the MCVideo ID and KMS URI of the
// invited user as determined by the procedures of clause 6.2.8.3.9": the KMS URI keys the PCK (IDRkmsr, TS 33.180
// annex E.2) with that KMS's certificate (its own, or an External KMS's from the Home KMS, TS 33.180 clause 5.2.8.3);
// after a KMS Redirect Response, the receiver KMS selected by TS 33.180 clause 5.2.8.2.5.
std::optional<keying::KeyMessage> Client::mcvideo_offer_pck(const std::string &target) {
  if (!protected_media()) return std::nullopt;
  auto &call = *mcvideo_call_;
  if (!mcvideo_keys_) throw std::runtime_error("MCVideo key management client unavailable");
  auto [kms, source] = mcvideo_redirect_kms_.first == target
                           ? std::pair{std::exchange(mcvideo_redirect_kms_, {}).second, std::string("kms-redirect")}
                           : mcvideo_target_kms(target);
  if (!mcvideo_keys_->knows_kms(kms)) {
    status_["mcvideo_private_call_kms"] = {{"target", target}, {"kms_uri", kms}, {"source", source}, {"known", false}};
    throw std::runtime_error("no KMS certificate for the KMS URI of " + target + ": " + kms);
  }
  auto [key, message] = mcvideo_keys_->make_pck(target, kms);
  call.local.protected_media = true;
  call.local.key_mgmt = std::move(message);
  status_["mcvideo_private_call_kms"] = {{"target", target}, {"kms_uri", kms}, {"source", source}, {"known", true}};
  event("mcvideo_private_call_kms", status_["mcvideo_private_call_kms"]);
  return key;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 6.2.8.3.9, on network operation: "1) shall search for the <entry> element of the <PrivateCallURI>
// element of the <PrivateCallOnNetwork> element of the <PrivateCallList> element ... of the MCVideo user profile
// document ... containing the identified MCVideo ID; a) if the identified MCVideo ID is found and if the <entry>
// element of the <PrivateCallKMSURI> element ... is not empty, shall retrieve the KMS URI contained therein; or b) if
// the identified MCVideo ID is not found or the <entry> element of the <PrivateCallKMSURI> element is empty, shall
// retrieve the <kms> element of the <App-Server-Info> element of the <on-network> element of the MCVideo UE initial
// configuration document": this client's KMS URI (security.kms_id, else security.kms_uri, the KMS it is provisioned
// by).
std::pair<std::string, std::string> Client::mcvideo_target_kms(const std::string &target) const {
  return profile_target_kms(
      mcvideo_profile_.value("private_call_kms", Json::object()).get<std::map<std::string, std::string>>(),
      *mcvideo_keys_, target);
}

//------------------------------------------------------------------------------
// TS 33.180 clause 7.4.1: the offer or answer is out: the PCK is selected for this call, and a re-INVITE does not
// carry it again.
void Client::mcvideo_bind_pck(const keying::KeyMessage &key, bool initiator) {
  auto &call = *mcvideo_call_;
  call.local.key_mgmt.clear();
  mcvideo_protection_.set_private(key, initiator);
  call.pck_id = key.csb_id;
  keylog_pck(key, mcvideo_user());
  status_["mcvideo_private_key_id"] = key.csb_id;
  event("mcvideo_private_call_key", {{"pck_id", key.csb_id}, {"initiator", initiator}});
}

//------------------------------------------------------------------------------
// TS 24.281 clause 4.7.1 with TS 24.481 clause 6.3.13.2.1: the group's GMK through the subscription to the <GKTPs>
// element of the MCS GKTP document, sent to the MCVideo server.
void Client::mcvideo_subscribe_keys() {
  if (!protected_media() || !mcvideo_keys_) return;
  McpttInfo info;
  info.access_token = token_;
  info.client_id = client_id();
  info.request_uri = mcvideo_group();
  std::vector<BodyPart> parts{{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)},
                              {"application/resource-lists+xml", keying::gktp_resource_list(mcvideo_group())}};
  const auto boundary = "mcx-" + random_id();
  mcvideo_key_refresh_at_ = 0;
  mcvideo_key_subscription_ = sip_.subscribe(
      mcvideo_service_uri(), "xcap-diff", key_subscription_expires_s(),
      {{"P-Preferred-Service", mcvideo_service.icsi}, {"Accept", "application/xcap-diff+xml"}},
      [this](const SipResponse &response) {
        if (response.status_code < 200) return;
        if (response.status_code >= 300) {
          mcvideo_key_subscription_.clear();
          failure("MCVideo group key subscription: " + std::to_string(response.status_code));
          return;
        }
        mcvideo_key_refresh_at_ = key_refresh_time(response);
        schedule([this] { mcvideo_update_key_subscriptions(); });
      },
      "multipart/mixed; boundary=" + boundary, multipart_body(parts, boundary));
  mcvideo_key_group_ = mcvideo_group();
}

//------------------------------------------------------------------------------
// TS 24.481 clause 6.3.13.2.1: the NOTIFY (RFC 5875 xcap-diff) of a GKTP subscription to the MCVideo server (the
// selected group's or one of mcvideo_update_key_subscriptions): open the GMK it carries (TS 33.180) and keep it for
// its group; the media use it now if its group is that of the call in progress, or, without a call, the selected one.
SipResponse Client::mcvideo_key_notify(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  if (asserted_identity(message) != mcvideo_service_uri() || message.from_uri != mcvideo_service_uri()) {
    response.status_code = 403;
    return response;
  }
  const bool selected = message.dialog_id == mcvideo_key_subscription_;
  std::string key_group = selected ? mcvideo_key_group_ : std::string{};
  if (!selected)
    for (const auto &[group, dialog] : mcvideo_extra_key_subscriptions_)
      if (dialog == message.dialog_id) key_group = group;
  if (key_group.empty()) {
    // RFC 6665 section 4.1.2.3: the final NOTIFY of a subscription this client ended is accepted
    if (mcvideo_closing_key_subscriptions_.contains(message.dialog_id)) {
      if (get_header(message.headers, "Subscription-State").starts_with("terminated"))
        mcvideo_closing_key_subscriptions_.erase(message.dialog_id);
      return response;
    }
    response.status_code = 481; // RFC 6665 section 4.1.3
    return response;
  }
  const auto in_use = mcvideo_call_key_group();
  if (get_header(message.headers, "Subscription-State").starts_with("terminated")) {
    mcvideo_group_keys_.erase(key_group);
    mcvideo_wanted_key_groups_.erase(key_group); // asked again only when called again
    if (key_group == in_use) mcvideo_protection_.clear_group();
    if (selected) {
      mcvideo_key_subscription_.clear();
    } else {
      mcvideo_extra_key_refresh_at_.erase(message.dialog_id);
      mcvideo_extra_key_subscriptions_.erase(key_group);
    }
    event("mcvideo_group_key_subscription_ended", {{"group_id", key_group}});
    schedule([this, key_group] { mcvideo_key_wait_done(key_group, false); });
    return response;
  }
  if (!mcvideo_keys_ || message.content_type != "application/xcap-diff+xml") {
    response.status_code = 400;
    return response;
  }
  const auto document = keying::parse_gktp_xcap_diff(message.body, key_group, xcap_root());
  const auto key = mcvideo_keys_->open_group(gms_identity(), key_group, document);
  mcvideo_group_keys_[key_group] = key;
  mcvideo_wanted_key_groups_.erase(key_group);
  if (key_group == in_use) mcvideo_protection_.set_group(key);
  if (selected) status_["mcvideo_group_key_id"] = key.csb_id;
  Json held = Json::object();
  for (const auto &[group, held_key] : mcvideo_group_keys_) held[group] = held_key.csb_id;
  status_["mcvideo_group_keys"] = held;
  event("mcvideo_group_key_installed",
        {{"group_id", key_group}, {"key_id", key.csb_id}, {"selected", key_group == in_use}});
  schedule([this, key_group] { mcvideo_key_wait_done(key_group, true); });
  return response;
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.7: the group whose GMK protects a call on [group]: for a regroup using a preconfigured group
// (TS 24.281 clause 21), that group's (TS 24.281 clause 21.2.1.3: the regroup takes its configuration from it);
// otherwise the group itself, a temporary group of the GMS included (TS 24.481 clause 6.3.14: the GMS keys it).
std::string Client::mcvideo_key_group_of(const std::string &group) const {
  if (mcvideo_regroups_.contains(group))
    if (const auto preconfigured = mcvideo_regroups_.at(group).value("preconfigured", std::string{});
        !preconfigured.empty())
      return preconfigured;
  return group;
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.7: the group whose GMK keys the call in progress: for an end-to-end protected ad hoc group call
// the preconfigured group of its <preconfigured-group-id> (TS 24.281 clauses 22.2.2.1.1 2xx step 3 and 22.2.2.1.2
// step 8), otherwise that of the call's group (mcvideo_key_group_of); without a call, the selected group's.
std::string Client::mcvideo_call_key_group() const {
  if (mcvideo_call_ && mcvideo_call_->type == "adhoc" && !mcvideo_call_->security_group.empty())
    return mcvideo_call_->security_group;
  return mcvideo_key_group_of(mcvideo_call_ && !mcvideo_call_->group.empty() ? mcvideo_call_->group : mcvideo_group());
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.1 (as TS 24.379 clause 17.1: "the security related information is used from this preconfigured
// group") and TS 33.180 clause 5.7: the preconfigured groups whose GMK an end-to-end protected MCVideo ad hoc group call
// may be keyed with, subscribed to from the start so that the first invitation finds the key:
// mcvideo.adhoc_security_groups, or, when that is absent, mcptt.adhoc_security_groups (one preconfigured group, with
// its MCPTT and MCVideo configurations, serving both services, as the lab's).
std::vector<std::string> Client::mcvideo_configured_adhoc_security_groups() const {
  const auto configured = [this](const char *service) -> std::optional<std::vector<std::string>> {
    const auto section = cfg_.value(service, Json::object());
    if (!section.is_object() || !section.contains("adhoc_security_groups")) return std::nullopt;
    return section.at("adhoc_security_groups").get<std::vector<std::string>>();
  };
  return client_rules::mcvideo_adhoc_security_groups(configured("mcvideo"), configured("mcptt"));
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.1.1 (on the 2xx, step 3) and clause 22.2.2.1.2 step 8: "if the <preconfigured-group-id>
// element received [...], shall use the security related information from the group configuration associated with the
// received preconfigured group identity": the ad hoc call's video is keyed with that group's GMK (TS 33.180 clause
// 5.7). [received]: the <preconfigured-group-id> of the 2xx or INVITE (empty in a re-INVITE without it: the call keeps
// its group, client_rules::adhoc_key_group). False without the group or its GMK; the group's GMK is then subscribed to
// for later calls.
bool Client::mcvideo_use_adhoc_security(const std::string &received) {
  const auto preconfigured =
      client_rules::adhoc_key_group(received, mcvideo_call_ ? mcvideo_call_->security_group : std::string{});
  if (mcvideo_call_) mcvideo_call_->security_group = preconfigured;
  if (preconfigured.empty()) {
    event("mcvideo_adhoc_security_unavailable", {{"reason", "no preconfigured-group-id"}, {"received", received}});
    return false;
  }
  if (mcvideo_adhoc_security_groups_.insert(preconfigured).second)
    schedule([this] { mcvideo_update_key_subscriptions(); });
  if (!mcvideo_use_group_key(preconfigured) || !mcvideo_protection_.group_ready()) {
    event("mcvideo_group_key_missing",
          {{"group_id", mcvideo_call_ ? mcvideo_call_->group : std::string{}}, {"key_group", preconfigured}});
    return false;
  }
  event("mcvideo_adhoc_security",
        {{"group_id", mcvideo_call_ ? mcvideo_call_->group : std::string{}}, {"key_group", preconfigured}});
  return true;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 4.7.1: select the GMK of [group] for the media; false when it is not held (it is then subscribed
// to, so that a later call finds it).
bool Client::mcvideo_use_group_key(const std::string &group) {
  const auto key_group = mcvideo_key_group_of(group);
  if (const auto found = mcvideo_group_keys_.find(key_group); found != mcvideo_group_keys_.end()) {
    try {
      mcvideo_protection_.set_group(found->second);
      return true;
    } catch (const std::exception &error) {
      event("mcvideo_group_key_unusable", {{"group_id", key_group}, {"reason", error.what()}});
      mcvideo_group_keys_.erase(found);
    }
  }
  if (key_group != mcvideo_key_group_ && !mcvideo_wanted_key_groups_.contains(key_group)) {
    mcvideo_wanted_key_groups_.insert(key_group);
    schedule([this] { mcvideo_update_key_subscriptions(); });
  }
  return false;
}

//------------------------------------------------------------------------------
// TS 24.481 clause 6.3.13.2.1: a GKTP subscription to the MCVideo server for each further group whose GMK the user
// needs (TS 33.180 clause 5.7): the affiliated groups, the regroups' key groups and the groups called without a key;
// those no longer needed end (Expires 0).
void Client::mcvideo_update_key_subscriptions() {
  if (!protected_media() || !mcvideo_keys_ || !mcvideo_authorized_ || mcvideo_key_subscription_.empty()) return;
  std::set<std::string> wanted(mcvideo_wanted_key_groups_);
  for (const auto &group : mcvideo_groups_) wanted.insert(mcvideo_key_group_of(group));
  for (const auto &group : mcvideo_extra_groups_) wanted.insert(mcvideo_key_group_of(group));
  for (const auto &[tgi, regroup] : mcvideo_regroups_.items()) wanted.insert(mcvideo_key_group_of(tgi));
  // TS 24.281 clause 22.1 with TS 33.180 clause 5.7: the preconfigured groups providing the security of ad hoc calls.
  for (const auto &group : mcvideo_configured_adhoc_security_groups()) wanted.insert(group);
  wanted.insert(mcvideo_adhoc_security_groups_.begin(), mcvideo_adhoc_security_groups_.end());
  wanted.erase(mcvideo_key_group_);
  wanted.erase(std::string{});
  for (auto it = mcvideo_extra_key_subscriptions_.begin(); it != mcvideo_extra_key_subscriptions_.end();) {
    if (wanted.contains(it->first)) {
      ++it;
      continue;
    }
    mcvideo_extra_key_refresh_at_.erase(it->second);
    try {
      sip_.request_in_dialog(it->second, "SUBSCRIBE", "", "",
                             {{"Event", "xcap-diff"},
                              {"Accept", "application/xcap-diff+xml"},
                              {"Expires", "0"},
                              {"P-Preferred-Service", mcvideo_service.icsi}});
    } catch (const std::exception &error) {
      event("mcvideo_group_key_subscription_end_failed", {{"group_id", it->first}, {"reason", error.what()}});
    }
    mcvideo_group_keys_.erase(it->first);
    mcvideo_closing_key_subscriptions_.insert(it->second);
    it = mcvideo_extra_key_subscriptions_.erase(it);
  }
  for (const auto &key_group : wanted) {
    if (mcvideo_extra_key_subscriptions_.contains(key_group)) continue;
    McpttInfo info;
    info.access_token = token_;
    info.client_id = client_id();
    info.request_uri = key_group;
    std::vector<BodyPart> parts{{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)},
                                {"application/resource-lists+xml", keying::gktp_resource_list(key_group)}};
    const auto boundary = "mcx-" + random_id();
    const auto dialog = sip_.subscribe(
        mcvideo_service_uri(), "xcap-diff", key_subscription_expires_s(),
        {{"P-Preferred-Service", mcvideo_service.icsi}, {"Accept", "application/xcap-diff+xml"}},
        [this, key_group](const SipResponse &response) {
          if (response.status_code < 200) return;
          const auto found = mcvideo_extra_key_subscriptions_.find(key_group);
          if (found == mcvideo_extra_key_subscriptions_.end()) return;
          if (response.status_code >= 300) {
            event("mcvideo_group_key_subscription_refused", {{"group_id", key_group}, {"status", response.status_code}});
            mcvideo_extra_key_refresh_at_.erase(found->second);
            mcvideo_extra_key_subscriptions_.erase(found);
            mcvideo_wanted_key_groups_.erase(key_group); // not asked again until called again
            mcvideo_key_wait_done(key_group, false);
            return;
          }
          mcvideo_extra_key_refresh_at_[found->second] = key_refresh_time(response);
        },
        "multipart/mixed; boundary=" + boundary, multipart_body(parts, boundary));
    mcvideo_extra_key_subscriptions_[key_group] = dialog;
    event("mcvideo_group_key_subscription", {{"group_id", key_group}});
  }
}

//------------------------------------------------------------------------------
// RFC 6665 section 4.1.2.2: a further MCVideo GKTP subscription refreshed in its dialog; a refused or failed refresh
// ends it, and mcvideo_update_key_subscriptions subscribes again.
void Client::mcvideo_refresh_extra_key_subscription(const std::string &dialog) {
  mcvideo_extra_key_refresh_at_[dialog] = 0;
  std::string key_group;
  for (const auto &[group, held] : mcvideo_extra_key_subscriptions_)
    if (held == dialog) key_group = group;
  if (key_group.empty()) {
    mcvideo_extra_key_refresh_at_.erase(dialog);
    return;
  }
  auto resubscribe = [this, key_group, dialog](const std::string &reason) {
    event("group_key_subscription_refresh_failed", {{"service", "mcvideo"}, {"group_id", key_group}, {"reason", reason}});
    const auto current = mcvideo_extra_key_subscriptions_.find(key_group);
    if (current == mcvideo_extra_key_subscriptions_.end() || current->second != dialog) return;
    mcvideo_extra_key_subscriptions_.erase(current);
    mcvideo_extra_key_refresh_at_.erase(dialog);
    schedule([this] { mcvideo_update_key_subscriptions(); });
  };
  try {
    sip_.request_in_dialog(dialog, "SUBSCRIBE", "application/resource-lists+xml", keying::gktp_resource_list(key_group),
                           {{"Event", "xcap-diff"},
                            {"Accept", "application/xcap-diff+xml"},
                            {"Expires", std::to_string(key_subscription_expires_s())}},
                           [this, dialog, resubscribe](const SipResponse &response) {
                             if (response.status_code < 200 || !mcvideo_extra_key_refresh_at_.contains(dialog)) return;
                             if (response.status_code >= 300) {
                               resubscribe(std::to_string(response.status_code));
                               return;
                             }
                             mcvideo_extra_key_refresh_at_[dialog] = key_refresh_time(response);
                           });
  } catch (const std::exception &error) {
    resubscribe(error.what());
  }
}

//------------------------------------------------------------------------------
// The call waiting for the GMK of [key_group] (mcvideo_group_call): placed when the key is installed; on a refused
// or ended subscription, or past its deadline (key_group empty, from mcvideo_tick), it fails.
void Client::mcvideo_key_wait_done(const std::string &key_group, bool installed) {
  if (!mcvideo_key_wait_) return;
  if (!key_group.empty() && mcvideo_key_wait_->key_group != key_group) return;
  if (key_group.empty() && monotonic_ms() < mcvideo_key_wait_->deadline_ms) return;
  auto waiting = std::move(*mcvideo_key_wait_);
  mcvideo_key_wait_.reset();
  if (!installed) {
    failure("MCVideo group key unavailable for " + waiting.key_group);
    return;
  }
  try {
    waiting.place();
  } catch (const std::exception &error) {
    failure(error.what());
  }
}

//------------------------------------------------------------------------------
// Helper: whether [dialog] is one of the MCVideo GKTP subscriptions.
bool Client::mcvideo_key_dialog(const std::string &dialog) const {
  if (dialog.empty()) return false;
  if (dialog == mcvideo_key_subscription_ || mcvideo_closing_key_subscriptions_.contains(dialog)) return true;
  return std::any_of(mcvideo_extra_key_subscriptions_.begin(), mcvideo_extra_key_subscriptions_.end(),
                     [&dialog](const auto &entry) { return entry.second == dialog; });
}

//------------------------------------------------------------------------------
// TS 24.281 clause 7.2.1A: the common SIP PUBLISH procedure: to the MCVideo PSI with the MCVideo ICSI in
// P-Preferred-Service.
void Client::mcvideo_request(const std::string &event_name, const std::vector<BodyPart> &parts,
                             std::vector<SipHeader> headers, std::function<void(const SipResponse &)> done) {
  const auto boundary = "mcvideo-" + random_id();
  headers.push_back({"P-Preferred-Service", mcvideo_service.icsi});
  headers.push_back({"Event", event_name});
  const auto [type, body] = message_body(parts, boundary);
  sip_.request("PUBLISH", mcvideo_service_uri(), type, body, headers, [done](const SipResponse &response) {
    if (response.status_code >= 200) done(response);
  });
}

//------------------------------------------------------------------------------
// Helper: keep the outcome of the last MCVideo PUBLISH in mcvideo_last_result_.
void Client::mcvideo_result(const std::string &action, const SipResponse &response) {
  mcvideo_last_result_ = {{"action", action},
                          {"status", response.status_code},
                          {"warning", std::string(get_header(response.headers, "Warning"))}};
}

//------------------------------------------------------------------------------
// TS 24.281 clause 7.2.2: service authorisation and MCVideo service settings by PUBLISH; token replaces the access
// token (a test aid for the 101 refusal of TS 24.281 clause 7.3.3 step 6). With mcptt.authorise_by_register, clause
// 7.2.1: the mcvideo-info (and the CSK upload) in a REGISTER of its own, which the SIP core passes to the MCVideo
// server in a third-party REGISTER (clause 7.3.2); a REGISTER while authorised renews the authorisation. The test
// aid stays a PUBLISH.
void Client::mcvideo_authorize(const std::string &token) {
  if (!mcvideo_enabled() || token_.empty() || logged_off_) return;
  const bool by_register = authorise_by_register() && token.empty();
  McpttInfo info;
  info.access_token = token.empty() ? token_ : token;
  info.client_id = client_id();
  // TS 24.281 clauses 7.2.1 steps 3 / c) and 7.2.2 steps 4 c) / 5 c): <gw-mcvideo-usage> "true" when this client
  // reaches the MCVideo system through an MCVideo gateway UE (mcvideo.via_gateway_ue, a deployment setting).
  if (cfg_.at("mcvideo").value("via_gateway_ue", false)) info.gateway_usage = true;
  std::vector<SipHeader> headers{{"Expires", "4294967295"}};
  const bool refresh = by_register ? mcvideo_authorized_ : !mcvideo_auth_etag_.empty() && token.empty();
  if (refresh && !by_register) headers.push_back({"SIP-If-Match", mcvideo_auth_etag_});
  std::vector<BodyPart> parts{{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)}};
  // TS 24.281 clause 7.2.2 6): the current answer mode and the selected user profile's index (clause 7.2.3 4)).
  if (!by_register) parts.push_back({"application/poc-settings+xml", mcvideo_poc_settings()});
  // TS 33.180 clause 5.4 (TS 24.281 clause 4.7): the CSK in a new authorisation only, a new one after an ended
  // authorisation; a renewal carries none, the server holding it.
  if (!refresh && token.empty() && mcvideo_keys_ && mcvideo_csk_upload_.empty() && mcvideo_csk_) {
    auto [video_csk, video_upload] = mcvideo_keys_->make_csk(mcvideo_service_uri());
    mcvideo_protection_.set_floor(video_csk);
    mcvideo_csk_upload_ = std::move(video_upload);
    mcvideo_csk_ = video_csk;
    status_["mcvideo_csk_id"] = video_csk.csb_id;
  }
  const bool uploading = !refresh && !mcvideo_csk_upload_.empty();
  if (uploading) parts.push_back({"application/mikey", mcvideo_csk_upload_});
  if (token.empty()) ++mcvideo_authorization_retry_.generation;
  auto answered = [this, probe = !token.empty(), refresh, uploading, by_register](const SipResponse &response) {
    mcvideo_result("authorize", response);
    if (probe) return; // the real authorisation stays as it was
    if (response.status_code != 200) {
      // TS 24.281 clause 7.2.2: not authorised, and so not affiliated.
      mcvideo_authorized_ = mcvideo_affiliated_ = false;
      failure("MCVideo service authorisation: " + std::to_string(response.status_code));
      // RFC 3903 section 5: after a 412 to a refresh, discard the entity-tag and publish anew; the affiliation
      // status subscription and the affiliation follow the new authorisation.
      // A refresh refused for a reason that can be transient (the SIP core answering while the server restarts, for
      // example) is handled alike, the initial publication following after a growing delay.
      const bool transient = client_rules::transient_authorization_refusal(response.status_code);
      if (refresh && (response.status_code == 412 || transient)) {
        mcvideo_auth_etag_.clear();
        mcvideo_affiliation_etag_.clear();
        mcvideo_subscription_.clear();
      }
      if (refresh && response.status_code == 412) {
        schedule([this] { mcvideo_authorize(); });
      } else if (!refresh || transient) {
        // A refused publication is published again when the refusal can be transient.
        retry_authorization(mcvideo_authorization_retry_, "mcvideo", response, [this] {
          if (!mcvideo_authorized_) mcvideo_authorize();
        });
      }
      return;
    }
    mcvideo_auth_etag_ = get_header(response.headers, "SIP-ETag");
    mcvideo_authorization_retry_.attempts = 0;
    if (uploading) mcvideo_csk_upload_.clear();
    // A refresh (the renewed access token) changes nothing else: no new log-on, subscriptions or affiliation.
    if (refresh && mcvideo_authorized_) {
      event("mcvideo_service_authorization_renewed");
      return;
    }
    mcvideo_authorized_ = true;
    event("mcvideo_service_authorized");
    // Authorised by REGISTER (clause 7.2.1), which carries no service settings: the client sets them with the PUBLISH
    // for the MCVideo service settings only (clause 7.2.3; TS 37.579-1 table 5.3.2.5.1-1 step 1a1).
    if (by_register) schedule([this] {
      if (mcvideo_authorized_) settings_publish(mcvideo_service, false);
    });
    // TS 24.281 clause 18.3.4.1: the initial log-on trigger, once a configuration is held.
    mcvideo_location_logon_pending_ = !mcvideo_location_.configured();
    mcvideo_location_.signal(location::Event::InitialLogOn, monotonic_ms());
    // TS 24.281 clause 8.2.1.3: learn the affiliation status first; the affiliation
    // PUBLISH follows the first NOTIFY.
    if (mcvideo_subscription_.empty()) schedule([this] { mcvideo_subscribe(); });
    if (mcvideo_key_subscription_.empty())
      schedule([this] { mcvideo_subscribe_keys(); });
    else if (mcvideo_desired_affiliation_)
      schedule([this] { mcvideo_affiliate(true); });
  };
  if (by_register) {
    const auto [type, body] = message_body(parts, "mcvideo-" + random_id());
    queue_register(type, body, answered);
    event("mcvideo_service_authorization_by_register");
  } else {
    mcvideo_request("poc-settings", parts, headers, answered);
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.3: the affiliation status determination procedure: SUBSCRIBE to this user's affiliation
// status at the MCVideo server. granted, when given, learns whether the subscription was granted (clause 9.2.4.2.2
// step 1 b) waits for it); false at once when no subscription can be made now.
void Client::mcvideo_subscribe(std::function<void(bool)> granted) {
  if (!mcvideo_authorized_ || !mcvideo_subscription_.empty()) {
    if (granted) granted(!mcvideo_subscription_.empty());
    return;
  }
  mcvideo_status_known_ = false;
  // Step 2: the mcvideo-info with <mcvideo-request-uri> set to this user's MCVideo ID; step 7: the groups of this user
  // at this client, restricted with a simple-filter body (clause 8.3.2.2).
  McpttInfo info;
  info.request_uri = mcvideo_user();
  info.client_id = client_id();
  const auto [type, body] = message_body({{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)},
                                          {"application/simple-filter+xml", mcvideo_client_filter()}},
                                         "mcvideo-" + random_id());
  mcvideo_subscription_ = sip_.subscribe(
      mcvideo_service_uri(), "presence", 4294967295u,
      {{"P-Preferred-Service", mcvideo_service.icsi}, {"Accept", "application/pidf+xml"}},
      [this, granted = std::move(granted)](const SipResponse &response) {
        if (response.status_code < 200) return;
        if (response.status_code >= 300) {
          mcvideo_subscription_.clear();
          failure("MCVideo affiliation subscription: " + std::to_string(response.status_code));
          if (granted) granted(false);
          return;
        }
        // TS 24.281 clause 8.2.1.3 step 4 (Expires 4294967295); refreshed before the granted end.
        subscription_granted(response, mcvideo_subscription_expires_, mcvideo_subscription_refresh_at_);
        if (granted) granted(true);
      },
      type, body);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.3: NOTIFY with the per-user affiliation information (TS 24.281 clause 8.3.1.2).
SipResponse Client::mcvideo_affiliation_notify(const SipMessage &message) {
  SipResponse response;
  response.status_code = 200;
  if (asserted_identity(message) != mcvideo_service_uri()) {
    response.status_code = 403;
    return response;
  }
  if (get_header(message.headers, "Event") != "presence") {
    response.status_code = 489;
    return response;
  }
  const bool terminated = get_header(message.headers, "Subscription-State").starts_with("terminated");
  Affiliation affiliation;
  try {
    affiliation = parse_affiliation(message.parts.empty() ? message.body : message.parts.front().body, client_id());
  } catch (const std::exception &error) {
    event("mcvideo_affiliation_notify_refused", {{"reason", error.what()}});
    response.status_code = 400;
    return response;
  }
  // An empty status has no <affiliation> element to show its namespace.
  if (!affiliation.mcvideo && !affiliation.groups.empty()) {
    event("mcvideo_affiliation_notify_refused", {{"reason", "no MCVideo namespace"}});
    response.status_code = 400;
    return response;
  }
  if (affiliation.user_id != mcvideo_user() || affiliation.client_id != client_id()) {
    event("mcvideo_affiliation_notify_refused", {{"reason", "identity mismatch"}});
    response.status_code = 403;
    return response;
  }
  // TS 24.281 clause 8.3.1 (TS 24.379 clause 9.2.2.2.11): the listed groups not being given up.
  std::set<std::string> groups;
  for (std::size_t index = 0; index < affiliation.groups.size(); ++index)
    if (client_rules::counts_as_affiliated(index < affiliation.statuses.size() ? affiliation.statuses[index] : ""))
      groups.insert(affiliation.groups[index]);
  mcvideo_groups_ = groups;
  mcvideo_affiliated_ = groups.contains(mcvideo_group());
  if (!affiliation.publication_id.empty()) mcvideo_received_pid_ = affiliation.publication_id;

  // TS 24.281 clause 9.2.4.2.2 step 1 c): the NOTIFY for the affiliation a group selection change asked for.
  if (const auto &pending = mcvideo_procedures_.selection_pending;
      pending.is_object() && !affiliation.publication_id.empty())
    selection_affiliation_notified(mcvideo_service, affiliation.publication_id,
                                   groups.contains(pending.value("group", std::string{})));
  event("mcvideo_affiliation_status", {{"groups", groups}, {"terminated", terminated}});
  schedule([this] { mcvideo_update_key_subscriptions(); });
  if (terminated) {
    mcvideo_subscription_.clear();
    mcvideo_status_known_ = false;
    return response;
  }
  if (!mcvideo_status_known_) {
    mcvideo_status_known_ = true;
    if (mcvideo_desired_affiliation_ && !mcvideo_affiliated_) schedule([this] { mcvideo_affiliate(true); });
  }
  return response;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.2: affiliation status change by PUBLISH with the client's whole set of
// groups: the configured group and those added with a group argument, which
// joins the set once the server accepts it. De-affiliation (Expires 0) leaves all.
void Client::mcvideo_affiliate(bool affiliate, const std::string &group) {
  if (!mcvideo_authorized_) throw std::runtime_error("MCVideo affiliation requires MCVideo service authorisation");
  if (group.empty()) mcvideo_desired_affiliation_ = affiliate;
  if (!affiliate) {
    mcvideo_extra_groups_.clear();
    mcvideo_left_selected_ = false;
  }
  mcvideo_publish_affiliation(affiliate, group.empty() ? std::vector<std::string>{} : std::vector{group}, group);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.2: the PUBLISH itself: the configured group (unless the user left it, or is no longer
// interested in it), the extra groups and `added`, which join the extra groups once the server accepts them (the
// configured group among them: the user is interested in it again). Not affiliate: Expires 0, no group. `group` is
// the one group a caller waits for (a refused one leaves the affiliation as it was).
void Client::mcvideo_publish_affiliation(bool affiliate, const std::vector<std::string> &added,
                                         const std::string &group) {
  McpttInfo info;
  info.request_uri = mcvideo_user();
  info.client_id = client_id();
  auto affiliation = Affiliation{mcvideo_user(), client_id(), random_id(), {}, {}};
  const auto listed = [&affiliation](const std::string &each) {
    return std::find(affiliation.groups.begin(), affiliation.groups.end(), each) != affiliation.groups.end();
  };
  // Step 5 c): all the groups the user indicates interest in: the configured group only while wanted (after a
  // de-affiliation from every group, affiliating another group does not bring it back).
  const bool selected_wanted =
      std::find(added.begin(), added.end(), mcvideo_group()) != added.end() || mcvideo_desired_affiliation_;
  if (!mcvideo_left_selected_ && selected_wanted) affiliation.groups.push_back(mcvideo_group());
  for (const auto &extra : mcvideo_extra_groups_)
    if (extra != mcvideo_group() && !listed(extra)) affiliation.groups.push_back(extra);
  for (const auto &each : added)
    if (!listed(each)) affiliation.groups.push_back(each);
  // TS 24.281 clause 8.2.1.2 4) and NOTE 2: no group left is Expires zero; the PIDF then names no group (an empty
  // <status>), not the groups being left.
  if (!affiliate) affiliation.groups.clear();
  affiliation.mcvideo = true;
  mcvideo_sent_pid_ = affiliation.publication_id;
  std::vector<SipHeader> headers{{"Expires", affiliate ? "4294967295" : "0"}};
  const bool refresh = !mcvideo_affiliation_etag_.empty();
  if (refresh) headers.push_back({"SIP-If-Match", mcvideo_affiliation_etag_});
  mcvideo_request("presence",
                  {{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)},
                   {"application/pidf+xml", affiliation_xml(affiliation, false)}},
                  headers, [this, affiliate, added, group, refresh](const SipResponse &response) {
                    mcvideo_result(affiliate ? "affiliate" : "deaffiliate", response);
                    if (response.status_code != 200) {
                      // A refused extra group leaves the affiliation as it was.
                      if (added.empty()) failure("MCVideo affiliation: " + std::to_string(response.status_code));
                      // RFC 3903 section 5: after a 412 to a refresh, discard the entity-tag and publish anew.
                      if (refresh && response.status_code == 412) {
                        mcvideo_affiliation_etag_.clear();
                        schedule([this, affiliate, added, group] {
                          if (mcvideo_authorized_) mcvideo_publish_affiliation(affiliate, added, group);
                        });
                      }
                      if (mcvideo_procedures_.selection_pending.is_object() &&
                          mcvideo_procedures_.selection_pending.value("group", std::string{}) == group)
                        selection_affiliation_notified(mcvideo_service, {}, false);
                      return;
                    }
                    for (const auto &each : added) {
                      if (each == mcvideo_group()) {
                        mcvideo_desired_affiliation_ = true;
                        mcvideo_left_selected_ = false;
                      } else {
                        mcvideo_extra_groups_.insert(each);
                      }
                    }
                    mcvideo_affiliation_etag_ =
                        affiliate ? std::string(get_header(response.headers, "SIP-ETag")) : std::string{};
                    // The affiliation status itself comes from the NOTIFY (TS 24.281 clause 8.2.1.3).
                    event(affiliate ? "mcvideo_affiliation_requested" : "mcvideo_deaffiliation_requested");
                  });
}

//------------------------------------------------------------------------------
// Helper: the MCVideo test commands, each dispatched to the procedure it starts:
//   mcvideo-affiliate [group]   mcvideo-deaffiliate [group]   mcvideo-authorize [token]
//   mcvideo-settings-publish [remove]   mcvideo-settings-subscribe [fetch]   mcvideo-settings-resubscribe
//   mcvideo-settings-unsubscribe   mcvideo-affiliation-accept [<group>...]   mcvideo-affiliation-decline
//   mcvideo-call [implicit] [emergency [alert]|imminent|broadcast] [group=<group>]   mcvideo-chat <group> [implicit]
//   [emergency|imminent]   mcvideo-private <MCVideo ID> [auto|manual|force-auto] [no-control] [emergency] [alert]
//   [implicit]
//   mcvideo-answer   mcvideo-reject   mcvideo-transmit   mcvideo-end (also mcvideo-release)
//   mcvideo-emergency on|off [alert|alert=<MCVideo ID>]   mcvideo-imminent on|off   mcvideo-alert on
//   mcvideo-alert off [user=<MCVideo ID>] [group=<group>] [emergency]   mcvideo-group <group> [affiliate]
//   mcvideo-imminent-cancel [group]   mcvideo-queue-position
//   mcvideo-gdd-subscribe <group> [fetch] [status|broadcast|regroup|call|affiliated]...
//   mcvideo-gdd-resubscribe <group>   mcvideo-gdd-unsubscribe <group>
//   mcvideo-receive   mcvideo-stop-receiving   mcvideo-hangup
//   mcvideo-pre-establish   mcvideo-pre-release (mcvideo/pre_established.cpp; mcvideo.pre_established)
//   mcvideo-push <MCVideo ID> [auto|manual|force-auto]   mcvideo-pull <MCVideo ID> [auto|manual|force-auto]
//   mcvideo-remote-transmit <MCVideo ID>   mcvideo-remote-cancel <MCVideo ID>
//   mcvideo-push-server   mcvideo-pull-server <video URL>
//   mcvideo-ambient <MCVideo ID> remote|local
//   mcvideo-adhoc [emergency|imminent] <MCVideo ID>...   mcvideo-adhoc [emergency|imminent] criteria <criteria>
//   mcvideo-adhoc-modify add|remove <MCVideo ID>... | criteria <criteria>   mcvideo-adhoc-release (mcvideo-hangup leaves)
//   mcvideo-regroup create <TGI> <preconfigured group> groups|users <URI>,...
//   mcvideo-regroup remove <TGI>
//   mcvideo-fa activate|takeover|deactivate <alias>...   mcvideo-fa use <alias>|none
//   mcvideo-private-fa <alias> [auto|manual|force-auto]
//   mcvideo-fa-subscribe [alias]   mcvideo-fa-fetch [alias]   mcvideo-fa-unsubscribe [alias]
//   mcvideo-fa-bind <alias> <group>[,<group>...]   mcvideo-fa-unbind <alias> <group>[,<group>...]
//   mcvideo-select-remote <MCVideo ID> <group>
//   mcvideo-adhoc-alert <criteria>   mcvideo-adhoc-alert cancel   mcvideo-adhoc-alert modify <criteria>
//   mcvideo-location request [refresh] [filter <area> in|out] [fa <alias>] [no-list] [<MCVideo ID>...]
//   mcvideo-location configure <MCVideo ID>[,<MCVideo ID>...] <configuration JSON>
void Client::mcvideo_command(const std::string &cmd) {
  if (!mcvideo_enabled()) throw std::runtime_error("MCVideo is not configured");
  std::istringstream words(cmd);
  std::string verb, argument;
  words >> verb >> argument;
  if (verb == "mcvideo-affiliate") return mcvideo_affiliate(true, argument);
  // TS 24.281 clause 8.2.1.2: no longer interested in any group, or (with a group) in that group only.
  if (verb == "mcvideo-deaffiliate") {
    // TS 24.281 clause 8.2.1.2: a group a fulfilled rule affiliated and <manual-deaffiliation-not-allowed-if-
    // affiliation-rules-are-met> locks: the request suppressed (mcvideo/location_rules.cpp).
    if (argument.empty()) {
      std::vector<std::string> all(mcvideo_extra_groups_.begin(), mcvideo_extra_groups_.end());
      all.insert(all.end(), mcvideo_groups_.begin(), mcvideo_groups_.end());
      if (!mcvideo_group().empty()) all.push_back(mcvideo_group());
      mcvideo_check_manual_deaffiliation(all);
      mcvideo_affiliate(false);
      mcvideo_area_left_groups_.clear(); // no longer interested in any group: none to affiliate again
      mcvideo_rule_affiliated_groups_.clear();
      return;
    }
    mcvideo_check_manual_deaffiliation({argument});
    if (!mcvideo_change_affiliation({}, {argument})) throw std::runtime_error("not affiliated to " + argument);
    mcvideo_rule_affiliated_groups_.erase(argument);
    return;
  }
  if (verb == "mcvideo-authorize") return mcvideo_authorize(argument);
  // mcvideo-call [implicit] [emergency|imminent|broadcast] [group=<group>]: TS 24.281 clause 9.2.1.2.1.1 with the
  // implicit transmission request of clause 6.4, an emergency or imminent peril call (clauses 6.2.8.1.1, 6.2.8.1.9), a
  // broadcast group call, or a call to another group (e.g. a regroup's temporary group identity), in any order. With
  // alert, an emergency group call that also sends the user's emergency alert (clause 6.2.8.1.1 step 2).
  if (verb == "mcvideo-call") {
    bool implicit = false, alert = false;
    std::string priority, group;
    for (auto word = argument; !word.empty(); word.clear(), words >> word) {
      if (word == "implicit")
        implicit = true;
      else if (word == "emergency" || word == "imminent" || word == "broadcast")
        priority = word;
      else if (word == "alert")
        alert = true;
      else if (word.starts_with("group="))
        group = word.substr(6);
      else
        throw std::runtime_error("mcvideo-call [implicit] [emergency [alert]|imminent|broadcast] [group=<group>]");
    }
    if (alert && priority != "emergency") throw std::runtime_error("mcvideo-call alert goes with emergency");
    return mcvideo_group_call(implicit, {}, priority, group, alert);
  }
  if (verb == "mcvideo-emergency" || verb == "mcvideo-imminent") {
    if (argument != "on" && argument != "off")
      throw std::runtime_error(verb + " on|off [alert|alert=<MCVideo ID>]");
    // mcvideo-emergency off alert=<MCVideo ID>: also cancel that user's emergency alert (TS 24.281 clauses
    // 6.2.8.1.14 step 3 and 6.2.8.3.8 step 3). In a private call, mcvideo-emergency on alert: the upgrade with the
    // user's emergency alert (clause 10.2.2.2.5 -> 6.2.8.3.2 step 3); mcvideo-emergency off alert: the user's alert
    // cancelled with the emergency (clause 10.2.2.2.4 step 2 -> 6.2.8.3.6, third case).
    std::string alert_of;
    bool own_alert = false;
    for (std::string word; words >> word;)
      if (word.starts_with("alert="))
        alert_of = word.substr(6);
      else if (word == "alert" && verb == "mcvideo-emergency")
        own_alert = true;
      else
        throw std::runtime_error(verb + " on|off [alert|alert=<MCVideo ID>]");
    return mcvideo_change_priority(verb == "mcvideo-emergency", argument == "on", alert_of, own_alert);
  }
  // TS 24.581 clause 6.2.4.9.3: mcvideo-queue-position.
  if (verb == "mcvideo-queue-position") return mcvideo_queue_position_request();
  // TS 24.281 clause 9.2.5.2.1: mcvideo-imminent-cancel [group].
  if (verb == "mcvideo-imminent-cancel") return mcvideo_imminent_cancel(argument);
  // mcvideo-alert on: TS 24.281 clause 11.2.1.1 on the selected group. mcvideo-alert off [user=<MCVideo ID>]
  // [group=<group>] [emergency]: clause 11.2.1.2, this user's alert, or with user= another user's (4) c)
  // <originated-by>), on the selected group or group=, with emergency also the group's in-progress emergency state
  // (5)).
  if (verb == "mcvideo-alert") {
    constexpr auto usage = "mcvideo-alert on | mcvideo-alert off [user=<MCVideo ID>] [group=<group>] [emergency]";
    if (argument != "on" && argument != "off") throw std::runtime_error(usage);
    std::string user, group;
    bool emergency = false;
    for (std::string word; words >> word;) {
      if (argument == "off" && word.starts_with("user=") && word.size() > 5)
        user = word.substr(5);
      else if (argument == "off" && word.starts_with("group=") && word.size() > 6)
        group = word.substr(6);
      else if (argument == "off" && word == "emergency")
        emergency = true;
      else
        throw std::runtime_error(usage);
    }
    return mcvideo_alert(argument == "on", user, group, emergency);
  }
  // mcvideo-group <group> [affiliate]: the user selects the group (mcvideo/group_selection.cpp).
  if (verb == "mcvideo-group") {
    std::string option;
    words >> option;
    if (argument.empty() || (!option.empty() && option != "affiliate") || words >> option)
      throw std::runtime_error("mcvideo-group <group> [affiliate]");
    return mcvideo_select_group(argument, option == "affiliate");
  }
  if (verb == "mcvideo-private") return mcvideo_private_command(argument, words);

  // TS 24.281 clause 20.2.1.2: functional alias status change, and the alias presented in calls.
  if (verb == "mcvideo-fa") {
    std::vector<std::string> aliases;
    for (std::string alias; words >> alias;) aliases.push_back(alias);
    return mcvideo_functional_alias(argument, aliases);
  }
  // TS 24.281 clause 20.2.1.3: status determination for this user's aliases, or for the users of an alias.
  if (verb == "mcvideo-fa-subscribe" || verb == "mcvideo-fa-fetch")
    return mcvideo_alias_subscribe(argument, verb == "mcvideo-fa-fetch");
  if (verb == "mcvideo-fa-unsubscribe") return mcvideo_alias_unsubscribe(argument);

  // TS 24.281 clauses 18.3.2.2 and 18.3.3.2: an authorised user's location request or configuration change.
  if (verb == "mcvideo-location") return mcvideo_location_command(cmd);
  // TS 24.281 clauses 12.1A.1.1 and 12.1A.1.2: an ad hoc group emergency alert, or its cancellation.
  if (verb == "mcvideo-adhoc-alert") return mcvideo_adhoc_alert_command(argument, words);
  // TS 24.281 clause 9.2.4.2.1: ask the MCVideo server to change another user's selected group.
  if (verb == "mcvideo-select-remote") {
    std::string group;
    words >> group;
    if (argument.empty() || group.empty()) throw std::runtime_error("mcvideo-select-remote <MCVideo ID> <group>");
    return select_remote(mcvideo_service, argument, group);
  }
  // TS 24.281 clauses 20.4.2.1.2 and 20.4.2.1.3: bind an alias to groups, or unbind it.
  if (verb == "mcvideo-fa-bind" || verb == "mcvideo-fa-unbind")
    return mcvideo_alias_binding_command(verb, argument, words);
  // TS 24.281 clause 10.2.2.2.1 step 11 c) ii) A): a private call to a functional alias.
  if (verb == "mcvideo-private-fa") {
    std::string mode;
    words >> mode;
    return mcvideo_private_call(argument, mode, false, false, "private", true);
  }
  // TS 24.281 clauses 13.2.2.1 and 12.2.2.1: a one-to-one video push or pull.
  if (verb == "mcvideo-push" || verb == "mcvideo-pull") {
    std::string mode;
    words >> mode;
    return mcvideo_private_call(argument, mode, false, false,
                                verb == "mcvideo-push" ? "one-to-one video push" : "one-to-one video pull");
  }
  // TS 24.281 clauses 21.2.1.1, 21.3.1.1 and 21.2.1.2: create a group or user regroup using a
  // preconfigured group, or remove one.
  if (verb == "mcvideo-regroup") return mcvideo_regroup_request_command(argument, words);

  // TS 24.281 clause 22.2.2.1.1: an ad hoc group call to MCVideo users or by criteria.
  if (verb == "mcvideo-adhoc") return mcvideo_adhoc_command(argument, words);
  if (verb == "mcvideo-adhoc-modify") {
    std::string rest;
    std::getline(words, rest);
    return mcvideo_adhoc_modify(argument + rest);
  }
  // TS 24.281 clause 15.2.1.1: an ambient viewing call, viewing the target (remote) or
  // being viewed by it (local).
  if (verb == "mcvideo-ambient") {
    std::string kind;
    words >> kind;
    if (kind != "remote" && kind != "local") throw std::runtime_error("mcvideo-ambient <MCVideo ID> remote|local");
    return mcvideo_ambient_call(argument, kind + "-init");
  }
  // TS 24.281 clauses 13.2.2.4 and 12.2.2.4: push a video to, or pull one from, the server.
  if (verb == "mcvideo-push-server") return mcvideo_server_call("one-to-server video push");
  if (verb == "mcvideo-pull-server") {
    if (argument.empty()) throw std::runtime_error("mcvideo-pull-server needs the URL of the video");
    return mcvideo_server_call("one-from-server video pull", argument);
  }
  if (verb == "mcvideo-answer" || verb == "mcvideo-reject") return mcvideo_answer_command(verb);
  // mcvideo-chat <chat group> [implicit] [emergency|imminent]: TS 24.281 clause 9.2.2.2.1.1, with the implicit
  // transmission request (clause 6.4) and the priority of an emergency or imminent peril chat call (clause 6.2.8).
  if (verb == "mcvideo-chat") {
    if (argument.empty()) throw std::runtime_error("mcvideo-chat needs a chat group");
    bool implicit = false;
    std::string priority;
    for (std::string word; words >> word;) {
      if (word == "implicit")
        implicit = true;
      else if (word == "emergency" || word == "imminent")
        priority = word;
      else
        throw std::runtime_error("mcvideo-chat <chat group> [implicit] [emergency|imminent]");
    }
    return mcvideo_group_call(implicit, argument, priority);
  }
  if (verb == "mcvideo-transmit") return mcvideo_request_transmission();
  if (verb == "mcvideo-remote-transmit" || verb == "mcvideo-remote-cancel")
    return mcvideo_remote_transmission(argument, verb == "mcvideo-remote-transmit");
  if (verb == "mcvideo-end" || verb == "mcvideo-release") return mcvideo_end_transmission();
  if (verb == "mcvideo-receive" || verb == "mcvideo-stop-receiving") return mcvideo_reception_command(verb);
  if (verb == "mcvideo-hangup") return mcvideo_hangup_command();
  if (verb == "mcvideo-pre-establish") return mcvideo_pre_establish();
  if (verb == "mcvideo-pre-release") return mcvideo_pre_release();
  if (verb == "mcvideo-adhoc-release") return mcvideo_adhoc_release_command();
  // TS 24.281 clause 9.2.3.2: the user subscribes to, or unsubscribes from, the call's conference event package.
  if (verb == "mcvideo-conference-subscribe") {
    if (!mcvideo_call_ || mcvideo_call_->state != "active") throw std::runtime_error("no active MCVideo call");
    return mcvideo_subscribe_conference();
  }
  if (verb == "mcvideo-conference-unsubscribe") return mcvideo_unsubscribe_conference();
  if (verb == "mcvideo-rejoin") return mcvideo_rejoin_call();
  // TS 24.281 clause 6.2.3: the user's answer mode for incoming private calls (mcvideo.answer_mode), changed at run time.
  if (verb == "mcvideo-answer-mode") {
    if (argument != "auto" && argument != "manual") throw std::runtime_error("mcvideo-answer-mode auto|manual");
    cfg_["mcvideo"]["answer_mode"] = argument;
    status_["mcvideo_answer_mode"] = argument;
    event("mcvideo_answer_mode", {{"mode", argument}});
    return;
  }
  // TS 24.281 clauses 7.2.3, 7.2.4 and 8.2.1.2 to 8.2.1.6 (core/settings_affiliation.cpp): mcvideo-settings-*,
  // mcvideo-affiliation-*, mcvideo-affiliate-remote and mcvideo-gdd-*.
  {
    std::istringstream rest(cmd.substr(verb.size()));
    if (procedures_command(mcvideo_service, verb.substr(8), rest)) return;
  }
  throw std::runtime_error("unknown MCVideo command");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 10.2.2.2.1: mcvideo-private <MCVideo ID> [auto|manual|force-auto] [no-control] [emergency]
// [implicit] (the implicit transmission request of clause 6.4).
void Client::mcvideo_private_command(const std::string &argument, std::istringstream &words) {
  std::string mode, extra;
  bool no_control = false, emergency = false, implicit = false, alert = false;
  words >> mode;
  while (words >> extra) {
    if (extra == "no-control")
      no_control = true;
    else if (extra == "emergency")
      emergency = true;
    else if (extra == "alert") // TS 24.281 clause 6.2.8.3.2 step 3: with the user's emergency alert
      alert = true;
    else if (extra == "implicit")
      implicit = true;
    else
      throw std::runtime_error("unknown mcvideo-private option " + extra);
  }
  return mcvideo_private_call(argument, mode, no_control, emergency, "private", false, {}, implicit, alert);
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 12.1A.1.1 and 12.1A.1.2: an ad hoc group emergency alert, or its cancellation.
void Client::mcvideo_adhoc_alert_command(const std::string &argument, std::istringstream &words) {
  std::string criteria = argument;
  if (argument != "cancel")
    for (std::string more; words >> more;) criteria += " " + more;
  return mcvideo_adhoc_alert(criteria);
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 20.4.2.1.2 and 20.4.2.1.3: bind an alias to groups, or unbind it.
void Client::mcvideo_alias_binding_command(const std::string &verb, const std::string &argument,
                                           std::istringstream &words) {
  std::string list;
  words >> list;
  std::vector<std::string> groups;
  for (std::size_t start = 0; start < list.size();) {
    const auto end = std::min(list.find(',', start), list.size());
    if (end > start) groups.push_back(list.substr(start, end - start));
    start = end + 1;
  }
  return mcvideo_alias_binding(verb == "mcvideo-fa-bind", argument, groups);
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 21.2.1.1, 21.3.1.1 and 21.2.1.2: create a group or user regroup using a
// preconfigured group, or remove one.
void Client::mcvideo_regroup_request_command(const std::string &argument, std::istringstream &words) {
  std::string tgi, preconfigured, kind, list;
  words >> tgi;
  if (argument == "remove") return mcvideo_regroup_command("remove", tgi, {}, {}, {});
  words >> preconfigured >> kind >> list;
  if (argument != "create" || tgi.empty() || preconfigured.empty() || (kind != "groups" && kind != "users") ||
      list.empty())
    throw std::runtime_error(
        "mcvideo-regroup create <TGI> <preconfigured group> groups|users <URI>,... or remove <TGI>");
  std::vector<std::string> entries;
  for (std::size_t start = 0; start <= list.size();) {
    const auto end = std::min(list.find(',', start), list.size());
    if (end > start) entries.push_back(list.substr(start, end - start));
    start = end + 1;
  }
  return kind == "groups" ? mcvideo_regroup_command("create", tgi, preconfigured, entries, {})
                          : mcvideo_regroup_command("create", tgi, preconfigured, {}, entries);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.1.1: an ad hoc group call to MCVideo users or by criteria.
void Client::mcvideo_adhoc_command(const std::string &argument, std::istringstream &words) {
  std::vector<std::string> targets;
  std::string criteria, priority, first = argument;
  // mcvideo-adhoc [emergency|imminent] <MCVideo ID>... | criteria <criteria> (TS 24.281 clauses 6.2.8.1.19, 6.2.8.1.23)
  if (first == "emergency" || first == "imminent") {
    priority = first;
    first.clear();
    words >> first;
  }
  if (first == "criteria")
    std::getline(words >> std::ws, criteria);
  else {
    if (!first.empty()) targets.push_back(first);
    for (std::string more; words >> more;) targets.push_back(more);
  }
  return mcvideo_adhoc_call(targets, criteria, priority);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.6.1.1: an authorised user modifies the participant list or the participant criteria of the
// ongoing ad hoc group call (on-demand session) by re-INVITE: the mcvideo-info body as the session was established
// (step 1); a resource-lists body with the users to invite ("method" INVITE) or to remove ("method" BYE) (step 2), or,
// for a call set up by criteria, the new <call-participants-criteria> (step 2a); the established media (step 3).
// Both at once are refused (NOTE). The outcome goes to the status (mcvideo_adhoc_modify_result).
void Client::mcvideo_adhoc_modify(const std::string &arguments) {
  if (!mcvideo_call_ || mcvideo_call_->type != "adhoc" || mcvideo_call_->state != "active")
    throw std::runtime_error("no active MCVideo ad hoc group call");
  auto &call = *mcvideo_call_;
  if (call.modify_pending) throw std::runtime_error("an ad hoc call modification is pending");
  require_mcvideo_profile("allow-to-modify-adhoc-group-call-participants-info", "ad hoc call participants modification");
  std::vector<std::string> entries;
  std::string criteria, method;
  std::istringstream words(arguments);
  for (std::string word; words >> word;) {
    if (entries.empty() && method.empty() && word == "criteria") {
      std::getline(words >> std::ws, criteria);
      break;
    }
    if (word == "add")
      method = "INVITE";
    else if (word == "remove")
      method = "BYE";
    else if (method.empty())
      throw std::runtime_error("mcvideo-adhoc-modify add|remove <MCVideo ID>... | criteria <criteria>");
    else
      entries.push_back(word + ";method=" + method);
  }
  if (entries.empty() == criteria.empty()) throw std::runtime_error("modify either the participant list or the criteria");
  // Step 2a applies to a session established by criteria only.
  if (!criteria.empty() && call.adhoc_criteria.empty())
    throw std::runtime_error("the ad hoc call was not set up by participant criteria");
  McpttInfo info;
  info.session_type = "adhoc";
  info.client_id = client_id();
  info.functional_alias = mcvideo_presented_alias();
  info.participant_criteria = criteria.empty() ? call.adhoc_criteria : criteria;
  if (call.priority == "emergency") info.adhoc_emergency = true;
  if (call.priority == "imminent") info.imminent_peril = true;
  std::vector<BodyPart> parts{{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)}};
  if (!entries.empty()) parts.push_back({resource_lists_mime, resource_list_xml(entries)});
  call.modify_pending = true;
  try {
    sip_.reinvite(
        call.dialog, call.local, parts,
        [this, generation = call.generation, criteria](const SipResponse &response) {
          if (response.status_code < 200) return;
          status_["mcvideo_adhoc_modify_result"] = {{"status", response.status_code},
                                                    {"warning", std::string(get_header(response.headers, "Warning"))}};
          if (!mcvideo_call_ || mcvideo_call_->generation != generation) return;
          mcvideo_call_->modify_pending = false;
          if (response.status_code < 300 && !criteria.empty()) mcvideo_call_->adhoc_criteria = criteria;
          event("mcvideo_adhoc_modified", {{"status", response.status_code}});
        },
        mcvideo_call_headers());
  } catch (...) {
    call.modify_pending = false;
    throw;
  }
  event("mcvideo_adhoc_modify_requested", {{"entries", entries}, {"criteria", criteria}});
}

//------------------------------------------------------------------------------
// TS 24.281 clause 10.2.2.2.2: mcvideo-answer or mcvideo-reject, the invited user's answer to a ringing call.
void Client::mcvideo_answer_command(const std::string &verb) {
  if (!mcvideo_call_ || !mcvideo_call_->pending_answer) throw std::runtime_error("no ringing MCVideo call");
  auto response = *std::exchange(mcvideo_call_->pending_answer, std::nullopt);
  const auto dialog = mcvideo_call_->dialog;
  if (verb == "mcvideo-reject") {
    // TS 24.281 clause 10.2.2.2.2 steps 1 and 2: the invited user declines: a reject code with the warning text of
    // clause 4.4.2 ("110 user declined the call invitation"), or, for a user the MCVideo user profile authorises
    // to restrict the reason for failure (<allow-failure-restriction>, TS 24.484), 480 without a warning text.
    // A group call declined in manual commencement always carries the warning text (TS 24.281 clause 6.2.3.2.2
    // step 2).
    const bool group = mcvideo_call_->type != "private";
    response = SipResponse{};
    response.status_code = 480;
    if (group || !mcvideo_profile_allows("allow-failure-restriction"))
      response.headers = {{"Warning", "399 mcx \"" + warning_text(mcvideo_service, Warning::declined) + "\""}};
    mcvideo_end_call("declined");
  } else {
    mcvideo_call_->state = "joining";
  }
  return sip_.answer(dialog, response);
}

//------------------------------------------------------------------------------
// TS 24.581 clause 6.2.5: mcvideo-receive or mcvideo-stop-receiving: transmission control requests about reception.
void Client::mcvideo_reception_command(const std::string &verb) {
  if (!mcvideo_call_) throw std::runtime_error("no MCVideo call");
  if (verb == "mcvideo-receive")
    return mcvideo_send_control(transmission::Type::ReceiveMediaRequest, mcvideo_reception_fields());
  // TS 24.581 clause 6.2.5.5.3 step 1b: the User ID, Audio SSRC and Video SSRC of the transmitting user.
  const auto &call = *mcvideo_call_;
  std::vector<FloorField> fields;
  if (!call.transmitter.empty()) fields.push_back(transmission::transmitting_user_field(call.transmitter));
  fields.push_back(audio_ssrc_field(call.transmitter_audio_ssrc));
  fields.push_back(transmission::video_ssrc_field(call.transmitter_video_ssrc));
  return mcvideo_send_control(transmission::Type::ReceptionEndRequest, std::move(fields));
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.3 step 1 for an ambient viewing call: mcvideo-hangup releases the MCVideo call.
void Client::mcvideo_hangup_command() {
  if (!mcvideo_call_) throw std::runtime_error("no MCVideo call");
  // TS 24.281 clause 15.2.1.3 step 1: an ambient viewing call is released only with the release capability.
  if (!mcvideo_call_->may_release) throw std::runtime_error("ambient viewing call release not allowed");
  // TS 24.281 clauses 6.2.8.1.17 and 6.2.8.1.18: a priority group or private call released while in progress or being
  // established.
  mcvideo_priority_released();
  // TS 24.281 clauses 6.2.5.2 and 15.2.2.3 (a call over the pre-established session), 22.2.4.2.1 (leave an ad hoc
  // group session within it): the REFER "BYE".
  if (mcvideo_call_->over_pre) return mcvideo_pre_release_call("hangup", false);
  const auto dialog = mcvideo_call_->dialog;
  mcvideo_end_call("hangup");
  return sip_.bye(dialog);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.3.1.1: the user releases the ad hoc group call, for every participant (the controlling function
// releases the session on this Reason from an authorised user, clause 6.3.3.2.4 3A)): the BYE of clause 6.2.5.1 with a
// Reason header (RFC 3326) SIP;cause=200;text="User requested release". mcvideo-hangup leaves it (clause 22.2.4.1.1,
// 6.2.4.1: a BYE without this Reason).
void Client::mcvideo_adhoc_release_command() {
  if (!mcvideo_call_ || mcvideo_call_->type != "adhoc") throw std::runtime_error("no MCVideo ad hoc group call");
  // TS 24.281 clause 22.2.3.2.1: within the pre-established session, the REFER "BYE" of clause 6.2.5.2 with the Reason.
  if (mcvideo_call_->over_pre) return mcvideo_pre_release_call("release", true);
  const auto dialog = mcvideo_call_->dialog;
  mcvideo_end_call("release");
  return sip_.bye(dialog, {}, {{"Reason", "SIP;cause=200;text=\"User requested release\""}});
}

//------------------------------------------------------------------------------
// Helper: publish the MCVideo state in the status document.
void Client::mcvideo_status() {
  mcvideo_call_status();
  mcvideo_pre_status();
  status_["mcvideo_alerting"] = mcvideo_alerting_;
  status_["mcvideo_alerts"] = mcvideo_alerts_;
  status_["mcvideo_priority_result"] = mcvideo_alert_result_;
  status_["mcvideo_authorized"] = mcvideo_authorized_;
  status_["mcvideo_affiliated"] = mcvideo_affiliated_;
  status_["mcvideo_affiliations"] = mcvideo_groups_;
  status_["mcvideo_affiliation_subscribed"] = !mcvideo_subscription_.empty();
  status_["mcvideo_affiliation_p_id"] = {{"sent", mcvideo_sent_pid_}, {"received", mcvideo_received_pid_}};
  status_["mcvideo_last_result"] = mcvideo_last_result_;
  procedures_status(mcvideo_service);
  status_["mcvideo_functional_aliases"] = mcvideo_aliases_;
  status_["mcvideo_takeover_possible_aliases"] = mcvideo_takeover_possible_;
  status_["mcvideo_functional_alias_in_use"] = mcvideo_alias_in_use_;
  status_["mcvideo_functional_alias_result"] = mcvideo_fa_result_;
  status_["mcvideo_functional_alias_redirect"] = mcvideo_redirect_;
  status_["mcvideo_functional_alias_status_known"] = mcvideo_alias_status_known_;
  status_["mcvideo_functional_alias_binding_result"] = mcvideo_binding_result_;
  status_["mcvideo_selected_group"] = mcvideo_group();
  status_["mcvideo_location"] = mcvideo_location_status();
  status_["mcvideo_adhoc_alert_state"] = mcvideo_ah_mea_;
  status_["mcvideo_adhoc_alert_group"] = mcvideo_adhoc_alert_group_;
  status_["mcvideo_received_adhoc_alerts"] = mcvideo_adhoc_alerts_;
  status_["mcvideo_adhoc_alert_result"] = mcvideo_adhoc_alert_result_;
  status_["mcvideo_group_selection_result"] = mcvideo_procedures_.selection_result;
  status_["mcvideo_group_selection"] = mcvideo_procedures_.selection;
  status_["mcvideo_alias_users"] = mcvideo_alias_users_;
  status_["mcvideo_functional_alias_notified"] = mcvideo_fa_notified_;
  {
    Json followed = Json::array();
    for (const auto &[dialog, alias] : mcvideo_alias_dialogs_) followed.push_back(alias);
    status_["mcvideo_functional_alias_subscriptions"] = followed;
  }
}

} // namespace mcx
