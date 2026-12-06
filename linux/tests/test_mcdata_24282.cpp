//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCData client (TS 24.282) behaviour that a capture alone does not pin down, driven in-process
// (tests/client_harness.hpp). First: the KMS Redirect Response to the INVITE of a one-to-one MCData communication over
// the media plane (TS 24.282 clauses 9.2.4.2.4 3), 9.2.3.2.4 3)d) with TS 33.180 clause 5.2.8.2.5). The engine ends
// the dialog of a failed INVITE before the response reaches its handler (RFC 3261 13.2.2.3; openmcx-server
// SipEngine: terminate(), then dispatch_response()), so the handler must not depend on what the dialog's end clears.
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19), IETF RFC 3261.

#include "client_harness.hpp"

#include "mcx/key_documents.hpp"
#include "mcx/keying.hpp"
#include "mcx/mcdata.hpp"
#include "mcx/msrp.hpp"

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

namespace {

using harness::check;
using mcx::Client;
using mcx::SipResponse;

const std::string alice = "sip:alice.mcdata@mcx.test", bob = "sip:bob.mcdata@mcx.test", psi = "sip:mcdata@mcx.test",
                  group = "sip:operations@mcx.test";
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
// Helper: run what the client scheduled for its run loop.
void drain(Client &c) {
  for (int round = 0; round < 8 && !c.pending_.empty(); ++round) {
    auto tasks = std::move(c.pending_);
    c.pending_.clear();
    for (auto &task : tasks) task();
  }
}

//------------------------------------------------------------------------------
// Helper: a client with MCData and protected payloads (one-to-one payloads under a PCK, TS 24.282 clause 6.6.3.2), its
// MCData key management client provisioned by its own procedure (TS 33.180 clause 5.3.3, Client::provision_keys),
// authorised for MCData.
std::unique_ptr<Client> protected_data_client(KmsStandIn &kms) {
  auto c = harness::client([&kms](mcx::Json &cfg) {
    cfg["mcdata"] = {{"user_id", alice}, {"service_uri", psi}, {"group_id", group}, {"protect_payload", true}};
    cfg["server_address"] = "127.0.0.1";
    cfg["tls"]["ca_file"] = kms.ca_file;
    cfg["address_map"] = kms.address_map();
    cfg["security"] = kms.security();
  });
  c->authorized_ = c->registered_ = c->mcdata_authorized_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  c->token_ = "sip:alice.mcptt@mcx.test";
  c->provision_keys();
  return c;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 9.2.4.2.4 3) (a one-to-one SDS session; clause 9.2.3.2.4 3)d) for a standalone SDS over the media
// plane): on a SIP 488 with a KMS Redirect Response the client "shall follow the procedures in 3GPP TS 33.180 clause
// 5.2.8.2.5"; TS 33.180 5.2.8.2.5: the initiator selects a receiver KMS among those listed and "shall send a new
// MIKEY message using the selected KMSs". The 488 ends the INVITE's dialog first (the engine's order), and the new
// INVITE must still follow, to the same user, keyed to the KMS the KRR selected.
void test_krr_after_dialog_end(KmsStandIn &kms) {
  auto c = protected_data_client(kms);
  c->mcdata_open_session(bob, false, "normal", false);
  const auto *invite = mcx::fake_sip::last("INVITE");
  check(invite && invite->handler, "the SDS session's INVITE sent");
  if (!invite || !invite->handler) return;
  const auto dialog = invite->dialog;
  auto handler = invite->handler;
  const auto before = mcx::fake_sip::count("INVITE");

  // The KRR of the MCData server for the MIKEY message to bob (its receiver KMS another one), listing the home KMS.
  mcx::keying::KmsRedirect krr;
  krr.creator = psi;
  krr.initiator = alice;
  krr.initiator_kms = kms_uri;
  krr.receiver = bob;
  krr.receiver_kms = "https://kms2.test:8443";
  krr.initiator_list = {kms_uri};
  krr.receiver_list = {kms_uri};
  SipResponse refused;
  refused.status_code = 488;
  refused.content_type = mcx::keying::krr_mime;
  refused.body = mcx::keying::krr_xml(krr, ntp_now());

  // The engine: the dialog ends (RFC 3261 13.2.2.3), then the response reaches the INVITE's handler.
  c->mcdata_media_dialog_ = dialog;
  c->call_state(dialog, mcx::SipCallState::disconnected, 488);
  handler(refused);
  drain(*c);

  const auto record = c->status_.value("mcdata_last_krr", mcx::Json::object());
  check(record.value("result", "") == "new MIKEY message",
        "TS 33.180 5.2.8.2.5 (TS 24.282 9.2.4.2.4 3)): the KRR taken after the dialog's end (a new MIKEY message)");
  check(record.value("target", "") == bob && record.value("selected_receiver_kms", "") == kms_uri,
        "TS 33.180 5.2.8.2.5 2.: the receiver KMS selected among the listed ones, for the INVITE's target");
  const auto *again = mcx::fake_sip::last("INVITE");
  check(mcx::fake_sip::count("INVITE") == before + 1 && again && again->dialog != dialog,
        "TS 33.180 5.2.8.2.5: a new INVITE sent with a new MIKEY message after the KRR");
  check(c->status_.value("mcdata_pck_kms", mcx::Json::object()).value("source", "") == "kms-redirect" &&
            c->status_.value("mcdata_pck_kms", mcx::Json::object()).value("kms_uri", "") == kms_uri,
        "TS 33.180 5.2.8.2.5: the new MIKEY message keyed to the selected receiver KMS");
}


//------------------------------------------------------------------------------
// Helper: poll the client's MSRP endpoint and the peer's until the condition holds (at most about 3 s).
template <class Condition> bool pump(Client &c, mcx::msrp::Endpoint &peer, Condition condition) {
  for (int round = 0; round < 300; ++round) {
    if (c.mcdata_media_) c.mcdata_media_->poll();
    peer.poll();
    if (condition()) return true;
    ::poll(nullptr, 0, 10);
  }
  return false;
}

