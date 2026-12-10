//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Small rules of the MC client without client state, kept apart from the Client class so that
// tests/test_client_rules.cpp can check them: the notifiers of MCData disposition notifications, the warn-codes of a
// Warning header field, when a refused refresh token is dropped, the scope of the authentication request, the percent-decoding of an XCAP selector, the
// escaped text of a control command, the groups of an MCPTT user profile, and the retry delay of a refused initial service authorisation, the
// implicit floor request word of a call command, the SDP answer parameters kept, the GMK of a call's group, the end of an MCData PCK context and
// the floor control streams of a call that go on under a new CSK, the reg event timing and contact rules, the
// MCData-Info and SDP parts of a pre-established session (TS 24.282 clause 18.3), and the SelectionCriteria of a
// message store search and the query of a folder's content (TS 24.282 clauses 21.2.2.1 and 21.2.18.1).
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19),
// TS 33.180 V19.4.0 (Rel-19), TS 24.484 V19.6.0 (Rel-19), TS 24.229 V19.7.0 (Rel-19), RFC 3261, RFC 3680, RFC 3903,
// RFC 3986, RFC 6749, RFC 8445, RFC 8839, RFC 6544, OMA-TS-REST_NetAPI_NMS-V1_0-20190528-C.

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <deque>
#include <stdexcept>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mcx::client_rules {

//------------------------------------------------------------------------------
// The notifier of each disposition notification of one SIP MESSAGE, or nothing when the MESSAGE is to be refused.
// TS 24.282 clauses 15.1.5 and 15.1.6: the Sender MCData user ID IE is optional. A single notification names its
// notifier in the calling user (<mcdata-calling-user-id>) or the IE; an aggregated group notification (clause
// 12.2.3 step 15c) comes from a group (calling_group) and names every notifier in its own IE.
template <typename Notification>
std::optional<std::vector<std::string>> notifiers(const std::vector<Notification> &notices,
                                                  const std::string &calling_user, const std::string &calling_group) {
  const bool aggregated = notices.size() > 1;
  if (aggregated && calling_group.empty()) return std::nullopt;
  std::vector<std::string> senders;
  for (const auto &notice : notices) {
    if (!aggregated && !calling_user.empty())
      senders.push_back(calling_user);
    else if (notice.sender && !notice.sender->empty())
      senders.push_back(*notice.sender);
    else
      return std::nullopt;
  }
  return senders;
}

//------------------------------------------------------------------------------
// Whether a Warning header field value (RFC 3261 section 20.43, one or more comma-separated warning-values) carries
// the MC warning code: as the warn-code itself, or, as the MC services send it (TS 24.379 clause 4.4.1), as the
// first word of the quoted warn-text of a 399 warning-value.
inline bool has_warning(std::string_view header, unsigned code) {
  const auto wanted = std::to_string(code);
  const auto starts_with_code = [&](std::string_view text) {
    return text.starts_with(wanted) && (text.size() == wanted.size() || text[wanted.size()] == ' ');
  };
  std::size_t at = 0;
  while (at < header.size()) {
    while (at < header.size() && (header[at] == ' ' || header[at] == ',' || header[at] == '\t')) ++at;
    if (at >= header.size()) break;
    // One warning-value: warn-code SP warn-agent SP warn-text (a quoted string, with \" escapes).
    if (starts_with_code(header.substr(at))) return true;
    const auto quote = header.find('"', at);
    if (quote == std::string_view::npos) break;
    std::size_t end = quote + 1;
    while (end < header.size() && header[end] != '"') end += header[end] == '\\' ? 2 : 1;
    if (header.substr(at, 4) == "399 " && starts_with_code(header.substr(quote + 1, end - quote - 1))) return true;
    at = end + 1;
  }
  return false;
}

//------------------------------------------------------------------------------
// TS 33.180 annex B.5 with RFC 6749 section 5.2: whether the refresh token is dropped after IdMS refused it for the
// refusals-th time in a row. A refusal (invalid_grant) is final; but a library that reports every HTTP 400 or 401
// as a refusal may report a transient failure too, so a device without a password whose access token is still
// valid (now before expires) keeps the refresh token after a first refusal and lets the next attempt decide. A
// client with a password signs in with it at once.
inline bool refresh_refusal_final(unsigned refusals, bool has_password, std::int64_t now, std::int64_t expires) {
  return has_password || refusals >= 2 || now >= expires;
}

//------------------------------------------------------------------------------
// TS 33.180 annex B.5.1: a native MC client refreshes its access token with the refresh token; when, and how soon a
// failed renewal is tried again, is left to the client (oauth.token_renewal_lead_s, oauth.token_renewal_halfway_below_s,
// oauth.token_renewal_retry_ms). Defaults: default pending maintainer choice (no spec value).
inline constexpr std::int64_t default_token_renewal_lead_s = 600;
inline constexpr std::int64_t default_token_renewal_halfway_below_s = 1200;
inline constexpr std::uint64_t default_token_renewal_retry_ms = 30000;

//------------------------------------------------------------------------------
// The delay, seconds, until a token with left seconds to live is renewed: lead_s before it expires, or halfway for a
// token that lives less than halfway_below_s; never below 0.
constexpr std::int64_t token_renewal_delay_s(std::int64_t left, std::int64_t lead_s = default_token_renewal_lead_s,
                                             std::int64_t halfway_below_s = default_token_renewal_halfway_below_s) {
  return std::max<std::int64_t>(left < halfway_below_s ? left / 2 : left - lead_s, 0);
}

//------------------------------------------------------------------------------
// TS 33.180 clause 9.2.1.4 and annex E.6.10 with TS 24.379 and TS 24.281 clause 7.2.2 step 3: how long before its
// Expiry time a CSK the server has not renewed is replaced by the client (csk_renewal_margin_s, at most a quarter of
// the key period; OpenMCX's choice, no specification gives a value): shorter than the server's lead
// (security.csk_renewal_lead_s, at most half the key period), so that the server's key download comes first. And how
// long the client waits before it tries again when the new CSK could not be made (the KMS unreachable, for example).
inline constexpr std::int64_t csk_renewal_margin_s = 30;
inline constexpr std::int64_t csk_renewal_retry_s = 30;

//------------------------------------------------------------------------------
// TS 24.282 clause 7.2.2 step 3 with TS 33.180 clause 9.2.1.2: the MCData CSK that a renewed service authorisation
// replaces is never used to send again, but still opens what is received: until the server answers (until_unix 0),
// and when it answers 200 (OK) for csk_replaced_grace_s more, as what the server protected under it before it held
// the new CSK can arrive after that answer, on the media plane (MSRP) for example, which is not ordered with the SIP
// response. OpenMCX's choice: no specification gives a grace period (TS 33.180 clause 9.2.1.4 says to discard the
// previous CSKs, of a key download).
inline constexpr std::int64_t csk_replaced_grace_s = 30;
constexpr bool replaced_csk_accepted(std::int64_t until_unix, std::int64_t now_unix) {
  return until_unix == 0 || now_unix <= until_unix;
}

//------------------------------------------------------------------------------
// Whether a CSK with the Expiry time expiry_unix (0: "the key shall not expire", annex E.6.10) is due for the client's
// renewal at now_unix: within csk_renewal_margin_s, at most a quarter of key_period_s, of it, or past it.
constexpr bool csk_renewal_due(std::uint64_t expiry_unix, std::int64_t now_unix, std::uint64_t key_period_s) {
  if (expiry_unix == 0) return false;
  const auto margin = std::min<std::int64_t>(csk_renewal_margin_s, static_cast<std::int64_t>(key_period_s / 4));
  return now_unix + margin >= static_cast<std::int64_t>(expiry_unix);
}

//------------------------------------------------------------------------------
// TS 33.180 table B.4.2.2-1 and clause B.4.2.2: the scope of the authentication request: openid, and for MCPTT and
// each further configured service (MCData, MCVideo) its service, configuration management and group management
// scopes, with the key management scope where the client is provisioned with keys (security configured).
inline std::string oidc_scope(bool data, bool video, bool keys, bool location = false) {
  std::string scope = "openid";
  for (const auto &[service, configured] :
       {std::pair<const char *, bool>{"ptt", true}, {"data", data}, {"video", video}}) {
    if (!configured) continue;
    for (const char *kind : {"_service", "_config_management_service", "_group_management_service"})
      scope += std::string(" 3gpp:mc:") + service + kind;
    if (keys) scope += std::string(" 3gpp:mc:") + service + "_key_management_service";
  }
  // TS 33.180 table B.4.2.2-1: the location management server's scope, for a client that
  // uses one (endpoints.lms).
  if (location) scope += " 3gpp:mc:location_management_service";
  return scope;
}

//------------------------------------------------------------------------------
// RFC 3986 section 2.1: percent-decode text; a '%' not followed by two hexadecimal digits is kept as it is.
inline std::string percent_decode(std::string_view text) {
  const auto hex = [](char digit) {
    return std::isdigit(static_cast<unsigned char>(digit)) ? digit - '0'
                                                           : std::tolower(static_cast<unsigned char>(digit)) - 'a' + 10;
  };
  std::string out;
  out.reserve(text.size());
  for (std::size_t index = 0; index < text.size(); ++index) {
    if (text[index] == '%' && index + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[index + 1])) &&
        std::isxdigit(static_cast<unsigned char>(text[index + 2]))) {
      out += static_cast<char>(hex(text[index + 1]) * 16 + hex(text[index + 2]));
      index += 2;
    } else {
      out += text[index];
    }
  }
  return out;
}

//------------------------------------------------------------------------------
// The text of a control command with the "escaped" option (OpenMCX, not 3GPP): a command is one line, so a line break
// travels as "\n" and a backslash as "\\"; "\t" is a tab, and any other backslash is kept as it is.
inline std::string control_unescape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t index = 0; index < text.size(); ++index) {
    const char next = index + 1 < text.size() ? text[index + 1] : '\0';
    if (text[index] == '\\' && (next == 'n' || next == 't' || next == '\\')) {
      out += next == 'n' ? '\n' : next == 't' ? '\t' : '\\';
      ++index;
    } else {
      out += text[index];
    }
  }
  return out;
}

//------------------------------------------------------------------------------
// Helper: replace the five predefined entities of XML 1.0 section 4.6 in character data; &amp; last, so that an
// escaped entity ("&amp;lt;") stays literal text.
inline std::string xml_unescape(std::string text) {
  const std::pair<std::string_view, std::string_view> entities[] = {
      {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}};
  for (const auto &[entity, character] : entities)
    for (auto at = text.find(entity); at != std::string::npos; at = text.find(entity, at + 1))
      text.replace(at, entity.size(), character);
  return text;
}

//------------------------------------------------------------------------------
// TS 24.484 clause 8.3.2: the <uri-entry> values of the given list elements of an MCPTT user profile (as
// <OnNetwork>/<MCPTTGroupInfo>/<entry>, <RemoteGroupSelectionURIList>/<entry>), in document order, without duplicates
// and at most 256. The elements may carry a namespace prefix; an empty <uri-entry/> is skipped.
inline std::vector<std::string> parse_profile_uri_entries(std::string_view xml, std::string_view group_info) {
  constexpr std::string_view uri_entry = "uri-entry>";
  constexpr std::size_t max_groups = 256;
  std::vector<std::string> groups;
  for (auto open = xml.find(group_info); open != std::string_view::npos; open = xml.find(group_info, open + 1)) {
    if (open == 0 || (xml[open - 1] != '<' && xml[open - 1] != ':')) continue; // an opening tag, maybe prefixed
    const auto close = xml.find(std::string(group_info) + ">", open + group_info.size());
    if (close == std::string_view::npos) break;
    const auto block = xml.substr(open, close - open);
    for (auto at = block.find(uri_entry); at != std::string_view::npos; at = block.find(uri_entry, at + 1)) {
      const auto value = at + uri_entry.size();
      const auto end = block.find('<', value);
      if (end == std::string_view::npos || block[at - 1] == '/') continue; // a closing tag
      auto uri = xml_unescape(std::string(block.substr(value, end - value)));
      if (!uri.empty() && std::find(groups.begin(), groups.end(), uri) == groups.end() && groups.size() < max_groups)
        groups.push_back(std::move(uri));
    }
    open = close;
  }
  return groups;
}

