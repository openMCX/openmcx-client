//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCData client (TS 24.282) state machines and stored data, driven in-process
// (tests/client_harness.hpp): the priority states of annex G (MDEA, MDEG, MDEGC, MDIG, MDIGC, MDEPC, MDEPP, AH-MEA) as
// the requests, responses and received requests of clauses 6.2.7, 6.2.8, 9.2.4.2.4, 10.2.5.2.4, 16.2.1 and 16.2A move
// them; the conversation threads (clauses 9.2.1.2, 10.2.1.2.2, 10.2.1.2.3, TS 24.582 clause 6.1.1.3.2); the timers TDU1
// and TDU2; regroups, ad hoc group determination, communication release, location triggers; and the faults fixed in
// TS 24.282 step 6 package 1 (each test named fault_<n>).
//
// The rows of docs/mcdata/TRIAGE_24282.csv and TRIAGE_24582.csv with disposition unit-test are cited item by item.
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 24.582 V19.0.0 (Rel-19), TS 24.484 V19.x (Rel-19), TS 33.180.

#include "client_harness.hpp"
#include "mcx/mcdata.hpp"
#include "mcx/msrp.hpp"
#include "mcx/protocol.hpp"
#include "mcx/xml_security.hpp"

#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <cstdlib>
#include <functional>
#include <netinet/in.h>
#include <sys/socket.h>

namespace {

using harness::check;

// Helper: an entry of a std::map<std::string, Json> of the client, or an empty object.
mcx::Json entry(const std::map<std::string, mcx::Json> &map, const std::string &key) {
  const auto found = map.find(key);
  return found == map.end() ? mcx::Json::object() : found->second;
}

using mcx::Client;
using mcx::Json;
using mcx::SipResponse;
using mcx::mcdata::Info;

const std::string alice = "sip:alice.mcdata@mcx.test", bob = "sip:bob.mcdata@mcx.test",
                  carol = "sip:carol.mcdata@mcx.test", psi = "sip:mcdata@mcx.test", group = "sip:operations@mcx.test",
                  group2 = "sip:logistics@mcx.test";

//------------------------------------------------------------------------------
// A group management server stand-in over HTTPS on 127.0.0.1 (self-signed certificate for gms.test): every request
// is answered 404 (Not Found), so a group document the client asks for is not there (TS 24.282 clause 6.2.8.1.6: the
// DedicatedGroup entry of <GroupEmergencyAlert> then decides the authorisation).
struct GmsStandIn {
  std::string ca_file;
  int port = 0;

  GmsStandIn() {
    const auto dir = std::filesystem::temp_directory_path() / ("mcx-gms-data-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    ca_file = (dir / "gms.crt").string();
    key_ = EVP_EC_gen("P-256");
    cert_ = X509_new();
    X509_set_version(cert_, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert_), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert_), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert_), 86400);
    X509_set_pubkey(cert_, key_);
    auto *name = X509_get_subject_name(cert_);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("gms.test"), -1, -1,
                               0);
    X509_set_issuer_name(cert_, name);
    X509V3_CTX v3;
    X509V3_set_ctx_nodb(&v3);
    X509V3_set_ctx(&v3, cert_, cert_, nullptr, nullptr, 0);
    for (const auto &[nid, value] :
         {std::pair{NID_basic_constraints, "critical,CA:TRUE"}, std::pair{NID_subject_alt_name, "DNS:gms.test"},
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

  ~GmsStandIn() {
    stop_ = true;
    thread_.join();
    close(fd_);
    SSL_CTX_free(ctx_);
    X509_free(cert_);
    EVP_PKEY_free(key_);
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
      if (SSL_accept(ssl) == 1) {
        char buffer[4096];
        std::string text;
        while (text.find("\r\n\r\n") == std::string::npos) {
          const int n = SSL_read(ssl, buffer, sizeof(buffer));
          if (n <= 0) break;
          text.append(buffer, static_cast<std::size_t>(n));
        }
        const std::string reply = "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        SSL_write(ssl, reply.data(), static_cast<int>(reply.size()));
      }
      SSL_shutdown(ssl);
      SSL_free(ssl);
      close(connection);
    }
  }
};

GmsStandIn &gms() {
  static GmsStandIn instance;
  return instance;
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
// Helper: an MCData client of alice, registered and authorised for MCData, its Resource-Priority values set.
std::unique_ptr<Client> data_client(std::function<void(Json &)> extra = {}) {
  auto c = harness::client([&extra](Json &cfg) {
    cfg["mcdata"] = {{"user_id", alice}, {"service_uri", psi}, {"group_id", group}};
    // the group management server stand-in: no group document is found
    cfg["endpoints"] = {{"gms", "https://gms.test:8443"}, {"cms", "https://gms.test:8443"}};
    cfg["server_address"] = "127.0.0.1";
    cfg["tls"]["ca_file"] = gms().ca_file;
    cfg["address_map"] = mcx::HttpAddressMap{{"gms.test:8443", "127.0.0.1:" + std::to_string(gms().port)}};
    if (extra) extra(cfg);
  });
  c->authorized_ = c->registered_ = c->mcdata_authorized_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  c->token_ = "token";
  c->service_priorities_["mcdata"] = {
      {"emergency", "mcdatap.15"}, {"imminent_peril", "mcdatap.14"}, {"normal", "mcdatap.8"}};
  return c;
}

//------------------------------------------------------------------------------
// Helper: a final response, with an application/vnd.3gpp.mcdata-info+xml body when one is given.
SipResponse response(int status, std::optional<Info> info = std::nullopt, std::vector<mcx::SipHeader> headers = {}) {
  SipResponse r;
  r.status_code = status;
  r.headers = std::move(headers);
  if (info) {
    r.content_type = mcx::mcdata::info_mime;
    r.body = mcx::mcdata::info_xml(*info);
    r.parts = {{r.content_type, r.body}};
  }
  return r;
}

//------------------------------------------------------------------------------
// Helper: the MCData-Info of a request the client sent (its parts or its body).
Info sent_info(const mcx::fake_sip::Sent *sent) {
  if (!sent) return {};
  for (const auto &part : sent->parts)
    if (part.content_type == mcx::mcdata::info_mime) return mcx::mcdata::parse_info(part.body);
  for (const auto &part : mcx::parse_body_parts(sent->content_type, sent->body))
    if (part.content_type == mcx::mcdata::info_mime) return mcx::mcdata::parse_info(part.body);
  return {};
}

std::string header_of(const mcx::fake_sip::Sent *sent, std::string_view name) {
  if (!sent) return {};
  for (const auto &h : sent->headers)
    if (h.name == name) return h.value;
  return {};
}

//------------------------------------------------------------------------------
// Helper: an open SDS session (the MSRP endpoint not connected: the re-INVITEs carry the session's answer).
void open_session(Client &c, const std::string &session_group) {
  c.mcdata_media_ = std::make_unique<mcx::msrp::Endpoint>();
  c.mcdata_media_->listen("127.0.0.1", {});
  c.mcdata_media_session_ = true;
  c.mcdata_media_dialog_ = "dialog-1";
  c.mcdata_session_group_ = session_group;
  c.mcdata_media_answer_ = "v=0\r\n";
  c.mcdata_media_result_ = Json::object();
}

void set_states(Client &c, int mdeg, int mdegc, int mdea, int mdig, int mdigc) {
  c.mdeg_ = mdeg;
  c.mdegc_ = mdegc;
  c.mdea_ = mdea;
  c.mdig_ = mdig;
  c.mdigc_ = mdigc;
}

//------------------------------------------------------------------------------
// The request of a priority group communication and the states its response or a SIP INFO moves.
void test_group_request_states() {
  {
    auto c = data_client();
    Info info;
    c->mcdata_session_priority_state(info, group, true, true, false, false);
    check(c->mdegc_ == 2, "TS 24.282 6.2.8.1.1 p2 2): MDEGC 1 -> MDEGC 2 on the emergency group request");
    check(c->mcdata_emergency_, "TS 24.282 6.2.8.1.1 p3 1): the MCData emergency state set");
    check(c->mdeg_ == 4, "TS 24.282 6.2.8.1.1 p3 5): MDEG 1 -> MDEG 4 (confirm-pending)");
    // the group already in progress keeps MDEG 2
    auto d = data_client();
    d->mdeg_ = 2;
    Info other;
    d->mcdata_session_priority_state(other, group, true, true, false, false);
    check(d->mdeg_ == 2, "TS 24.282 6.2.8.1.1 p3 5): MDEG 2 stays MDEG 2");
  }
  // the MCData emergency state set and the user's alert outstanding (MDEA 3): a new emergency request, with an alert
  // asked for or not, carries no <alert-ind> and leaves the alert state alone (TS 24.282 6.2.8.1.1 p1 3), 4) apply
  // only at "MDEA 1"); a later release of that request (6.2.8.1.17 1)c)) then cannot clear the live alert
  for (const bool with_alert : {true, false}) {
    auto c = data_client();
    set_states(*c, 1, 1, 3, 1, 1);
    c->mcdata_emergency_ = true;
    Info info;
    c->mcdata_session_priority_state(info, group, true, true, false, with_alert);
    check(info.emergency == true && !info.alert.has_value(),
          "TS 24.282 6.2.8.1.1 p1 3), 4): the alert outstanding (MDEA 3): no <alert-ind>");
    check(c->mdea_ == 3, "TS 24.282 6.2.8.1.1 p1 3)a): MDEA 3 stays MDEA 3 (no MDEA 2 for the alert already up)");
  }
  // the MCData emergency state set and no alert (MDEA 1): p1 4) <alert-ind> false; clear: p2 4) false, p2 3)a) true
  {
    auto c = data_client();
    c->mcdata_emergency_ = true;
    Info info;
    c->mcdata_session_priority_state(info, group, true, true, false, false);
    check(info.alert == false, "TS 24.282 6.2.8.1.1 p1 4): MDEA 1, no alert asked for: <alert-ind> false");
    auto d = data_client();
    Info with;
    d->mcdata_session_priority_state(with, group, true, true, false, true);
    check(with.alert == true && d->mdea_ == 2, "TS 24.282 6.2.8.1.1 p2 3)a): <alert-ind> true, MDEA 2");
  }
  {
    auto c = data_client();
    Info info;
    c->mcdata_session_priority_state(info, group, true, false, true, false);
    check(c->mdig_ == 4 && c->mdigc_ == 2, "TS 24.282 6.2.8.1.9 p2 1)b): MDIG 1 -> MDIG 4 (confirm-pending)");
  }
  // TS 24.282 clause 6.2.8.1.4: the 2xx of the emergency request
  {
    auto c = data_client();
    set_states(*c, 4, 2, 2, 4, 1);
    c->mcdata_priority_response(response(200));
    check(c->mdeg_ == 2, "TS 24.282 6.2.8.1.4 p2 1)a): MDEG 2 on the 2xx; TS 24.282 6.2.7.1 p3 2)");
    check(c->mdea_ == 3, "TS 24.282 6.2.8.1.4 p2 1)b): MDEA 2 -> MDEA 3 without a warning 149");
    check(c->mdegc_ == 3, "TS 24.282 6.2.8.1.4 p2 1)c): MDEGC 3 on the 2xx");
    check(c->mdigc_ == 1 && c->mdig_ == 1, "TS 24.282 6.2.8.1.4 p2 1)d): MDIGC 1 and MDIG 1 on the 2xx");
    auto d = data_client();
    set_states(*d, 4, 2, 2, 1, 1);
    d->mcdata_priority_response(response(200, std::nullopt, {{"Warning", "399 mcdata \"149 SIP INFO to follow\""}}));
    check(d->mdea_ == 2, "TS 24.282 6.2.8.1.4 p2 1)b): with the warning 149 MDEA stays 2 (the SIP INFO decides)");
  }
  // TS 24.282 clause 6.2.8.1.5: the 4xx of the emergency or imminent peril request
  {
    auto c = data_client();
    set_states(*c, 4, 2, 2, 1, 1);
    c->mcdata_priority_response(response(403));
    check(c->mdegc_ == 1, "TS 24.282 6.2.8.1.5 p2 1)a): MDEGC 1 on the 4xx");
    check(c->mdeg_ == 1, "TS 24.282 6.2.8.1.5 p2 1)b): MDEG 4 -> MDEG 1 on the 4xx");
    check(c->mdea_ == 1, "TS 24.282 6.2.8.1.5 p2 1)c): the sent <alert-ind> true: MDEA 1 on the 4xx");
    auto d = data_client();
    set_states(*d, 1, 1, 1, 4, 2);
    d->mcdata_priority_response(response(486));
    check(d->mdig_ == 1, "TS 24.282 6.2.8.1.5 p2 2)a): MDIG 4 -> MDIG 1 on the 4xx");
    check(d->mdigc_ == 1, "TS 24.282 6.2.8.1.5 p2 2)b): MDIGC 1 on the 4xx");
  }
  // TS 24.282 clause 6.2.8.1.13: a SIP INFO in the dialog of the priority request
  {
    Info alert_false, alert_true;
    alert_false.alert = false;
    alert_true.alert = true;
    auto c = data_client();
    set_states(*c, 2, 3, 2, 1, 1);
    c->mcdata_priority_info(alert_false);
    check(c->mdea_ == 1, "TS 24.282 6.2.8.1.13 p3 2)a)i): <alert-ind> false: MDEA 1");
    set_states(*c, 2, 3, 2, 1, 1);
    c->mcdata_priority_info(alert_true);
    check(c->mdea_ == 3, "TS 24.282 6.2.8.1.13 p3 2)a)ii): <alert-ind> true: MDEA 3");
    Info downgraded;
    downgraded.imminent_peril = false;
    downgraded.emergency = true;
    set_states(*c, 1, 1, 1, 4, 2);
    c->mcdata_priority_info(downgraded);
    check(c->mdig_ == 1, "TS 24.282 6.2.8.1.13 p3 3)a)i): MDIG 1 (the request carried at the emergency level)");
    check(c->mdigc_ == 1, "TS 24.282 6.2.8.1.13 p3 3)a)ii): MDIGC 1");
    check(c->mdeg_ == 2, "TS 24.282 6.2.8.1.13 p3 3)a)iii): MDEG 2");
    set_states(*c, 2, 1, 4, 1, 1);
    c->mcdata_priority_info(alert_true);
    check(c->mdea_ == 3, "TS 24.282 6.2.8.1.13 p3 4)a): MDEA 4 and <alert-ind> true: MDEA 3");
    set_states(*c, 2, 1, 4, 1, 1);
    c->mcdata_priority_info(alert_false);
    check(c->mdea_ == 1, "TS 24.282 6.2.8.1.13 p3 4)b): MDEA 4 and <alert-ind> false: MDEA 1");
  }
  // TS 24.282 clauses 6.2.8.1.17 (group) and 6.2.8.1.18 (one-to-one): the communication released while requested
  {
    auto c = data_client();
    set_states(*c, 4, 2, 2, 4, 2);
    c->mcdata_priority_released();
    check(c->mdegc_ == 1, "TS 24.282 6.2.8.1.17 p2 1)a): MDEGC 1 on the release");
    check(c->mdeg_ == 1, "TS 24.282 6.2.8.1.17 p2 1)b): the confirm-pending MDEG back to MDEG 1");
    check(c->mdea_ == 1, "TS 24.282 6.2.8.1.17 p2 1)c): MDEA 2 -> MDEA 1");
    check(c->mdig_ == 1, "TS 24.282 6.2.8.1.17 p2 2)a): MDIG 4 -> MDIG 1");
    check(c->mdigc_ == 1, "TS 24.282 6.2.8.1.17 p2 2)b): MDIGC 1");
    auto d = data_client();
    d->mdepc_ = 2;
    d->mdepp_ = 3;
    d->mcdata_priority_released();
    check(d->mdepc_ == 1, "TS 24.282 6.2.8.1.18 p2 1)a): MDEPC 1 on the release");
    check(d->mdepp_ == 1, "TS 24.282 6.2.8.1.18 p2 1)b): MDEPP 3 -> MDEPP 1");
  }
}

//------------------------------------------------------------------------------
// The re-INVITE that raises or cancels the group's emergency or imminent peril state within the session, and its
// response (TS 24.282 clauses 6.2.8.1.3, 6.2.8.1.11, 6.2.8.1.14, 6.2.7.2, 6.2.7.3). Includes fault 1: MDEA 4 on the
// cancel of the communication together with the user's own alert (clause 6.2.8.1.3 p5 2)b)).
void test_group_reinvite_states() {
  // the upgrade to an emergency with an emergency alert (TS 24.282 clause 6.2.7.1 3)a) -> 6.2.8.1.1 step 3), and
  // without one (step 4)
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 1, 1, 1, 1, 1);
    c->mcdata_session_priority(true, true, true);
    const auto info = sent_info(mcx::fake_sip::last("re-INVITE"));
    check(info.emergency == true && info.alert == true,
          "TS 24.282 6.2.7.1 3)a), 6.2.8.1.1 3)a): the upgrade re-INVITE carries <alert-ind> true when the user asks for "
          "an alert");
    check(c->mdea_ == 2, "TS 24.282 6.2.8.1.1 3)a): MDEA 2 (emergency-alert-confirm-pending)");
    auto d = data_client();
    open_session(*d, group);
    set_states(*d, 1, 1, 1, 1, 1);
    d->mcdata_session_priority(true, true, false);
    check(sent_info(mcx::fake_sip::last("re-INVITE")).alert == false && d->mdea_ == 1,
          "TS 24.282 6.2.8.1.1 4): no alert asked for: <alert-ind> false, MDEA 1");
    // the MCData emergency state set and the user's alert outstanding (MDEA 3): no <alert-ind>, MDEA 3 kept
    for (const bool with_alert : {true, false}) {
      auto e = data_client();
      open_session(*e, group);
      set_states(*e, 1, 1, 3, 1, 1);
      e->mcdata_emergency_ = true;
      e->mcdata_session_priority(true, true, with_alert);
      check(!sent_info(mcx::fake_sip::last("re-INVITE")).alert.has_value() && e->mdea_ == 3,
            "TS 24.282 6.2.8.1.1 p1 3), 4): the alert outstanding: the upgrade carries no <alert-ind>, MDEA 3 kept");
    }
  }
  // the emergency group communication cancelled, no alert (MDEA 1)
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 2, 3, 1, 1, 1);
    c->mcdata_emergency_ = true;
    c->mcdata_session_priority(true, false, false);
    check(!sent_info(mcx::fake_sip::last("re-INVITE")).alert.has_value(),
          "TS 24.282 6.2.8.1.3 p3 1): MDEA 1: <emergency-ind> false only, no <alert-ind>");
    check(!c->mcdata_emergency_, "TS 24.282 6.2.8.1.3 p3 2): the MCData emergency state cleared");
    check(c->mdeg_ == 3, "TS 24.282 6.2.8.1.3 p3 3): MDEG 3 (cancel-pending)");
    harness::answer_last("re-INVITE", response(200));
    check(c->mdeg_ == 1, "TS 24.282 6.2.7.2 p4 2): MDEG 1 on the 2xx of the cancel");
    check(c->mdegc_ == 1, "TS 24.282 6.2.7.2 p4 3): MDEGC 1 on the 2xx of the cancel");
  }
  // fault 1: the cancel of the communication and of the user's own alert
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 2, 3, 3, 1, 1);
    c->mcdata_emergency_ = true;
    c->mcdata_session_priority(true, false, true);
    const auto info = sent_info(mcx::fake_sip::last("re-INVITE"));
    check(info.alert == false && info.emergency == false,
          "TS 24.282 6.2.8.1.3 p5 2)a): the re-INVITE carries <alert-ind> false with <emergency-ind> false");
    check(c->mdea_ == 4, "fault 1: TS 24.282 6.2.8.1.3 p5 2)b): MDEA 4 (cancel-pending) on the cancel with the alert");
    check(c->mdeg_ == 3, "TS 24.282 6.2.8.1.3 p5 4): MDEG 3 (cancel-pending)");
    harness::answer_last("re-INVITE", response(200));
    check(c->mdea_ == 1, "fault 1: TS 24.282 6.2.7.2 p4 4): MDEA 4 -> MDEA 1 on the 2xx without a warning 149");
  }
  // refused cancels (TS 24.282 clause 6.2.7.2, 4xx)
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 2, 3, 3, 1, 1);
    c->mcdata_session_priority(true, false, true);
    Info body;
    body.alert = true;
    harness::answer_last("re-INVITE", response(403, body));
    check(c->mdeg_ == 2, "TS 24.282 6.2.7.2 p6 1): MDEG 2 on the 4xx to the cancel");
    check(c->mdea_ == 3, "TS 24.282 6.2.7.2 p6 2): <alert-ind> true in the 4xx and no <originated-by>: MDEA 3");
    auto d = data_client();
    open_session(*d, group);
    set_states(*d, 2, 3, 3, 1, 1);
    d->mcdata_session_priority(true, false, true);
    harness::answer_last("re-INVITE", response(403));
    check(d->mdea_ == 3, "TS 24.282 6.2.7.2 p6 3): no <alert-ind>, no <originated-by>: MDEA back to its value before");
  }
  // the cancel of another user's emergency (TS 24.282 clause 6.2.8.1.14)
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 2, 1, 1, 1, 1);
    c->mcdata_group_alert_originator_ = bob;
    c->mcdata_session_priority(true, false, true);
    check(c->mdeg_ == 3, "TS 24.282 6.2.8.1.14 p3 2): MDEG 3 (cancel-pending) on the third-party cancel");
    check(sent_info(mcx::fake_sip::last("re-INVITE")).originated_by == bob,
          "TS 24.282 6.2.8.1.14: the cancel names the alert's originator in <originated-by>");
  }
  // imminent peril cancelled (TS 24.282 clauses 6.2.8.1.11, 6.2.7.3)
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 1, 1, 1, 2, 3);
    c->mcdata_session_priority(false, false, false);
    check(c->mdig_ == 3, "TS 24.282 6.2.8.1.11 p3 2): MDIG 3 (cancel-pending)");
    harness::answer_last("re-INVITE", response(200));
    check(c->mdig_ == 1, "TS 24.282 6.2.7.3 p4 2): MDIG 1 on the 2xx of the cancel");
    check(c->mdigc_ == 1, "TS 24.282 6.2.7.3 p4 3): MDIGC 1 on the 2xx of the cancel");
    auto d = data_client();
    open_session(*d, group);
    set_states(*d, 1, 1, 1, 2, 3);
    d->mcdata_session_priority(false, false, false);
    harness::answer_last("re-INVITE", response(403));
    check(d->mdig_ == 2, "TS 24.282 6.2.7.3 p5 1): MDIG 2 on the 4xx to the cancel");
  }
}

