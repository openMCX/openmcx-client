//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of src/client/core/client_rules.hpp: the rules of the MC client that need no client state.
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19),
// TS 33.180 V19.4.0 (Rel-19), TS 24.484 V19.6.0 (Rel-19), RFC 3261, RFC 3903, RFC 3986, RFC 6749.

#include "client_rules.hpp"

#include <cstdio>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

int failures = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
void check(bool ok, const char *what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what);
}

//------------------------------------------------------------------------------
// TS 24.379 annex F.1.2 (<user-requested-priority>, xs:nonNegativeInteger) and clauses 10.1.1.2.1.1 14) f), 17.2.2.2.1
// 12) c) ii) and the like ("the user provided value"): the value of the "app-priority" command.
void test_application_priority() {
  using mcx::client_rules::application_priority;
  check(application_priority("0") == 0u, "app-priority 0");
  check(application_priority("15") == 15u, "app-priority 15");
  check(application_priority("999999999") == 999999999u, "app-priority, nine digits");
  check(!application_priority("none"), "app-priority none: no request");
  for (const char *bad : {"", "-1", "+3", "1.5", "x", "1234567890", " 3"}) {
    bool thrown = false;
    try {
      (void)application_priority(bad);
    } catch (const std::invalid_argument &) {
      thrown = true;
    }
    check(thrown, "app-priority: not a non-negative integer of at most nine digits, refused");
  }
}

//------------------------------------------------------------------------------
// The part of an SDS or FD NOTIFICATION message the notifier rule reads.
struct Notice {
  std::optional<std::string> sender;
};

//------------------------------------------------------------------------------
// TS 24.282 clauses 15.1.5, 15.1.6 and 12.2.3 step 15c: the notifier of disposition notifications.
void test_notifiers() {
  using mcx::client_rules::notifiers;
  const std::vector<Notice> single{{std::nullopt}};
  check(notifiers(single, "alice", "") == std::vector<std::string>{"alice"}, "a single notice names the calling user");
  check(!notifiers(single, "", ""), "a single notice without calling user or Sender IE is refused");
  check(notifiers(std::vector<Notice>{{"bob"}}, "", "") == std::vector<std::string>{"bob"},
        "a single notice without calling user names its Sender IE");
  const std::vector<Notice> aggregated{{"bob"}, {"carol"}};
  check(notifiers(aggregated, "alice", "group") == std::vector<std::string>{"bob", "carol"},
        "an aggregated notification names each Sender IE, not the calling user");
  check(!notifiers(aggregated, "alice", ""), "an aggregated notification not from a group is refused");
  // The crash of the finding: aggregated, calling user present, one Sender IE missing.
  check(!notifiers(std::vector<Notice>{{"bob"}, {std::nullopt}}, "alice", "group"),
        "an aggregated notification with a notice without Sender IE is refused");
  check(!notifiers(std::vector<Notice>{{"bob"}, {""}}, "", "group"), "an empty Sender IE is refused");
}

//------------------------------------------------------------------------------
// RFC 3261 section 20.43 with TS 24.379 clause 4.4.1: the MC warning codes of a Warning header field.
void test_has_warning() {
  using mcx::client_rules::has_warning;
  check(has_warning("399 mcdata \"149 SIP INFO request pending\"", 149), "149 in a 399 warn-text");
  check(has_warning("149 mcx \"SIP INFO request pending\"", 149), "149 as the warn-code");
  check(!has_warning("399 mcx \"110 user declined the call invitation\"", 149), "110 is not 149");
  check(!has_warning("399 mcx \"163 user 149 is busy\"", 149), "149 inside the text is not the code");
  check(!has_warning("399 host149 \"1490 other\"", 149), "1490 is not 149");
  check(has_warning("399 a \"110 declined\", 399 b \"175 call is forwarded\"", 175), "the second warning-value");
  check(has_warning("399 a \"x \\\"149 y\\\"\", 399 b \"149 z\"", 149), "escaped quotes skipped");
  check(!has_warning("", 149), "an empty header");
  check(!has_warning("399 mcx \"unterminated", 149), "an unterminated warn-text");
}

//------------------------------------------------------------------------------
// TS 33.180 annex B.5 with RFC 6749 section 5.2: when a refused refresh token is dropped.
void test_refresh_refusal() {
  using mcx::client_rules::refresh_refusal_final;
  check(!refresh_refusal_final(1, false, 100, 900), "a first refusal while the token is valid is retried");
  check(refresh_refusal_final(2, false, 130, 900), "a second refusal in a row is final");
  check(refresh_refusal_final(1, false, 900, 900), "a refusal once the token expired is final");
  check(refresh_refusal_final(1, true, 100, 900), "a client with a password signs in again at once");
}

//------------------------------------------------------------------------------
// TS 33.180 annex B.5.1: when the access token is renewed; the defaults stay 600 s ahead, halfway below 1200 s, and a
// failed renewal again after 30 s.
void test_token_renewal() {
  using namespace mcx::client_rules;
  check(default_token_renewal_lead_s == 600 && default_token_renewal_halfway_below_s == 1200 &&
            default_token_renewal_retry_ms == 30000,
        "the default renewal timing is unchanged");
  check(token_renewal_delay_s(3600) == 3000, "a 1-hour token is renewed 10 minutes ahead");
  check(token_renewal_delay_s(1200) == 600, "a 20-minute token is renewed 10 minutes ahead");
  check(token_renewal_delay_s(900) == 450, "a 15-minute token is renewed halfway");
  check(token_renewal_delay_s(3600, 300, 600) == 3300, "a configured lead");
  check(token_renewal_delay_s(500, 300, 600) == 250, "a configured halfway bound");
  check(token_renewal_delay_s(100, 300, 50) == 0, "a lead longer than the token renews at once");
}

//------------------------------------------------------------------------------
// TS 33.180 clause 9.2.1.4 and annex E.6.10: the client renews a CSK the server has not renewed 30 s before its
// Expiry time (a quarter of a short key period), or past it; never one without Expiry time.
void Clause_9_2_1_4_CskRenewalDue() {
  using namespace mcx::client_rules;
  check(!csk_renewal_due(0, 5000, 2592000), "a CSK without Expiry time is never renewed");
  check(!csk_renewal_due(2000, 1969, 2592000), "not before the margin");
  check(csk_renewal_due(2000, 1970, 2592000), "30 s before the Expiry time");
  check(csk_renewal_due(2000, 2100, 2592000), "past the Expiry time");
  check(!csk_renewal_due(2000, 1984, 60), "a 60 s key period: 15 s margin");
  check(csk_renewal_due(2000, 1985, 60), "a 60 s key period: 15 s before");
}

//------------------------------------------------------------------------------
// TS 24.282 clause 7.2.2 step 3 with TS 33.180 clause 9.2.1.2: the MCData CSK a renewed service authorisation
// replaces opens received content until the server answers, and for the grace period after its 200 (OK).
void Clause_9_2_1_2_ReplacedCskAccepted() {
  using namespace mcx::client_rules;
  check(replaced_csk_accepted(0, 5000), "accepted while the server has not answered");
  check(replaced_csk_accepted(5000 + csk_replaced_grace_s, 5000), "accepted after the 200 (OK)");
  check(replaced_csk_accepted(5000 + csk_replaced_grace_s, 5000 + csk_replaced_grace_s), "to the end of the grace");
  check(!replaced_csk_accepted(5000 + csk_replaced_grace_s, 5001 + csk_replaced_grace_s), "not after the grace");
}

//------------------------------------------------------------------------------
// TS 33.180 table B.4.2.2-1: the scopes follow the configured services, key management only with keys.
void test_oidc_scope() {
  using mcx::client_rules::oidc_scope;
  check(oidc_scope(false, false, false) ==
            "openid 3gpp:mc:ptt_service 3gpp:mc:ptt_config_management_service 3gpp:mc:ptt_group_management_service",
        "MCPTT alone");
  const auto all = oidc_scope(true, true, true);
  for (const char *scope : {"3gpp:mc:data_service", "3gpp:mc:video_service", "3gpp:mc:ptt_key_management_service",
                            "3gpp:mc:data_key_management_service", "3gpp:mc:video_key_management_service",
                            "3gpp:mc:video_group_management_service"})
    check(all.find(scope) != std::string::npos, scope);
  check(oidc_scope(true, false, false).find("video") == std::string::npos, "no MCVideo scope without MCVideo");
  check(oidc_scope(false, false, false).find("location") == std::string::npos, "no location scope without an LMS");
  check(oidc_scope(false, false, false, true).ends_with(" 3gpp:mc:location_management_service"),
        "the location scope with an LMS");
}

//------------------------------------------------------------------------------
// RFC 3986 section 2.1: percent-decoding without throwing on a bad escape.
void test_percent_decode() {
  using mcx::client_rules::percent_decode;
  check(percent_decode("sip%3Agroup%40example.com") == "sip:group@example.com", "escapes decoded");
  check(percent_decode("a%zzb") == "a%zzb", "a bad escape kept");
  check(percent_decode("ab%4") == "ab%4", "a truncated escape kept");
  check(percent_decode("%41") == "A", "an escape at the end");
  check(percent_decode("%") == "%", "a lone percent");
}

//------------------------------------------------------------------------------
// The escaped text of a control command (the "escaped" option of sds and sds-reply).
void test_control_unescape() {
  using mcx::client_rules::control_unescape;
  check(control_unescape("one\\ntwo") == "one\ntwo", "a line break");
  check(control_unescape("a\\\\nb") == "a\\nb", "an escaped backslash before n stays a backslash");
  check(control_unescape("col\\tval") == "col\tval", "a tab");
  check(control_unescape("C:\\dir") == "C:\\dir", "another backslash is kept");
  check(control_unescape("end\\") == "end\\", "a trailing backslash is kept");
}