// The groups of the user profile: the <uri-entry> values of its <MCPTTGroupInfo> elements (TS 24.484 clause 8.3.2).
inline std::vector<std::string> parse_profile_groups(std::string_view xml) {
  return parse_profile_uri_entries(xml, "MCPTTGroupInfo");
}

//------------------------------------------------------------------------------
// The content of the first element of the given local name in an XML text (any namespace prefix), between its
// opening and closing tags; empty when there is none (or it is empty or unterminated).
inline std::string_view xml_element_content(std::string_view xml, std::string_view name) {
  for (std::size_t open = xml.find(name); open != std::string_view::npos; open = xml.find(name, open + 1)) {
    if (open == 0 || (xml[open - 1] != '<' && xml[open - 1] != ':')) continue;
    const auto after = open + name.size();
    if (after >= xml.size() || (xml[after] != '>' && xml[after] != ' ' && xml[after] != '\t' && xml[after] != '\n'))
      continue;
    // The opening tag starts at '<' (a prefix "p:" between); its end is the next '>'.
    const auto tag_end = xml.find('>', after);
    if (tag_end == std::string_view::npos || xml[tag_end - 1] == '/') return {};
    const auto lt = xml.rfind('<', open);
    const auto prefix = xml.substr(lt + 1, open - lt - 1); // "" or "p:"
    const auto close = xml.find("</" + std::string(prefix) + std::string(name) + ">", tag_end);
    if (close == std::string_view::npos) return {};
    return xml.substr(tag_end + 1, close - tag_end - 1);
  }
  return {};
}

// TS 24.484 clause 8.3.2: an <entry> of a user profile reached by the element path (e.g. {"MCPTT-group-call",
// "EmergencyCall", "MCPTTGroupInitiation"}): its "entry-info" attribute and the <uri-entry> values of the list.
// present: false when the path or its entry does not exist.
struct ProfileEntry {
  bool present = false;
  std::string entry_info;
  std::vector<std::string> uris;
};

inline ProfileEntry profile_entry(std::string_view xml, std::initializer_list<std::string_view> path) {
  ProfileEntry result;
  std::string_view block = xml;
  for (const auto element : path) {
    block = xml_element_content(block, element);
    if (block.empty()) return result;
  }
  for (auto at = block.find("entry"); at != std::string_view::npos; at = block.find("entry", at + 1)) {
    if (at == 0 || (block[at - 1] != '<' && block[at - 1] != ':') || at + 5 >= block.size() ||
        (block[at + 5] != ' ' && block[at + 5] != '>'))
      continue;
    const auto tag_end = block.find('>', at);
    if (tag_end == std::string_view::npos) break;
    const auto tag = block.substr(at, tag_end - at);
    result.present = true;
    if (const auto info = tag.find("entry-info=\""); info != std::string_view::npos) {
      const auto start = info + 12;
      result.entry_info = std::string(tag.substr(start, tag.find('"', start) - start));
    }
    // The <uri-entry> values of the list (opening tags only: preceded by '<' or a prefix's ':').
    constexpr std::string_view uri_entry = "uri-entry>";
    for (auto uri = block.find(uri_entry); uri != std::string_view::npos; uri = block.find(uri_entry, uri + 1)) {
      if (uri == 0 || (block[uri - 1] != '<' && block[uri - 1] != ':')) continue;
      if (block.rfind('<', uri) != std::string_view::npos && block[block.rfind('<', uri) + 1] == '/') continue;
      const auto value = uri + uri_entry.size();
      const auto end = block.find('<', value);
      if (end == std::string_view::npos) break;
      if (end > value) result.uris.push_back(xml_unescape(std::string(block.substr(value, end - value))));
    }
    break;
  }
  return result;
}

// TS 24.379 clauses 6.2.8.1.6, 6.2.8.1.8, 6.2.8.3.1.1 and 6.2.8.3.1.3: whether the profile's entry allows the target:
// entry_info `dedicated` ("DedicatedGroup", "UsePreConfigured") with the target among the <uri-entry> values, or
// `local` ("UseCurrentlySelectedGroup", "LocallyDetermined").
inline bool profile_entry_allows(const ProfileEntry &entry, std::string_view dedicated, std::string_view local,
                                 const std::string &target) {
  if (entry.entry_info == local) return true;
  return entry.entry_info == dedicated && std::find(entry.uris.begin(), entry.uris.end(), target) != entry.uris.end();
}

//------------------------------------------------------------------------------
// TS 24.380 table 8.2.2.1-1: the name of a floor control message by its type (the subtype's last four bits), for
// events and the status file.
inline std::string_view floor_message_name(std::uint8_t type) {
  switch (type) {
  case 0: return "Floor Request";
  case 1: return "Floor Granted";
  case 2: return "Floor Taken";
  case 3: return "Floor Deny";
  case 4: return "Floor Release";
  case 5: return "Floor Idle";
  case 6: return "Floor Revoke";
  case 7: return "Floor Revoke Request";
  case 8: return "Floor Queue Position Request";
  case 9: return "Floor Queue Position Info";
  case 10: return "Floor Ack";
  case 11: return "Unicast Media Flow Control";
  case 14: return "Queued Floor Requests";
  case 15: return "Floor Release Multi Talker";
  default: return "unknown";
  }
}

//------------------------------------------------------------------------------
// TS 24.380 table 8.2.3.15-2: bit G (Dual floor) of the Floor Indicator.
inline constexpr std::uint16_t floor_indicator_dual_floor = 0x0200;

//------------------------------------------------------------------------------
// TS 24.380 table 8.2.3.15-2: bit F (Queueing supported) of the Floor Indicator, set with the call type bit when the
// call negotiated queueing of floor requests (clause 14: "mc_queueing" in the offer and the answer). Clause 8.2.3.15
// allows it next to the call type ("more than one bit set ... if the call supports ... Queueing supported"), clause
// 14.6.2 NOTE has the participants acknowledge queueing in the Floor Indicator, and TS 37.579-1 tables 5.5.6.2-1 and
// 5.5.6.5-1 expect it in the Floor Request and the Floor Release.
inline constexpr std::uint16_t floor_indicator_queueing = 0x0400;
inline constexpr std::uint16_t floor_queueing_bit(bool offered, bool answered) {
  return offered && answered ? floor_indicator_queueing : std::uint16_t{0};
}