//------------------------------------------------------------------------------
// The in-progress states a received re-INVITE, INVITE or SIP MESSAGE notice gives (TS 24.282 clauses 6.2.7.4,
// 9.2.4.2.4 4A)-4C), 10.2.5.2.4 5A)-5C), 16.2.1.3).
void test_received_priority_states() {
  Info emergency;
  emergency.calling_group = group;
  emergency.calling_user = bob;
  emergency.emergency = true;
  Info imminent = emergency;
  imminent.emergency.reset();
  imminent.imminent_peril = true;
  Info cancel = emergency;
  cancel.emergency = false;
  Info imminent_cancel = imminent;
  imminent_cancel.imminent_peril = false;
  // TS 24.282 clause 6.2.7.4: a re-INVITE in the session
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 1, 1, 1, 2, 2);
    c->mcdata_media_reinvite(emergency);
    check(c->mdeg_ == 2, "TS 24.282 6.2.7.4 p2 1)c): <emergency-ind> true: MDEG 2");
    check(c->mdig_ == 1, "TS 24.282 6.2.7.4 p2 1)d): MDIG 1");
    check(c->mdigc_ == 1, "TS 24.282 6.2.7.4 p2 1)e): MDIGC 1");
    c->mcdata_media_reinvite(imminent);
    check(c->mdig_ == 2, "TS 24.282 6.2.7.4 p2 2)b): <imminentperil-ind> true: MDIG 2");
    set_states(*c, 2, 3, 3, 1, 1);
    auto own_cancel = cancel;
    own_cancel.alert = false;
    own_cancel.originated_by = alice;
    c->mcdata_media_reinvite(own_cancel);
    check(c->mdea_ == 1, "TS 24.282 6.2.7.4 p2 3)b)ii)B): <originated-by> this user: MDEA 1");
    check(c->mdeg_ == 1, "TS 24.282 6.2.7.4 p2 3)c): <emergency-ind> false: MDEG 1");
    check(c->mdegc_ == 1, "TS 24.282 6.2.7.4 p2 3)d): MDEGC 3 -> MDEGC 1");
    set_states(*c, 1, 1, 1, 2, 3);
    c->mcdata_media_reinvite(imminent_cancel);
    check(c->mdig_ == 1, "TS 24.282 6.2.7.4 p2 4)b): <imminentperil-ind> false: MDIG 1");
    check(c->mdigc_ == 1, "TS 24.282 6.2.7.4 p2 4)c): MDIGC 1");
  }
  // TS 24.282 clause 9.2.4.2.4: the INVITE of a group or one-to-one session
  {
    auto c = data_client();
    set_states(*c, 1, 1, 1, 2, 2);
    mcx::SipMessage invite;
    auto info = emergency;
    info.request_type = "group-sds-session";
    c->mcdata_media_session_state(invite, info, false);
    check(c->mdeg_ == 2, "TS 24.282 9.2.4.2.4 p2 4A)b): MDEG 2");
    check(c->mdig_ == 1, "TS 24.282 9.2.4.2.4 p2 4A)c): MDIG 1");
    check(c->mdigc_ == 1, "TS 24.282 9.2.4.2.4 p2 4A)d): MDIGC 1");
    auto other = imminent;
    other.request_type = "group-sds-session";
    c->mcdata_media_session_state(invite, other, false);
    check(c->mdig_ == 2, "TS 24.282 9.2.4.2.4 p2 4B)b): MDIG 2");
    Info priv;
    priv.request_type = "one-to-one-sds-session";
    priv.calling_user = bob;
    priv.emergency = true;
    auto d = data_client();
    d->mcdata_media_session_state(invite, priv, false);
    check(d->mdepp_ == 2, "TS 24.282 9.2.4.2.4 p2 4C)b): MDEPP 2 for the emergency private communication");
  }
  // TS 24.282 clause 10.2.5.2.4 5A)-5C): an FD invitation left to the user; 6.2.8.4.1 the CANCEL restores the states
  for (int kind = 0; kind < 3; ++kind) {
    auto c = data_client([](Json &cfg) { cfg["mcdata"]["fd"] = {{"ask_user", true}}; });
    set_states(*c, 1, 1, 1, 2, 2);
    mcx::SipMessage invite;
    invite.dialog_id = "fd-1";
    mcx::mcdata::FdSignalling fd;
    fd.conversation = mcx::mcdata::random_uuid();
    fd.message = mcx::mcdata::random_uuid();
    invite.parts = {{std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(fd)}};
    mcx::MsrpMedia offer;
    offer.file_selector = "name:\"a.txt\" size:5";
    Info info = kind == 0 ? emergency : kind == 1 ? imminent : Info{};
    if (kind == 2) {
      info.calling_user = bob;
      info.emergency = true;
    }
    Json offered;
    const auto answer = c->mcdata_media_file_offer(invite, offer, info, offered);
    check(answer && answer->status_code == 180, "the FD invitation waits for the user (TS 24.282 10.2.5.2.4 7)a))");
    if (kind == 0) {
      check(c->mdeg_ == 2, "TS 24.282 10.2.5.2.4 p2 5A)b): MDEG 2");
      check(c->mdig_ == 1, "TS 24.282 10.2.5.2.4 p2 5A)c): MDIG 1");
      check(c->mdigc_ == 1, "TS 24.282 10.2.5.2.4 p2 5A)d): MDIGC 1");
    } else if (kind == 1) {
      check(c->mdig_ == 2, "TS 24.282 10.2.5.2.4 p2 5B)b): MDIG 2");
    } else {
      check(c->mdepp_ == 2, "TS 24.282 10.2.5.2.4 p2 5C)b): MDEPP 2 for the emergency private FD");
    }
    c->mcdata_media_pending_ended("fd-1", 487);
    check(c->mdeg_ == 1 && c->mdig_ == 2 && c->mdigc_ == 2 && c->mdepp_ == 1,
          "TS 24.282 6.2.8.4.1 p1 2): the CANCEL restores MDEG, MDIG and MDEPP to their values before the INVITE");
  }
  // TS 24.282 clause 16.2.1.3: the notice of a group's in-progress state (SIP MESSAGE, not in a session)
  {
    auto c = data_client();
    const auto notice = [&](Info info) {
      info.request_uri = alice;
      return std::vector<mcx::BodyPart>{{std::string(mcx::mcdata::info_mime), mcx::mcdata::info_xml(info)}};
    };
    set_states(*c, 1, 1, 1, 1, 1);
    c->mcdata_group_state_received(notice(emergency));
    check(c->mdeg_ == 2, "TS 24.282 16.2.1.3 p1 3)b): <emergency-ind> true: MDEG 2");
    c->mdegc_ = 3;
    c->mcdata_group_state_received(notice(cancel));
    check(c->mdeg_ == 1, "TS 24.282 16.2.1.3 p1 4)b): <emergency-ind> false: MDEG 1");
    check(c->mdegc_ == 1, "TS 24.282 16.2.1.3 p1 4)c): MDEGC 1");
    c->mcdata_group_state_received(notice(imminent));
    check(c->mdig_ == 2, "TS 24.282 16.2.1.3 p1 4A)b): <imminentperil-ind> true: MDIG 2");
    c->mdigc_ = 3;
    c->mcdata_group_state_received(notice(imminent_cancel));
    check(c->mdig_ == 1, "TS 24.282 16.2.1.3 p1 4B)b): <imminentperil-ind> false: MDIG 1");
    check(c->mdigc_ == 1, "TS 24.282 16.2.1.3 p1 4B)c): MDIGC 1");
    // fault 10: the combined notice of a cancelled emergency and alert keeps its alert part
    set_states(*c, 2, 3, 3, 1, 1);
    c->mcdata_emergency_ = true;
    auto combined = cancel;
    combined.alert = false;
    combined.originated_by = alice;
    c->mcdata_group_state_received(notice(combined));
    check(c->mdea_ == 1 && !c->mcdata_emergency_,
          "fault 10: TS 24.282 16.2.1.3 p1 2)b): the combined cancellation with <originated-by> this user: MDEA 1");
    check(c->mdeg_ == 1, "TS 24.282 16.2.1.3 p1 2)c)i): MDEG 1");
    check(c->mdegc_ == 1, "TS 24.282 16.2.1.3 p1 2)c)ii): MDEGC 1");
  }
}

