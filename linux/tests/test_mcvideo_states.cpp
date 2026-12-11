//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCVideo client's priority states (TS 24.281 annex G) and the procedures that set and read them:
//
//   - per group: the MCVideo client emergency group state (annex G.3, "MVEG"), the MCVideo emergency group call state
//     (G.4, "MVEGC"), the MCVideo imminent peril group state (G.7, "MVIG") and the MCVideo imminent peril group call
//     state (G.8, "MVIGC"), in status_ "mcvideo_emergency_groups", "mcvideo_emergency_group_calls",
//     "mcvideo_imminent_groups" and "mcvideo_imminent_group_calls" (group -> state name);
//   - per private call: the MCVideo emergency private priority state (G.10, "MVEPP") and the MCVideo emergency
//     private call state (G.11, "MVEPC"), in status_ "mcvideo_private_priority_state" and "mcvideo_private_call_state";
//   - per user: the MCVideo emergency state (G.1), the MCVideo emergency alert state (G.5, "MVEA", status_
//     "mcvideo_alert_state"), the MCVideo private emergency alert state ("MVPEA") and the MCVideo adhoc group emergency
//     alert state ("AH-MEA"); per ad hoc group the states of annex G.14, G.15, G.17 and G.18.
//
// The procedures: clause 6.2.8.1 (group call priority, ad hoc group call priority), clause 6.2.8.3 (private call
// priority), clauses 9.2.1.2.1 and 9.2.2.2.1 (prearranged and chat group calls), clause 9.2.5.2 (imminent peril
// cancellation outside a call), clause 10.2.2.2 (private calls), clause 11.2.1 (the emergency alert), clause 12.1A.1
// (the ad hoc group emergency alert) and clause 22.2.2.1.2 (an ad hoc group call invitation).
//
// The Client is driven in-process (tests/client_harness.hpp): put in the state the cited clause starts from, driven as
// the clause says (a user request, a received request, the response to a request the client sent), and the outcome
// the clause requires asserted. The state numbers are annex G's: where the procedure text numbers a state differently
// ("MVEG 3: confirm-pending", annex G.3 "MVEG 4: confirm-pending"; likewise MVIG, MVEPP, MVEAG, MVIAG), the state is
// the one the text names, with annex G's number.
//
// Specifications: TS 24.281 V19.6.0 (Rel-19).

#include "client_harness.hpp"

#include <array>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <sys/socket.h>

namespace {

using harness::check;
using mcx::McpttInfo;

const std::string me = "sip:alice.mcvideo@mcx.test", psi = "sip:mcvideo@mcx.test", group = "sip:video-ops@mcx.test",
                  chat = "sip:video-chat@mcx.test", bob = "sip:bob.mcvideo@mcx.test",
                  carol = "sip:carol.mcvideo@mcx.test", adhoc_group = "sip:adhoc-1@mcx.test",
                  client_id = "urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c"; // the client's (harness)

//------------------------------------------------------------------------------
// A group management server stand-in over HTTPS on 127.0.0.1 (gms.test through the client's address map) without
// group documents (404): the group call procedures read the called group's document (clause 9.2.1.2.1.1 steps 1, 2)
// and go on without one.
struct GmsStandIn {
  std::string ca_file;
  int port = 0;