//------------------------------------------------------------------------------
// Whether the Floor Release of 'U: has permission' carries the G-bit (Dual floor) in its Floor Indicator. On a Floor
// Revoke ([revoke_indicator] its Floor Indicator, 0 without one) TS 24.380 clause 6.2.4.5.4 steps 4a.i and 5a.i copy
// the Floor Revoke's G-bit; on the user's release clause 6.2.4.5.3 step 1c sets it "if the Floor Granted message
// included the G-bit" ([granted_dual]).
inline bool release_dual_floor(std::optional<std::uint16_t> revoke_indicator, bool granted_dual) {
  return revoke_indicator ? (*revoke_indicator & floor_indicator_dual_floor) != 0 : granted_dual;
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.5.7: what a Floor Idle does in 'U: has permission' ([indicator] its Floor Indicator, 0
// without one). Item 1: with the indication that the participant is overriding without revoke stored, that indication
// is removed (EndOverriding); item 2: with the G-bit set and the indication that it is overridden without revoke
// stored, that one is removed (EndOverridden). In both the participant "shall remain in the 'U: has permission'
// state". Without either no procedure applies, and clause 6.2.4.1 has the message discarded and the state kept
// (Discard). No case gives up the permission to send media.
enum class HasPermissionIdle { Discard, EndOverriding, EndOverridden };
inline HasPermissionIdle has_permission_floor_idle(bool overriding, bool overridden, std::uint16_t indicator) {
  if (overriding) return HasPermissionIdle::EndOverriding;
  if ((indicator & floor_indicator_dual_floor) != 0 && overridden) return HasPermissionIdle::EndOverridden;
  return HasPermissionIdle::Discard;
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.5.8 with TS 24.481 clause 7.2.4.2 (<audio-mixing-entity> "UE"): one mixing step over the
// frame queues of the talkers that send: when every queue has a frame, or one holds wait_frames or more (a talker
// paused), or flush, the first frame of each non-empty queue is taken and the frames are summed, saturated to 16 bits;
// nothing otherwise.
using FrameQueue = std::deque<std::vector<std::int16_t>>;
inline std::optional<std::vector<std::int16_t>> mix_step(const std::vector<FrameQueue *> &queues, bool flush,
                                                         std::size_t wait_frames = 5, std::size_t frame = 320) {
  std::size_t ready = 0, deepest = 0;
  for (const auto *queue : queues) {
    if (!queue->empty()) ++ready;
    deepest = std::max(deepest, queue->size());
  }
  if (!ready || (ready < queues.size() && deepest < wait_frames && !flush)) return std::nullopt;
  std::vector<std::int32_t> sum(frame, 0);
  for (auto *queue : queues) {
    if (queue->empty()) continue;
    const auto &pcm = queue->front();
    for (std::size_t i = 0; i < frame && i < pcm.size(); ++i) sum[i] += pcm[i];
    queue->pop_front();
  }
  std::vector<std::int16_t> mixed(frame);
  for (std::size_t i = 0; i < frame; ++i) mixed[i] = static_cast<std::int16_t>(std::clamp(sum[i], -32768, 32767));
  return mixed;
}

//------------------------------------------------------------------------------
// Helper: how many samples to drop from the front of a received-audio buffer of size samples so that at most
// limit remain; dropped in whole seconds (rate samples) past the limit, so the buffer is not shifted per packet.
inline std::size_t audio_overflow(std::size_t size, std::size_t limit, std::size_t rate) {
  return size > limit + rate ? size - limit : 0;
}

//------------------------------------------------------------------------------
// RFC 3550 appendix A.1: whether an RTP sequence number comes after the last one received, in modulo 2^16
// arithmetic (at most half the sequence space ahead). A copy received again, or an older packet, is not newer.
inline bool rtp_sequence_newer(std::uint16_t sequence, std::uint16_t last) {
  constexpr std::uint16_t half_space = 0x8000;
  const auto ahead = static_cast<std::uint16_t>(sequence - last);
  return ahead != 0 && ahead < half_space;
}

//------------------------------------------------------------------------------
// RFC 3550 appendix A.1 with the sliding window of RFC 3711 section 3.3.2: the sequence numbers of one SSRC kept from
// two paths (unicast and an MBMS subchannel, whose radio delays it by tens of milliseconds), which arrive out of order
// around a change of path. A packet is a copy when its sequence number was kept already, too old when it is the window
// or more behind the highest kept; anything else is fresh, an older one that is late included.
struct RtpReceiveWindow {
  static constexpr std::uint16_t size = 64;
  std::optional<std::uint32_t> ssrc;
  std::uint16_t highest = 0;
  std::uint64_t kept = 0; // bit n: highest - n was kept

  [[nodiscard]] bool fresh(std::uint32_t packet_ssrc, std::uint16_t sequence) const {
    if (ssrc != packet_ssrc || rtp_sequence_newer(sequence, highest)) return true;
    const auto behind = static_cast<std::uint16_t>(highest - sequence);
    return behind < size && !((kept >> behind) & 1U);
  }

  // A copy: within the window behind the highest kept (or the highest itself), and kept already.
  [[nodiscard]] bool copy(std::uint32_t packet_ssrc, std::uint16_t sequence) const {
    if (ssrc != packet_ssrc || rtp_sequence_newer(sequence, highest)) return false;
    const auto behind = static_cast<std::uint16_t>(highest - sequence);
    return behind < size && ((kept >> behind) & 1U);
  }

  // A late one: within the window behind the highest kept, and not kept (a newer one was kept before it came).
  [[nodiscard]] bool late(std::uint32_t packet_ssrc, std::uint16_t sequence) const {
    if (ssrc != packet_ssrc || rtp_sequence_newer(sequence, highest)) return false;
    const auto behind = static_cast<std::uint16_t>(highest - sequence);
    return behind < size && !((kept >> behind) & 1U);
  }

  // How far a fresh sequence number is ahead of the highest kept (1: the next one), 0 when it is not ahead.
  [[nodiscard]] std::uint16_t ahead(std::uint32_t packet_ssrc, std::uint16_t sequence) const {
    if (ssrc != packet_ssrc || !rtp_sequence_newer(sequence, highest)) return 0;
    return static_cast<std::uint16_t>(sequence - highest);
  }

  void keep(std::uint32_t packet_ssrc, std::uint16_t sequence) {
    if (ssrc != packet_ssrc) {
      ssrc = packet_ssrc;
      highest = sequence;
      kept = 1;
    } else if (const auto step = ahead(packet_ssrc, sequence)) {
      kept = step >= size ? 1 : (kept << step) | 1U;
      highest = sequence;
    } else if (const auto behind = static_cast<std::uint16_t>(highest - sequence); behind < size) {
      kept |= std::uint64_t{1} << behind;
    }
  }
};

//------------------------------------------------------------------------------
// Loss concealment of received speech (OpenMCX, media.reorder_ms; RFC 3550 section 6.4.1 counts a packet lost by the
// gap in the sequence numbers): how many 20 ms frames were lost between the last packet decoded of an SSRC and the
// next one, to be replaced by silence so that the speech keeps its timing. Nothing when the packets follow each
// other, when the gap is longer than [limit] frames, or when the RTP timestamps (RFC 3550 section 5.1: the sampling
// instant, 320 units of the 16 kHz clock for each 20 ms frame, RFC 4867 section 4.1) do not advance by one frame for
// each sequence number: then the missing packets were not each one frame of this speech. The time of arrival does
// not count: a network or a sender that stalls delivers the packets after a gap late and at once, and the frames
// lost before them are lost all the same.
inline unsigned rtp_frames_to_conceal(std::uint16_t previous, std::uint16_t sequence, std::uint32_t previous_timestamp,
                                      std::uint32_t timestamp, unsigned limit = 50) {
  constexpr std::uint32_t frame_units = 320;
  if (!rtp_sequence_newer(sequence, previous)) return 0;
  const auto step = static_cast<std::uint16_t>(sequence - previous);
  if (step < 2 || step - 1U > limit) return 0;
  if (static_cast<std::uint32_t>(timestamp - previous_timestamp) != step * frame_units) return 0;
  return step - 1U;
}

//------------------------------------------------------------------------------
// RFC 6263 section 4.6: an RTP keepalive, the fixed header (RFC 3550 section 5.1) with a payload type that the
// session did not negotiate (127, or 126 when the session uses 127) and no payload.
inline std::array<std::uint8_t, 12> rtp_keepalive(std::uint8_t negotiated_payload_type, std::uint32_t ssrc) {
  const std::uint8_t payload_type = (negotiated_payload_type & 0x7f) == 127 ? 126 : 127;
  return {0x80, payload_type, 0, 0, 0, 0, 0, 0, static_cast<std::uint8_t>(ssrc >> 24),
          static_cast<std::uint8_t>(ssrc >> 16), static_cast<std::uint8_t>(ssrc >> 8), static_cast<std::uint8_t>(ssrc)};
}

//------------------------------------------------------------------------------
// RFC 6263 section 4.3 with RFC 3550 section 6.4.2: an RTCP keepalive, a receiver report without report blocks.
inline std::array<std::uint8_t, 8> rtcp_keepalive(std::uint32_t ssrc) {
  return {0x80, 201, 0, 1, static_cast<std::uint8_t>(ssrc >> 24), static_cast<std::uint8_t>(ssrc >> 16),
          static_cast<std::uint8_t>(ssrc >> 8), static_cast<std::uint8_t>(ssrc)};
}

//------------------------------------------------------------------------------
// The delay before the client publishes its initial service authorisation again, or nothing when it does not.
// TS 24.379, TS 24.282 and TS 24.281 clause 7.2.2: a SIP 4xx, 5xx or 6xx response leaves the client not authorised,
// and they leave whether and when to try again to the client. A refusal that can be transient is retried: 403 (the
// server cannot authorise the user yet, for example while its user database reloads the profile after a restart),
// 408 (no response: the transaction timed out), 477 and 478 (the SIP core could not reach the server, for example
// while it restarts: sending to the next hop failed, its address did not resolve), 480, 486 (clause 7.3.3 steps 3a
// and 3b: the user is authorised on another client, which may log off or whose authorisation may end, for example a
// phone that died) and 500, and 503 (also a transport failure). The delay grows
// 5 s, 10 s, 20 s, then stays at 60 s; RFC 3261 section 20.33: a Retry-After in a 500 or 503 gives the delay instead
// (bounded to 1 s to 10 minutes). attempt counts the retries already made (0 before the first).
inline std::optional<std::uint64_t> authorization_retry_delay_ms(int status, unsigned attempt,
                                                                 std::string_view retry_after = {}) {
  switch (status) {
  case 403:
  case 408:
  case 477:
  case 478:
  case 480:
  case 486:
  case 500:
  case 503: break;
  default: return std::nullopt;
  }
  if (status == 500 || status == 503) {
    std::uint64_t seconds = 0;
    std::size_t index = 0;
    while (index < retry_after.size() && retry_after[index] == ' ') ++index;
    const std::size_t first = index;
    while (index < retry_after.size() && std::isdigit(static_cast<unsigned char>(retry_after[index])) &&
           index - first < 6)
      seconds = seconds * 10 + static_cast<std::uint64_t>(retry_after[index++] - '0');
    if (index > first) return std::clamp<std::uint64_t>(seconds, 1, 600) * 1000;
  }
  constexpr std::uint64_t delays[] = {5000, 10000, 20000};
  return attempt < std::size(delays) ? delays[attempt] : 60000;
}

//------------------------------------------------------------------------------
// Whether a refused service authorisation PUBLISH, initial or a refresh, is tried again (the refusal can be
// transient, authorization_retry_delay_ms).
inline bool transient_authorization_refusal(int status) { return authorization_retry_delay_ms(status, 0).has_value(); }

//------------------------------------------------------------------------------
// TS 24.379 clause 9A.2.1.3 (TS 24.282 clause 22.2.1.3, TS 24.281 clause 20.2.1.3) with the statuses of clause
// 9A.3.1.2: the outcome of one alias of this client's last status change from its status in a NOTIFY (empty when the
// NOTIFY leaves it out), or std::nullopt while the change is still under way: "activating", or "deactivating" for a
// deactivation (a server not owning the alias reports these until the owning server's outcome, clause 9A.2.2.2.5).
inline std::optional<std::string> alias_outcome(std::string_view status, bool deactivation) {
  if (status == "activating" || (deactivation && status == "deactivating")) return std::nullopt;
  if (status == "activated" || status == "deactivating") return "activated";
  if (status == "take-over-possible") return "take-over-possible";
  return deactivation ? "deactivated" : "refused";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.3.1.2 (TS 24.282 clause 8.4.1, TS 24.281 clause 8.3.1): whether a group listed in this client's
// affiliation NOTIFY counts as affiliated, as the participating function determines it (clause 9.2.2.2.11 step 3):
// "affiliating" or "affiliated", or no "status" (the attribute is optional), not "deaffiliating" ("deaffiliated"
// entries are left out, clause 9.2.2.2.5 step 3b).
inline bool counts_as_affiliated(std::string_view status) {
  return status != "deaffiliating" && status != "deaffiliated";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.5 3) (TS 24.281 clause 8.2.1.5 3)): the change an accepted negotiated-mode request makes:
// a) the groups of the accepted affiliation list the client is not affiliated to, b) those of the accepted
// de-affiliation list it is affiliated to; each once, in the order of the lists. `affiliated` tells a group's status.
template <typename Affiliated>
std::pair<std::vector<std::string>, std::vector<std::string>>
affiliation_change(const std::vector<std::string> &affiliate, const std::vector<std::string> &leave,
                   Affiliated affiliated) {
  std::pair<std::vector<std::string>, std::vector<std::string>> out;
  auto &[added, removed] = out;
  for (const auto &group : affiliate)
    if (!affiliated(group) && std::find(added.begin(), added.end(), group) == added.end()) added.push_back(group);
  for (const auto &group : leave)
    if (affiliated(group) && std::find(removed.begin(), removed.end(), group) == removed.end())
      removed.push_back(group);
  return out;
}

//------------------------------------------------------------------------------
// TS 24.379 annex F.4 (TS 24.281 annex F.4): the text of each <group> inside the <affiliate> or <de-affiliate> element
// (`name`) of an affiliation command <command-list> (any namespace prefix ignored; an empty <group> is skipped).
inline std::vector<std::string> affiliation_command_groups(const std::string &xml, const std::string &name) {
  std::vector<std::string> out;
  const auto open = xml.find(":" + name + ">") != std::string::npos ? xml.find(":" + name + ">")
                                                                     : xml.find("<" + name + ">");
  if (open == std::string::npos) return out;
  const auto close = xml.find(name + ">", open + name.size() + 2);
  const auto section = xml.substr(open, close == std::string::npos ? std::string::npos : close - open);
  for (std::size_t at = 0; (at = section.find("group>", at)) != std::string::npos;) {
    const auto start = at + 6;
    const auto end = section.find('<', start);
    if (end == std::string::npos) break;
    if (section[at - 1] != '/') {
      std::string value = section.substr(start, end - start);
      if (!value.empty()) out.push_back(value);
    }
    at = end;
  }
  return out;
}

//------------------------------------------------------------------------------
// TS 24.380 clause 14.2.5 (whether a call's INVITE is an implicit floor request is an implementation option): the
// last word of a call command (or of an upgrade to emergency or imminent peril, "emergency on [alert]", "imminent on"),
// "implicit", "implicit=<WAV>" or "no-implicit", taken off (command: the rest).
// requested: none when the command ends in no such word; rejoin: the word ends a "rejoin", which TS 24.380 clause
// 6.2.1 item 2 never lets be an implicit floor request.
struct ImplicitWord {
  std::string command;
  std::optional<bool> requested;
  std::string wav;
  bool rejoin = false;
};

inline ImplicitWord implicit_word(std::string_view cmd) {
  ImplicitWord result{std::string(cmd), std::nullopt, {}, false};
  const auto space = cmd.rfind(' ');
  if (space == std::string_view::npos) return result;
  const auto word = cmd.substr(space + 1);
  const auto head = cmd.substr(0, space);
  constexpr std::string_view wav_prefix = "implicit=";
  if (word != "implicit" && word != "no-implicit" && !(word.starts_with(wav_prefix) && word.size() > wav_prefix.size()))
    return result;
  if (head == "rejoin") {
    result.rejoin = true;
    return result;
  }
  const bool call_command = head == "call" || head.starts_with("call ") || head == "chat" ||
                            head.starts_with("chat ") || head.starts_with("private ") ||
                            head.starts_with("private-fa ") || head.starts_with("first-to-answer ") ||
                            head.starts_with("first-to-answer-fa ") || head.starts_with("adhoc ") ||
                            // TS 24.379 clause 6.4: the re-INVITE of an upgrade of the call to an emergency or
                            // imminent peril call (clauses 10.1.1.2.1.3, 10.1.2.2.1.3, 11.1.1.2.1.5 4)).
                            head == "emergency on" || head == "emergency on alert" || head == "imminent on";
  if (!call_command) return result;
  result.command = std::string(head);
  result.requested = word != "no-implicit";
  if (word.starts_with(wav_prefix)) result.wav = std::string(word.substr(wav_prefix.size()));
  return result;
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 10.1.1.2.1.1 14) f), 10.1.2.2.1.1 13) f), 10.1.2.2.2.1 3) c) ii) E), 11.1.1.2.1.1 14) c) ii) C),
// 11.1.1.2.2.1 8) c) ii) H), 12.1.1.1 4) e), 12.1A.1.1 4) e), 16.2.1.1 6) c), 16.3.1.1, 17.2.2.1.1 10) d) ii) and
// 17.2.2.2.1 12) c) ii): "if the MCPTT user has requested an
// application priority", the <user-requested-priority> (annex F.1.2: xs:nonNegativeInteger) "set to the user provided
// value". The value of the "app-priority" command: decimal digits (at most nine, as the protocol library reads them),
// or "none" for no request. Throws on anything else.
inline std::optional<unsigned> application_priority(std::string_view word) {
  if (word == "none") return std::nullopt;
  if (word.empty() || word.size() > 9 || word.find_first_not_of("0123456789") != std::string_view::npos)
    throw std::invalid_argument("application priority: a non-negative integer of at most nine digits, or none");
  unsigned value = 0;
  for (const char digit : word) value = value * 10 + static_cast<unsigned>(digit - '0');
  return value;
}