//------------------------------------------------------------------------------
// One-to-one emergency communications (TS 24.282 clauses 6.2.8.3, 6.2.8.4.2-6.2.8.4.4, 9.2.5.2.1.1 p8).
void test_private_states() {
  // the request of an emergency one-to-one session (6.2.8.3.2) and its 2xx (6.2.8.3.4)
  {
    auto c = data_client();
    Info info;
    c->mcdata_session_priority_state(info, bob, false, true, false, false);
    check(c->mcdata_emergency_, "TS 24.282 6.2.8.3.2 p2 1): the MCData emergency state set");
    check(c->mdepp_ == 3, "TS 24.282 6.2.8.3.2 p2 5): MDEPP 1 -> MDEPP 3 (confirm-pending)");
    c->mdepc_ = 2;
    c->mcdata_media_ = std::make_unique<mcx::msrp::Endpoint>();
    c->mcdata_session_answered(response(200));
    check(c->mdepp_ == 2, "TS 24.282 6.2.8.3.4 p2 1): MDEPP 2 on the 2xx");
    check(c->mdepc_ == 3, "TS 24.282 6.2.8.3.4 p2 2): MDEPC 3 on the 2xx");
  }
  // the upgrade of a one-to-one session (6.2.8.4.4): 2xx -> 6.2.8.3.4, 4xx -> 6.2.8.3.5
  {
    auto c = data_client();
    open_session(*c, "");
    c->mcdata_session_priority(true, true, false);
    check(c->mdepp_ == 3 && c->mdepc_ == 2, "TS 24.282 6.2.8.4.4 with 6.2.8.3.2 p2 5): the upgrade sets MDEPP 3");
    harness::answer_last("re-INVITE", response(200));
    check(c->mdepp_ == 2 && c->mdepc_ == 3, "TS 24.282 6.2.8.4.4 p3 2): the 2xx: the actions of 6.2.8.3.4");
    auto d = data_client();
    open_session(*d, "");
    d->mcdata_session_priority(true, true, false);
    harness::answer_last("re-INVITE", response(403));
    check(d->mdepc_ == 1, "TS 24.282 6.2.8.3.5 p1 1): MDEPC 1 on the 4xx; TS 24.282 6.2.8.4.4 p4");
    check(d->mdepp_ == 1, "TS 24.282 6.2.8.3.5 p1 2): MDEPP 3 -> MDEPP 1 on the 4xx");
  }
  // the cancel (6.2.8.4.3 with 6.2.8.3.6) and the third-party cancel (6.2.8.3.8)
  {
    auto c = data_client();
    open_session(*c, "");
    c->mcdata_session_emergency_ = c->mcdata_emergency_ = true;
    c->mdepc_ = 3;
    c->mdepp_ = 2;
    c->mcdata_session_priority(true, false, false);
    check(c->mdepp_ == 3, "TS 24.282 6.2.8.3.6 p3 3): MDEPP 3 (cancel-pending)");
    harness::answer_last("re-INVITE", response(200));
    check(!c->mcdata_emergency_, "TS 24.282 6.2.8.3.6 p3 2): the MCData emergency state cleared");
    check(c->mdepp_ == 1, "TS 24.282 6.2.8.4.3 p4 2): MDEPP 1 on the 2xx of the cancel");
    check(c->mdepc_ == 1, "TS 24.282 6.2.8.4.3 p4 3): MDEPC 1 on the 2xx of the cancel");
    // the refused cancel
    for (int variant = 0; variant < 2; ++variant) {
      auto d = data_client();
      open_session(*d, "");
      d->mcdata_session_emergency_ = d->mcdata_emergency_ = true;
      d->mdepc_ = 3;
      d->mdepp_ = 2;
      d->mcdata_session_priority(true, false, false);
      Info body;
      body.emergency = true;
      harness::answer_last("re-INVITE", variant == 0 ? response(403, body) : response(403));
      check(d->mdepp_ == 2, variant == 0 ? "TS 24.282 6.2.8.4.3 p5 1): <emergency-ind> true in the 4xx: MDEPP 2"
                                         : "TS 24.282 6.2.8.4.3 p5 3): a 4xx without a body: MDEPP 2");
    }
    auto e = data_client();
    open_session(*e, "");
    e->mcdata_session_emergency_ = true;
    e->mdepc_ = 1;
    e->mdepp_ = 2;
    e->mcdata_private_alert_originator_ = bob;
    e->mcdata_session_priority(true, false, true);
    check(e->mdepp_ == 3 && sent_info(mcx::fake_sip::last("re-INVITE")).originated_by == bob,
          "TS 24.282 6.2.8.3.8 p3 2): MDEPP 3 (cancel-pending) on the third-party cancel");
  }
  // the peer's re-INVITE (6.2.8.4.2)
  {
    auto c = data_client();
    open_session(*c, "");
    Info up;
    up.calling_user = bob;
    up.emergency = true;
    c->mcdata_media_reinvite(up);
    check(c->mdepp_ == 2, "TS 24.282 6.2.8.4.2 p2 1)b): <emergency-ind> true: MDEPP 2");
    c->mdepc_ = 3;
    Info down = up;
    down.emergency = false;
    c->mcdata_media_reinvite(down);
    check(c->mdepp_ == 1, "TS 24.282 6.2.8.4.2 p2 2)b): <emergency-ind> false: MDEPP 1");
    check(c->mdepc_ == 1, "TS 24.282 6.2.8.4.2 p2 2)c): MDEPC 3 -> MDEPC 1");
  }
  // Step 6 package N1: the conditions of 6.2.8.4.2 p2 1) and 2), the re-INVITE taken by the client's entry point
  // (Client::mcdata_media_invite, the MCData-Info body read as received): only a re-INVITE whose <emergency-ind> is
  // "true" (1)) or "false" (2)) moves the states; one without <emergency-ind> leaves them (the client fault found here:
  // it was read as "false", MDEPP 1 and the emergency of the communication dropped).
  {
    const auto reinvite = [](Client &c, std::optional<bool> emergency) {
      Info info;
      info.calling_user = bob;
      info.request_uri = alice;
      info.emergency = emergency;
      mcx::SipMessage m;
      m.method = "INVITE";
      m.dialog_id = "dialog-1";
      m.headers = {{"P-Asserted-Identity", "<" + psi + ">"}};
      m.parts = {{"application/sdp", "v=0\r\n"}, {std::string(mcx::mcdata::info_mime), mcx::mcdata::info_xml(info)}};
      return c.mcdata_media_invite(m);
    };
    auto c = data_client();
    open_session(*c, "");
    c->mdepc_ = 3;
    c->mdepp_ = 1;
    check(reinvite(*c, std::nullopt).status_code == 200 && c->mdepp_ == 1 && c->mdepc_ == 3 &&
              !c->mcdata_session_emergency_,
          "TS 24.282 6.2.8.4.2 p2 1): no <emergency-ind> \"true\": not an upgrade (MDEPP stays 1)");
    check(reinvite(*c, true).status_code == 200 && c->mdepp_ == 2 && c->mcdata_session_emergency_,
          "TS 24.282 6.2.8.4.2 p2 1): <emergency-ind> \"true\" in the re-INVITE's MCData-Info: its actions (MDEPP 2)");
    check(reinvite(*c, std::nullopt).status_code == 200 && c->mdepp_ == 2 && c->mdepc_ == 3 &&
              c->mcdata_session_emergency_,
          "TS 24.282 6.2.8.4.2 p2 2): no <emergency-ind> \"false\": not a cancel (MDEPP 2, MDEPC 3 kept)");
    check(reinvite(*c, false).status_code == 200 && c->mdepp_ == 1 && c->mdepc_ == 1 && !c->mcdata_session_emergency_,
          "TS 24.282 6.2.8.4.2 p2 2): <emergency-ind> \"false\" in the re-INVITE's MCData-Info: its actions (MDEPP 1, "
          "MDEPC 1)");
  }
  // the BYE releases the communication's resources (6.2.8.4.1 p2 1))
  {
    auto c = data_client();
    open_session(*c, "");
    c->mcdata_media_close();
    check(!c->mcdata_media_ && !c->mcdata_media_session_ && c->mcdata_media_dialog_.empty(),
          "TS 24.282 6.2.8.4.1 p2 1): the resources of the communication released");
  }
}

//------------------------------------------------------------------------------
// The pre-established session: the re-INVITE "establish-success" of a priority REFER (TS 24.282 clauses 6.2.8.1.16,
// 9.2.5.2.1.1 p8 3)) and fault 8, the modification of the session (clause 18.3.4.1.2).
std::unique_ptr<Client> pre_client() {
  auto c = data_client();
  c->mcdata_pre_ = std::make_unique<Client::McdataPreSession>();
  c->mcdata_pre_->dialog = "pre-1";
  c->mcdata_pre_->uri = "sip:pre-1@mcdata.mcx.test";
  c->mcdata_pre_->state = "established";
  c->mcdata_pre_->local.address = "127.0.0.1";
  c->mcdata_pre_->local.port = 7000;
  c->mcdata_pre_->local.path = "msrp://127.0.0.1:7000/abc;tcp";
  c->mcdata_pre_->local.accept_types = {mcx::mcdata::signalling_mime, mcx::mcdata::payload_mime};
  return c;
}

mcx::SipMessage pre_reinvite(const std::string &state, const Info &info, const std::string &sdp = {}) {
  mcx::SipMessage m;
  m.method = "INVITE";
  m.dialog_id = "pre-1";
  std::string body = mcx::mcdata::info_xml(info);
  const auto at = body.find("</mcdata-Params>");
  if (!state.empty() && at != std::string::npos)
    body.insert(at, "<mcdata-communication-state>" + state + "</mcdata-communication-state>");
  m.parts = {{std::string(mcx::mcdata::info_mime), body}};
  if (!sdp.empty()) m.parts.push_back({"application/sdp", sdp});
  return m;
}

void test_pre_established() {
  {
    for (int variant = 0; variant < 2; ++variant) {
      auto c = pre_client();
      c->mcdata_pre_->communication = "requested";
      c->mcdata_pre_->priority = "emergency";
      c->mcdata_pre_->priority_group = true;
      set_states(*c, 4, 2, 2, 1, 1);
      Info info;
      info.emergency = true;
      if (variant == 1) info.alert = false;
      c->mcdata_pre_reinvite(pre_reinvite("establish-success", info));
      check(c->mdegc_ == 3, "TS 24.282 6.2.8.1.16 p2 1)a)ii): MDEGC 3 on the re-INVITE establish-success");
      check(c->mdea_ == (variant == 0 ? 3 : 1), variant == 0
                                                    ? "TS 24.282 6.2.8.1.16 p2 1)b)i): no <alert-ind>: MDEA 3"
                                                    : "TS 24.282 6.2.8.1.16 p2 1)b)ii): <alert-ind> false: MDEA 1");
    }
    auto c = pre_client();
    c->mcdata_pre_->communication = "requested";
    c->mcdata_pre_->priority = "imminent";
    c->mcdata_pre_->priority_group = true;
    set_states(*c, 1, 1, 1, 4, 2);
    Info info;
    info.imminent_peril = true;
    c->mcdata_pre_reinvite(pre_reinvite("establish-success", info));
    check(c->mdigc_ == 3 && c->mdig_ == 2, "TS 24.282 6.2.8.1.16 p2 2)a)i): MDIGC 3 (imminent-peril-call-granted)");
    auto d = pre_client();
    d->mcdata_pre_->communication = "requested";
    d->mcdata_pre_->priority = "emergency";
    d->mcdata_pre_->priority_group = false;
    d->mdepc_ = 2;
    d->mdepp_ = 3;
    Info priv;
    priv.emergency = true;
    d->mcdata_pre_reinvite(pre_reinvite("establish-success", priv));
    check(d->mdepp_ == 2, "TS 24.282 9.2.5.2.1.1 p8 3)a)i): MDEPP 2 on the establish-success");
    check(d->mdepc_ == 3, "TS 24.282 9.2.5.2.1.1 p8 3)a)ii): MDEPC 3 on the establish-success");
  }
  // fault 8: a modification of the session without an acceptable "m=message" offer is refused with 488
  {
    mcx::MsrpMedia good;
    good.address = "127.0.0.1";
    good.port = 9000;
    good.path = "msrp://127.0.0.1:9000/xyz;tcp";
    good.accept_types = {mcx::mcdata::signalling_mime, mcx::mcdata::payload_mime};
    const auto good_sdp = mcx::msrp_sdp(good, 2);
    const std::string audio_sdp = "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
                                  "m=audio 9000 RTP/AVP 0\r\n";
    auto other = good;
    other.accept_types = {"text/plain"};
    for (const auto &[sdp, expected, what] :
         {std::tuple{good_sdp, 200, "an acceptable offer: 200 (OK)"},
          std::tuple{audio_sdp, 488, "an offer without an m=message stream: 488"},
          std::tuple{mcx::msrp_sdp(other, 2), 488, "an offer whose accept-types lists no MCData type: 488"}}) {
      auto c = pre_client();
      mcx::SipMessage update;
      update.method = "UPDATE";
      update.dialog_id = "pre-1";
      update.content_type = "application/sdp";
      update.body = sdp;
      const auto answer = c->mcdata_pre_request(update);
      check(answer && answer->status_code == expected,
            (std::string("fault 8: TS 24.282 18.3.4.1.2 p1 1) (UPDATE): ") + what).c_str());
      auto d = pre_client();
      auto reinvite = pre_reinvite("", Info{}, sdp);
      const auto re = d->mcdata_pre_request(reinvite);
      check(re && re->status_code == expected,
            (std::string("fault 8: TS 24.282 18.3.4.1.2 p1 1) (re-INVITE): ") + what).c_str());
    }
  }
}

//------------------------------------------------------------------------------
// Ad hoc group data communications within the pre-established session (TS 24.282 clause 24.2.2.2.1), step 6 package
// N5b: the FD form of the REFER (steps 7, 8 b) i) C), D), 9 b) iii), iv), 11) a), 12), 13)) and the REFER of a
// communication following an ad hoc group emergency alert (step 10 a)-d), with the alert's group of clause 16.2A.1).
std::unique_ptr<Client> pre_adhoc_client() {
  auto c = pre_client();
  auto remote = c->mcdata_pre_->local;
  remote.path = "msrp://127.0.0.1:7100/srv;tcp";
  remote.port = 7100;
  remote.setup = "passive";
  c->mcdata_pre_->remote = remote;
  c->service_adhoc_["mcdata"] = mcx::parse_service_adhoc(
      "<?xml version=\"1.0\"?><service-configuration-info xmlns=\"urn:3gpp:ns:mcdataServiceConfig:1.0\">"
      "<service-configuration-params><on-network><anyExt><adhoc-group-data-comn>"
      "<allow-adhoc-group-data-comn-support>true</allow-adhoc-group-data-comn-support></adhoc-group-data-comn>"
      "</anyExt></on-network></service-configuration-params></service-configuration-info>");
  return c;
}

std::vector<std::string> values_of(const std::vector<mcx::SipHeader> &headers, const std::string &name) {
  std::vector<std::string> out;
  for (const auto &header : headers)
    if (header.name == name) out.push_back(header.value);
  return out;
}