//------------------------------------------------------------------------------
// TS 24.484 clause 8.3.2: the groups of an MCPTT user profile (<MCPTTGroupInfo> uri-entries).
void test_profile_groups() {
  using mcx::client_rules::parse_profile_groups;
  using Groups = std::vector<std::string>;
  const std::string profile = "<mcptt-user-profile><ruleset><cp:rule><uri-entry>sip:not-a-group@x</uri-entry>"
                              "</cp:rule></ruleset><OnNetwork><MCPTTGroupInfo><entry><uri-entry>sip:g1@x</uri-entry>"
                              "<display-name>One</display-name></entry><entry><uri-entry>sip:g2@x</uri-entry></entry>"
                              "</MCPTTGroupInfo><ImplicitAffiliations><entry><uri-entry>sip:g3@x</uri-entry></entry>"
                              "</ImplicitAffiliations></OnNetwork></mcptt-user-profile>";
  check(parse_profile_groups(profile) == Groups{"sip:g1@x", "sip:g2@x"}, "only the MCPTTGroupInfo entries");
  check(parse_profile_groups("<p:MCPTTGroupInfo><p:entry><p:uri-entry>sip:g@x</p:uri-entry></p:entry>"
                             "</p:MCPTTGroupInfo>") == Groups{"sip:g@x"},
        "a namespace prefix");
  check(parse_profile_groups("<MCPTTGroupInfo><entry><uri-entry>sip:a&amp;b@x</uri-entry></entry><entry>"
                             "<uri-entry>sip:a&amp;b@x</uri-entry></entry><entry><uri-entry/></entry>"
                             "<entry><uri-entry></uri-entry></entry></MCPTTGroupInfo>") == Groups{"sip:a&b@x"},
        "entities, duplicates and empty entries");
  check(parse_profile_groups("<MCPTTGroupInfo><entry><uri-entry>sip:g@x</uri-entry>").empty(),
        "an unterminated element");
  check(parse_profile_groups("<other>MCPTTGroupInfo</other>").empty(), "the name in text is not an element");
  check(parse_profile_groups("<MCPTTGroupInfo><entry><uri-entry>sip:1@x</uri-entry></entry></MCPTTGroupInfo>"
                             "<MCPTTGroupInfo><entry><uri-entry>sip:2@x</uri-entry></entry></MCPTTGroupInfo>") ==
            Groups{"sip:1@x", "sip:2@x"},
        "several MCPTTGroupInfo elements");
  std::string many = "<MCPTTGroupInfo>";
  for (int index = 0; index < 300; ++index)
    many += "<entry><uri-entry>sip:g" + std::to_string(index) + "@x</uri-entry></entry>";
  check(parse_profile_groups(many + "</MCPTTGroupInfo>").size() == 256, "at most 256 groups");
  // TS 24.379 clause 10.1.4.2.1 step 1: the users of <RemoteGroupSelectionURIList>, apart from the groups.
  const std::string remote = "<MCPTTGroupInfo><entry><uri-entry>sip:g@x</uri-entry></entry></MCPTTGroupInfo>"
                             "<RemoteGroupSelectionURIList><entry><uri-entry>sip:u1@x</uri-entry></entry>"
                             "</RemoteGroupSelectionURIList>";
  check(mcx::client_rules::parse_profile_uri_entries(remote, "RemoteGroupSelectionURIList") == Groups{"sip:u1@x"},
        "the remote group selection list");
  check(parse_profile_groups(remote) == Groups{"sip:g@x"}, "the groups without the remote selection list");
  // TS 24.379 clauses 6.2.8.1.8 and 6.2.8.3.1.1: the entries of the priority call rights.
  using mcx::client_rules::profile_entry;
  using mcx::client_rules::profile_entry_allows;
  const std::string rights =
      "<p:OnNetwork><p:MCPTT-group-call><p:EmergencyCall><p:MCPTTGroupInitiation><p:entry entry-info=\"DedicatedGroup\">"
      "<p:uri-entry>sip:g1@x</p:uri-entry></p:entry></p:MCPTTGroupInitiation></p:EmergencyCall>"
      "<p:EmergencyAlert><p:entry entry-info=\"UseCurrentlySelectedGroup\"/></p:EmergencyAlert></p:MCPTT-group-call>"
      "<p:PrivateCall><p:EmergencyCall><p:MCPTTPrivateRecipient><p:entry entry-info=\"LocallyDetermined\"/>"
      "</p:MCPTTPrivateRecipient></p:EmergencyCall></p:PrivateCall></p:OnNetwork>";
  const auto group_call = profile_entry(rights, {"MCPTT-group-call", "EmergencyCall", "MCPTTGroupInitiation"});
  check(group_call.present && group_call.entry_info == "DedicatedGroup" && group_call.uris == Groups{"sip:g1@x"},
        "the emergency group call entry");
  check(profile_entry_allows(group_call, "DedicatedGroup", "UseCurrentlySelectedGroup", "sip:g1@x") &&
            !profile_entry_allows(group_call, "DedicatedGroup", "UseCurrentlySelectedGroup", "sip:g2@x"),
        "a dedicated group allows that group only");
  check(profile_entry_allows(profile_entry(rights, {"MCPTT-group-call", "EmergencyAlert"}), "DedicatedGroup",
                             "UseCurrentlySelectedGroup", "sip:any@x"),
        "the currently selected group");
  check(profile_entry_allows(profile_entry(rights, {"PrivateCall", "EmergencyCall", "MCPTTPrivateRecipient"}),
                             "UsePreConfigured", "LocallyDetermined", "sip:u@x"),
        "a locally determined recipient");
  check(!profile_entry(rights, {"ImminentPerilCall", "MCPTTGroupInitiation"}).present, "an absent entry");
}

//------------------------------------------------------------------------------
// TS 24.380 table 8.2.2.1-1: floor message names; the received-audio bound drops whole seconds past the limit.
void test_floor_and_audio() {
  using mcx::client_rules::audio_overflow;
  using mcx::client_rules::floor_message_name;
  check(floor_message_name(6) == "Floor Revoke", "Floor Revoke named");
  check(floor_message_name(5) == "Floor Idle", "Floor Idle named");
  check(floor_message_name(15) == "Floor Release Multi Talker" && floor_message_name(14) == "Queued Floor Requests" &&
            floor_message_name(11) == "Unicast Media Flow Control" && floor_message_name(7) == "Floor Revoke Request",
        "TS 24.380 8.2.14-8.2.17 named");
  {
    // TS 24.380 6.2.4.5.8: two talkers' frames are mixed (summed, saturated) once both have one; a paused talker
    // holds the other back 5 frames at most; flush mixes what is waiting.
    using Queue = std::deque<std::vector<std::int16_t>>;
    Queue a, b;
    std::vector<Queue *> queues{&a, &b};
    a.push_back(std::vector<std::int16_t>(320, 1000));
    check(!mcx::client_rules::mix_step(queues, false), "mixer waits for the other talker");
    b.push_back(std::vector<std::int16_t>(320, 32000));
    const auto mixed = mcx::client_rules::mix_step(queues, false);
    check(mixed && (*mixed)[0] == 32767 && a.empty() && b.empty(), "two frames mixed, saturated");
    for (int i = 0; i < 4; ++i) a.push_back(std::vector<std::int16_t>(320, 7));
    check(!mcx::client_rules::mix_step(queues, false), "4 frames wait");
    a.push_back(std::vector<std::int16_t>(320, 7));
    const auto alone = mcx::client_rules::mix_step(queues, false);
    check(alone && (*alone)[319] == 7 && a.size() == 4, "a paused talker holds back 5 frames at most");
    int flushed = 0;
    while (mcx::client_rules::mix_step(queues, true)) ++flushed;
    check(flushed == 4 && a.empty(), "flush mixes what waits");
  }
  {
    // TS 24.380 6.2.4.5.7 and 6.2.4.1: a Floor Idle in 'U: has permission' never releases the floor.
    using mcx::client_rules::has_permission_floor_idle;
    using mcx::client_rules::HasPermissionIdle;
    constexpr std::uint16_t normal = 0x8000, dual = 0x8200;
    check(has_permission_floor_idle(false, false, normal) == HasPermissionIdle::Discard,
          "6.2.4.1: no override indication, the Floor Idle is discarded");
    check(has_permission_floor_idle(false, false, dual) == HasPermissionIdle::Discard,
          "6.2.4.1: the G-bit without an override indication is discarded");
    check(has_permission_floor_idle(false, true, normal) == HasPermissionIdle::Discard,
          "6.2.4.5.7 2: overridden, without the G-bit: discarded");
    check(has_permission_floor_idle(false, true, dual) == HasPermissionIdle::EndOverridden,
          "6.2.4.5.7 2: overridden, with the G-bit: the overridden indication removed");
    check(has_permission_floor_idle(true, false, normal) == HasPermissionIdle::EndOverriding &&
              has_permission_floor_idle(true, false, 0) == HasPermissionIdle::EndOverriding &&
              has_permission_floor_idle(true, false, dual) == HasPermissionIdle::EndOverriding,
          "6.2.4.5.7 1: overriding, with or without the G-bit: the overriding indication removed");
  }
  {
    // TS 24.380 6.2.4.5.4 4a.i / 5a.i and 6.2.4.5.3 1c: the G-bit of the Floor Release.
    using mcx::client_rules::release_dual_floor;
    check(release_dual_floor(std::uint16_t{0x8200}, false), "6.2.4.5.4 4a.i: a Floor Revoke with the G-bit");
    check(!release_dual_floor(std::uint16_t{0x8000}, true), "6.2.4.5.4 5a.i: a Floor Revoke without the G-bit");
    check(!release_dual_floor(std::uint16_t{0}, true), "6.2.4.5.4 5a.i: a Floor Revoke without a Floor Indicator");
    check(release_dual_floor(std::nullopt, true), "6.2.4.5.3 1c: granted with the G-bit");
    check(!release_dual_floor(std::nullopt, false), "6.2.4.5.3 1c: granted without the G-bit");
  }
  {
    using mcx::client_rules::floor_queueing_bit;
    check(floor_queueing_bit(true, true) == 0x0400, "8.2.3.15 F: queueing negotiated");
    check(floor_queueing_bit(true, false) == 0, "8.2.3.15 F: offered, not in the answer");
    check(floor_queueing_bit(false, true) == 0, "8.2.3.15 F: not offered");
    check((0x8000 | floor_queueing_bit(true, true)) == 0x8400, "normal call with queueing: A and F (1000010000000000)");
  }
  check(floor_message_name(12) == "unknown", "an unassigned type");
  check(audio_overflow(100, 100, 16) == 0, "at the limit nothing is dropped");
  check(audio_overflow(116, 100, 16) == 0, "within a second past the limit nothing is dropped");
  check(audio_overflow(117, 100, 16) == 17, "past a second the excess is dropped");
}