//------------------------------------------------------------------------------
// TS 24.380 clause 14.4: an fmtp parameter of the SDP answer the offer did not have is discarded ("the offerer
// shall discard those attribute parameters"); one it had is kept as the answer says.
constexpr bool answer_parameter_kept(bool in_answer, bool offered) { return in_answer && offered; }

//------------------------------------------------------------------------------
// TS 33.180 clauses 7.3.11 and 7.3.12: "The GMK and the GMK-ID from the identified preconfigured group shall be used"
// for a call on a regroup using a preconfigured group; any other group's call (clauses 7.3.4 and 7.3.5: a broadcast
// group's too) is keyed with that group's GMK. preconfigured_of: the preconfigured group of a regroup this client was
// told of, empty for any other group.
template <class Lookup> std::string key_group(const std::string &group, Lookup preconfigured_of) {
  const std::string preconfigured = preconfigured_of(group);
  return preconfigured.empty() ? group : preconfigured;
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 22.2.2.1.1 (2xx step 3) and 22.2.2.1.2 step 8 (TS 24.379 clauses 17.2.2.1.1 and 17.2.2.1.2 step
// 7) with TS 33.180 clause 5.7: "if the <preconfigured-group-id> element received [...], shall use the security
// related information from the group configuration associated with the received preconfigured group identity". The
// group whose GMK keys the protected media of an ad hoc group call: the received <preconfigured-group-id>, else (a
// re-INVITE without it) the one the call was keyed with; empty when there is none or it is no SIP URI: the call cannot
// be keyed (invitee: 488; originator: the call ends).
inline std::string adhoc_key_group(std::string_view received, std::string_view kept) {
  std::string_view group = received.empty() ? kept : received;
  while (!group.empty() && std::isspace(static_cast<unsigned char>(group.front()))) group.remove_prefix(1);
  while (!group.empty() && std::isspace(static_cast<unsigned char>(group.back()))) group.remove_suffix(1);
  if (!group.starts_with("sip:") && !group.starts_with("sips:")) return {};
  return std::string(group);
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 24.1 and 24.2.2.1.1 with TS 33.180 clause 8.4: the preconfigured group whose GMK this client
// protects the payload of an ad hoc group data communication it sends with. known: the preconfigured group of the ad
// hoc group the communication names, as an ad hoc group determination (clause 24.2.7.2), a 2xx or a communication
// received on that group gave it (empty: none, or a new ad hoc group); configured: mcdata.adhoc_security_groups. A
// standalone SDS and a file over the media plane are protected before their INVITE (the SDP offer carries the size of
// what is sent), so the client expects the first configured group for a new ad hoc group and checks the 2xx against
// it (mcdata_adhoc_key_agreed). Empty: the communication is not end-to-end protected.
inline std::string mcdata_adhoc_key_group(std::string_view known, const std::vector<std::string> &configured) {
  if (auto group = adhoc_key_group(known, {}); !group.empty()) return group;
  for (const auto &group : configured)
    if (auto valid = adhoc_key_group(group, {}); !valid.empty()) return valid;
  return {};
}

//------------------------------------------------------------------------------
// TS 24.282 clause 24.2.2.1.1, on the 2xx, step 3 ("if the <preconfigured-group-id> element received [...], shall use
// the security related information from the group configuration associated with the received preconfigured group
// identity"): whether the payload this client prepared agrees with the 2xx: protected under the GMK of the
// <preconfigured-group-id> it names, or in the clear when it names none. Otherwise the communication ends: what was
// prepared is not sent (a payload in the clear to a protected ad hoc group, or one its recipients were given no key
// for).
inline bool mcdata_adhoc_key_agreed(std::string_view expected, std::string_view answered) {
  return adhoc_key_group(expected, {}) == adhoc_key_group(answered, {});
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.2.2.1 3A) a) iv) A) with clause 24.2.7.2: an ad hoc group standalone SDS of a client that
// protects its payloads and is configured with preconfigured groups for ad hoc groups, to users or criteria (no ad hoc
// group yet): the ad hoc group determination comes first, which gives the ad hoc group identity and the preconfigured
// group to protect the payload with. An SDS to an ad hoc group identity is sent at once.
inline bool mcdata_adhoc_determines_first(bool protects, bool configured, std::string_view target) {
  return protects && configured && !target.starts_with("group=");
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.6.3.2 with TS 33.180 clause 8.4: the group whose GMK opens a protected payload received on a
// group: the <preconfigured-group-id> the request names for an ad hoc group (clause 24.2.2.1.2 step 6), else the group.
inline std::string mcdata_payload_key_group(std::string_view calling_group, std::string_view preconfigured) {
  const auto named = adhoc_key_group(preconfigured, {});
  return named.empty() ? std::string(calling_group) : named;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.1 (as TS 24.379 clause 17.1) and TS 24.481 clause 6.3.13.2.1: the preconfigured groups whose GMK
// the MCVideo service subscribes to from the start for its ad hoc group calls: mcvideo.adhoc_security_groups when
// configured (even empty), else mcptt.adhoc_security_groups (one preconfigured group, with its MCPTT and MCVideo
// configurations, serving both services), else none.
inline std::vector<std::string> mcvideo_adhoc_security_groups(const std::optional<std::vector<std::string>> &mcvideo,
                                                              const std::optional<std::vector<std::string>> &mcptt) {
  if (mcvideo) return *mcvideo;
  if (mcptt) return *mcptt;
  return {};
}

//------------------------------------------------------------------------------
// TS 33.180 clause 5.7 and annex E.6: among the keys for which usable(key) holds (the group among its MC group IDs,
// active, not revoked, not expired), the one of the latest Activation time (activation(key)); null if none.
template <class Map, class Usable, class Activation>
const typename Map::mapped_type *newest_usable(const Map &keys, Usable usable, Activation activation) {
  const typename Map::mapped_type *best = nullptr;
  for (const auto &entry : keys)
    if (usable(entry.second) && (!best || activation(entry.second) > activation(*best))) best = &entry.second;
  return best;
}

//------------------------------------------------------------------------------
// TS 33.180 annex E.6.10: "The 'Expiry time' element shall define the time in UTC at which the associated key shall no
// longer be used ... A value of 0 shall imply the key shall not expire." The end of an MCData PCK context (Unix
// seconds): the end of the local lifetime (local_end, from mcdata.pck_lifetime_s), or the PCK's own Expiry time when
// it carries one that is earlier (key_expiry 0: none, or a PCK without Key Parameters).
inline std::uint64_t data_pck_end(std::uint64_t local_end, std::uint64_t key_expiry) {
  return key_expiry && key_expiry < local_end ? key_expiry : local_end;
}

//------------------------------------------------------------------------------
// TS 24.380 clauses 14.2.7 and 14.3.8: "mc_floor_ssrc" is in an offer only when the offerer supports multiplexing,
// and in the answer only when the offer had it; 0 is none. With the server's (remote, of its offer or answer) the
// floor control messages are multiplexed: this client sends them with the server's SSRC, and takes those that carry
// its own (local, the one it allocated, clause 4.3.3.1). Without it there is no multiplexing: the SSRC field is
// "the SSRC of the floor participant sending" the message (clause 8.2.4 and the other messages of clause 8.2), this
// client's own, and the server's messages carry the server's, which no SDP tells: they are the session's by the
// address and port they come from.
inline std::uint32_t floor_ssrc_to_send(std::uint32_t local, std::uint32_t remote) { return remote ? remote : local; }
inline bool floor_ssrc_received(std::uint32_t ssrc, std::uint32_t local, std::uint32_t remote) {
  return !remote || ssrc == local;
}
// Whether this client supports multiplexing ([multiplexing], mcptt.multiplex_support) is its own capability (TS 24.379
// clause 6.2.10; announced in the <multiplex-support> of its poc-settings, clause 7.4.1.2.2; TS 24.484 has no
// configuration of it).
// The "mc_floor_ssrc" of this client's offer (TS 24.380 clause 14.2.7: "in SDP offers if multiplexing is
// supported"): its own SSRC [local], else none.
inline std::uint32_t offer_floor_ssrc(std::uint32_t local, bool multiplexing) { return multiplexing ? local : 0; }
// The "mc_floor_ssrc" of this client's answer to an offer with [offered] (TS 24.380 clauses 14.3.1, 14.3.8: "if
// multiplexing is supported and that the "mc_floor_ssrc" fmtp attribute was received in the SDP offers").
inline std::uint32_t answer_floor_ssrc(std::uint32_t local, std::uint32_t offered, bool multiplexing = true) {
  return offered && multiplexing ? local : 0;
}
// The server's "mc_floor_ssrc" [remote] (of its answer or its offer) this client goes by. A client that does not
// support multiplexing has offered none (clause 14.2.7), so an answer's is discarded ("attribute parameters that were
// not present in the associated offer", clause 14.4), and it answers an offer's without one (clause 14.3.8): no
// multiplexing without both endpoints' support (TS 24.379 clause 6.2.10), the session's floor control messages are
// told apart by the server's address and port (floor_ssrc_to_send, floor_ssrc_received with 0).
inline std::uint32_t negotiated_floor_ssrc(std::uint32_t remote, bool multiplexing) {
  return multiplexing ? remote : 0;
}

//------------------------------------------------------------------------------
// TS 24.380 clause 14.3: the media plane control fmtp parameters of this client's SDP answer, each by its own item.
// 14.3.2: "mc_queueing" when this client supports queueing of floor requests ([queueing_supported]), whatever the
// offer (the offer conditions only the controlling and non-controlling functions). 14.3.3: "mc_priority" returns the
// offer's value. 14.3.8: "mc_floor_ssrc" (this client's, [local_floor_ssrc]) only when the offer had one and this
// client supports multiplexing ([multiplexing]). 14.3.4 to
// 14.3.6 ("mc_granted", "mc_implicit_request", "mc_ssrc") are the server's: never in this client's answer. 14.3.7 and
// 14.2.6: with "mc_no_floor_ctrl" no floor control related parameter is written. An offer without the media plane
// control channel ([control_channel] false: a private call without floor control, TS 24.379 clauses 6.2.2 and 11.1.2)
// is answered without one, so with no fmtp parameter at all (TS 24.380 clause 14.3.1).
struct AnswerFloorParameters {
  std::uint32_t floor_ssrc = 0;
  bool queueing = false;
  std::optional<std::uint8_t> floor_priority;
};
inline AnswerFloorParameters answer_floor_parameters(bool control_channel, std::uint32_t local_floor_ssrc,
                                                     bool queueing_supported, bool no_floor_control,
                                                     std::uint32_t offered_floor_ssrc,
                                                     std::optional<std::uint8_t> offered_priority,
                                                     bool multiplexing = true) {
  AnswerFloorParameters answer;
  if (!control_channel) return answer;
  answer.floor_ssrc = answer_floor_ssrc(local_floor_ssrc, offered_floor_ssrc, multiplexing);
  if (no_floor_control) return answer;
  answer.queueing = queueing_supported;
  answer.floor_priority = offered_priority;
  return answer;
}

//------------------------------------------------------------------------------
// RFC 3711 section 3.4 (TS 33.180 clauses 9.4.7 and 9.4.8): "after a re-key, the SRTCP index MUST NOT be reset to zero
// again". The floor (or transmission) control streams of the call under way that go on under a new CSK
// (ProtectedCall::set_floor), in both directions (TS 24.380 and TS 24.581 clause 4.3.3.1: each side allocates the
// SSRC it receives): this client's SSRC [local] and the server's [remote], once negotiated; 0 is none.
inline std::set<std::uint32_t> call_floor_ssrcs(std::uint32_t local, std::optional<std::uint32_t> remote) {
  std::set<std::uint32_t> ssrcs{local};
  if (remote) ssrcs.insert(*remote);
  ssrcs.erase(0);
  return ssrcs;
}

//------------------------------------------------------------------------------
// TS 24.229 clause 5.1.1.3: the reg event subscription is refreshed "either 600 seconds before the expiration time if
// the initial subscription was for greater than 1200 seconds, or when half of the time has expired if the initial
// subscription was for 1200 seconds or less"; clause 5.1.1.4.1 times a reregistration the same way from the duration
// of "the previous registration" (also when a shortened registration's expiration time is adjusted, clause 5.1.1.5A
// item 1). The delay from now, seconds: the expiration time is remaining seconds away, the subscription (or
// registration) was for duration seconds; 0 when the time has already come.
inline std::uint64_t refresh_delay_s(std::uint64_t duration, std::uint64_t remaining) {
  const std::uint64_t before = duration > 1200 ? 600 : duration / 2;
  return remaining > before ? remaining - before : 0;
}

//------------------------------------------------------------------------------
// The user, host and port of a SIP URI ("user@host:port", without scheme, parameters or angle brackets), for matching
// the <uri> of a reginfo <contact> with this client's own contact address (TS 24.229 clause 5.1.1.5A: "set to the
// Contact address that the UE registered"), whose parameters may be written differently.
inline std::string contact_address(std::string_view uri) {
  auto value = std::string(uri);
  if (const auto open = value.find('<'); open != std::string::npos) value = value.substr(open + 1);
  if (const auto colon = value.find(':'); colon != std::string::npos) value = value.substr(colon + 1);
  return value.substr(0, value.find_first_of(";>?"));
}

//------------------------------------------------------------------------------
// TS 24.229 clauses 5.1.1.5A and 5.1.1.7: whether a reginfo <contact> is this client's own binding, the one "that the UE
// registered" ("belonging to this UE"): its <uri> has this client's contact address (contact_address) and, when both
// are known, its callid (RFC 3680 section 5.1: the Call-ID of the REGISTER that created or last refreshed the binding)
// is the Call-ID of this client's current registration. A client restarted at the same address registers with a new
// Call-ID, so the binding of an earlier registration there (the one its log-off removed, still listed "terminated")
// is not its own. Without a callid in the document (or before a registration) the address decides alone.
inline bool own_reg_contact(std::string_view contact_uri, std::string_view contact_callid,
                            std::string_view own_contact_uri, std::string_view registration_call_id) {
  if (contact_address(contact_uri) != contact_address(own_contact_uri)) return false;
  return contact_callid.empty() || registration_call_id.empty() || contact_callid == registration_call_id;
}

//------------------------------------------------------------------------------
// RFC 3680 section 5.1: a reginfo <contact> of this client's own binding (own_reg_contact) that describes an earlier
// registration of it: its cseq, "the last CSeq value used to register this contact", is below the CSeq of the REGISTER
// whose 200 (OK) this client last received, with the same Call-ID (CSeq numbers compare only within one Call-ID, RFC
// 3261 section 8.1.1.5). A registrar whose reg event state lags the REGISTER it has just accepted (the binding a
// log-off removed, still "terminated" in the first NOTIFY of the subscription after the log-on's REGISTER under the
// same Call-ID, RFC 3261 section 10.2) says nothing of the current registration (TS 24.229 clause 5.1.1.7 acts on the
// state of the binding the UE registered); a network deregistration of the current one carries its CSeq or a later.
inline bool stale_reg_contact(std::string_view contact_callid, std::optional<std::uint64_t> contact_cseq,
                              std::string_view registration_call_id, std::uint64_t registration_cseq) {
  return contact_cseq && registration_cseq && !contact_callid.empty() && contact_callid == registration_call_id &&
         *contact_cseq < registration_cseq;
}

//------------------------------------------------------------------------------
// RFC 3261 section 20.16: the sequence number of a CSeq header field value ("4711 INVITE"); 0 when it has none.
inline std::uint64_t cseq_number(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
  std::uint64_t number = 0;
  std::size_t digits = 0;
  for (; digits < value.size() && digits < 10 && value[digits] >= '0' && value[digits] <= '9'; ++digits)
    number = number * 10 + static_cast<std::uint64_t>(value[digits] - '0');
  return digits && (digits == value.size() || value[digits] == ' ' || value[digits] == '\t') ? number : 0;
}

//------------------------------------------------------------------------------
// RFC 6665 sections 4.1.3 and 8.2.1: what a received NOTIFY is to the reg event subscription (TS 24.229 clause
// 5.1.1.3): not of the reg event package (the Event header field's event type, without parameters, is not "reg");
// of this client's current subscription (its dialog, non-empty); or of a subscription the client does not know (a
// dialog of an earlier process at the same address, or one already replaced), which "MUST return a 481 (Subscription
// does not exist)" and changes nothing (TS 24.229 clause 5.1.1.7 acts on NOTIFYs "on any dialog which was generated
// during the subscription to the reg event package as described in subclause 5.1.1.3", that is this client's).
// A subscription the client is ending is told apart before (its final NOTIFY, section 4.1.2.3).
enum class RegNotify { other_package, current, unknown };
inline RegNotify classify_reg_notify(std::string_view event_header, std::string_view dialog_id,
                                     std::string_view subscription) {
  auto type = event_header.substr(0, event_header.find(';'));
  while (!type.empty() && (type.front() == ' ' || type.front() == '\t')) type.remove_prefix(1);
  while (!type.empty() && (type.back() == ' ' || type.back() == '\t')) type.remove_suffix(1);
  if (type != "reg") return RegNotify::other_package;
  return !dialog_id.empty() && dialog_id == subscription ? RegNotify::current : RegNotify::unknown;
}

//------------------------------------------------------------------------------
// TS 24.581 clauses 14.2.3 and 14.2.6: the "mc_priority" / "mc_reception_priority" value offered for a configured
// priority (TS 24.484 clause 9.3.2.1 item 8 e) v), 0 to 255): none for the default priority 0; the SDP syntax has at
// most two digits (clause 12.1.2.3), so a higher value asks for 99.
inline std::optional<std::uint8_t> offered_mc_priority(unsigned configured) {
  if (configured == 0) return std::nullopt;
  return static_cast<std::uint8_t>(std::min(configured, 99u));
}

//------------------------------------------------------------------------------
// TS 24.581 clauses 14.3.3, 14.3.6, 14.4 and 12.1.2.2: the negotiated maximum priority of a media plane control
// channel parameter. As answerer the client returned the offered value (clause 14.3.3: "shall return the value
// included in the SDP offer"; theirs is that offer's). As offerer: a parameter of the answer that the offer did not
// have is discarded (clause 14.4), and the answered value is at most the offered one (clause 12.1.2.2); none means the
// default priority (clause 12.1.2.2 NOTEs 1 and 2).
inline std::optional<std::uint8_t> negotiated_mc_priority(bool answerer, std::optional<std::uint8_t> ours,
                                                          std::optional<std::uint8_t> theirs) {
  if (answerer) return theirs;
  if (!ours || !theirs) return std::nullopt;
  return std::min(*ours, *theirs);
}

//------------------------------------------------------------------------------
// TS 24.581 clauses 6.2.4.3.2 step 2a and 6.2.5.3.3 step 1a: the Transmission Priority / Reception Priority value of a
// request, "if a different priority than the normal priority is required ... not higher than negotiated": the
// requested (configured) priority capped by the negotiated one; none (the field left out, the default priority of
// clauses 9.2.3.2 and 9.2.3.19) when the default is requested or nothing above it was negotiated.
inline std::optional<std::uint8_t> request_priority(unsigned requested, std::optional<std::uint8_t> negotiated) {
  if (requested == 0 || !negotiated || *negotiated == 0) return std::nullopt;
  return static_cast<std::uint8_t>(std::min<unsigned>(requested, *negotiated));
}

//------------------------------------------------------------------------------
// TS 24.282 table 15.2.24-2 and table 15.2.24-3: an Extended application ID given as text is sent with content type
// URI when it is one (RFC 3986 section 3.1: a scheme, ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ), then ":"), else
// with content type TEXT.
inline bool extended_application_is_uri(std::string_view id) {
  const auto colon = id.find(':');
  if (colon == std::string_view::npos || colon == 0 || !std::isalpha(static_cast<unsigned char>(id[0]))) return false;
  for (std::size_t index = 1; index < colon; ++index) {
    const auto c = static_cast<unsigned char>(id[index]);
    if (!std::isalnum(c) && c != '+' && c != '-' && c != '.') return false;
  }
  return true;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 15.2.13: binary Payload data given as hexadecimal text ("0a1b..."), and the reverse.
inline std::string hex_bytes(std::string_view text) {
  if (text.size() % 2) throw std::invalid_argument("hex data has an odd number of digits");
  const auto digit = [](char c) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) throw std::invalid_argument("not a hex digit");
    return std::isdigit(static_cast<unsigned char>(c)) ? c - '0' : std::tolower(static_cast<unsigned char>(c)) - 'a' + 10;
  };
  std::string out;
  for (std::size_t at = 0; at < text.size(); at += 2) out += static_cast<char>(digit(text[at]) * 16 + digit(text[at + 1]));
  return out;
}

inline std::string hex_text(std::string_view data) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string out;
  for (const auto c : data) {
    out += digits[static_cast<unsigned char>(c) >> 4];
    out += digits[static_cast<unsigned char>(c) & 15];
  }
  return out;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 15.2.13: a LOCATION payload, 3 octets of latitude and 3 of longitude coded as in TS 23.032 clause
// 6.1: the sign bit (south) and N with N <= 2^23 |lat| / 90 < N + 1; the longitude in 2's complement, N <= 2^24 lon /
// 360 < N + 1. The text is "<latitude>,<longitude>" in degrees.
inline std::string location_payload(std::string_view text) {
  const auto comma = text.find(',');
  if (comma == std::string_view::npos) throw std::invalid_argument("location is <latitude>,<longitude>");
  const double lat = std::stod(std::string(text.substr(0, comma))), lon = std::stod(std::string(text.substr(comma + 1)));
  if (lat < -90 || lat > 90 || lon < -180 || lon >= 180) throw std::invalid_argument("location out of range");
  auto n = static_cast<std::uint32_t>(std::min(std::floor(std::fabs(lat) / 90.0 * 8388608.0), 8388607.0));
  if (lat < 0) n |= 0x800000u;
  const auto m = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::floor(lon / 360.0 * 16777216.0))) & 0xFFFFFFu;
  return std::string{static_cast<char>(n >> 16), static_cast<char>((n >> 8) & 0xFF), static_cast<char>(n & 0xFF),
                     static_cast<char>(m >> 16), static_cast<char>((m >> 8) & 0xFF), static_cast<char>(m & 0xFF)};
}

