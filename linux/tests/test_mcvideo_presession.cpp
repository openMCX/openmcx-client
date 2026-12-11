//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCVideo client's calls over a pre-established session (decision D3 of the TS 24.281 step 6;
// mcvideo/pre_established.cpp), item by item: the ambient viewing call (TS 24.281 clause 15.2.2.1), its release
// (clauses 15.2.2.3, 6.2.5.2) and the participating function's release of it (clauses 15.2.2.4, 15.2.2.5), the call
// replacing the session (clause 6.2.3.1.1 steps 6) and 9), clause 15.2.2.2), the ad hoc group call within the session
// (clauses 22.2.2.2.1, 22.2.2.2.2, 6.2.8.1.24), its release, leave and rejoin (clauses 22.2.3.2.1, 22.2.4.2.1,
// 22.2.5.2.1).
//
// The Client is driven in-process (tests/client_harness.hpp): the session is set up by the client's own
// "mcvideo-pre-establish" (the INVITE answered as the participating function answers it), then the user's request or
// the server's request, and what was sent (the recording SIP engine), the answer, the status and the events (the
// indications the client gives its user, test_mcvideo_calls.cpp) asserted. The REFERs are read back with the
// participating function's own parser (mcx::parse_pre_established_refer, as the server reads them).
//
// Specifications: TS 24.281 V19.6.0 (Rel-19), RFC 3515, RFC 4488, RFC 4538, RFC 3891, RFC 3326, RFC 2392, RFC 5366.

#include "client_harness.hpp"