  GmsStandIn() {
    const auto dir = std::filesystem::temp_directory_path() / ("mcx-gms-" + std::to_string(getpid()));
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
    for (const auto &[nid, value] : {std::pair{NID_basic_constraints, "critical,CA:TRUE"},
                                     std::pair{NID_subject_alt_name, "DNS:gms.test"},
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
        std::string text;
        char buffer[4096];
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

GmsStandIn *gms = nullptr;

//------------------------------------------------------------------------------
// An MCVideo client signed in and affiliated to its group, authorised for every priority action, with the
// Resource-Priority values of its service configuration (TS 24.281 clause 6.2.8.1.15).
std::unique_ptr<mcx::Client> video_client() {
  // Media ports of its own per client, MCPTT and MCVideo (up to 16 clients of a test alive at once).
  static unsigned instance = 0;
  const unsigned base = 10000 + static_cast<unsigned>(getpid() % 50) * 192 + (instance++ % 16) * 12;
  auto c = harness::client([base](mcx::Json &cfg) {
    cfg["media"]["rtp_port"] = base + 6;
    cfg["media"]["floor_port"] = base + 10;
    cfg["tls"]["ca_file"] = gms->ca_file;
    cfg["address_map"] = {{"gms.test:8443", "127.0.0.1:" + std::to_string(gms->port)}};
    cfg["endpoints"] = {{"gms", "https://gms.test:8443/gms"}, {"cms", "https://gms.test:8443/cms"}};
    cfg["mcvideo"] = {{"user_id", me},
                      {"service_uri", psi},
                      {"group_id", group},
                      {"media", {{"audio_port", base}, {"video_port", base + 2}, {"control_port", base + 4}}}};
  });
  c->mcvideo_authorized_ = c->mcvideo_affiliated_ = true;
  c->mcvideo_selected_group_ = group;
  c->token_ = "token";
  c->expires_ = std::time(nullptr) + 3600;
  c->service_priorities_["mcvideo"] = {{"emergency", "mcpttp.15"}, {"imminent", "mcpttp.14"}, {"normal", "mcpttp.8"}};
  c->service_adhoc_["mcvideo"].supported = true;
  c->preconfigured_use_only_[group] = false;
  c->mcvideo_profile_ = {
      {"actions",
       {"allow-emergency-group-call", "allow-imminent-peril-call", "allow-cancel-group-emergency",
        "allow-cancel-imminent-peril", "allow-emergency-private-call", "allow-cancel-private-emergency-call",
        "allow-activate-emergency-alert", "allow-cancel-emergency-alert", "allow-emergency-adhoc-group-call",
        "allow-imminent-peril-adhoc-group-call", "allow-activate-adhoc-group-emergency-alert",
        "allow-cancel-adhoc-group-emergency-alert"}},
      {"targets",
       {{"emergency_group_initiation", {{"entry_info", "UseCurrentlySelectedGroup"}}},
        {"imminent_group_initiation", {{"entry_info", "UseCurrentlySelectedGroup"}}},
        {"group_emergency_alert", {{"entry_info", "DedicatedGroup"}, {"uri", group}}},
        {"private_emergency_alert", {{"entry_info", "LocallyDetermined"}}}}}};
  return c;
}

// The state of [of] in a per-group status map ("" without one).
std::string state(const mcx::Client &c, const char *key, const std::string &of) {
  return c.status_.contains(key) ? c.status_[key].value(of, std::string{}) : std::string{};
}
std::string mveg(const mcx::Client &c, const std::string &of = group) {
  return state(c, "mcvideo_emergency_groups", of);
}
std::string mvegc(const mcx::Client &c, const std::string &of = group) {
  return state(c, "mcvideo_emergency_group_calls", of);
}
std::string mvig(const mcx::Client &c, const std::string &of = group) {
  return state(c, "mcvideo_imminent_groups", of);
}
std::string mvigc(const mcx::Client &c, const std::string &of = group) {
  return state(c, "mcvideo_imminent_group_calls", of);
}
std::string value(const mcx::Client &c, const char *key) { return c.status_.value(key, std::string{}); }
std::string mvea(const mcx::Client &c) { return value(c, "mcvideo_alert_state"); }
std::string mvepp(const mcx::Client &c) { return value(c, "mcvideo_private_priority_state"); }
std::string mvepc(const mcx::Client &c) { return value(c, "mcvideo_private_call_state"); }
std::string mvpea(const mcx::Client &c) { return value(c, "mcvideo_private_alert_state"); }

// A final response with an mcvideo-info body of [info] (none without) and a Warning (none when empty).
mcx::SipResponse video_response(int status, const std::optional<McpttInfo> &info = {},
                                const std::string &warning = {}) {
  mcx::SipResponse r;
  r.status_code = status;
  if (!warning.empty()) r.headers = {{"Warning", warning}};
  if (info) {
    r.content_type = mcx::mcvideo_service.info_mime;
    r.body = mcx::service_info_xml(*info, mcx::mcvideo_service);
    r.parts = {{r.content_type, r.body}};
  }
  return r;
}

const std::string warn149 = "399 mcvideo.test \"149 SIP INFO request pending\"";

// A request from the MCVideo server with an mcvideo-info body of [info].
mcx::SipMessage video_request(const char *method, const McpttInfo &info, const std::string &dialog = {}) {
  mcx::SipMessage m;
  m.method = method;
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = psi;
  m.to_uri = "sip:alice@mcx.test";
  m.dialog_id = dialog;
  m.source_address = "127.0.0.1";
  m.headers = {{"P-Asserted-Identity", "<" + psi + ">"}};
  if (std::string_view(method) == "INFO") m.headers.push_back({"Info-Package", "g.3gpp.mcvideo-info"});
  m.content_type = mcx::mcvideo_service.info_mime;
  m.body = mcx::service_info_xml(info, mcx::mcvideo_service);
  m.parts = {{m.content_type, m.body}};
  return m;
}

// The Resource-Priority of the last request of [method].
std::string resource_priority(const char *method) {
  const auto *sent = mcx::fake_sip::last(method);
  return sent ? std::string(mcx::get_header(sent->headers, "Resource-Priority")) : std::string{};
}

// The <mcvideo-Params> of the last request of [method].
McpttInfo sent_info(const char *method) {
  const auto *sent = mcx::fake_sip::last(method);
  if (!sent) return {};
  for (const auto &part : sent->parts.empty() ? mcx::parse_body_parts(sent->content_type, sent->body) : sent->parts)
    if (part.content_type.starts_with(mcx::mcvideo_service.info_mime))
      return mcx::parse_service_info(part.body, mcx::mcvideo_service);
  return {};
}

// Helper: answers the last request of [method] (what the handler throws is not this test's concern).
void answer(const char *method, const mcx::SipResponse &r) {
  try {
    if (!harness::answer_last(method, r)) check(false, "a request to answer");
  } catch (const std::exception &) {
  }
}

// A call of this client of [type] on [of] (a private call: with [peer]), active.
void in_call(mcx::Client &c, const std::string &type, const std::string &of = group, const std::string &peer = {}) {
  c.mcvideo_call_ = c.new_mcvideo_call();
  c.mcvideo_call_->type = type;
  c.mcvideo_call_->group = type == "private" ? std::string{} : of;
  c.mcvideo_call_->peer = peer;
  c.mcvideo_call_->state = "active";
  c.mcvideo_call_->dialog = "dialog-1";
}

using S = mcx::Client::McvideoGroupState;

//==============================================================================
// Emergency group call origination and its final response (clauses 6.2.8.1.1, 6.2.8.1.4, 6.2.8.1.5, 6.2.8.1.13 with
// 9.2.1.2.1.1)
//==============================================================================

void test_emergency_group_call() {
  auto c = video_client();
  c->mcvideo_group_call(false, {}, "emergency", {}, true);
  check(c->mcvideo_emergency_state_,
        "TS 24.281 6.2.8.1.1 p3: an emergency group call from a clear emergency state and MVEGC 1 sets the MCVideo "
        "emergency state");
  check(mvegc(*c) == "MVEGC 2: emergency-call-requested",
        "TS 24.281 6.2.8.1.1 p3 1): the emergency group call request: MVEGC 2: emergency-call-requested");
  check(mveg(*c) == "MVEG 4: confirm-pending",
        "TS 24.281 6.2.8.1.1 p3 4): MVEG other than in-progress -> confirm-pending (annex G.3 MVEG 4)");
  check(resource_priority("INVITE") == "mcpttp.15", "TS 24.281 9.2.1.2.1.1 p3 12): the emergency Resource-Priority");
  check(mvea(*c) == "MVEA 2: emergency-alert-confirm-pending", "TS 24.281 6.2.8.1.1 p3 2)a): the alert sent: MVEA 2");
  answer("INVITE", video_response(200));
  check(mveg(*c) == "MVEG 2: in-progress",
        "TS 24.281 9.2.1.2.1.1 p4 2) -> 6.2.8.1.4 p2 1)a): the 2xx with MVEGC 2: MVEG 2: in-progress");
  check(mvea(*c) == "MVEA 3: emergency-alert-initiated",
        "TS 24.281 6.2.8.1.4 p2 1)b): MVEA 2 and a 2xx without warning 149: MVEA 3: emergency-alert-initiated");
  check(mvegc(*c) == "MVEGC 3: emergency-call-granted", "TS 24.281 6.2.8.1.4 p2 1)c): MVEGC 3: emergency-call-granted");
  check(mvigc(*c) == "MVIGC 1: imminent-peril-gc-capable" && mvig(*c) == "MVIG 1: no-imminent-peril",
        "TS 24.281 6.2.8.1.4 p2 1)d): MVIGC 1: imminent-peril-capable and MVIG 1: no-imminent-peril");

  // A 2xx with warning 149: the alert stays confirm-pending until the SIP INFO (clause 6.2.8.1.13).
  auto d = video_client();
  d->mcvideo_group_call(false, {}, "emergency", {}, true);
  answer("INVITE", video_response(200, {}, warn149));
  check(mvea(*d) == "MVEA 2: emergency-alert-confirm-pending",
        "TS 24.281 6.2.8.1.4 p2 1)b): a 2xx with warning 149 leaves MVEA 2 (the SIP INFO follows)");
  d->mcvideo_call_->state = "active";
  McpttInfo info;
  info.alert = true;
  info.emergency = true;
  d->mcvideo_call_info(video_request("INFO", info, d->mcvideo_call_->dialog));
  check(mvea(*d) == "MVEA 3: emergency-alert-initiated",
        "TS 24.281 6.2.8.1.13 p3 2)a)ii): MVEGC 3, MVEA 2 and an INFO <alert-ind> true: MVEA 3");

  auto e = video_client();
  e->mcvideo_group_call(false, {}, "emergency", {}, true);
  answer("INVITE", video_response(200, {}, warn149));
  info.alert = false;
  e->mcvideo_call_info(video_request("INFO", info, e->mcvideo_call_->dialog));
  check(mvea(*e) == "MVEA 1: no-alert",
        "TS 24.281 6.2.8.1.13 p3 2)a)i): MVEGC 3, MVEA 2 and <alert-ind> false: MVEA 1");

  // A refusal (clause 6.2.8.1.5).
  auto f = video_client();
  f->mcvideo_group_call(false, {}, "emergency");
  answer("INVITE", video_response(403));
  check(mvegc(*f) == "MVEGC 1: emergency-gc-capable", "TS 24.281 6.2.8.1.5 p2 1)a): a refusal: MVEGC 1");
  check(mveg(*f) == "MVEG 1: no-emergency",
        "TS 24.281 6.2.8.1.5 p2 1)b): MVEG confirm-pending (annex G.3 MVEG 4) -> MVEG 1: no-emergency");
}

//==============================================================================
// Imminent peril group call origination, and the Resource-Priority of a group call from the group's states
// (clauses 6.2.8.1.9, 6.2.8.1.4 2), 6.2.8.1.5 2), 9.2.1.2.1.1 12), 13), 9.2.2.2.1.1 11))
//==============================================================================

void test_imminent_group_call_and_resource_priority() {
  auto c = video_client();
  c->mcvideo_group_call(false, {}, "imminent");
  check(mvigc(*c) == "MVIGC 2: imminent-peril-call-requested" && mvig(*c) == "MVIG 4: confirm-pending",
        "TS 24.281 6.2.8.1.9 1)a), 1)b): the imminent peril request: MVIGC 2 and MVIG confirm-pending (annex G.7 MVIG "
        "4)");
  check(resource_priority("INVITE") == "mcpttp.14",
        "TS 24.281 9.2.1.2.1.1 p3 13): MVIG 4: confirm-pending: the imminent peril Resource-Priority");
  answer("INVITE", video_response(486));
  check(mvig(*c) == "MVIG 1: no-imminent-peril" && mvigc(*c) == "MVIGC 1: imminent-peril-gc-capable",
        "TS 24.281 6.2.8.1.5 p2 2)a): a refused imminent peril call: MVIG 1: no-imminent-peril (and MVIGC 1)");

  // Another user's emergency on the group ("MVEG 2: in-progress"): an ordinary call has the emergency priority.
  auto d = video_client();
  d->mcvideo_set_group_state(S::mveg, group, 2);
  d->mcvideo_group_call();
  check(resource_priority("INVITE") == "mcpttp.15",
        "TS 24.281 9.2.1.2.1.1 p3 12): MVEG 2: in-progress: the Resource-Priority of clause 6.2.8.1.2");
  // Another user's imminent peril ("MVIG 2: in-progress").
  auto e = video_client();
  e->mcvideo_set_group_state(S::mvig, group, 2);
  e->mcvideo_group_call();
  check(resource_priority("INVITE") == "mcpttp.14",
        "TS 24.281 9.2.1.2.1.1 p3 13): MVIG 2: in-progress: the Resource-Priority of clause 6.2.8.1.12");
  // A chat group call (clause 9.2.2.2.1.1).
  auto f = video_client();
  f->mcvideo_set_group_state(S::mveg, chat, 2);
  f->mcvideo_group_call(false, chat);
  check(resource_priority("INVITE") == "mcpttp.15",
        "TS 24.281 9.2.2.2.1.1 p3 11): MVEG 2: in-progress on the chat group: the clause 6.2.8.1.2 Resource-Priority");
  // The MCVideo emergency state set, the user not authorised for an emergency call on this group.
  auto g = video_client();
  g->mcvideo_profile_["targets"]["emergency_group_initiation"] = {{"entry_info", "DedicatedGroup"}, {"uri", chat}};
  g->mcvideo_emergency_state_ = true;
  g->mcvideo_group_call();
  check(resource_priority("INVITE") == "mcpttp.15",
        "TS 24.281 9.2.1.2.1.1 p3 12): the MCVideo emergency state set: the Resource-Priority of clause 6.2.8.1.2");
  // Neither: no priority.
  auto h = video_client();
  h->mcvideo_group_call();
  check(resource_priority("INVITE") == "mcpttp.8",
        "TS 24.281 9.2.1.2.1.1 p3 12), 13): no emergency state, MVEG 1 and MVIG 1: neither priority (the normal one)");

  // An imminent peril request while the group is in an emergency: no <imminentperil-ind>, no imminent peril states.
  auto k = video_client();
  k->mcvideo_set_group_state(S::mveg, group, 2);
  k->mcvideo_group_call(false, {}, "imminent");
  check(!sent_info("INVITE").imminent_peril.has_value() && mvigc(*k).empty(),
        "TS 24.281 6.2.8.1.9 1)a): MVEG 2: in-progress: the imminent peril indication is not included (MVIGC "
        "unchanged)");

  // The granted imminent peril call (clause 6.2.8.1.4 2)).
  auto m = video_client();
  m->mcvideo_group_call(false, {}, "imminent");
  answer("INVITE", video_response(200));
  check(mvigc(*m) == "MVIGC 3: imminent-peril-call-granted" && mvig(*m) == "MVIG 2: in-progress",
        "TS 24.281 9.2.1.2.1.1 p4 2) -> 6.2.8.1.4 p2 (item 2)a), b)): MVIGC 3 and MVIG 2: in-progress");

  // The 2xx of a chat group call (clause 9.2.2.2.1.1 p4 2)): with "MVEGC 2: emergency-call-requested" or "MVIGC 2:
  // imminent-peril-call-requested" the actions of clause 6.2.8.1.4.
  auto n = video_client();
  n->mcvideo_group_call(false, chat, "emergency");
  check(mvegc(*n, chat) == "MVEGC 2: emergency-call-requested", "an emergency chat group call requested: MVEGC 2");
  answer("INVITE", video_response(200));
  check(mveg(*n, chat) == "MVEG 2: in-progress" && mvegc(*n, chat) == "MVEGC 3: emergency-call-granted",
        "TS 24.281 9.2.2.2.1.1 p4 2) -> 6.2.8.1.4 p2 1)a), 1)c): the chat call's 2xx with MVEGC 2: MVEG 2: in-progress "
        "and MVEGC 3: emergency-call-granted");
  auto o = video_client();
  o->mcvideo_group_call(false, chat, "imminent");
  check(mvigc(*o, chat) == "MVIGC 2: imminent-peril-call-requested", "an imminent peril chat group call: MVIGC 2");
  answer("INVITE", video_response(200));
  check(mvigc(*o, chat) == "MVIGC 3: imminent-peril-call-granted" && mvig(*o, chat) == "MVIG 2: in-progress",
        "TS 24.281 9.2.2.2.1.1 p4 2) -> 6.2.8.1.4 p2 2)a), 2)b): the chat call's 2xx with MVIGC 2: MVIGC 3 and MVIG 2: "
        "in-progress");
}

//==============================================================================
// SIP INFO in an imminent peril group call that became an emergency (clause 6.2.8.1.13 3))
//==============================================================================

void test_group_info_imminent_to_emergency() {
  auto c = video_client();
  in_call(*c, "prearranged");
  c->mcvideo_set_group_state(S::mvigc, group, 3);
  c->mcvideo_set_group_state(S::mvig, group, 2);
  McpttInfo info;
  info.imminent_peril = false;
  info.emergency = true;
  c->mcvideo_call_info(video_request("INFO", info, "dialog-1"));
  check(mvig(*c) == "MVIG 1: no-imminent-peril",
        "TS 24.281 6.2.8.1.13 p3 3)a)i): MVIGC 3, <imminentperil-ind> false, <emergency-ind> true: MVIG 1");
  check(mvigc(*c) == "MVIGC 1: imminent-peril-gc-capable", "TS 24.281 6.2.8.1.13 p3 3)a)ii): MVIGC 1");
  check(mveg(*c) == "MVEG 2: in-progress", "TS 24.281 6.2.8.1.13 p3 3)a)iii): MVEG 2: in-progress");
}

//==============================================================================
// Release of a priority call being established (clauses 6.2.8.1.17, 6.2.8.1.18)
//==============================================================================

void test_release_while_requested() {
  auto c = video_client();
  c->mcvideo_group_call(false, {}, "emergency", {}, true);
  c->mcvideo_hangup_command();
  check(mvegc(*c) == "MVEGC 1: emergency-gc-capable", "TS 24.281 6.2.8.1.17 p2 1)a): MVEGC 2 released: MVEGC 1");
  check(mveg(*c) == "MVEG 1: no-emergency",
        "TS 24.281 6.2.8.1.17 p2 1)b): MVEG confirm-pending (annex G.3 MVEG 4) -> MVEG 1: no-emergency");
  check(mvea(*c) == "MVEA 1: no-alert", "TS 24.281 6.2.8.1.17 p2 1)c): MVEA 2 -> MVEA 1: no-alert");

  auto d = video_client();
  d->mcvideo_group_call(false, {}, "imminent");
  d->mcvideo_hangup_command();
  check(mvig(*d) == "MVIG 1: no-imminent-peril",
        "TS 24.281 6.2.8.1.17 p2 2)a): MVIGC 2 released: MVIG confirm-pending (annex G.7 MVIG 4) -> MVIG 1");
  check(mvigc(*d) == "MVIGC 1: imminent-peril-gc-capable", "TS 24.281 6.2.8.1.17 p2 2)b): MVIGC 1");

  auto e = video_client();
  e->mcvideo_private_call(bob, "auto", false, true, "private", false, {}, false, true);
  check(mvpea(*e) == "MVPEA 2: emergency-alert-confirm-pending",
        "TS 24.281 6.2.8.3.2 p2 3)a): the private alert: MVPEA 2");
  e->mcvideo_hangup_command();
  check(mvepc(*e) == "MVEPC 1: emergency-pc-capable", "TS 24.281 6.2.8.1.18 p2 1)a): MVEPC 2 released: MVEPC 1");
  check(mvepp(*e) == "MVEPP 1: no-emergency",
        "TS 24.281 6.2.8.1.18 p2 1)b): MVEPP confirm-pending (annex G.10 MVEPP 4) -> MVEPP 1: no-emergency");
  check(mvpea(*e) == "MVPEA 1: no-alert", "TS 24.281 6.2.8.1.18 p2 1)c): MVPEA 2 -> MVPEA 1: no-alert");
}

//==============================================================================
// Emergency private call (clauses 6.2.8.3.2, 6.2.8.3.4, 6.2.8.3.5, 6.2.8.3.6, 6.2.8.3.8 with 10.2.2.2.1 to 10.2.2.2.4)
//==============================================================================

void test_emergency_private_call() {
  auto c = video_client();
  c->mcvideo_private_call(bob, "auto", false, true);
  check(c->mcvideo_emergency_state_, "TS 24.281 6.2.8.3.2 p2 1): the MCVideo emergency state set");
  check(mvepc(*c) == "MVEPC 2: emergency-pc-requested" && mvepp(*c) == "MVEPP 4: confirm-pending",
        "TS 24.281 6.2.8.3.2 p2 5): MVEPP other than in-progress -> confirm-pending (annex G.10 MVEPP 4)");
  answer("INVITE", video_response(200));
  check(mvepp(*c) == "MVEPP 2: in-progress", "TS 24.281 6.2.8.3.4 p2 1): the 2xx: MVEPP 2: in-progress");
  check(mvepc(*c) == "MVEPC 3: emergency-pc-granted", "TS 24.281 6.2.8.3.4 p2 2): MVEPC 3: emergency-pc-granted");

  auto d = video_client();
  d->mcvideo_private_call(bob, "auto", false, true);
  answer("INVITE", video_response(480));
  check(mvepc(*d) == "MVEPC 1: emergency-pc-capable", "TS 24.281 6.2.8.3.5 p1 1): a refusal: MVEPC 1");
  check(mvepp(*d) == "MVEPP 1: no-emergency",
        "TS 24.281 6.2.8.3.5 p1 2): MVEPP confirm-pending (annex G.10 MVEPP 4) -> MVEPP 1: no-emergency");

  // Clause 10.2.2.2.1 p6 2): a refusal with "MVEPC 3: emergency-pc-granted" performs clause 6.2.8.3.5.
  auto e = video_client();
  e->mcvideo_private_call(bob, "auto", false, true);
  e->mcvideo_set_private_call_state(3);
  answer("INVITE", video_response(486));
  check(mvepc(*e) == "MVEPC 1: emergency-pc-capable",
        "TS 24.281 10.2.2.2.1 p6 2): MVEPC 3 and a refusal: the actions of clause 6.2.8.3.5 (MVEPC 1)");
}

// An active emergency private call of this user, granted, without an alert.
std::unique_ptr<mcx::Client> granted_private_call() {
  auto c = video_client();
  in_call(*c, "private", {}, bob);
  c->mcvideo_call_->alert_state = 1;
  c->mcvideo_set_emergency_state(true, "test");
  c->mcvideo_set_private_call_state(3);
  c->mcvideo_set_private_priority_state(2);
  return c;
}

void test_private_cancel() {
  // First case: no alert of the user ("MVPEA 1: no-alert").
  auto c = granted_private_call();
  c->mcvideo_change_priority(true, false);
  check(!c->mcvideo_emergency_state_,
        "TS 24.281 6.2.8.3.6 p3 2): the emergency private call cancelled: the MCVideo emergency state cleared");
  check(mvepp(*c) == "MVEPP 3: cancel-pending", "TS 24.281 6.2.8.3.6 p3 3): MVEPP 3: cancel-pending");
  answer("re-INVITE", video_response(200));
  check(mvepc(*c) == "MVEPC 1: emergency-pc-capable" && mvepp(*c) == "MVEPP 1: no-emergency",
        "TS 24.281 10.2.2.2.4 p4 3): the 2xx: MVEPC 1: emergency-pc-capable (and MVEPP 1)");
  check(mvepp(*c) == "MVEPP 1: no-emergency", "TS 24.281 10.2.2.2.4 p4 2): the 2xx: MVEPP 1: no-emergency");

  // Second case: the call alone, the alert outstanding (NOTE 3: the emergency state stays set).
  auto d = granted_private_call();
  d->mcvideo_call_->alert_state = 3;
  d->mcvideo_change_priority(true, false);
  check(mvepp(*d) == "MVEPP 3: cancel-pending" && d->mcvideo_emergency_state_,
        "TS 24.281 6.2.8.3.6 p4 2): the call alone cancelled: MVEPP 3: cancel-pending, the emergency state kept");
  McpttInfo refused;
  refused.emergency = true;
  answer("re-INVITE", video_response(403, refused));
  check(mvepp(*d) == "MVEPP 2: in-progress",
        "TS 24.281 10.2.2.2.4 p5 1): a refusal with <emergency-ind> true: MVEPP 2");

  // Third case: the call and the alert.
  auto e = granted_private_call();
  e->mcvideo_call_->alert_state = 3;
  e->mcvideo_change_priority(true, false, {}, true);
  check(mvpea(*e) == "MVPEA 4: Emergency-alert-cancel-pending", "TS 24.281 6.2.8.3.6 p5 2)b): MVPEA 4");
  check(mvepp(*e) == "MVEPP 3: cancel-pending", "TS 24.281 6.2.8.3.6 p5 4): MVEPP 3: cancel-pending");
  check(!e->mcvideo_emergency_state_, "TS 24.281 6.2.8.3.6 p5 5): the MCVideo emergency state cleared");
  answer("re-INVITE", video_response(500));
  check(mvepp(*e) == "MVEPP 2: in-progress" && mvpea(*e) == "MVPEA 3: emergency-alert-initiated",
        "TS 24.281 10.2.2.2.4 p5 3): a refusal without a body: MVEPP 2: in-progress, the MVPEA reverted");
  // The third case answered 2xx without warning 149: "MVPEA 4" -> "MVPEA 1: no-alert"; with warning 149 the alert
  // state is left to the SIP INFO (clause 6.2.8.3.7).
  auto e2 = granted_private_call();
  e2->mcvideo_call_->alert_state = 3;
  e2->mcvideo_change_priority(true, false, {}, true);
  answer("re-INVITE", video_response(200));
  check(mvpea(*e2) == "MVPEA 1: no-alert",
        "TS 24.281 10.2.2.2.4 p4 4): MVPEA 4, no <originated-by> sent, a 2xx without warning 149: MVPEA 1: no-alert");
  auto e3 = granted_private_call();
  e3->mcvideo_call_->alert_state = 3;
  e3->mcvideo_change_priority(true, false, {}, true);
  answer("re-INVITE", video_response(200, {}, warn149));
  check(mvpea(*e3) == "MVPEA 4: Emergency-alert-cancel-pending",
        "TS 24.281 10.2.2.2.4 p4 4): a 2xx with warning 149: MVPEA 4 left (not MVPEA 1)");
  // The third case refused with <alert-ind> "true" in the body: "MVPEA 3: emergency-alert-initiated".
  auto e4 = granted_private_call();
  e4->mcvideo_call_->alert_state = 3;
  e4->mcvideo_change_priority(true, false, {}, true);
  McpttInfo alert_on;
  alert_on.alert = true;
  answer("re-INVITE", video_response(403, alert_on));
  check(mvpea(*e4) == "MVPEA 3: emergency-alert-initiated",
        "TS 24.281 10.2.2.2.4 p5 2): a refusal with <alert-ind> true, no <originated-by> sent: MVPEA 3");

  // Another user's emergency private call cancelled with that user's alert (clause 6.2.8.3.8).
  auto f = granted_private_call();
  f->mcvideo_change_priority(true, false, carol);
  check(mvepp(*f) == "MVEPP 3: cancel-pending", "TS 24.281 6.2.8.3.8 p3 2): MVEPP 3: cancel-pending");
}

void test_private_invited() {
  auto c = video_client();
  in_call(*c, "private", {}, bob);
  McpttInfo info;
  info.emergency = true;
  c->mcvideo_note_priority(info);
  check(mvepp(*c) == "MVEPP 2: in-progress", "TS 24.281 10.2.2.2.2 p2 3)b): an emergency invitation: MVEPP 2");
  c->mcvideo_set_private_priority_state(1);
  c->mcvideo_note_priority(info);
  check(mvepp(*c) == "MVEPP 2: in-progress", "TS 24.281 10.2.2.2.3 p2 1)b): an upgrading re-INVITE: MVEPP 2");

  c->mcvideo_set_private_call_state(3);
  c->mcvideo_set_private_alert_state(3);
  McpttInfo cancel;
  cancel.emergency = false;
  cancel.alert = false;
  cancel.originated_by = me;
  c->mcvideo_note_priority(cancel);
  check(mvpea(*c) == "MVPEA 1: no-alert",
        "TS 24.281 10.2.2.2.3 p2 2)a)iii)B): <originated-by> this user's MCVideo ID: MVPEA 1: no-alert");
  check(mvepp(*c) == "MVEPP 1: no-emergency", "TS 24.281 10.2.2.2.3 p2 2)b): MVEPP 1: no-emergency");
  check(mvepc(*c) == "MVEPC 1: emergency-pc-capable", "TS 24.281 10.2.2.2.3 p2 2)c): MVEPC 3 -> MVEPC 1");
}

//==============================================================================
// Group call invitations and re-INVITEs (clauses 9.2.1.2.1.2, 9.2.1.2.1.6, 9.2.2.2.1.2, 9.2.2.2.1.6)
//==============================================================================

void test_group_invited(const char *type, const std::string &on, const std::string &invite, const std::string &re) {
  auto c = video_client();
  in_call(*c, type, on);
  c->mcvideo_set_group_state(S::mvig, on, 2);
  c->mcvideo_set_group_state(S::mvigc, on, 3);
  McpttInfo info;
  info.emergency = true;
  c->mcvideo_note_priority(info);
  // TS 24.281 9.2.1.2.1.2 p3 4)b) / TS 24.281 9.2.2.2.1.6 p3 3)b) (prearranged / chat)
  check(mveg(*c, on) == "MVEG 2: in-progress", (invite + "b): an emergency invitation: MVEG 2: in-progress").c_str());
  // TS 24.281 9.2.1.2.1.2 p3 4)c) / TS 24.281 9.2.2.2.1.6 p3 3)c) (prearranged / chat)
  check(mvig(*c, on) == "MVIG 1: no-imminent-peril", (invite + "c): MVIG 1: no-imminent-peril").c_str());
  // TS 24.281 9.2.1.2.1.2 p3 4)d) / TS 24.281 9.2.2.2.1.6 p3 3)d) (prearranged / chat)
  check(mvigc(*c, on) == "MVIGC 1: imminent-peril-gc-capable", (invite + "d): MVIGC 1").c_str());

  // The re-INVITE: 1) emergency, 2) imminent peril, 3) the emergency cancelled, 4) the imminent peril cancelled.
  auto e = video_client();
  in_call(*e, type, on);
  e->mcvideo_set_group_state(S::mvig, on, 2);
  e->mcvideo_set_group_state(S::mvigc, on, 3);
  e->mcvideo_note_priority(info);
  // TS 24.281 9.2.1.2.1.6 p2 1)c) / TS 24.281 9.2.2.2.1.2 p2 1)c) (prearranged / chat)
  check(mveg(*e, on) == "MVEG 2: in-progress", (re + "1)c): MVEG 2: in-progress").c_str());
  // TS 24.281 9.2.1.2.1.6 p2 1)d) / TS 24.281 9.2.2.2.1.2 p2 1)d) (prearranged / chat)
  check(mvig(*e, on) == "MVIG 1: no-imminent-peril", (re + "1)d): MVIG 1: no-imminent-peril").c_str());
  // TS 24.281 9.2.1.2.1.6 p2 1)e) / TS 24.281 9.2.2.2.1.2 p2 1)e) (prearranged / chat)
  check(mvigc(*e, on) == "MVIGC 1: imminent-peril-gc-capable", (re + "1)e): MVIGC 1").c_str());
  auto f = video_client();
  in_call(*f, type, on);
  McpttInfo imminent;
  imminent.imminent_peril = true;
  f->mcvideo_note_priority(imminent);
  // TS 24.281 9.2.1.2.1.6 p2 2)b) / TS 24.281 9.2.2.2.1.2 p2 2)b) (prearranged / chat)
  check(mvig(*f, on) == "MVIG 2: in-progress", (re + "2)b): an imminent peril re-INVITE: MVIG 2: in-progress").c_str());

  auto g = video_client();
  in_call(*g, type, on);
  g->mcvideo_set_group_state(S::mveg, on, 2);
  g->mcvideo_set_group_state(S::mvegc, on, 3);
  g->mcvideo_set_group_alert_state(3);
  g->mcvideo_set_emergency_state(true, "test");
  g->mcvideo_alerts_[bob] = {{"group", on}};
  McpttInfo cancel;
  cancel.emergency = false;
  cancel.alert = false;
  cancel.originated_by = me;
  cancel.calling_user = carol;
  g->mcvideo_note_priority(cancel);
  // TS 24.281 9.2.1.2.1.6 p2 3)b)ii)A) / TS 24.281 9.2.2.2.1.2 p2 3)b)ii)A) (prearranged / chat)
  check(g->mcvideo_alerts_.contains(bob),
        (re + "3)b)ii)A): the cancellation of this user's alert (<originated-by>) leaves bob's shown").c_str());
  // TS 24.281 9.2.1.2.1.6 p2 3)b)ii)B) / TS 24.281 9.2.2.2.1.2 p2 3)b)ii)B) (prearranged / chat)
  check(mvea(*g) == "MVEA 1: no-alert", (re + "3)b)ii)B): <originated-by> this user's MCVideo ID: MVEA 1").c_str());
  // TS 24.281 9.2.1.2.1.6 p2 3)c) / TS 24.281 9.2.2.2.1.2 p2 3)c) (prearranged / chat)
  check(mveg(*g, on) == "MVEG 1: no-emergency", (re + "3)c): MVEG 1: no-emergency").c_str());
  // TS 24.281 9.2.1.2.1.6 p2 3)d) / TS 24.281 9.2.2.2.1.2 p2 3)d) (prearranged / chat)
  check(mvegc(*g, on) == "MVEGC 1: emergency-gc-capable", (re + "3)d): MVEGC 3 -> MVEGC 1").c_str());

  // The alert cancelled shown, with its originator: no longer among the alerts shown (mcvideo_alerts). With
  // <originated-by>, that user's alert; without it, the alert of the user cancelling (<mcvideo-calling-user-id>).
  auto r = video_client();
  in_call(*r, type, on);
  r->mcvideo_alerts_[bob] = {{"group", on}};
  r->mcvideo_alerts_[carol] = {{"group", on}};
  cancel.originated_by = bob;
  r->mcvideo_note_priority(cancel);
  // TS 24.281 9.2.1.2.1.6 p2 3)b)ii)A) / TS 24.281 9.2.2.2.1.2 p2 3)b)ii)A) (prearranged / chat)
  check(!r->mcvideo_alerts_.contains(bob) && r->mcvideo_alerts_.contains(carol),
        (re + "3)b)ii)A): <alert-ind> false with <originated-by> bob: bob's alert no longer shown").c_str());
  cancel.originated_by.clear();
  r->mcvideo_note_priority(cancel);
  // TS 24.281 9.2.1.2.1.6 p2 3)b)i) / TS 24.281 9.2.2.2.1.2 p2 3)b)i) (prearranged / chat)
  check(r->mcvideo_alerts_.empty(),
        (re + "3)b)i): <alert-ind> false without <originated-by>: the alert of the user cancelling no longer shown")
            .c_str());

  auto h = video_client();
  in_call(*h, type, on);
  h->mcvideo_set_group_state(S::mvig, on, 2);
  h->mcvideo_set_group_state(S::mvigc, on, 3);
  McpttInfo no_imminent;
  no_imminent.imminent_peril = false;
  h->mcvideo_note_priority(no_imminent);
  // TS 24.281 9.2.1.2.1.6 p2 4)b) / TS 24.281 9.2.2.2.1.2 p2 4)b) (prearranged / chat)
  check(mvig(*h, on) == "MVIG 1: no-imminent-peril", (re + "4)b): MVIG 1: no-imminent-peril").c_str());
  // TS 24.281 9.2.1.2.1.6 p2 4)c) / TS 24.281 9.2.2.2.1.2 p2 4)c) (prearranged / chat)
  check(mvigc(*h, on) == "MVIGC 1: imminent-peril-gc-capable", (re + "4)c): MVIGC 1").c_str());
}

// The upgrade of a group call to an emergency call and its 2xx (clauses 9.2.1.2.1.3 p3 2) and 9.2.2.2.1.4 p3 2): "shall
// perform the actions specified in clause 6.2.8.1.4").
void test_group_upgrade_answered(const char *type, const std::string &on, const std::string &cite) {
  auto c = video_client();
  in_call(*c, type, on);
  c->mcvideo_change_priority(true, true);
  check(mvegc(*c, on) == "MVEGC 2: emergency-call-requested", (cite + ": before the 2xx, MVEGC 2").c_str());
  answer("re-INVITE", video_response(200));
  // TS 24.281 9.2.1.2.1.3 p3 2) / TS 24.281 9.2.2.2.1.4 p3 2) (prearranged / chat)
  check(mveg(*c, on) == "MVEG 2: in-progress" && mvegc(*c, on) == "MVEGC 3: emergency-call-granted",
        (cite + " -> 6.2.8.1.4 p2 1)a), 1)c): the 2xx of the upgrade: MVEG 2, MVEGC 3").c_str());
}

void test_prearranged_invited_imminent() {
  auto c = video_client();
  in_call(*c, "prearranged", group);
  McpttInfo imminent;
  imminent.imminent_peril = true;
  c->mcvideo_note_priority(imminent);
  check(mvig(*c) == "MVIG 2: in-progress", "TS 24.281 9.2.1.2.1.2 p3 5)b): an imminent peril invitation: MVIG 2");
}

//==============================================================================
// The user's emergency and imminent peril cancellation in a group call (clauses 6.2.8.1.3, 6.2.8.1.11, 6.2.8.1.14 with
// 9.2.1.2.1.4, 9.2.1.2.1.5, 9.2.2.2.1.3, 9.2.2.2.1.5)
//==============================================================================

std::unique_ptr<mcx::Client> granted_group_call(const char *type, const std::string &on) {
  auto c = video_client();
  in_call(*c, type, on);
  c->mcvideo_set_emergency_state(true, "test");
  c->mcvideo_set_group_state(S::mveg, on, 2);
  c->mcvideo_set_group_state(S::mvegc, on, 3);
  return c;
}

void test_group_cancel() {
  auto c = granted_group_call("prearranged", group);
  c->mcvideo_change_priority(true, false);
  check(!c->mcvideo_emergency_state_, "TS 24.281 6.2.8.1.3 p3 2): with MVEA 1: the MCVideo emergency state cleared");
  check(mveg(*c) == "MVEG 3: cancel-pending", "TS 24.281 6.2.8.1.3 p3 3): MVEG 3: cancel-pending");
  answer("re-INVITE", video_response(200));
  check(mveg(*c) == "MVEG 1: no-emergency", "TS 24.281 9.2.1.2.1.4 p4 2): the 2xx: MVEG 1: no-emergency");
  check(mvegc(*c) == "MVEGC 1: emergency-gc-capable", "TS 24.281 9.2.1.2.1.4 p4 3): MVEGC 1: emergency-gc-capable");

  // Second case: the user's alert outstanding, the call alone cancelled (the emergency state stays set).
  auto d = granted_group_call("prearranged", group);
  d->mcvideo_set_group_alert_state(3);
  d->mcvideo_change_priority(true, false);
  check(mveg(*d) == "MVEG 3: cancel-pending" && d->mcvideo_emergency_state_,
        "TS 24.281 6.2.8.1.3 p4 2): the call alone cancelled: MVEG 3: cancel-pending");
  // A refusal whose body has <alert-ind> "true", the re-INVITE without <originated-by>.
  d->mcvideo_set_group_alert_state(4);
  McpttInfo alert;
  alert.alert = true;
  answer("re-INVITE", video_response(403, alert));
  check(mvea(*d) == "MVEA 3: emergency-alert-initiated",
        "TS 24.281 9.2.1.2.1.4 p6 2): a refusal with <alert-ind> true, no <originated-by> sent: MVEA 3");

  // The cancellation re-INVITE (no <originated-by>) answered 2xx while the user's alert is in "MVEA 4:
  // Emergency-alert-cancel-pending" (as the refusal above: its cancellation pending): without warning 149 "MVEA 1:
  // no-alert"; with warning 149 the alert state is left to the SIP INFO (clause 6.2.8.1.13).
  auto d2 = granted_group_call("prearranged", group);
  d2->mcvideo_set_group_alert_state(3);
  d2->mcvideo_change_priority(true, false);
  check(sent_info("re-INVITE").originated_by.empty(), "the cancellation re-INVITE without <originated-by>");
  d2->mcvideo_set_group_alert_state(4);
  answer("re-INVITE", video_response(200));
  check(mvea(*d2) == "MVEA 1: no-alert",
        "TS 24.281 9.2.1.2.1.4 p4 4): MVEA 4, no <originated-by> sent, a 2xx without warning 149: MVEA 1: no-alert");
  auto d3 = granted_group_call("prearranged", group);
  d3->mcvideo_set_group_alert_state(3);
  d3->mcvideo_change_priority(true, false);
  d3->mcvideo_set_group_alert_state(4);
  answer("re-INVITE", video_response(200, {}, warn149));
  check(mvea(*d3) == "MVEA 4: Emergency-alert-cancel-pending",
        "TS 24.281 9.2.1.2.1.4 p4 4): a 2xx with warning 149: MVEA 4 left (not MVEA 1)");

  // Another user's alert cancelled with the call (clause 6.2.8.1.14).
  auto e = granted_group_call("prearranged", group);
  e->mcvideo_change_priority(true, false, carol);
  check(mveg(*e) == "MVEG 3: cancel-pending", "TS 24.281 6.2.8.1.14 p3 2): MVEG 3: cancel-pending");

  // A chat group call (clause 9.2.2.2.1.3).
  auto f = granted_group_call("chat", chat);
  f->mcvideo_change_priority(true, false);
  answer("re-INVITE", video_response(200));
  check(mveg(*f, chat) == "MVEG 1: no-emergency", "TS 24.281 9.2.2.2.1.3 p4 1): the 2xx: MVEG 1: no-emergency");
  check(mvegc(*f, chat) == "MVEGC 1: emergency-gc-capable", "TS 24.281 9.2.2.2.1.3 p4 2): the 2xx: MVEGC 1");
  auto g = granted_group_call("chat", chat);
  g->mcvideo_set_group_alert_state(3);
  g->mcvideo_change_priority(true, false);
  g->mcvideo_set_group_alert_state(4);
  answer("re-INVITE", video_response(403, alert));
  check(mvea(*g) == "MVEA 3: emergency-alert-initiated",
        "TS 24.281 9.2.2.2.1.3 p5 2): a refusal with <alert-ind> true, no <originated-by> sent: MVEA 3");
}

void test_imminent_cancel_in_call() {
  const auto imminent_call = [](const char *type, const std::string &on) {
    auto c = video_client();
    in_call(*c, type, on);
    c->mcvideo_set_group_state(S::mvig, on, 2);
    c->mcvideo_set_group_state(S::mvigc, on, 3);
    return c;
  };
  auto c = imminent_call("prearranged", group);
  c->mcvideo_change_priority(false, false);
  check(mvig(*c) == "MVIG 3: cancel-pending", "TS 24.281 6.2.8.1.11 p3 2): MVIG 3: cancel-pending");
  answer("re-INVITE", video_response(200));
  check(mvig(*c) == "MVIG 1: no-imminent-peril", "TS 24.281 9.2.1.2.1.5 p4 2): the 2xx: MVIG 1: no-imminent-peril");
  check(mvigc(*c) == "MVIGC 1: imminent-peril-gc-capable",
        "TS 24.281 9.2.1.2.1.5 p4 3): the 2xx: MVIGC 1: imminent-peril-gc-capable");
  auto d = imminent_call("prearranged", group);
  d->mcvideo_change_priority(false, false);
  answer("re-INVITE", video_response(403));
  check(mvig(*d) == "MVIG 2: in-progress", "TS 24.281 9.2.1.2.1.5 p6: a refusal: MVIG 2: in-progress");

  auto e = imminent_call("chat", chat);
  e->mcvideo_change_priority(false, false);
  answer("re-INVITE", video_response(200));
  check(mvig(*e, chat) == "MVIG 1: no-imminent-peril", "TS 24.281 9.2.2.2.1.5 p4 2): the 2xx: MVIG 1");
  check(mvigc(*e, chat) == "MVIGC 1: imminent-peril-gc-capable", "TS 24.281 9.2.2.2.1.5 p4 3): the 2xx: MVIGC 1");
  auto f = imminent_call("chat", chat);
  f->mcvideo_change_priority(false, false);
  answer("re-INVITE", video_response(403));
  check(mvig(*f, chat) == "MVIG 2: in-progress", "TS 24.281 9.2.2.2.1.5 p5 1)*1: a refusal: MVIG 2: in-progress");
}

//==============================================================================
// Imminent peril cancellation outside a call (clause 9.2.5.2)
//==============================================================================

void test_imminent_cancel_out_of_call() {
  auto c = video_client();
  c->mcvideo_set_group_state(S::mvig, group, 2);
  c->mcvideo_imminent_cancel({});
  check(mvig(*c) == "MVIG 3: cancel-pending", "TS 24.281 9.2.5.2.1 p2 7): MVIG 3: cancel-pending");
  answer("MESSAGE", video_response(200));
  check(mvig(*c) == "MVIG 1: no-imminent-peril", "TS 24.281 9.2.5.2.1 p3: the 2xx: MVIG 1: no-imminent peril");
  c->mcvideo_set_group_state(S::mvig, group, 2);
  c->mcvideo_imminent_cancel({});
  answer("MESSAGE", video_response(403));
  check(mvig(*c) == "MVIG 2: in-progress", "TS 24.281 9.2.5.2.1 p4: a refusal: MVIG 2: in-progress");

  auto d = video_client();
  d->mcvideo_set_group_state(S::mvig, group, 2);
  McpttInfo info;
  info.calling_group = group;
  info.calling_user = bob;
  info.imminent_peril = false;
  d->mcvideo_message(video_request("MESSAGE", info));
  check(mvig(*d) == "MVIG 1: no-imminent-peril", "TS 24.281 9.2.5.2.2 p1 1)b): the notification: MVIG 1");
}

//==============================================================================
// The emergency alert (clause 11.2.1)
//==============================================================================

// A receipt (<alert-ind-rcvd> "true") of this client's alert or of its cancellation.
mcx::SipMessage receipt(std::optional<bool> alert, std::optional<bool> emergency = {}) {
  McpttInfo info;
  info.calling_group = group;
  info.alert_received = true;
  info.client_id = client_id;
  info.alert = alert;
  info.emergency = emergency;
  return video_request("MESSAGE", info);
}

void test_emergency_alert() {
  auto c = video_client();
  c->mcvideo_alert(true);
  check(c->mcvideo_emergency_state_,
        "TS 24.281 11.2.1.1 p4 7): the MESSAGE generated: the MCVideo emergency state set");
  check(mvea(*c) == "MVEA 2: emergency-alert-confirm-pending", "TS 24.281 11.2.1.1 p4 8): MVEA 2");
  answer("MESSAGE", video_response(200));
  check(mvea(*c) == "MVEA 3: emergency-alert-initiated", "TS 24.281 11.2.1.1 p5: the 2xx: MVEA 3");

  auto d = video_client();
  d->mcvideo_alert(true);
  answer("MESSAGE", video_response(403));
  check(mvea(*d) == "MVEA 1: no-alert", "TS 24.281 11.2.1.1 p6: a refusal: MVEA 1: no-alert");

  // The cancellation and its receipt.
  c->mcvideo_alert(false);
  check(!sent_info("MESSAGE").alert.value_or(true) && sent_info("MESSAGE").originated_by.empty() &&
            mvea(*c) == "MVEA 4: Emergency-alert-cancel-pending",
        "TS 24.281 11.2.1.2 p2 7): the cancellation without <originated-by>: MVEA 4");
  answer("MESSAGE", video_response(200));
  check(mvea(*c) == "MVEA 4: Emergency-alert-cancel-pending" && c->mcvideo_emergency_state_,
        "TS 24.281 11.2.1.2 p3: the 2xx changes no state, the receipt does");
  c->mcvideo_set_group_state(S::mveg, group, 2);
  c->mcvideo_set_group_state(S::mvegc, group, 3);
  check(c->mcvideo_message(receipt(false, false)).status_code == 200,
        "TS 24.281 11.2.1.2 p3: the receipt answered 200");
  check(mvea(*c) == "MVEA 1: no-alert", "TS 24.281 11.2.1.2 p3 1)a): the receipt with <alert-ind> false: MVEA 1");
  check(!c->mcvideo_emergency_state_, "TS 24.281 11.2.1.2 p3 1)b): the MCVideo emergency state cleared");
  check(mvegc(*c) == "MVEGC 1: emergency-gc-capable", "TS 24.281 11.2.1.2 p3 3)a): <emergency-ind> false: MVEGC 1");
  check(mveg(*c) == "MVEG 1: no-emergency", "TS 24.281 11.2.1.2 p3 3)b): <emergency-ind> false: MVEG 1");

  // A receipt with <alert-ind> "true" of the user's own cancellation (MVEA 4, no <originated-by> sent): the alert
  // goes on, "MVEA 3: emergency-alert-initiated".
  auto r = video_client();
  r->mcvideo_alert(true);
  answer("MESSAGE", video_response(200));
  r->mcvideo_alert(false);
  answer("MESSAGE", video_response(200));
  check(mvea(*r) == "MVEA 4: Emergency-alert-cancel-pending", "the cancellation answered 2xx: MVEA 4");
  check(r->mcvideo_message(receipt(true)).status_code == 200, "TS 24.281 11.2.1.2 p3: the receipt answered 200");
  check(mvea(*r) == "MVEA 3: emergency-alert-initiated",
        "TS 24.281 11.2.1.2 p3 2): a receipt with <alert-ind> true in MVEA 4, no <originated-by> sent: MVEA 3");

  // A refused cancellation whose body has <alert-ind> "true".
  auto e = video_client();
  e->mcvideo_alert(true);
  answer("MESSAGE", video_response(200));
  e->mcvideo_alert(false);
  McpttInfo still;
  still.alert = true;
  answer("MESSAGE", video_response(403, still));
  check(mvea(*e) == "MVEA 3: emergency-alert-initiated",
        "TS 24.281 11.2.1.2 p4 1): a refusal with <alert-ind> true in MVEA 4: MVEA 3: emergency-alert-initiated");
}

//------------------------------------------------------------------------------
// The cancellation of another user's alert (<originated-by>, clause 11.2.1.2 p2 4) c)) with the group's in-progress
// emergency state (p2 5)): steps 7) of p2 and 1), 2) of p3 and p4 apply to a request without <originated-by>; step 3)
// of p3 applies.
void test_third_party_alert_cancel() {
  auto c = video_client();
  c->mcvideo_alert(true);
  answer("MESSAGE", video_response(200));
  c->mcvideo_alerts_[bob] = {{"group", group}};
  c->mcvideo_set_group_state(S::mveg, group, 2);
  c->mcvideo_set_group_state(S::mvegc, group, 3);
  c->mcvideo_alert(false, bob, {}, true);
  check(sent_info("MESSAGE").originated_by == bob && sent_info("MESSAGE").emergency == false &&
            mvea(*c) == "MVEA 3: emergency-alert-initiated",
        "TS 24.281 11.2.1.2 p2 7): a cancellation with <originated-by>: the user's own MVEA 3 stays");
  answer("MESSAGE", video_response(200));
  check(c->mcvideo_message(receipt(false, false)).status_code == 200, "TS 24.281 11.2.1.2 p3: the receipt answered");
  check(mvea(*c) == "MVEA 3: emergency-alert-initiated" && c->mcvideo_emergency_state_,
        "TS 24.281 11.2.1.2 p3 1): the receipt of a cancellation sent with <originated-by>: no MVEA 1, the MCVideo "
        "emergency state kept");
  check(mvegc(*c) == "MVEGC 1: emergency-gc-capable", "TS 24.281 11.2.1.2 p3 3)a): <emergency-ind> false: MVEGC 1");
  check(mveg(*c) == "MVEG 1: no-emergency", "TS 24.281 11.2.1.2 p3 3)b): <emergency-ind> false: MVEG 1");
  check(!c->mcvideo_alerts_.contains(bob), "the receipt of bob's alert cancellation: bob's alert no longer shown");

  // A refusal without <alert-ind> while the user's own cancellation is pending (MVEA 4): no change.
  auto d = video_client();
  d->mcvideo_alert(true);
  answer("MESSAGE", video_response(200));
  d->mcvideo_set_group_alert_state(4);
  d->mcvideo_alert(false, bob);
  answer("MESSAGE", video_response(403));
  check(mvea(*d) == "MVEA 4: Emergency-alert-cancel-pending",
        "TS 24.281 11.2.1.2 p4 2): a refusal of a request sent with <originated-by>: MVEA 4 stays (no MVEA 3)");
  McpttInfo still;
  still.alert = true;
  d->mcvideo_alert(false, bob);
  answer("MESSAGE", video_response(403, still));
  check(mvea(*d) == "MVEA 4: Emergency-alert-cancel-pending",
        "TS 24.281 11.2.1.2 p4 1): a refusal with <alert-ind> true of a request sent with <originated-by>: MVEA 4 "
        "stays");
}

void test_emergency_notification() {
  // Another user cancels this user's alert (<originated-by> this user).
  auto c = video_client();
  c->mcvideo_alert(true);
  answer("MESSAGE", video_response(200));
  c->mcvideo_set_group_state(S::mveg, group, 2);
  c->mcvideo_set_group_state(S::mvegc, group, 3);
  McpttInfo info;
  info.calling_group = group;
  info.calling_user = carol;
  info.alert = false;
  info.originated_by = me;
  info.emergency = false;
  c->mcvideo_message(video_request("MESSAGE", info));
  check(mvea(*c) == "MVEA 1: no-alert", "TS 24.281 11.2.1.3 p1 2)b): <originated-by> this user's MCVideo ID: MVEA 1");
  check(mveg(*c) == "MVEG 1: no-emergency", "TS 24.281 11.2.1.3 p1 2)c)i): MVEG 1: no-emergency");
  check(mvegc(*c) == "MVEGC 1: emergency-gc-capable", "TS 24.281 11.2.1.3 p1 2)c)ii): MVEGC 1: emergency-gc-capable");

  // Another user's alert, then its cancellation: no longer among the alerts shown (mcvideo_alerts), by its
  // <originated-by> (2) a) ii) A)) or, without one, its <mcvideo-calling-user-id> (2) a) ii) B)).
  auto n = video_client();
  McpttInfo raised;
  raised.calling_group = group;
  raised.calling_user = bob;
  raised.alert = true;
  n->mcvideo_message(video_request("MESSAGE", raised));
  raised.calling_user = carol;
  n->mcvideo_message(video_request("MESSAGE", raised));
  check(n->mcvideo_alerts_.contains(bob) && n->mcvideo_alerts_.contains(carol),
        "TS 24.281 11.2.1.3 p1 1)b): the alerts of bob and carol notified, by their originators");
  McpttInfo cancelled;
  cancelled.calling_group = group;
  cancelled.calling_user = carol;
  cancelled.alert = false;
  cancelled.originated_by = bob;
  n->mcvideo_message(video_request("MESSAGE", cancelled));
  check(!n->mcvideo_alerts_.contains(bob) && n->mcvideo_alerts_.contains(carol),
        "TS 24.281 11.2.1.3 p1 2)a)ii)A): bob's alert cancelled by carol (<originated-by> bob): bob's no longer shown");
  cancelled.originated_by.clear();
  n->mcvideo_message(video_request("MESSAGE", cancelled));
  n->mcvideo_status();
  check(n->mcvideo_alerts_.empty() && n->status_["mcvideo_alerts"].empty(),
        "TS 24.281 11.2.1.3 p1 2)a)ii)B): carol's alert cancelled, no <originated-by> (<mcvideo-calling-user-id> "
        "carol): no alert shown (mcvideo_alerts)");

  // The group in an emergency, then not; in imminent peril, then not (no call of this client on the group).
  auto d = video_client();
  McpttInfo emergency;
  emergency.calling_group = group;
  emergency.calling_user = bob;
  emergency.emergency = true;
  d->mcvideo_message(video_request("MESSAGE", emergency));
  check(mveg(*d) == "MVEG 2: in-progress", "TS 24.281 11.2.1.3 p1 3)b): <emergency-ind> true: MVEG 2: in-progress");
  d->mcvideo_set_group_state(S::mvegc, group, 3);
  emergency.emergency = false;
  d->mcvideo_message(video_request("MESSAGE", emergency));
  check(mveg(*d) == "MVEG 1: no-emergency", "TS 24.281 11.2.1.3 p1 4)b): <emergency-ind> false: MVEG 1");
  check(mvegc(*d) == "MVEGC 1: emergency-gc-capable", "TS 24.281 11.2.1.3 p1 4)c): <emergency-ind> false: MVEGC 1");
  McpttInfo imminent;
  imminent.calling_group = group;
  imminent.calling_user = bob;
  imminent.imminent_peril = true;
  d->mcvideo_message(video_request("MESSAGE", imminent));
  check(!d->mcvideo_call_ && mvig(*d) == "MVIG 2: in-progress",
        "TS 24.281 11.2.1.3 p1 5)b): <imminentperil-ind> true, no call on the group: MVIG 2: in-progress");
  d->mcvideo_set_group_state(S::mvigc, group, 3);
  imminent.imminent_peril = false;
  d->mcvideo_message(video_request("MESSAGE", imminent));
  check(mvig(*d) == "MVIG 1: no-imminent-peril", "TS 24.281 11.2.1.3 p1 6)b): <imminentperil-ind> false: MVIG 1");
  check(mvigc(*d) == "MVIGC 1: imminent-peril-gc-capable", "TS 24.281 11.2.1.3 p1 6)c): MVIGC 1");
}

//==============================================================================
// The ad hoc group emergency alert (clause 12.1A.1)
//==============================================================================

// A receipt ([received]) or a notification of an ad hoc group emergency alert.
mcx::SipMessage adhoc_alert_message(bool alert, bool received, const std::string &originated_by = {}) {
  McpttInfo info;
  info.request_uri = me;
  info.calling_group = adhoc_group;
  info.calling_user = carol;
  info.adhoc_alert = alert;
  if (received) {
    info.adhoc_alert_received = true;
    info.client_id = client_id;
  }
  info.originated_by = originated_by;
  return video_request("MESSAGE", info);
}

void test_adhoc_alert() {
  McpttInfo assigned;
  assigned.calling_group = adhoc_group;
  auto c = video_client();
  c->mcvideo_adhoc_alert("role=medic");
  answer("MESSAGE", video_response(200, assigned));
  check(c->mcvideo_ah_mea_ == 3,
        "TS 24.281 12.1A.1.1 p5: the 2xx in AH-MEA 2: AH-MEA 3: adhoc-emergency-alert-initiated");
  auto d = video_client();
  d->mcvideo_adhoc_alert("role=medic");
  answer("MESSAGE", video_response(403));
  check(d->mcvideo_ah_mea_ == 1, "TS 24.281 12.1A.1.1 p6: a refusal: AH-MEA 1: no-adhoc-alert");

  c->mcvideo_set_emergency_state(true, "test");
  c->mcvideo_adhoc_alert("cancel");
  check(c->mcvideo_ah_mea_ == 4, "TS 24.281 12.1A.1.2 p4 4)f): the cancellation: AH-MEA 4");
  check(sent_info("MESSAGE").originated_by.empty() && c->mcvideo_ah_mea_ == 4,
        "TS 24.281 12.1A.1.2 p4 6): no <originated-by>: AH-MEA 4: adhoc-emergency-alert-cancel-pending");
  answer("MESSAGE", video_response(200));
  c->mcvideo_message(adhoc_alert_message(true, true));
  check(c->mcvideo_ah_mea_ == 3, "TS 24.281 12.1A.1.2 p5 2): the receipt with <adhoc-alert-ind> true in AH-MEA 4: 3");
  c->mcvideo_adhoc_alert("cancel");
  c->mcvideo_message(adhoc_alert_message(false, true));
  check(c->mcvideo_ah_mea_ == 1, "TS 24.281 12.1A.1.2 p5 1)a): the receipt with <adhoc-alert-ind> false: AH-MEA 1");
  check(!c->mcvideo_emergency_state_, "TS 24.281 12.1A.1.2 p5 1)b): the MCVideo emergency state cleared");

  // Refused cancellations.
  auto e = video_client();
  e->mcvideo_adhoc_alert("role=medic");
  answer("MESSAGE", video_response(200, assigned));
  e->mcvideo_adhoc_alert("cancel");
  McpttInfo still;
  still.adhoc_alert = true;
  answer("MESSAGE", video_response(403, still));
  check(e->mcvideo_ah_mea_ == 3, "TS 24.281 12.1A.1.2 p6 1): a refusal with <adhoc-alert-ind> true in AH-MEA 4: 3");
  e->mcvideo_adhoc_alert("cancel");
  answer("MESSAGE", video_response(403));
  check(e->mcvideo_ah_mea_ == 3, "TS 24.281 12.1A.1.2 p6 2): a refusal without <adhoc-alert-ind> in AH-MEA 4: 3");

  // Another user cancels this user's ad hoc alert.
  e->mcvideo_message(adhoc_alert_message(false, false, me));
  check(e->mcvideo_ah_mea_ == 1, "TS 24.281 12.1A.1.3 p1 2)b): <originated-by> this user's MCVideo ID: AH-MEA 1");
}

//==============================================================================
// Emergency and imminent peril ad hoc group calls (clauses 6.2.8.1.19 to 6.2.8.1.25, 22.2.2.1.2)
//==============================================================================

std::string adhoc(const mcx::Client &c, const std::string &of, const char *which) {
  return c.mcvideo_adhoc_groups_.contains(of) ? c.mcvideo_adhoc_groups_[of].value(which, std::string{}) : std::string{};
}

void test_adhoc_priority_call() {
  auto c = video_client();
  c->mcvideo_adhoc_call({bob, carol}, {}, "emergency");
  check(c->mcvideo_emergency_state_, "TS 24.281 6.2.8.1.19 p2 1): the MCVideo emergency state set");
  check(adhoc(*c, "", "emergency_call") == "MVEAGC 2: emergency-call-requested",
        "TS 24.281 6.2.8.1.19 p2 3): MVEAGC 2");
  check(adhoc(*c, "", "emergency") == "MVEAG 4: confirm-pending",
        "TS 24.281 6.2.8.1.19 p2 4): MVEAG 4: confirm-pending");
  McpttInfo assigned;
  assigned.calling_group = adhoc_group;
  answer("INVITE", video_response(200, assigned));
  check(adhoc(*c, adhoc_group, "emergency") == "MVEAG 2: in-progress", "TS 24.281 22.2.2.1.1 p3 6) -> 6.2.8.1.20 p2 1)a): on the 2xx, MVEAG 2");
  check(adhoc(*c, adhoc_group, "emergency_call") == "MVEAGC 3: emergency-call-granted",
        "TS 24.281 6.2.8.1.20 p2 1)b): MVEAGC 3: emergency-call-granted");
  check(adhoc(*c, adhoc_group, "imminent_call") == "MVIAGC 1: imminent-peril-gc-capable" &&
            adhoc(*c, adhoc_group, "imminent") == "MVIAG 1: no-imminent-peril",
        "TS 24.281 6.2.8.1.20 p2 1)c): MVIAGC 1 and MVIAG 1");

  // A refusal of a re-join (the ad hoc group named).
  auto d = video_client();
  d->mcvideo_rejoin_group_ = adhoc_group;
  d->mcvideo_adhoc_call({}, {}, "emergency", "sip:session@mcx.test");
  answer("INVITE", video_response(486));
  check(adhoc(*d, adhoc_group, "emergency_call") == "MVEAGC 1: emergency-gc-capable" &&
            d->status_.value("mcvideo_adhoc_priority_state", std::string{}) == "MVEAGC 1: emergency-gc-capable",
        "TS 24.281 22.2.2.1.1 p4 2) -> 6.2.8.1.21 p2 1)a): a refusal: MVEAGC 1: emergency-gc-capable");
  check(adhoc(*d, adhoc_group, "emergency") == "MVEAG 1: no-emergency",
        "TS 24.281 6.2.8.1.21 p2 1)b): MVEAG confirm-pending (annex G.14 MVEAG 4) -> MVEAG 1: no-emergency");

  auto e = video_client();
  e->mcvideo_adhoc_call({bob}, {}, "imminent");
  check(adhoc(*e, "", "imminent_call") == "MVIAGC 2: imminent-peril-call-requested",
        "TS 24.281 6.2.8.1.23 p2 1)b): MVIAGC 2: imminent-peril-call-requested");
  check(adhoc(*e, "", "imminent") == "MVIAG 4: confirm-pending",
        "TS 24.281 6.2.8.1.23 p2 1)c): MVIAG 4: confirm-pending");

  // Released while being established.
  auto f = video_client();
  f->mcvideo_rejoin_group_ = adhoc_group;
  f->mcvideo_adhoc_call({}, {}, "emergency", "sip:session@mcx.test");
  check(adhoc(*f, adhoc_group, "emergency") == "MVEAG 4: confirm-pending", "TS 24.281 6.2.8.1.19 p2 4): (a re-join)");
  f->mcvideo_hangup_command();
  check(adhoc(*f, adhoc_group, "emergency_call") == "MVEAGC 1: emergency-gc-capable",
        "TS 24.281 6.2.8.1.25 p2 1)a): released: MVEAGC 1: emergency-gc-capable");
  check(adhoc(*f, adhoc_group, "emergency") == "MVEAG 1: no-emergency",
        "TS 24.281 6.2.8.1.25 p2 1)b): MVEAG confirm-pending (annex G.14 MVEAG 4) -> MVEAG 1: no-emergency");
  auto g = video_client();
  g->mcvideo_rejoin_group_ = adhoc_group;
  g->mcvideo_adhoc_call({}, {}, "imminent", "sip:session@mcx.test");
  g->mcvideo_hangup_command();
  check(adhoc(*g, adhoc_group, "imminent_call") == "MVIAGC 1: imminent-peril-gc-capable",
        "TS 24.281 6.2.8.1.25 p2 2)a): released: MVIAGC 1: imminent-peril-gc-capable");
  check(adhoc(*g, adhoc_group, "imminent") == "MVIAG 1: no-imminent-peril",
        "TS 24.281 6.2.8.1.25 p2 2)b): MVIAG confirm-pending (annex G.17 MVIAG 4) -> MVIAG 1: no-imminent-peril");

  // An invitation to an emergency or imminent peril ad hoc group call (clause 22.2.2.1.2).
  auto h = video_client();
  in_call(*h, "adhoc", adhoc_group);
  h->mcvideo_adhoc_states(adhoc_group)["imminent"] = "MVIAG 2: in-progress";
  h->mcvideo_adhoc_states(adhoc_group)["imminent_call"] = "MVIAGC 3: imminent-peril-call-granted";
  McpttInfo info;
  info.adhoc_emergency = true;
  h->mcvideo_note_priority(info);
  check(adhoc(*h, adhoc_group, "emergency") == "MVEAG 2: in-progress", "TS 24.281 22.2.2.1.2 p3 4)b): MVEAG 2");
  check(adhoc(*h, adhoc_group, "imminent_call") == "MVIAGC 1: imminent-peril-gc-capable" &&
            adhoc(*h, adhoc_group, "imminent") == "MVIAG 1: no-imminent-peril",
        "TS 24.281 22.2.2.1.2 p3 4)c): MVIAGC 1 and MVIAG 1");
  auto k = video_client();
  in_call(*k, "adhoc", adhoc_group);
  McpttInfo imminent;
  imminent.imminent_peril = true;
  k->mcvideo_note_priority(imminent);
  check(adhoc(*k, adhoc_group, "imminent") == "MVIAG 2: in-progress", "TS 24.281 22.2.2.1.2 p3 5)b): MVIAG 2");
}


//==============================================================================
// The emergency alert's location information (TS 24.281 clause 6.2.9.1)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.281 clause 11.2.1.1 p4 (the emergency alert MESSAGE): "5) shall include an
// application/vnd.3gpp.mcvideo-location-info+xml MIME body as specified in clause F.3 with a <Report> element included
// in the <location-info> root element; 6) shall include in the <Report> element the specific location information
// configured for the MCVideo emergency alert location trigger". Clause 6.2.8.1.1 p3 2) b) (the emergency group call
// INVITE with the alert): "perform the procedures specified in clause 6.2.9.1 for the MCVideo emergency alert
// trigger"; clause 6.2.9.1 p2: "2) shall include in the <Report> element the specific location information configured
// for the specified location trigger"; clause 12.1A.1.1 p4 5) (the ad hoc group emergency alert): the location
// information of clause 6.2.9.1. The emergency location information configured is the <EmergencyLocationInformation>
// of the location reporting configuration (annex F.3.3, clause 18.3.2). Suite S.21.4 step 3 and S.21.5 step 2:
// <EmergencyLocationInformation><ServingEcgi/>, the UE on a known cell. Without a configuration, the Emergency
// <Report> with the <CurrentCoordinate> of the emergency location (as before).
void test_emergency_alert_location_information() {
  const auto location_text = [](const char *method) {
    const auto *sent = mcx::fake_sip::last(method);
    std::string text;
    if (!sent) return text;
    // An INVITE's parts as the client gave them; a MESSAGE's body as sent (multipart/mixed with several parts).
    for (const auto &part : sent->parts.empty() ? mcx::parse_body_parts(sent->content_type, sent->body) : sent->parts)
      if (part.content_type == mcx::mcvideo_service.location_mime) text += part.body;
    return text;
  };
  const std::string cell = "001010" + std::string(27, '0') + "1"; // MCC 001, MNC 01, cell 1
  enum class Configured { serving_ecgi, coordinate, none };
  for (const auto configured : {Configured::serving_ecgi, Configured::coordinate, Configured::none}) {
    const auto client = [&] {
      auto c = video_client();
      const auto now = mcx::monotonic_ms();
      c->mcvideo_location_.radio(mcx::location::Dimension::Cell, cell, now);
      c->mcvideo_location_.position(mcx::location::Point::at(45.0, 10.0), now);
      if (configured != Configured::none) {
        unsigned next = 0;
        const mcx::Json emergency = configured == Configured::serving_ecgi
                                        ? mcx::Json{{"serving_ecgi", true}, {"minimum_interval", 10}}
                                        : mcx::Json{{"coordinate", true}, {"minimum_interval", 10}};
        c->mcvideo_location_.configure(
            mcx::location::configuration_from_json(
                {{"non_emergency", {{"coordinate", true}, {"serving_ecgi", true}, {"minimum_interval", 10}}},
                 {"emergency", emergency},
                 {"triggers", {{{"id", "periodic"}, {"periodic", 60}}}}},
                [&] { return "generated-" + std::to_string(++next); }),
            now);
      }
      return c;
    };
    // [labels]: the Emergency <Report>; with <ServingEcgi/>; with <GeographicalCoordinate/>; without a configuration.
    const auto verify = [&](const std::string &body, const std::array<const char *, 4> &labels) {
      check(body.find("ReportType=\"Emergency\"") != std::string::npos, labels[0]);
      const bool ecgi = body.find("CurrentServingEcgi") != std::string::npos,
                 coordinate = body.find("CurrentCoordinate") != std::string::npos;
      if (configured == Configured::serving_ecgi)
        check(ecgi && !coordinate, labels[1]);
      else if (configured == Configured::coordinate)
        check(coordinate && !ecgi, labels[2]);
      else
        check(coordinate && !ecgi, labels[3]);
    };

    auto c = client();
    c->mcvideo_alert(true);
    verify(location_text("MESSAGE"),
           {"TS 24.281 11.2.1.1 p4 5): the emergency alert MESSAGE's mcvideo-location-info <Report> with ReportType "
            "\"Emergency\"",
            "TS 24.281 11.2.1.1 p4 6): <EmergencyLocationInformation><ServingEcgi/> configured: the emergency alert "
            "MESSAGE's <Report> carries <CurrentServingEcgi>, no <CurrentCoordinate>",
            "TS 24.281 11.2.1.1 p4 6): <EmergencyLocationInformation><GeographicalCoordinate/> configured: the "
            "emergency alert MESSAGE's <Report> carries <CurrentCoordinate>, no <CurrentServingEcgi>",
            "TS 24.281 11.2.1.1 p4 6): no location reporting configuration: the emergency alert MESSAGE's <Report> "
            "carries the <CurrentCoordinate> of the emergency location"});

    auto d = client();
    d->mcvideo_group_call(false, {}, "emergency", {}, true);
    check(mvea(*d) == "MVEA 2: emergency-alert-confirm-pending",
          "TS 24.281 6.2.8.1.1 p3 2)a): the emergency group call INVITE carries the alert (MVEA 2)");
    verify(location_text("INVITE"),
           {"TS 24.281 6.2.9.1 p2 1): the emergency group call INVITE's (6.2.8.1.1 p3 2)b)) mcvideo-location-info "
            "<Report> with ReportType \"Emergency\"",
            "TS 24.281 6.2.9.1 p2 2): <EmergencyLocationInformation><ServingEcgi/> configured: the emergency group call "
            "INVITE's <Report> carries <CurrentServingEcgi>, no <CurrentCoordinate>",
            "TS 24.281 6.2.9.1 p2 2): <EmergencyLocationInformation><GeographicalCoordinate/> configured: the "
            "emergency group call INVITE's <Report> carries <CurrentCoordinate>, no <CurrentServingEcgi>",
            "TS 24.281 6.2.9.1 p2 2): no location reporting configuration: the emergency group call INVITE's "
            "<Report> carries the <CurrentCoordinate> of the emergency location"});

    auto e = client();
    e->mcvideo_adhoc_alert("all");
    verify(location_text("MESSAGE"),
           {"TS 24.281 12.1A.1.1 p4 5): the ad hoc group emergency alert MESSAGE's mcvideo-location-info <Report> "
            "with ReportType \"Emergency\"",
            "TS 24.281 12.1A.1.1 p4 5): <EmergencyLocationInformation><ServingEcgi/> configured: the ad hoc group "
            "emergency alert's <Report> carries <CurrentServingEcgi>, no <CurrentCoordinate> (clause 6.2.9.1)",
            "TS 24.281 12.1A.1.1 p4 5): <EmergencyLocationInformation><GeographicalCoordinate/> configured: the ad "
            "hoc group emergency alert's <Report> carries <CurrentCoordinate>, no <CurrentServingEcgi>",
            "TS 24.281 12.1A.1.1 p4 5): no location reporting configuration: the ad hoc group emergency alert's "
            "<Report> carries the <CurrentCoordinate> of the emergency location"});
  }
}

} // namespace

int main() {
  GmsStandIn stand_in;
  gms = &stand_in;
  test_emergency_group_call();
  test_imminent_group_call_and_resource_priority();
  test_group_info_imminent_to_emergency();
  test_release_while_requested();
  test_emergency_private_call();
  test_private_cancel();
  test_private_invited();
  test_group_invited("prearranged", group, "TS 24.281 9.2.1.2.1.2 p3 4)", "TS 24.281 9.2.1.2.1.6 p2 ");
  test_group_invited("chat", chat, "TS 24.281 9.2.2.2.1.6 p3 3)", "TS 24.281 9.2.2.2.1.2 p2 ");
  test_prearranged_invited_imminent();
  test_group_upgrade_answered("prearranged", group, "TS 24.281 9.2.1.2.1.3 p3 2)");
  test_group_upgrade_answered("chat", chat, "TS 24.281 9.2.2.2.1.4 p3 2)");
  test_group_cancel();
  test_imminent_cancel_in_call();
  test_imminent_cancel_out_of_call();
  test_emergency_alert();
  test_third_party_alert_cancel();
  test_emergency_notification();
  test_adhoc_alert();
  test_adhoc_priority_call();
  test_emergency_alert_location_information();
  return harness::finish("mcvideo_states");
}