//------------------------------------------------------------------------------
// Helper: the Conversation ID of the SDS SIGNALLING PAYLOAD of a received MSRP SEND.
mcx::mcdata::Uuid conversation_of(const mcx::msrp::Message &message) {
  const auto parts = message.parts();
  const auto found = parts.find(std::string(mcx::mcdata::signalling_mime));
  if (found == parts.end()) throw std::runtime_error("no SDS SIGNALLING PAYLOAD in the SEND");
  return mcx::mcdata::decode_sds_signalling(found->second).conversation;
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.2.1 2), 3) and clause 15.2.9 (table 15.2.9-1: the Conversation ID "contains a number uniquely
// identifying the conversation", a UUID of RFC 9562), with TS 24.582 clause 6.1.2.4 (an SDS message in an SDS
// session): in a session this client did not start (terminating side), an SDS it sends carries
//   - a new Conversation ID when no SDS was received in the session (6.2.2.1 2)): not the nil UUID (the fault seen on
//     the emulator, 6.1.10, 6.1.12, D.12.2), and not the conversation of an earlier session this client started;
//   - the Conversation ID of the session's conversation once an SDS was received in it (6.2.2.1 3)).
void test_terminating_session_conversation(KmsStandIn &) {
  const std::pair<bool, bool> variants[] = {{false, false}, {true, false}, {true, true}}; // earlier session, bob first
  for (const auto &[earlier_session, peer_first] : variants) {
    auto c = harness::client([](mcx::Json &cfg) {
      cfg["mcdata"] = {{"user_id", alice}, {"service_uri", psi}, {"group_id", group}};
    });
    c->authorized_ = c->registered_ = c->mcdata_authorized_ = true;
    c->expires_ = std::time(nullptr) + 3600;
    // the conversation of an earlier session this client started (media.cpp mcdata_open_session)
    if (earlier_session) c->mcdata_media_conversation_ = mcx::mcdata::random_uuid();
    const auto earlier = c->mcdata_media_conversation_;
    // the invitation to a one-to-one SDS session from bob (TS 24.282 clause 9.2.3.2.4 / 9.2.4.2.4)
    mcx::SipMessage invite;
    mcx::mcdata::Info info;
    info.request_type = "one-to-one-sds-session";
    info.calling_user = bob;
    c->mcdata_media_session_state(invite, info, false);
    c->mcdata_media_peer_ = bob;
    // the MSRP connection: the peer listens, the terminating client connects (TS 24.582 clause 6.1.2.3)
    std::vector<mcx::msrp::Message> got;
    mcx::msrp::Endpoint peer;
    const auto peer_uri = peer.listen("127.0.0.1", {[&got](const mcx::msrp::Message &m) { got.push_back(m); }, {}, {}, {}});
    c->mcdata_media_ = std::make_unique<mcx::msrp::Endpoint>();
    mcx::msrp::Uri local;
    local.host = "127.0.0.1";
    local.port = 9;
    local.session = mcx::msrp::random_ident();
    auto *client = c.get();
    c->mcdata_media_->connect(peer_uri, local,
                              {[client](const mcx::msrp::Message &m) { client->mcdata_media_incoming(m); }, {}, {}, {}});
    check(pump(*c, peer, [&] { return c->mcdata_media_->connected() && peer.connected(); }),
          "the session's MSRP connection established");
    mcx::mcdata::Uuid theirs{};
    if (peer_first) {
      // bob's SDS in the session, its conversation a new one (TS 24.282 clause 6.2.2.1 2))
      mcx::mcdata::SdsSignalling sds;
      sds.date_time = static_cast<std::uint64_t>(std::time(nullptr));
      sds.conversation = theirs = mcx::mcdata::random_uuid();
      sds.message = mcx::mcdata::random_uuid();
      sds.sender = bob;
      const mcx::mcdata::DataPayload payload{{{mcx::mcdata::ContentType::Text, "from bob"}}};
      peer.send_parts({{std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(sds)},
                       {std::string(mcx::mcdata::payload_mime), mcx::mcdata::encode(payload)}});
      pump(*c, peer, [&] { return !c->mcdata_media_received_.empty(); });
      check(!c->mcdata_media_received_.empty(), "bob's SDS received in the session");
    }
    c->mcdata_session_send("from alice", mcx::mcdata::DispositionRequest::None);
    check(pump(*c, peer, [&] { return !got.empty(); }), "the client's SDS sent in the session");
    if (got.empty()) continue;
    const auto sent = conversation_of(got.back());
    check(sent != mcx::mcdata::Uuid{},
          "TS 24.282 15.2.9 (table 15.2.9-1): the Conversation ID of an SDS in a terminated session is not nil");
    if (earlier_session) check(sent != earlier, "TS 24.282 6.2.2.1 2), 3): not the conversation of an earlier session");
    if (peer_first)
      check(sent == theirs, "TS 24.282 6.2.2.1 3): the SDS continues the session's conversation (bob's)");
    // a second SDS of the client stays in the same conversation (6.2.2.1 3))
    c->mcdata_session_send("again", mcx::mcdata::DispositionRequest::None);
    const auto before = got.size();
    check(pump(*c, peer, [&] { return got.size() > before; }) && conversation_of(got.back()) == sent,
          "TS 24.282 6.2.2.1 3): the client's next SDS in the session keeps its conversation");
    // fault 5: a reply in the session carries the InReplyTo message ID (TS 24.582 6.1.1.2.2 p2 1)e), TS 24.282 6.2.2.1 p2 5))
    const auto replied = mcx::mcdata::random_uuid();
    c->mcdata_session_send("a reply", mcx::mcdata::DispositionRequest::None, replied);
    const auto count = got.size();
    if (pump(*c, peer, [&] { return got.size() > count; })) {
      const auto parts = got.back().parts();
      const auto found = parts.find(std::string(mcx::mcdata::signalling_mime));
      check(found != parts.end() && mcx::mcdata::decode_sds_signalling(found->second).in_reply_to == replied,
            "fault 5: TS 24.582 6.1.1.2.2 p2 1)e): the SDS sent in the session in reply carries its InReplyTo message ID");
    } else {
      check(false, "fault 5: the reply in the session sent");
    }
    c->mcdata_media_->close();
    peer.close();
  }
}

//------------------------------------------------------------------------------
// Step 6 package A (suite docs/mcdata/TRIAGE_24282.md): TS 24.282 clause 6.2.2.1 (DATA PAYLOAD) 2) with clause 6.6.3.2:
// "if end-to-end security is required for a one-to-one communication, shall include the Security parameters and
// Payload IE". A one-to-one SDS session whose INVITE brought no PCK this client holds (the peer reused a security
// context the client lost when it restarted: 6.1.10 in mcdata-real-pA-smoke-20261205, the UE's SDS of step 12 in
// clear) has no key to meet it: the SDS is refused, nothing is sent. With the session's PCK the payload is protected
// under it. A group session is not concerned (its GMK, 6.6.3.2 for groups).
void test_one_to_one_session_never_in_clear(KmsStandIn &kms) {
  auto c = protected_data_client(kms);
  mcx::SipMessage invite;
  mcx::mcdata::Info info;
  info.request_type = "one-to-one-sds-session";
  info.calling_user = bob;
  c->mcdata_media_session_state(invite, info, false);
  c->mcdata_media_peer_ = bob;
  std::vector<mcx::msrp::Message> got;
  mcx::msrp::Endpoint peer;
  const auto peer_uri = peer.listen("127.0.0.1", {[&got](const mcx::msrp::Message &m) { got.push_back(m); }, {}, {}, {}});
  c->mcdata_media_ = std::make_unique<mcx::msrp::Endpoint>();
  mcx::msrp::Uri local;
  local.host = "127.0.0.1";
  local.port = 9;
  local.session = mcx::msrp::random_ident();
  c->mcdata_media_->connect(peer_uri, local, {{}, {}, {}, {}});
  check(pump(*c, peer, [&] { return c->mcdata_media_->connected() && peer.connected(); }),
        "the session's MSRP connection established");
  check(!c->mcdata_media_key_, "the one-to-one session holds no PCK (none in the INVITE, none kept with bob)");
  bool refused = false;
  try {
    c->mcdata_session_send("secret", mcx::mcdata::DispositionRequest::Delivery);
  } catch (const std::exception &) {
    refused = true;
  }
  pump(*c, peer, [&] { return !got.empty(); });
  check(refused && got.empty(),
        "TS 24.282 6.2.2.1 p3/2): end-to-end security required and no PCK: the one-to-one SDS is not sent in clear");
  // the session's PCK (as one taken from the INVITE's MIKEY): the payload goes protected under it
  c->mcdata_media_key_ = c->mcdata_pck_for(bob).first;
  c->mcdata_session_send("secret", mcx::mcdata::DispositionRequest::Delivery);
  check(pump(*c, peer, [&] { return !got.empty(); }), "the SDS sent once the session holds its PCK");
  if (!got.empty()) {
    const auto parts = got.back().parts();
    const auto payload = parts.find(std::string(mcx::mcdata::payload_mime));
    check(payload != parts.end() && payload->second.find("secret") == std::string::npos,
          "TS 24.282 6.2.2.1 p3/2): the DATA PAYLOAD protected under the session's PCK (no clear text)");
  }
  c->mcdata_media_->close();
  peer.close();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.2.1 7)a): an SDS for an application carries its Application ID IE; in an SDS session (TS 24.582
// clause 6.1.2.4) as well ("sds-session send app=<n>", the bench peer of suite D.3.9 step 5).
void test_session_sds_for_an_application(KmsStandIn &) {
  auto c = harness::client([](mcx::Json &cfg) {
    cfg["mcdata"] = {{"user_id", alice}, {"service_uri", psi}, {"group_id", group}};
  });
  c->authorized_ = c->registered_ = c->mcdata_authorized_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  mcx::SipMessage invite;
  mcx::mcdata::Info info;
  info.request_type = "one-to-one-sds-session";
  info.calling_user = bob;
  c->mcdata_media_session_state(invite, info, false);
  c->mcdata_media_peer_ = bob;
  std::vector<mcx::msrp::Message> got;
  mcx::msrp::Endpoint peer;
  const auto peer_uri = peer.listen("127.0.0.1", {[&got](const mcx::msrp::Message &m) { got.push_back(m); }, {}, {}, {}});
  c->mcdata_media_ = std::make_unique<mcx::msrp::Endpoint>();
  mcx::msrp::Uri local;
  local.host = "127.0.0.1";
  local.port = 9;
  local.session = mcx::msrp::random_ident();
  c->mcdata_media_->connect(peer_uri, local, {{}, {}, {}, {}});
  pump(*c, peer, [&] { return c->mcdata_media_->connected() && peer.connected(); });
  c->mcdata_command("sds-session send app=7 delivery for the application");
  check(pump(*c, peer, [&] { return !got.empty(); }), "the session SDS for an application sent");
  if (!got.empty()) {
    const auto parts = got.back().parts();
    const auto found = parts.find(std::string(mcx::mcdata::signalling_mime));
    const auto sds = mcx::mcdata::decode_sds_signalling(found->second);
    check(sds.application_id == std::uint8_t{7} && sds.disposition == mcx::mcdata::DispositionRequest::Delivery,
          "TS 24.282 6.2.2.1 p2/7)a): the Application ID IE of the SDS in the session");
  }
  c->mcdata_media_->close();
  peer.close();
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.2.3 p2 7): a file for an application sent over the media plane: the INVITE's FD SIGNALLING
// PAYLOAD carries a) the Application ID IE (15.2.7) or b) the Extended application ID IE (15.2.24: the content type
// octet, URI 0x02, and the data); 3), 5): a reply continues the received message's conversation, InReplyTo it.
void test_fd_media_for_an_application(KmsStandIn &) {
  auto c = harness::client([](mcx::Json &cfg) {
    cfg["mcdata"] = {{"user_id", alice}, {"service_uri", psi}, {"group_id", group}};
  });
  c->authorized_ = c->registered_ = c->mcdata_authorized_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  const std::string path = "/tmp/openmcx-test-fd-app.txt";
  if (FILE *f = std::fopen(path.c_str(), "w")) {
    std::fputs("file for an application", f);
    std::fclose(f);
  }
  const auto signalling = [](const mcx::fake_sip::Sent *invite) {
    for (const auto &part : invite->parts)
      if (part.content_type == mcx::mcdata::signalling_mime) return mcx::mcdata::decode_fd_signalling(part.body);
    throw std::runtime_error("no FD SIGNALLING PAYLOAD in the INVITE");
  };
  c->mcdata_command("fd-media app=7 completed " + bob + " " + path);
  const auto *invite = mcx::fake_sip::last("INVITE");
  check(invite != nullptr, "the FD INVITE sent (Application ID)");
  if (invite) {
    const auto sig = signalling(invite);
    check(sig.application_id == std::uint8_t{7} && !sig.extended_application_id,
          "TS 24.282 6.2.2.3 p2/7)a): the Application ID IE of the media plane FD");
  }
  c->mcdata_media_close();
  c->mcdata_command("fd-media ext-app=urn:example:app completed " + bob + " " + path);
  invite = mcx::fake_sip::last("INVITE");
  check(invite != nullptr, "the FD INVITE sent (Extended application ID)");
  if (invite) {
    const auto sig = signalling(invite);
    check(!sig.application_id && sig.extended_application_id &&
              *sig.extended_application_id == std::string("\x02urn:example:app"),
          "TS 24.282 6.2.2.3 p2/7)b): the Extended application ID IE (URI content type, the data)");
  }
  c->mcdata_media_close();
  std::remove(path.c_str());
}

//------------------------------------------------------------------------------
// TS 24.282 clause 6.2.2.4 3)a) ("may set the Application ID IE to the stored value"): the FD HTTP TERMINATION of an
// FD for an application names the application; clause 13.2.2.3.2.1.2 3): the server's answer carrying an Application ID
// is delivered to the application; clause 13.2.3.3.2.1 3): a TRANSMISSION STOPPED identifies the transmission by its
// Conversation ID, Message ID and FILE URL together.
void test_fd_termination_for_an_application(KmsStandIn &) {
  auto c = harness::client([](mcx::Json &cfg) {
    cfg["mcdata"] = {{"user_id", alice}, {"service_uri", psi}, {"group_id", group}};
  });
  c->authorized_ = c->registered_ = c->mcdata_authorized_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  const auto conversation = mcx::mcdata::random_uuid(), message = mcx::mcdata::random_uuid();
  const auto id = mcx::mcdata::uuid_text(message);
  const std::string url = "https://content.mcx.test/mcdata/files/abc/file.txt";
  c->mcdata_files_sent_.push_back({{"message_id", id},
                                   {"conversation_id", mcx::mcdata::uuid_text(conversation)},
                                   {"request_type", "one-to-one-fd"},
                                   {"target", bob},
                                   {"file_url", url},
                                   {"application_id", 7},
                                   {"extended_application_id", nullptr}});
  c->mcdata_cancel_file(id, mcx::mcdata::TerminationType::Request, std::nullopt, "");
  const auto *sent = mcx::fake_sip::last("MESSAGE");
  check(sent != nullptr, "the FD HTTP TERMINATION sent");
  if (sent)
    for (const auto &part : sent->parts)
      if (part.content_type == mcx::mcdata::signalling_mime) {
        const auto request = mcx::mcdata::decode_fd_http_termination(part.body);
        check(request.application_id == std::uint8_t{7},
              "TS 24.282 6.2.2.4 3)a): the stored Application ID in the FD HTTP TERMINATION");
      }
  const auto receive = [&](mcx::mcdata::TerminationType type, const std::string &file_url,
                           std::optional<std::uint8_t> application) {
    mcx::mcdata::FdHttpTermination answer;
    answer.conversation = conversation;
    answer.message = message;
    answer.type = type;
    answer.file_url = file_url;
    answer.application_id = application;
    if (type == mcx::mcdata::TerminationType::Response) answer.release = mcx::mcdata::ReleaseResponse::Success;
    mcx::SipMessage request;
    request.method = "MESSAGE";
    request.headers.push_back({"Reason", "SIP;cause=200;text=\"data volume limit\""});
    const mcx::BodyPart body{mcx::mcdata::signalling_mime, mcx::mcdata::encode(answer)};
    const auto response = c->mcdata_fd_termination_received(request, body, mcx::mcdata::Info{});
    check(response.status_code == 200, "TS 24.282 13.2.2.3.2.1.2 1), 2): the 200 (OK)");
    return c->mcdata_file_notifications_.back();
  };
  auto note = receive(mcx::mcdata::TerminationType::Response, url, std::uint8_t{7});
  check(note.value("to", "") == "application",
        "TS 24.282 13.2.2.3.2.1.2 3): the TERMINATION RESPONSE with an Application ID delivered to the application");
  note = receive(mcx::mcdata::TerminationType::Response, url, std::nullopt);
  check(note.value("to", "") == "user", "a TERMINATION RESPONSE without an Application ID is for the user");
  note = receive(mcx::mcdata::TerminationType::TransmissionStopped, url + "-other", std::nullopt);
  check(!note.value("identified", true),
        "TS 24.282 13.2.3.3.2.1 3): a TRANSMISSION STOPPED with another FILE URL identifies no transmission");
  check(c->mcdata_files_sent_.back().value("state", "") != "stopped", "the transmission is not marked stopped");
  note = receive(mcx::mcdata::TerminationType::TransmissionStopped, url, std::nullopt);
  check(note.value("identified", false) && c->mcdata_files_sent_.back().value("state", "") == "stopped" &&
            note.value("reason_text", "") == "data volume limit",
        "TS 24.282 13.2.3.3.2.1 3): the transmission found by Conversation ID, Message ID and FILE URL, with the reason");
}

//------------------------------------------------------------------------------
// Lab command "mcdata-pck-forget <MCData ID>": the security context with the user dropped, so that the next payload
// to it starts a new one with an I_MESSAGE (TS 24.282 clause 9.2.2.2.1 2)c): "if a security context does not exist").
void test_pck_forget(KmsStandIn &kms) {
  auto c = protected_data_client(kms);
  const auto first = c->mcdata_pck_for(bob);
  check(!first.second.empty(), "a first payload to bob carries an I_MESSAGE");
  check(c->mcdata_pck_for(bob).second.empty(), "TS 24.282 9.2.2.2.1 2)c): the context with bob reused, no I_MESSAGE");
  c->mcdata_command("mcdata-pck-forget " + bob);
  const auto again = c->mcdata_pck_for(bob);
  check(!again.second.empty() && again.first.csb_id != first.first.csb_id,
        "mcdata-pck-forget: a new PCK and its I_MESSAGE after the context was forgotten");
}

//------------------------------------------------------------------------------
// TS 24.582 clauses 6.1.1.2.1 and 7.1.2.1 with RFC 4975 section 5.1, on the MSRP endpoint the client sends its SDS and
// files with (openmcx-server src/media/msrp.cpp), against a raw MSRP peer that answers each chunk itself:
//   - p4 1.-2. ("shall send further MSRP SEND requests as necessary; shall wait for a 200 (OK) response to each MSRP
//     SEND request sent"): the next chunk only after the 200 to the one before;
//   - p5 1. (7.1.2.1 p4 1.): a non-200 response: the further chunks are not sent, the message reported refused;
//   - p6 1.: the session terminated with chunks still to send (the client drops its endpoint on the BYE): the further
//     chunks are not sent.
void test_msrp_chunk_wait(KmsStandIn &) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t length = sizeof(address);
  check(listener >= 0 && ::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 &&
            ::listen(listener, 4) == 0 &&
            ::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0,
        "a raw MSRP peer listens");
  const mcx::msrp::Uri peer_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", ntohs(address.sin_port), false};
  // one transfer: the endpoint connects, binds, sends a 5000-octet body (three chunks of 2048 octets)
  const auto transfer = [&](auto &&drive) {
    auto endpoint = std::make_unique<mcx::msrp::Endpoint>();
    std::vector<unsigned> refusals;
    bool sent = false;
    mcx::msrp::Endpoint::Callbacks callbacks{{}, {}, [&sent] { sent = true; }, {}, {}};
    callbacks.refused = [&refusals](unsigned status, std::string_view) { refusals.push_back(status); };
    const mcx::msrp::Uri local{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 0, false};
    endpoint->connect(peer_uri, local, callbacks);
    const int connection = ::accept(listener, nullptr, nullptr);
    std::string buffer;
    // the SEND chunks with a body the peer has received so far (the binding SEND has none), decoded
    std::vector<mcx::msrp::Message> chunks, binds;
    const auto pump = [&] {
      for (int round = 0; round < 40; ++round) {
        if (endpoint) endpoint->poll();
        char bytes[8192];
        const auto got = ::recv(connection, bytes, sizeof(bytes), MSG_DONTWAIT);
        if (got > 0) buffer.append(bytes, static_cast<std::size_t>(got));
        ::usleep(1000);
      }
      for (;;) {
        mcx::msrp::Message message;
        const auto used = mcx::msrp::decode(buffer, message);
        if (!used) break;
        buffer.erase(0, used);
        if (message.method == "SEND") (message.body.empty() ? binds : chunks).push_back(message);
      }
    };
    const auto answer = [&](const mcx::msrp::Message &chunk, unsigned status, const std::string &comment) {
      mcx::msrp::Message response;
      response.transaction = chunk.transaction;
      response.status = status;
      response.comment = comment;
      response.to_path = chunk.from_path;
      response.from_path = chunk.to_path;
      const auto bytes = mcx::msrp::encode(response);
      check(::send(connection, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()),
            "the raw peer answers a chunk");
    };
    pump();
    // the binding SEND answered first (TS 24.582 6.1.1.2.1 p2: the content goes on the 200 (OK) to it)
    check(binds.size() == 1, "the binding SEND");
    if (!binds.empty()) answer(binds[0], 200, "OK");
    pump();
    endpoint->send("application/vnd.3gpp.mcdata-payload", std::string(5000, 'x'));
    pump();
    drive(endpoint, chunks, pump, answer, refusals, sent);
    ::close(connection);
  };
  // every chunk answered 200: one chunk at a time, the transfer complete after the third
  transfer([](auto &, auto &chunks, auto &pump, auto &answer, auto &refusals, bool &sent) {
    check(chunks.size() == 1 && chunks[0].range_start == 1u && !chunks[0].complete,
          "TS 24.582 6.1.1.2.1 p4 2.: only the first chunk before its 200 (OK)");
    answer(chunks[0], 200, "OK");
    pump();
    check(chunks.size() == 2 && chunks[1].range_start == 2049u,
          "TS 24.582 6.1.1.2.1 p4 1.-2.: the second chunk after the 200 (OK) to the first, not before");
    answer(chunks[1], 200, "OK");
    pump();
    check(chunks.size() == 3 && chunks[2].complete && !sent, "the third (last) chunk after the 200 to the second");
    answer(chunks[2], 200, "OK");
    pump();
    check(sent && refusals.empty(), "the transfer is complete on the 200 to the last chunk");
  });
  // the first chunk answered 403: no further chunk, the message refused (and no completion)
  transfer([](auto &, auto &chunks, auto &pump, auto &answer, auto &refusals, bool &sent) {
    check(chunks.size() == 1, "one chunk before its response");
    answer(chunks[0], 403, "Forbidden");
    pump();
    check(chunks.size() == 1 && refusals == std::vector<unsigned>{403} && !sent,
          "TS 24.582 6.1.1.2.1 p5 1., 7.1.2.1 p4 1.: a non-200 response: the further chunks aborted, the message "
          "reported refused");
  });
  // the first chunk unanswered when the session ends: the endpoint dropped, no further chunk
  transfer([](auto &endpoint, auto &chunks, auto &pump, auto &, auto &refusals, bool &sent) {
    check(chunks.size() == 1, "one chunk, unanswered");
    endpoint.reset();
    pump();
    check(chunks.size() == 1 && refusals.empty() && !sent,
          "TS 24.582 6.1.1.2.1 p6 1.: the session terminated with chunks still to send: the further chunks are not "
          "sent");
  });
  ::close(listener);
}

