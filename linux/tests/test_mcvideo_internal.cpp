//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCVideo client's stored data, caches, timers and key handling that no capture shows (the internal
// rows of the conformance suite's docs/mcvideo/TRIAGE_24281.csv): the location reporter (TS 24.281 clause 18.3), the
// functional alias status (clause 20.2.1.3), regroups (clauses 21.2.1.3, 21.2.1.4), the service settings, affiliation
// and group dynamic data NOTIFYs (clauses 7.2.4, 8.2.1.3, 8.2.1.6), the remote change of the selected group (clause
// 9.2.4.2), the emergency alert states on a refused cancellation (clauses 9.2.1.2.1.4, 9.2.2.2.1.3) and an emergency
// private call upgrade (clause 10.2.2.2.5), the ad hoc group emergency alert criteria (clause 12.1A.1.5), the video
// push URL (clause 13.2.2.4), the ambient viewing role and type (clause 15.2.1), the MIKEY-SAKKE I_MESSAGE of a private
// or ambient viewing call (clauses 10.2.2.2.2, 15.2.1.1, 15.2.1.2) and the Resource-Priority of an ad hoc group call
// invitation (clause 22.2.2.1.2). The Client is driven in-process (tests/client_harness.hpp) as each cited item says,
// and the outcome asserted is the one the item requires, read from the specification's text. Where the code is shared
// with MCPTT (core/settings_affiliation.cpp, core/group_selection.cpp, the location reporter) these are the MCVideo
// counterparts of test_rest_states.cpp, test_group_states.cpp and test_private_states.cpp.
//
// Where the client keeps what the items name (read from src/client only to know where to look):
//   location configuration, triggers, minimumReportInterval timer: mcvideo_location_ (location::Reporter);
//   functional alias status: mcvideo_aliases_, mcvideo_takeover_possible_ (per user), mcvideo_alias_users_ (per alias);
//   regroups: mcvideo_regroups_ (TGI -> preconfigured group, groups, users), the GMK of a call on it
//     (mcvideo_key_group_of), the groups of the affiliation PUBLISH (mcvideo_extra_groups_);
//   settings, other users' affiliation, group dynamic data: mcvideo_procedures_; own affiliation: mcvideo_groups_;
//   MVEA (annex G.5): mcvideo_group_alert_state_; MVPEA: the call's alert_state (status mcvideo_private_alert_state);
//   ambient viewing role and type: the call's ambient_role / ambient_type (status mcvideo_ambient_role / _type).
//
// Specifications: TS 24.281 V19.6.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19), IETF RFC 4354, RFC 3863, RFC 6665.

#include "client_harness.hpp"

#include "mcx/key_documents.hpp"
#include "mcx/keying.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