//------------------------------------------------------------------------------
// TS 24.282 annex D.1: an element added to the <anyExt> of the <mcdata-Params> of an application/vnd.3gpp.mcdata-info+xml
// body (e.g. <pre-established-session-ind>, TS 24.282 clause 18.3.2.1 step 9): into the existing <anyExt>, or in a new
// one closing <mcdata-Params>. Throws when the body has no <mcdata-Params>.
inline std::string mcdata_info_with_any_ext(std::string xml, std::string_view element) {
  const auto params_end = xml.find("</mcdata-Params>");
  if (params_end == std::string::npos) throw std::invalid_argument("MCData-Info without <mcdata-Params>");
  const auto ext_end = xml.rfind("</anyExt>", params_end);
  const auto ext_open = xml.rfind("<anyExt>", params_end);
  if (ext_end != std::string::npos && ext_open != std::string::npos && ext_open < ext_end)
    xml.insert(ext_end, element);
  else
    xml.insert(params_end, "<anyExt>" + std::string(element) + "</anyExt>");
  return xml;
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 9.2.5.2.1.1, 9.2.5.3.1.1, 9.2.5.4.1.1 and 9.2.5.4.1.2: the <mcdata-communication-state> of the
// participating function's re-INVITE within a pre-established session ("establish-request", "establish-success",
// "establish-fail", "terminate-request", "terminated"), white space trimmed; empty when there is none. TS 37.579-7
// writes the state "terminate request" (tables 6.1.14.3.3-11 and others): read as "terminate-request".
inline std::string mcdata_communication_state(std::string_view info_xml) {
  auto value = std::string(xml_element_content(info_xml, "mcdata-communication-state"));
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  value = value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
  if (value == "terminate request") value = "terminate-request";
  return value;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 13.2.4.5.2.2 3)a): the <mcdata-controller-psi> of an FD HTTP TERMINATION message. An EXTENSION