void test_adhoc_pre_fd_alert() {
  const std::string fd_icsi = "urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata.fd";
  const std::vector<std::string> fd_accept{"*;+g.3gpp.icsi-ref=\"" + fd_icsi + "\";require;explicit",
                                           "*;+g.3gpp.mcdata.fd;require;explicit"};
  const auto file = std::filesystem::temp_directory_path() / ("mcx-adhoc-fd-" + std::to_string(getpid()) + ".txt");
  {
    std::ofstream out(file);
    out << "ad hoc file within the pre-established session";
  }
  for (const bool criteria : {false, true}) {
    auto c = pre_adhoc_client();
    mcx::fake_sip::sent().clear();
    c->mcdata_send_file_media(criteria ? "adhoc=criteria=member:ops" : "adhoc=" + bob + "," + carol, false,
                              file.string(), true, false, std::nullopt, "", {});
    const auto *refer = mcx::fake_sip::last("REFER");
    check(refer != nullptr && mcx::fake_sip::last("INVITE") == nullptr,
          "TS 24.282 24.2.2.2.1: an ad hoc FD goes by a REFER within the pre-established session, no INVITE");
    if (!refer) continue;
    check(values_of(refer->headers, "P-Preferred-Service") ==
              std::vector<std::string>{"urn:urn-7:3gpp-service.ims.icsi.mcdata.fd"},
          "TS 24.282 24.2.2.2.1 7)b): P-Preferred-Service the FD ICSI");
    const auto contact = header_of(refer, "Contact");
    check(contact.find("+g.3gpp.mcdata.fd") != std::string::npos &&
              contact.find("icsi.mcdata.fd,urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata\"") != std::string::npos,
          "TS 24.282 24.2.2.2.1 7)a), 16): the Contact with the FD tag and the FD and MCData ICSIs");
    bool signalling = false, sdp_file = false;
    for (const auto &part : refer->parts) {
      if (part.content_type == mcx::mcdata::signalling_mime)
        signalling = mcx::mcdata::decode_fd_signalling(part.body).mandatory_download;
      if (part.content_type == "application/sdp") sdp_file = part.body.find("a=file-selector") != std::string::npos;
    }
    check(signalling, "TS 24.282 24.2.2.2.1 13): the application/vnd.3gpp.mcdata-signalling body (FD SIGNALLING "
                      "PAYLOAD, clause 6.2.2.3)");
    check(sdp_file, "TS 24.282 24.2.2.2.1 12): the SDP offer of clause 10.2.5.2.1 (the file attributes)");
    check(sent_info(refer).request_type == "adhoc-group-fd-session",
          "TS 24.282 24.2.2.2.1 11)a): \"adhoc-group-fd-session\" (in <request-type>, D-129)");
    const auto parsed = mcx::parse_pre_established_refer(refer->headers, refer->parts);
    if (criteria) {
      check(values_of(refer->headers, "Accept-Contact") == fd_accept,
            "TS 24.282 24.2.2.2.1 9)b)iii), iv): the FD Accept-Contact header fields in the REFER");
    } else {
      check(parsed.entry_uris.size() == 2, "TS 24.282 24.2.2.2.1 8)a): the list of the called users");
      if (!parsed.entry_uris.empty())
        check(values_of(mcx::parse_refer_entry_uri(parsed.entry_uris.front()).headers, "Accept-Contact") == fd_accept,
              "TS 24.282 24.2.2.2.1 8)b)i)C), D): each entry's FD Accept-Contact header fields");
    }
    check(c->mcdata_pre_->adhoc_fd && c->mcdata_media_pre_,
          "TS 24.282 24.2.2.2.1: the FD uses the pre-established session");
  }
  {
    // TS 24.282 6.6.3.2 p5: with Data signalling protection in use, the REFER's FD SIGNALLING PAYLOAD is sealed under
    // the CSK (the participating function refuses clear signalling from such a client)
    auto c = pre_adhoc_client();
    c->cfg_["mcdata"]["protect_signalling"] = true;
    c->cfg_["security"]["key_parameter_profile"] = {
        {"message_type", 10}, {"algorithm", 1}, {"key_parameters_iei", 121}, {"encrypted_payload_iei", 120}};
    mcx::keying::KeyMessage csk;
    csk.csb_id = 0x2a000002;
    for (unsigned index = 0; index < 16; ++index) csk.key[index] = std::uint8_t(index + 7);
    c->mcdata_csk_ = csk;
    c->mcdata_csk_accepted_ = true;
    mcx::fake_sip::sent().clear();
    c->mcdata_send_file_media("adhoc=" + bob + "," + carol, false, file.string(), true, false, std::nullopt, "", {});
    const auto *refer = mcx::fake_sip::last("REFER");
    bool sealed = false;
    if (refer) {
      for (const auto &part : refer->parts)
        if (part.content_type == mcx::mcdata::signalling_mime && !part.body.empty())
          sealed = (static_cast<std::uint8_t>(part.body[0]) & 0x40) != 0;
      try {
        for (const auto &part : c->mcdata_open_signalling(refer->parts))
          if (part.content_type == mcx::mcdata::signalling_mime)
            sealed = sealed && mcx::mcdata::decode_fd_signalling(part.body).mandatory_download;
      } catch (const std::exception &) {
        sealed = false;
      }
    }
    check(sealed, "TS 24.282 6.6.3.2 p5 with 24.2.2.2.1 13): the FD SIGNALLING PAYLOAD of the REFER sealed under the "
                  "CSK (opened, it is the FD SIGNALLING PAYLOAD)");
  }
  std::filesystem::remove(file);
  for (const bool own : {true, false}) {
    auto c = pre_adhoc_client();
    mcx::fake_sip::sent().clear();
    const std::string alert_group = own ? "sip:adhoc-own@mcx.test" : "sip:adhoc-bob@mcx.test";
    if (own) {
      c->mcdata_ah_mea_ = 3;
      c->mcdata_adhoc_alert_ = {{"group", alert_group}};
    } else {
      Info alert;
      alert.adhoc_alert = true;
      alert.calling_user = bob;
      alert.calling_group = alert_group;
      c->mcdata_adhoc_alert_received(alert);
    }
    c->mcdata_send_media_sds("adhoc=alert", "after the alert", false, std::nullopt, {});
    const auto *refer = mcx::fake_sip::last("REFER");
    check(refer != nullptr, "TS 24.282 24.2.2.2.1 10): the request following the alert goes within the session");
    if (!refer) continue;
    const auto parsed = mcx::parse_pre_established_refer(refer->headers, refer->parts);
    check(!parsed.criteria && parsed.entry_uris.size() == 1, "TS 24.282 24.2.2.2.1 10)a), b): a single <entry>");
    if (parsed.entry_uris.size() == 1) {
      const auto entry = mcx::parse_refer_entry_uri(parsed.entry_uris.front());
      check(entry.target == alert_group, own ? "TS 24.282 24.2.2.2.1 10)b): the ad hoc group of the user's own alert"
                                             : "TS 24.282 24.2.2.2.1 10)b): the ad hoc group of the alert received");
      check(values_of(entry.headers, "Accept-Contact").size() == 2,
            "TS 24.282 24.2.2.2.1 10)b)i)A), B): the entry's SDS Accept-Contact header fields");
    }
    const auto info = sent_info(refer);
    check(info.adhoc_alert_group == true, "TS 24.282 24.2.2.2.1 10)d): <adhoc-grp-emg-alert-grp-ind> \"true\"");
    check(info.participant_criteria.empty(), "TS 24.282 24.2.2.2.1 NOTE 8: no criteria after an alert");
  }
  {
    auto c = pre_adhoc_client();
    mcx::fake_sip::sent().clear();
    bool refused = false;
    try {
      c->mcdata_send_media_sds("adhoc=alert", "no alert", false, std::nullopt, {});
    } catch (const std::exception &) {
      refused = true;
    }
    check(refused && mcx::fake_sip::last("REFER") == nullptr, "TS 24.282 24.2.2.2.1 10): no alert known, no REFER");
  }
}

//------------------------------------------------------------------------------
// The MCData emergency alert (TS 24.282 clauses 16.2.1.1-16.2.1.3), the cancel of a group's emergency without a
// communication (clause 6.2.7.5), faults 9 and 11.
void test_alert_states() {
  // the alert, its cancel and the responses (the group authorisation of 6.2.8.1.6: DedicatedGroup to the group)
  {
    auto c = data_client();
    c->mcdata_alert_entry_info_ = "DedicatedGroup";
    c->mcdata_alert_entry_uri_ = group;
    c->mcdata_alert(true, "", "");
    check(c->mcdata_emergency_, "TS 24.282 16.2.1.1 p4 7): the MCData emergency state set");
    check(c->mdea_ == 2, "TS 24.282 16.2.1.1 p4 8): MDEA 2 (emergency-alert-confirm-pending)");
    check(sent_info(mcx::fake_sip::last("MESSAGE")).request_uri == group,
          "TS 24.282 16.2.1.1 p3: the <uri-entry> of <GroupEmergencyAlert> first");
    harness::answer_last("MESSAGE", response(200));
    check(c->mdea_ == 3, "TS 24.282 16.2.1.1: MDEA 3 on the 2xx");
    c->mcdata_alert(false, "", "");
    check(c->mdea_ == 4, "TS 24.282 16.2.1.2 p4 7): no <originated-by>: MDEA 4 (cancel-pending)");
    harness::answer_last("MESSAGE", response(403));
    check(c->mdea_ == 3, "TS 24.282 16.2.1.2 p6 1): a 4xx without <alert-ind>: MDEA 3");
    // the receipts of the cancel (16.2.1.2 p5)
    Info receipt;
    receipt.alert_received = true;
    receipt.client_id = c->client_id();
    receipt.calling_group = group;
    c->mdea_ = 4;
    c->mcdata_emergency_ = true;
    receipt.alert = true;
    c->mcdata_alert_incoming(receipt, {});
    check(c->mdea_ == 3, "TS 24.282 16.2.1.2 p5 2) and 2)a): <alert-ind> true with MDEA 4: MDEA 3");
    check(c->mdea_ != 1 && c->mcdata_emergency_,
          "TS 24.282 16.2.1.2 p5 1): <alert-ind> not \"false\": not the actions of 1) (no MDEA 1, the emergency kept)");
    c->mdea_ = 4;
    receipt.alert = false;
    c->mcdata_alert_incoming(receipt, {});
    check(c->mdea_ == 1 && !c->mcdata_emergency_,
          "TS 24.282 16.2.1.2 p5 1): <alert-ind> \"false\" in the received MESSAGE: the actions of 1)");
    check(c->mdea_ == 1, "TS 24.282 16.2.1.2 p5 1)a): <alert-ind> false: MDEA 1");
    check(!c->mcdata_emergency_, "TS 24.282 16.2.1.2 p5 1)b): the MCData emergency state cleared");
  }
  // the cancel of the group's emergency without a communication (6.2.7.5), and its receipt
  {
    auto c = data_client();
    c->mdeg_ = 2;
    c->mdegc_ = 3;
    c->mdea_ = 3;
    std::istringstream words(group + " alert");
    c->mcdata_emergency_cancel_command(words);
    check(c->mdea_ == 4, "TS 24.282 6.2.7.5 p2 8): <alert-ind> in the MESSAGE: MDEA 4");
    const auto sent = sent_info(mcx::fake_sip::last("MESSAGE"));
    check(sent.emergency == false && sent.alert == false,
          "TS 24.282 16.2.1.2 p5 3): the request carries <emergency-ind> false (and <alert-ind> false)");
    Info receipt;
    receipt.emergency_received = true;
    receipt.client_id = c->client_id();
    receipt.emergency = false;
    receipt.alert = false;
    c->mcdata_emergency_cancel_received(receipt);
    check(c->mdeg_ == 1, "TS 24.282 6.2.7.5 p3 1)a): MDEG 1; TS 24.282 16.2.1.2 p5 3)b)");
    check(c->mdegc_ == 1, "TS 24.282 16.2.1.2 p5 3)a): MDEGC 1");
    check(c->mdea_ == 1, "TS 24.282 6.2.7.5 p3 3)a): <alert-ind> false with MDEA 4: MDEA 1");
    check(!c->mcdata_emergency_, "TS 24.282 6.2.7.5 p3 3)b): the MCData emergency state cleared");
    auto d = data_client();
    d->mdeg_ = 2;
    d->mdea_ = 3;
    std::istringstream again(group + " alert");
    d->mcdata_emergency_cancel_command(again);
    receipt.client_id = d->client_id();
    receipt.alert = true;
    d->mcdata_emergency_cancel_received(receipt);
    check(d->mdea_ == 3, "TS 24.282 6.2.7.5 p3 2): <alert-ind> true with MDEA 4: MDEA 3");
    auto e = data_client();
    e->mdeg_ = 2;
    e->mdea_ = 3;
    std::istringstream third(group + " alert");
    e->mcdata_emergency_cancel_command(third);
    Info body;
    body.alert = true;
    harness::answer_last("MESSAGE", response(403, body));
    check(e->mdea_ == 3, "TS 24.282 6.2.7.5 p4 1): <alert-ind> true in the 4xx: MDEA 3");
  }
  // another user's cancellation of this user's alert (16.2.1.3 2)b))
  {
    auto c = data_client();
    c->mdea_ = 3;
    c->mcdata_emergency_ = true;
    Info notice;
    notice.calling_group = group;
    notice.calling_user = bob;
    notice.alert = false;
    notice.originated_by = alice;
    c->mcdata_alert_incoming(notice, {});
    check(c->mdea_ == 1, "TS 24.282 16.2.1.3 p1 2)b): <originated-by> this user: MDEA 1");
  }
  // fault 11: without <uri-entry>, the group of the most recent communication or affiliation request
  {
    auto c = data_client();
    c->mcdata_alert_entry_info_ = "DedicatedGroup";
    c->mcdata_last_group_ = group2;
    try {
      c->mcdata_alert(true, "", "");
    } catch (const std::exception &) {}
    check(c->status_.value("mcdata_alert_not_allowed", Json::object()).value("group", "") == group2,
          "fault 11: TS 24.282 16.2.1.1 p3: the group of the most recent group communication, not the configured one");
    auto d = data_client();
    mcx::mcdata::Info info;
    d->service_adhoc_.clear();
    d->mcdata_affiliate(true); // the interest list: the configured group
    check(d->mcdata_last_group_ == group, "fault 11: TS 24.282 16.2.1.1 p3: the affiliation request's group recorded");
  }
  // TS 24.282 16.2.1.1 p3 (second sentence): no <uri-entry>, no communication or affiliation request since the
  // service was acquired: the user is told, no request (not the configured MCData group)
  {
    auto c = data_client();
    c->mcdata_alert_entry_info_ = "UseCurrentlySelectedGroup";
    c->mcdata_alert_entry_uri_.clear();
    c->mcdata_last_group_.clear();
    const auto before = mcx::fake_sip::count("MESSAGE");
    bool refused = false;
    try {
      c->mcdata_alert(true, "", "");
    } catch (const std::exception &) {
      refused = true;
    }
    check(refused && mcx::fake_sip::count("MESSAGE") == before && c->status_.value("mcdata_alert_no_group", false),
          "TS 24.282 16.2.1.1 p3#2: no MCData group determinable: the user told, the procedure ends (no MESSAGE)");
    check(c->mdea_ == 1 && !c->mcdata_emergency_, "TS 24.282 16.2.1.1 p3#2: the procedure ends: no MDEA 2, no emergency");
  }
  // TS 24.282 16.2.1.1 p3: an affiliation already in place at service acquisition (the first NOTIFY lists the
  // configured group, no PUBLISH needed): that group stands as the most recent affiliation request's
  {
    auto c = data_client();
    c->mcdata_last_group_.clear();
    c->mcdata_status_known_ = false;
    c->mcdata_desired_affiliation_ = true;
    c->mcdata_subscription_ = "affiliation-subscription";
    mcx::SipMessage notify;
    notify.method = "NOTIFY";
    notify.dialog_id = c->mcdata_subscription_;
    notify.headers = {{"Event", "presence"}, {"Subscription-State", "active"},
                      {"P-Asserted-Identity", "<" + c->mcdata_service() + ">"}};
    notify.content_type = "application/pidf+xml";
    notify.body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><presence xmlns=\"urn:ietf:params:xml:ns:pidf\" "
                  "xmlns:mcdataPI10=\"urn:3gpp:ns:mcdataPresInfo:1.0\" entity=\"" + alice + "\"><tuple id=\"" +
                  c->client_id() + "\"><status><mcdataPI10:affiliation group=\"" + group +
                  "\" status=\"affiliated\"/></status></tuple></presence>";
    check(c->mcdata_affiliation_notify(notify).status_code == 200 && c->mcdata_affiliated_,
          "the first NOTIFY lists the configured group as affiliated");
    check(c->mcdata_last_group_ == group,
          "TS 24.282 16.2.1.1 p3: the affiliation in place at service acquisition gives the group for an alert");
  }
  // fault 9: several outstanding alerts of this user, the cancel without a group is refused
  {
    auto c = data_client();
    c->mcdata_own_alerts_ = {group, group2};
    const auto before = mcx::fake_sip::count("MESSAGE");
    bool refused = false;
    try {
      c->mcdata_alert(false, "", "");
    } catch (const std::exception &) {
      refused = true;
    }
    check(refused && mcx::fake_sip::count("MESSAGE") == before && c->status_.contains("mcdata_alert_cancel_ambiguous"),
          "fault 9: TS 24.282 16.2.1.2 p3: more than one outstanding alert and no group named: indication, no request");
    c->mcdata_own_alerts_ = {group2};
    c->mdea_ = 3;
    c->mcdata_alert(false, "", "");
    check(sent_info(mcx::fake_sip::last("MESSAGE")).request_uri == group2,
          "fault 9: TS 24.282 16.2.1.2 p3: a single outstanding alert is the one cancelled");
    harness::answer_last("MESSAGE", response(200));
    check(c->mcdata_own_alerts_.empty(), "fault 9: the cancelled alert is no longer outstanding");
  }
}