namespace {

using harness::check;
using mcx::Client;
using mcx::McpttInfo;
using mcx::SipMessage;
using mcx::SipResponse;

const std::string alice = "sip:alice.mcvideo@mcx.test", bob = "sip:bob.mcvideo@mcx.test",
                  carol = "sip:carol.mcvideo@mcx.test", psi = "sip:mcvideo@mcx.test",
                  vgroup = "sip:video@mcx.test", north = "sip:video-north@mcx.test",
                  client_id = "urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c";

//------------------------------------------------------------------------------
// Helper: the MCVideo section of the configuration (alice's MCVideo ID, the participating function's PSI, the group),
// its media ports in the free part of the harness's port slot (the MCPTT media take rtp_port, +1 and +4).
void add_mcvideo(mcx::Json &cfg) {
  const unsigned base = cfg["media"]["rtp_port"].get<unsigned>();
  cfg["mcvideo"] = {{"user_id", alice},
                    {"service_uri", psi},
                    {"group_id", vgroup},
                    {"conference_auto_subscribe", false},
                    {"media", {{"audio_port", base + 6}, {"control_port", base + 8}, {"video_port", base + 2}}}};
}

// A client with MCVideo, authorised for it and affiliated to its group.
std::unique_ptr<Client> video_client() {
  auto c = harness::client([](mcx::Json &cfg) { add_mcvideo(cfg); });
  c->authorized_ = c->registered_ = true;
  c->mcvideo_authorized_ = c->mcvideo_affiliated_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  // The Resource-Priority values of the MCVideo service configuration document (TS 24.281 clause 6.2.8.1.15).
  c->service_priorities_["mcvideo"] = {
      {"emergency", "mcvideop.15"}, {"imminent", "mcvideop.14"}, {"normal", "mcvideop.8"}};
  return c;
}

//------------------------------------------------------------------------------
// Helper: run what the client scheduled for its run loop.
void drain(Client &c) {
  for (int round = 0; round < 8 && !c.pending_.empty(); ++round) {
    auto tasks = std::move(c.pending_);
    c.pending_.clear();
    for (auto &task : tasks) task();
  }
}

//------------------------------------------------------------------------------
// A request of the participating MCVideo function (From and P-Asserted-Identity its PSI, from the trusted core) with
// one body.
SipMessage server_request(const std::string &method, const std::string &type, const std::string &body,
                          const std::string &dialog = {}, std::vector<mcx::SipHeader> headers = {}) {
  SipMessage m;
  m.method = method;
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = psi;
  m.to_uri = "sip:alice@mcx.test";
  m.call_id = m.dialog_id = dialog;
  m.source_address = "127.0.0.1";
  m.headers = std::move(headers);
  m.headers.push_back({"P-Asserted-Identity", "<" + psi + ">"});
  m.content_type = type;
  m.body = body;
  m.parts = {{type, body}};
  return m;
}

// The same with an application/vnd.3gpp.mcvideo-info+xml body.
SipMessage info_request(const std::string &method, const McpttInfo &info, const std::string &dialog = {},
                        std::vector<mcx::SipHeader> headers = {}) {
  return server_request(method, mcx::mcvideo_service.info_mime, mcx::service_info_xml(info, mcx::mcvideo_service),
                        dialog, std::move(headers));
}

// The server's MCVideo media of an invitation: transmission control, a video stream, its SSRCs.
mcx::MediaDescription server_media() {
  mcx::MediaDescription m;
  m.control = mcx::MediaControl::transmission;
  m.address = m.floor_address = "127.0.0.1";
  m.audio_port = 32000;
  m.rtcp_port = 32001;
  m.floor_port = 32002;
  m.floor_ssrc = 0x2222;
  m.audio_ssrc = 0x3333;
  mcx::VideoMedia video;
  video.port = 32004;
  video.rtcp_port = 32005;
  video.ssrc = 0x4444;
  m.video = video;
  return m;
}

// Helper: the user's request; whether it was refused.
template <class F> bool refused(F &&request) {
  try {
    request();
    return false;
  } catch (const std::exception &) {
    return true;
  }
}

//==============================================================================
// Location (TS 24.281 clause 18.3)
//==============================================================================

// A location reporting configuration or request MESSAGE of the participating function (clauses 18.3.2.1, 18.3.3.1):
// the Accept-Contact of the MCVideo ICSI and the mcvideo-location-info body (annex F.3), written with the protocol
// library's writer (test input).
SipMessage location_message(const mcx::location::Content &content) {
  return server_request("MESSAGE", mcx::mcvideo_service.location_mime,
                        mcx::location::to_xml(content, mcx::location::Service::Mcvideo), {},
                        {{"Accept-Contact", "*;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcvideo\""}});
}

mcx::location::Configuration location_configuration(const mcx::Json &json, bool full = true) {
  unsigned next = 0;
  auto configuration =
      mcx::location::configuration_from_json(json, [&] { return "generated-" + std::to_string(++next); });
  configuration.full = full;
  return configuration;
}

// An E-UTRAN cell global identity (MCC/MNC digits and the 28-bit cell identity), as a cell report has it.
std::string ecgi(unsigned cell) {
  std::string bits;
  for (int bit = 27; bit >= 0; --bit) bits += (cell >> bit) & 1 ? '1' : '0';
  return "001010" + bits;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 18.3.2.1: on a location reporting configuration the MCVideo client "1) shall replace or modify the
// stored location configuration based on the contents of the <Configuration> elements, consistent with the
// <ConfigScope> value, and then store the location configuration; 2) shall set the location reporting triggers
// accordingly; and 3) shall start the minimumReportInterval timer." (Annex F.3.3: ConfigScope "Full" replaces,
// "Update" is in addition to the previous configuration.)
void test_location_configuration() {
  auto c = video_client();
  const auto start = mcx::monotonic_ms();
  const auto full = location_configuration({{"non_emergency", {{"serving_ecgi", true}, {"minimum_interval", 10}}},
                                            {"triggers", {{{"id", "cell-change"}, {"any_change", "cell"}}}}});
  check(c->incoming(location_message(full)).status_code == 200, "18.3.2.1: the configuration MESSAGE accepted");
  check(c->mcvideo_location_.configured() && c->mcvideo_location_.configuration().triggers.size() == 1 &&
            c->mcvideo_location_.configuration().triggers[0].id == "cell-change",
        "TS 24.281 18.3.2.1 p2 1): the received location configuration stored");
  c->mcvideo_location_.radio(mcx::location::Dimension::Cell, ecgi(1), start + 1);
  c->mcvideo_location_.radio(mcx::location::Dimension::Cell, ecgi(2), start + 2);
  check(c->mcvideo_location_.pending().contains("cell-change"),
        "TS 24.281 18.3.2.1 p2 2): the location reporting trigger set: a change of the serving cell fires it");
  const auto sent = mcx::fake_sip::count("MESSAGE");
  c->mcvideo_location_tick(start + 5000);
  check(mcx::fake_sip::count("MESSAGE") == sent,
        "TS 24.281 18.3.2.1 p2 3): the minimumReportInterval timer started: no report while it runs");
  c->mcvideo_location_tick(start + 10500);
  const auto *report = mcx::fake_sip::last("MESSAGE");
  check(mcx::fake_sip::count("MESSAGE") == sent + 1 && report &&
            report->content_type == mcx::mcvideo_service.location_mime,
        "TS 24.281 18.3.2.1 p2 3): the MCVideo location report once the minimumReportInterval timer has expired");
  // ConfigScope "Update": in addition to the stored configuration.
  const auto update = location_configuration({{"non_emergency", {{"coordinate", true}, {"minimum_interval", 10}}},
                                              {"triggers", {{{"id", "periodic"}, {"periodic", 60}}}}},
                                             false);
  c->incoming(location_message(update));
  const auto &stored = c->mcvideo_location_.configuration();
  check(stored.triggers.size() == 2 && stored.non_emergency && stored.non_emergency->serving_ecgi &&
            stored.non_emergency->coordinate,
        "TS 24.281 18.3.2.1 p2 1): ConfigScope Update modifies the stored location configuration (both kept)");
  // ConfigScope "Full": replaces it.
  const auto replace = location_configuration({{"non_emergency", {{"coordinate", true}, {"minimum_interval", 10}}},
                                               {"triggers", {{{"id", "periodic-2"}, {"periodic", 30}}}}});
  c->incoming(location_message(replace));
  check(c->mcvideo_location_.configuration().triggers.size() == 1 &&
            c->mcvideo_location_.configuration().triggers[0].id == "periodic-2" &&
            !c->mcvideo_location_.configuration().non_emergency->serving_ecgi,
        "TS 24.281 18.3.2.1 p2 1): ConfigScope Full replaces the stored location configuration");
  c->mcvideo_location_.radio(mcx::location::Dimension::Cell, ecgi(3), mcx::monotonic_ms());
  check(!c->mcvideo_location_.pending().contains("cell-change"),
        "TS 24.281 18.3.2.1 p2 2): the triggers set accordingly (the replaced trigger no longer fires)");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 18.3.3.1: on a location information request "the MCVideo client: 1) shall send a location report as
// specified in clause 18.3.4; and 2) shall reset the minimumReportInterval timer." Clause 18.3.4.2, the report in a SIP
// MESSAGE of its own: "5) shall set the minimumReportInterval timer to the minimumReportInterval time and start the
// timer; 6) shall reset all triggers".
void test_location_report_timer_and_triggers() {
  auto c = video_client();
  c->incoming(location_message(location_configuration(
      {{"non_emergency", {{"serving_ecgi", true}, {"minimum_interval", 20}}},
       {"triggers", {{{"id", "cell-change"}, {"any_change", "cell"}}}}})));
  mcx::location::Request request;
  request.id = "req-1";
  const auto sent = mcx::fake_sip::count("MESSAGE");
  check(c->incoming(location_message(request)).status_code == 200, "18.3.3.1: the request MESSAGE accepted");
  drain(*c);
  const auto answered = mcx::monotonic_ms();
  const auto *report = mcx::fake_sip::last("MESSAGE");
  check(mcx::fake_sip::count("MESSAGE") == sent + 1 && report && report->body.find("req-1") != std::string::npos,
        "18.3.3.1 1): the request answered by a report carrying its ReportID");
  c->mcvideo_location_.radio(mcx::location::Dimension::Cell, ecgi(4), answered + 1);
  c->mcvideo_location_.radio(mcx::location::Dimension::Cell, ecgi(5), answered + 2);
  c->mcvideo_location_tick(answered + 15000);
  check(mcx::fake_sip::count("MESSAGE") == sent + 1,
        "TS 24.281 18.3.3.1 p2 2): the minimumReportInterval timer reset by the request: no report within it");
  check(c->mcvideo_location_.pending().contains("cell-change"), "18.3.4.1: the fired trigger waits for the timer");
  c->mcvideo_location_tick(answered + 20500);
  check(mcx::fake_sip::count("MESSAGE") == sent + 2,
        "18.3.4.2 5): after the minimumReportInterval time the waiting trigger is reported");
  check(c->mcvideo_location_.pending().empty(), "TS 24.281 18.3.4.2 p2 6): all triggers reset by the report");
  c->mcvideo_location_tick(answered + 60000);
  check(mcx::fake_sip::count("MESSAGE") == sent + 2,
        "TS 24.281 18.3.4.2 p2 6): a reset trigger sends no second report");
}

//==============================================================================
// Functional alias status, regroups (TS 24.281 clauses 20.2.1.3, 21.2.1.3, 21.2.1.4)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 20.2.1.3 (the NOTIFY paragraph): "Upon receiving a SIP NOTIFY request [...] if SIP NOTIFY request
// contains an application/pidf+xml MIME body indicating per-user functional alias information constructed according
// to clause 20.3.1, then the MCVideo client shall determine the status of the MCVideo user for each functional alias in
// the MIME body". Both forms of clause 20.3.1.2: per-user (this user's subscription) and per-functional alias (a
// subscription to the users of an alias, clause 20.2.1.3 step 2A).
void test_functional_alias_status_determined() {
  auto c = video_client();
  c->mcvideo_alias_dialogs_["v-fa-user"] = "";
  c->mcvideo_alias_dialogs_["v-fa-alias"] = "sip:medic@mcx.test";
  const auto per_user = [](const std::vector<std::pair<std::string, std::string>> &aliases) {
    mcx::FunctionalAliasStatus status;
    status.entity = alice;
    status.tuple_id = client_id;
    status.mcvideo = true;
    for (const auto &[alias, state] : aliases) status.entries.push_back({alias, "", state, ""});
    return mcx::functional_alias_status_xml(status);
  };
  auto notify = server_request("NOTIFY", "application/pidf+xml",
                               per_user({{"sip:driver@mcx.test", "activated"},
                                         {"sip:medic@mcx.test", "activating"},
                                         {"sip:chief@mcx.test", "take-over-possible"},
                                         {"sip:pilot@mcx.test", "deactivating"}}),
                               "v-fa-user", {{"Event", "presence"}, {"Subscription-State", "active"}});
  check(c->incoming(notify).status_code == 200, "20.2.1.3: the NOTIFY accepted");
  check(c->mcvideo_aliases_ == std::set<std::string>{"sip:driver@mcx.test", "sip:pilot@mcx.test"},
        "TS 24.281 20.2.1.3 p6: the status of the MCVideo user for each functional alias determined (active ones: "
        "activated, deactivating)");
  check(c->mcvideo_takeover_possible_ == std::set<std::string>{"sip:chief@mcx.test"},
        "TS 24.281 20.2.1.3 p6: an alias notified take-over-possible determined as such");
  notify.body = per_user({{"sip:medic@mcx.test", "activated"}});
  notify.parts = {{notify.content_type, notify.body}};
  c->incoming(notify);
  check(c->mcvideo_aliases_ == std::set<std::string>{"sip:medic@mcx.test"} && c->mcvideo_takeover_possible_.empty(),
        "TS 24.281 20.2.1.3 p6: each NOTIFY gives the current status of each functional alias");
  // Per-functional alias information: the MCVideo IDs that activated it.
  mcx::FunctionalAliasStatus users;
  users.entity = "sip:medic@mcx.test";
  users.tuple_id = "sip:medic@mcx.test";
  users.per_alias = true;
  users.mcvideo = true;
  users.entries = {{"sip:medic@mcx.test", alice, "activated", ""}, {"sip:medic@mcx.test", bob, "activated", ""}};
  const auto by_alias = server_request("NOTIFY", "application/pidf+xml", mcx::functional_alias_status_xml(users),
                                       "v-fa-alias", {{"Event", "presence"}, {"Subscription-State", "active"}});
  check(c->incoming(by_alias).status_code == 200, "20.2.1.3: the per-functional alias NOTIFY accepted");
  check(c->mcvideo_alias_users_.value("sip:medic@mcx.test", std::vector<std::string>{}) ==
            std::vector<std::string>{alice, bob},
        "TS 24.281 20.2.1.3 p6: the MCVideo users of a functional alias determined from a per-functional alias "
        "NOTIFY");
}

// A regroup notice of the MCVideo server (application/vnd.3gpp.mcvideo-regroup+xml, annex F.6).
int regroup_notice(Client &c, const mcx::Regroup &regroup) {
  const auto status = c.incoming(server_request("MESSAGE", mcx::regroup_mime_of(mcx::mcvideo_service),
                                                mcx::regroup_xml(regroup, mcx::mcvideo_service), "v-regroup"))
                          .status_code;
  drain(c);
  return status;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 21.2.1.3: "Upon receiving a "SIP MESSAGE request to the MCVideo client to request creation of a
// regroup using preconfigured group", the MCVideo client: [...] 3) [...] a) shall store the value of the
// <mcvideo-regroup-uri> element as the temporary group identity [...]; b) if a <users-for-regroup> element is included
// [...] should store the contents [...] and shall consider the regroup as a user regroup; and c) if a
// <groups-for-regroup> element is included [...] shall consider the regroup as a group regroup; 4) shall consider that
// the MCVideo Client is affiliated with the regroup". Clause 21.2.1.4: on the removal "3) shall consider that the
// MCVideo client is de-affiliated from the regroup". The MCVideo client affiliated with a regroup keys a call on it
// with the GMK of the regroup's preconfigured group (TS 33.180 clause 5.7: mcvideo_key_group_of, which the GKTP
// subscriptions follow); de-affiliated, the regroup is no longer one of its groups (no GMK, not named in an
// affiliation PUBLISH).
void test_regroup_storage_and_affiliation() {
  const std::string tgi = "sip:regroup-7@mcx.test", user_tgi = "sip:regroup-8@mcx.test",
                    preconf = "sip:video-preconf@mcx.test";
  auto c = video_client();
  mcx::Regroup group_regroup;
  group_regroup.action = "create";
  group_regroup.regroup_uri = tgi;
  group_regroup.preconfigured_group = preconf;
  group_regroup.groups = {vgroup, north};
  check(regroup_notice(*c, group_regroup) == 200, "21.2.1.3 2): 200 (OK)");
  check(c->mcvideo_regroups_.contains(tgi) && c->mcvideo_regroups_.at(tgi).value("preconfigured", "") == preconf,
        "TS 24.281 21.2.1.3 p1 3)a): the <mcvideo-regroup-uri> stored as the temporary group identity, with its "
        "preconfigured group");
  check(c->mcvideo_regroups_.contains(tgi) &&
            c->mcvideo_regroups_.at(tgi).value("groups", std::vector<std::string>{}) ==
                std::vector<std::string>{vgroup, north} &&
            c->mcvideo_regroups_.at(tgi).value("users", std::vector<std::string>{}).empty(),
        "TS 24.281 21.2.1.3 p1 3)c): <groups-for-regroup> stored: a group regroup");
  check(c->mcvideo_key_group_of(tgi) == preconf,
        "TS 24.281 21.2.1.3 p1 4): affiliated with the regroup: a call on it is keyed with its preconfigured group's "
        "GMK");
  mcx::Regroup user_regroup;
  user_regroup.action = "create";
  user_regroup.regroup_uri = user_tgi;
  user_regroup.preconfigured_group = preconf;
  user_regroup.users = {alice, bob};
  regroup_notice(*c, user_regroup);
  check(c->mcvideo_regroups_.contains(user_tgi) &&
            c->mcvideo_regroups_.at(user_tgi).value("users", std::vector<std::string>{}) ==
                std::vector<std::string>{alice, bob} &&
            c->mcvideo_regroups_.at(user_tgi).value("groups", std::vector<std::string>{}).empty(),
        "TS 24.281 21.2.1.3 p1 3)b): <users-for-regroup> stored: a user regroup");
  // The regroup among the groups this client names in its affiliation (as an affiliation to it would put it).
  c->mcvideo_extra_groups_.insert(tgi);
  mcx::Regroup removal;
  removal.action = "remove";
  removal.regroup_uri = tgi;
  check(regroup_notice(*c, removal) == 200, "21.2.1.4 2): 200 (OK)");
  check(!c->mcvideo_regroups_.contains(tgi) && !c->mcvideo_extra_groups_.contains(tgi) &&
            c->mcvideo_key_group_of(tgi) == tgi,
        "TS 24.281 21.2.1.4 p1 3): de-affiliated from the regroup: forgotten, no longer one of the client's groups");
  const auto publishes = mcx::fake_sip::count("PUBLISH");
  c->mcvideo_affiliate(true);
  const auto *publish = mcx::fake_sip::count("PUBLISH") > publishes ? mcx::fake_sip::last("PUBLISH") : nullptr;
  std::string published;
  if (publish) {
    published = publish->body;
    for (const auto &part : publish->parts) published += part.body;
  }
  check(publish && published.find(vgroup) != std::string::npos && published.find(tgi) == std::string::npos,
        "TS 24.281 21.2.1.4 p1 3): the next affiliation PUBLISH does not name the removed regroup");
  check(c->mcvideo_regroups_.contains(user_tgi), "21.2.1.4: the other regroup is kept");
}

//==============================================================================
// Service settings, affiliation, group dynamic data (TS 24.281 clauses 7.2.4, 8.2.1.3, 8.2.1.6)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 7.2.4, on the NOTIFY of the poc-settings subscription: the MCVideo client "shall cache 1) the
// <am-settings> element of the poc-settings+xml MIME body for each MCVideo client identified by the "id" attribute
// according to IETF RFC 4354 as the current Answer-mode indication of that MCVideo client; and 2) the
// <selected-user-profile-index> element [...] as the active MCVideo user profile of that MCVideo client." Two clients.
void test_settings_notify_cached() {
  auto c = video_client();
  std::istringstream none;
  c->settings_command(mcx::mcvideo_service, "settings-subscribe", none);
  const auto *subscribe = mcx::fake_sip::last("SUBSCRIBE");
  check(subscribe && subscribe->event == "poc-settings" && subscribe->target == psi,
        "7.2.4: the MCVideo poc-settings subscription sent");
  if (!subscribe) return;
  const std::string other = "urn:uuid:0000-other-client";
  const auto settings = [&](const char *own_mode, unsigned own_index, const char *other_mode, unsigned other_index) {
    return std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                       "<poc-settings xmlns=\"urn:oma:params:xml:ns:poc:poc-settings\" "
                       "xmlns:mcs10Set=\"urn:3gpp:mcsSettings:1.0\">") +
           "<entity id=\"" + client_id + "\"><am-settings><answer-mode>" + own_mode +
           "</answer-mode></am-settings><mcs10Set:selected-user-profile-index><mcs10Set:user-profile-index>" +
           std::to_string(own_index) + "</mcs10Set:user-profile-index></mcs10Set:selected-user-profile-index></entity>" +
           "<entity id=\"" + other + "\"><am-settings><answer-mode>" + other_mode +
           "</answer-mode></am-settings><mcs10Set:selected-user-profile-index><mcs10Set:user-profile-index>" +
           std::to_string(other_index) +
           "</mcs10Set:user-profile-index></mcs10Set:selected-user-profile-index></entity></poc-settings>";
  };
  auto notify = server_request("NOTIFY", "application/poc-settings+xml", settings("automatic", 1, "manual", 3),
                               subscribe->dialog, {{"Event", "poc-settings"}, {"Subscription-State", "active"}});
  check(c->incoming(notify).status_code == 200, "7.2.4: the NOTIFY accepted");
  const auto &cached = c->mcvideo_procedures_.service_settings;
  check(cached.contains(client_id) && cached[client_id].value("answer_mode", "") == "automatic" &&
            cached.contains(other) && cached[other].value("answer_mode", "") == "manual",
        "TS 24.281 7.2.4 p4 1): each MCVideo client's <am-settings> cached as its current Answer-mode indication");
  check(cached.contains(client_id) && cached[client_id].value("profile_index", 0u) == 1u && cached.contains(other) &&
            cached[other].value("profile_index", 0u) == 3u,
        "TS 24.281 7.2.4 p4 2): each MCVideo client's <selected-user-profile-index> cached as its active MCVideo user "
        "profile");
  check(c->mcptt_procedures_.service_settings.empty(), "7.2.4: the MCVideo settings are not the MCPTT service's");
  notify.body = settings("manual", 2, "automatic", 4);
  notify.parts = {{notify.content_type, notify.body}};
  c->incoming(notify);
  check(cached[client_id].value("answer_mode", "") == "manual" && cached[other].value("answer_mode", "") == "automatic",
        "TS 24.281 7.2.4 p4 1): the current Answer-mode indication is that of the last notification");
  check(cached[client_id].value("profile_index", 0u) == 2u && cached[other].value("profile_index", 0u) == 4u,
        "TS 24.281 7.2.4 p4 2): the active MCVideo user profile is that of the last notification");
}

// A per-user MCVideo affiliation PIDF (clause 8.3.1.2) of one client, with the status of each group.
std::string video_affiliation(const std::string &user, const std::string &client, const std::string &pid,
                              const std::vector<std::pair<std::string, std::string>> &groups) {
  mcx::Affiliation affiliation{user, client, pid, {}, {}};
  for (const auto &[group, status] : groups) {
    affiliation.groups.push_back(group);
    affiliation.statuses.push_back(status);
  }
  affiliation.mcvideo = true;
  return mcx::affiliation_xml(affiliation, true);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.3 (the NOTIFY paragraph): "Upon receiving a SIP NOTIFY request [...] if SIP NOTIFY request
// contains an application/pidf+xml MIME body indicating per-user affiliation information constructed according to
// clause 8.3.1, then the MCVideo client shall determine affiliation status of the MCVideo user for each MCVideo group
// at the MCVideo client(s) in the MIME body." This client's own subscription (Client::mcvideo_affiliation_notify) and
// the subscription to another user's affiliation (mcvideo-affiliation-subscribe, extra_notify).
void test_affiliation_status_determined() {
  {
    auto c = video_client();
    c->mcvideo_subscription_ = "v-affiliation";
    auto notify = server_request(
        "NOTIFY", "application/pidf+xml",
        video_affiliation(alice, client_id, "", {{vgroup, "affiliated"}, {north, "deaffiliating"}}), "v-affiliation",
        {{"Event", "presence"}, {"Subscription-State", "active"}});
    check(c->incoming(notify).status_code == 200, "8.2.1.3: the NOTIFY accepted");
    check(c->mcvideo_groups_ == std::set<std::string>{vgroup} && c->mcvideo_affiliated_,
          "TS 24.281 8.2.1.3 p5: the affiliation status of each MCVideo group at this client determined (affiliated: "
          "the group; deaffiliating: not)");
    notify.body = video_affiliation(alice, client_id, "", {{north, "affiliated"}});
    notify.parts = {{notify.content_type, notify.body}};
    c->incoming(notify);
    check(c->mcvideo_groups_ == std::set<std::string>{north} && !c->mcvideo_affiliated_,
          "TS 24.281 8.2.1.3 p5: the affiliation status determined anew from each NOTIFY");
  }
  {
    auto c = video_client();
    std::istringstream words(bob);
    c->target_affiliation_command(mcx::mcvideo_service, "affiliation-subscribe", words);
    const auto *subscribe = mcx::fake_sip::last("SUBSCRIBE");
    check(subscribe && subscribe->target == psi, "8.2.1.3: the subscription to bob's MCVideo affiliation sent");
    if (!subscribe) return;
    const auto notify = server_request(
        "NOTIFY", "application/pidf+xml",
        video_affiliation(bob, "urn:uuid:bob-1", "", {{vgroup, "affiliated"}, {north, "deaffiliating"}}),
        subscribe->dialog, {{"Event", "presence"}, {"Subscription-State", "active"}});
    check(c->incoming(notify).status_code == 200, "8.2.1.3: bob's NOTIFY accepted");
    const auto &known = c->mcvideo_procedures_.target_affiliations;
    const auto found = known.find(bob);
    check(found != known.end() && found->second.client_id == "urn:uuid:bob-1" &&
              found->second.groups == std::vector<std::string>{vgroup},
          "TS 24.281 8.2.1.3 p5: another MCVideo user's affiliation status per group at its client determined");
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.6 (the NOTIFY paragraph): "if the SIP NOTIFY request contains an application/pidf+xml MIME
// body indicating per-group dynamic data information constructed according to clause 8.3.1, then the MCVideo client
// shall determine per-group dynamic data of the MCVideo group in the MIME body." The body of clause 8.3.1.2 in the
// MCVideo presence namespace, written by the protocol library (test input).
void test_group_dynamic_data_determined() {
  auto c = video_client();
  std::istringstream words(vgroup);
  c->gdd_command(mcx::mcvideo_service, "gdd-subscribe", words);
  const auto *subscribe = mcx::fake_sip::last("SUBSCRIBE");
  check(subscribe && subscribe->target == psi, "8.2.1.6: the MCVideo group dynamic data subscription sent");
  if (!subscribe) return;
  mcx::GroupDynamicDataDocument document;
  document.group = vgroup;
  document.group_status = "emergency";
  document.modified_by = bob;
  document.broadcast_alias = "sip:bcast@mcx.test";
  document.regroup_alias = "sip:regroup@mcx.test";
  document.call_ongoing = true;
  document.members = {{bob, {{"urn:uuid:bob-1", ""}, {"urn:uuid:bob-2", ""}}, {}},
                      {carol, {{"urn:uuid:carol-1", ""}}, {}}};
  const auto notify = server_request("NOTIFY", "application/pidf+xml",
                                     mcx::group_dynamic_data_xml(document, nullptr, mcx::Service::mcvideo),
                                     subscribe->dialog, {{"Event", "presence"}, {"Subscription-State", "active"}});
  check(c->incoming(notify).status_code == 200, "8.2.1.6: the NOTIFY accepted");
  const auto data = c->mcvideo_procedures_.gdd.value(vgroup, mcx::Json::object());
  check(data.value("group_status", "") == "emergency" && data.value("modified_by", "") == bob,
        "TS 24.281 8.2.1.6 p4: the group's status and its ModifiedBy determined");
  check(data.value("broadcast_alias", "") == "sip:bcast@mcx.test" &&
            data.value("regroup_alias", "") == "sip:regroup@mcx.test" && data.value("call_ongoing", false),
        "TS 24.281 8.2.1.6 p4: the group's broadcast and regroup aliases and the ongoing call determined");
  const auto members = data.value("members", mcx::Json::array());
  check(members.size() == 2 && members[0].value("id", "") == bob &&
            members[0].value("clients", mcx::Json::array()).size() == 2,
        "TS 24.281 8.2.1.6 p4: the affiliated members and their clients determined");
}

//==============================================================================
// Remote change of the selected group (TS 24.281 clause 9.2.4.2)
//==============================================================================

McpttInfo selection_request(const std::string &group, bool affiliation_required) {
  McpttInfo info;
  info.request_uri = alice;
  info.calling_user = bob;
  info.calling_group = group;
  info.service = {{"request-type", "group-selection-change-request"}};
  if (affiliation_required) info.service["affiliation-required"] = "true";
  return info;
}

// The group selection change response of step 3), if the client sent one after `before` requests: its outcome.
std::string selection_response_outcome(std::size_t before) {
  const auto &sent = mcx::fake_sip::sent();
  for (std::size_t i = before; i < sent.size(); ++i) {
    if (sent[i].method != "MESSAGE" || sent[i].body.find("group-selection-change-response") == std::string::npos)
      continue;
    if (sent[i].body.find(">success<") != std::string::npos) return "success";
    if (sent[i].body.find(">fail<") != std::string::npos) return "fail";
    return "?";
  }
  return "";
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.4.2.1, on the "SIP MESSAGE request for group selection change response for terminating
// client": "1) shall determine the success or failure of the sent group selection change request from the value of
// the <selected-group-change-outcome> element [...]".
void test_remote_selection_outcome() {
  for (const std::string outcome : {"success", "fail"}) {
    auto c = video_client();
    c->mcvideo_procedures_.selection_result = {{"target", bob}, {"group", north}, {"status", 200},
                                               {"warning", ""},  {"outcome", ""},  {"request", 1}};
    McpttInfo info;
    info.request_uri = alice;
    info.calling_user = bob;
    info.calling_group = north;
    info.service = {{"response-type", "group-selection-change-response"}, {"selected-group-change-outcome", outcome}};
    check(c->incoming(info_request("MESSAGE", info)).status_code == 200, "9.2.4.2.1: the response accepted");
    drain(*c);
    check(c->mcvideo_procedures_.selection_result.value("outcome", std::string{}) == outcome,
          "TS 24.281 9.2.4.2.1 p3 1): the outcome from <selected-group-change-outcome>");
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.4.2.2: "2) if [...] the <affiliation-required> element was not present [...]: a) shall change
// the MCVideo client's selected group to the MCVideo group identified by the contents of the
// <mcvideo-calling-group-id> element [...]; and b) shall determine the success or failure of the change of selected
// group action; 3) [...] e) ii) [...] C) if the MCVideo client: [...] II) failed to change the selected group as
// determined in step 2) b); then a <selected-group-change-outcome> element set to a value of "fail"". The MCVideo
// client changes its selected group to any group named (the group selected before stays affiliated); the one change it
// cannot make is to no group (a request without <mcvideo-calling-group-id>).
void test_remote_selection_target() {
  {
    auto c = video_client();
    const auto before = mcx::fake_sip::sent().size();
    c->incoming(info_request("MESSAGE", selection_request(north, false)));
    drain(*c);
    check(c->mcvideo_group() == north,
          "TS 24.281 9.2.4.2.2 p1 2)a): the selected group changed to the <mcvideo-calling-group-id> group");
    check(c->mcvideo_procedures_.selection.value("outcome", std::string{}) == "success" &&
              selection_response_outcome(before) == "success",
          "TS 24.281 9.2.4.2.2 p1 2)b): the success of the change determined (the response says \"success\")");
  }
  {
    auto c = video_client();
    c->incoming(info_request("MESSAGE", selection_request("", false)));
    drain(*c);
    check(c->mcvideo_group() == vgroup && c->mcvideo_procedures_.selection.value("outcome", std::string{}) == "fail",
          "TS 24.281 9.2.4.2.2 p1 3)e)ii)C)II): no group to change to: the change failed, the outcome \"fail\"");
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.4.2.2 1): "if the received SIP MESSAGE request contains [...] an <affiliation-required> element
// set to a value of "true": a) shall invoke the procedures of clause 8.2.1.2 to affiliate to the MCVideo group [...];
// b) if the MCVideo client has not already invoked the procedures of clause 8.2.1.3, shall invoke the procedures of
// clause 8.2.1.3; and c) upon receiving a SIP NOTIFY request including a <p-id> element set to a value matching the
// <p-id> value included in the SIP PUBLISH request sent in step 1) a) [...] shall determine if the affiliation
// procedure to the MCVideo group [...] was successful".
void test_remote_selection_affiliation_subscription() {
  const auto affiliation_notify = [](Client &c, const std::string &pid, const std::vector<std::string> &groups) {
    std::vector<std::pair<std::string, std::string>> statuses;
    for (const auto &group : groups) statuses.push_back({group, "affiliated"});
    c.incoming(server_request("NOTIFY", "application/pidf+xml", video_affiliation(alice, client_id, pid, statuses),
                              c.mcvideo_subscription_, {{"Event", "presence"}, {"Subscription-State", "active"}}));
    drain(c);
  };
  {
    // No affiliation status subscription in force: subscribe (8.2.1.3), then affiliate (8.2.1.2), then answer.
    auto c = video_client();
    const auto before = mcx::fake_sip::sent().size();
    const auto subscribes = mcx::fake_sip::count("SUBSCRIBE"), publishes = mcx::fake_sip::count("PUBLISH");
    c->incoming(info_request("MESSAGE", selection_request(north, true)));
    drain(*c);
    const auto *subscribe = mcx::fake_sip::count("SUBSCRIBE") > subscribes ? mcx::fake_sip::last("SUBSCRIBE") : nullptr;
    check(subscribe && subscribe->event == "presence" && subscribe->target == psi &&
              subscribe->body.find(alice) != std::string::npos && !c->mcvideo_subscription_.empty() &&
              c->mcvideo_subscription_ == subscribe->dialog,
          "TS 24.281 9.2.4.2.2 p1 1)b): no subscription in force: the SUBSCRIBE of 8.2.1.3 (Event presence, to the "
          "PSI, <mcvideo-request-uri> the user)");
    if (!subscribe) return;
    harness::answer_last("SUBSCRIBE", harness::response(200, {{"Expires", "4294967295"}}));
    drain(*c);
    const auto *publish = mcx::fake_sip::count("PUBLISH") > publishes ? mcx::fake_sip::last("PUBLISH") : nullptr;
    std::string published;
    if (publish)
      for (const auto &part : publish->parts) published += part.body;
    published += publish ? publish->body : std::string{};
    check(publish && published.find(north) != std::string::npos && !c->mcvideo_sent_pid_.empty() &&
              published.find(c->mcvideo_sent_pid_) != std::string::npos,
          "9.2.4.2.2 1)a): the PUBLISH of 8.2.1.2 affiliating to the group, with its <p-id>");
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
    affiliation_notify(*c, "", {vgroup});
    check(selection_response_outcome(before).empty() && c->mcvideo_group() == vgroup,
          "TS 24.281 9.2.4.2.2 p1 1)c): a NOTIFY without the PUBLISH's <p-id> does not decide the affiliation");
    affiliation_notify(*c, "another-p-id", {vgroup, north});
    check(selection_response_outcome(before).empty(),
          "TS 24.281 9.2.4.2.2 p1 1)c): a NOTIFY with another <p-id> does not decide the affiliation");
    affiliation_notify(*c, c->mcvideo_sent_pid_, {vgroup, north});
    check(selection_response_outcome(before) == "success" && c->mcvideo_group() == north,
          "TS 24.281 9.2.4.2.2 p1 1)c): the NOTIFY with the PUBLISH's <p-id> shows the affiliation successful: the "
          "group selected, the response \"success\"");
  }
  {
    // A subscription in force: 1) b) does not apply; the NOTIFY with the <p-id> not listing the group: "fail".
    auto c = video_client();
    c->mcvideo_subscription_ = "v-affiliation";
    const auto before = mcx::fake_sip::sent().size();
    const auto subscribes = mcx::fake_sip::count("SUBSCRIBE"), publishes = mcx::fake_sip::count("PUBLISH");
    c->incoming(info_request("MESSAGE", selection_request(north, true)));
    drain(*c);
    check(mcx::fake_sip::count("SUBSCRIBE") == subscribes && mcx::fake_sip::count("PUBLISH") == publishes + 1,
          "TS 24.281 9.2.4.2.2 p1 1)b): the procedures of 8.2.1.3 already invoked: no second SUBSCRIBE, the PUBLISH "
          "only");
    harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
    affiliation_notify(*c, c->mcvideo_sent_pid_, {vgroup});
    check(selection_response_outcome(before) == "fail" && c->mcvideo_group() == vgroup,
          "TS 24.281 9.2.4.2.2 p1 1)c): the NOTIFY with the <p-id> not listing the group: the affiliation failed, "
          "\"fail\"");
  }
}

//==============================================================================
// Emergency alert states (TS 24.281 clauses 9.2.1.2.1.4, 9.2.2.2.1.3, 10.2.2.2.5)
//==============================================================================

// Helper: an active MCVideo call of [type] on the group (or with bob), its dialog "v-call".
void in_video_call(Client &c, const std::string &type) {
  c.mcvideo_call_.emplace();
  auto &call = *c.mcvideo_call_;
  call.dialog = "v-call";
  call.type = type;
  call.state = "active";
  if (type == "private")
    call.peer = bob;
  else
    call.group = vgroup;
  call.local.control = mcx::MediaControl::transmission;
  call.local.video = mcx::VideoMedia{};
}

//------------------------------------------------------------------------------
// TS 24.281 clause 9.2.1.2.1.4 (prearranged group) and clause 9.2.2.2.1.3 (chat group), on a 4xx, 5xx or 6xx response
// to the re-INVITE cancelling the in-progress emergency condition: "3) if the SIP 4xx response, SIP 5xx response or SIP
// 6xx response did not contain an application/vnd.3gpp.mcvideo-info+xml MIME body with an <alert-ind> element and did
// not contain an <originated-by> element, the MCVideo emergency alert (MVEA) state shall revert to its value prior to
// entering the current procedure." Prior values "MVEA 3: emergency-alert-initiated" and "MVEA 1: no-alert".
void test_cancel_refused_mvea_reverts() {
  struct Kind {
    const char *type, *citation;
  };
  for (const auto &kind : {Kind{"prearranged", "TS 24.281 9.2.1.2.1.4 p6 3): the refusal without <alert-ind>: MVEA "
                                               "back to its value before the cancellation"},
                           Kind{"chat", "TS 24.281 9.2.2.2.1.3 p5 3): the refusal without <alert-ind>: MVEA back to "
                                        "its value before the cancellation"}}) {
    for (const int prior : {3, 1}) {
      auto c = video_client();
      c->mcvideo_profile_ = {{"actions", {"allow-emergency-group-call", "allow-cancel-group-emergency"}}};
      in_video_call(*c, kind.type);
      c->mcvideo_call_->priority = "emergency";
      c->mcvideo_set_group_alert_state(prior);
      if (prior == 3) c->mcvideo_alerting_ = true;
      c->mcvideo_change_priority(true, false);
      const auto *reinvite = mcx::fake_sip::last("re-INVITE");
      check(reinvite && reinvite->dialog == "v-call", "9.2.1.2.1.4: the cancelling re-INVITE sent");
      harness::answer_last("re-INVITE", harness::response(403));
      check(c->mcvideo_group_alert_state_ == prior &&
                c->status_.value("mcvideo_alert_state", std::string{}) ==
                    (prior == 3 ? "MVEA 3: emergency-alert-initiated" : "MVEA 1: no-alert"),
            kind.citation);
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 10.2.2.2.5 (upgrade of a private call to an emergency private call with the user's emergency alert):
// "On receiving a SIP 2xx response to the SIP re-INVITE request the MCVideo client: [...] 2) shall perform the actions
// specified in clause 6.2.8.3.4" ("3) if the MCVideo private emergency alert state is set to "MVPEA 2:
// emergency-alert-confirm-pending" and the SIP 2xx response [...] does not contain a Warning header field [...] "149",
// shall set the MCVideo private emergency alert state to "MVPEA 3: emergency-alert-initiated""); "On receiving a SIP
// 4xx response, SIP 5xx response or SIP 6xx response to the SIP re-INVITE request, the MCVideo client shall perform
// the actions specified in clause 6.2.8.3.5" ("3) if the sent SIP request [...] contained [...] <alert-ind> [...]
// "true", shall set the MCVideo private emergency alert state to "MVPEA 1: no-alert""), and the MVEPP / MVEPC
// items 1) and 2) of both clauses (annex G.10, G.11).
void test_private_upgrade_alert_state() {
  std::string priority_state, call_state;  // MVEPP and MVEPC after the response (annex G.10, G.11)
  const auto upgraded = [&](int status, std::vector<mcx::SipHeader> headers = {}) {
    auto c = video_client();
    c->mcvideo_profile_ = {
        {"actions", {"allow-emergency-private-call", "allow-activate-emergency-alert"}},
        {"targets", {{"private_emergency_alert", {{"entry_info", "LocallyDetermined"}}}}}};
    in_video_call(*c, "private");
    c->mcvideo_change_priority(true, true, "", true);
    const bool pending = c->status_.value("mcvideo_private_alert_state", std::string{}) ==
                         "MVPEA 2: emergency-alert-confirm-pending";
    harness::answer_last("re-INVITE", harness::response(status, std::move(headers)));
    priority_state = c->status_.value("mcvideo_private_priority_state", std::string{});
    call_state = c->status_.value("mcvideo_private_call_state", std::string{});
    return std::pair{pending, c->status_.value("mcvideo_private_alert_state", std::string{})};
  };
  const auto [pending, granted] = upgraded(200);
  check(pending, "10.2.2.2.5 1): the upgrade with the user's alert: MVPEA 2 until the response");
  check(granted == "MVPEA 3: emergency-alert-initiated",
        "TS 24.281 10.2.2.2.5 p3 2): the 2xx (the MVPEA action of the clause it names): MVPEA 2 -> MVPEA 3: "
        "emergency-alert-initiated");
  check(priority_state == "MVEPP 2: in-progress",
        "TS 24.281 10.2.2.2.5 p3 2) -> 6.2.8.3.4 p2 1): the 2xx: MVEPP 2: in-progress");
  check(call_state == "MVEPC 3: emergency-pc-granted",
        "TS 24.281 10.2.2.2.5 p3 2) -> 6.2.8.3.4 p2 2): the 2xx: MVEPC 3: emergency-pc-granted");
  const auto [pending_149, info_follows] =
      upgraded(200, {{"Warning", "399 mcx.test \"149 SIP INFO request pending\""}});
  check(pending_149 && info_follows == "MVPEA 2: emergency-alert-confirm-pending",
        "TS 24.281 10.2.2.2.5 p3 2): with warning 149 the alert stays MVPEA 2 (an INFO follows)");
  const auto [pending_refused, refused_state] = upgraded(403);
  check(pending_refused && refused_state == "MVPEA 1: no-alert",
        "TS 24.281 10.2.2.2.5 p4: the 4xx (the MVPEA action of the clause it names): the alert requested, "
        "MVPEA 1: no-alert");
  check(call_state == "MVEPC 1: emergency-pc-capable",
        "TS 24.281 10.2.2.2.5 p4 -> 6.2.8.3.5 p1 1): the 4xx: MVEPC 1: emergency-pc-capable");
  check(priority_state == "MVEPP 1: no-emergency",
        "TS 24.281 10.2.2.2.5 p4 -> 6.2.8.3.5 p1 2): the 4xx in confirm-pending: MVEPP 1: no-emergency");
}

//==============================================================================
// Ad hoc alert criteria, video push URL, Resource-Priority (TS 24.281 clauses 12.1A.1.5, 13.2.2.4, 22.2.2.1.2)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 12.1A.1.5: "Upon receipt of a "SIP MESSAGE request for participant criteria modification response
// for ad hoc group emergency alert from the participating MCVideo function", the MCVideo client: 1) shall store: a)
// the ad hoc group identity in the <mcvideo-calling-group-id> element; and b) the criteria in the
// <call-participants-criteria> element in the <anyExt> element [...]; 3) shall generate and send the SIP 200 (OK)".
void test_adhoc_alert_criteria_stored() {
  auto c = video_client();
  McpttInfo info;
  info.request_uri = alice;
  info.calling_group = "sip:adhoc-alert-9@mcx.test";
  info.participant_criteria = "criteria-2";
  info.service = {{"resp-type", "ad-hoc-emergency-alert-participant-criteria-modification"}};
  check(c->incoming(info_request("MESSAGE", info)).status_code == 200, "12.1A.1.5 3): 200 (OK)");
  check(c->mcvideo_adhoc_alert_group_ == "sip:adhoc-alert-9@mcx.test",
        "TS 24.281 12.1A.1.5 p1 1)a): the ad hoc group identity of <mcvideo-calling-group-id> stored");
  check(c->mcvideo_adhoc_alert_criteria_ == "criteria-2",
        "TS 24.281 12.1A.1.5 p1 1)b): the criteria of <call-participants-criteria> stored");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 13.2.2.4: "Upon receiving a SIP INFO request within the dialog of the SIP request for a
// one-to-server video push call: 1) with the Info-Package header field containing the g.3gpp.mcvido-info package name;
// 2) with the application/vnd.3gpp.mcvideo-info+xml MIME body associated with the info package [...]; and 3) with one
// <video-push-url> element set [...]; the MCVideo client shall store the received <video-push-url> element." The
// package name of item 1) is a typo for g.3gpp.mcvideo-info (the package of TS 24.281 annex E), which the server
// sends.
void test_video_push_url_stored() {
  auto c = video_client();
  c->mcvideo_server_call("one-to-server video push", "");
  const auto *invite = mcx::fake_sip::last("INVITE");
  check(invite && invite->target == psi, "13.2.2.4: the one-to-server video push INVITE to the MCVideo server");
  if (!invite) return;
  const auto dialog = invite->dialog;
  harness::answer_last("INVITE", harness::response(200));
  McpttInfo info;
  info.video_push_url = "rtsp://video.mcx.test/push/1";
  check(c->incoming(info_request("INFO", info, dialog, {{"Info-Package", "g.3gpp.mcvideo-info"}})).status_code == 200,
        "13.2.2.4: the INFO answered 200 (OK)");
  check(c->mcvideo_push_url_ == "rtsp://video.mcx.test/push/1",
        "TS 24.281 13.2.2.4 p3: the received <video-push-url> stored");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 22.2.2.1.2 (an ad hoc group call invitation): "3) shall check if a Resource-Priority header field is
// included in the incoming SIP INVITE request and may perform further actions outside the scope of this specification
// to act upon an included Resource-Priority header field". The client keeps the value with the call (and shows it).
void test_adhoc_invitation_resource_priority() {
  for (const std::string value : {"mcvideop.15", ""}) {
    auto c = video_client();
    McpttInfo info;
    info.session_type = "adhoc";
    info.request_uri = alice;
    info.calling_user = bob;
    info.calling_group = "sip:adhoc-5@mcx.test";
    std::vector<mcx::SipHeader> headers{{"Contact", "<sip:adhoc-5-session@mcx.test>"}};
    if (!value.empty()) headers.push_back({"Resource-Priority", value});
    auto m = info_request("INVITE", info, "v-adhoc-in", headers);
    m.remote_media = server_media();
    check(c->incoming(m).status_code == 200, "22.2.2.1.2: the ad hoc group call invitation accepted");
    check(c->mcvideo_call_ && c->mcvideo_call_->resource_priority == value,
          value.empty() ? "TS 24.281 22.2.2.1.2 p3 3): no Resource-Priority header field included: none kept"
                        : "TS 24.281 22.2.2.1.2 p3 3): the included Resource-Priority header field checked and kept "
                          "with the call");
  }
}

//==============================================================================
// Ambient viewing role and type (TS 24.281 clauses 15.2.1.1 to 15.2.1.4)
//==============================================================================

// Helper: the cached role and type of the call, as the status document shows them.
std::pair<std::string, std::string> ambient_cache(Client &c) {
  c.mcvideo_call_status();
  return {c.status_.value("mcvideo_ambient_role", std::string{}), c.status_.value("mcvideo_ambient_type", std::string{})};
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.1, on the 200 (OK) to the INVITE: "4) if the <ambient-viewing-type> element [...] in the sent
// SIP INVITE request was set to a value of "local-init": a) shall cache the value of "viewed-to MCVideo user" as the
// ambient viewing client role for this call; or b) if the <ambient-viewing-type> element [...] was set to a value of
// "remote-init" shall cache the value of "viewing MCVideo user" as the ambient viewing client role for this call
// [read as a sibling of 4), see TRIAGE_24281]; and 5) shall cache the value contained in the <ambient-viewing-type>
// element [...] as the ambient viewing type of this call." Clause 15.2.1.3 (the user releases the call), on the 200
// (OK) to the BYE: "4) shall clear the cache of the data stored as: a) ambient viewing client role; and b) ambient
// viewing type."
void test_ambient_originating() {
  for (const std::string type : {"local-init", "remote-init"}) {
    auto c = video_client();
    // the profile rights 15.2.1.1 p1/p2 require before an ambient viewing call (TS 24.484 9.3.2)
    c->mcvideo_profile_ = {{"actions", {"allow-request-remote-initiated-ambient-viewing",
                                        "allow-request-locally-initiated-ambient-viewing"}}};
    c->mcvideo_ambient_call(bob, type);
    const auto *invite = mcx::fake_sip::last("INVITE");
    check(invite && !invite->parts.empty() && invite->parts.front().body.find(type) != std::string::npos,
          "15.2.1.1 8): the <ambient-viewing-type> in the INVITE");
    harness::answer_last("INVITE",
                         harness::response(200, {{"Contact", "<sip:ambient-1@mcx.test>"},
                                                 {"Feature-Caps", "*;+g.3gpp.mcvideo.ambient-viewing-call-release"}}));
    const auto [role, cached_type] = ambient_cache(*c);
    if (type == "local-init")
      check(role == "viewed-to",
            "TS 24.281 15.2.1.1 p6 4)a): local-init: the role cached as viewed-to MCVideo user");
    else
      check(role == "viewing", "TS 24.281 15.2.1.1 p6 4)b): remote-init: the role cached as viewing MCVideo user");
    check(cached_type == type, "TS 24.281 15.2.1.1 p6 5): the <ambient-viewing-type> cached as the call's ambient "
                               "viewing type");
    // The user's release (the release capability was received, step 1)).
    const auto byes = mcx::fake_sip::count("BYE");
    c->mcvideo_hangup_command();
    check(mcx::fake_sip::count("BYE") == byes + 1, "15.2.1.3 3), 4): the BYE sent in the call's dialog");
    if (const auto *bye = mcx::fake_sip::last("BYE"); bye && bye->handler) bye->handler(harness::response(200));
    const auto [after_role, after_type] = ambient_cache(*c);
    check(!c->mcvideo_call_ && after_role.empty() && !c->status_.contains("mcvideo_ambient_role"),
          "TS 24.281 15.2.1.3 p3 4)a): the ambient viewing client role cleared");
    check(!c->mcvideo_call_ && after_type.empty() && !c->status_.contains("mcvideo_ambient_type"),
          "TS 24.281 15.2.1.3 p3 4)b): the ambient viewing type cleared");
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.2 (the invited client): "7) if the <ambient-viewing-type> element [...] was set to a value of
// "remote-init": a) shall cache the value of "viewed-to MCVideo user" as the ambient viewing client role for this
// call; or; b) if the <ambient-viewing-type> element [...] was set to a value of "local-init" " shall cache the value
// of "viewing MCVideo user" as the ambient viewing client role for this call [read as a sibling of 7)]; [...] 10) shall
// cache as the ambient viewing type for the call the value contained in the <ambient-viewing-type> element". Clause
// 15.2.1.4: "Upon receipt of a SIP BYE request in the dialog of an ambient viewing session, the MCVideo client: [...]
// 4) shall clear the cache of the data stored as: a) ambient viewing client role; and b) ambient viewing type."
void test_ambient_terminating() {
  for (const std::string type : {"remote-init", "local-init"}) {
    auto c = video_client();
    McpttInfo info;
    info.session_type = "ambient-viewing";
    info.request_uri = alice;
    info.calling_user = bob;
    info.ambient_listening_type = type;
    auto m = info_request("INVITE", info, "v-ambient-in", {{"Priv-Answer-Mode", "Auto"}});
    m.remote_media = server_media();
    check(c->incoming(m).status_code == 200, "15.2.1.2 6): the ambient viewing call answered automatically");
    const auto [role, cached_type] = ambient_cache(*c);
    if (type == "remote-init")
      check(role == "viewed-to", "TS 24.281 15.2.1.2 p2 7)a): remote-init: the role cached as viewed-to MCVideo user");
    else
      check(role == "viewing", "TS 24.281 15.2.1.2 p2 7)b): local-init: the role cached as viewing MCVideo user");
    check(cached_type == type,
          "TS 24.281 15.2.1.2 p2 10): the <ambient-viewing-type> of the INVITE cached as the call's ambient viewing "
          "type");
    // The BYE of the server in the call's dialog, and the dialog's end the SIP stack reports.
    auto bye = server_request("BYE", "", "", "v-ambient-in");
    bye.parts.clear();
    check(c->incoming(bye).status_code == 200, "15.2.1.4: the BYE answered 200 (OK)");
    c->mcvideo_call_state("v-ambient-in", mcx::SipCallState::disconnected);
    const auto [after_role, after_type] = ambient_cache(*c);
    check(!c->mcvideo_call_ && after_role.empty() && !c->status_.contains("mcvideo_ambient_role"),
          "TS 24.281 15.2.1.4 p2 4)a): on the BYE the ambient viewing client role cleared");
    check(!c->mcvideo_call_ && after_type.empty() && !c->status_.contains("mcvideo_ambient_type"),
          "TS 24.281 15.2.1.4 p2 4)b): on the BYE the ambient viewing type cleared");
  }
}

//==============================================================================
// MIKEY-SAKKE I_MESSAGE (TS 24.281 clauses 10.2.2.2.2, 15.2.1.1, 15.2.1.2 with TS 33.180 clause 7.4.1 and annex E)
//==============================================================================

const std::string kms_uri = "https://kms.test:8443";

std::uint64_t ntp_now() { return static_cast<std::uint64_t>(std::time(nullptr)) + 2208988800ULL; }

std::string url_decode(const std::string &text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size()) {
      out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else {
      out += text[i];
    }
  }
  return out;
}

//------------------------------------------------------------------------------
// A KMS stand-in (TS 33.180 annex D: KMSInit, KMSKeyProv, KmsCertCache) over HTTPS on 127.0.0.1, with a self-signed
// certificate for kms.test (as test_private_states.cpp). The key material is issued for the identity a KeyProvision
// request names in its path (TS 33.180 annex D.2.4, ".../keyprov/<identity>": the MCVideo ID of the MCVideo key
// management client), else for the identity of the access token.
struct KmsStandIn {
  mcx::keying::Authority authority = mcx::keying::create_authority({kms_uri, 2592000, 0});
  std::string ca_file;
  int port = 0;
  std::map<std::string, std::vector<std::string>> requests; // identity -> request paths
  std::mutex mutex;

  KmsStandIn() {
    const auto dir = std::filesystem::temp_directory_path() / ("mcx-kms-video-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    ca_file = (dir / "kms.crt").string();
    key_ = EVP_EC_gen("P-256");
    cert_ = X509_new();
    X509_set_version(cert_, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert_), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert_), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert_), 86400);
    X509_set_pubkey(cert_, key_);
    auto *name = X509_get_subject_name(cert_);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("kms.test"), -1, -1, 0);
    X509_set_issuer_name(cert_, name);
    X509V3_CTX v3;
    X509V3_set_ctx_nodb(&v3);
    X509V3_set_ctx(&v3, cert_, cert_, nullptr, nullptr, 0);
    for (const auto &[nid, value] : {std::pair{NID_basic_constraints, "critical,CA:TRUE"},
                                     std::pair{NID_subject_alt_name, "DNS:kms.test"},
                                     std::pair{NID_key_usage, "digitalSignature,keyCertSign"}}) {
      auto *extension = X509V3_EXT_conf_nid(nullptr, &v3, nid, value);
      X509_add_ext(cert_, extension, -1);
      X509_EXTENSION_free(extension);
    }
    X509_sign(cert_, key_, EVP_sha256());
    auto *file = std::fopen(ca_file.c_str(), "w");
    PEM_write_X509(file, cert_);
    std::fclose(file);
    ctx_ = SSL_CTX_new(TLS_server_method());
    SSL_CTX_use_certificate(ctx_, cert_);
    SSL_CTX_use_PrivateKey(ctx_, key_);
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    socklen_t length = sizeof(address);
    getsockname(fd_, reinterpret_cast<sockaddr *>(&address), &length);
    port = ntohs(address.sin_port);
    listen(fd_, 8);
    thread_ = std::thread([this] { serve(); });
  }

  ~KmsStandIn() {
    stop_ = true;
    thread_.join();
    close(fd_);
    SSL_CTX_free(ctx_);
    X509_free(cert_);
    EVP_PKEY_free(key_);
  }

  mcx::HttpAddressMap address_map() const { return {{"kms.test:8443", "127.0.0.1:" + std::to_string(port)}}; }

  mcx::Json security() const {
    return {{"kms_uri", kms_uri},
            {"protect_media", true},
            {"key_parameter_profile",
             {{"message_type", 10}, {"algorithm", 1}, {"key_parameters_iei", 121}, {"encrypted_payload_iei", 120}}}};
  }

  std::size_t count(const std::string &identity, std::string_view operation) {
    std::lock_guard lock(mutex);
    std::size_t n = 0;
    for (const auto &path : requests[identity])
      if (path.find(operation) != std::string::npos) ++n;
    return n;
  }

private:
  EVP_PKEY *key_ = nullptr;
  X509 *cert_ = nullptr;
  SSL_CTX *ctx_ = nullptr;
  int fd_ = -1;
  std::atomic<bool> stop_{false};
  std::thread thread_;

  void serve() {
    while (!stop_) {
      pollfd ready{fd_, POLLIN, 0};
      if (poll(&ready, 1, 50) <= 0) continue;
      const int connection = accept(fd_, nullptr, nullptr);
      if (connection < 0) continue;
      auto *ssl = SSL_new(ctx_);
      SSL_set_fd(ssl, connection);
      if (SSL_accept(ssl) == 1) answer(ssl);
      SSL_shutdown(ssl);
      SSL_free(ssl);
      close(connection);
    }
  }

  void answer(SSL *ssl) {
    std::string text;
    char buffer[4096];
    std::size_t header_end = std::string::npos, length = 0;
    while (true) {
      const int n = SSL_read(ssl, buffer, sizeof(buffer));
      if (n <= 0) return;
      text.append(buffer, static_cast<std::size_t>(n));
      if (header_end == std::string::npos && (header_end = text.find("\r\n\r\n")) != std::string::npos) {
        std::string lower = text.substr(0, header_end);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
        if (const auto at = lower.find("content-length:"); at != std::string::npos)
          length = std::stoul(lower.substr(at + 15));
      }
      if (header_end != std::string::npos && text.size() >= header_end + 4 + length) break;
    }
    const auto path = text.substr(text.find(' ') + 1, text.find(' ', text.find(' ') + 1) - text.find(' ') - 1);
    std::string identity;
    if (const auto at = text.find("Authorization: Bearer "); at != std::string::npos)
      identity = text.substr(at + 22, text.find("\r\n", at) - at - 22);
    if (const auto at = path.find("/keyprov/"); at != std::string::npos) identity = url_decode(path.substr(at + 9));
    const auto url = kms_uri + path;
    {
      std::lock_guard lock(mutex);
      requests[identity].push_back(path);
    }
    std::string body;
    if (path.ends_with("/certcache"))
      body = mcx::keying::kms_certcache_xml(authority.public_parameters, identity, url, ntp_now());
    else if (path.ends_with("/init"))
      body = mcx::keying::kms_init_xml(authority.public_parameters, identity, url, ntp_now());
    else
      body = mcx::keying::kms_keyprov_xml(authority.public_parameters,
                                          mcx::keying::issue(authority, identity, ntp_now()), url, ntp_now());
    const auto reply = "HTTP/1.1 200 OK\r\nContent-Type: application/xml\r\nConnection: close\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n\r\n" + body;
    SSL_write(ssl, reply.data(), static_cast<int>(reply.size()));
  }
};

//------------------------------------------------------------------------------
// Helper: a client with MCVideo and protected media, its key management clients provisioned by its own procedure
// (TS 33.180 clause 5.3.3, Client::provision_keys: the MCVideo key management client keys as the MCVideo ID).
std::unique_ptr<Client> protected_video_client(KmsStandIn &kms) {
  auto c = harness::client([&kms](mcx::Json &cfg) {
    add_mcvideo(cfg);
    cfg["server_address"] = "127.0.0.1";
    cfg["tls"]["ca_file"] = kms.ca_file;
    cfg["address_map"] = kms.address_map();
    cfg["security"] = kms.security();
  });
  c->authorized_ = c->registered_ = c->mcvideo_authorized_ = c->mcvideo_affiliated_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  c->token_ = "sip:alice.mcptt@mcx.test"; // the access token; the MCVideo keys are asked for as the MCVideo ID
  c->provision_keys();
  return c;
}

// The peer's MCVideo key management client (bob), provisioned by the same KMS.
struct Peer {
  mcx::HttpClient http;
  mcx::KeyClient keys;
  Peer(KmsStandIn &kms, const std::string &user)
      : http(kms.ca_file, {}, kms.address_map()), keys(http, kms.security(), user) {
    keys.set_uid_form_detection(true);
    keys.provision(user);
  }
};

// Helper: the base64 I_MESSAGE with one character changed in its middle (the signed payload altered).
std::string tampered(std::string message) {
  auto &character = message[message.size() / 2];
  character = character == 'A' ? 'B' : 'A';
  return message;
}

std::optional<mcx::keying::KeyMessage> peer_accepts(Peer &peer, const std::string &expected,
                                                    const std::string &message) {
  try {
    return peer.keys.accept_pck(expected, message).first;
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.1.1 step 10 (the originated ambient viewing call, end-to-end protected): "a) if necessary,
// shall instruct the key management client to request keying material from the key management server as described in
// 3GPP TS 33.180; b) shall use the keying material to generate a PCK as described in 3GPP TS 33.180; [...] g) shall
// sign the MIKEY-SAKKE I_MESSAGE using the originating MCVideo user's signing key provided in the keying material
// together with a time related parameter, and add this to the MIKEY-SAKKE payload". Checked by the invited user's
// MCVideo key management client (bob, the same KMS): the I_MESSAGE of the INVITE's a=key-mgmt opens as signed by
// alice's MCVideo ID, with the PCK the client bound to the call; a tampered copy does not.
void test_mikey_ambient_originating(KmsStandIn &kms, Peer &bob_keys) {
  auto c = protected_video_client(kms);
  check(c->mcvideo_keys_ != nullptr && kms.count(alice, "/keyprov") >= 1,
        "TS 24.281 15.2.1.1 p4 10)a): the keying material of the MCVideo ID requested from the KMS (KMSKeyProv)");
  // the profile rights 15.2.1.1 p1/p2 require before an ambient viewing call (TS 24.484 9.3.2)
  c->mcvideo_profile_ = {{"actions", {"allow-request-remote-initiated-ambient-viewing",
                                      "allow-request-locally-initiated-ambient-viewing"}}};
  c->mcvideo_ambient_call(bob, "remote-init");
  const auto *invite = mcx::fake_sip::last("INVITE");
  const auto message = invite && invite->media ? invite->media->key_mgmt : std::string{};
  check(!message.empty() && invite->media->protected_media, "15.2.1.1 10): the I_MESSAGE in the SDP offer");
  const auto pck = peer_accepts(bob_keys, alice, message);
  check(pck.has_value() && c->status_.value("mcvideo_private_key_id", 0u) == pck->csb_id,
        "TS 24.281 15.2.1.1 p4 10)b): a PCK generated from the keying material (opened by bob, the one bound to the "
        "call)");
  check(pck && mcx::KeyClient::initiator(message) == alice && !peer_accepts(bob_keys, alice, tampered(message)) &&
            !peer_accepts(bob_keys, carol, message),
        "TS 24.281 15.2.1.1 p4 10)g): the I_MESSAGE signed with alice's MCVideo signing key (a tampered copy, or "
        "another signer, fails)");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 15.2.2.1 p4 (the ambient viewing call over the pre-established session, end-to-end protected): "1)
// if necessary, shall instruct the key management client to request keying material from the key management server
// [...]; 2) shall use the keying material to generate a PCK [...]; 3) shall use the PCK to generate a PCK-ID with the
// four most significant bits set to "0001" [...]; 4) shall encrypt the PCK to a UID associated to the MCVideo client
// using the MCVideo ID of the invited user [...]; 5) shall generate a MIKEY-SAKKE I_MESSAGE using the encapsulated PCK
// and PCK-ID; 6) shall add the MCVideo ID of the originating MCVideo to the initiator field (IDRi) [...]; and 7) shall
// sign the MIKEY-SAKKE I_MESSAGE using the originating MCVideo user's signing key"; p5 8)c): "if end-to-end security
// is required for the ambient viewing call, an application/sdp MIME body containing the SDP parameters of the
// pre-established session" in the entry. Checked by the invited user's key management client (bob).
void test_mikey_ambient_pre_established(KmsStandIn &kms, Peer &bob_keys) {
  auto c = protected_video_client(kms);
  const unsigned base = 46000 + static_cast<unsigned>(getpid() % 500) * 10;
  c->cfg_["mcvideo"]["pre_established"] = true;
  c->cfg_["mcvideo"]["pre_established_media"] = {{"audio_port", base}, {"video_port", base + 2}, {"control_port", base + 4}};
  c->mcvideo_profile_ = {{"actions", {"allow-request-remote-initiated-ambient-viewing",
                                      "allow-request-locally-initiated-ambient-viewing"}}};
  c->mcvideo_pre_establish();
  const auto session = mcx::fake_sip::last("INVITE")->dialog;
  harness::answer_last("INVITE", harness::response(200, {{"Contact", "<sip:mcvideo@mcx.test;pre=1>"}}));
  mcx::fake_sip::callbacks().on_media(session, server_media());
  mcx::fake_sip::callbacks().on_call_state(session, mcx::SipCallState::confirmed, 200);
  const auto keyprov = kms.count(alice, "/keyprov");
  c->mcvideo_ambient_call(bob, "remote-init");
  const auto *refer = mcx::fake_sip::last("REFER");
  std::string message;
  bool session_parameters = false;
  if (refer) {
    try {
      const auto read = mcx::parse_pre_established_refer(refer->headers, refer->parts);
      for (const auto &part : read.entry.body)
        if (part.content_type == "application/sdp") {
          const auto offer = mcx::parse_sdp(part.body);
          message = offer.key_mgmt;
          session_parameters = offer.audio_port == base && offer.video && offer.video->port == base + 2 &&
                               offer.floor_port == base + 4 && offer.protected_media;
        }
    } catch (const std::exception &) {
    }
  }
  check(c->mcvideo_keys_ != nullptr && keyprov >= 1,
        "TS 24.281 15.2.2.1 p4 1): the keying material of the MCVideo ID requested from the KMS (KMSKeyProv)");
  check(!message.empty() && session_parameters,
        "TS 24.281 15.2.2.1 p5 8)c): end-to-end security: an application/sdp body in the entry with the SDP parameters "
        "of the pre-established session (and the I_MESSAGE)");
  const auto pck = peer_accepts(bob_keys, alice, message);
  check(pck.has_value() && c->status_.value("mcvideo_private_key_id", 0u) == pck->csb_id,
        "TS 24.281 15.2.2.1 p4 2): a PCK generated from the keying material (opened by bob, the one bound to the call)");
  check(pck && (pck->csb_id >> 28) == 1u,
        "TS 24.281 15.2.2.1 p4 3): the PCK-ID with the four most significant bits \"0001\" (private call)");
  check(pck.has_value() && !peer_accepts(bob_keys, carol, message),
        "TS 24.281 15.2.2.1 p4 4): the PCK encrypted to the invited user's UID (bob opens it with his UID key)");
  check(pck.has_value(), "TS 24.281 15.2.2.1 p4 5): a MIKEY-SAKKE I_MESSAGE from the encapsulated PCK and PCK-ID");
  check(!message.empty() && mcx::KeyClient::initiator(message) == alice,
        "TS 24.281 15.2.2.1 p4 6): the originating MCVideo ID in the initiator field (IDRi)");
  check(pck && !peer_accepts(bob_keys, alice, tampered(message)),
        "TS 24.281 15.2.2.1 p4 7): the I_MESSAGE signed with the originating user's signing key (a tampered copy "
        "fails)");
  // TS 24.281 clause 22.2.2.2.1 p3 10)c)iii): the ad hoc group call within the session with end-to-end security.
  harness::answer_last("REFER", harness::response(403));
  c->service_adhoc_["mcvideo"].supported = true;
  try {
    c->mcvideo_command("mcvideo-adhoc " + bob);
  } catch (const std::exception &error) {
    check(false, (std::string("protected ad hoc call over the session refused: ") + error.what()).c_str());
  }
  std::optional<mcx::McpttInfo> adhoc;
  if (const auto *refer = mcx::fake_sip::last("REFER"); refer && refer->target == "sip:mcvideo@mcx.test;pre=1")
    for (const auto &part : refer->parts)
      if (part.content_type == mcx::mcvideo_service.info_mime) {
        try {
          adhoc = mcx::parse_service_info(part.body, mcx::mcvideo_service);
        } catch (const std::exception &) {
        }
      }
  check(adhoc && adhoc->session_type == "adhoc" && adhoc->end_to_end_security == true,
        "TS 24.281 22.2.2.2.1 p3 10)c)iii): end-to-end security for the ad hoc group session: <end-to-end-security> "
        "\"true\" in the REFER's mcvideo-info");
  // TS 24.281 clause 22.2.2.2.1 p4 2): the <preconfigured-group-id> of the 2xx names the group whose security related
  // information keys the call (its GMK; none here, so the client leaves the call by the REFER "BYE" of 22.2.4.2.1).
  mcx::McpttInfo granted;
  granted.calling_group = "sip:adhoc-3@mcx.test";
  granted.preconfigured_group_id = "sip:adhoc-security@mcx.test";
  auto ok = harness::response(200, {{"Contact", "<sip:mcvideo@mcx.test;session=adhoc-3>"}});
  ok.content_type = mcx::mcvideo_service.info_mime;
  ok.body = mcx::service_info_xml(granted, mcx::mcvideo_service);
  ok.parts = {{ok.content_type, ok.body}};
  const auto refers = mcx::fake_sip::count("REFER");
  try {
    harness::answer_last("REFER", ok);
  } catch (const std::exception &) {
  }
  const bool keyed_by = c->mcvideo_adhoc_security_groups_.contains("sip:adhoc-security@mcx.test");
  const auto *leave = mcx::fake_sip::last("REFER");
  const bool left = mcx::fake_sip::count("REFER") == refers + 1 && leave &&
                    mcx::get_header(leave->headers, "Refer-To").find("method=BYE") != std::string_view::npos;
  check(keyed_by && left,
        "TS 24.281 22.2.2.2.1 p4 2): the security related information of the received <preconfigured-group-id>'s "
        "group used (its GMK sought; without it the call is left)");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 10.2.2.2.2 step 4) (a received protected private call) and clause 15.2.1.2 step 3) (a received
// ambient viewing call): "a) shall extract the MCVideo ID of the originating MCVideo client from the initiator field
// (IDRi) of the I_MESSAGE [...]; b) shall convert the MCVideo ID to a UID [...]; c) shall use the UID to validate the
// signature of the MIKEY-SAKKE I_MESSAGE [...]; d) if authentication verification [...] fails, shall reject the SIP
// INVITE request with a SIP 488 [...] "136 [...]"; and e) if the signature [...] was successfully validated: i) shall
// extract and decrypt the encapsulated PCK using the terminating user's (KMS provisioned) UID key [...]; and ii) shall
// extract the PCK-ID". The I_MESSAGE made by bob's MCVideo key management client for alice's MCVideo ID.
void test_mikey_terminating(KmsStandIn &kms, Peer &bob_keys) {
  struct Kind {
    const char *session_type, *a, *b, *c, *ei, *eii;
  };
  for (const auto &kind :
       {Kind{"private", "TS 24.281 10.2.2.2.2 p2 4)a): IDRi extracted: the I_MESSAGE accepted from the calling bob, "
                        "refused (488) as another calling user's",
             "TS 24.281 10.2.2.2.2 p2 4)b): bob's MCVideo ID converted to the UID that validates",
             "TS 24.281 10.2.2.2.2 p2 4)c): the signature validated with the UID (a tampered I_MESSAGE: 488, warning "
             "136)",
             nullptr, nullptr},
        Kind{"ambient-viewing", "TS 24.281 15.2.1.2 p2 3)a): IDRi extracted: the I_MESSAGE accepted from the calling "
                                "bob, refused (488) as another calling user's",
             "TS 24.281 15.2.1.2 p2 3)b): bob's MCVideo ID converted to the UID that validates",
             "TS 24.281 15.2.1.2 p2 3)c): the signature validated with the UID (a tampered I_MESSAGE: 488, warning 136)",
             "TS 24.281 15.2.1.2 p2 3)e)i): the PCK decrypted with alice's MCVideo UID key",
             "TS 24.281 15.2.1.2 p2 3)e)ii): the PCK-ID extracted (the key of the call)"}}) {
    const bool ambient = std::string(kind.session_type) == "ambient-viewing";
    const auto offer = [&](Client &c, const std::string &key_mgmt, const std::string &calling) {
      McpttInfo info;
      info.session_type = kind.session_type;
      info.request_uri = alice;
      info.calling_user = calling;
      if (ambient) info.ambient_listening_type = "local-init";
      auto m = info_request("INVITE", info, "v-protected-call", {{"Priv-Answer-Mode", "Auto"}});
      m.remote_media = server_media();
      m.remote_media->protected_media = true;
      m.remote_media->key_mgmt = key_mgmt;
      return c.incoming(m);
    };
    auto [pck, message] = bob_keys.keys.make_pck(alice);
    auto c = protected_video_client(kms);
    const auto accepted = offer(*c, message, bob);
    check(accepted.status_code == 200, kind.a);
    check(accepted.status_code == 200 && c->mcvideo_call_ && c->mcvideo_call_->pck_id != 0, kind.b);
    if (kind.eii)
      check(c->mcvideo_call_ && c->mcvideo_call_->pck_id == pck.csb_id &&
                c->status_.value("mcvideo_private_key_id", 0u) == pck.csb_id,
            kind.eii);
    if (kind.ei) {
      // The MCVideo key management client the call path runs, on another client of alice (the first refuses the same
      // I_MESSAGE again as a replay, TS 33.180 annex E.6.10).
      auto other = protected_video_client(kms);
      std::optional<mcx::keying::KeyMessage> opened;
      try {
        opened = other->mcvideo_keys_->accept_pck(bob, message).first;
      } catch (const std::exception &) {
      }
      check(opened && opened->key == pck.key && opened->csb_id == pck.csb_id, kind.ei);
    }
    c.reset();
    c = protected_video_client(kms);
    const auto wrong_sender = offer(*c, message, carol);
    check(wrong_sender.status_code == 488 && !c->mcvideo_call_, kind.a);
    c.reset();
    c = protected_video_client(kms);
    const auto refused = offer(*c, tampered(message), bob);
    check(refused.status_code == 488 &&
              std::string(mcx::get_header(refused.headers, "Warning")).find("136") != std::string::npos,
          kind.c);
  }
}

//------------------------------------------------------------------------------
// The lab-only PCK key log (MCX_PCK_KEYLOGFILE, as MCX_CSK_KEYLOGFILE): the PCK the client binds to a call is
// appended as "PCK <MCVideo ID> <PCK-ID> <hex PCK> <hex RAND>" (the one the invited user opens); nothing without the
// variable.
void test_pck_keylog(KmsStandIn &kms, Peer &bob_keys) {
  const std::string path = "/tmp/mcx-pck-keylog-test-" + std::to_string(::getpid()) + ".txt";
  std::remove(path.c_str());
  const auto originate = [&]() -> std::optional<mcx::keying::KeyMessage> {
    auto c = protected_video_client(kms);
    c->mcvideo_profile_ = {{"actions", {"allow-request-remote-initiated-ambient-viewing",
                                        "allow-request-locally-initiated-ambient-viewing"}}};
    c->mcvideo_ambient_call(bob, "remote-init");
    const auto *invite = mcx::fake_sip::last("INVITE");
    return peer_accepts(bob_keys, alice, invite && invite->media ? invite->media->key_mgmt : std::string{});
  };
  const auto read = [&] {
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  ::unsetenv("MCX_PCK_KEYLOGFILE");
  (void)originate();
  check(read().empty(), "PCK key log: nothing written without MCX_PCK_KEYLOGFILE");
  ::setenv("MCX_PCK_KEYLOGFILE", path.c_str(), 1);
  const auto pck = originate();
  ::unsetenv("MCX_PCK_KEYLOGFILE");
  std::string hex;
  if (pck)
    for (const auto byte : pck->key) {
      static const char *digits = "0123456789abcdef";
      hex += digits[static_cast<std::uint8_t>(byte) >> 4];
      hex += digits[static_cast<std::uint8_t>(byte) & 15];
    }
  const auto text = read();
  check(pck && text.starts_with("PCK " + alice + " " + std::to_string(pck->csb_id) + " " + hex + " ") &&
            std::count(text.begin(), text.end(), '\n') == 1,
        "PCK key log: the bound PCK (PCK-ID, key) of the call, once");
  std::remove(path.c_str());
}

} // namespace

//------------------------------------------------------------------------------
// Helper: the last affiliation PUBLISH (TS 24.281 clause 8.2.1.2) sent after `from` sent requests: its Expires and
// body; none: Expires "".
std::pair<std::string, std::string> affiliation_publish_after(std::size_t from) {
  const auto &all = mcx::fake_sip::sent();
  for (auto index = all.size(); index > from; --index) {
    const auto &sent = all[index - 1];
    if (sent.method != "PUBLISH" || sent.body.find("functionalAlias") != std::string::npos ||
        sent.body.find("poc-settings") != std::string::npos)
      continue;
    std::string expires;
    for (const auto &header : sent.headers)
      if (header.name == "Expires") expires = header.value;
    return {expires, sent.body};
  }
  return {"", ""};
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 8.2.1.7.2, 20.2.1.3 p7 and 8.2.1.2 p3: the MCVideo user profile's <RulesForAffiliation> of a group
// with a functional alias criterion (TS 24.484 clause 9.3.2.1 item 9 b vi): the alias's activation, detected from the
// per-user NOTIFY, fulfils the rule and the affiliation status change procedure adds the group ("If, any defined rule
// is fulfilled, the MCVideo client shall initiate the affiliation status change procedure as specified in clause
// 8.2.1.2"); <manual-deaffiliation-not-allowed-if-affiliation-rules-are-met> "true" then suppresses the user's
// de-affiliation from it ("the MCVideo client shall suppress the MCVideo user's request"); the alias's deactivation
// meets no rule (no PUBLISH). TS 24.281 clause 8.2.1.7.3 p2: outside the <mandatory-geographic-area> of a group's
// document "the MCVideo client shall de-affiliate from the group".
void test_rules_based_affiliation() {
  auto c = video_client();
  c->mcvideo_alias_dialogs_["v-fa-user"] = "";
  const std::string alias = "sip:medic@mcx.test";
  c->take_mcvideo_profile_rules(
      "<mcvideo-user-profile xmlns=\"urn:3gpp:ns:mcvideo:user-profile:1.0\" XUI-URI=\"" + alice +
      "\" user-profile-index=\"1\"><OnNetwork index=\"0\"><MCVideoGroupInfo><MCVideo-Group-ID><uri-entry>" + north +
      "</uri-entry></MCVideo-Group-ID><anyExt><RulesForAffiliation><ListOfActiveFunctionalAliasCriteria><entry "
      "index=\"1\"><uri-entry>" + alias + "</uri-entry></entry></ListOfActiveFunctionalAliasCriteria>"
      "</RulesForAffiliation><manual-deaffiliation-not-allowed-if-affiliation-rules-are-met>true"
      "</manual-deaffiliation-not-allowed-if-affiliation-rules-are-met></anyExt></MCVideoGroupInfo>"
      "<MCVideoGroupInfo><MCVideo-Group-ID><uri-entry>" + vgroup +
      "</uri-entry></MCVideo-Group-ID></MCVideoGroupInfo></OnNetwork></mcvideo-user-profile>");
  check(c->mcvideo_location_rules_.affiliation_rules.size() == 1, "8.2.1.7.2: the profile's rule read");
  const auto status_notify = [&](const std::string &state) {
    mcx::FunctionalAliasStatus status;
    status.entity = alice;
    status.tuple_id = client_id;
    status.mcvideo = true;
    if (!state.empty()) status.entries.push_back({alias, "", state, ""});
    return server_request("NOTIFY", "application/pidf+xml", mcx::functional_alias_status_xml(status), "v-fa-user",
                          {{"Event", "presence"}, {"Subscription-State", "active"}});
  };
  auto from = mcx::fake_sip::sent().size();
  check(c->incoming(status_notify("activated")).status_code == 200, "20.2.1.3: the NOTIFY accepted");
  drain(*c);
  auto [expires, body] = affiliation_publish_after(from);
  check(expires == "4294967295" && body.find(north) != std::string::npos && body.find(vgroup) != std::string::npos,
        "TS 24.281 8.2.1.7.2 p1, 20.2.1.3 p7: the alias activation detected fulfils the <RulesForAffiliation>: the "
        "affiliation PUBLISH of 8.2.1.2 adds the group (the selected group kept)");
  harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "e1"}}));
  check(c->mcvideo_extra_groups_.contains(north), "8.2.1.2: the group affiliated by the rule");
  from = mcx::fake_sip::sent().size();
  bool suppressed = false;
  try {
    c->mcvideo_command("mcvideo-deaffiliate " + north);
  } catch (const std::exception &) {
    suppressed = true;
  }
  check(suppressed && affiliation_publish_after(from).first.empty() && c->mcvideo_extra_groups_.contains(north),
        "TS 24.281 8.2.1.2 p3: the user's de-affiliation from a group a fulfilled rule affiliated, with "
        "<manual-deaffiliation-not-allowed-if-affiliation-rules-are-met> true, suppressed (no PUBLISH)");
  from = mcx::fake_sip::sent().size();
  c->incoming(status_notify(""));
  drain(*c);
  check(affiliation_publish_after(from).first.empty(),
        "TS 24.281 8.2.1.7.2: the alias deactivation evaluates the rule, not fulfilled: no affiliation change");

  // 8.2.1.7.3 p2: group vgroup's mandatory area; the client leaves it and comes back.
  auto d = video_client();
  mcx::location::Area area;
  area.polygon = {mcx::location::Point::at(45.0, 9.99), mcx::location::Point::at(45.0, 10.01),
                  mcx::location::Point::at(45.01, 10.01), mcx::location::Point::at(45.01, 9.99)};
  d->mcvideo_group_areas_[vgroup].mandatory = {area};
  d->mcvideo_location_rules(mcx::location::Point::at(45.005, 10.0));
  from = mcx::fake_sip::sent().size();
  d->mcvideo_location_rules(mcx::location::Point::at(45.02, 10.0));
  check(affiliation_publish_after(from).first == "0",
        "TS 24.281 8.2.1.7.3 p2: outside the group's <mandatory-geographic-area> the client de-affiliates from the "
        "group (8.2.1.2 4): Expires 0, no group left)");
  harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "e2"}}));
  from = mcx::fake_sip::sent().size();
  d->mcvideo_location_rules(mcx::location::Point::at(45.006, 10.0));
  const auto back = affiliation_publish_after(from);
  check(back.first == "4294967295" && back.second.find(vgroup) != std::string::npos,
        "TS 24.281 8.2.1.7.3: back within the area the client affiliates to the group again");
}

int main() {
  using Test = void (*)();
  const std::pair<const char *, Test> tests[] = {
      {"location_configuration", test_location_configuration},
      {"location_report_timer_and_triggers", test_location_report_timer_and_triggers},
      {"functional_alias_status_determined", test_functional_alias_status_determined},
      {"regroup_storage_and_affiliation", test_regroup_storage_and_affiliation},
      {"settings_notify_cached", test_settings_notify_cached},
      {"affiliation_status_determined", test_affiliation_status_determined},
      {"group_dynamic_data_determined", test_group_dynamic_data_determined},
      {"remote_selection_outcome", test_remote_selection_outcome},
      {"remote_selection_target", test_remote_selection_target},
      {"remote_selection_affiliation_subscription", test_remote_selection_affiliation_subscription},
      {"cancel_refused_mvea_reverts", test_cancel_refused_mvea_reverts},
      {"private_upgrade_alert_state", test_private_upgrade_alert_state},
      {"adhoc_alert_criteria_stored", test_adhoc_alert_criteria_stored},
      {"video_push_url_stored", test_video_push_url_stored},
      {"adhoc_invitation_resource_priority", test_adhoc_invitation_resource_priority},
      {"ambient_originating", test_ambient_originating},
      {"ambient_terminating", test_ambient_terminating},
      {"rules_based_affiliation", test_rules_based_affiliation},
  };
  for (const auto &[name, test] : tests) {
    try {
      test();
    } catch (const std::exception &error) {
      harness::check(false, (std::string(name) + " threw: " + error.what()).c_str());
    }
  }
  // The MIKEY-SAKKE tests, with the KMS stand-in.
  try {
    KmsStandIn kms;
    Peer bob_keys(kms, bob);
    using MikeyTest = void (*)(KmsStandIn &, Peer &);
    const std::pair<const char *, MikeyTest> mikey_tests[] = {{"mikey_ambient_originating", test_mikey_ambient_originating},
                                                              {"mikey_terminating", test_mikey_terminating},
                                                              {"pck_keylog", test_pck_keylog},
                                                              {"mikey_ambient_pre_established",
                                                               test_mikey_ambient_pre_established}};
    for (const auto &[name, test] : mikey_tests) {
      try {
        test(kms, bob_keys);
      } catch (const std::exception &error) {
        harness::check(false, (std::string(name) + " threw: " + error.what()).c_str());
      }
    }
  } catch (const std::exception &error) {
    harness::check(false, (std::string("mikey threw: ") + error.what()).c_str());
  }
  return harness::finish("mcvideo_internal");
}
