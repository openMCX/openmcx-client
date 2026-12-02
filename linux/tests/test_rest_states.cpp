//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCPTT client's stored data and timers of the service settings, affiliation, group dynamic data,
// functional alias and location procedures that no capture shows (docs/STEP4_UNIT_TESTS.md): the Client is driven
// in-process (tests/client_harness.hpp) as each cited item says, and the outcome asserted is the one the item
// requires, read from the specification's text.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), IETF RFC 4354, RFC 3863, RFC 3903.

#include "client_harness.hpp"

namespace {

using harness::check;

const char *pidf_ns = "urn:ietf:params:xml:ns:pidf";

//------------------------------------------------------------------------------
// Helper: run the work the client deferred to its run loop (Client::schedule).
void run_pending(mcx::Client &c) {
  for (int round = 0; round < 8 && !c.pending_.empty(); ++round) {
    auto tasks = std::move(c.pending_);
    c.pending_.clear();
    for (auto &task : tasks) task();
  }
}

//------------------------------------------------------------------------------
// Helper: a request from the MCPTT server (the participating function), as the engine hands it over.
mcx::SipMessage server_request(const std::string &method, const std::string &dialog,
                               std::vector<mcx::SipHeader> headers, const std::string &type, const std::string &body) {
  mcx::SipMessage m;
  m.method = method;
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = "sip:mcptt@mcx.test";
  m.to_uri = "sip:alice@mcx.test";
  m.dialog_id = dialog;
  m.headers = std::move(headers);
  m.headers.push_back({"P-Asserted-Identity", "<sip:mcptt@mcx.test>"});
  m.content_type = type;
  m.body = body;
  m.parts = {{type, body}};
  return m;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 7.2.3, on a 3xx, 4xx or 5xx to the PUBLISH for the service settings only: "the MCPTT client: [...]
// 2) shall consider that the MCPTT service settings attempted in the SIP PUBLISH request has not been successful."
// The settings in force are those of the last successful publication: its entity-tag (RFC 3903, the handle of the
// settings at the server) stays, and a refused removal leaves the client with its settings (still authorised).
void test_settings_publish_refused() {
  auto c = harness::client();
  c->authorized_ = true;
  c->settings_publish(mcx::mcptt_service, false);
  harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
  check(c->auth_etag_ == "etag-1", "7.2.3: the accepted settings' entity-tag kept (the base of the next PUBLISH)");
  c->settings_publish(mcx::mcptt_service, false);
  harness::answer_last("PUBLISH", harness::response(403, {{"SIP-ETag", "etag-2"}, {"Warning", "399 mcx \"no\""}}));
  // TS 24.379 7.2.3 2) (3xx-5xx): the refused settings are not taken as in force.
  check(c->auth_etag_ == "etag-1", "TS 24.379 7.2.3 2): a refused PUBLISH's settings not taken (entity-tag kept)");
  check(c->status_.value("settings_publication", mcx::Json::object()).value("status", 0) == 403,
        "TS 24.379 7.2.3 2): the outcome of the attempt recorded as unsuccessful (403)");
  c->settings_publish(mcx::mcptt_service, true);
  harness::answer_last("PUBLISH", harness::response(500));
  check(c->authorized_ && c->auth_etag_ == "etag-1",
        "TS 24.379 7.2.3 2): a refused removal of the settings has not removed them (still authorised)");
  c->settings_publish(mcx::mcptt_service, false);
  harness::answer_last("PUBLISH", harness::response(302));
  check(c->auth_etag_ == "etag-1", "TS 24.379 7.2.3 2): a 3xx too is not a successful publication");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 7.2.2 (the service authorisation PUBLISH): "Upon receiving a SIP 3xx, 4xx, or 5xx response to the
// above SIP PUBLISH request, the MCPTT client: [...] 2) shall consider that the MCPTT client is not authorised." The
// initial publication refused leaves the client unauthorised; the refresh of an authorised client (SIP-If-Match)
// refused takes the authorisation away (and with it the affiliation, clause 9.2.1.2).
void test_service_authorisation_refused() {
  for (const int status : {302, 403, 500}) {
    auto c = harness::client();
    c->authorize();
    const auto *publish = mcx::fake_sip::last("PUBLISH");
    check(publish != nullptr, "7.2.2: the service authorisation PUBLISH sent");
    harness::answer_last("PUBLISH", harness::response(status));
    check(!c->authorized_, ("TS 24.379 7.2.2 p5 2): the initial PUBLISH refused (" + std::to_string(status) +
                            "): the client considers that it is not authorised")
                               .c_str());
    auto d = harness::client();
    d->authorized_ = d->affiliated_ = true;
    d->auth_etag_ = "etag-1";
    d->authorize();
    harness::answer_last("PUBLISH", harness::response(status));
    check(!d->authorized_ && !d->affiliated_,
          "TS 24.379 7.2.2 p5 2): the refreshing PUBLISH of an authorised client refused: not authorised any more");
  }
  auto e = harness::client();
  e->authorize();
  harness::answer_last("PUBLISH", harness::response(200, {{"SIP-ETag", "etag-1"}}));
  check(e->authorized_, "7.2.2: the 200 (OK) to the PUBLISH: authorised (the refusal's counterpart)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 7.2.4: on a NOTIFY of the poc-settings subscription "the MCPTT client shall cache: 1) the
// <am-settings> element of the poc-settings+xml MIME body for each MCPTT client identified by the "id" attribute
// according to IETF RFC 4354 as the current Answer-mode indication of that MPCTT client; and 2) the
// <selected-user-profile-index> element [...] as the active MCPTT service user profile of that MCPTT client." The body
// as clause 7.4.1.2.2 and its example (table 7.4.1.2.2-3) build it, for two clients.
void test_settings_notify_cached() {
  auto c = harness::client();
  c->authorized_ = true;
  std::istringstream none;
  c->settings_command(mcx::mcptt_service, "settings-subscribe", none);
  const auto *subscribe = mcx::fake_sip::last("SUBSCRIBE");
  check(subscribe && subscribe->event == "poc-settings", "7.2.4: the poc-settings subscription sent");
  if (!subscribe) return;
  const std::string own = "urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c", other = "urn:uuid:0000-other-client";
  const auto settings = [&](const char *own_mode, unsigned own_index, const char *other_mode, unsigned other_index) {
    return std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                       "<poc-settings xmlns=\"urn:oma:params:xml:ns:poc:poc-settings\" "
                       "xmlns:mcs10Set=\"urn:3gpp:mcsSettings:1.0\">") +
           "<entity id=\"" + own + "\"><am-settings><answer-mode>" + own_mode +
           "</answer-mode></am-settings><mcs10Set:selected-user-profile-index><mcs10Set:user-profile-index>" +
           std::to_string(own_index) + "</mcs10Set:user-profile-index></mcs10Set:selected-user-profile-index></entity>" +
           "<entity id=\"" + other + "\"><am-settings><answer-mode>" + other_mode +
           "</answer-mode></am-settings><mcs10Set:selected-user-profile-index><mcs10Set:user-profile-index>" +
           std::to_string(other_index) +
           "</mcs10Set:user-profile-index></mcs10Set:selected-user-profile-index></entity></poc-settings>";
  };
  auto notify = server_request("NOTIFY", subscribe->dialog, {{"Event", "poc-settings"}, {"Subscription-State", "active"}},
                               "application/poc-settings+xml", settings("automatic", 1, "manual", 3));
  check(c->extra_notify(mcx::mcptt_service, notify).status_code == 200, "7.2.4: the NOTIFY accepted");
  const auto &cached = c->mcptt_procedures_.service_settings;
  // TS 24.379 7.2.4 1)
  check(cached.contains(own) && cached[own].value("answer_mode", "") == "automatic" && cached.contains(other) &&
            cached[other].value("answer_mode", "") == "manual",
        "TS 24.379 7.2.4 1): each client's <am-settings> cached as its current Answer-mode indication");
  // TS 24.379 7.2.4 2)
  check(cached.contains(own) && cached[own].value("profile_index", 0u) == 1u && cached.contains(other) &&
            cached[other].value("profile_index", 0u) == 3u,
        "TS 24.379 7.2.4 2): each client's <selected-user-profile-index> cached as its active user profile");
  // A later NOTIFY replaces what was cached for each client.
  notify.body = settings("manual", 2, "automatic", 4);
  notify.parts = {{notify.content_type, notify.body}};
  c->extra_notify(mcx::mcptt_service, notify);
  check(cached.contains(own) && cached.contains(other) && cached[own].value("answer_mode", "") == "manual" &&
            cached[own].value("profile_index", 0u) == 2u && cached[other].value("answer_mode", "") == "automatic" &&
            cached[other].value("profile_index", 0u) == 4u,
        "TS 24.379 7.2.4 1), 2): the current values are those of the last notification");
}

//------------------------------------------------------------------------------
// Helper: a per-user affiliation PIDF of TS 24.379 clause 9.3.1.2 (one <tuple> per client: {client ID, {group,
// status}...}).
using ClientGroups = std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>>;
std::string affiliation_pidf(const std::string &user, const ClientGroups &clients) {
  std::string xml = std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<presence xmlns=\"") + pidf_ns +
                    "\" xmlns:mcpttPI10=\"urn:3gpp:ns:mcpttPresInfo:1.0\" entity=\"" + user + "\">";
  for (const auto &[client, groups] : clients) {
    xml += "<tuple id=\"" + client + "\"><status>";
    for (const auto &[group, status] : groups)
      xml += "<mcpttPI10:affiliation group=\"" + group + "\" status=\"" + status + "\"/>";
    xml += "</status></tuple>";
  }
  return xml + "</presence>";
}

// Helper: an E-UTRAN cell global identity (MCC/MNC digits and the 28-bit cell identity), as a cell report has it.
std::string ecgi(unsigned cell) {
  std::string bits;
  for (int bit = 27; bit >= 0; --bit) bits += (cell >> bit) & 1 ? '1' : '0';
  return "001010" + bits;
}

bool has(const std::vector<std::string> &list, const std::string &item) {
  return std::find(list.begin(), list.end(), item) != list.end();
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.3: "Upon receiving a SIP NOTIFY request [...] if SIP NOTIFY request contains an
// application/pidf+xml MIME body indicating per-user affiliation information constructed according to clause 9.3.1,
// then the MCPTT client shall determine affiliation status of the MCPTT user for each MCPTT group at the MCPTT
// client(s) in the MIME body." Two paths in the client: this client's own affiliation status subscription
// (Client::affiliation_notify), and the subscription to another user's affiliation (affiliation-subscribe,
// Client::extra_notify), whose user may have several clients (clause 9.3.1.2 3): one <tuple> per client).
void test_affiliation_status_determined() {
  const std::string own = "urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c";
  {
    auto c = harness::client();
    c->authorized_ = true;
    c->subscription_ = "affiliation-dialog";
    auto notify = server_request(
        "NOTIFY", c->subscription_, {{"Event", "presence"}, {"Subscription-State", "active"}}, "application/pidf+xml",
        affiliation_pidf("sip:alice.mcptt@mcx.test",
                         {{own, {{"sip:operations@mcx.test", "affiliated"}, {"sip:north@mcx.test", "affiliating"}}},
                          {"urn:uuid:other-client", {{"sip:south@mcx.test", "affiliated"}}}}));
    check(c->affiliation_notify(notify).status_code == 200, "9.2.1.3: the NOTIFY accepted");
    // TS 24.379 9.2.1.3 (the NOTIFY paragraph): each group at this client, with its status.
    check(c->affiliation_statuses_.value("sip:operations@mcx.test", "") == "affiliated" &&
              c->affiliation_statuses_.value("sip:north@mcx.test", "") == "affiliating",
          "TS 24.379 9.2.1.3: the affiliation status of each group at this client determined from the NOTIFY");
    check(c->affiliated_, "TS 24.379 9.2.1.3: the selected group notified affiliated: the client is affiliated to it");
    // A later NOTIFY without the selected group: no longer affiliated to it.
    notify.body = affiliation_pidf("sip:alice.mcptt@mcx.test", {{own, {{"sip:north@mcx.test", "affiliated"}}}});
    notify.parts = {{notify.content_type, notify.body}};
    c->affiliation_notify(notify);
    check(!c->affiliated_ && !c->affiliation_statuses_.contains("sip:operations@mcx.test") &&
              c->affiliation_statuses_.value("sip:north@mcx.test", "") == "affiliated",
          "TS 24.379 9.2.1.3: the status determined anew from each NOTIFY");
  }
  {
    // Another user's affiliation, one client.
    auto c = harness::client();
    c->authorized_ = true;
    std::istringstream words("sip:bob.mcptt@mcx.test");
    c->target_affiliation_command(mcx::mcptt_service, "affiliation-subscribe", words);
    const auto *subscribe = mcx::fake_sip::last("SUBSCRIBE");
    check(subscribe != nullptr, "9.2.1.3: the subscription to bob's affiliation sent");
    if (!subscribe) return;
    auto notify = server_request("NOTIFY", subscribe->dialog, {{"Event", "presence"}, {"Subscription-State", "active"}},
                                 "application/pidf+xml",
                                 affiliation_pidf("sip:bob.mcptt@mcx.test",
                                                  {{"urn:uuid:bob-1", {{"sip:operations@mcx.test", "affiliated"},
                                                                       {"sip:north@mcx.test", "deaffiliating"}}}}));
    c->extra_notify(mcx::mcptt_service, notify);
    const auto &known = c->mcptt_procedures_.target_affiliations;
    const auto bob = known.find("sip:bob.mcptt@mcx.test");
    check(bob != known.end() && bob->second.client_id == "urn:uuid:bob-1" &&
              has(bob->second.groups, "sip:operations@mcx.test") && !has(bob->second.groups, "sip:north@mcx.test"),
          "TS 24.379 9.2.1.3: another user's affiliation status per group at its client (deaffiliating: not "
          "affiliated)");
    // The same user at two clients (clause 9.3.1.2 3)): each client's groups.
    notify.body = affiliation_pidf("sip:bob.mcptt@mcx.test",
                                   {{"urn:uuid:bob-1", {{"sip:operations@mcx.test", "affiliated"}}},
                                    {"urn:uuid:bob-2", {{"sip:south@mcx.test", "affiliated"}}}});
    notify.parts = {{notify.content_type, notify.body}};
    c->extra_notify(mcx::mcptt_service, notify);
    const auto &clients = c->mcptt_procedures_.target_client_groups;
    const auto per_client = clients.find("sip:bob.mcptt@mcx.test");
    const bool both_known = per_client != clients.end() && per_client->second.size() == 2 &&
                            per_client->second.contains("urn:uuid:bob-1") &&
                            per_client->second.contains("urn:uuid:bob-2") &&
                            has(per_client->second.at("urn:uuid:bob-1"), "sip:operations@mcx.test") &&
                            has(per_client->second.at("urn:uuid:bob-2"), "sip:south@mcx.test") &&
                            !has(per_client->second.at("urn:uuid:bob-1"), "sip:south@mcx.test");
    check(both_known,
          "TS 24.379 9.2.1.3: the affiliation status for each group at each of the user's clients (two <tuple>s)");
    const auto after = known.find("sip:bob.mcptt@mcx.test");
    check(after != known.end() && after->second.client_id == "urn:uuid:bob-1",
          "9.2.1.2 5) d): the client a mandatory-mode change targets stays the one known before");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.5: on a MESSAGE with an affiliation command (annex F.4) the client "1) shall send a SIP 200
// (OK) response [...]; 2) shall seek confirmation of the list of MCPTT groups for affiliation and the list of MCPTT
// groups for de-affiliation, resulting in an accepted list of MCPTT groups for affiliation and an accepted list of
// MCPTT groups for de-affiliation; and 3) shall perform the procedures specified in clause 9.2.1.2 [...] for a) each
// MCPTT group in the accepted list [...] for affiliation [...]". Nothing is changed before the user answers; what is
// done is what the user accepted.
void test_negotiated_affiliation_confirmation() {
  const std::string command = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                              "<command-list xmlns=\"urn:3gpp:ns:affiliationCommand:1.0\">"
                              "<affiliate><group>sip:north@mcx.test</group><group>sip:south@mcx.test</group></affiliate>"
                              "</command-list>";
  const auto message = server_request("MESSAGE", "", {}, "application/vnd.3gpp.mcptt-affiliation-command+xml", command);
  auto c = harness::client();
  c->authorized_ = true;
  const auto before = mcx::fake_sip::count("PUBLISH");
  check(c->affiliation_command_message(mcx::mcptt_service, message).status_code == 200, "9.2.1.5 1): 200 (OK)");
  // TS 24.379 9.2.1.5 2): the request is held for the user's confirmation; no change yet.
  check(mcx::fake_sip::count("PUBLISH") == before && c->monitored_groups_.empty(),
        "TS 24.379 9.2.1.5 2): no affiliation change before the user's confirmation");
  const auto held = c->mcptt_procedures_.affiliation_command;
  check(held.is_object() && held.value("affiliate", std::vector<std::string>{}).size() == 2,
        "TS 24.379 9.2.1.5 2): the lists offered to the user for confirmation");
  // The user accepts north only: the accepted list for affiliation is {north}.
  c->affiliation_command_answer(mcx::mcptt_service, true, {"sip:north@mcx.test"});
  check(has(c->monitored_groups_, "sip:north@mcx.test") && !has(c->monitored_groups_, "sip:south@mcx.test"),
        "TS 24.379 9.2.1.5 2): only the accepted list is affiliated (north, not south)");
  check(mcx::fake_sip::count("PUBLISH") == before + 1, "9.2.1.5 3): one affiliation PUBLISH (clause 9.2.1.2)");
  // A declined request changes nothing.
  auto d = harness::client();
  d->authorized_ = true;
  d->affiliation_command_message(mcx::mcptt_service, message);
  const auto published = mcx::fake_sip::count("PUBLISH");
  d->affiliation_command_answer(mcx::mcptt_service, false, {});
  check(mcx::fake_sip::count("PUBLISH") == published && d->monitored_groups_.empty(),
        "TS 24.379 9.2.1.5 2): declined by the user: empty accepted lists, no change");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.6: "Upon receiving a SIP NOTIFY request [...] if the SIP NOTIFY request contains an
// application/pidf+xml MIME body indicating per-group dynamic data information constructed according to clause 9.3.1,
// then the MCPTT client shall determine per-group dynamic data of the MCPTT group in the MIME body." The body of clause
// 9.3.1.2 (per-group dynamic data): <groupStatus> with ModifiedBy, <additionalData> with groupBroadcastAlias,
// groupRegroupAlias and groupCallOngoing, one <tuple> per affiliated member with its clients.
void test_group_dynamic_data_determined() {
  auto c = harness::client();
  c->authorized_ = true;
  std::istringstream words("sip:operations@mcx.test");
  c->gdd_command(mcx::mcptt_service, "gdd-subscribe", words);
  const auto *subscribe = mcx::fake_sip::last("SUBSCRIBE");
  check(subscribe != nullptr, "9.2.1.6: the group dynamic data subscription sent");
  if (!subscribe) return;
  const std::string body =
      std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<presence xmlns=\"") + pidf_ns +
      "\" xmlns:mcpttPI10=\"urn:3gpp:ns:mcpttPresInfo:1.0\" entity=\"sip:operations@mcx.test\">"
      "<mcpttPI10:groupStatus ModifiedBy=\"sip:bob.mcptt@mcx.test\">emergency</mcpttPI10:groupStatus>"
      "<mcpttPI10:additionalData groupBroadcastAlias=\"sip:bcast@mcx.test\" groupRegroupAlias=\"sip:regroup@mcx.test\" "
      "groupCallOngoing=\"true\"/>"
      "<tuple id=\"sip:bob.mcptt@mcx.test\"><status><mcpttPI10:affiliation client=\"urn:uuid:bob-1\"/>"
      "<mcpttPI10:affiliation client=\"urn:uuid:bob-2\"/></status></tuple>"
      "<tuple id=\"sip:carol.mcptt@mcx.test\"><status><mcpttPI10:affiliation client=\"urn:uuid:carol-1\"/></status>"
      "</tuple></presence>";
  const auto notify = server_request("NOTIFY", subscribe->dialog,
                                     {{"Event", "presence"}, {"Subscription-State", "active"}}, "application/pidf+xml", body);
  check(c->extra_notify(mcx::mcptt_service, notify).status_code == 200, "9.2.1.6: the NOTIFY accepted");
  const auto data = c->mcptt_procedures_.gdd.value("sip:operations@mcx.test", mcx::Json::object());
  check(data.value("group_status", "") == "emergency" && data.value("modified_by", "") == "sip:bob.mcptt@mcx.test",
        "TS 24.379 9.2.1.6 p4: the group's status and its ModifiedBy determined");
  check(data.value("broadcast_alias", "") == "sip:bcast@mcx.test" &&
            data.value("regroup_alias", "") == "sip:regroup@mcx.test" && data.value("call_ongoing", false),
        "TS 24.379 9.2.1.6 p4: the group's broadcast and regroup aliases and the ongoing call determined");
  const auto members = data.value("members", mcx::Json::array());
  check(members.size() == 2 && members[0].value("id", "") == "sip:bob.mcptt@mcx.test" &&
            members[0].value("clients", mcx::Json::array()).size() == 2,
        "TS 24.379 9.2.1.6 p4: the affiliated members and their clients determined");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9A.2.1.3: "Upon receiving a SIP NOTIFY request [...] if SIP NOTIFY request contains an
// application/pidf+xml MIME body indicating per-user functional alias information constructed according to clause
// 9A.3.1, then the MCPTT client shall determine the status of each functional alias for the MCPTT user in the MIME
// body". The body of clause 9A.3.1.2 (per-user): <functionalAlias functionalAliasID status>.
void test_functional_alias_status_determined() {
  auto c = harness::client();
  c->authorized_ = true;
  c->alias_status_dialog_ = "alias-dialog";
  const auto pidf = [](const std::vector<std::pair<std::string, std::string>> &aliases) {
    std::string xml = std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<presence xmlns=\"") + pidf_ns +
                      "\" xmlns:mcpttPIFA10=\"urn:3gpp:ns:mcpttPresInfoFA:1.0\" entity=\"sip:alice.mcptt@mcx.test\">"
                      "<tuple id=\"urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c\"><status>";
    for (const auto &[alias, status] : aliases)
      xml += "<mcpttPIFA10:functionalAlias functionalAliasID=\"" + alias + "\" status=\"" + status + "\"/>";
    return xml + "</status></tuple></presence>";
  };
  auto notify = server_request("NOTIFY", c->alias_status_dialog_,
                               {{"Event", "presence"}, {"Subscription-State", "active"}}, "application/pidf+xml",
                               pidf({{"sip:driver@mcx.test", "activated"},
                                     {"sip:medic@mcx.test", "activating"},
                                     {"sip:chief@mcx.test", "take-over-possible"},
                                     {"sip:pilot@mcx.test", "deactivating"}}));
  check(c->alias_status_notify(notify).status_code == 200, "9A.2.1.3: the NOTIFY accepted");
  // TS 24.379 9A.2.1.3 (the NOTIFY paragraph): the status of each alias. Activated and deactivating (not yet
  // deactivated) are active; activating is not yet; take-over-possible may be taken over.
  check(c->active_aliases_.contains("sip:driver@mcx.test") && c->active_aliases_.contains("sip:pilot@mcx.test") &&
            !c->active_aliases_.contains("sip:medic@mcx.test") && !c->active_aliases_.contains("sip:chief@mcx.test"),
        "TS 24.379 9A.2.1.3: the activation status of each functional alias determined (active ones)");
  check(c->takeover_possible_aliases_.contains("sip:chief@mcx.test") && c->takeover_possible_aliases_.size() == 1,
        "TS 24.379 9A.2.1.3: an alias notified take-over-possible determined as such");
  // A later NOTIFY: the status determined anew.
  notify.body = pidf({{"sip:medic@mcx.test", "activated"}});
  notify.parts = {{notify.content_type, notify.body}};
  c->alias_status_notify(notify);
  check(c->active_aliases_ == std::set<std::string>{"sip:medic@mcx.test"} && c->takeover_possible_aliases_.empty(),
        "TS 24.379 9A.2.1.3: each NOTIFY gives the current status of each alias");
}

//------------------------------------------------------------------------------
// Helper: a location reporting configuration or request MESSAGE of the participating function (TS 24.379 clauses
// 13.3.2.1 and 13.3.3.1), its location-info body (annex F.3) written with the protocol library's writer (test input).
mcx::SipMessage location_message(const mcx::location::Content &content) {
  return server_request("MESSAGE", "",
                        {{"Accept-Contact", "*;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcptt\""}},
                        "application/vnd.3gpp.mcptt-location-info+xml",
                        mcx::location::to_xml(content, mcx::location::Service::Mcptt));
}

mcx::location::Configuration location_configuration(const mcx::Json &json, bool full = true) {
  unsigned next = 0;
  auto configuration =
      mcx::location::configuration_from_json(json, [&] { return "generated-" + std::to_string(++next); });
  configuration.full = full;
  return configuration;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 13.3.2.1: on a location reporting configuration "the MCPTT client: 1) shall replace or modify the
// stored contents of the <Configuration> elements, consistent with the <ConfigScope> value, and then store the
// location configuration; 2) shall set the location reporting triggers accordingly; and 3) shall start the
// minimumReportInterval timer." (Annex F.3.3: ConfigScope "Full" replaces, "Update" is in addition to the previous
// configuration.)
void test_location_configuration() {
  auto c = harness::client();
  c->authorized_ = true;
  const auto start = mcx::monotonic_ms();
  // A Full configuration: the serving cell, a minimumReportInterval of 10 s, a trigger on any change of the cell.
  const auto full = location_configuration({{"non_emergency", {{"serving_ecgi", true}, {"minimum_interval", 10}}},
                                            {"triggers", {{{"id", "cell-change"}, {"any_change", "cell"}}}}});
  check(c->location_incoming(location_message(full)).has_value(), "13.3.2.1: the configuration MESSAGE handled");
  // TS 24.379 13.3.2.1 1)
  check(c->location_.configured() && c->location_.configuration().triggers.size() == 1 &&
            c->location_.configuration().triggers[0].id == "cell-change",
        "TS 24.379 13.3.2.1 1): the received configuration stored");
  // TS 24.379 13.3.2.1 2): the trigger set: a change of the serving cell fires it.
  c->location_.radio(mcx::location::Dimension::Cell, ecgi(1), start + 1);
  c->location_.radio(mcx::location::Dimension::Cell, ecgi(2), start + 2);
  check(c->location_.pending().contains("cell-change"), "TS 24.379 13.3.2.1 2): the configured trigger fires");
  // TS 24.379 13.3.2.1 3): the minimumReportInterval timer runs from the configuration: no report before 10 s.
  const auto sent = mcx::fake_sip::count("MESSAGE");
  c->location_tick(start + 5000);
  check(mcx::fake_sip::count("MESSAGE") == sent,
        "TS 24.379 13.3.2.1 3): the minimumReportInterval timer started: no report while it runs");
  c->location_tick(start + 10500);
  check(mcx::fake_sip::count("MESSAGE") == sent + 1, "TS 24.379 13.3.2.1 3): the report once the timer has expired");
  // TS 24.379 13.3.2.1 1) "Update": in addition to the stored configuration (both triggers).
  const auto update = location_configuration({{"non_emergency", {{"coordinate", true}, {"minimum_interval", 10}}},
                                              {"triggers", {{{"id", "periodic"}, {"periodic", 60}}}}},
                                             false);
  c->location_incoming(location_message(update));
  const auto &stored = c->location_.configuration();
  check(stored.triggers.size() == 2 && stored.non_emergency && stored.non_emergency->serving_ecgi &&
            stored.non_emergency->coordinate,
        "TS 24.379 13.3.2.1 1): ConfigScope Update modifies the stored configuration (both kept)");
  // TS 24.379 13.3.2.1 1) "Full": replaces it (only the new trigger).
  const auto replace = location_configuration({{"non_emergency", {{"coordinate", true}, {"minimum_interval", 10}}},
                                               {"triggers", {{{"id", "periodic-2"}, {"periodic", 30}}}}});
  c->location_incoming(location_message(replace));
  check(c->location_.configuration().triggers.size() == 1 &&
            c->location_.configuration().triggers[0].id == "periodic-2" &&
            !c->location_.configuration().non_emergency->serving_ecgi,
        "TS 24.379 13.3.2.1 1): ConfigScope Full replaces the stored configuration");
  // TS 24.379 13.3.2.1 2): the triggers of the replaced configuration are no longer set: a cell change fires none.
  c->location_.radio(mcx::location::Dimension::Cell, ecgi(3), mcx::monotonic_ms());
  check(!c->location_.pending().contains("cell-change"),
        "TS 24.379 13.3.2.1 2): the triggers set accordingly (the replaced trigger gone)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 13.3.3.1: on a location information request "the MCPTT client: 1) shall send a location report as
// specified in clause 13.3.4; and 2) shall reset the minimumReportInterval timer." Clause 13.3.4.2 (a SIP MESSAGE of
// its own): "5) shall set the minimumReportInterval timer to the minimumReportInterval time and start the timer; 6)
// shall reset all triggers". Clause 13.3.4.2's first case (the report carried in a SIP request sent for other
// reasons, its items 1) to 3)) does not arise: the client sends every report in a MESSAGE of its own.
void test_location_report_timer_and_triggers() {
  auto c = harness::client();
  c->authorized_ = true;
  const auto configuration = location_configuration({{"non_emergency", {{"serving_ecgi", true}, {"minimum_interval", 20}}},
                                                     {"triggers", {{{"id", "cell-change"}, {"any_change", "cell"}}}}});
  c->location_incoming(location_message(configuration));
  // A request: a report at once (clause 13.3.3.1 1)).
  mcx::location::Request request;
  request.id = "req-1";
  const auto sent = mcx::fake_sip::count("MESSAGE");
  c->location_incoming(location_message(request));
  run_pending(*c);
  const auto answered = mcx::monotonic_ms();
  const auto *report = mcx::fake_sip::last("MESSAGE");
  check(mcx::fake_sip::count("MESSAGE") == sent + 1 && report && report->body.find("req-1") != std::string::npos,
        "13.3.3.1 1): the request answered by a report carrying its ReportID");
  // A trigger fires after the report (a cell change).
  c->location_.radio(mcx::location::Dimension::Cell, ecgi(4), answered + 1);
  c->location_.radio(mcx::location::Dimension::Cell, ecgi(5), answered + 2);
  // TS 24.379 13.3.3.1 2) and 13.3.4.2 5): the timer restarted by the report: none until 20 s after it.
  c->location_tick(answered + 15000);
  check(mcx::fake_sip::count("MESSAGE") == sent + 1,
        "TS 24.379 13.3.3.1 2): the minimumReportInterval timer reset by the request: no report within it");
  check(c->location_.pending().contains("cell-change"), "13.3.4.1: the fired trigger waits for the timer");
  c->location_tick(answered + 20500);
  check(mcx::fake_sip::count("MESSAGE") == sent + 2,
        "TS 24.379 13.3.4.2 5): the timer runs its minimumReportInterval time, then the waiting trigger is reported");
  // TS 24.379 13.3.4.2 6): all triggers reset by the report: none pending, and no further report without a new firing.
  check(c->location_.pending().empty(), "TS 24.379 13.3.4.2 6): all triggers reset by the report");
  c->location_tick(answered + 60000);
  check(mcx::fake_sip::count("MESSAGE") == sent + 2, "TS 24.379 13.3.4.2 6): a reset trigger sends no second report");
  // TS 24.379 13.3.4.2 5): after a triggered report the timer runs again (20 s).
  const auto last = answered + 60000;
  c->location_.radio(mcx::location::Dimension::Cell, ecgi(6), last + 1);
  c->location_tick(last + 1000);
  check(mcx::fake_sip::count("MESSAGE") == sent + 3, "13.3.4.1: a new firing after the timer: reported at once");
  c->location_.radio(mcx::location::Dimension::Cell, ecgi(7), last + 2000);
  c->location_tick(last + 5000);
  check(mcx::fake_sip::count("MESSAGE") == sent + 3,
        "TS 24.379 13.3.4.2 5): the timer started by that report holds the next one");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.2.1.2 (third paragraph): "If the affiliation to the group has been activated due to a rule being
// fulfilled and the <manual-deaffiliation-not-allowed-if-affiliation-rules-are-met> element is set to a value of
// "true", the MCPTT client shall suppress the MCPTT user's request" (no PUBLISH; NOTE 1: the user may be told); clause
// 9A.2.1.2 (third paragraph): "If the functional alias has been activated due to a location area trigger and the
// <manual-deactivation-not-allowed-if-location-criteria-met> element is set to a value of "true", the MCPTT client
// shall suppress the MCPTT user's request" to deactivate it.
void test_manual_locks() {
  const std::string selected = "sip:operations@mcx.test", north = "sip:operations-north@mcx.test";
  {
    auto c = harness::client();
    c->authorized_ = c->affiliated_ = true;
    c->mcptt_location_rules_.manual_deaffiliation_locked = {selected, north};
    c->rule_affiliated_groups_ = {selected, north};
    c->monitored_groups_ = {north};
    const auto before = mcx::fake_sip::count("PUBLISH");
    const auto refused = [&](const std::string &command) {
      try {
        c->run_command(command);
      } catch (const std::exception &) {
        return true;
      }
      return false;
    };
    check(refused("deaffiliate") && mcx::fake_sip::count("PUBLISH") == before,
          "TS 24.379 9.2.1.2 p3: de-affiliation from the selected group a rule affiliated (locked): suppressed");
    check(refused("monitor none") && mcx::fake_sip::count("PUBLISH") == before &&
              c->monitored_groups_ == std::vector<std::string>{north},
          "TS 24.379 9.2.1.2 p3: a monitored group a rule affiliated (locked) left out: suppressed");
  }
  // The alias activated by its location criterion (clause 9A.2.1.4): entering the area.
  mcx::location::Area area;
  area.polygon = {mcx::location::Point::at(44.999, 9.999), mcx::location::Point::at(44.999, 10.001),
                  mcx::location::Point::at(45.001, 10.001), mcx::location::Point::at(45.001, 9.999)};
  for (const bool locked : {true, false}) {
    const std::string alias = "sip:duty-officer.alias@mcx.test";
    auto c = harness::client();
    c->authorized_ = true;
    c->alias_status_answered_ = true;
    c->group_areas_["sip:operations@mcx.test"] = {}; // its group document read: no geographic area (no HTTP here)
    mcx::McvideoProfile::FunctionalAlias rule;
    rule.alias = alias;
    rule.activate_on_entry = {area};
    rule.manual_deactivation_locked = locked;
    c->mcptt_location_rules_.functional_aliases = {rule};
    c->mcptt_location_rules(mcx::location::Point::at(44.99, 10.0));
    const auto outside = mcx::fake_sip::count("PUBLISH");
    c->mcptt_location_rules(mcx::location::Point::at(45.0, 10.0));
    check(mcx::fake_sip::count("PUBLISH") == outside + 1 && c->mcptt_aliases_by_location_.contains(alias),
          "9A.2.1.4: entering the area activates the alias (PUBLISH)");
    const auto activated = mcx::fake_sip::count("PUBLISH");
    bool refused = false;
    try {
      c->functional_alias_command("deactivate " + alias);
    } catch (const std::exception &) {
      refused = true;
    }
    if (locked)
      check(refused && mcx::fake_sip::count("PUBLISH") == activated,
            "TS 24.379 9A.2.1.2 p3: deactivation of an alias the location trigger activated (locked): suppressed");
    else
      check(!refused && mcx::fake_sip::count("PUBLISH") == activated + 1,
            "9A.2.1.2: without the lock the user's deactivation is sent (PUBLISH)");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 annex F.3.3, <Report> <CurrentLocation> f) ii): "an optional <FunctionalAlias> element containing the
// functional alias status change that tiggered the location measurement". The deactivation of an alias (the NOTIFY of
// clause 9A.2.1.3) with no <FunctionalAliasDeactivation> trigger configured triggers no report: a later report fired by
// another trigger (<GroupCallNonEmergency>) does not carry that alias. With the trigger configured, its report does.
void test_location_report_functional_alias() {
  const std::string alias = "sip:incident-commander.alias@mcx.test";
  const auto pidf = [](const std::string &listed) {
    return std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<presence xmlns=\"") + pidf_ns +
           "\" xmlns:mcpttPIFA10=\"urn:3gpp:ns:mcpttPresInfoFA:1.0\" entity=\"sip:alice.mcptt@mcx.test\">"
           "<tuple id=\"urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c\"><status>"
           "<mcpttPIFA10:functionalAlias functionalAliasID=\"" +
           listed + "\" status=\"activating\"/></status></tuple></presence>";
  };
  for (const bool alias_trigger : {false, true}) {
    auto c = harness::client();
    c->authorized_ = true;
    c->alias_status_dialog_ = "alias-dialog";
    c->active_aliases_ = {alias};
    mcx::Json triggers = {{{"id", "group-call"}, {"event", "GroupCallNonEmergency"}}};
    if (alias_trigger) triggers.push_back({{"id", "fa-off"}, {"event", "FunctionalAliasDeactivation"}});
    const auto configuration = location_configuration(
        {{"non_emergency", {{"serving_ecgi", true}, {"minimum_interval", 1}}}, {"triggers", triggers}});
    c->location_incoming(location_message(configuration));
    const auto start = mcx::monotonic_ms();
    // The NOTIFY: the alias no longer active (another one activating).
    const auto notify = server_request("NOTIFY", c->alias_status_dialog_,
                                       {{"Event", "presence"}, {"Subscription-State", "active"}},
                                       "application/pidf+xml", pidf("sip:other.alias@mcx.test"));
    check(c->alias_status_notify(notify).status_code == 200 && !c->active_aliases_.contains(alias),
          "9A.2.1.3: the alias deactivated by the NOTIFY");
    const auto sent = mcx::fake_sip::count("MESSAGE");
    c->location_tick(start + 1500);
    if (alias_trigger) {
      const auto *report = mcx::fake_sip::last("MESSAGE");
      check(mcx::fake_sip::count("MESSAGE") == sent + 1 && report &&
                report->body.find("<FunctionalAlias>" + alias + "</FunctionalAlias>") != std::string::npos,
            "TS 24.379 F.3.3 <Report> 3)f)ii): the report fired by <FunctionalAliasDeactivation> names the alias");
      continue;
    }
    check(mcx::fake_sip::count("MESSAGE") == sent, "F.3.3: no <FunctionalAliasDeactivation> trigger: no report");
    c->location_signal(mcx::location::Event::GroupCallNonEmergency);
    c->location_tick(mcx::monotonic_ms() + 1500);
    const auto *report = mcx::fake_sip::last("MESSAGE");
    check(mcx::fake_sip::count("MESSAGE") == sent + 1 && report &&
              report->body.find("group-call") != std::string::npos &&
              report->body.find("FunctionalAlias") == std::string::npos,
          "TS 24.379 F.3.3 <Report> 3)f)ii): a report fired by <GroupCallNonEmergency>, not by a functional alias "
          "status change, carries no <FunctionalAlias>");
  }
}

} // namespace

int main() {
  test_settings_publish_refused();
  test_service_authorisation_refused();
  test_settings_notify_cached();
  test_affiliation_status_determined();
  test_negotiated_affiliation_confirmation();
  test_group_dynamic_data_determined();
  test_functional_alias_status_determined();
  test_location_configuration();
  test_location_report_timer_and_triggers();
  test_manual_locks();
  test_location_report_functional_alias();
  return harness::finish("rest_states");
}