//------------------------------------------------------------------------------
// TS 24.582 clauses 6.1.1.2.1 p1 4., p2 and 7.1.2.1 p1 4., p2 (TS 37.579-1 table 5.3C.2.3-1 steps 7-8), on the MSRP
// endpoint the client sends its SDS and files with (openmcx-server src/media/msrp.cpp), against a raw MSRP peer: the
// active endpoint's empty binding SEND asks for its response (no "Failure-Report: no", RFC 4975 section 7.1.1), and
// the SDS or file is sent "on receiving MSRP 200 (OK) response to the first MSRP SEND request", not before.
void test_msrp_bind_wait(KmsStandIn &) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t length = sizeof(address);
  check(listener >= 0 && ::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 &&
            ::listen(listener, 1) == 0 &&
            ::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0,
        "a raw MSRP peer listens");
  const mcx::msrp::Uri peer_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", ntohs(address.sin_port), false};
  mcx::msrp::Endpoint endpoint;
  bool sent = false;
  endpoint.connect(peer_uri, mcx::msrp::Uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 0, false},
                   {{}, {}, [&sent] { sent = true; }, {}, {}});
  const int connection = ::accept(listener, nullptr, nullptr);
  std::vector<mcx::msrp::Message> received;
  std::string buffer;
  const auto pump = [&] {
    for (int round = 0; round < 40; ++round) {
      endpoint.poll();
      char bytes[8192];
      const auto got = ::recv(connection, bytes, sizeof(bytes), MSG_DONTWAIT);
      if (got > 0) buffer.append(bytes, static_cast<std::size_t>(got));
      ::usleep(1000);
    }
    for (;;) {
      mcx::msrp::Message message;
      const auto used = mcx::msrp::decode(buffer, message);
      if (!used) break;
      buffer.erase(0, used);
      received.push_back(message);
    }
  };
  endpoint.send("application/vnd.3gpp.mcdata-payload", "sds");
  pump();
  check(received.size() == 1 && received[0].method == "SEND" && received[0].body.empty(),
        "TS 24.582 6.1.1.2.1 p1 4.: the empty binding SEND first, and nothing else before the 200 (OK) to it (p2)");
  check(!received.empty() && received[0].failure_report.empty(),
        "the binding SEND asks for its 200 (OK) (no Failure-Report: no)");
  if (!received.empty()) {
    mcx::msrp::Message ok;
    ok.transaction = received[0].transaction;
    ok.status = 200;
    ok.comment = "OK";
    ok.to_path = received[0].from_path;
    ok.from_path = received[0].to_path;
    const auto bytes = mcx::msrp::encode(ok);
    check(::send(connection, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()),
          "the raw peer answers the binding SEND");
  }
  pump();
  check(received.size() == 2 && received[1].method == "SEND" && received[1].body == "sds" && !sent,
        "TS 24.582 6.1.1.2.1 p2 4., 7.1.2.1 p2 2.: the SDS / file SEND after the 200 (OK) to the binding SEND");
  ::close(connection);
  ::close(listener);
}