// REQUEST FOR COMM OVER HTTP "shall set" it to the controlling function's PSI, stored from the server's intent to
// release (clause 13.2.4.5.2.1 2)a)iii)). With none stored (the user asks before, or without, the intent, or the intent
// had no <mcdata-controller-psi>) the element is still mandatory: the only MCData server PSI the client knows is the one
// the MESSAGE goes to (clause 13.2.4.5.2.2 4)). Any other termination type carries none (empty).
inline std::string extension_controller_psi(bool extension_request, std::string_view stored,
                                            std::string_view mcdata_psi) {
  if (!extension_request) return {};
  return std::string(stored.empty() ? mcdata_psi : stored);
}

//------------------------------------------------------------------------------
// The MCData priority states of TS 24.282 annex G.4 as numbers (the n of "MDEG n: ..."); mdpea the MCData private
// emergency alert state of annex G.4.12.
struct McdataPriorityStates {
  int mdeg = 1, mdegc = 1, mdea = 1, mdig = 1, mdigc = 1, mdepc = 1, mdepp = 1, mdpea = 1;
};

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.8.1.16: the participating function's re-INVITE within the pre-established session targeted by
// the REFER of an emergency or imminent peril group communication, with the <emergency-ind>, <imminentperil-ind> and
// <alert-ind> it carries (empty: absent):
//   1) MDEGC 2: a) no <emergency-ind>, or "true", and no <imminentperil-ind>: i) MDEG 2, ii) MDEGC 3; b) MDEA 2:
//      <alert-ind> "true" or absent: MDEA 3, "false": MDEA 1;
//   2) MDIGC 2: a) <imminentperil-ind> "true" or absent: i) MDIGC 3, ii) MDIG 2; b) "false" with <emergency-ind" "true":
//      MDEG 2. The clause leaves MDIGC and MDIG as they were in b); the request was denied (the NOTE), so they go back
//      to "MDIGC 1" and (from "MDIG 4: confirm-pending") "MDIG 1", as clause 6.2.8.1.13 3) has for the same correction
//      by SIP INFO.
inline McdataPriorityStates pre_group_priority_granted(McdataPriorityStates s, std::optional<bool> emergency,
                                                       std::optional<bool> imminent, std::optional<bool> alert) {
  if (s.mdegc == 2) {
    if (emergency != false && !imminent.has_value()) {
      s.mdeg = 2;
      s.mdegc = 3;
    }
    if (s.mdea == 2) s.mdea = alert == false ? 1 : 3;
  }
  if (s.mdigc == 2) {
    if (imminent != false) {
      s.mdigc = 3;
      s.mdig = 2;
    } else if (emergency == true) {
      s.mdeg = 2;
      s.mdigc = 1;
      if (s.mdig == 4) s.mdig = 1;
    }
  }
  return s;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.5.2.1.1, re-INVITE 3)a): the grant of an emergency one-to-one communication over the
// pre-established session, with the <alert-ind> of the re-INVITE (empty: absent): MDEPC 2 or 3: i) MDEPP 2, ii) MDEPC
// 3, iii) MDPEA 2 (the REFER carried an emergency alert, clause 6.2.8.3.2 3)): A) <alert-ind> "true" or absent: MDPEA
// 3, B) "false": MDPEA 1.
inline McdataPriorityStates pre_private_priority_granted(McdataPriorityStates s,
                                                         std::optional<bool> alert = std::nullopt) {
  if (s.mdepc == 2 || s.mdepc == 3) {
    s.mdepp = 2;
    s.mdepc = 3;
    if (s.mdpea == 2) s.mdpea = alert == false ? 1 : 3;
  }
  return s;
}