//------------------------------------------------------------------------------
// The ad hoc group emergency alert (TS 24.282 clause 16.2A.1).
void test_adhoc_alert_states() {
  {
    auto c = data_client();
    std::istringstream on("on criteria=team-a help");
    c->mcdata_adhoc_alert_command(on);
    harness::answer_last("MESSAGE", response(200));
    check(c->mcdata_ah_mea_ == 3, "TS 24.282 16.2A.1.1 p5: AH-MEA 2 -> AH-MEA 3 on the 2xx");
    auto d = data_client();
    std::istringstream on2("on criteria=team-a");
    d->mcdata_adhoc_alert_command(on2);
    harness::answer_last("MESSAGE", response(403));
    check(d->mcdata_ah_mea_ == 1, "TS 24.282 16.2A.1.1 p6: AH-MEA 1 on the 4xx");
  }
  {
    auto c = data_client();
    c->mcdata_ah_mea_ = 3;
    c->mcdata_emergency_ = true;
    c->mcdata_adhoc_alert_ = {{"group", "sip:adhoc-1@mcx.test"}};
    std::istringstream off("off");
    c->mcdata_adhoc_alert_command(off);
    check(c->mcdata_ah_mea_ == 4, "TS 24.282 16.2A.1.2 p4 6): no <originated-by>: AH-MEA 4");
    Info receipt;
    receipt.client_id = c->client_id();
    receipt.adhoc_alert_received = true;
    receipt.adhoc_alert = false;
    c->mcdata_adhoc_alert_received(receipt);
    check(c->mcdata_ah_mea_ == 1, "TS 24.282 16.2A.1.2 p5 1)a): <adhoc-alert-ind> false: AH-MEA 1");
    check(!c->mcdata_emergency_, "TS 24.282 16.2A.1.2 p5 1)b): the MCData emergency state cleared");
    c->mcdata_ah_mea_ = 4;
    receipt.adhoc_alert = true;
    c->mcdata_adhoc_alert_received(receipt);
    check(c->mcdata_ah_mea_ == 3, "TS 24.282 16.2A.1.2 p5 2): <adhoc-alert-ind> true: AH-MEA 3");
  }
  {
    // TS 24.282 clause 16.2A.1.2 4)a), e): cancelling another user's alert names the ad hoc group its notification gave
    // (16.2A.1.3 1)a)), with <originated-by>; the user's own alert state is left alone (6) applies to its own only).
    auto c = data_client();
    Info alert;
    alert.adhoc_alert = true;
    alert.calling_user = "sip:bob.mcdata@mcx.test";
    alert.calling_group = "sip:adhoc-bob@mcx.test";
    c->mcdata_adhoc_alert_received(alert);
    std::istringstream off("off originated-by=sip:bob.mcdata@mcx.test");
    c->mcdata_adhoc_alert_command(off);
    const auto sent = sent_info(mcx::fake_sip::last("MESSAGE"));
    check(sent.request_uri == "sip:adhoc-bob@mcx.test", "TS 24.282 16.2A.1.2 4)a): the ad hoc group of B's alert");
    check(sent.originated_by == "sip:bob.mcdata@mcx.test", "TS 24.282 16.2A.1.2 4)e): <originated-by> B");
    check(sent.adhoc_alert == false, "TS 24.282 16.2A.1.2 4)b): <adhoc-alert-ind> false");
    check(c->mcdata_ah_mea_ == 1, "TS 24.282 16.2A.1.2 6): another user's alert: the own state stays AH-MEA 1");
  }
  for (int variant = 0; variant < 2; ++variant) {
    auto c = data_client();
    c->mcdata_ah_mea_ = 3;
    c->mcdata_adhoc_alert_ = {{"group", "sip:adhoc-1@mcx.test"}};
    std::istringstream off("off");
    c->mcdata_adhoc_alert_command(off);
    Info body;
    body.adhoc_alert = true;
    harness::answer_last("MESSAGE", variant == 0 ? response(403, body) : response(403));
    check(c->mcdata_ah_mea_ == 3, variant == 0
                                      ? "TS 24.282 16.2A.1.2 p6 1): <adhoc-alert-ind> true in the 4xx: AH-MEA 3"
                                      : "TS 24.282 16.2A.1.2 p6 2): no <adhoc-alert-ind> in the 4xx: AH-MEA 3");
  }
}

//------------------------------------------------------------------------------
// The conversation threads of received SDS and FD messages (TS 24.282 clauses 9.2.1.2, 10.2.1.2.2, 10.2.1.2.3; TS
// 24.582 clause 6.1.1.3.2) and the timers TDU1 (9.2.1.3) and TDU2 (10.2.1.2.3).
void test_threads_and_timers() {
  using mcx::mcdata::Uuid;
  const auto sds_parts = [](const mcx::mcdata::SdsSignalling &sds, const std::string &text) {
    const mcx::mcdata::DataPayload payload{{{mcx::mcdata::ContentType::Text, text}}};
    return std::pair{mcx::BodyPart{std::string(mcx::mcdata::payload_mime), mcx::mcdata::encode(payload)},
                     mcx::BodyPart{std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(sds)}};
  };
  auto c = data_client();
  Info info;
  info.request_type = "one-to-one-sds";
  info.calling_user = bob;
  mcx::mcdata::SdsSignalling first;
  first.date_time = static_cast<std::uint64_t>(std::time(nullptr));
  first.conversation = mcx::mcdata::random_uuid();
  first.message = mcx::mcdata::random_uuid();
  first.disposition = mcx::mcdata::DispositionRequest::DeliveryAndRead;
  auto [data1, sig1] = sds_parts(first, "one");
  c->mcdata_sds_received({data1, sig1}, data1, sig1, info);
  const auto id1 = mcx::mcdata::uuid_text(first.message);
  const auto t1 = entry(c->mcdata_received_, id1).value("thread", Json::object());
  check(
      t1.value("new_conversation", false) && t1.value("first", "") == id1,
      "TS 24.582 6.1.1.3.2 p1 3): a new Conversation ID instantiates a conversation, its first message the Message ID; "
      "TS 24.282 9.2.1.2 p2 3)");
  // TS 24.282 9.2.1.2 p2 3) (step 6 package N1): a second new Conversation ID is a conversation of its own, not the
  // thread of the first
  {
    auto other = first;
    other.conversation = mcx::mcdata::random_uuid();
    other.message = mcx::mcdata::random_uuid();
    other.disposition = mcx::mcdata::DispositionRequest::None;
    auto [data0, sig0] = sds_parts(other, "zero");
    c->mcdata_sds_received({data0, sig0}, data0, sig0, info);
    const auto other_id = mcx::mcdata::uuid_text(other.message);
    const auto t0 = entry(c->mcdata_received_, other_id).value("thread", Json::object());
    check(t0.value("new_conversation", false) && t0.value("first", "") == other_id,
          "TS 24.282 9.2.1.2 p2 3): another new Conversation ID: a new conversation, its Message ID the first message");
  }
  auto second = first;
  second.message = mcx::mcdata::random_uuid();
  second.disposition = mcx::mcdata::DispositionRequest::None;
  auto [data2, sig2] = sds_parts(second, "two");
  c->mcdata_sds_received({data2, sig2}, data2, sig2, info);
  const auto t2 = entry(c->mcdata_received_, mcx::mcdata::uuid_text(second.message)).value("thread", Json::object());
  check(!t2.value("new_conversation", true) && t2.value("first", "") == id1 && t2.at("in_reply_to").is_null(),
        "TS 24.282 9.2.1.2 p2 4)a): no InReplyTo: a new message in the existing thread; TS 24.582 6.1.1.3.2 p1 4)a)");
  auto third = first;
  third.message = mcx::mcdata::random_uuid();
  third.in_reply_to = first.message;
  third.disposition = mcx::mcdata::DispositionRequest::None;
  auto [data3, sig3] = sds_parts(third, "three");
  c->mcdata_sds_received({data3, sig3}, data3, sig3, info);
  const auto t3 = entry(c->mcdata_received_, mcx::mcdata::uuid_text(third.message)).value("thread", Json::object());
  check(
      t3.value("in_reply_to", "") == id1 && t3.value("in_reply_to_known", false),
      "TS 24.282 9.2.1.2 p2 4)b): InReplyTo associates the message with the one it names; TS 24.582 6.1.1.3.2 p1 4)b)");
  // TDU1 (delivery and read) started by the disposition request and stopped when the message is displayed
  check(c->mcdata_tdu1_.contains(id1), "TS 24.282 9.2.1.3: TDU1 runs for a delivery and read request");
  c->mcdata_display(id1);
  check(!c->mcdata_tdu1_.contains(id1), "TS 24.282 9.2.1.3 p2 1): TDU1 stopped once the message is read");

  // TS 24.282 clause 10.2.1.2.1 p1 2): an FD request whose signalling body is no FD SIGNALLING PAYLOAD is not taken
  {
    auto d = data_client();
    mcx::SipMessage message;
    message.method = "MESSAGE";
    message.headers = {{"P-Asserted-Identity", "<" + psi + ">"}, {"P-Asserted-Service", mcx::mcdata::fd_icsi}};
    Info fd_info;
    fd_info.request_type = "one-to-one-fd";
    fd_info.request_uri = alice;
    fd_info.calling_user = bob;
    auto [data, sig] = sds_parts(first, "not a file");
    message.parts = {{std::string(mcx::mcdata::info_mime), mcx::mcdata::info_xml(fd_info)}, sig, data};
    const auto answer = d->mcdata_incoming(message);
    check(answer.status_code >= 400 && d->mcdata_files_.empty(),
          "TS 24.282 10.2.1.2.1 p1 2): an SDS SIGNALLING PAYLOAD in an FD request: the FD procedures exited");
  }
  // FD: mandatory (10.2.1.2.2) and non-mandatory (10.2.1.2.3)
  for (const bool mandatory : {true, false}) {
    auto d = data_client();
    Info fd_info;
    fd_info.request_type = "one-to-one-fd";
    fd_info.calling_user = bob;
    mcx::mcdata::FdSignalling fd;
    fd.conversation = mcx::mcdata::random_uuid();
    fd.message = mcx::mcdata::random_uuid();
    fd.file_url = "https://content.mcx.test/f/1";
    fd.mandatory_download = mandatory;
    d->mcdata_file_incoming(fd_info, fd);
    auto fd2 = fd;
    fd2.message = mcx::mcdata::random_uuid();
    d->mcdata_file_incoming(fd_info, fd2);
    auto fd3 = fd;
    fd3.message = mcx::mcdata::random_uuid();
    fd3.in_reply_to = fd.message;
    d->mcdata_file_incoming(fd_info, fd3);
    const auto thread = [&](const Uuid &id) {
      return entry(d->mcdata_files_, mcx::mcdata::uuid_text(id)).value("thread", Json::object());
    };
    const auto first_id = mcx::mcdata::uuid_text(fd.message);
    check(thread(fd.message).value("new_conversation", false) && thread(fd.message).value("first", "") == first_id,
          mandatory ? "TS 24.282 10.2.1.2.2 p1 1): a new Conversation ID instantiates a conversation"
                    : "TS 24.282 10.2.1.2.3 p1 8)b): a new Conversation ID instantiates a conversation");
    check(!thread(fd2.message).value("new_conversation", true) && thread(fd2.message).value("first", "") == first_id,
          mandatory ? "TS 24.282 10.2.1.2.2 p1 2)a): no InReplyTo: a new message of the thread"
                    : "TS 24.282 10.2.1.2.3 p1 8)c)i): no InReplyTo: a new message of the thread");
    check(thread(fd3.message).value("in_reply_to", "") == first_id &&
              thread(fd3.message).value("in_reply_to_known", false),
          mandatory ? "TS 24.282 10.2.1.2.2 p1 2)b): InReplyTo associates the file with the message it names"
                    : "TS 24.282 10.2.1.2.3 p1 8)c)ii): InReplyTo associates the file with the message it names");
    if (!mandatory) {
      check(d->mcdata_tdu2_.contains(first_id), "TS 24.282 10.2.1.2.3 p1 3): TDU2 started for the non-mandatory FD");
      d->mcdata_file_decision(first_id, "reject");
      check(!d->mcdata_tdu2_.contains(first_id), "TS 24.282 10.2.1.2.3 p1 5): TDU2 stopped on the user's decision");
    }
  }
}