//------------------------------------------------------------------------------
// RFC 3550 appendix A.1: a packet received both by unicast and by multicast is kept once.
void test_rtp_sequence() {
  using mcx::client_rules::rtp_sequence_newer;
  check(rtp_sequence_newer(11, 10), "the next packet is newer");
  check(!rtp_sequence_newer(10, 10), "a copy received again is not newer");
  check(!rtp_sequence_newer(9, 10), "an older packet is not newer");
  check(rtp_sequence_newer(0, 65535), "the sequence number wraps");
  check(!rtp_sequence_newer(65535, 0), "an older packet across the wrap is not newer");
  check(!rtp_sequence_newer(10 + 0x8000, 10), "half the sequence space ahead is not newer");

  // A change from the subchannel to unicast: unicast 69 and 70 come before the radio's late 68.
  mcx::client_rules::RtpReceiveWindow window;
  check(window.fresh(7, 60), "the first packet is fresh");
  for (std::uint16_t sequence = 60; sequence <= 67; sequence++) window.keep(7, sequence);
  check(window.ahead(7, 68) == 1 && window.ahead(7, 69) == 2, "a gap ahead is measured");
  window.keep(7, 69);
  window.keep(7, 70);
  check(window.fresh(7, 68), "a late packet within the window is fresh");
  window.keep(7, 68);
  check(!window.fresh(7, 68) && !window.fresh(7, 69), "a packet kept is a copy");
  check(window.ahead(7, 68) == 0, "an older packet is not ahead");
  check(!window.fresh(7, static_cast<std::uint16_t>(70 - 64)), "a packet the window behind is too old");
  check(window.fresh(8, 1), "another SSRC starts again");
  window.keep(9, 65535);
  window.keep(9, 1);
  check(window.fresh(9, 0) && !window.fresh(9, 65535), "the window wraps with the sequence number");
  window.keep(9, 2000);
  check(!window.fresh(9, 1) && window.fresh(9, 1999), "a jump past the window forgets the older packets");
}

//------------------------------------------------------------------------------
// media.reorder_ms: the speech received by unicast is decoded in order (RFC 3550 section 5.1), the frames lost are
// replaced by silence, and a client behind a NAT keeps its bindings open (RFC 6263 sections 4.3 and 4.6).
void test_rtp_reordering() {
  using mcx::client_rules::rtp_frames_to_conceal;
  mcx::client_rules::RtpReceiveWindow window;
  // A network that swaps packets: 12 comes before 11, which is ahead of a gap and waits; 11 then is the next one.
  window.keep(7, 10);
  check(window.ahead(7, 12) == 2, "a packet ahead of a gap is held");
  check(window.ahead(7, 11) == 1 && !window.late(7, 11) && !window.copy(7, 11), "the missing packet is the next one");
  window.keep(7, 11);
  check(window.ahead(7, 12) == 1, "the held packet follows the one that was missing");
  window.keep(7, 12);
  check(window.copy(7, 12) && window.copy(7, 11) && !window.late(7, 12), "a packet decoded is a copy when it comes again");
  // A loss: 13 never comes, 14 is decoded once the wait is over; 13 after that is late, and is not decoded.
  window.keep(7, 14);
  check(window.late(7, 13) && !window.copy(7, 13), "a packet that comes after a newer one was decoded is late");
  check(!window.late(8, 13) && !window.copy(8, 13), "another SSRC is neither late nor a copy");
  check(!window.late(7, static_cast<std::uint16_t>(14 - 64)) && !window.copy(7, static_cast<std::uint16_t>(14 - 64)),
        "a packet the window behind is not judged");
  window.keep(9, 65535);
  window.keep(9, 1);
  check(window.late(9, 0) && window.copy(9, 65535), "late and copy wrap with the sequence number");

  // Loss concealment: one 20 ms frame of silence for each packet lost.
  // Each 20 ms frame is 320 units of the RTP timestamp (16 kHz).
  check(rtp_frames_to_conceal(10, 11, 3200, 3520) == 0, "consecutive packets conceal nothing");
  check(rtp_frames_to_conceal(10, 12, 3200, 3840) == 1, "one packet lost is one frame concealed");
  check(rtp_frames_to_conceal(10, 15, 3200, 4800) == 4, "four packets lost are four frames concealed");
  check(rtp_frames_to_conceal(65534, 1, 3200, 4160) == 2, "the gap wraps with the sequence number");
  check(rtp_frames_to_conceal(10, 12, 0xffffff00, 0x00000180) == 1, "the gap wraps with the timestamp");
  check(rtp_frames_to_conceal(12, 10, 3840, 3200) == 0 && rtp_frames_to_conceal(10, 10, 3200, 3200) == 0,
        "an older packet or a copy conceals nothing");
  check(rtp_frames_to_conceal(10, 61, 0, 51 * 320) == 50 && rtp_frames_to_conceal(10, 62, 0, 52 * 320) == 0,
        "a gap longer than the limit is not concealed");
  check(rtp_frames_to_conceal(10, 15, 3200, 3200 + 5 * 320 + 16000) == 0 &&
            rtp_frames_to_conceal(10, 15, 3200, 3520) == 0,
        "a gap whose timestamps are not one frame for each packet is not concealed");
  // Packets 188 to 195 of a talk burst are lost and the sender's packets from 196 on arrive in one burst 1.09 s
  // after 187, then wait for the missing ones (media.reorder_ms): 1.25 s between the two decoded packets, and still
  // eight frames lost, whatever the time of arrival.
  check(rtp_frames_to_conceal(337 + 187, 337 + 196, 187 * 320, 196 * 320) == 8,
        "packets lost before a stall of the network are concealed when the next ones arrive late");

  // RFC 6263 section 4.6: the RTP fixed header, version 2, a payload type the session did not negotiate.
  const auto rtp = mcx::client_rules::rtp_keepalive(96, 0x01020304);
  check(rtp.size() == 12 && rtp[0] == 0x80 && rtp[1] == 127 && rtp[8] == 1 && rtp[11] == 4,
        "the RTP keepalive is a header with an unknown payload type");
  check(mcx::client_rules::rtp_keepalive(127, 1)[1] == 126, "the keepalive's payload type is never the session's");
  // RFC 6263 section 4.3 and RFC 3550 section 6.4.2: a receiver report without report blocks, one 32-bit word after
  // the header (length 1).
  const auto rtcp = mcx::client_rules::rtcp_keepalive(0x0a0b0c0d);
  check(rtcp.size() == 8 && rtcp[0] == 0x80 && rtcp[1] == 201 && rtcp[2] == 0 && rtcp[3] == 1 && rtcp[4] == 0x0a &&
            rtcp[7] == 0x0d,
        "the RTCP keepalive is an empty receiver report");
}

//------------------------------------------------------------------------------
// TS 24.581 clauses 14.2.3, 14.2.6, 14.3.3, 14.4, 12.1.2.2, 6.2.4.3.2 and 6.2.5.3.3: the offered, negotiated and
// requested MCVideo transmission and reception priorities.
void test_mc_priorities() {
  using mcx::client_rules::negotiated_mc_priority;
  using mcx::client_rules::offered_mc_priority;
  using mcx::client_rules::request_priority;
  using P = std::optional<std::uint8_t>;
  check(!offered_mc_priority(0), "default priority not offered");
  check(offered_mc_priority(5) == P(5) && offered_mc_priority(255) == P(99), "configured priority offered");
  check(negotiated_mc_priority(false, P(5), P(3)) == P(3), "offerer: the lower answer");
  check(negotiated_mc_priority(false, P(5), P(9)) == P(5), "offerer: an answer above the offer is capped");
  check(!negotiated_mc_priority(false, std::nullopt, P(3)), "offerer: a parameter not offered is discarded");
  check(!negotiated_mc_priority(false, P(5), std::nullopt), "offerer: no answer parameter, default priority");
  check(negotiated_mc_priority(true, std::nullopt, P(4)) == P(4) && negotiated_mc_priority(true, P(5), P(4)) == P(4),
        "answerer: the offered value");
  check(request_priority(5, P(3)) == P(3) && request_priority(2, P(3)) == P(2), "request capped by the negotiated");
  check(!request_priority(0, P(3)) && !request_priority(5, std::nullopt) && !request_priority(5, P(0)),
        "default request priority: no field");
}

} // namespace