//------------------------------------------------------------------------------
// The priority states on the release of a communication:
//   TS 24.282 clause 6.2.8.1.17 (group): 1) MDEGC 2: a) MDEGC 1, b) the "confirm-pending" emergency group state back
//     to "MDEG 1" (the clause writes "MDEG 3: confirm-pending"; MDEG 3 is "cancel-pending", annex G.4.4: read as MDEG
//     4), c) MDEA 2 -> MDEA 1; 2) MDIGC 2: a) MDIG 4 -> MDIG 1, b) MDIGC 1.
//   TS 24.282 clause 6.2.8.1.18 (one-to-one): 1) MDEPC 2: a) MDEPC 1, b) MDEPP 3 -> MDEPP 1, c) MDPEA 2 -> MDPEA 1.
// Beyond the clauses, a granted communication's states (MDEGC 3, MDIGC 3, MDEPC 3) return to "capable" (the next
// communication is a new request) and MDEPP, the state "of the private communication" (annex G.4.10), to 1; the
// in-progress states of the group (MDEG 2, MDIG 2) last until cancelled.
inline McdataPriorityStates priority_released(McdataPriorityStates s) {
  if (s.mdegc == 2) {
    if (s.mdeg == 4) s.mdeg = 1;
    if (s.mdea == 2) s.mdea = 1;
  }
  if (s.mdigc == 2 && s.mdig == 4) s.mdig = 1;
  if (s.mdepc == 2) {
    if (s.mdepp == 3) s.mdepp = 1;
    if (s.mdpea == 2) s.mdpea = 1;
  }
  s.mdegc = s.mdigc = s.mdepc = s.mdepp = 1;
  if (s.mdeg == 4) s.mdeg = 1;
  if (s.mdig == 4) s.mdig = 1;
  return s;
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 18.3.2.1 step 1 and 18.3.1.1 with RFC 8839 sections 5.1 and 5.4 and RFC 6544 section 4.5: the ICE
// attributes of the "m=message" section of the pre-established session's SDP offer: the client's credentials and its
// one host candidate, the passive TCP candidate of its MSRP listener (the MCData UE gathers candidates only on the
// interface it obtains MCData service on, the clause's NOTE). Each line ends with CRLF.
inline std::string msrp_ice_attributes(std::string_view ufrag, std::string_view password, std::string_view address,
                                       std::uint16_t port) {
  // RFC 8445 section 5.1.2.1: priority = 2^24 * type preference (126, host) + 2^8 * local preference + (256 -
  // component ID); RFC 6544 section 4.2: the local preference of a passive TCP host candidate, 2^13 * direction
  // preference (4 for passive among host candidates) + other preference (8191).
  constexpr std::uint32_t priority = (126u << 24) | (((4u << 13) | 8191u) << 8) | (256u - 1u);
  std::string out = "a=ice-ufrag:" + std::string(ufrag) + "\r\na=ice-pwd:" + std::string(password) + "\r\n";
  out += "a=candidate:1 1 TCP " + std::to_string(priority) + " " + std::string(address) + " " + std::to_string(port) +
         " typ host tcptype passive\r\n";
  return out;
}

//------------------------------------------------------------------------------
// TS 24.379 annex G.5: whether this client's own MCPTT emergency alert stays initiated ("MEA 3") after the server's
// "SIP MESSAGE request for emergency notification" (clause 12.1.1.3) or an INFO of clause 6.2.8.1.13, whose alert
// originator is origin (<originated-by>, else <mcptt-calling-user-id>). The MEA state is internal to the client and
// entered by its own requests only (clauses 12.1.1.1, 6.2.8.1.1 3)): a notice of an alert in progress (<alert-ind>
// "true", 12.1.1.3 1)) is only shown, even when its originator is this user's MCPTT ID (an alert of another client of
// the same user, or one the server kept from before a restart, clauses 9.2.2.3.3 14) and 12.1.3.4); it never sets the
// alert state nor, with it, the MCPTT emergency state (annex G.1: set by the user's own alert or emergency call). A
// cancellation naming this user (12.1.1.3 2) b): <alert-ind> "false", <originated-by> this MCPTT ID; or the receipt of
// its own cancel) sets "MEA 1: no-alert".
inline bool own_alert_after_notice(bool own_alert, std::optional<bool> alert, std::optional<bool> emergency,
                                   std::string_view origin, std::string_view me) {
  if (alert == false && emergency != true && !origin.empty() && origin == me) return false;
  return own_alert;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.3 2) and annex G.1 / G.5: what a "SIP MESSAGE request for emergency notification" (or an
// INFO of clause 6.2.8.1.13) does to this client's own emergency alert and to its MCPTT emergency state.
//   own_alert          the alert stays "MEA 3: emergency-alert-initiated" (own_alert_after_notice), or goes to
//                      "MEA 1: no-alert";
//   clear_emergency    the MCPTT emergency state is cleared (annex G.1, state-clearing events "MCPTT emergency alert
//                      cancelled (by initiator)" / "(by authorised-user)");
//   cancelled_by_other the user's own outstanding alert was cancelled by another, authorised, user (12.1.1.3 2) and
//                      its NOTE 2: "the MCPTT emergency alert of the recipient, as determined by the contents of the
//                      <originated-by> element"), which the user is to be shown (12.1.1.3 2) a)).
// A cancellation (<alert-ind> "false") whose <originated-by> is this user's MCPTT ID sets "MEA 1: no-alert"
// (12.1.1.3 2) b)), whatever <emergency-ind> says (its "false" only adds the group's MEG 1 / MEGC 1, 2) c)). When it is
// not the receipt of this client's own cancel (<alert-ind-rcvd>, clause 12.1.1.2, which clears the state itself, 1) b))
// and this client's alert was outstanding, the alert was cancelled by an authorised user: annex G.1 clears the MCPTT
// emergency state. Another user's alert (<originated-by> another MCPTT ID) leaves this user's alert and state alone;
// without <originated-by> the rule of own_alert_after_notice applies and the MCPTT emergency state is cleared only by
// the receipt of this client's own cancel (12.1.1.2 1) b)).
struct AlertNoticeEffect {
  bool own_alert = false;
  bool clear_emergency = false;
  bool cancelled_by_other = false;
};
inline AlertNoticeEffect alert_notice_effect(bool own_alert, std::optional<bool> alert, std::optional<bool> emergency,
                                             bool receipt, std::string_view originated_by,
                                             std::string_view calling_user, std::string_view me) {
  if (alert != false)
    return {own_alert_after_notice(own_alert, alert, emergency, originated_by.empty() ? calling_user : originated_by, me),
            false, false};
  if (originated_by.empty()) {
    const bool kept = own_alert_after_notice(own_alert, alert, emergency, calling_user, me);
    return {kept, receipt && own_alert && !kept, false};
  }
  if (me.empty() || originated_by != me) return {own_alert, false, false};
  return {false, own_alert, own_alert && !receipt};
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.1 1) with NOTE 1 of clause 6.2.8.1.1: a prearranged group call is an emergency group
// call when the user requests one, or when the MCPTT emergency state is set by this user's own outstanding emergency
// alert (annex G.5: "MEA 2"/"MEA 3", the MCPTT emergency state is set). Otherwise an imminent peril request goes on
// with clause 6.2.8.1.9 (<imminentperil-ind> "true", 10.1.1.2.1.1 2)).
inline bool group_call_emergency(bool emergency_requested, bool chat, bool own_alert) {
  return emergency_requested || (!chat && own_alert);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1 (first paragraph; clause 17.2.5.2.1 follows it): an ad hoc group call over the
// pre-established session only when the MCPTT service configuration document has <allow-adhoc-group-call-support>
// "true" in the <adhoc-group-call> of the <anyExt> of <on-network> (`supported`: its value, false when the element is
// absent, TS 24.484 clause 8.4.2.1; nullopt when the document has not been read, which shows no support either).
// `setting` is mcptt.adhoc_support: "service-config" (the default) applies the rule; "assume" is a lab aid that
// takes ad hoc group calls as supported whatever the document says, for a configuration management server that does
// not write the element in the MCPTT service configuration; not for operational use.
inline bool adhoc_service_allows(std::optional<bool> supported, std::string_view setting) {
  return setting == "assume" || supported.value_or(false);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1 (2xx steps 1 and 2; clause 17.2.5.2.1 follows it): the ad hoc group call this client set
// up over the pre-established session is keyed with the security related information of the <preconfigured-group-id>
// of the REFER's 2xx, and it is in use from its Connect (TS 24.380 clause 9.2.2). The participating function sends the
// Connect first (clause 17.3.2.2.1, 2xx steps 1 "interact with the media plane", then 2 and 3 the 200 (OK)), so the
// call's end-to-end security can be judged only once both have arrived, in either order. Each function records one
// arrival and says whether the call's security is to be checked now (true once, when the second one arrives).
struct AdhocPreSessionSetup {
  bool connected = false; // the Connect of the call (TS 24.380 clause 9.2.2.3.5)
  bool answered = false;  // the REFER's 2xx (TS 24.379 clause 17.2.2.2.1)
};
inline bool adhoc_setup_connected(AdhocPreSessionSetup &setup) {
  const bool due = !setup.connected && setup.answered;
  setup.connected = true;
  return due;
}
inline bool adhoc_setup_answered(AdhocPreSessionSetup &setup) {
  const bool due = !setup.answered && setup.connected;
  setup.answered = true;
  return due;
}

//------------------------------------------------------------------------------
// The MCPTT priority ad hoc group call states of TS 24.379 annex G.14 to G.18 as numbers (the n of "MEAGC n: ..."):
// MEAGC (emergency ad hoc group call: 1 emergency-gc-capable, 2 emergency-call-requested, 3 emergency-call-granted),
// MEAG (emergency ad hoc group: 1 no-emergency, 2 in-progress, 3 cancel-pending, 4 confirm-pending), MIAGC (imminent
// peril ad hoc group call: 1 imminent-peril-gc-capable, 2 imminent-peril-call-requested, 3 imminent-peril-call-granted)
// and MIAG (imminent peril ad hoc group: 1 no-imminent-peril, 2 in-progress, 3 cancel-pending, 4 confirm-pending).
struct AdhocPriorityStates {
  int meagc = 1, meag = 1, miagc = 1, miag = 1;
  bool operator==(const AdhocPriorityStates &) const = default;
};

//------------------------------------------------------------------------------
// The request of a priority ad hoc group call ("emergency" or "imminent"; anything else leaves the states):
//   TS 24.379 clause 6.2.8.1.21: 3) MEAGC 2, 4) MEAG 4;
//   TS 24.379 clause 6.2.8.1.25 1) (when MIAGC 1 and MEAG 1): b) MIAGC 2, c) MIAG 4.
// The ad hoc group is new with each call, so the preconditions of clause 6.2.8.1.25 1) hold at the call's start.
inline AdhocPriorityStates adhoc_priority_requested(AdhocPriorityStates s, std::string_view priority) {
  if (priority == "emergency") {
    s.meagc = 2;
    s.meag = 4;
  } else if (priority == "imminent" && s.miagc == 1 && s.meag == 1) {
    s.miagc = 2;
    s.miag = 4;
  }
  return s;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.22 (a 2xx to the request of an on-demand priority ad hoc group call): 1) MEAGC 2: a) MEAG 2,
// b) MEAGC 3, c) MIAGC 1 and MIAG 1; 2) MIAGC 2: a) MIAGC 3, b) MIAG 2.
inline AdhocPriorityStates adhoc_priority_granted(AdhocPriorityStates s) {
  if (s.meagc == 2) {
    s.meag = 2;
    s.meagc = 3;
    s.miagc = s.miag = 1;
  } else if (s.miagc == 2) {
    s.miagc = 3;
    s.miag = 2;
  }
  return s;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.23 (a 4xx, 5xx or 6xx to the request of a priority ad hoc group call): 1) MEAGC 2: a)
// MEAGC 1, b) MEAG 4 -> MEAG 1; 2) MIAGC 2: a) the confirm-pending MIAG -> MIAG 1 (the clause writes "MIAG 1:
// confirm-pending"; confirm-pending is MIAG 4, annex G.18), b) MIAGC 1.
inline AdhocPriorityStates adhoc_priority_refused(AdhocPriorityStates s) {
  if (s.meagc == 2) {
    s.meagc = 1;
    if (s.meag == 4) s.meag = 1;
  } else if (s.miagc == 2) {
    if (s.miag == 4) s.miag = 1;
    s.miagc = 1;
  }
  return s;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.26: a re-INVITE within the pre-established session targeted by the REFER of an emergency or
// imminent peril ad hoc group call, with the <adhoc-emergency-ind> and <imminentperil-ind> of its MCPTT-Info (empty:
// absent):
//   1) MEAGC 2: a) no <adhoc-emergency-ind>, or "true", and no <imminentperil-ind>: i) MEAG 2 (if not already),
//      ii) MEAGC 3;
//   2) MIAGC 2: a) <imminentperil-ind> "true" or absent: i) MIAGC 3, ii) MIAG 2; or b) <imminentperil-ind> "false" with
//      <adhoc-emergency-ind> "true": MEAG 2. In b) the request was denied (the NOTE: the user takes part at the
//      emergency level), and the clause leaves MIAGC and MIAG as they were; they go back to "MIAGC 1" and (from
//      "MIAG 4: confirm-pending") "MIAG 1" here, as a refusal does (clause 6.2.8.1.23 2)), so that the release
//      (clause 6.2.8.1.27) and a later request (clause 6.2.8.1.25 1)) find them as after a refusal.
inline AdhocPriorityStates adhoc_pre_priority_reinvite(AdhocPriorityStates s, std::optional<bool> adhoc_emergency,
                                                       std::optional<bool> imminent) {
  if (s.meagc == 2) {
    if (adhoc_emergency != false && !imminent.has_value()) {
      s.meag = 2;
      s.meagc = 3;
    }
  }
  if (s.miagc == 2) {
    if (imminent != false) {
      s.miagc = 3;
      s.miag = 2;
    } else if (adhoc_emergency == true) {
      s.meag = 2;
      s.miagc = 1;
      if (s.miag == 4) s.miag = 1;
    }
  }
  return s;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.1.27 (the release of a priority ad hoc group call in progress or being established):
//   1) MEAGC 2: a) MEAGC 1, b) the confirm-pending MEAG -> MEAG 1 (the clause writes "MEAG 3: confirm-pending";
//      confirm-pending is MEAG 4, annex G.15);
//   2) MIAGC 2: a) MIAGC 1, b) the confirm-pending MIAG (written "MIAG 3"; MIAG 4, annex G.18) -> MIAG 1;
//   3) the granted emergency call (written "MEAGC 2: emergency-call-granted"; granted is MEAGC 3, annex G.14): a) MEAG 1,
//      b) MEAGC 1;
//   4) the granted imminent peril call (written "MIAGC 2: imminent peril-call-granted"; MIAGC 3, annex G.17): a) MIAG 1,
//      b) MIAGC 1.
inline AdhocPriorityStates adhoc_priority_released(AdhocPriorityStates s) {
  if (s.meagc == 2) {
    s.meagc = 1;
    if (s.meag == 4) s.meag = 1;
  }
  if (s.miagc == 2) {
    s.miagc = 1;
    if (s.miag == 4) s.miag = 1;
  }
  if (s.meagc == 3) s.meag = s.meagc = 1;
  if (s.miagc == 3) s.miag = s.miagc = 1;
  return s;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1, re-INVITE steps 1) and 2): a re-INVITE within the pre-established session targeted by
// this client's REFER for an ad hoc group call ("emergency", "imminent" or "normal": `priority`), with the
// <adhoc-emergency-ind> and <imminentperil-ind> of its MCPTT-Info (nullopt: absent) and its Resource-Priority header
// field (empty: none):
//   1) for an emergency or imminent peril request, clause 6.2.8.1.26 (adhoc_pre_priority_reinvite); the call's level
//      becomes "emergency" when the imminent peril request was denied with the group in an emergency (clause
//      6.2.8.1.26 2) b) and its NOTE: the user takes part at the emergency level);
//   2) the Resource-Priority checked for: `resource_priority` is the value found (nullopt: none); what the UE does with
//      it is outside the specification (TS 24.229).
struct AdhocPriorityReinvite {
  AdhocPriorityStates states;
  std::string priority;
  std::optional<std::string> resource_priority;
};
inline AdhocPriorityReinvite adhoc_priority_reinvite(AdhocPriorityStates s, std::string_view priority,
                                                     std::optional<bool> adhoc_emergency, std::optional<bool> imminent,
                                                     std::string_view resource_priority) {
  AdhocPriorityReinvite out{s, std::string(priority), std::nullopt};
  if (priority != "normal") {
    out.states = adhoc_pre_priority_reinvite(s, adhoc_emergency, imminent);
    if (priority == "imminent" && out.states.miagc == 1 && out.states.meag == 2) out.priority = "emergency";
  }
  if (!resource_priority.empty()) out.resource_priority = std::string(resource_priority);
  return out;
}

//------------------------------------------------------------------------------
// The MCPTT emergency private call states of this client as numbers (the n of "MEPC n: ..."): MEPC (annex G.11: 1
// emergency-pc-capable, 2 emergency-pc-requested, 3 emergency-pc-granted), MEPP (annex G.10, the state of the private
// call: 1 no-emergency, 2 in-progress, 3 cancel-pending, 4 confirm-pending) and MPEA (annex G.12: 1 no-alert, 2
// emergency-alert-confirm-pending, 3 emergency-alert-initiated, 4 emergency-alert-cancel-pending).
struct PrivatePriorityStates {
  int mepc = 1, mepp = 1, mpea = 1;
  bool operator==(const PrivatePriorityStates &) const = default;
};

//------------------------------------------------------------------------------
// The private call's priority states when its MCPTT session is released (by either side, on demand or within the
// pre-established session, TS 24.380 clause 9.2.2):
//   TS 24.379 clause 6.2.8.1.18 1) (MEPC 2, the emergency private call being established): a) MEPC 1, b) MEPP 4 ->
//   MEPP 1, c) MPEA 2 -> MPEA 1.
// Beyond the clause, the end of the call: MEPC 1 (annex G.11: no emergency private call it originated), MEPP 1 (the
// state of the private call, annex G.10, which has ended) and MPEA 1 (annex G.12: an alert targeted to a user ends with
// the "end of call (if system policy)"; the policy of this client).
inline PrivatePriorityStates private_priority_released(PrivatePriorityStates s) {
  if (s.mepc == 2) {
    s.mepc = 1;
    if (s.mepp == 4) s.mepp = 1;
    if (s.mpea == 2) s.mpea = 1;
  }
  s.mepc = s.mepp = s.mpea = 1; // the end of the call
  return s;
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 11.1.6.2.1.3, 11.1.6.2.1.4 (on-demand) and 11.1.6.2.2.5 (the release by the media plane that keeps
// the pre-established session): the end of the ambient listening call whose dialog (for a call over the session, its
// "pre-call-..." identifier) is `dialog`. Returns the cached data of that call, cleared from `cache` (11.1.6.2.2.5 3):
// a) the ambient listening client role and b) the ambient listening type), or nullopt when the dialog is not the
// ambient listening call's. Cache: a type with `dialog`, `type` and `role` members (Client::AmbientCall).
template <class Cache> std::optional<Cache> ambient_call_ended(std::optional<Cache> &cache, std::string_view dialog) {
  if (!cache || cache->dialog != dialog) return std::nullopt;
  return std::exchange(cache, std::nullopt);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.2.5 1), 2) (and clauses 11.1.6.2.1.3, 11.1.6.2.1.4): whether the user may be told that the
// ambient listening call has ended: never for the "listened-to MCPTT user", may for the "listening MCPTT user".
inline bool ambient_end_indicated(std::string_view role) { return role == "listening"; }

//------------------------------------------------------------------------------
// The names of the priority ad hoc group call states (TS 24.379 annex G.14 to G.18), for the status file.
inline std::string meagc_name(int n) {
  return n == 3 ? "MEAGC 3: emergency-call-granted" : n == 2 ? "MEAGC 2: emergency-call-requested"
                                                             : "MEAGC 1: emergency-gc-capable";
}
inline std::string meag_name(int n) {
  return n == 4 ? "MEAG 4: confirm-pending" : n == 3 ? "MEAG 3: cancel-pending" : n == 2 ? "MEAG 2: in-progress"
                                                                                         : "MEAG 1: no-emergency";
}
inline std::string miagc_name(int n) {
  return n == 3 ? "MIAGC 3: imminent-peril-call-granted" : n == 2 ? "MIAGC 2: imminent-peril-call-requested"
                                                                  : "MIAGC 1: imminent-peril-gc-capable";
}
inline std::string miag_name(int n) {
  return n == 4 ? "MIAG 4: confirm-pending" : n == 3 ? "MIAG 3: cancel-pending" : n == 2 ? "MIAG 2: in-progress"
                                                                                         : "MIAG 1: no-imminent-peril";
}

//------------------------------------------------------------------------------
// What the client does with a SIP INFO request of TS 24.379 clause 11.1.6.2.2.4.
struct AmbientReleaseInfo {
  int status = 200;         // 3) the SIP 200 (OK) response
  bool indicate = false;    // 2) the listening user is told the ambient listening call is being terminated
  bool keep_reason = false; // the call's <release-reason>, for its end (4): clause 11.1.6.2.2.5)
};

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.2.4: a SIP INFO request in the dialog of the pre-established session "containing an
// application/vnd.3gpp.mcptt-info+xml MIME body containing a <release-reason> element" (sent by the participating
// function, clause 11.1.6.3.2.3, with the g.3gpp.mcptt-info package of annex J.2): nothing (std::nullopt, the INFO is
// not of this clause) for another Info-Package or no <release-reason>. role is the cached ambient listening client
// role of the ambient listening call over the session ("listening" or "listened-to"), empty without one:
//   1) "listened-to MCPTT user": no indication that the call is being terminated;
//   2) "listening MCPTT user": an indication to the user that it is being terminated (a "should");
//   3) the SIP 200 (OK) response, whatever the role;
//   4) clause 11.1.6.2.2.5 follows on the media plane's release of the call (TS 24.380 clause 9.2, the Disconnect):
//      the reason is kept for it when an ambient call is over the session.
inline std::optional<AmbientReleaseInfo> ambient_release_info(std::string_view info_package,
                                                              std::string_view release_reason, std::string_view role) {
  if (info_package != "g.3gpp.mcptt-info" || release_reason.empty()) return std::nullopt;
  AmbientReleaseInfo outcome;
  outcome.indicate = role == "listening";
  outcome.keep_reason = role == "listening" || role == "listened-to";
  return outcome;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 21.2.2.1 (OMA NMS clauses 5.3.2.12 to 5.3.2.15 and 6.8): the SelectionCriteria of an object search
// as the words of "mcdata-msgstore search" give it:
//   <name>=<value>           an Attribute criterion (an exact match, e.g. From=<MCData ID>, Conversation-Id=<id>)
//   flag=<flag>              a Flag criterion: the flag is set;   noflag=<flag>: it is not
//   since=<time> before=<time>  one Date criterion, minDate (inclusive) and/or maxDate (exclusive), xsd:dateTimeStamp
//   text=<string>            AllTextAttributes;   word=<word>: WholeWord;   file=<name>: FileName
//   or | not                 the operator of the criteria (And otherwise)
//   scope=<folder> [flat]    the search scope, without its subfolders with "flat" (nonRecursiveScope)
//   sort=date|<attribute>[:asc|:desc]   a sort criterion (descending by default)
//   max=<n> cursor=<cursor>  the size of a batch and the cursor of the previous one
struct StoreSearch {
  struct Criterion {
    std::string type, name, value;
  };
  struct Sort {
    std::string type, name, order;
  };
  std::vector<Criterion> criteria;
  std::string logical = "And";
  std::vector<Sort> sort;
  std::string scope, cursor;
  bool non_recursive = false;
  unsigned max_entries = 0;
};

inline StoreSearch store_search(const std::vector<std::string> &words) {
  StoreSearch search;
  std::string since, before;
  for (const auto &word : words) {
    if (word == "or" || word == "not") {
      search.logical = word == "or" ? "Or" : "Not";
      continue;
    }
    if (word == "flat") {
      search.non_recursive = true;
      continue;
    }
    const auto eq = word.find('=');
    if (eq == std::string::npos || eq == 0)
      throw std::invalid_argument("search criterion is name=value, flag=<flag>, or, not or flat");
    const auto key = word.substr(0, eq), value = word.substr(eq + 1);
    if (key == "flag" || key == "noflag")
      search.criteria.push_back({"Flag", value, key == "flag" ? "true" : "false"});
    else if (key == "since")
      since = value;
    else if (key == "before")
      before = value;
    else if (key == "text")
      search.criteria.push_back({"AllTextAttributes", {}, value});
    else if (key == "word")
      search.criteria.push_back({"WholeWord", {}, value});
    else if (key == "file")
      search.criteria.push_back({"FileName", {}, value});
    else if (key == "scope")
      search.scope = value;
    else if (key == "cursor")
      search.cursor = value;
    else if (key == "max") {
      if (value.empty() || value.size() > 6 || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("max=<number of entries>");
      search.max_entries = static_cast<unsigned>(std::stoul(value));
    } else if (key == "sort") {
      const auto colon = value.rfind(':');
      const auto suffix = colon == std::string::npos ? std::string{} : value.substr(colon + 1);
      const bool ordered = suffix == "asc" || suffix == "desc";
      const auto name = ordered ? value.substr(0, colon) : value;
      if (name.empty()) throw std::invalid_argument("sort=date|<attribute>[:asc|:desc]");
      search.sort.push_back({name == "date" ? "Date" : "Attribute", name == "date" ? std::string{} : name,
                             suffix == "asc" ? "Ascending" : "Descending"});
    } else {
      search.criteria.push_back({"Attribute", key, value});
    }
  }
  if (!since.empty() || !before.empty()) {
    // OMA NMS clause 6.8: "minDate={minDate}&maxDate={maxDate}", either alone too.
    std::string range = since.empty() ? std::string{} : "minDate=" + since;
    if (!before.empty()) range += (range.empty() ? "" : "&") + ("maxDate=" + before);
    search.criteria.push_back({"Date", {}, range});
  }
  return search;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 21.2.18.1 step 1 c) (OMA NMS clause 6.14.3): the query string of "mcdata-msgstore folder <id>
// [subfolders|objects|all] [max=<n>] [cursor=<cursor>] [counts]": listFilter (All by default: without it the store
// lists neither the subfolders nor the objects), path=Yes, the batch and its cursor (already percent-encoded by the
// caller), and with "counts" the computed attributes of OMA NMS Appendix J.
inline std::string store_folder_query(const std::vector<std::string> &words, const std::string &encoded_cursor = {}) {
  std::string filter = "All", query;
  for (const auto &word : words) {
    if (word == "subfolders" || word == "objects" || word == "all")
      filter = word == "subfolders" ? "Subfolders" : word == "objects" ? "Objects" : "All";
    else if (word.starts_with("max=") && word.size() > 4 && word.size() < 11 &&
             word.find_first_not_of("0123456789", 4) == std::string::npos)
      query += "&maxEntries=" + word.substr(4);
    else if (word == "counts")
      for (const auto *name : {"MsgCount", "UnreadMsgCount", "SubtreeMsgCount", "SubtreeUnreadMsgCount", "SubtreeSize"})
        query += std::string("&attrFilter=") + name;
    else if (!word.starts_with("cursor="))
      throw std::invalid_argument("folder <id> [subfolders|objects|all] [max=<n>] [cursor=<cursor>] [counts]");
  }
  if (!encoded_cursor.empty()) query += "&fromCursor=" + encoded_cursor;
  return "?listFilter=" + filter + "&path=Yes" + query;
}

} // namespace mcx::client_rules