//------------------------------------------------------------------------------
// Step 6 package N1: another MCData key management client provisioned by the same KMS (bob, or the participating
// MCData function's PSI), as test_mcvideo_internal.cpp Peer.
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

//------------------------------------------------------------------------------
// Step 6 package N1: the terminating client's handling of the MIKEY-SAKKE I_MESSAGE of a one-to-one communication,
// the same five items in the four procedures (TS 24.282 clauses 9.2.2.2.2 p1 3) for a standalone SDS over the
// signalling plane, 9.2.3.2.4 p2 3) for one over the media plane, 9.2.4.2.4 p2 3) for an SDS session, 10.2.5.2.4 p2 3)
// for an FD over the media plane), each "as described in 3GPP TS 33.180" (clause 7.2.2, annex E.3):
//   a) "shall extract the MCData ID of the originating MCData user from the initiator field (IDRi)": bob's I_MESSAGE
//      is accepted from bob, and refused when another user (carol) is the calling user;
//   b) "shall convert the MCData ID to a UID" and c) "shall use the UID to validate the signature": the I_MESSAGE
//      validates with bob's UID; with its signed payload altered it fails (3)d): 606 or 488 with warning 136);
//   e)i) "shall extract and decrypt the encapsulated PCK using the terminating user's (KMS provisioned) UID key": the
//      PCK the client holds is the one bob encapsulated to alice;
//   e)ii) "shall extract the PCK-ID, from the payload": the client holds it under bob's PCK-ID.
// The request reaches the client by its own entry points (Client::mcdata_incoming for the MESSAGE,
// Client::mcdata_media_invite for the INVITEs).
void test_terminating_i_message(KmsStandIn &kms) {
  Peer bob_keys(kms, bob);
  const std::string carol = "sip:carol.mcdata@mcx.test";
  struct Kind {
    const char *request_type, *service;
    bool media;
    const char *a, *a_refused, *b, *c, *ei, *eii; // the checks, cited as the requirement ids number them
  };
  const Kind kinds[] = {
      Kind{"one-to-one-sds", mcx::mcdata::sds_icsi, false,
           "TS 24.282 9.2.2.2.2 p1 3)a): the MCData ID of the IDRi extracted: bob's I_MESSAGE accepted from the calling bob",
           "TS 24.282 9.2.2.2.2 p1 3)a): the IDRi is bob, carol calls: the I_MESSAGE refused, no PCK kept",
           "TS 24.282 9.2.2.2.2 p1 3)b): bob's MCData ID converted to the UID the I_MESSAGE validates with",
           "TS 24.282 9.2.2.2.2 p1 3)c): the signature validated with the UID: an altered I_MESSAGE refused (warning 136)",
           "TS 24.282 9.2.2.2.2 p1 3)e)i): the encapsulated PCK decrypted with alice's (KMS provisioned) UID key: bob's PCK",
           "TS 24.282 9.2.2.2.2 p1 3)e)ii): the PCK-ID extracted from the payload (the PCK held under it)"},
      Kind{"one-to-one-sds", mcx::mcdata::sds_icsi, true,
           "TS 24.282 9.2.3.2.4 p2 3)a): the MCData ID of the IDRi extracted: bob's I_MESSAGE accepted from the calling bob",
           "TS 24.282 9.2.3.2.4 p2 3)a): the IDRi is bob, carol calls: the I_MESSAGE refused, no PCK kept",
           "TS 24.282 9.2.3.2.4 p2 3)b): bob's MCData ID converted to the UID the I_MESSAGE validates with",
           "TS 24.282 9.2.3.2.4 p2 3)c): the signature validated with the UID: an altered I_MESSAGE refused (warning 136)",
           "TS 24.282 9.2.3.2.4 p2 3)e)i): the encapsulated PCK decrypted with alice's (KMS provisioned) UID key: bob's PCK",
           "TS 24.282 9.2.3.2.4 p2 3)e)ii): the PCK-ID extracted from the payload (the PCK held under it)"},
      Kind{"one-to-one-sds-session", mcx::mcdata::sds_icsi, true,
           "TS 24.282 9.2.4.2.4 p2 3)a): the MCData ID of the IDRi extracted: bob's I_MESSAGE accepted from the calling bob",
           "TS 24.282 9.2.4.2.4 p2 3)a): the IDRi is bob, carol calls: the I_MESSAGE refused, no PCK kept",
           "TS 24.282 9.2.4.2.4 p2 3)b): bob's MCData ID converted to the UID the I_MESSAGE validates with",
           "TS 24.282 9.2.4.2.4 p2 3)c): the signature validated with the UID: an altered I_MESSAGE refused (warning 136)",
           "TS 24.282 9.2.4.2.4 p2 3)e)i): the encapsulated PCK decrypted with alice's (KMS provisioned) UID key: bob's PCK",
           "TS 24.282 9.2.4.2.4 p2 3)e)ii): the PCK-ID extracted from the payload (the PCK held under it)"},
      Kind{"one-to-one-fd", mcx::mcdata::fd_icsi, true,
           "TS 24.282 10.2.5.2.4 p2 3)a): the MCData ID of the IDRi extracted: bob's I_MESSAGE accepted from the calling bob",
           "TS 24.282 10.2.5.2.4 p2 3)a): the IDRi is bob, carol calls: the I_MESSAGE refused, no PCK kept",
           "TS 24.282 10.2.5.2.4 p2 3)b): bob's MCData ID converted to the UID the I_MESSAGE validates with",
           "TS 24.282 10.2.5.2.4 p2 3)c): the signature validated with the UID: an altered I_MESSAGE refused (warning 136)",
           "TS 24.282 10.2.5.2.4 p2 3)e)i): the encapsulated PCK decrypted with alice's (KMS provisioned) UID key: bob's PCK",
           "TS 24.282 10.2.5.2.4 p2 3)e)ii): the PCK-ID extracted from the payload (the PCK held under it)"}};
  for (const auto &kind : kinds) {
    const auto deliver = [&](Client &c, const std::string &mikey, const std::string &calling) {
      mcx::mcdata::Info info;
      info.request_type = kind.request_type;
      info.request_uri = alice;
      info.calling_user = calling;
      mcx::SipMessage m;
      m.method = kind.media ? "INVITE" : "MESSAGE";
      m.dialog_id = mcx::fake_sip::new_dialog();
      m.from_uri = psi;
      m.headers = {{"P-Asserted-Identity", "<" + psi + ">"}, {"P-Asserted-Service", kind.service}};
      m.parts = {{std::string(mcx::mcdata::info_mime), mcx::mcdata::info_xml(info)}};
      const bool file = std::string(kind.service) == mcx::mcdata::fd_icsi;
      if (kind.media) {
        mcx::MsrpMedia offer;
        offer.address = "127.0.0.1";
        offer.port = 9;
        offer.path = "msrp://127.0.0.1:9/n1;tcp";
        offer.setup = "actpass";
        offer.direction = std::string(kind.request_type) == "one-to-one-sds-session" ? "sendrecv" : "sendonly";
        offer.accept_types = {mcx::mcdata::signalling_mime, mcx::mcdata::payload_mime};
        offer.key_mgmt = mikey;
        if (file) offer.file_selector = "name:\"n1.bin\" type:application/octet-stream size:3";
        m.parts.insert(m.parts.begin(), {"application/sdp", mcx::msrp_sdp(offer, 1)});
        if (file) {
          mcx::mcdata::FdSignalling fd;
          fd.date_time = static_cast<std::uint64_t>(std::time(nullptr));
          fd.conversation = mcx::mcdata::random_uuid();
          fd.message = mcx::mcdata::random_uuid();
          m.parts.push_back({std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(fd)});
        }
        return c.mcdata_media_invite(m);
      }
      mcx::mcdata::SdsSignalling sds;
      sds.date_time = static_cast<std::uint64_t>(std::time(nullptr));
      sds.conversation = mcx::mcdata::random_uuid();
      sds.message = mcx::mcdata::random_uuid();
      const mcx::mcdata::DataPayload payload{{{mcx::mcdata::ContentType::Text, "n1"}}};
      m.parts.push_back({"application/mikey", mikey});
      m.parts.push_back({std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(sds)});
      m.parts.push_back({std::string(mcx::mcdata::payload_mime), mcx::mcdata::encode(payload)});
      return c.mcdata_incoming(m);
    };
    const auto refused_136 = [&](const SipResponse &r) {
      return r.status_code == (kind.media ? 488 : 606) &&
             std::string(mcx::get_header(r.headers, "Warning")).find("136") != std::string::npos;
    };

    // bob's valid I_MESSAGE, bob the calling user
    auto [pck, message] = bob_keys.keys.make_pck(alice);
    auto c = protected_data_client(kms);
    const auto accepted = deliver(*c, message, bob);
    const auto held = c->mcdata_pcks_.find(pck.csb_id);
    check(!refused_136(accepted) && held != c->mcdata_pcks_.end() && held->second.peer == bob,
          kind.a);
    check(held != c->mcdata_pcks_.end(),
          kind.b);
    check(held != c->mcdata_pcks_.end() && held->second.key.key == pck.key,
          kind.ei);
    check(held != c->mcdata_pcks_.end() && held->second.key.csb_id == pck.csb_id && pck.csb_id >> 28 == 1,
          kind.eii);

    // the same I_MESSAGE with carol the calling user: the IDRi (bob) is not the originating user
    auto [pck2, message2] = bob_keys.keys.make_pck(alice);
    c = protected_data_client(kms);
    const auto wrong_sender = deliver(*c, message2, carol);
    check(refused_136(wrong_sender) && !c->mcdata_pcks_.contains(pck2.csb_id),
          kind.a_refused);

    // the signed payload altered: the signature does not validate with bob's UID
    auto [pck3, message3] = bob_keys.keys.make_pck(alice);
    c = protected_data_client(kms);
    const auto forged = deliver(*c, tampered(message3), bob);
    check(refused_136(forged) && c->mcdata_pcks_.empty(),
          kind.c);
    if (kind.media && c->mcdata_media_) c->mcdata_media_->close();
  }
}