//------------------------------------------------------------------------------
// Regroups (TS 24.282 clauses 23.2.1.3, 23.2.1.4), ad hoc group determination (24.2.7.2), the remaining data of a
// release (13.2.6.2.2.2), the media plane file completion (TS 24.582 7.1.3.2), the location triggers (6.2.5.1).
void test_other_stored_data() {
  {
    auto c = data_client();
    mcx::Regroup user_regroup{"create", "sip:regroup-1@mcx.test", group, {}, {bob, carol}};
    mcx::Regroup group_regroup{"create", "sip:regroup-2@mcx.test", group, {group, group2}, {}};
    for (const auto &r : {user_regroup, group_regroup})
      c->mcdata_regroup_received(
          {{mcx::regroup_mime_of(mcx::mcdata_service), mcx::regroup_xml(r, mcx::mcdata_service)}});
    const auto &u = c->mcdata_regroups_.value("sip:regroup-1@mcx.test", Json::object());
    const auto &g = c->mcdata_regroups_.value("sip:regroup-2@mcx.test", Json::object());
    check(u.value("kind", "") == "user" && u.value("users", Json::array()).size() == 2,
          "TS 24.282 23.2.1.3 p1 3)b): <users-for-regroup> stored, a user regroup");
    check(g.value("kind", "") == "group" && g.value("groups", Json::array()).size() == 2,
          "TS 24.282 23.2.1.3 p1 3)c): <groups-for-regroup> stored, a group regroup");
    // step 6 package N1: the temporary group identity stored and associated with the group of the notification
    check(c->mcdata_regroups_.contains("sip:regroup-1@mcx.test") && u.value("preconfigured", "") == group &&
              c->mcdata_regroups_.contains("sip:regroup-2@mcx.test") && g.value("preconfigured", "") == group,
          "TS 24.282 23.2.1.3 p1 3)a): the <mcdata-regroup-uri> stored as the temporary group identity, associated "
          "with the group received");
    check(u.value("kind", "") == "user" && u.value("preconfigured", "") == group &&
              u.value("users", Json::array()) == Json::array({bob, carol}),
          "TS 24.282 23.2.1.3 3)+2a): with <users-for-regroup>: the temporary group identity with its group, a user "
          "regroup, the users of <users-for-regroup> its list");
    check(g.value("kind", "") == "group" && g.value("preconfigured", "") == group &&
              g.value("groups", Json::array()) == Json::array({group, group2}),
          "TS 24.282 23.2.1.3 3)+2b): with <groups-for-regroup>: the temporary group identity with its group, a "
          "group regroup, the groups of <groups-for-regroup> its list");
    c->mcdata_status();
    check(c->status_.value("mcdata_regroups", Json::object()).contains("sip:regroup-1@mcx.test") &&
              c->status_.value("mcdata_regroups", Json::object()).contains("sip:regroup-2@mcx.test"),
          "TS 24.282 23.2.1.3 p1 4): the client considers itself affiliated with the regroups (listed as its regroups)");
    mcx::Regroup removal{"remove", "sip:regroup-1@mcx.test", group, {}, {}};
    c->mcdata_regroup_received(
        {{mcx::regroup_mime_of(mcx::mcdata_service), mcx::regroup_xml(removal, mcx::mcdata_service)}});
    check(!c->mcdata_regroups_.contains("sip:regroup-1@mcx.test"),
          "TS 24.282 23.2.1.4 p1 3): the client considers itself de-affiliated from the removed regroup");
  }
  {
    auto c = data_client();
    std::istringstream words("criteria=team-a");
    c->mcdata_adhoc_determine_command(words);
    Info answer;
    answer.calling_group = "sip:adhoc-7@mcx.test";
    answer.participant_criteria = "team-a";
    harness::answer_last("MESSAGE", response(200, answer));
    check(c->mcdata_adhoc_determined_.value("group", "") == "sip:adhoc-7@mcx.test",
          "TS 24.282 24.2.7.2 p3 1)i): the ad hoc group identity of <mcdata-calling-group-id>");
    check(c->mcdata_adhoc_determined_.value("criteria", "") == "team-a",
          "TS 24.282 24.2.7.2 p3 1)iii): the criteria of <comn-participants-criteria>");
  }
  {
    auto c = data_client();
    mcx::SipMessage info;
    const mcx::mcdata::DataPayload payload{{{mcx::mcdata::ContentType::Text, "1234"}}};
    info.parts = {{std::string(mcx::mcdata::payload_mime), mcx::mcdata::encode(payload)}};
    c->mcdata_com_release_received(info);
    check(c->mcdata_release_.value("remaining", "") == "1234",
          "TS 24.282 13.2.6.2.2.2 p1 4)a)i): the Payload contents stored as the remaining data information");
    // step 6 package N1: the DATA PAYLOAD decoded (3)), each of its Payload IEs stored (4)a))
    auto d = data_client();
    const mcx::mcdata::DataPayload two{{{mcx::mcdata::ContentType::Text, "12 MB"}, {mcx::mcdata::ContentType::Text, " left"}}};
    mcx::SipMessage second;
    second.parts = {{std::string(mcx::mcdata::payload_mime), mcx::mcdata::encode(two)}};
    check(d->mcdata_com_release_received(second).status_code == 200 &&
              d->mcdata_release_.value("remaining", "") != mcx::mcdata::encode(two) &&
              d->mcdata_release_.value("remaining", "").find("12 MB") == 0,
          "TS 24.282 13.2.6.2.2.2 p1 3): the application/vnd.3gpp.mcdata-payload body decoded (the Payload contents, "
          "not the coded IEs)");
    check(d->mcdata_release_.value("remaining", "") == "12 MB left",
          "TS 24.282 13.2.6.2.2.2 p1 4)a): for each Payload IE (two here): its contents stored, in order");
  }
  // TS 24.282 16.2A.1.5 p1 1) (step 6 package N1): the participant criteria modification response stored, taken by
  // the client's MESSAGE entry for alerts (Client::mcdata_group_state_received)
  {
    auto c = data_client();
    c->mcdata_adhoc_alert_ = {{"group", "sip:adhoc-1@mcx.test"}, {"criteria", "team-a"}};
    Info answer;
    answer.response_type = "ad-hoc-emergency-alert-participant-criteria-modification";
    answer.calling_group = "sip:adhoc-2@mcx.test";
    answer.participant_criteria = "team-b";
    const auto r = c->mcdata_group_state_received({{std::string(mcx::mcdata::info_mime), mcx::mcdata::info_xml(answer)}});
    check(r && r->status_code == 200, "TS 24.282 16.2A.1.5 p1 3): the 200 (OK) to the response MESSAGE");
    check(c->mcdata_adhoc_alert_.value("group", "") == "sip:adhoc-2@mcx.test",
          "TS 24.282 16.2A.1.5 p1 1)a): the ad hoc group identity of <mcdata-calling-group-id> stored");
    check(c->mcdata_adhoc_alert_.value("criteria", "") == "team-b",
          "TS 24.282 16.2A.1.5 p1 1)b): the criteria of <comn-participants-criteria> stored (replacing the earlier "
          "ones)");
  }
  // TS 24.282 8.2.7 p4 (step 6 package N1): the per-group dynamic data of a NOTIFY of the subscription determined (the
  // client fault found here: the client counted the NOTIFYs and kept nothing of their content)
  {
    auto c = data_client();
    std::istringstream words(group);
    c->mcdata_gdd_command("mcdata-gdd-subscribe", words);
    const auto dialog = c->mcdata_gdd_dialogs_.count(group) ? c->mcdata_gdd_dialogs_.at(group) : std::string{};
    check(!dialog.empty(), "the subscription to the group dynamic data sent (TS 24.282 8.2.7 p1)");
    mcx::GroupDynamicDataDocument document;
    document.group = group;
    document.members = {{bob, {{"client-b1", ""}, {"client-b2", ""}}, {"sip:fa-driver@mcx.test"}},
                        {carol, {{"client-c1", ""}}, {}}};
    mcx::SipMessage notify;
    notify.method = "NOTIFY";
    notify.dialog_id = dialog;
    notify.headers = {{"Event", "presence"}, {"Subscription-State", "active"}};
    notify.parts = {{"application/pidf+xml", mcx::group_dynamic_data_xml(document, nullptr, mcx::Service::mcdata)}};
    check(c->mcdata_extra_notify(notify).status_code == 200, "the NOTIFY of the subscription answered 200 (OK)");
    const auto members = c->mcdata_gdd_.value(group, Json::object()).value("members", Json::array());
    check(members.size() == 2 && members[0].value("id", "") == bob &&
              members[0].value("clients", Json::array()) == Json::array({"client-b1", "client-b2"}) &&
              members[0].value("functional_aliases", Json::array()) == Json::array({"sip:fa-driver@mcx.test"}) &&
              members[1].value("id", "") == carol,
          "TS 24.282 8.2.7 p4: the per-group dynamic data of the group determined from the NOTIFY's application/pidf+xml "
          "body (its members, their clients and functional aliases, clause 8.4.1.2)");
    document.members = {{carol, {{"client-c1", ""}}, {}}};
    notify.parts = {{"application/pidf+xml", mcx::group_dynamic_data_xml(document, nullptr, mcx::Service::mcdata)}};
    c->mcdata_extra_notify(notify);
    check(c->mcdata_gdd_.value(group, Json::object()).value("members", Json::array()).size() == 1,
          "TS 24.282 8.2.7 p4: a later NOTIFY's dynamic data replace the earlier");
  }
  // TS 24.282 6.5.2.4.3 (step 6 package N1): an encrypted URI in an XML attribute of a received body, decrypted by the
  // client's receive path for protected XML (Client::mcdata_decrypt_xml, TS 24.282 clause 6.5.2.4) under its CSK
  {
    auto c = data_client();
    mcx::ServiceProtection protection;
    protection.integrity = false;
    c->service_protection_["mcdata"] = protection;
    mcx::keying::KeyMessage csk;
    csk.csb_id = 0x2a000002;
    for (unsigned index = 0; index < 16; ++index) csk.key[index] = std::uint8_t(index + 7);
    c->mcdata_csk_ = csk;
    c->mcdata_csk_accepted_ = true;
    mcx::xmlsec::Key key;
    key.xpk = csk.key;
    key.id = csk.csb_id;
    key.user = alice;
    const auto encrypted = mcx::xmlsec::encrypt_uri(group2, key);
    const auto pidf = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><presence xmlns=\"urn:ietf:params:xml:ns:pidf\" "
                      "xmlns:mcdataPI10=\"urn:3gpp:ns:mcdataPresInfo:1.0\" entity=\"" + alice +
                      "\"><tuple id=\"client-a\"><status><mcdataPI10:affiliation group=\"" + encrypted +
                      "\" status=\"affiliated\"/></status></tuple></presence>";
    const auto opened = c->mcdata_decrypt_xml({{"application/pidf+xml", pidf}});
    check(opened.size() == 1 && opened[0].body.find(encrypted) == std::string::npos &&
              opened[0].body.find("group=\"" + group2 + "\"") != std::string::npos,
          "TS 24.282 6.5.2.4.3 p1 2): the base64 string between \"sip:\" and the first \";\" decrypted (AES-128-GCM): the "
          "original URI replaces the encrypted one as the value of the XML attribute");
    // the ";iv=" value is the IV and the key-id the key: another IV, or a URI under another key, does not decrypt
    auto other_iv = encrypted;
    const auto iv_at = other_iv.find(";iv=") + 4;
    other_iv[iv_at] = other_iv[iv_at] == 'A' ? 'B' : 'A';
    mcx::xmlsec::Key other_key = key;
    other_key.id = 0x2a000003;
    const auto under_other = mcx::xmlsec::encrypt_uri(group2, other_key);
    const auto refused = [&](const std::string &uri) {
      auto body = pidf;
      body.replace(body.find(encrypted), encrypted.size(), uri);
      try {
        c->mcdata_decrypt_xml({{"application/pidf+xml", body}});
      } catch (const std::exception &) {
        return true;
      }
      return false;
    };
    check(refused(other_iv) && refused(under_other),
          "TS 24.282 6.5.2.4.3 p1 1): the IV taken from \";iv=\" and the key from the key-id (another IV, or another "
          "key-id, does not decrypt)");
  }
  {
    auto c = data_client();
    c->mcdata_media_offered_ = {{"message_id", mcx::mcdata::uuid_text(mcx::mcdata::random_uuid())},
                                {"name", "f.bin"},
                                {"bytes", 3},
                                {"from", bob},
                                {"group", ""},
                                {"completion_requested", true},
                                {"application_id", nullptr},
                                {"conversation_id", mcx::mcdata::uuid_text(mcx::mcdata::random_uuid())}};
    const auto before = mcx::fake_sip::count("MESSAGE");
    c->mcdata_media_file_received("abc");
    check(!c->mcdata_media_files_.empty() && c->mcdata_media_files_.back().value("state", "") == "received" &&
              mcx::fake_sip::count("MESSAGE") == before + 1,
          "TS 24.582 7.1.3.2 p1 2): the file complete, the signalling plane told (the FILE DOWNLOAD COMPLETED notice)");
  }
  {
    auto c = data_client();
    mcx::location::Configuration configuration;
    configuration.non_emergency = mcx::location::Requested{};
    configuration.non_emergency->coordinate = true;
    mcx::location::Trigger trigger;
    trigger.kind = mcx::location::Trigger::Kind::Signalling;
    trigger.id = "event-0";
    trigger.event = mcx::location::Event::InitialLogOn;
    configuration.triggers = {trigger};
    auto &reporter = c->mcdata_location_;
    reporter.position(mcx::location::Point::at(48.0, 2.0), 0);
    reporter.configure(configuration, 1000);
    reporter.signal(mcx::location::Event::InitialLogOn, 1500);
    const auto report = reporter.poll(10000);
    check(report && !report->triggers.empty(), "the MCData location report on its trigger (TS 24.282 6.2.5.1)");
    check(!reporter.poll(20000) && reporter.pending().empty(),
          "TS 24.282 6.2.5.1 p2 2)e): the triggers reset once the report is sent");
  }
  {
    // TS 24.282 6.2.5.1 p2 4): a report on a location information request: 4)b) its ReportID the RequestID, 4)c) its
    // <CurrentLocation> with at least a <CurrentCoordinate>, also when the configuration requests the serving cell only
    auto c = data_client();
    mcx::location::Configuration configuration;
    configuration.non_emergency = mcx::location::Requested{};
    configuration.non_emergency->serving_ecgi = true;
    auto &reporter = c->mcdata_location_;
    reporter.position(mcx::location::Point::at(48.0, 2.0), 0);
    reporter.configure(configuration, 1000);
    const auto report = c->mcdata_location_answer("req-1", 2000);
    check(report.id == "req-1", "TS 24.282 6.2.5.1 p2 4)b): the ReportID of the answer is the RequestID");
    check(report.location.coordinate.has_value(),
          "TS 24.282 6.2.5.1 p2 4)c): the answer to a request holds a <CurrentCoordinate>, not requested by the "
          "configuration");
    check(mcx::location::to_xml(report, mcx::location::Service::Mcdata).find("CurrentCoordinate") != std::string::npos,
          "TS 24.282 6.2.5.1 p2 4)c): <CurrentCoordinate> in the report's <CurrentLocation>");
  }
}

//------------------------------------------------------------------------------
// Faults 2-7, 12-16 of step 6 package 1.
//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.8.1.8: the authorisation of an emergency / imminent peril group request: the right and the
// <MCDataGroupInitiation> entry of <MCData-group-call> (1)a) "DedicatedGroup" naming the group, 1)b)
// "UseCurrentlySelectedGroup"); "in all other cases" unauthorised.
void test_group_priority_authorisation() {
  const auto authorised = [](Client &c, bool emergency, const std::string &target) {
    try {
      c.require_mcdata_group_priority(emergency, target);
      return true;
    } catch (const std::exception &) {
      return false;
    }
  };
  auto c = data_client();
  c->cfg_["mcptt"]["enforce_profile_ruleset"] = true;
  c->mcdata_profile_loaded_ = true;
  c->mcdata_profile_actions_ = {"allow-emergency-group-call", "allow-imminent-peril-call"};
  check(!authorised(*c, true, group) && !authorised(*c, false, group),
        "TS 24.282 6.2.8.1.8 p2, p4: the right without an <MCDataGroupInitiation> entry: unauthorised");
  c->mcdata_emergency_entry_info_ = "DedicatedGroup";
  c->mcdata_emergency_entry_uri_ = group;
  check(authorised(*c, true, group),
        "TS 24.282 6.2.8.1.8 p1 1), 1)a), 1)*1: \"DedicatedGroup\" naming the targeted group: authorised");
  check(!authorised(*c, true, "sip:other@x"),
        "TS 24.282 6.2.8.1.8 p2: \"DedicatedGroup\" naming another group: unauthorised");
  c->mcdata_imminent_entry_info_ = "UseCurrentlySelectedGroup";
  check(authorised(*c, false, "sip:other@x"),
        "TS 24.282 6.2.8.1.8 p3 1), 1)b), 1)*1: \"UseCurrentlySelectedGroup\": authorised");
  c->mcdata_profile_actions_.erase("allow-imminent-peril-call");
  check(!authorised(*c, false, group), "TS 24.282 6.2.8.1.8 p4: no <allow-imminent-peril-call>: unauthorised");
  c->cfg_["mcptt"]["enforce_profile_ruleset"] = false;
  check(authorised(*c, false, group), "the client set to leave the authorisation to the server: no local check");
}