//------------------------------------------------------------------------------
// TS 24.379 clause 7.2.2 with RFC 3261 section 20.33: when a refused initial service authorisation is published again.
void test_authorization_retry() {
  using mcx::client_rules::authorization_retry_delay_ms;
  check(authorization_retry_delay_ms(403, 0) == 5000u, "a 403 is retried after 5 s");
  check(authorization_retry_delay_ms(403, 1) == 10000u, "the second retry after 10 s");
  check(authorization_retry_delay_ms(403, 2) == 20000u, "the third retry after 20 s");
  check(authorization_retry_delay_ms(403, 3) == 60000u, "then every 60 s");
  check(authorization_retry_delay_ms(408, 50) == 60000u, "a timed-out transaction is retried, at most every 60 s");
  check(authorization_retry_delay_ms(480, 0) == 5000u, "a 480 is retried");
  check(authorization_retry_delay_ms(486, 3) == 60000u, "a 486 (another client authorised) is retried");
  check(authorization_retry_delay_ms(503, 0, "30") == 30000u, "a 503 honours Retry-After");
  check(authorization_retry_delay_ms(500, 4, " 2 (busy)") == 2000u, "a 500 honours Retry-After with a comment");
  check(authorization_retry_delay_ms(503, 0, "0") == 1000u, "a Retry-After of 0 waits 1 s");
  check(authorization_retry_delay_ms(503, 0, "99999") == 600000u, "a long Retry-After is bounded to 10 minutes");
  check(authorization_retry_delay_ms(503, 1, "soon") == 10000u, "a Retry-After that is not a number is ignored");
  check(authorization_retry_delay_ms(403, 0, "30") == 5000u, "a Retry-After in a 403 is ignored");
  check(!authorization_retry_delay_ms(400, 0), "a 400 is final");
  check(!authorization_retry_delay_ms(401, 0), "a 401 is left to the SIP stack's challenge handling");
  check(!authorization_retry_delay_ms(404, 0), "a 404 is final");
  check(!authorization_retry_delay_ms(412, 0), "a 412 is handled as RFC 3903 section 5 says");
  check(!authorization_retry_delay_ms(488, 0), "a 488 is final");
  check(!authorization_retry_delay_ms(603, 0), "a 603 is final");
  check(authorization_retry_delay_ms(477, 0) == 5000u, "a 477 (the SIP core could not send to the server) is retried");
  check(authorization_retry_delay_ms(478, 2) == 20000u, "a 478 (the server's address did not resolve) is retried");
  using mcx::client_rules::transient_authorization_refusal;
  check(transient_authorization_refusal(477) && transient_authorization_refusal(503),
        "a refresh refused with 477 or 503 is published anew");
  check(!transient_authorization_refusal(412) && !transient_authorization_refusal(404),
        "a 412 and a 404 are not transient refusals");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9A.2.1.3: the outcome of an alias of the last status change from its status in a NOTIFY.
void test_alias_outcome() {
  using mcx::client_rules::alias_outcome;
  check(alias_outcome("activated", false) == "activated", "an activated alias is activated");
  check(alias_outcome("take-over-possible", false) == "take-over-possible", "an offered alias may be taken over");
  check(alias_outcome("", false) == "refused", "an activation left out is refused");
  check(!alias_outcome("activating", false), "an activating alias is still under way");
  check(!alias_outcome("activating", true), "an activating alias is under way for a deactivation too");
  check(!alias_outcome("deactivating", true), "a deactivating alias is still under way for a deactivation");
  check(alias_outcome("deactivating", false) == "activated", "a deactivating alias is still active");
  check(alias_outcome("", true) == "deactivated", "a deactivation left out is done");
  check(alias_outcome("activated", true) == "activated", "a deactivation the server kept active");
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 9.3.1.2 and 9.2.2.2.11: which listed groups of an affiliation NOTIFY count as affiliated.
void test_counts_as_affiliated() {
  using mcx::client_rules::counts_as_affiliated;
  check(counts_as_affiliated("affiliated"), "an affiliated group");
  check(counts_as_affiliated("affiliating"), "an affiliating group counts, as at the participating function");
  check(counts_as_affiliated(""), "a group without status counts (the attribute is optional)");
  check(!counts_as_affiliated("deaffiliating"), "a deaffiliating group does not");
  check(!counts_as_affiliated("deaffiliated"), "nor a deaffiliated one");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.5 3): an accepted negotiated-mode request affiliates to the groups not affiliated and
// de-affiliates from those affiliated, each once; annex F.4: the groups of the <command-list>.
void test_affiliation_change() {
  using mcx::client_rules::affiliation_change;
  const std::set<std::string> current{"sip:g1@x", "sip:g2@x"};
  const auto affiliated = [&current](const std::string &group) { return current.contains(group); };
  const auto [added, removed] =
      affiliation_change({"sip:g1@x", "sip:g3@x", "sip:g3@x"}, {"sip:g2@x", "sip:g4@x", "sip:g2@x"}, affiliated);
  check(added == std::vector<std::string>{"sip:g3@x"}, "a) only the groups not affiliated, once");
  check(removed == std::vector<std::string>{"sip:g2@x"}, "b) only the groups affiliated, once");
  const auto [none, nothing] = affiliation_change({"sip:g1@x"}, {"sip:g4@x"}, affiliated);
  check(none.empty() && nothing.empty(), "no change when every group is as asked");

  using mcx::client_rules::affiliation_command_groups;
  const std::string command = "<?xml version=\"1.0\"?><cl:command-list xmlns:cl=\"urn:3gpp:ns:affiliationCommand:1.0\">"
                              "<cl:affiliate><cl:group>sip:g1@x</cl:group><cl:group>sip:g2@x</cl:group></cl:affiliate>"
                              "<cl:de-affiliate><cl:group>sip:g3@x</cl:group></cl:de-affiliate></cl:command-list>";
  check(affiliation_command_groups(command, "affiliate") == std::vector<std::string>{"sip:g1@x", "sip:g2@x"},
        "the <affiliate> list (prefixed)");
  check(affiliation_command_groups(command, "de-affiliate") == std::vector<std::string>{"sip:g3@x"},
        "the <de-affiliate> list (prefixed)");
  const std::string plain = "<command-list xmlns=\"urn:3gpp:ns:affiliationCommand:1.0\"><de-affiliate>"
                            "<group>sip:g5@x</group><group></group></de-affiliate></command-list>";
  check(affiliation_command_groups(plain, "affiliate").empty(), "no <affiliate> list");
  check(affiliation_command_groups(plain, "de-affiliate") == std::vector<std::string>{"sip:g5@x"},
        "the <de-affiliate> list (default namespace), an empty <group> skipped");
}

//------------------------------------------------------------------------------
// TS 24.380 clause 14.2.5: the implicit floor request word of a call command; clause 6.2.1 item 2: not for a rejoin.
void test_implicit_word() {
  using mcx::client_rules::implicit_word;
  const auto call = implicit_word("call emergency implicit");
  check(call.command == "call emergency" && call.requested == true && call.wav.empty(), "call ... implicit");
  const auto wav = implicit_word("private bob manual implicit=/media/talk.wav");
  check(wav.command == "private bob manual" && wav.requested == true && wav.wav == "/media/talk.wav",
        "private ... implicit=<WAV>");
  const auto off = implicit_word("chat no-implicit");
  check(off.command == "chat" && off.requested == false, "chat no-implicit");
  check(implicit_word("adhoc bob carol implicit").command == "adhoc bob carol", "adhoc ... implicit");
  check(implicit_word("first-to-answer bob carol implicit").requested == true, "first-to-answer ... implicit");
  check(!implicit_word("call").requested && implicit_word("call").command == "call", "no word: unchanged");
  const auto upgrade = implicit_word("emergency on alert implicit=/media/u.wav");
  check(upgrade.command == "emergency on alert" && upgrade.requested == true && upgrade.wav == "/media/u.wav",
        "emergency on alert implicit=<WAV>");
  check(implicit_word("imminent on implicit").command == "imminent on", "imminent on implicit");
  check(!implicit_word("emergency off implicit").requested, "a cancellation is no implicit floor request");
  check(!implicit_word("call emergency").requested, "another last word: unchanged");
  check(!implicit_word("ptt implicit").requested && implicit_word("ptt implicit").command == "ptt implicit",
        "not a call command: unchanged");
  check(!implicit_word("call implicit=").requested, "implicit= without a WAV is no choice");
  check(implicit_word("rejoin implicit").rejoin && !implicit_word("rejoin implicit").requested,
        "a rejoin is never an implicit floor request");
}

//------------------------------------------------------------------------------
// TS 24.380 clause 14.4: an answer's fmtp parameter the offer lacked is discarded.
void test_answer_parameters() {
  using mcx::client_rules::answer_parameter_kept;
  check(answer_parameter_kept(true, true), "an offered parameter the answer returns is kept");
  check(!answer_parameter_kept(true, false), "an unoffered parameter is discarded");
  check(!answer_parameter_kept(false, true), "a parameter the answer leaves out is not negotiated");
}

//------------------------------------------------------------------------------
// TS 33.180 clauses 7.3.4, 7.3.11 and 7.3.12: the GMK of a call's group: a regroup's preconfigured group, else the
// group's own; the newest usable key of that group, none for a group without one.
void test_call_key_group() {
  using mcx::client_rules::key_group;
  using mcx::client_rules::newest_usable;
  const auto preconfigured = [](const std::string &group) {
    return group == "sip:regroup@x" ? std::string("sip:pre@x") : std::string{};
  };
  check(key_group("sip:regroup@x", preconfigured) == "sip:pre@x", "a regroup is keyed with its preconfigured group");
  check(key_group("sip:monitored@x", preconfigured) == "sip:monitored@x", "a monitored group with its own GMK");
  check(key_group("sip:broadcast@x", preconfigured) == "sip:broadcast@x", "a broadcast group with its own GMK");
  struct Key {
    std::string group;
    unsigned activation;
  };
  const std::map<unsigned, Key> keys{
      {1, {"sip:selected@x", 10}}, {2, {"sip:pre@x", 20}}, {3, {"sip:pre@x", 30}}, {4, {"sip:selected@x", 40}}};
  const auto of = [&](const std::string &group) {
    return newest_usable(keys, [&](const Key &key) { return key.group == group; },
                         [](const Key &key) { return key.activation; });
  };
  check(of("sip:pre@x") && of("sip:pre@x")->activation == 30, "the newest GMK of the preconfigured group");
  check(of("sip:selected@x") && of("sip:selected@x")->activation == 40, "the selected group's GMK, not another's");
  check(!of("sip:other@x"), "no GMK for a group without one: the call is refused, not keyed with another's");
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 24.1, 24.2.2.1.1 (2xx step 3), 24.2.2.1.2 step 6, 24.2.7.2 and 9.2.2.2.1 3A) a) iv) A) with TS
// 33.180 clause 8.4: the preconfigured group whose GMK protects the payloads of an MCData ad hoc group.
void test_mcdata_adhoc_security() {
  using mcx::client_rules::mcdata_adhoc_determines_first;
  using mcx::client_rules::mcdata_adhoc_key_agreed;
  using mcx::client_rules::mcdata_adhoc_key_group;
  using mcx::client_rules::mcdata_payload_key_group;
  const std::vector<std::string> configured{"sip:first@x", "sip:second@x"};
  check(mcdata_adhoc_key_group("sip:told@x", configured) == "sip:told@x", "the group the ad hoc group was given");
  check(mcdata_adhoc_key_group("", configured) == "sip:first@x", "a new ad hoc group: the first configured group");
  check(mcdata_adhoc_key_group("", {}).empty(), "nothing configured, nothing told: in the clear");
  check(mcdata_adhoc_key_group("", {"first", "sip:second@x"}) == "sip:second@x", "a configured group that is no URI");
  check(mcdata_adhoc_key_group("told", {}).empty(), "a told group that is no SIP URI is none");
  check(mcdata_adhoc_key_agreed("sip:first@x", "sip:first@x"), "the 2xx names the group the payload is under");
  check(mcdata_adhoc_key_agreed("sip:first@x", " sip:first@x\n"), "white space around the element");
  check(mcdata_adhoc_key_agreed("", ""), "a clear payload and no <preconfigured-group-id>");
  check(!mcdata_adhoc_key_agreed("sip:first@x", ""), "protected, and the 2xx names no group: nothing is sent");
  check(!mcdata_adhoc_key_agreed("sip:first@x", "sip:second@x"), "the 2xx names another group: nothing is sent");
  check(!mcdata_adhoc_key_agreed("", "sip:first@x"), "a clear payload for a protected ad hoc group: nothing is sent");
  check(mcdata_adhoc_determines_first(true, true, "sip:b@x,sip:c@x"), "users: the determination comes first");
  check(mcdata_adhoc_determines_first(true, true, "criteria=member:sip:g@x"), "criteria: the determination first");
  check(!mcdata_adhoc_determines_first(true, true, "group=sip:adhoc-1@x"), "an ad hoc group identity: sent at once");
  check(!mcdata_adhoc_determines_first(false, true, "sip:b@x"), "no payload protection: no determination");
  check(!mcdata_adhoc_determines_first(true, false, "sip:b@x"), "no preconfigured group configured: none either");
  check(mcdata_payload_key_group("sip:adhoc-1@x", "sip:first@x") == "sip:first@x", "an ad hoc group's key group");
  check(mcdata_payload_key_group("sip:group@x", "") == "sip:group@x", "a group's own GMK");
  check(mcdata_payload_key_group("sip:group@x", "bogus") == "sip:group@x", "no SIP URI named: the group's own GMK");
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 22.2.2.1.1 (2xx step 3), 22.2.2.1.2 step 8 and 22.1 with TS 33.180 clause 5.7: the preconfigured
// group keying a protected MCVideo ad hoc group call, and the groups subscribed to for it from the start.
void test_adhoc_security() {
  using mcx::client_rules::adhoc_key_group;
  using mcx::client_rules::mcvideo_adhoc_security_groups;
  check(adhoc_key_group("sip:adhoc-security@x", "") == "sip:adhoc-security@x",
        "TS 24.281 22.2.2.1.1 p3 3): the security information of the received preconfigured group");
  check(adhoc_key_group(" sip:adhoc-security@x\n", "") == "sip:adhoc-security@x", "surrounding white space dropped");
  check(adhoc_key_group("sip:new@x", "sip:old@x") == "sip:new@x", "a newly received group replaces the kept one");
  check(adhoc_key_group("", "sip:old@x") == "sip:old@x", "a re-INVITE without the element keeps the call's group");
  check(adhoc_key_group("", "").empty(), "no <preconfigured-group-id>: not keyable (488, or the call ends)");
  check(adhoc_key_group("adhoc-security", "").empty(), "a <preconfigured-group-id> that is no SIP URI: not keyable");
  check(adhoc_key_group("sips:s@x", "") == "sips:s@x", "a SIPS URI");
  using Groups = std::optional<std::vector<std::string>>;
  check(mcvideo_adhoc_security_groups(Groups{{"sip:v@x"}}, Groups{{"sip:p@x"}}) == std::vector<std::string>{"sip:v@x"},
        "mcvideo.adhoc_security_groups first");
  check(mcvideo_adhoc_security_groups(Groups{std::vector<std::string>{}}, Groups{{"sip:p@x"}}).empty(),
        "an empty mcvideo.adhoc_security_groups subscribes to none");
  check(mcvideo_adhoc_security_groups(std::nullopt, Groups{{"sip:p@x"}}) == std::vector<std::string>{"sip:p@x"},
        "without it, mcptt.adhoc_security_groups");
  check(mcvideo_adhoc_security_groups(std::nullopt, std::nullopt).empty(), "neither configured: none");
}

//------------------------------------------------------------------------------
// TS 33.180 annex E.6.10: an MCData PCK context ends at the earlier of the local lifetime and the PCK's own Expiry
// time (0: none); with an Expiry time 1 s ahead it is usable now and gone at that time (expire_data_keys drops a
// context once its end is reached).
void test_data_pck_end() {
  using mcx::client_rules::data_pck_end;
  const std::uint64_t now = 2000000000, local = now + 3600;
  check(data_pck_end(local, 0) == local, "PCK without Expiry time: the local lifetime");
  check(data_pck_end(local, now + 7200) == local, "later Expiry time: the local lifetime");
  const auto end = data_pck_end(local, now + 1);
  check(end == now + 1, "earlier Expiry time ends the context");
  check(end > now, "usable 1 s before its Expiry time");
  check(!(end > now + 1), "not usable at its Expiry time");
}

//------------------------------------------------------------------------------
// TS 24.380 clauses 14.2.7, 14.3.8 and 8.2.4: the floor control SSRCs with and without multiplexing.
void test_floor_multiplexing() {
  using namespace mcx::client_rules;
  check(floor_ssrc_to_send(11, 22) == 22, "multiplexed: the server's mc_floor_ssrc is sent");
  check(floor_ssrc_to_send(11, 0) == 11, "not multiplexed: this client's own SSRC is sent");
  check(floor_ssrc_received(11, 11, 22) && !floor_ssrc_received(33, 11, 22),
        "multiplexed: only this client's mc_floor_ssrc is taken");
  check(floor_ssrc_received(33, 11, 0) && floor_ssrc_received(11, 11, 0),
        "not multiplexed: the server's own SSRC is taken");
  check(answer_floor_ssrc(11, 22) == 11, "an offer with mc_floor_ssrc is answered with one");
  check(answer_floor_ssrc(11, 0) == 0, "an offer without mc_floor_ssrc is answered without one (14.3.1, 14.3.8)");
  // TS 24.380 14.3.2, 14.3.3, 14.3.7: the answer's fmtp parameters item by item, not a mirror of the offer.
  const auto plain = answer_floor_parameters(true, 11, true, false, 0, std::uint8_t{3});
  check(plain.queueing && plain.floor_priority == 3 && plain.floor_ssrc == 0,
        "offer mc_priority=3 only: answered mc_priority=3;mc_queueing (14.3.2, 14.3.3, 14.3.8)");
  const auto no_queue = answer_floor_parameters(true, 11, false, false, 22, std::nullopt);
  check(!no_queue.queueing && !no_queue.floor_priority && no_queue.floor_ssrc == 11,
        "queueing unsupported: no mc_queueing; no offered mc_priority: none returned");
  const auto uncontrolled = answer_floor_parameters(true, 11, true, true, 22, std::uint8_t{3});
  check(!uncontrolled.queueing && !uncontrolled.floor_priority && uncontrolled.floor_ssrc == 11,
        "mc_no_floor_ctrl: no floor control related parameter (14.2.6, 14.3.7)");
  const auto no_channel = answer_floor_parameters(false, 11, true, false, 0, std::nullopt);
  check(!no_channel.queueing && !no_channel.floor_priority && no_channel.floor_ssrc == 0,
        "an offer without the media plane control channel: no fmtp parameter (TS 24.379 6.2.2, TS 24.380 14.3.1)");

  // TS 24.380 14.2.7: mc_floor_ssrc in an offer only if multiplexing is supported.
  check(offer_floor_ssrc(11, true) == 11, "multiplexing supported: the offer has this client's mc_floor_ssrc");
  check(offer_floor_ssrc(11, false) == 0, "multiplexing not supported: the offer has no mc_floor_ssrc (14.2.7)");
  // TS 24.380 14.3.8: in an answer only if multiplexing is supported and the offer had one.
  check(answer_floor_ssrc(11, 22, false) == 0, "multiplexing not supported: an offer's mc_floor_ssrc unanswered");
  check(answer_floor_ssrc(11, 22, true) == 11 && answer_floor_ssrc(11, 0, true) == 0,
        "multiplexing supported: answered with mc_floor_ssrc only when offered");
  const auto unmultiplexed = answer_floor_parameters(true, 11, true, false, 22, std::uint8_t{3}, false);
  check(unmultiplexed.floor_ssrc == 0 && unmultiplexed.queueing && unmultiplexed.floor_priority == 3,
        "multiplexing not supported: the answer's other parameters as with it, no mc_floor_ssrc (14.3.8)");
  // TS 24.380 14.4, TS 24.379 6.2.10: the server's mc_floor_ssrc used only with this client's support.
  check(negotiated_floor_ssrc(22, true) == 22 && negotiated_floor_ssrc(0, true) == 0,
        "multiplexing supported: the server's mc_floor_ssrc, if any, kept");
  check(negotiated_floor_ssrc(22, false) == 0,
        "multiplexing not supported: an answer's mc_floor_ssrc the offer lacked is discarded (14.4)");

  // The offering side (CO) without multiplexing, end to end: offer without mc_floor_ssrc, the server's answer
  // with none (or one, discarded): the floor control messages go with this client's own SSRC and the server's,
  // carrying its own SSRC, are taken by its address and port (TS 24.380 8.2.4).
  for (const std::uint32_t answered : {0u, 22u}) {
    const std::uint32_t own = 11;
    const auto offered = offer_floor_ssrc(own, false);
    const auto remote = negotiated_floor_ssrc(answered, false);
    check(offered == 0 && floor_ssrc_to_send(own, remote) == own,
          "CO, not multiplexed: Floor Request and Release with this client's own SSRC");
    check(floor_ssrc_received(33, own, remote), "CO, not multiplexed: the server's Floor Granted with its SSRC taken");
  }
  // The offering side (CO) with multiplexing, the server answering without mc_floor_ssrc (14.3.8): not multiplexed.
  check(floor_ssrc_to_send(11, negotiated_floor_ssrc(0, true)) == 11 &&
            floor_ssrc_received(33, 11, negotiated_floor_ssrc(0, true)),
        "CO, multiplexing supported, answer without mc_floor_ssrc: not multiplexed");
  // The default (multiplexing supported, the server answering with mc_floor_ssrc) unchanged.
  check(floor_ssrc_to_send(11, negotiated_floor_ssrc(22, true)) == 22 &&
            !floor_ssrc_received(33, 11, negotiated_floor_ssrc(22, true)),
        "CO, multiplexed: the server's mc_floor_ssrc sent, only this client's taken");
}

//------------------------------------------------------------------------------
// RFC 3711 section 3.4: the floor control streams of the call under way, both directions, go on under a new CSK.
void test_call_floor_ssrcs() {
  using mcx::client_rules::call_floor_ssrcs;
  check(call_floor_ssrcs(7, 9) == std::set<std::uint32_t>{7, 9}, "both directions of the call go on");
  check(call_floor_ssrcs(7, std::nullopt) == std::set<std::uint32_t>{7}, "before the answer: this client's SSRC");
  check(call_floor_ssrcs(0, std::nullopt).empty(), "no call: none");
}

//------------------------------------------------------------------------------
// TS 24.229 clauses 5.1.1.3, 5.1.1.4.1 and 5.1.1.5A.
void test_reg_event_rules() {
  using mcx::client_rules::contact_address;
  using mcx::client_rules::refresh_delay_s;
  check(refresh_delay_s(600000, 600000) == 599400, "a long subscription is refreshed 600 s before its expiry");
  check(refresh_delay_s(3600, 1000) == 400, "a long subscription keeps the 600 s rule late in its life");
  check(refresh_delay_s(1200, 1200) == 600, "a subscription of 1200 s is refreshed at half time");
  check(refresh_delay_s(60, 60) == 30, "a short registration is refreshed at half time");
  check(refresh_delay_s(3600, 120) == 0, "a shortened long registration is renewed at once");
  check(refresh_delay_s(600, 120) == 0, "a shortened short registration past half time is renewed at once");
  check(contact_address("<sip:alice@192.0.2.1:5064;transport=tcp>;expires=60") == "alice@192.0.2.1:5064",
        "contact address from a Contact value");
  check(contact_address("sips:alice@192.0.2.1:5061;ob") == "alice@192.0.2.1:5061", "contact address of a SIPS URI");
  check(contact_address("sip:alice@[2001:db8::1]:5064") == "alice@[2001:db8::1]:5064", "contact address with IPv6");

  // TS 24.229 clauses 5.1.1.5A and 5.1.1.7 with RFC 3680 section 5.1: the contact "belonging to this UE" by address and
  // the Call-ID of the current registration (BR-01: a restarted client at client-c:5060 reading the binding its log-off
  // removed).
  using mcx::client_rules::own_reg_contact;
  const auto self = "sip:client-c@client-c:5060;transport=tcp";
  check(own_reg_contact("sip:client-c@client-c:5060;transport=tcp", "new-call", self, "new-call"),
        "own contact: same address and Call-ID");
  check(!own_reg_contact("sip:client-c@client-c:5060;transport=tcp", "old-call", self, "new-call"),
        "an earlier registration at the same address is not this client's");
  check(own_reg_contact("<sip:client-c@client-c:5060>", "", self, "new-call"),
        "a contact without callid matches by address");
  check(own_reg_contact("sip:client-c@client-c:5060", "old-call", self, ""),
        "before a registration's Call-ID is known the address decides");
  check(!own_reg_contact("sip:client-c@client-d:5060", "new-call", self, "new-call"),
        "another address is not this client's whatever its callid");

  // RFC 3680 section 5.1: the binding's state from before the current REGISTER under the same Call-ID (BR-04: the
  // first NOTIFY after log-on still lists the binding the log-off removed, cseq 2, the registration's CSeq being 6).
  using mcx::client_rules::stale_reg_contact;
  check(stale_reg_contact("call", 2, "call", 6), "a lower cseq under the same Call-ID is stale");
  check(!stale_reg_contact("call", 6, "call", 6), "the current registration's cseq is not stale");
  check(!stale_reg_contact("call", 7, "call", 6), "a later cseq (a network deregistration) is not stale");
  check(!stale_reg_contact("other", 2, "call", 6), "CSeq numbers of another Call-ID do not compare");
  check(!stale_reg_contact("", 2, "call", 6), "without callid the cseq does not compare");
  check(!stale_reg_contact("call", std::nullopt, "call", 6), "without cseq nothing is stale");
  check(!stale_reg_contact("call", 2, "call", 0), "before a registration's CSeq is known nothing is stale");
  using mcx::client_rules::cseq_number;
  check(cseq_number("6 REGISTER") == 6 && cseq_number(" 28845 REGISTER") == 28845, "CSeq sequence number");
  check(cseq_number("") == 0 && cseq_number("REGISTER") == 0 && cseq_number("12x REGISTER") == 0,
        "no sequence number in a malformed CSeq");

  // RFC 6665 section 4.1.3: a reg NOTIFY on a dialog other than the current subscription's is answered 481.
  using mcx::client_rules::classify_reg_notify;
  using mcx::client_rules::RegNotify;
  check(classify_reg_notify("reg", "sub-1", "sub-1") == RegNotify::current, "reg NOTIFY of the current subscription");
  check(classify_reg_notify(" reg ;id=7", "sub-1", "sub-1") == RegNotify::current, "Event parameters are ignored");
  check(classify_reg_notify("reg", "old-sub", "sub-1") == RegNotify::unknown,
        "reg NOTIFY of an earlier process's subscription");
  check(classify_reg_notify("reg", "old-sub", "") == RegNotify::unknown, "reg NOTIFY with no subscription");
  check(classify_reg_notify("reg", "", "") == RegNotify::unknown, "reg NOTIFY without a dialog");
  check(classify_reg_notify("presence", "sub-1", "sub-1") == RegNotify::other_package, "another event package");
  check(classify_reg_notify("registration", "sub-1", "sub-1") == RegNotify::other_package,
        "an event type that only begins with reg");
}

//------------------------------------------------------------------------------
// TS 24.282 clause 15.2.13: hex Payload data and the TS 23.032 clause 6.1 LOCATION payload.
static void test_sds_payloads() {
  using namespace mcx::client_rules;
  check(hex_bytes("00ff7a") == std::string("\x00\xff\x7a", 3) && hex_text(std::string("\x00\xff\x7a", 3)) == "00ff7a",
        "hex payload data round trip");
  bool refused = false;
  try {
    (void)hex_bytes("abc");
  } catch (const std::invalid_argument &) {
    refused = true;
  }
  check(refused, "odd hex refused");
  // 45 N: 2^22; 90 E: 2^22 (2^24 / 4); 45 S: sign bit and 2^22; 90 W: 2^24 - 2^22.
  check(hex_text(location_payload("45,90")) == "400000400000", "45 N 90 E");
  check(hex_text(location_payload("-45,-90")) == "c00000c00000", "45 S 90 W");
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 18.3.2.1 step 9, 9.2.5.2.1.1, 9.2.5.4.1.2 and 18.3.1.1: the MCData-Info and SDP parts of a
// pre-established session.
void test_pre_established_parts() {
  using mcx::client_rules::mcdata_communication_state;
  using mcx::client_rules::mcdata_info_with_any_ext;
  const std::string bare = "<mcdatainfo><mcdata-Params><request-type>x</request-type></mcdata-Params></mcdatainfo>";
  const auto added = mcdata_info_with_any_ext(bare, "<pre-established-session-ind>true</pre-established-session-ind>");
  check(added == "<mcdatainfo><mcdata-Params><request-type>x</request-type><anyExt><pre-established-session-ind>true"
                 "</pre-established-session-ind></anyExt></mcdata-Params></mcdatainfo>",
        "anyExt added to mcdata-Params");
  const auto again = mcdata_info_with_any_ext(added, "<a>1</a>");
  check(again.find("</pre-established-session-ind><a>1</a></anyExt>") != std::string::npos, "into the existing anyExt");
  bool threw = false;
  try {
    (void)mcdata_info_with_any_ext("<mcdatainfo/>", "<a/>");
  } catch (const std::invalid_argument &) {
    threw = true;
  }
  check(threw, "no mcdata-Params refused");
  const std::string trimmed = "<anyExt><mcdata-communication-state> establish-success </mcdata-communication-state>";
  check(mcdata_communication_state(trimmed) == "establish-success", "communication state read, trimmed");
  check(mcdata_communication_state("<m:mcdata-communication-state>terminate request</m:mcdata-communication-state>") ==
            "terminate-request",
        "TS 37.579-7 spelling read as terminate-request");
  check(mcdata_communication_state("<anyExt/>").empty(), "no communication state");
  const auto ice = mcx::client_rules::msrp_ice_attributes("uf", "pw", "10.0.0.1", 4000);
  check(ice == "a=ice-ufrag:uf\r\na=ice-pwd:pw\r\na=candidate:1 1 TCP 2124414975 10.0.0.1 4000 typ host tcptype "
               "passive\r\n",
        "ICE attributes of the MSRP listener");
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 6.2.8.1.16, 9.2.5.2.1.1 (re-INVITE 3)), 6.2.8.1.17 and 6.2.8.1.18: the priority states of a
// communication over a pre-established session, granted and released.
void test_pre_priority_states() {
  using mcx::client_rules::McdataPriorityStates;
  using mcx::client_rules::pre_group_priority_granted;
  using mcx::client_rules::pre_private_priority_granted;
  using mcx::client_rules::priority_released;
  // an emergency group request with an alert: MDEGC 2, MDEG 4, MDEA 2
  McdataPriorityStates requested{4, 2, 2, 1, 1, 1, 1};
  auto s = pre_group_priority_granted(requested, std::nullopt, std::nullopt, std::nullopt);
  check(s.mdeg == 2 && s.mdegc == 3 && s.mdea == 3, "6.2.8.1.16 1)a), 1)b)i): no indications grant the emergency");
  s = pre_group_priority_granted(requested, true, std::nullopt, false);
  check(s.mdeg == 2 && s.mdegc == 3 && s.mdea == 1, "6.2.8.1.16 1)b)ii): <alert-ind> false: MDEA 1");
  s = pre_group_priority_granted(requested, false, std::nullopt, std::nullopt);
  check(s.mdeg == 4 && s.mdegc == 2, "6.2.8.1.16 1)a): <emergency-ind> false grants nothing");
  s = pre_group_priority_granted(requested, true, false, std::nullopt);
  check(s.mdeg == 4 && s.mdegc == 2, "6.2.8.1.16 1)a): an <imminentperil-ind> present grants nothing");
  // an imminent peril group request: MDIGC 2, MDIG 4
  const McdataPriorityStates imminent{1, 1, 1, 4, 2, 1, 1};
  s = pre_group_priority_granted(imminent, std::nullopt, std::nullopt, std::nullopt);
  check(s.mdig == 2 && s.mdigc == 3 && s.mdeg == 1, "6.2.8.1.16 2)a): MDIG 2, MDIGC 3");
  s = pre_group_priority_granted(imminent, std::nullopt, true, std::nullopt);
  check(s.mdig == 2 && s.mdigc == 3, "6.2.8.1.16 2)a): <imminentperil-ind> true");
  s = pre_group_priority_granted(imminent, true, false, std::nullopt);
  check(s.mdeg == 2 && s.mdigc == 1 && s.mdig == 1, "6.2.8.1.16 2)b): at the group's emergency level");
  // one-to-one: MDEPC 2, MDEPP 3
  const McdataPriorityStates priv{1, 1, 1, 1, 1, 2, 3};
  s = pre_private_priority_granted(priv);
  check(s.mdepc == 3 && s.mdepp == 2, "9.2.5.2.1.1 3)a): MDEPP 2, MDEPC 3");
  check(pre_private_priority_granted({}).mdepc == 1, "9.2.5.2.1.1 3)a): no request, no grant");
  // released while still being established
  s = priority_released(requested);
  check(s.mdegc == 1 && s.mdeg == 1 && s.mdea == 1, "6.2.8.1.17 1): MDEGC 1, MDEG 1, MDEA 1");
  s = priority_released(imminent);
  check(s.mdigc == 1 && s.mdig == 1, "6.2.8.1.17 2): MDIGC 1, MDIG 1");
  s = priority_released(priv);
  check(s.mdepc == 1 && s.mdepp == 1, "6.2.8.1.18 1): MDEPC 1, MDEPP 1");
  // released once granted: the group's in-progress state stays
  s = priority_released(pre_group_priority_granted(requested, true, std::nullopt, true));
  check(s.mdeg == 2 && s.mdegc == 1 && s.mdea == 3, "a granted emergency: MDEG 2 and the alert kept");
  s = priority_released(pre_group_priority_granted(imminent, std::nullopt, true, std::nullopt));
  check(s.mdig == 2 && s.mdigc == 1, "a granted imminent peril: MDIG 2 kept");
}

//------------------------------------------------------------------------------
// TS 24.282 clause 13.2.4.5.2.2 3)a) and 4): the <mcdata-controller-psi> of an FD HTTP TERMINATION message.
void test_extension_controller_psi() {
  using mcx::client_rules::extension_controller_psi;
  const std::string psi = "sip:mcdata-server@example.org";
  const std::string controller = "sip:mcdata-controller@example.org";
  check(extension_controller_psi(true, controller, psi) == controller,
        "13.2.4.5.2.2 3)a): the PSI stored from the intent to release wins");
  check(extension_controller_psi(true, "", psi) == psi,
        "13.2.4.5.2.2 3)a), 4): none stored, the MCData PSI the MESSAGE goes to");
  check(extension_controller_psi(false, controller, psi).empty(), "a release or cancel carries no controller PSI");
  check(extension_controller_psi(false, "", psi).empty(), "a release without a stored PSI carries none either");
}

//------------------------------------------------------------------------------
// TS 24.379 annex G.5 with clauses 12.1.1.3 1), 2) b) and 10.1.1.2.1.1 1), 2): the client's own emergency alert, and
// whether a group call is an emergency group call.
void test_own_alert() {
  using mcx::client_rules::group_call_emergency;
  using mcx::client_rules::own_alert_after_notice;
  const std::string me = "sip:alice.mcptt@example.org", other = "sip:bob.mcptt@example.org";
  // a notice of an alert in this user's name (another client of the user, or kept by the server, clause 12.1.3.4)
  check(!own_alert_after_notice(false, true, std::nullopt, me, me), "12.1.1.3 1): a notice in our name is only shown");
  check(!own_alert_after_notice(false, true, true, me, me), "12.1.1.3 1), 3): nor with <emergency-ind> true");
  check(own_alert_after_notice(true, true, std::nullopt, other, me), "another user's alert leaves ours");
  check(!own_alert_after_notice(true, false, std::nullopt, me, me), "12.1.1.3 2) b): our alert cancelled: MEA 1");
  check(own_alert_after_notice(true, false, std::nullopt, other, me), "another user's alert cancelled leaves ours");
  check(own_alert_after_notice(true, false, true, me, me), "<alert-ind> false with <emergency-ind> true: kept");
  check(own_alert_after_notice(true, std::nullopt, false, me, me), "no <alert-ind>: kept");
  // 10.1.1.2.1.1 1): requested, or the MCPTT emergency state set by our own outstanding alert; else 2) imminent peril
  check(group_call_emergency(true, false, false) && group_call_emergency(true, true, false), "requested emergency");
  check(group_call_emergency(false, false, true), "10.1.1.2.1.1 1): our own alert outstanding: emergency");
  check(!group_call_emergency(false, false, false), "10.1.1.2.1.1 2): no own alert: imminent peril or normal call");
  check(!group_call_emergency(false, true, true), "a chat join stays as requested");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.3 2) b) with annex G.1 / G.5: the user's own alert cancelled by an authorised user, another
// user's alert cancelled, and the receipt of the user's own cancel (clause 12.1.1.2 1)).
void test_alert_notice_effect() {
  using mcx::client_rules::alert_notice_effect;
  const std::string me = "sip:alice.mcptt@example.org", other = "sip:bob.mcptt@example.org",
                    dispatcher = "sip:dispatch.mcptt@example.org";
  // our alert (MEA 3) cancelled by the dispatcher: <alert-ind> false, <originated-by> us, from the dispatcher
  auto e = alert_notice_effect(true, false, std::nullopt, false, me, dispatcher, me);
  check(!e.own_alert && e.clear_emergency && e.cancelled_by_other,
        "12.1.1.3 2) b), G.1: authorised cancel of our alert: MEA 1, MCPTT emergency state cleared, user told");
  e = alert_notice_effect(true, false, false, false, me, dispatcher, me);
  check(!e.own_alert && e.clear_emergency && e.cancelled_by_other, "2) b) with <emergency-ind> false (2) c))");
  e = alert_notice_effect(true, false, true, false, me, dispatcher, me);
  check(!e.own_alert && e.clear_emergency && e.cancelled_by_other, "2) b) whatever <emergency-ind> says");
  // no alert of ours outstanding: nothing to clear (the MCPTT emergency state is not the alert's)
  e = alert_notice_effect(false, false, std::nullopt, false, me, dispatcher, me);
  check(!e.own_alert && !e.clear_emergency && !e.cancelled_by_other, "no own alert: the emergency state stays");
  // another user's alert cancelled: ours and our emergency state stay
  e = alert_notice_effect(true, false, std::nullopt, false, other, dispatcher, me);
  check(e.own_alert && !e.clear_emergency && !e.cancelled_by_other, "another user's alert cancelled: ours kept");
  e = alert_notice_effect(true, false, false, false, other, dispatcher, me);
  check(e.own_alert && !e.clear_emergency && !e.cancelled_by_other, "... also with <emergency-ind> false");
  e = alert_notice_effect(true, false, std::nullopt, false, "", other, me);
  check(e.own_alert && !e.clear_emergency && !e.cancelled_by_other, "... without <originated-by> (originator B)");
  // the receipt of our own cancel (12.1.1.2 1)): MEA 1 and the MCPTT emergency state cleared; not a third party's
  e = alert_notice_effect(true, false, std::nullopt, true, "", me, me);
  check(!e.own_alert && e.clear_emergency && !e.cancelled_by_other, "12.1.1.2 1) a), b): our own cancel");
  e = alert_notice_effect(true, false, std::nullopt, true, me, me, me);
  check(!e.own_alert && e.clear_emergency && !e.cancelled_by_other, "... naming ourselves in <originated-by>");
  // notices of alerts in progress never touch our state (P.3.5)
  e = alert_notice_effect(false, true, std::nullopt, false, "", me, me);
  check(!e.own_alert && !e.clear_emergency && !e.cancelled_by_other, "12.1.1.3 1): a notice in our name only shown");
  e = alert_notice_effect(true, true, std::nullopt, false, "", other, me);
  check(e.own_alert && !e.clear_emergency && !e.cancelled_by_other, "another user's alert leaves ours");
  e = alert_notice_effect(true, std::nullopt, false, false, "", other, me);
  check(e.own_alert && !e.clear_emergency && !e.cancelled_by_other, "no <alert-ind>: kept");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.2.4: a SIP INFO request with a <release-reason> in the pre-established session's dialog.
void test_ambient_release_info() {
  using mcx::client_rules::ambient_release_info;
  const std::string reason = "call-request-for-listened-to-client";
  check(!ambient_release_info("", reason, "listening"), "11.1.6.2.2.4: an INFO without the g.3gpp.mcptt-info package");
  check(!ambient_release_info("g.3gpp.mcvideo-info", reason, "listening"), "11.1.6.2.2.4: another Info-Package");
  check(!ambient_release_info("g.3gpp.mcptt-info", "", "listening"), "11.1.6.2.2.4: no <release-reason>");
  const auto listening = ambient_release_info("g.3gpp.mcptt-info", reason, "listening");
  check(listening && listening->status == 200, "11.1.6.2.2.4 3): 200 (OK) to the listening user's INFO");
  check(listening && listening->indicate, "11.1.6.2.2.4 2): the listening user is told the call is being terminated");
  check(listening && listening->keep_reason, "11.1.6.2.2.4 4): the reason kept for clause 11.1.6.2.2.5");
  const auto listened_to = ambient_release_info("g.3gpp.mcptt-info", reason, "listened-to");
  check(listened_to && listened_to->status == 200, "11.1.6.2.2.4 3): 200 (OK) to the listened-to user's INFO");
  check(
      listened_to && !listened_to->indicate,
      "TS 24.379 11.1.6.2.2.4 p1 1): the listened-to user's INFO with a <release-reason>: no indication that the call "
      "is being terminated");
  check(listened_to && listened_to->keep_reason, "11.1.6.2.2.4 4): the listened-to user's reason kept");
  const auto no_call = ambient_release_info("g.3gpp.mcptt-info", "administrator-action", "");
  check(no_call && no_call->status == 200 && !no_call->indicate && !no_call->keep_reason,
        "11.1.6.2.2.4 3): 200 (OK) without an ambient call over the session, nothing else");
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 6.2.8.1.21 to 6.2.8.1.27: the priority ad hoc group call states (annex G.14 to G.18).
void test_adhoc_priority_states() {
  using mcx::client_rules::AdhocPriorityStates;
  using namespace mcx::client_rules;
  const auto emergency = adhoc_priority_requested({}, "emergency");
  check(emergency.meagc == 2 && emergency.meag == 4, "6.2.8.1.21 3), 4): MEAGC 2, MEAG 4");
  const auto imminent = adhoc_priority_requested({}, "imminent");
  check(imminent.miagc == 2 && imminent.miag == 4, "6.2.8.1.25 1)b), c): MIAGC 2, MIAG 4");
  check(adhoc_priority_requested({1, 2, 1, 1}, "imminent").miagc == 1,
        "6.2.8.1.25 1): not in MEAG 1 (the group in an emergency): no imminent peril request");
  check(adhoc_priority_requested({}, "normal") == AdhocPriorityStates{}, "a normal call leaves the states");
  // 6.2.8.1.26: the re-INVITE in the pre-established session
  auto s = adhoc_pre_priority_reinvite(emergency, std::nullopt, std::nullopt);
  check(s.meag == 2 && s.meagc == 3, "6.2.8.1.26 1)a)i), ii): no indications: MEAG 2, MEAGC 3");
  s = adhoc_pre_priority_reinvite(emergency, true, std::nullopt);
  check(s.meag == 2 && s.meagc == 3, "6.2.8.1.26 1)a): <adhoc-emergency-ind> \"true\": MEAG 2, MEAGC 3");
  s = adhoc_pre_priority_reinvite(emergency, false, std::nullopt);
  check(s == emergency, "6.2.8.1.26 1)a): <adhoc-emergency-ind> \"false\" grants nothing");
  s = adhoc_pre_priority_reinvite(emergency, true, false);
  check(s == emergency, "6.2.8.1.26 1)a): an <imminentperil-ind> present grants nothing");
  s = adhoc_pre_priority_reinvite(imminent, std::nullopt, std::nullopt);
  check(s.miagc == 3 && s.miag == 2, "6.2.8.1.26 2)a)i), ii): no <imminentperil-ind>: MIAGC 3, MIAG 2");
  s = adhoc_pre_priority_reinvite(imminent, std::nullopt, true);
  check(s.miagc == 3 && s.miag == 2, "6.2.8.1.26 2)a): <imminentperil-ind> \"true\": MIAGC 3, MIAG 2");
  s = adhoc_pre_priority_reinvite(imminent, true, false);
  check(s.meag == 2 && s.miagc == 1 && s.miag == 1,
        "6.2.8.1.26 2)b): <imminentperil-ind> \"false\", <adhoc-emergency-ind> \"true\": MEAG 2 (denied: MIAGC 1)");
  check(adhoc_pre_priority_reinvite({}, true, true) == AdhocPriorityStates{},
        "6.2.8.1.26: no request outstanding, no change");
  // 6.2.8.1.22 (on demand) and 6.2.8.1.23
  s = adhoc_priority_granted(emergency);
  check(s.meag == 2 && s.meagc == 3 && s.miagc == 1 && s.miag == 1, "6.2.8.1.22 1)a) to c)");
  s = adhoc_priority_granted(imminent);
  check(s.miagc == 3 && s.miag == 2, "6.2.8.1.22 2)a), b)");
  check(adhoc_priority_refused(emergency) == AdhocPriorityStates{}, "6.2.8.1.23 1)a), b): MEAGC 1, MEAG 1");
  check(adhoc_priority_refused(imminent) == AdhocPriorityStates{}, "6.2.8.1.23 2)a), b): MIAG 1, MIAGC 1");
  // 6.2.8.1.27
  check(adhoc_priority_released(emergency) == AdhocPriorityStates{}, "6.2.8.1.27 1)a), b)");
  check(adhoc_priority_released(imminent) == AdhocPriorityStates{}, "6.2.8.1.27 2)a), b)");
  check(adhoc_priority_released(adhoc_pre_priority_reinvite(emergency, std::nullopt, std::nullopt)) ==
            AdhocPriorityStates{},
        "6.2.8.1.27 3)a), b): a granted emergency call: MEAG 1, MEAGC 1");
  check(adhoc_priority_released(adhoc_pre_priority_reinvite(imminent, std::nullopt, std::nullopt)) ==
            AdhocPriorityStates{},
        "6.2.8.1.27 4)a), b): a granted imminent peril call: MIAG 1, MIAGC 1");
  check(meagc_name(3) == "MEAGC 3: emergency-call-granted" && miag_name(4) == "MIAG 4: confirm-pending",
        "annex G.14, G.18: the state names");
  // 17.2.2.2.1 first paragraph
  check(!adhoc_service_allows(std::nullopt, "service-config"), "17.2.2.2.1: no service configuration read: not allowed");
  check(!adhoc_service_allows(false, "service-config"), "17.2.2.2.1: <allow-adhoc-group-call-support> absent or false");
  check(adhoc_service_allows(true, "service-config"), "17.2.2.2.1: <allow-adhoc-group-call-support> \"true\"");
  check(adhoc_service_allows(false, "assume"), "mcptt.adhoc_support \"assume\" (lab aid)");
  // 17.2.2.2.1 2xx steps 1, 2 with 17.3.2.2.1 2xx steps 1 to 3: the Connect before the REFER's 2xx (as the
  // participating function sends them) and the other way round: the security check once, on the second arrival.
  AdhocPreSessionSetup connect_first;
  check(!adhoc_setup_connected(connect_first), "17.3.2.2.1: the Connect first: the check waits for the 2xx");
  check(adhoc_setup_answered(connect_first), "17.2.2.2.1 2xx step 2: the 2xx after the Connect: check now");
  check(!adhoc_setup_answered(connect_first) && !adhoc_setup_connected(connect_first), "checked once");
  AdhocPreSessionSetup answer_first;
  check(!adhoc_setup_answered(answer_first), "the 2xx first: the check waits for the Connect");
  check(adhoc_setup_connected(answer_first), "the Connect after the 2xx: check now");
}

//------------------------------------------------------------------------------
// TS 24.282 clauses 21.2.2.1 and 21.2.18.1 (OMA NMS clauses 6.8 and 6.14.3): the SelectionCriteria of a message store
// search and the query of a folder's content.
static void test_store_search() {
  using mcx::client_rules::store_folder_query;
  using mcx::client_rules::store_search;
  auto search = store_search({"From=sip:a@mcx.test", "flag=\\Seen", "noflag=\\Flagged"});
  check(search.logical == "And" && search.criteria.size() == 3 && search.sort.empty() && !search.max_entries,
        "three criteria, And by default");
  check(search.criteria[0].type == "Attribute" && search.criteria[0].name == "From" &&
            search.criteria[0].value == "sip:a@mcx.test",
        "an attribute criterion");
  check(search.criteria[1].type == "Flag" && search.criteria[1].name == "\\Seen" && search.criteria[1].value == "true",
        "a flag that is set: its name, value true");
  check(search.criteria[2].type == "Flag" && search.criteria[2].name == "\\Flagged" &&
            search.criteria[2].value == "false",
        "a flag that is not set: value false");
  search = store_search({"since=2026-01-01T00:00:00Z", "before=2026-02-01T00:00:00Z", "or", "word=squad", "text=rep",
                         "file=plan.txt"});
  check(search.logical == "Or" && search.criteria.size() == 4 && search.criteria[0].type == "WholeWord" &&
            search.criteria[1].type == "AllTextAttributes" && search.criteria[2].type == "FileName" &&
            search.criteria[3].type == "Date" &&
            search.criteria[3].value == "minDate=2026-01-01T00:00:00Z&maxDate=2026-02-01T00:00:00Z",
        "a date range is one Date criterion");
  check(store_search({"before=2026-02-01T00:00:00Z"}).criteria[0].value == "maxDate=2026-02-01T00:00:00Z" &&
            store_search({"since=2026-01-01T00:00:00Z"}).criteria[0].value == "minDate=2026-01-01T00:00:00Z",
        "minDate or maxDate alone");
  search = store_search({"not", "scope=f1", "flat", "sort=date", "sort=From:asc", "sort=urn:x:desc", "max=2",
                         "cursor=s2"});
  check(search.logical == "Not" && search.criteria.empty() && search.scope == "f1" && search.non_recursive &&
            search.max_entries == 2 && search.cursor == "s2",
        "operator, scope, batch");
  check(search.sort.size() == 3 && search.sort[0].type == "Date" && search.sort[0].order == "Descending" &&
            search.sort[1].type == "Attribute" && search.sort[1].name == "From" && search.sort[1].order == "Ascending" &&
            search.sort[2].name == "urn:x" && search.sort[2].order == "Descending",
        "sort criteria, descending by default");
  for (const auto *bad : {"Seen", "=x", "max=two", "sort="}) {
    bool refused = false;
    try {
      (void)store_search({bad});
    } catch (const std::invalid_argument &) {
      refused = true;
    }
    check(refused, bad);
  }
  check(store_folder_query({}) == "?listFilter=All&path=Yes", "a folder's content: everything, with its path");
  check(store_folder_query({"objects", "max=2", "cursor=3"}, "3") ==
            "?listFilter=Objects&path=Yes&maxEntries=2&fromCursor=3",
        "a batch of a folder's objects");
  check(store_folder_query({"subfolders", "counts"}).starts_with("?listFilter=Subfolders&path=Yes&attrFilter=MsgCount&"),
        "the computed attributes");
  bool refused = false;
  try {
    (void)store_folder_query({"everything"});
  } catch (const std::invalid_argument &) {
    refused = true;
  }
  check(refused, "an unknown folder word");
}

int main() {
  test_store_search();
  Clause_9_2_1_4_CskRenewalDue();
  Clause_9_2_1_2_ReplacedCskAccepted();
  test_application_priority();
  test_alert_notice_effect();
  test_own_alert();
  test_call_floor_ssrcs();
  test_floor_multiplexing();
  test_call_key_group();
  test_adhoc_security();
  test_mcdata_adhoc_security();
  test_data_pck_end();
  test_notifiers();
  test_has_warning();
  test_refresh_refusal();
  test_token_renewal();
  test_oidc_scope();
  test_percent_decode();
  test_control_unescape();
  test_profile_groups();
  test_floor_and_audio();
  test_rtp_sequence();
  test_rtp_reordering();
  test_authorization_retry();
  test_alias_outcome();
  test_counts_as_affiliated();
  test_affiliation_change();
  test_implicit_word();
  test_answer_parameters();
  test_reg_event_rules();
  test_mc_priorities();
  test_sds_payloads();
  test_pre_established_parts();
  test_pre_priority_states();
  test_adhoc_priority_states();
  test_ambient_release_info();
  test_extension_controller_psi();
  if (failures) std::fprintf(stderr, "%d check(s) failed\n", failures);
  return failures ? 1 : 0;
}