//------------------------------------------------------------------------------
// Step 6 package N1: the key download of the participating MCData function (TS 24.282 clause 7.2.5 p2 1), a SIP
// MESSAGE with an application/mikey body carrying a CSK, TS 33.180 clause 5.8), at the client's entry point
// (Client::incoming -> csk_key_download):
//   1)a)ii) "shall convert the initiator URI to a UID": the I_MESSAGE of the PSI validates with the PSI's UID; one
//      signed by another identity (bob) for the same IDRi fails (488, warning 136, the CSK not replaced);
//   1)e) "shall extract and decrypt the encapsulated CSK using the participating MCData function's (KMS provisioned)
//      UID key" (read as the client's own UID key, the key download being encrypted to the MC user: SPEC_DEFECTS
//      D-85): the CSK and CSK-ID the client then holds are those the PSI sent.
void test_key_download(KmsStandIn &kms) {
  Peer function(kms, psi), other(kms, bob);
  const auto download = [&](Client &c, const std::string &mikey) {
    mcx::SipMessage m;
    m.method = "MESSAGE";
    m.from_uri = psi;
    m.headers = {{"P-Asserted-Identity", "<" + psi + ">"}, {"P-Asserted-Service", mcx::mcdata::icsi}};
    m.parts = {{"application/mikey", mikey}};
    return c.incoming(m);
  };
  auto [csk, message] = function.keys.make_csk(alice);
  auto c = protected_data_client(kms);
  const auto answer = download(*c, message);
  check(answer.status_code == 200 && c->mcdata_csk_ && c->mcdata_csk_accepted_,
        "TS 24.282 7.2.5 p2 1)a)ii): the initiator URI (the PSI) converted to the UID the key download validates with");
  check(c->mcdata_csk_ && c->mcdata_csk_->key == csk.key && c->mcdata_csk_->csb_id == csk.csb_id,
        "TS 24.282 7.2.5 p2 1)e): the encapsulated CSK decrypted with the client's UID key (D-85): the PSI's CSK and "
        "CSK-ID");
  // the PSI's key download with its signed payload altered: the signature no longer validates with the PSI's UID
  auto [psi_csk, genuine] = function.keys.make_csk(alice);
  (void)psi_csk;
  auto d = protected_data_client(kms);
  const auto refused = download(*d, tampered(genuine));
  check(refused.status_code == 488 && !d->mcdata_csk_accepted_ &&
            std::string(mcx::get_header(refused.headers, "Warning")).find("136") != std::string::npos,
        "TS 24.282 7.2.5 p2 1)a)ii): an I_MESSAGE that does not validate with the PSI's UID: 488 warning 136");
  // bob's own key download (IDRi bob): not the participating function's (1)a)i)), refused
  auto [forged_csk, forged] = other.keys.make_csk(alice);
  auto e = protected_data_client(kms);
  const auto foreign = download(*e, forged);
  check(foreign.status_code == 488 && !(e->mcdata_csk_ && e->mcdata_csk_->csb_id == forged_csk.csb_id),
        "TS 24.282 7.2.5 p2 1)a)i): a key download whose initiator is not the PSI refused");
}

} // namespace