//------------------------------------------------------------------------------
// The emergency alert of a one-to-one communication: TS 24.282 6.2.8.3.2 3), 4) with its authorisation (6.2.8.3.1.3),
// 6.2.8.3.4 3), 6.2.8.3.5 3), the user's own cancel (6.2.8.3.6, 6.2.8.4.3 (2xx) 4)) and the third-party cancel
// (6.2.8.3.8 3)).
void test_private_alert() {
  const auto enforcing = [](Client &c, bool cancel_right) {
    c.cfg_["mcptt"]["enforce_profile_ruleset"] = true;
    c.mcdata_profile_loaded_ = true;
    c.mcdata_profile_actions_ = {"allow-emergency-private-call", "allow-cancel-private-emergency-call",
                                 "allow-activate-emergency-alert"};
    if (cancel_right) c.mcdata_profile_actions_.insert("allow-cancel-emergency-alert");
    c.mcdata_private_alert_entry_info_ = "LocallyDetermined";
  };
  {
    auto c = data_client();
    enforcing(*c, true);
    Info info;
    c->mcdata_session_priority_state(info, bob, false, true, false, true);
    check(info.alert == true && c->mdpea_ == 2,
          "TS 24.282 6.2.8.3.2 p2 3)a), 6.2.8.3.1.3 p1 1), 2)b): an authorised alert: <alert-ind> true, MDPEA 2");
    c->mdepc_ = 2;
    c->mcdata_priority_response(response(200));
    check(c->mdpea_ == 3, "TS 24.282 6.2.8.3.4 p2 3): the 2xx without warning 149: MDPEA 3");
    auto d = data_client();
    enforcing(*d, true);
    Info refused;
    d->mcdata_session_priority_state(refused, bob, false, true, false, true);
    d->mcdata_priority_response(response(403));
    check(d->mdpea_ == 1, "TS 24.282 6.2.8.3.5 p1 3): the 4xx to a request with <alert-ind> true: MDPEA 1");
    auto e = data_client();
    enforcing(*e, true);
    e->mcdata_private_alert_entry_info_ = "UsePreConfigured";
    e->mcdata_private_alert_entry_uri_ = "sip:other@x";
    Info unauthorised;
    e->mcdata_session_priority_state(unauthorised, bob, false, true, false, true);
    check(!unauthorised.alert && e->mdpea_ == 1,
          "TS 24.282 6.2.8.3.1.3 p1 (all other cases): \"UsePreConfigured\" naming another user: no <alert-ind>");
    Info plain;
    auto f = data_client();
    f->mcdata_session_priority_state(plain, bob, false, true, false, false);
    check(plain.alert == false, "TS 24.282 6.2.8.3.2 p2 4): no alert requested: <alert-ind> false");
  }
  // the upgrade (6.2.8.4.4 p2 2) -> 6.2.8.3.2 3)) with an authorised alert, and its 2xx (6.2.8.3.4 3))
  {
    auto c = data_client();
    enforcing(*c, true);
    open_session(*c, "");
    c->mcdata_session_priority(true, true, true);
    const auto sent = sent_info(mcx::fake_sip::last("re-INVITE"));
    check(sent.emergency == true && sent.alert == true && c->mdpea_ == 2,
          "TS 24.282 6.2.8.4.4 p2 2) -> 6.2.8.3.2 3)a): the upgrade with an authorised alert: <alert-ind> true, MDPEA 2");
    harness::answer_last("re-INVITE", response(200));
    check(c->mdpea_ == 3, "TS 24.282 6.2.8.4.4 p3 -> 6.2.8.3.4 3): MDPEA 3 on the 2xx");
  }
  // the user's own cancel (6.2.8.3.6)
  for (const int variant : {0, 1, 2, 3}) {
    auto c = data_client();
    enforcing(*c, variant != 3);
    open_session(*c, "");
    c->mcdata_session_emergency_ = c->mcdata_emergency_ = true;
    c->mdepc_ = 3;
    c->mdepp_ = 2;
    c->mdpea_ = variant == 0 ? 1 : 3;
    c->mcdata_session_priority(true, false, variant >= 2);
    const auto sent = sent_info(mcx::fake_sip::last("re-INVITE"));
    if (variant == 0) {
      check(sent.emergency == false && !sent.alert && !c->mcdata_emergency_ && c->mdepp_ == 3,
            "TS 24.282 6.2.8.3.6 p3 1)-3) (MDPEA 1): <emergency-ind> false, the emergency state cleared, MDEPP 3");
    } else if (variant == 1) {
      harness::answer_last("re-INVITE", response(200));
      check(sent.emergency == false && !sent.alert && c->mcdata_emergency_ && c->mdpea_ == 3,
            "TS 24.282 6.2.8.3.6 p4 1), 2): the communication only: <emergency-ind> false, the emergency state kept");
    } else if (variant == 2) {
      check(sent.emergency == false && sent.alert == false && c->mdpea_ == 4 && sent.originated_by.empty() &&
                !c->mcdata_emergency_,
            "TS 24.282 6.2.8.3.6 p5 1), 2)a), 2)b), 5): the alert too: <alert-ind> false, MDPEA 4, the emergency state "
            "cleared");
      check(c->mdepp_ == 3, "TS 24.282 6.2.8.3.6 p5 4): MDEPP 3 (cancel-pending) on the cancel of the alert too");
      harness::answer_last("re-INVITE", response(200));
      check(c->mdpea_ == 1, "TS 24.282 6.2.8.4.3 p4 4): MDPEA 4, no <originated-by>, no warning 149: MDPEA 1");
    } else {
      check(sent.emergency == false && !sent.alert && c->mdpea_ == 3 &&
                c->status_.contains("mcdata_alert_cancel_not_allowed"),
            "TS 24.282 6.2.8.3.6 p5 3), 6.2.8.3.1.3 p3#2 (all other cases): the alert cancel not authorised: no "
            "<alert-ind>, the user told");
    }
  }
  // the peer's cancel naming this user's alert (6.2.8.4.2 p2 2)a)iii)B)): MDPEA 1
  {
    auto c = data_client();
    open_session(*c, "");
    c->mcdata_session_emergency_ = true;
    c->mdepc_ = 3;
    c->mdpea_ = 3;
    Info down;
    down.calling_user = bob;
    down.emergency = false;
    down.alert = false;
    down.originated_by = c->mcdata_user();
    c->mcdata_media_reinvite(down);
    check(c->mdpea_ == 1, "TS 24.282 6.2.8.4.2 p2 2)a)iii)B): <originated-by> the receiving user: MDPEA 1");
  }
  // the third-party cancel (6.2.8.3.8): the alert only when its cancellation is authorised
  for (const bool right : {true, false}) {
    auto c = data_client();
    enforcing(*c, right);
    open_session(*c, "");
    c->mcdata_session_emergency_ = true;
    c->mdepc_ = 1;
    c->mdepp_ = 2;
    c->mcdata_private_alert_originator_ = bob;
    c->mcdata_session_priority(true, false, true);
    const auto sent = sent_info(mcx::fake_sip::last("re-INVITE"));
    if (right)
      check(sent.emergency == false && sent.alert == false && sent.originated_by == bob,
            "TS 24.282 6.2.8.3.8 p3 1), 3)a), 3)b), 6.2.8.3.1.3 p3: authorised: <alert-ind> false, <originated-by>");
    else
      check(sent.emergency == false && !sent.alert && sent.originated_by.empty(),
            "TS 24.282 6.2.8.3.8 p3 1), 3) (6.2.8.3.1.3 p3 all other cases): the re-INVITE without the alert's "
            "cancellation");
  }
}

//------------------------------------------------------------------------------
// TS 24.282 step 6 package N6: the MCData private emergency alert state MDPEA (annex G.4.12) beyond the request and the
// user's cancel (test_private_alert): the release while requested (6.2.8.1.18), the SIP INFO of a priority one-to-one
// communication (6.2.8.3.7, with the package name of SPEC_DEFECTS_24282 D-137), the 4xx to the cancel re-INVITE
// (6.2.8.4.3), the re-INVITE "establish-success", the refusal and the failure of an emergency one-to-one REFER within
// the pre-established session (9.2.5.2.1.1); and the group cancel of the communication only (6.2.8.1.3 p4).
void test_private_alert_states() {
  // the release of an emergency one-to-one communication being established, its alert awaiting confirmation
  {
    auto c = data_client();
    c->mdepc_ = 2;
    c->mdepp_ = 3;
    c->mdpea_ = 2;
    c->mcdata_priority_released();
    check(c->mdpea_ == 1, "TS 24.282 6.2.8.1.18 p2 1)c): MDEPC 2 released, MDPEA 2 -> MDPEA 1: no-alert");
    auto d = data_client();
    d->mdepc_ = 3;
    d->mdpea_ = 3;
    d->mcdata_priority_released();
    check(d->mdpea_ == 3, "TS 24.282 6.2.8.1.18 p2 1): a granted communication (MDEPC 3): the alert state stays");
  }
  // the SIP INFO in the dialog of a priority one-to-one communication
  for (const auto &[before, alert, after, what] :
       {std::tuple{2, false, 1, "TS 24.282 6.2.8.3.7 p3 1)a): MDPEA 2, <alert-ind> false: MDPEA 1"},
        std::tuple{2, true, 3, "TS 24.282 6.2.8.3.7 p3 1)b): MDPEA 2, <alert-ind> true: MDPEA 3"},
        std::tuple{4, true, 3, "TS 24.282 6.2.8.3.7 p3 2)a): MDPEA 4, <alert-ind> true: MDPEA 3"},
        std::tuple{4, false, 1, "TS 24.282 6.2.8.3.7 p3 2)b): MDPEA 4, <alert-ind> false: MDPEA 1"}}) {
    for (const char *package : {"g.3gpp.mcdatainfo", "g.3gpp.mcdata-info"}) {
      auto c = data_client();
      open_session(*c, "");
      c->mdepc_ = 3;
      c->mdpea_ = before;
      Info info;
      info.alert = alert;
      info.emergency = true;
      mcx::SipMessage m;
      m.method = "INFO";
      m.dialog_id = "dialog-1";
      m.from_uri = psi;
      m.headers = {{"P-Asserted-Identity", "<" + psi + ">"}, {"Info-Package", package}};
      m.parts = {{std::string(mcx::mcdata::info_mime), mcx::mcdata::info_xml(info)}};
      const auto answer = c->incoming_clear_info(m);
      check(answer.status_code == 200 && c->mdpea_ == after,
            (std::string(what) + " (Info-Package " + package + ")").c_str());
    }
  }
  // the 4xx to the cancel re-INVITE: <alert-ind> true in its MCData-Info, no <originated-by> sent: MDPEA 3
  {
    auto c = data_client();
    open_session(*c, "");
    c->mcdata_session_emergency_ = c->mcdata_emergency_ = true;
    c->mdepc_ = 3;
    c->mdepp_ = 2;
    c->mdpea_ = 3;
    c->mcdata_session_priority(true, false, true);
    check(c->mdpea_ == 4, "TS 24.282 6.2.8.3.6 p5 2)b): MDPEA 4 (cancel-pending)");
    Info body;
    body.alert = true;
    harness::answer_last("re-INVITE", response(403, body));
    check(c->mdpea_ == 3,
          "TS 24.282 6.2.8.4.3 p5 2): <alert-ind> true in the 4xx and no <originated-by> sent: MDPEA 3");
  }
  // the emergency one-to-one REFER with an alert within the pre-established session
  for (const auto &[alert, after, what] :
       {std::tuple{std::optional<bool>{}, 3, "TS 24.282 9.2.5.2.1.1 p8 3)a)iii)A): no <alert-ind>: MDPEA 3"},
        std::tuple{std::optional<bool>{true}, 3, "TS 24.282 9.2.5.2.1.1 p8 3)a)iii)A): <alert-ind> true: MDPEA 3"},
        std::tuple{std::optional<bool>{false}, 1, "TS 24.282 9.2.5.2.1.1 p8 3)a)iii)B): <alert-ind> false: MDPEA 1"}}) {
    auto c = pre_client();
    c->mcdata_pre_->communication = "requested";
    c->mcdata_pre_->priority = "emergency";
    c->mcdata_pre_->priority_group = false;
    c->mdepc_ = 2;
    c->mdepp_ = 3;
    c->mdpea_ = 2;
    Info info;
    info.emergency = true;
    info.alert = alert;
    c->mcdata_pre_reinvite(pre_reinvite("establish-success", info));
    check(c->mdepc_ == 3 && c->mdpea_ == after, what);
  }
  {
    auto c = pre_client();
    c->mcdata_pre_->priority = "emergency";
    c->mcdata_pre_->priority_group = false;
    c->mdepc_ = 2;
    c->mdepp_ = 3;
    c->mdpea_ = 2;
    c->mcdata_pre_priority_refused(response(403));
    check(c->mdepc_ == 1 && c->mdpea_ == 1,
          "TS 24.282 9.2.5.2.1.1 (4xx) -> 6.2.8.3.5 p1 3): the REFER with an alert refused: MDPEA 1");
    auto d = pre_client();
    d->mcdata_pre_->before = Client::McdataPreSession::States{1, 1, 1, 1, 1, 1, 1, false, "", 1};
    d->mdepc_ = 2;
    d->mdpea_ = 2;
    d->mcdata_pre_restore_states();
    check(d->mdepc_ == 1 && d->mdpea_ == 1,
          "TS 24.282 9.2.5.2.1.1 p8 2)i): establish-fail: the state variables restored, MDPEA included");
  }
  // the group cancel of the communication only, the user's own alert outstanding (MDEA 3)
  {
    auto c = data_client();
    open_session(*c, group);
    set_states(*c, 2, 3, 3, 1, 1);
    c->mcdata_emergency_ = true;
    c->mcdata_session_priority(true, false, false);
    const auto info = sent_info(mcx::fake_sip::last("re-INVITE"));
    check(info.emergency == false && !info.alert,
          "TS 24.282 6.2.8.1.3 p4 1): <emergency-ind> false and no <alert-ind> false (the alert stays, NOTE 3)");
    check(c->mdeg_ == 3 && c->mdea_ == 3 && c->mcdata_emergency_,
          "TS 24.282 6.2.8.1.3 p4 2): MDEG 3 (cancel-pending); the alert and the MCData emergency state stay");
  }
}