namespace {

using harness::check;
using mcx::Client;
using mcx::McpttInfo;
using mcx::SipCallState;
using mcx::SipMessage;

const std::string alice = "sip:alice.mcvideo@mcx.test", bob = "sip:bob.mcvideo@mcx.test",
                  carol = "sip:carol.mcvideo@mcx.test", service = "sip:mcvideo@mcx.test",
                  vgroup = "sip:video@mcx.test", pre_target = "sip:mcvideo@mcx.test;mcvideo-pre-established",
                  session_uri = "sip:mcvideo@mcx.test;mcptt-pre-session=abc123",
                  call_identity = "sip:mcvideo@mcx.test;session=call-1";

// The client's call ports and the session's own (mcvideo.pre_established_media default: the call ports + 10).
unsigned base_port = 0;

std::unique_ptr<Client> pre_client(bool adhoc_supported = true) {
  static unsigned instance = 0;
  const unsigned base = 30000 + static_cast<unsigned>(getpid() % 100) * 240 + (++instance % 6) * 40;
  base_port = base;
  auto c = harness::client([base](mcx::Json &cfg) {
    cfg["server_address"] = "127.0.0.1";
    cfg["media"]["rtp_port"] = base + 20;
    cfg["media"]["floor_port"] = base + 24;
    cfg["mcvideo"] = {{"user_id", alice},
                      {"service_uri", service},
                      {"group_id", vgroup},
                      {"conference_auto_subscribe", false},
                      {"pre_established", true},
                      {"media", {{"audio_port", base}, {"video_port", base + 2}, {"control_port", base + 4}}}};
  });
  c->mcvideo_authorized_ = c->mcvideo_affiliated_ = true;
  c->mcvideo_selected_group_ = vgroup;
  c->preconfigured_use_only_[vgroup] = false;
  c->service_priorities_["mcvideo"] = {{"emergency", "mcpttp.15"}, {"imminent", "mcpttp.14"}, {"normal", "mcpttp.8"}};
  c->service_adhoc_["mcvideo"].supported = adhoc_supported;
  c->mcvideo_profile_ = {{"user_id", alice},
                         {"actions",
                          {"allow-request-remote-initiated-ambient-viewing",
                           "allow-request-locally-initiated-ambient-viewing", "allow-emergency-adhoc-group-call",
                           "allow-imminent-peril-adhoc-group-call"}}};
  return c;
}

// The participating function's MCVideo media (transmission control, video).
mcx::MediaDescription server_media() {
  mcx::MediaDescription m;
  m.control = mcx::MediaControl::transmission;
  m.address = m.floor_address = "127.0.0.1";
  m.audio_port = 33000;
  m.rtcp_port = 33001;
  m.floor_port = 33002;
  m.floor_ssrc = 0x5151;
  m.audio_ssrc = 0x3333;
  mcx::VideoMedia video;
  video.port = 33004;
  video.rtcp_port = 33005;
  video.ssrc = 0x4444;
  m.video = video;
  return m;
}

// Helper: the session set up as the client does it: "mcvideo-pre-establish", the INVITE's 200 (OK) with the URI
// identifying the session in its Contact, its media, the dialog confirmed. Returns the session's dialog.
std::string establish(Client &c) {
  c.mcvideo_command("mcvideo-pre-establish");
  const auto *invite = mcx::fake_sip::last("INVITE");
  const auto dialog = invite ? invite->dialog : std::string{};
  harness::answer_last("INVITE", harness::response(200, {{"Contact", "<" + session_uri + ">"}}));
  mcx::fake_sip::callbacks().on_media(dialog, server_media());
  mcx::fake_sip::callbacks().on_call_state(dialog, SipCallState::confirmed, 200);
  return dialog;
}

SipMessage server_request(const std::string &method, const std::string &dialog, std::vector<mcx::SipHeader> headers,
                          const std::optional<McpttInfo> &info) {
  SipMessage m;
  m.method = method;
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = service;
  m.to_uri = "sip:alice@mcx.test";
  m.call_id = m.dialog_id = dialog;
  m.source_address = "127.0.0.1";
  m.headers = std::move(headers);
  m.headers.push_back({"P-Asserted-Identity", "<" + service + ">"});
  if (info) {
    m.content_type = mcx::mcvideo_service.info_mime;
    m.body = mcx::service_info_xml(*info, mcx::mcvideo_service);
    m.parts = {{m.content_type, m.body}};
  }
  return m;
}

// Helper: the client's scheduled tasks run (as its run loop does).
void drain(Client &c) {
  while (!c.pending_.empty()) {
    auto tasks = std::move(c.pending_);
    c.pending_.clear();
    for (auto &task : tasks) task();
  }
}

bool refused_command(Client &c) {
  try {
    c.mcvideo_pre_establish();
    return false;
  } catch (const std::exception &) {
    return true;
  }
}

// Helper: the kinds of the events the client writes while [run] runs.
template <class Run> std::vector<std::string> events_of(Run run) {
  std::ostringstream out;
  auto *previous = std::cout.rdbuf(out.rdbuf());
  try {
    run();
  } catch (...) {
    std::cout.rdbuf(previous);
    throw;
  }
  std::cout.rdbuf(previous);
  std::vector<std::string> kinds;
  std::istringstream lines(out.str());
  for (std::string line; std::getline(lines, line);) {
    try {
      kinds.push_back(mcx::Json::parse(line).value("event", ""));
    } catch (const std::exception &) {
    }
  }
  return kinds;
}

bool contains(const std::vector<std::string> &kinds, std::string_view kind) {
  return std::find(kinds.begin(), kinds.end(), kind) != kinds.end();
}

// The user indications of an MCVideo call (test_mcvideo_calls.cpp).
bool indicates_call(const std::vector<std::string> &kinds) {
  for (const auto *kind : {"mcvideo_call_invited", "mcvideo_call_active", "mcvideo_transmission_granted",
                           "mcvideo_call_ended", "mcvideo_call_ringing", "mcvideo_call_releasing"})
    if (contains(kinds, kind)) return true;
  return false;
}

std::string header(const mcx::fake_sip::Sent *sent, std::string_view name) {
  if (!sent) return {};
  return std::string(mcx::get_header(sent->headers, name));
}

std::size_t header_count(const mcx::fake_sip::Sent *sent, std::string_view name) {
  if (!sent) return 0;
  return static_cast<std::size_t>(std::count_if(sent->headers.begin(), sent->headers.end(),
                                                [&](const mcx::SipHeader &h) { return h.name == name; }));
}

bool has_header_value(const std::vector<mcx::SipHeader> &headers, std::string_view name, std::string_view part) {
  return std::any_of(headers.begin(), headers.end(), [&](const mcx::SipHeader &h) {
    return h.name == name && h.value.find(part) != std::string::npos;
  });
}

// The session's Target-Dialog as the recording engine identifies its dialog (RFC 4538: call-id;local-tag;remote-tag).
std::string target_dialog(const std::string &dialog) {
  return mcx::target_dialog_value(mcx::DialogIdentifiers{dialog, "local-tag", "remote-tag"});
}

std::optional<mcx::PreEstablishedReferRequest> read_refer(const mcx::fake_sip::Sent *refer) {
  if (!refer) return std::nullopt;
  try {
    return mcx::parse_pre_established_refer(refer->headers, refer->parts);
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

std::optional<McpttInfo> info_in(const std::vector<mcx::BodyPart> &parts) {
  for (const auto &part : parts)
    if (part.content_type == mcx::mcvideo_service.info_mime)
      return mcx::parse_service_info(part.body, mcx::mcvideo_service);
  return std::nullopt;
}

//------------------------------------------------------------------------------
// The session itself (TS 24.379 clause 8.2.1 adapted; TS 24.281 clause 22.2.2.2 Editor's Note): an INVITE to the PSI
// identifying pre-established session set-up with an MCVideo SDP offer only, on the session's own ports.
void test_establish() {
  auto c = pre_client();
  const auto dialog = establish(*c);
  const auto *invite = mcx::fake_sip::last("INVITE");
  check(invite && invite->target == pre_target && invite->parts.empty() && invite->media && invite->media->video &&
            invite->media->control == mcx::MediaControl::transmission && invite->media->audio_port == base_port + 10,
        "pre-established session: INVITE to the PSI, MCVideo SDP offer only, on the session's ports");
  check(c->mcvideo_pre_ && c->mcvideo_pre_->state == "established" && c->mcvideo_pre_->uri == session_uri,
        "pre-established session: established, the Contact of the 200 (OK) its URI");
  check(c->mcvideo_pre_usable(), "pre-established session: usable for a call");
  // Disabled: the command is refused.
  auto off = harness::client([](mcx::Json &cfg) {
    cfg["mcvideo"] = {{"user_id", alice}, {"service_uri", service}, {"group_id", vgroup},
                      {"media", {{"audio_port", 39100}, {"video_port", 39102}, {"control_port", 39104}}}};
  });
  off->mcvideo_authorized_ = true;
  check(refused_command(*off), "pre-established session: refused without mcvideo.pre_established");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.2.1 (remotely initiated), the 2xx (p8), the release (clause 15.2.2.3 with clause 6.2.5.2).
void test_ambient_remote() {
  auto c = pre_client();
  const auto dialog = establish(*c);
  const auto invites = mcx::fake_sip::count("INVITE");
  c->mcvideo_command("mcvideo-ambient " + bob + " remote");
  const auto *refer = mcx::fake_sip::last("REFER");
  check(refer && mcx::fake_sip::count("INVITE") == invites,
        "TS 24.281 15.2.2.1 p3: within the pre-established session the ambient viewing call is a SIP REFER request "
        "outside a dialog (no INVITE)");
  check(refer && refer->target == session_uri,
        "TS 24.281 15.2.2.1 p5 1): the Request-URI the public service identity identifying the pre-established "
        "session");
  check(header(refer, "Refer-Sub") == "false", "TS 24.281 15.2.2.1 p5 2): Refer-Sub \"false\"");
  check(header(refer, "Supported") == "norefersub" && header(refer, "Require") == "multiple-refer",
        "TS 24.281 15.2.2.1 p5 3), 4) (D-31): Supported \"norefersub\", Require \"multiple-refer\"");
  check(header(refer, "P-Preferred-Service") == "urn:urn-7:3gpp-service.ims.icsi.mcvideo",
        "TS 24.281 15.2.2.1 p5 6): P-Preferred-Service the MCVideo ICSI");
  const auto refer_to = mcx::parse_refer_to(header(refer, "Refer-To"));
  const bool cid_names_list =
      refer && !refer_to.content_id.empty() &&
      std::any_of(refer->parts.begin(), refer->parts.end(), [&](const mcx::BodyPart &p) {
        return p.content_type == mcx::resource_lists_mime && p.content_id == refer_to.content_id;
      });
  check(cid_names_list, "TS 24.281 15.2.2.1 p5 7): the Refer-To a cid URL naming the application/resource-lists+xml "
                        "body, whose Content-ID it is");
  const auto read = read_refer(refer);
  const auto info = read ? info_in(read->entry.body) : std::nullopt;
  check(read && read->entry_uris.size() == 1 && read->entry.target == bob && info,
        "TS 24.281 15.2.2.1 p5 8)a): a single <entry>, the targeted user's MCVideo ID, with an "
        "application/vnd.3gpp.mcvideo-info body in its hname \"body\"");
  check(info && info->session_type == "ambient-viewing", "TS 24.281 15.2.2.1 p5 8)a)i): <session-type> "
                                                         "\"ambient-viewing\"");
  check(info && info->ambient_listening_type == "remote-init",
        "TS 24.281 15.2.2.1 p5 8)a)iii): remotely initiated: <ambient-viewing-type> \"remote-init\"");
  check(read && has_header_value(read->entry.headers, "Priv-Answer-Mode", "Auto"),
        "TS 24.281 15.2.2.1 p5 8)b): Priv-Answer-Mode \"Auto\" in the entry's headers portion");
  check(read && std::none_of(read->entry.body.begin(), read->entry.body.end(),
                             [](const mcx::BodyPart &p) { return p.content_type == "application/sdp"; }),
        "TS 24.281 15.2.2.1 p5 8)c): without end-to-end security, no SDP in the entry");
  check(header(refer, "Target-Dialog") == target_dialog(dialog),
        "TS 24.281 15.2.2.1 p5 9): Target-Dialog identifying the pre-established session");
  // The final 2xx: the call established (no media plane message tells it here), the session identity in its Contact,
  // the release capability (annex D.3).
  const auto kinds = events_of([] {
    harness::answer_last("REFER",
                         harness::response(200, {{"Contact", "<" + call_identity + ">"},
                                                 {"Feature-Caps", "*;+g.3gpp.mcvideo.ambient-viewing-call-release"}}));
  });
  check(contains(kinds, "mcvideo_call_active") && c->mcvideo_call_ && c->mcvideo_call_->state == "active",
        "TS 24.281 15.2.2.1 p8 2): remotely initiated: the user told the ambient viewing call is established");
  const auto cache = c->status_.value("mcvideo_pre_ambient_cache", mcx::Json::object());
  check(cache.value("ambient_role", "") == "viewing",
        "TS 24.281 15.2.2.1 p8 3)b): \"remote-init\": \"viewing MCVideo user\" cached as the ambient viewing client "
        "role");
  check(cache.value("ambient_type", "") == "remote-init",
        "TS 24.281 15.2.2.1 p8 4): the <ambient-viewing-type> sent cached as the ambient viewing type");
  check(c->status_["mcvideo_pre_session"].value("in_use", false), "the call over the session holds its media");
  // Clause 15.2.2.3 (the user releases it, the capability received in the 2xx) -> clause 6.2.5.2.
  const auto refers = mcx::fake_sip::count("REFER");
  c->mcvideo_command("mcvideo-hangup");
  const auto *bye_refer = mcx::fake_sip::last("REFER");
  const auto bye_to = mcx::parse_refer_to(header(bye_refer, "Refer-To"));
  check(mcx::fake_sip::count("REFER") == refers + 1 && bye_to.method == "BYE" && mcx::fake_sip::count("BYE") == 0,
        "TS 24.281 15.2.2.3 p2 2): the release performs clause 6.2.5.2 (a REFER \"BYE\", no SIP BYE)");
  check(bye_refer && mcx::fake_sip::count("INVITE") == invites,
        "TS 24.281 6.2.5.2 p1 2): an initial SIP REFER request outside a dialog");
  check(bye_refer && bye_refer->target == session_uri,
        "TS 24.281 6.2.5.2 p1 3): the Request-URI the public service identity identifying the pre-established "
        "session");
  check(header(bye_refer, "Refer-Sub") == "false", "TS 24.281 6.2.5.2 p1 4): Refer-Sub \"false\"");
  check(header(bye_refer, "Supported") == "norefersub", "TS 24.281 6.2.5.2 p1 5): Supported \"norefersub\"");
  check(bye_to.uri == call_identity,
        "TS 24.281 6.2.5.2 p1 6): the Refer-To the MCVideo session identity to release (the call's)");
  check(bye_to.method == "BYE", "TS 24.281 6.2.5.2 p1 7): the \"method\" SIP URI parameter \"BYE\" in the Refer-To URI");
  check(header(bye_refer, "Target-Dialog") == target_dialog(dialog),
        "TS 24.281 6.2.5.2 p1 8): Target-Dialog identifying the pre-established session");
  check(bye_refer && bye_refer->handler && header_count(bye_refer, "Refer-To") == 1,
        "TS 24.281 6.2.5.2 p1 9): the SIP REFER request sent");
  harness::answer_last("REFER", harness::response(200));
  check(!c->mcvideo_call_ && !c->status_.contains("mcvideo_pre_ambient_cache"),
        "TS 24.281 15.2.2.3 p3 3)a), 3)b): on success the cached ambient viewing client role and type cleared");
  check(c->mcvideo_pre_ && c->mcvideo_pre_->audio && c->mcvideo_pre_usable(),
        "TS 24.281 6.2.5.2: the session preserved, its media back, usable again");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.2.1 (locally initiated: no indications, p6 2), p8 1), 3)a)), clause 15.2.2.3 step 1) (no release
// capability: no release), clause 15.2.2.4 and clause 15.2.2.5 (the participating function's SIP INFO).
void test_ambient_local() {
  auto c = pre_client();
  const auto dialog = establish(*c);
  std::vector<std::string> kinds = events_of([&] { c->mcvideo_command("mcvideo-ambient " + bob + " local"); });
  const auto read = read_refer(mcx::fake_sip::last("REFER"));
  const auto info = read ? info_in(read->entry.body) : std::nullopt;
  check(info && info->ambient_listening_type == "local-init",
        "TS 24.281 15.2.2.1 p5 8)a)ii): locally initiated: <ambient-viewing-type> \"local-init\"");
  const auto setup = events_of([] { harness::answer_last("REFER", harness::response(200)); });
  check(!indicates_call(kinds) && !indicates_call(setup) && c->mcvideo_call_ && c->mcvideo_call_->state == "active",
        "TS 24.281 15.2.2.1 p6 2): locally initiated: no indication to the user that the call setup is in progress");
  check(!contains(setup, "mcvideo_call_active") && contains(setup, "mcvideo_ambient_call_active"),
        "TS 24.281 15.2.2.1 p8 1): locally initiated: no indication that the ambient viewing call has been "
        "established");
  check(c->status_.value("mcvideo_pre_ambient_cache", mcx::Json::object()).value("ambient_role", "") == "viewed-to",
        "TS 24.281 15.2.2.1 p8 3)a): \"local-init\": \"viewed-to MCVideo user\" cached as the ambient viewing client "
        "role");
  // No g.3gpp.mcvideo.ambient-viewing-call-release in the 2xx: step 1) skips the rest (no REFER).
  const auto refers = mcx::fake_sip::count("REFER");
  bool refused = false;
  try {
    c->mcvideo_command("mcvideo-hangup");
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused && mcx::fake_sip::count("REFER") == refers && c->mcvideo_call_,
        "TS 24.281 15.2.2.3 p2 1)*1: without the g.3gpp.mcvideo.ambient-viewing-call-release feature-capability "
        "indicator, the rest of the steps skipped (no REFER)");
  // Clause 15.2.2.4: the participating function's SIP INFO with a <release-reason> in the session's dialog.
  McpttInfo release;
  release.release_reason = "call-request-for-viewed-to-client";
  mcx::SipResponse answer;
  const auto ended = events_of([&] {
    answer = c->incoming(server_request("INFO", dialog, {{"Info-Package", "g.3gpp.mcvideo-info"}}, release));
    drain(*c);
  });
  check(!indicates_call(ended), "TS 24.281 15.2.2.4 p1 1): \"viewed-to MCVideo user\": no indication that the "
                                "ambient viewing call is being terminated");
  check(answer.status_code == 200, "TS 24.281 15.2.2.4 p1 3): a SIP 200 OK response to the SIP INFO request");
  check(!c->mcvideo_call_ && !c->status_.contains("mcvideo_pre_ambient_cache") && c->mcvideo_pre_usable(),
        "TS 24.281 15.2.2.4 p1 4): clause 15.2.2.5: the call released, the session preserved, the cached role and "
        "type cleared");
  // The user releases a locally initiated call (with the capability): no indication of its end (clause 15.2.2.3 p3 1)).
  c->mcvideo_command("mcvideo-ambient " + bob + " local");
  harness::answer_last("REFER",
                       harness::response(200, {{"Feature-Caps", "*;+g.3gpp.mcvideo.ambient-viewing-call-release"}}));
  c->mcvideo_command("mcvideo-hangup");
  const auto end = events_of([] { harness::answer_last("REFER", harness::response(200)); });
  check(!c->mcvideo_call_ && !indicates_call(end),
        "TS 24.281 15.2.2.3 p3 1): \"viewed-to MCVideo user\": no indication that the ambient viewing call has been "
        "terminated");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.2.1 p1 and p2: without the right of the MCVideo user profile the user is informed and the
// procedure exits (no REFER within the session).
void test_ambient_rights() {
  auto c = pre_client();
  establish(*c);
  c->mcvideo_profile_ = {{"user_id", alice}, {"actions", mcx::Json::array()}};
  const auto refers = mcx::fake_sip::count("REFER");
  for (const auto *kind : {"remote", "local"}) {
    bool refused = false;
    const auto kinds = events_of([&] {
      try {
        c->mcvideo_command("mcvideo-ambient " + bob + " " + kind);
      } catch (const std::exception &) {
        refused = true;
      }
    });
    const bool informed = refused && (contains(kinds, "mcvideo_not_authorised") || contains(kinds, "client_error"));
    check(informed && mcx::fake_sip::count("REFER") == refers && c->mcvideo_pre_usable(),
          std::string(kind) == "remote"
              ? "TS 24.281 15.2.2.1 p1: without <allow-request-remote-initiated-ambient-viewing> the user is informed "
                "and the procedure exits (no REFER)"
              : "TS 24.281 15.2.2.1 p2: without <allow-request-locally-initiated-ambient-viewing> the user is informed "
                "and the procedure exits (no REFER)");
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 6.2.3.1.1 steps 6) and 9) with clause 15.2.2.2 (NOTE: the terminating client of an ambient viewing
// call receives an INVITE with Replaces when using a pre-established session).
void test_replaces() {
  auto c = pre_client();
  const auto dialog = establish(*c);
  McpttInfo info;
  info.session_type = "ambient-viewing";
  info.ambient_listening_type = "remote-init";
  info.calling_user = bob;
  info.request_uri = alice;
  auto invite = server_request("INVITE", "v-replacing",
                               {{"Priv-Answer-Mode", "Auto"},
                                {"Replaces", dialog + ";to-tag=local-tag;from-tag=remote-tag"},
                                {"Contact", "<" + call_identity + ">"}},
                               info);
  invite.remote_media = server_media();
  invite.remote_media->audio_port = 34000;
  const auto answer = c->incoming(invite);
  check(answer.status_code == 200 && c->mcvideo_call_ && c->mcvideo_call_->ambient_role == "viewed-to",
        "TS 24.281 15.2.2.2 p1: the terminating ambient viewing call follows clause 15.2.1.2 (answered automatically, "
        "the role cached)");
  check(answer.local_media && answer.local_media->audio_port == base_port + 10 && answer.local_media->video &&
            answer.local_media->video->port == base_port + 12 && answer.local_media->floor_port == base_port + 14,
        "TS 24.281 6.2.3.1.1 p1 6): Replaces: the SDP answer has the parameters used for the pre-established session "
        "it names");
  const auto byes = mcx::fake_sip::count("BYE");
  mcx::fake_sip::callbacks().on_call_state("v-replacing", SipCallState::confirmed, 200);
  const auto *bye = mcx::fake_sip::last("BYE");
  check(mcx::fake_sip::count("BYE") == byes + 1 && bye && bye->dialog == dialog,
        "TS 24.281 6.2.3.1.1 p1 9): Replaces: the pre-established session it names released (BYE in its dialog)");
  mcx::fake_sip::callbacks().on_call_state(dialog, SipCallState::disconnected, 200);
  check(!c->mcvideo_pre_ && c->mcvideo_call_ && c->mcvideo_call_->audio,
        "6.2.3.1.1: the call goes on with the session's media after the session's release");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.2.1, the REFER of an ad hoc group call within the session: by a list of users (7)), by
// criteria (8)), the mcvideo-info (10)), Target-Dialog (16)), Contact (17)).
void test_adhoc_refer() {
  auto c = pre_client();
  const auto dialog = establish(*c);
  const auto invites = mcx::fake_sip::count("INVITE");
  c->mcvideo_command("mcvideo-adhoc " + bob + " " + carol);
  const auto *refer = mcx::fake_sip::last("REFER");
  check(refer && mcx::fake_sip::count("INVITE") == invites,
        "TS 24.281 22.2.2.2.1 p2: a SIP REFER request outside a dialog (RFC 3515, RFC 4488)");
  check(refer && refer->target == session_uri,
        "TS 24.281 22.2.2.2.1 p3 1): the Request-URI the public service identity identifying the pre-established "
        "session");
  check(header(refer, "Refer-Sub") == "false", "TS 24.281 22.2.2.2.1 p3 2): Refer-Sub \"false\"");
  check(header(refer, "Supported") == "norefersub", "TS 24.281 22.2.2.2.1 p3 3): Supported \"norefersub\"");
  check(header(refer, "Require") == "multiple-refer", "TS 24.281 22.2.2.2.1 p3 4): Require \"multiple-refer\"");
  check(header(refer, "P-Preferred-Service") == "urn:urn-7:3gpp-service.ims.icsi.mcvideo",
        "TS 24.281 22.2.2.2.1 p3 6): P-Preferred-Service the MCVideo ICSI");
  const auto refer_to = mcx::parse_refer_to(header(refer, "Refer-To"));
  const mcx::BodyPart *list = nullptr;
  if (refer)
    for (const auto &part : refer->parts)
      if (part.content_type == mcx::resource_lists_mime) list = &part;
  check(list && !refer_to.content_id.empty() && list->content_id == refer_to.content_id,
        "TS 24.281 22.2.2.2.1 p3 7)a): the Refer-To a cid URL naming the application/resource-lists+xml body");
  check(list && list->content_id == refer_to.content_id,
        "TS 24.281 22.2.2.2.1 p3 7)c): the Content-ID of the resource-lists body the Refer-To's cid URL");
  const auto read = read_refer(refer);
  bool feature = read && read->entry_uris.size() == 2, icsi = feature;
  if (read)
    for (const auto &uri : read->entry_uris) {
      const auto entry = mcx::parse_refer_entry_uri(uri);
      feature = feature && has_header_value(entry.headers, "Accept-Contact", "+g.3gpp.mcvideo;require;explicit");
      icsi = icsi && has_header_value(entry.headers, "Accept-Contact",
                                      "+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcvideo\";require;"
                                      "explicit");
    }
  check(feature, "TS 24.281 22.2.2.2.1 p3 7)b)i): each entry an Accept-Contact with g.3gpp.mcvideo, require, "
                 "explicit");
  check(icsi, "TS 24.281 22.2.2.2.1 p3 7)b)ii): each entry an Accept-Contact with g.3gpp.icsi-ref the MCVideo ICSI, "
              "require, explicit");
  const auto info = refer ? info_in(refer->parts) : std::nullopt;
  check(info && info->session_type == "adhoc", "TS 24.281 22.2.2.2.1 p3 10)a): <session-type> \"adhoc\"");
  check(info && info->client_id == c->client_id(),
        "TS 24.281 22.2.2.2.1 p3 10)b): <mcvideo-client-id> the MCVideo client ID");
  check(refer && refer->parts.size() == 2 &&
            std::none_of(refer->parts.begin(), refer->parts.end(),
                         [](const mcx::BodyPart &p) { return p.content_type == "application/sdp"; }),
        "TS 24.281 22.2.2.2.1 p3 13): the mcvideo-info and resource-lists MIME bodies (clause 6.5: one "
        "multipart/mixed body of the engine); 12): no SDP offer (the session's parameters unchanged, no implicit "
        "request)");
  check(header(refer, "Target-Dialog") == target_dialog(dialog),
        "TS 24.281 22.2.2.2.1 p3 16): Target-Dialog identifying the pre-established session");
  const auto contact = header(refer, "Contact");
  check(contact.find("+g.3gpp.mcvideo") != std::string::npos &&
            contact.find("+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcvideo\"") != std::string::npos,
        "TS 24.281 22.2.2.2.1 p3 17): the Contact with the g.3gpp.mcvideo and g.3gpp.icsi-ref (MCVideo ICSI) media "
        "feature tags");
  check(refer && refer->handler, "TS 24.281 22.2.2.2.1 p3 18): the SIP REFER request sent");
  // The 2xx: the call (its group named by <mcvideo-calling-group-id>, 2xx step 3)).
  McpttInfo granted;
  granted.calling_group = "sip:adhoc-1@mcx.test";
  auto ok = harness::response(200, {{"Contact", "<" + call_identity + ">"}});
  ok.content_type = mcx::mcvideo_service.info_mime;
  ok.body = mcx::service_info_xml(granted, mcx::mcvideo_service);
  ok.parts = {{ok.content_type, ok.body}};
  harness::answer_last("REFER", ok);
  check(c->mcvideo_call_ && c->mcvideo_call_->state == "active" && c->mcvideo_call_->group == "sip:adhoc-1@mcx.test" &&
            c->mcvideo_call_->over_pre,
        "22.2.2.2.1 2xx: the ad hoc group call within the session, its group identity");
  // Leave (clause 22.2.4.2.1): the REFER "BYE" without a Reason.
  c->mcvideo_command("mcvideo-hangup");
  const auto *leave = mcx::fake_sip::last("REFER");
  const auto leave_to = mcx::parse_refer_to(header(leave, "Refer-To"));
  check(leave_to.method == "BYE" && leave_to.uri == call_identity && header(leave, "Reason").empty() &&
            header(leave, "Target-Dialog") == target_dialog(dialog) && mcx::fake_sip::count("BYE") == 0,
        "TS 24.281 22.2.4.2.1 p1: leaving the ad hoc group session within the pre-established session: the REFER "
        "\"BYE\" (clause 6.2.4.2 of TS 24.379; TS 24.281 has no 6.2.4.2) naming the session identity, no Reason");
  harness::answer_last("REFER", harness::response(200));
  // Rejoin (clause 22.2.5.2.1).
  check(c->mcvideo_rejoin_uri_ == call_identity, "22.2.5.2.1: the left ad hoc group session can be rejoined");
  c->mcvideo_command("mcvideo-rejoin");
  const auto *rejoin = mcx::fake_sip::last("REFER");
  const auto rejoin_to = mcx::parse_refer_to(header(rejoin, "Refer-To"));
  check(rejoin && rejoin->target == session_uri && header(rejoin, "Target-Dialog") == target_dialog(dialog) &&
            header(rejoin, "Refer-Sub") == "false",
        "TS 24.281 22.2.5.2.1 p1: the rejoin within the pre-established session: a SIP REFER request (RFC 3515) to "
        "the session");
  check(header(rejoin, "Require") == "multiple-refer" &&
            header(rejoin, "P-Preferred-Service") == "urn:urn-7:3gpp-service.ims.icsi.mcvideo",
        "TS 24.281 22.2.5.2.1 p2: the procedures of clause 22.2.2.2.1 (Require, P-Preferred-Service, Contact) with "
        "the Refer-To clarified");
  check(rejoin_to.uri == call_identity && rejoin_to.content_id.empty(),
        "TS 24.281 22.2.5.2.1 p2 1): the Refer-To a URI of the MCVideo session identity to rejoin");
  const auto rejoin_read = read_refer(rejoin);
  const auto rejoin_info = rejoin_read ? info_in(rejoin_read->entry.body) : std::nullopt;
  check(rejoin_read && rejoin_read->rejoin &&
            mcx::unescape_uri_header(rejoin_to.headers).find("Content-Type=application/vnd.3gpp.mcvideo-info+xml") != std::string::npos &&
            rejoin_info && rejoin_info->session_type == "adhoc",
        "TS 24.281 22.2.5.2.1 p2 2): the Content-Type application/vnd.3gpp.mcvideo-info+xml and the hname \"body\" "
        "with <session-type> \"adhoc\" in the headers portion of the Refer-To URI");
  harness::answer_last("REFER", harness::response(200, {{"Contact", "<" + call_identity + ">"}}));
  // Release for all (clause 22.2.3.2.1).
  c->mcvideo_command("mcvideo-adhoc-release");
  const auto *release = mcx::fake_sip::last("REFER");
  const auto release_to = mcx::parse_refer_to(header(release, "Refer-To"));
  check(release_to.method == "BYE" && release_to.uri == call_identity &&
            header(release, "Target-Dialog") == target_dialog(dialog) && header(release, "Refer-Sub") == "false",
        "TS 24.281 22.2.3.2.1 p1: the release of the ad hoc group session within the pre-established session follows "
        "clause 6.2.5.2 (REFER \"BYE\")");
  check(header(release, "Reason") == "SIP;cause=200;text=\"User requested release\"",
        "TS 24.281 22.2.3.2.1 p1 1): the Reason header field protocol SIP, cause 200, text \"User requested release\"");
  harness::answer_last("REFER", harness::response(200));
  check(!c->mcvideo_call_ && c->mcvideo_pre_usable(), "22.2.3.2.1: the call released, the session kept");
  // An active functional alias (10)c)i)).
  c->mcvideo_aliases_.insert("sip:fa-medic@mcx.test");
  c->mcvideo_alias_in_use_ = "sip:fa-medic@mcx.test";
  c->mcvideo_command("mcvideo-adhoc " + bob);
  const auto *with_alias = mcx::fake_sip::last("REFER");
  const auto alias_info = with_alias ? info_in(with_alias->parts) : std::nullopt;
  check(alias_info && alias_info->functional_alias == "sip:fa-medic@mcx.test",
        "TS 24.281 22.2.2.2.1 p3 10)c)i): the active functional alias in <anyExt> <functional-alias-URI>");
  check(alias_info.has_value(), "TS 24.281 22.2.2.2.1 p3 10)c): an <anyExt> element (in the mcvideo-info of the "
                                "REFER)");
  harness::answer_last("REFER", harness::response(403));
  c->mcvideo_alias_in_use_.clear();
  // By criteria (8)).
  c->mcvideo_command("mcvideo-adhoc criteria role=medic");
  const auto *by_criteria = mcx::fake_sip::last("REFER");
  const auto criteria_to = mcx::parse_refer_to(header(by_criteria, "Refer-To"));
  bool names_info = false;
  if (by_criteria)
    for (const auto &part : by_criteria->parts)
      names_info = names_info || (part.content_type == mcx::mcvideo_service.info_mime &&
                                  !criteria_to.content_id.empty() && part.content_id == criteria_to.content_id);
  check(names_info, "TS 24.281 22.2.2.2.1 p3 8)a): by criteria: the Refer-To a cid URL naming the "
                    "application/vnd.3gpp.mcvideo-info+xml body");
  harness::answer_last("REFER", harness::response(403));
  // Not allowed by the service configuration: nothing sent (p1 1), 2)).
  auto d = pre_client(false);
  establish(*d);
  const auto before = mcx::fake_sip::count("REFER");
  bool refused = false;
  const auto kinds = events_of([&] {
    try {
      d->mcvideo_command("mcvideo-adhoc " + bob);
    } catch (const std::exception &) {
      refused = true;
    }
  });
  check(refused && contains(kinds, "mcvideo_adhoc_not_allowed") && mcx::fake_sip::count("REFER") == before,
        "TS 24.281 22.2.2.2.1 p1: without <allow-adhoc-group-call-support> the user is told ad hoc group calls are "
        "not allowed");
  check(refused && mcx::fake_sip::count("REFER") == before && mcx::fake_sip::count("INVITE") == 1,
        "TS 24.281 22.2.2.2.1 p1 2): the remainder of the procedure skipped (no REFER)");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.2.1, priority ad hoc group calls within the session: steps 14) and 15) (clauses
// 6.2.8.1.19, 6.2.8.1.23: the Resource-Priority), the re-INVITE in the session (steps 1) to 5), clause 6.2.8.1.24) and
// a refusal (4xx step 2), clause 6.2.8.1.21).
void test_adhoc_priority() {
  const auto group = std::string("sip:adhoc-9@mcx.test");
  const auto grant = [&](Client &c, const std::string &dialog, std::optional<bool> emergency_ind,
                         std::optional<bool> imminent_ind) {
    McpttInfo answer;
    answer.calling_group = group;
    auto ok = harness::response(200, {{"Contact", "<" + call_identity + ">"}});
    ok.content_type = mcx::mcvideo_service.info_mime;
    ok.body = mcx::service_info_xml(answer, mcx::mcvideo_service);
    ok.parts = {{ok.content_type, ok.body}};
    harness::answer_last("REFER", ok);
    McpttInfo info;
    info.adhoc_emergency = emergency_ind;
    info.imminent_peril = imminent_ind;
    auto reinvite = server_request("INVITE", dialog, {{"Resource-Priority", "mcpttp.15"}},
                                   emergency_ind || imminent_ind ? std::optional(info) : std::nullopt);
    reinvite.remote_media = server_media();
    reinvite.remote_media->floor_priority = 5;
    return c.incoming(reinvite);
  };
  {
    auto c = pre_client();
    const auto dialog = establish(*c);
    c->mcvideo_command("mcvideo-adhoc emergency " + bob);
    const auto *refer = mcx::fake_sip::last("REFER");
    const auto info = refer ? info_in(refer->parts) : std::nullopt;
    check(header(refer, "Resource-Priority") == "mcpttp.15" && info && info->adhoc_emergency == true,
          "TS 24.281 22.2.2.2.1 p3 14): an emergency ad hoc group call: clause 6.2.8.1.19 (<adhoc-emergency-ind> "
          "\"true\", the Resource-Priority)");
    const auto states_before = c->mcvideo_adhoc_states("");
    const auto answer = grant(*c, dialog, std::nullopt, std::nullopt);
    auto &states = c->mcvideo_adhoc_states(group);
    check(states_before.value("emergency_call", "") == "MVEAGC 2: emergency-call-requested" &&
              states.value("emergency", "") == "MVEAG 2: in-progress",
          "TS 24.281 6.2.8.1.24 p2 1)a)i): \"MVEAGC 2\" and no <adhoc-emergency-ind> nor <imminentperil-ind> in the "
          "re-INVITE: the emergency ad hoc group state \"MVEAG 2: in-progress\"");
    check(states.value("emergency_call", "") == "MVEAGC 3: emergency-call-granted",
          "TS 24.281 6.2.8.1.24 p2 1)a)ii): the emergency ad hoc group call state \"MVEAGC 3: emergency-call-granted\"");
    check(states.value("emergency_call", "") == "MVEAGC 3: emergency-call-granted",
          "TS 24.281 22.2.2.2.1 p6 1): the re-INVITE within the session targeted by the REFER: clause 6.2.8.1.24 "
          "performed");
    check(c->mcvideo_call_ && c->mcvideo_call_->resource_priority == "mcpttp.15",
          "TS 24.281 22.2.2.2.1 p6 2): the Resource-Priority header field of the re-INVITE checked (kept with the "
          "call)");
    check(answer.status_code == 200, "TS 24.281 22.2.2.2.1 p6 3): the re-INVITE accepted with a SIP 200 (OK)");
    check(answer.local_media && answer.local_media->audio_port == base_port + 10 && answer.local_media->video &&
              answer.local_media->video->port == base_port + 12 && answer.local_media->floor_priority == 5 &&
              !answer.local_media->implicit_request,
          "TS 24.281 22.2.2.2.1 p6 4): the SDP answer based upon the parameters already negotiated for the "
          "pre-established session");
    check(answer.status_code == 200 && answer.local_media,
          "TS 24.281 22.2.2.2.1 p6 5): the SIP 200 (OK) sent towards the participating MCVideo function (the "
          "response to its request)");
  }
  {
    auto c = pre_client();
    const auto dialog = establish(*c);
    c->mcvideo_command("mcvideo-adhoc imminent " + bob);
    const auto *refer = mcx::fake_sip::last("REFER");
    const auto info = refer ? info_in(refer->parts) : std::nullopt;
    check(header(refer, "Resource-Priority") == "mcpttp.14" && info && info->imminent_peril == true,
          "TS 24.281 22.2.2.2.1 p3 15): an imminent peril ad hoc group call: clause 6.2.8.1.23 (<imminentperil-ind> "
          "\"true\", the Resource-Priority)");
    grant(*c, dialog, std::nullopt, true);
    auto &states = c->mcvideo_adhoc_states(group);
    check(states.value("imminent_call", "") == "MVIAGC 3: imminent-peril-call-granted",
          "TS 24.281 6.2.8.1.24 p2 2)a)i): \"MVIAGC 2\" and <imminentperil-ind> \"true\": \"MVIAGC 3: "
          "imminent-peril-call-granted\"");
    check(states.value("imminent", "") == "MVIAG 2: in-progress",
          "TS 24.281 6.2.8.1.24 p2 2)a)ii): the imminent peril ad hoc group state \"MVIAG 2: in-progress\"");
  }
  {
    auto c = pre_client();
    const auto dialog = establish(*c);
    c->mcvideo_command("mcvideo-adhoc imminent " + bob);
    grant(*c, dialog, true, false);
    auto &states = c->mcvideo_adhoc_states(group);
    check(states.value("emergency", "") == "MVEAG 2: in-progress" &&
              states.value("imminent_call", "") != "MVIAGC 3: imminent-peril-call-granted",
          "TS 24.281 6.2.8.1.24 p2 2)b): <imminentperil-ind> \"false\" with <adhoc-emergency-ind> \"true\": the "
          "emergency ad hoc group state \"MVEAG 2: in-progress\" (the clause's \"MEAG 2\")");
  }
  {
    auto c = pre_client();
    establish(*c);
    c->mcvideo_command("mcvideo-adhoc emergency " + bob);
    harness::answer_last("REFER", harness::response(403));
    auto &states = c->mcvideo_adhoc_states("");
    check(!c->mcvideo_call_ && states.value("emergency_call", "") == "MVEAGC 1: emergency-gc-capable" &&
              c->mcvideo_pre_usable(),
          "TS 24.281 22.2.2.2.1 p5 2): a 4xx to the REFER of a priority ad hoc group call: clause 6.2.8.1.21 "
          "(\"MVEAGC 1: emergency-gc-capable\")");
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.2.2: a re-INVITE within the session without an associated MCVideo session: the invitation of
// clause 22.2.2.1.2 (re-INVITE in place of INVITE).
void test_adhoc_invited_in_session() {
  auto c = pre_client();
  const auto dialog = establish(*c);
  McpttInfo info;
  info.session_type = "adhoc";
  info.calling_group = "sip:adhoc-7@mcx.test";
  info.calling_user = bob;
  auto reinvite = server_request("INVITE", dialog, {{"Answer-Mode", "Auto"}}, info);
  reinvite.remote_media = server_media();
  const auto answer = c->incoming(reinvite);
  drain(*c);
  check(answer.status_code == 200 && answer.local_media && answer.local_media->audio_port == base_port + 10 &&
            c->mcvideo_call_ && c->mcvideo_call_->type == "adhoc" && c->mcvideo_call_->over_pre &&
            c->mcvideo_call_->group == "sip:adhoc-7@mcx.test" && c->mcvideo_call_->state == "active",
        "TS 24.281 22.2.2.2.2 p1: a re-INVITE within the pre-established session without an associated MCVideo "
        "session handled as clause 22.2.2.1.2 (the ad hoc group call accepted, over the session)");
}

} // namespace

int main() {
  test_establish();
  test_ambient_remote();
  test_ambient_local();
  test_ambient_rights();
  test_replaces();
  test_adhoc_refer();
  test_adhoc_priority();
  test_adhoc_invited_in_session();
  return harness::finish("mcvideo_presession");
}