int main() {
  try {
    KmsStandIn kms;
    const std::pair<const char *, void (*)(KmsStandIn &)> tests[] = {{"krr_after_dialog_end", test_krr_after_dialog_end},
                                                                           {"terminating_session_conversation", test_terminating_session_conversation},
                                                                           {"one_to_one_session_never_in_clear", test_one_to_one_session_never_in_clear},
                                                                           {"session_sds_for_an_application", test_session_sds_for_an_application},
                                                                           {"fd_media_for_an_application", test_fd_media_for_an_application},
                                                                           {"fd_termination_for_an_application",
                                                                            test_fd_termination_for_an_application},
                                                                           {"pck_forget", test_pck_forget},
                                                                           {"msrp_chunk_wait", test_msrp_chunk_wait},
                                                                           {"msrp_bind_wait", test_msrp_bind_wait},
                                                                           {"terminating_i_message", test_terminating_i_message},
                                                                           {"key_download", test_key_download}};
    for (const auto &[name, test] : tests) {
      try {
        test(kms);
      } catch (const std::exception &error) {
        harness::check(false, (std::string(name) + " threw: " + error.what()).c_str());
      }
    }
  } catch (const std::exception &error) {
    harness::check(false, (std::string("kms threw: ") + error.what()).c_str());
  }
  return harness::finish("mcdata_24282");
}