void test_faults() {
  // fault 2: the FD NETWORK NOTIFICATION's Application ID and Extended application ID (TS 24.282 12.4.4 6), 7))
  {
    auto c = data_client();
    mcx::mcdata::FdNetworkNotification notice;
    notice.message = mcx::mcdata::random_uuid();
    notice.application_id = 7;
    Info info;
    c->mcdata_fd_unavailable_received({std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(notice)}, info);
    notice.application_id.reset();
    notice.extended_application_id =
        mcx::mcdata::extended_application_id(mcx::mcdata::ExtendedApplicationType::Uri, "urn:app:x");
    c->mcdata_fd_unavailable_received({std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(notice)}, info);
    const auto &list = c->mcdata_file_notifications_;
    check(list.size() >= 2 && list[list.size() - 2].value("delivered_to", "") == "application" &&
              list[list.size() - 2].value("application_id", 0) == 7,
          "fault 2: TS 24.282 12.4.4 6): the notification with an Application ID goes to that application");
    check(!list.empty() && list.back().value("extended_application_id", "") == "urn:app:x" &&
              list.back().value("delivered_to", "") == "application",
          "fault 2: TS 24.282 12.4.4 7): the notification with an Extended application ID goes to that application");
  }
  // fault 3: an incoming FD with an Extended application ID no application of this client knows is discarded
  {
    auto c = data_client([](Json &cfg) { cfg["mcdata"]["extended_applications"] = {"urn:app:known"}; });
    Info info;
    info.calling_user = bob;
    mcx::mcdata::FdSignalling fd;
    fd.conversation = mcx::mcdata::random_uuid();
    fd.message = mcx::mcdata::random_uuid();
    fd.file_url = "https://content.mcx.test/f/2";
    fd.extended_application_id =
        mcx::mcdata::extended_application_id(mcx::mcdata::ExtendedApplicationType::Uri, "urn:app:unknown");
    const auto discarded = c->mcdata_discarded_;
    c->mcdata_file_incoming(info, fd);
    check(c->mcdata_discarded_ == discarded + 1 && !c->mcdata_files_.contains(mcx::mcdata::uuid_text(fd.message)),
          "fault 3: TS 24.282 10.2.1.2.3 2A)b): an unknown Extended application ID: the FD discarded");
    fd.message = mcx::mcdata::random_uuid();
    fd.mandatory_download = true;
    fd.extended_application_id =
        mcx::mcdata::extended_application_id(mcx::mcdata::ExtendedApplicationType::Uri, "urn:app:known");
    c->mcdata_file_incoming(info, fd);
    check(entry(c->mcdata_files_, mcx::mcdata::uuid_text(fd.message)).value("delivered_to", "") == "application",
          "fault 3: TS 24.282 10.2.1.2.2 6)b): a known Extended application ID: the FD for that application");
  }
  // fault 4: an MSRP 4xx to the client's SEND is no delivery: the session ended with a BYE 480 "transmission failed"
  {
    auto c = data_client();
    open_session(*c, "");
    c->mcdata_media_refused_ = Client::McdataMsrpRefusal{413, "Too Large", true};
    c->mcdata_media_tick();
    drain(*c);
    const auto *bye = mcx::fake_sip::last("BYE");
    check(bye && header_of(bye, "Reason").find("cause=480") != std::string::npos &&
              header_of(bye, "Reason").find("transmission failed") != std::string::npos,
          "fault 4: TS 24.282 9.2.4.2.3 p9 1)a)-c): an MSRP 4xx: BYE with Reason SIP;cause=480;text=\"transmission "
          "failed\"");
    check(c->mcdata_media_send_failures_.size() == 1 && !c->mcdata_media_,
          "fault 4: the failure recorded, not taken as delivery, and the session released");
  }
  // fault 5: an SDS longer than <max-payload-size-sds-cplane-bytes> goes over the media plane, sds-reply too
  {
    auto c = data_client();
    c->mcdata_tx_limits_.max_payload_size_sds_cplane = 8;
    Client::SdsRequest request;
    request.type = "one-to-one-sds";
    request.target = bob;
    request.text = "a text longer than eight bytes";
    request.in_reply_to = mcx::mcdata::random_uuid();
    c->mcdata_send_sds_on_plane(request);
    check(mcx::fake_sip::count("INVITE") == 1 && mcx::fake_sip::count("MESSAGE") == 0,
          "fault 5: TS 24.282 9.2.1.1 p2 2)b): above <max-payload-size-sds-cplane-bytes> the SDS goes over the media "
          "plane");
    check(c->mcdata_media_result_.value("in_reply_to", "") == mcx::mcdata::uuid_text(*request.in_reply_to),
          "fault 5: TS 24.282 6.2.2.1 p2 5): the media plane SDS keeps its InReplyTo");
    auto d = data_client();
    d->mcdata_tx_limits_.max_payload_size_sds_cplane = 64;
    request.text = "short";
    d->mcdata_send_sds_on_plane(request);
    check(mcx::fake_sip::count("MESSAGE") == 1 && mcx::fake_sip::count("INVITE") == 0,
          "fault 5: TS 24.282 9.2.1.1 p2 2)a): within the limit the SDS goes over the signalling plane");
  }
  // fault 7: the BYE of an IP connectivity session whose media could not be set up carries the Reason (20.2.1 p6)
  {
    auto c = data_client();
    c->ipcon_dialog_ = "ipcon-1";
    c->ipcon_close({{"Reason", "FAILURE_CAUSE;cause=1;text=\"Media bearer or QoS lost\""}});
    drain(*c);
    check(header_of(mcx::fake_sip::last("BYE"), "Reason") == "FAILURE_CAUSE;cause=1;text=\"Media bearer or QoS lost\"",
          "fault 7: TS 24.282 20.2.1 p6 1)a)-c): the BYE carries Reason FAILURE_CAUSE cause 1 \"Media bearer or QoS "
          "lost\"");
  }
  // fault 12: the ad hoc group session needs <allow-adhoc-group-data-comn-support> "true"
  {
    auto c = data_client();
    bool refused = false;
    try {
      c->mcdata_open_session("adhoc=" + bob + "," + carol, false, "normal", false);
    } catch (const std::exception &) {
      refused = true;
    }
    check(refused && mcx::fake_sip::count("INVITE") == 0 && c->status_.value("mcdata_adhoc_not_allowed", false),
          "fault 12: TS 24.282 24.2.2.1.1 p1 1), 2): without the service configuration's support: told, no INVITE");
    auto d = data_client();
    d->service_adhoc_["mcdata"] = mcx::parse_service_adhoc(
        "<?xml version=\"1.0\"?><service-configuration-info xmlns=\"urn:3gpp:ns:mcdataServiceConfig:1.0\">"
        "<service-configuration-params><on-network><anyExt><adhoc-group-data-comn>"
        "<allow-adhoc-group-data-comn-support>true</allow-adhoc-group-data-comn-support>"
        "<max-no-participants>8</max-no-participants></adhoc-group-data-comn></anyExt></on-network>"
        "</service-configuration-params></service-configuration-info>");
    check(d->service_adhoc_["mcdata"].supported, "fault 12: TS 24.484 10.4.2.1: <adhoc-group-data-comn> read");
    d->mcdata_open_session("adhoc=" + bob + "," + carol, false, "normal", false);
    check(mcx::fake_sip::count("INVITE") == 1, "fault 12: TS 24.282 24.2.2.1.1: with the support: the INVITE");
    // fault 13: the rejoin names the ad hoc group, not the text "adhoc=..." (24.2.5.1.1, 24.2.2.1.1 5)e)ii))
    d->mcdata_media_close();
    drain(*d);
    d->mcdata_adhoc_last_ = {{"uri", "sip:session-9@mcdata.mcx.test"},
                             {"target", "adhoc=" + bob + "," + carol},
                             {"group", "sip:adhoc-9@mcx.test"}};
    d->mcdata_adhoc_rejoin();
    const auto *rejoin = mcx::fake_sip::last("INVITE");
    const auto info = sent_info(rejoin);
    check(rejoin && rejoin->target == "sip:session-9@mcdata.mcx.test",
          "fault 13: TS 24.282 24.2.5.1.1 p2: the Request-URI the MCData session identity");
    check(info.request_type == "adhoc-group-sds-session" && info.request_uri == "sip:adhoc-9@mcx.test" &&
              info.request_uri.find("adhoc=") == std::string::npos,
          "fault 13: TS 24.282 24.2.2.1.1 p2 5)e)ii): <mcdata-request-uri> the ad hoc group identity");
  }
  // fault 14: the service configuration's <default-file-availability> and the file's modification date
  {
    const auto limits = mcx::parse_mcdata_tx_limits(
        "<?xml version=\"1.0\"?><service-configuration-info xmlns=\"urn:3gpp:ns:mcdataServiceConfig:1.0\">"
        "<service-configuration-params><on-network><file-availability><default-file-availability>120"
        "</default-file-availability><max-file-availability>600</max-file-availability></file-availability>"
        "</on-network></service-configuration-params></service-configuration-info>");
    check(limits.default_file_availability == 120u && limits.max_file_availability == 600u,
          "fault 14: TS 24.484 10.4.2.1: <file-availability> read for the Metadata file-availability");
    const auto path = std::filesystem::temp_directory_path() / ("mcx-mtime-" + std::to_string(getpid()));
    std::ofstream(path) << "x";
    const auto mtime = Client::mcdata_file_mtime(path.string());
    std::filesystem::remove(path);
    const auto now = static_cast<std::uint64_t>(std::time(nullptr));
    check(mtime + 60 > now && mtime <= now + 60,
          "fault 14: TS 24.282 15.2.17: the file-date (modification) of the file, seconds since 1970");
    const auto metadata = mcx::mcdata::file_metadata("f", 1, "", "f", now + 120, {}, mtime);
    check(metadata.find("file-selector:") == 0 && metadata.find("\r\nfile-date:modification:\"") != std::string::npos &&
              metadata.find("\r\nfile-availability:") != std::string::npos &&
              metadata.find("\r\nfile-description:f") != std::string::npos,
          "fault 14: TS 24.282 15.2.17: file-selector, file-date, file-availability and file-description");
  }
  // fault 15: the <MCDataContentServerURI> of the MCData user profile
  {
    const auto profile = mcx::parse_mcdata_profile(
        "<?xml version=\"1.0\"?><mcdata-user-profile xmlns=\"urn:3gpp:ns:mcdata:user-profile:1.0\" "
        "XUI-URI=\"sip:alice.mcdata@mcx.test\" user-profile-index=\"0\"><Common index=\"0\"><MCDataUserID>"
        "<uri-entry>sip:alice.mcdata@mcx.test</uri-entry></MCDataUserID></Common><OnNetwork index=\"0\"><anyExt>"
        "<MCDataContentServerURI>https://msf.mcx.test:8443</MCDataContentServerURI></anyExt></OnNetwork>"
        "</mcdata-user-profile>");
    check(profile.content_server_uri == "https://msf.mcx.test:8443",
          "fault 15: TS 24.484 10.3.2.1: <MCDataContentServerURI> read from the MCData user profile");
    auto c = data_client([](Json &cfg) { cfg["endpoints"]["content"] = "https://configured.mcx.test"; });
    c->mcdata_profile_content_server_ = profile.content_server_uri;
    check(c->mcdata_content_server() == "https://msf.mcx.test:8443",
          "fault 15: TS 24.282 10.2.2.1 p2: the media storage function of the user profile's <MCDataContentServerURI>");
  }
  // fault 16 (test bench aid): the PCK key log line, in the media key log format the suite reads
  {
    const auto path = std::filesystem::temp_directory_path() / ("mcx-pck-" + std::to_string(getpid()) + ".txt");
    std::filesystem::remove(path);
    setenv("MCX_PCK_KEYLOGFILE", path.c_str(), 1);
    mcx::keying::KeyMessage key;
    key.csb_id = 0x10000001;
    key.key.fill(0x22);
    key.random.assign(16, 0x33);
    mcx::keylog_pck(key, alice);
    unsetenv("MCX_PCK_KEYLOGFILE");
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    std::filesystem::remove(path);
    check(line == "PCK " + alice + " 268435457 " + std::string(32, '2') + " " + std::string(32, '3'),
          "fault 16: the PCK logged as \"PCK <MCData ID> <PCK-ID> <hex PCK> <hex RAND>\"");
  }
}

} // namespace

//------------------------------------------------------------------------------
// TS 24.282 clause 22.2.1.3 p6 (step 6 package N5a): on a NOTIFY of the subscription to the user's functional alias
// status, the client determines the status of the user for each functional alias in the PIDF body and gives it to the
// user (the status field mcdata_functional_alias_statuses and the event).
void test_alias_statuses() {
  using harness::check;
  auto c = data_client();
  c->mcdata_alias_dialog_ = "alias-subscription";
  mcx::FunctionalAliasStatus status;
  status.entity = alice;
  status.tuple_id = "fa-status";
  status.mcdata = true;
  status.entries = {{"sip:front-desk.fa@mcx.test", alice, "take-over-possible", ""},
                    {"sip:incident-commander.fa@mcx.test", alice, "activated", ""},
                    {"sip:patrol.fa@mcx.test", alice, "deactivating", ""}};
  mcx::SipMessage notify;
  notify.method = "NOTIFY";
  notify.dialog_id = c->mcdata_alias_dialog_;
  notify.headers = {{"Event", "presence"}, {"Subscription-State", "active"},
                    {"P-Asserted-Identity", "<" + c->mcdata_service() + ">"}};
  notify.content_type = "application/pidf+xml";
  notify.body = mcx::functional_alias_status_xml(status);
  check(c->mcdata_alias_notify(notify).status_code == 200, "the functional alias status NOTIFY answered 200 (OK)");
  const std::map<std::string, std::string> want{{"sip:front-desk.fa@mcx.test", "take-over-possible"},
                                                {"sip:incident-commander.fa@mcx.test", "activated"},
                                                {"sip:patrol.fa@mcx.test", "deactivating"}};
  check(c->mcdata_alias_statuses_ == want,
        "TS 24.282 22.2.1.3 p6: the status of the MCData user determined for each functional alias in the NOTIFY");
  c->mcdata_status();
  check(c->status_.value("mcdata_functional_alias_statuses", Json::object()) == Json(want),
        "TS 24.282 22.2.1.3 p6: the statuses given to the user (status field)");
  status.entries = {{"sip:incident-commander.fa@mcx.test", alice, "activated", ""}};
  notify.body = mcx::functional_alias_status_xml(status);
  c->mcdata_alias_notify(notify);
  check(c->mcdata_alias_statuses_ ==
            std::map<std::string, std::string>{{"sip:incident-commander.fa@mcx.test", "activated"}},
        "TS 24.282 22.2.1.3 p6: a later NOTIFY's statuses replace the earlier");
}

//------------------------------------------------------------------------------
// TS 24.282 clause 22.2.1.2 p3 (step 6 package N5a, fault seen in suite D.8.2): an alias activated on a location trigger
// keeps its manual deactivation lock across a NOTIFY sent before the activation took effect.
void test_location_alias_lock() {
  using harness::check;
  const std::string fa = "sip:front-desk.fa@mcx.test";
  auto c = data_client();
  c->mcdata_alias_dialog_ = "alias-subscription";
  c->mcdata_alias_locks_ = {fa};
  c->mcdata_aliases_by_location_ = {fa};
  c->mcdata_aliases_wanted_ = {fa};
  c->mcdata_alias_publish_open_ = "publish-1";
  mcx::FunctionalAliasStatus status;
  status.entity = alice;
  status.tuple_id = "fa-status";
  status.mcdata = true;
  mcx::SipMessage notify;
  notify.method = "NOTIFY";
  notify.dialog_id = c->mcdata_alias_dialog_;
  notify.headers = {{"Event", "presence"}, {"Subscription-State", "active"},
                    {"P-Asserted-Identity", "<" + c->mcdata_service() + ">"}};
  notify.content_type = "application/pidf+xml";
  notify.body = mcx::functional_alias_status_xml(status);
  c->mcdata_alias_notify(notify);
  check(c->mcdata_aliases_by_location_.contains(fa),
        "TS 24.282 22.2.1.2 p3: a NOTIFY before the location activation took effect keeps it activated by location");
  status.entries = {{fa, alice, "activated", ""}};
  notify.body = mcx::functional_alias_status_xml(status);
  c->mcdata_alias_notify(notify);
  bool refused = false;
  try {
    c->mcdata_check_manual_alias_deactivation({fa});
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused, "TS 24.282 22.2.1.2 p3#2: the user's deactivation of the locked alias activated by location suppressed");
  status.entries = {};
  notify.body = mcx::functional_alias_status_xml(status);
  c->mcdata_alias_publish_open_.clear();
  c->mcdata_alias_notify(notify);
  check(!c->mcdata_aliases_by_location_.contains(fa), "an alias no longer active is no longer activated by location");
}

int main() {
  const std::pair<const char *, void (*)()> tests[] = {{"group_request_states", test_group_request_states},
                                                       {"group_reinvite_states", test_group_reinvite_states},
                                                       {"received_priority_states", test_received_priority_states},
                                                       {"private_states", test_private_states},
                                                       {"pre_established", test_pre_established},
                                                       {"adhoc_pre_fd_alert", test_adhoc_pre_fd_alert},
                                                       {"alert_states", test_alert_states},
                                                       {"adhoc_alert_states", test_adhoc_alert_states},
                                                       {"threads_and_timers", test_threads_and_timers},
                                                       {"other_stored_data", test_other_stored_data},
                                                       {"private_alert", test_private_alert},
                                                       {"private_alert_states", test_private_alert_states},
                                                       {"group_priority_authorisation",
                                                        test_group_priority_authorisation},
                                                       {"alias_statuses", test_alias_statuses},
                                                       {"location_alias_lock", test_location_alias_lock},
                                                       {"faults", test_faults}};
  for (const auto &[name, test] : tests) {
    try {
      test();
    } catch (const std::exception &error) {
      harness::check(false, (std::string(name) + " threw: " + error.what()).c_str());
    }
  }
  return harness::finish("mcdata_states");
}
