//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The MCData client as the passive MSRP endpoint (RFC 6135 section 4, RFC 4145 section 4), driven in-process
// (tests/client_harness.hpp), the server's side played by an msrp::Endpoint that connects:
//   - an incoming SDS or FD offered "a=setup:active" is answered "a=setup:passive" with a listening endpoint, which
//     takes only the connection whose first SEND names the answer's session in To-Path and the offer's a=path in
//     From-Path (RFC 4975 sections 5.4 and 7.3: another one gets 481); the SDS sent on it arrives (TS 24.582 clause
//     6.1.1.3.1 2. and 3.); without a connection the communication is released;
//   - a communication this client offers ("actpass") and the server answers "active": the same check on the listener
//     of the offer, then the SDS goes on the accepted connection (TS 24.582 clauses 6.1.1.2.1 2.b, 6.1.2.2.1 2.b,
//     7.1.2.1 2)b));
//   - the pre-established session answered "active": usable, each communication over it borrows the session's
//     listener and the participating function's connection carries it (TS 24.582 clause 12.1); the listener stays
//     for the next communication;
//   - "TCP/TLS/MSRP": the client is the TLS server with its own credentials (tls.cert_file, tls.key_file; RFC 4975
//     section 14), the answer "TCP/TLS/MSRP" (TS 24.282 clause 9.2.3.2.2 1)b)).
//
// Specifications: TS 24.582 V19.0.0 (Rel-19), TS 24.282 V19.7.0 (Rel-19), RFC 4975, RFC 6135, RFC 4145.

#include "client_harness.hpp"
#include "mcx/mcdata.hpp"
#include "mcx/msrp.hpp"
#include "mcx/protocol.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <functional>

// MCX_TEST_BEFORE: built against the client before the change (the checks that read members it adds left out).
#ifdef MCX_TEST_BEFORE
#define NEW_API(...)
#else
#define NEW_API(...) __VA_ARGS__
#endif

namespace {

using harness::check;
using mcx::Client;
using mcx::SipResponse;
using mcx::msrp::Endpoint;
using mcx::msrp::Uri;

const std::string alice = "sip:alice.mcdata@mcx.test", bob = "sip:bob.mcdata@mcx.test", psi = "sip:mcdata@mcx.test",
                  group = "sip:operations.mcdata@mcx.test";

//------------------------------------------------------------------------------
// A throwaway PKI (as openmcx-server tests/test_msrp.cpp): a CA and certificates with one DNS name.
struct Pki {
  std::string dir;
  EVP_PKEY *ca_key = nullptr;
  X509 *ca = nullptr;

  static X509 *issue(EVP_PKEY *key, const std::string &name, X509 *issuer, EVP_PKEY *issuer_key) {
    X509 *cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), std::rand() + 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -60);
    X509_gmtime_adj(X509_getm_notAfter(cert), 86400);
    X509_set_pubkey(cert, key);
    X509_NAME_add_entry_by_txt(X509_get_subject_name(cert), "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char *>(name.c_str()), -1, -1, 0);
    X509_set_issuer_name(cert, issuer ? X509_get_subject_name(issuer) : X509_get_subject_name(cert));
    X509V3_CTX ctx;
    X509V3_set_ctx(&ctx, issuer ? issuer : cert, cert, nullptr, nullptr, 0);
    const auto add = [&](int nid, const std::string &value) {
      X509_EXTENSION *ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value.c_str());
      X509_add_ext(cert, ext, -1);
      X509_EXTENSION_free(ext);
    };
    add(NID_basic_constraints, issuer ? "CA:FALSE" : "critical,CA:TRUE");
    if (issuer) add(NID_subject_alt_name, "DNS:" + name);
    X509_sign(cert, issuer_key ? issuer_key : key, EVP_sha256());
    return cert;
  }

  void write(const std::string &file, X509 *cert, EVP_PKEY *key) {
    const auto pem = [&](const std::string &name, const auto &print) {
      FILE *out = std::fopen((dir + "/" + name).c_str(), "w");
      const bool ok = out && print(out) == 1;
      if (out) std::fclose(out);
      if (!ok) throw std::runtime_error("cannot write test PEM file " + name);
    };
    pem(file + ".crt", [&](FILE *out) { return PEM_write_X509(out, cert); });
    if (!key) return;
    pem(file + ".key",
        [&](FILE *out) { return PEM_write_PrivateKey(out, key, nullptr, nullptr, 0, nullptr, nullptr); });
  }

  Pki() {
    char path[] = "/tmp/mcx-msrp-passive-XXXXXX";
    if (mkdtemp(path) == nullptr) throw std::runtime_error("cannot create the test PKI directory");
    dir = path;
    ca_key = EVP_EC_gen("P-256");
    ca = issue(ca_key, "lab test CA", nullptr, nullptr);
    write("ca", ca, nullptr);
  }

  ~Pki() {
    X509_free(ca);
    EVP_PKEY_free(ca_key);
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }

  Pki(const Pki &) = delete;
  Pki &operator=(const Pki &) = delete;

  // A key and certificate for name; the TLS configuration using them, expecting the peer name expected.
  mcx::msrp::TlsConfig entity(const std::string &name, const std::string &expected = {}) {
    EVP_PKEY *key = EVP_EC_gen("P-256");
    X509 *cert = issue(key, name, ca, ca_key);
    write(name, cert, key);
    X509_free(cert);
    EVP_PKEY_free(key);
    return {dir + "/ca.crt", dir + "/" + name + ".crt", dir + "/" + name + ".key", expected};
  }
};

//------------------------------------------------------------------------------
// Helper: an MCData client of alice, registered and authorised for MCData (cfg adjusted by extra).
std::unique_ptr<Client> data_client(std::function<void(mcx::Json &)> extra = {}) {
  auto c = harness::client([&extra](mcx::Json &cfg) {
    cfg["mcdata"] = {{"user_id", alice}, {"service_uri", psi}, {"group_id", group}};
    if (extra) extra(cfg);
  });
  c->authorized_ = c->registered_ = c->mcdata_authorized_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  return c;
}

//------------------------------------------------------------------------------
// Helper: the server endpoint's callbacks: what it receives, how its connection fails.
Endpoint::Callbacks on(std::function<void(const mcx::msrp::Message &)> message,
                       std::function<void(std::string_view)> failure = {}) {
  Endpoint::Callbacks callbacks;
  callbacks.message = std::move(message);
  callbacks.failure = std::move(failure);
  return callbacks;
}

//------------------------------------------------------------------------------
// Helper: polls the client (its MCData media tick) and the server's endpoints until the condition holds (about 4 s).
template <class Condition> bool pump(Client &c, std::initializer_list<Endpoint *> peers, Condition condition) {
  for (int round = 0; round < 400; ++round) {
    c.mcdata_media_tick();
    for (auto *peer : peers) peer->poll();
    if (condition()) return true;
    ::poll(nullptr, 0, 10);
  }
  return false;
}

//------------------------------------------------------------------------------
// Helper: the two MCData bodies of an SDS (TS 24.582 clause 6.1.1.2.4), text "text".
std::vector<std::pair<std::string, std::string>> sds_bodies(const std::string &text) {
  mcx::mcdata::SdsSignalling sds;
  sds.date_time = static_cast<std::uint64_t>(std::time(nullptr));
  sds.conversation = mcx::mcdata::random_uuid();
  sds.message = mcx::mcdata::random_uuid();
  const mcx::mcdata::DataPayload payload{{{mcx::mcdata::ContentType::Text, text}}};
  return {{std::string(mcx::mcdata::signalling_mime), mcx::mcdata::encode(sds)},
          {std::string(mcx::mcdata::payload_mime), mcx::mcdata::encode(payload)}};
}

//------------------------------------------------------------------------------
// Helper: the server's INVITE of a one-to-one standalone SDS over the media plane from bob (TS 24.282 clause
// 9.2.3.2.4), its offer with the given setup role, MSRP URI and transport.
mcx::SipMessage sds_invite(const std::string &setup, const Uri &server, bool secure,
                           const std::string &fingerprint = {}) {
  mcx::mcdata::Info info;
  info.request_type = "one-to-one-sds";
  info.request_uri = alice;
  info.calling_user = bob;
  mcx::MsrpMedia offer;
  offer.address = "127.0.0.1";
  offer.port = setup == "active" ? 9 : server.port;
  offer.path = server.text();
  offer.setup = setup;
  offer.secure = secure;
  offer.fingerprint = fingerprint;
  offer.direction = "sendonly";
  offer.accept_types = {mcx::mcdata::signalling_mime, mcx::mcdata::payload_mime};
  mcx::SipMessage m;
  m.method = "INVITE";
  m.dialog_id = mcx::fake_sip::new_dialog();
  m.from_uri = psi;
  m.headers = {{"P-Asserted-Identity", "<" + psi + ">"}, {"P-Asserted-Service", mcx::mcdata::sds_icsi}};
  m.parts = {{"application/sdp", mcx::msrp_sdp(offer, 1)},
             {std::string(mcx::mcdata::info_mime), mcx::mcdata::info_xml(info)}};
  return m;
}

//------------------------------------------------------------------------------
// Helper: the SDP answer of a response.
mcx::MsrpMedia answer_of(const SipResponse &response) {
  return mcx::parse_msrp_sdp(response.local_sdp.value_or(std::string()));
}

//------------------------------------------------------------------------------
// Helper: a stranger's connection to the client's MSRP URI, from a session that is not the SDP's peer (or to another
// session of the client's host, when to is altered): the failure it ends with.
std::string stranger_refused(Client &c, const Uri &to, const Uri &from) {
  Endpoint stranger;
  std::string trouble;
  stranger.connect(to, from, on({}, [&](std::string_view reason) { trouble = reason; }));
  pump(c, {&stranger}, [&] { return !trouble.empty(); });
  return trouble;
}

//------------------------------------------------------------------------------
// TS 24.582 clause 6.1.1.3.1 2.-3. with RFC 6135 section 4, RFC 4145 section 4 and RFC 4975 sections 5.4, 7.3: an
// incoming standalone SDS offered "a=setup:active" (the server connects).
void test_terminating_offer_active() {
  auto c = data_client();
  const Uri server_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 9, false};
  const auto response = c->mcdata_media_invite(sds_invite("active", server_uri, false));
  check(response.status_code == 200,
        "TS 24.582 6.1.1.3.1 2.: an SDS offered a=setup:active is accepted (this client the passive endpoint)");
  if (response.status_code != 200 || !c->mcdata_media_) return;
  const auto answer = answer_of(response);
  const auto local = mcx::msrp::parse_uri(answer.path);
  check(answer.setup == "passive" && answer.port != 9 && answer.port == local.port &&
            local.port == c->mcdata_media_->port() && !answer.secure && answer.path.starts_with("msrp://"),
        "RFC 4145 4 / TS 24.282 9.2.3.2.2 1)g): answered a=setup:passive with the listening port and MSRP URI");
  check(c->mcdata_media_role_ == "passive" && c->mcdata_media_result_.value("msrp_role", "") == "passive",
        "the communication records this client as the passive endpoint");
  // RFC 4975 7.3: another session's connection (From-Path not the offer's a=path) is refused with 481
  const auto refused = stranger_refused(*c, local, Uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 0, false});
  check(refused.find("481") != std::string::npos && !c->mcdata_media_->connected()
                                                         NEW_API(&&c->mcdata_media_->refused_connections() == 1),
        "RFC 4975 5.4/7.3: a binding SEND whose From-Path is not the offer's a=path is answered 481, not bound");
  auto wrong_session = local;
  wrong_session.session = mcx::msrp::random_ident();
  check(stranger_refused(*c, wrong_session, server_uri).find("481") != std::string::npos,
        "RFC 4975 7.3: a binding SEND whose To-Path is not the answer's session is answered 481");
  // the server, from the offer's MSRP URI: bound, and its SDS arrives (TS 24.582 6.1.1.3.1 3., 6.1.1.3.2)
  Endpoint server;
  std::string trouble;
  server.connect(local, server_uri, on({}, [&](std::string_view reason) { trouble = reason; }));
  server.send_parts(sds_bodies("over the server's connection"));
  const bool arrived = pump(*c, {&server}, [&] { return !c->mcdata_media_received_.empty(); });
  check(arrived && trouble.empty() && c->mcdata_media_ &&
            c->mcdata_media_->connected()
                NEW_API(&&c->mcdata_media_accept_deadline_ == std::chrono::steady_clock::time_point{}),
        "TS 24.582 6.1.1.3.1 3.: the server's connection is accepted and its SDS received");

  // an "actpass" offer is still answered "active", port 9 (this client connects)
  auto d = data_client();
  const auto actpass = d->mcdata_media_invite(sds_invite("actpass", Uri{"127.0.0.1", "x1", "tcp", 2855, false}, false));
  check(actpass.status_code == 200 && answer_of(actpass).setup == "active" && answer_of(actpass).port == 9,
        "RFC 4145 4: an actpass offer is answered a=setup:active, port 9");
  if (d->mcdata_media_) d->mcdata_media_->close();

  // no connection from the server within the limit: the communication is released
  auto e = data_client();
  const auto waiting = e->mcdata_media_invite(sds_invite("active", Uri{"127.0.0.1", "x2", "tcp", 9, false}, false));
  if (waiting.status_code == 200 && e->mcdata_media_) {
#ifndef MCX_TEST_BEFORE
    e->mcdata_media_accept_deadline_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
#endif
    e->mcdata_media_tick();
    check(!e->mcdata_media_ && e->mcdata_media_result_.value("state", "") == "msrp-timeout",
          "RFC 6135 4: without the server's connection in time, the communication is released");
  } else {
    check(false, "an SDS offered a=setup:active is accepted (timeout case)");
  }
}

//------------------------------------------------------------------------------
// TS 24.582 clauses 6.1.1.2.1 2.b and 6.1.1.2.1 p2 with RFC 4975 sections 5.4 and 7.3: this client offered "actpass"
// and the server answered "active": only the server's connection, from the answer's a=path, is bound; the SDS goes on
// it once its binding SEND is answered.
void test_originating_answer_active() {
  auto c = data_client();
  const auto offer = c->mcdata_media_offer();
  c->mcdata_media_result_ = mcx::Json::object();
  const auto local = mcx::msrp::parse_uri(offer.path);
  const Uri server_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 9, false};
  mcx::MsrpMedia answer;
  answer.address = "127.0.0.1";
  answer.port = 9;
  answer.path = server_uri.text();
  answer.setup = "active";
  answer.direction = "recvonly";
  c->mcdata_media_connect(answer);
  check(c->mcdata_media_role_ == "passive", "TS 24.582 6.1.1.2.1 2.b: answered active, this client is passive");
  const auto refused = stranger_refused(*c, local, Uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 0, false});
  check(refused.find("481") != std::string::npos && !c->mcdata_media_->connected(),
        "RFC 4975 5.4/7.3: answered active, a connection from another session than the answer's a=path gets 481");
  c->mcdata_media_pending_ = sds_bodies("to the server");
  Endpoint server;
  std::vector<mcx::msrp::Message> got;
  server.connect(local, server_uri, on([&](const mcx::msrp::Message &m) { got.push_back(m); }));
  pump(*c, {&server}, [&] { return !got.empty(); });
  check(got.size() == 1 && c->mcdata_media_pending_.empty() &&
            got.front().to_path.front().session == server_uri.session,
        "TS 24.582 6.1.1.2.1 p2: the SDS goes on the server's bound connection, to the answer's MSRP URI");
}

//------------------------------------------------------------------------------
// Helper: alice's pre-established session established, the participating function's 2xx answering with setup and
// the MSRP URI server (TS 24.282 clause 18.3.2.1).
void establish_pre(Client &c, const std::string &setup, const Uri &server) {
  c.mcdata_pre_establish();
  mcx::MsrpMedia remote;
  remote.address = "127.0.0.1";
  remote.port = setup == "active" ? 9 : server.port;
  remote.path = server.text();
  remote.setup = setup;
  remote.secure = server.secure;
  remote.direction = "sendrecv";
  remote.accept_types = {mcx::mcdata::signalling_mime, mcx::mcdata::payload_mime};
  SipResponse ok;
  ok.status_code = 200;
  ok.headers = {{"Contact", "<sip:pre-1@mcdata.mcx.test>"}};
  ok.content_type = "application/sdp";
  ok.body = mcx::msrp_sdp(remote, 1);
  ok.parts = {{"application/sdp", ok.body}};
  harness::answer_last("INVITE", ok);
}

//------------------------------------------------------------------------------
// TS 24.582 clause 12.1 with clauses 6.1.1.2.1 2.b and 6.1.2.2.1 2.b: the pre-established session answered "active" is
// used; each communication over it borrows the session's listener, which the participating function connects to; the
// listener stays for the next communication.
void test_pre_established_answer_active() {
  auto c = data_client();
  const Uri server_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 9, false};
  establish_pre(*c, "active", server_uri);
  check(c->mcdata_pre_ && c->mcdata_pre_->state == "established" && c->mcdata_pre_usable(),
        "TS 24.582 12.1 / 6.1.1.2.1 2.b: a pre-established session answered a=setup:active is usable");
  if (!c->mcdata_pre_usable()) return;
  const auto local = mcx::msrp::parse_uri(c->mcdata_pre_->local.path);
  for (int round = 0; round < 2; ++round) {
    // the communication established over the session (the re-INVITE "establish-success" schedules this)
    c->mcdata_media_result_ = mcx::Json::object();
    c->mcdata_media_pre_ = true;
    c->mcdata_pre_->communication = "established";
    c->mcdata_pre_connect();
    check(c->mcdata_media_ && !c->mcdata_pre_->listener && c->mcdata_media_->port() == local.port &&
              c->mcdata_media_role_ == "passive",
          "TS 24.582 12.1: the communication borrows the session's listener, this client the passive endpoint");
    if (!c->mcdata_media_) return;
    if (round == 0)
      check(stranger_refused(*c, local, Uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 0, false}).find("481") !=
                std::string::npos,
            "RFC 4975 5.4/7.3: a connection to the session's listener not from the answer's a=path gets 481");
    c->mcdata_media_pending_ = sds_bodies("over the pre-established session");
    Endpoint function;
    std::vector<mcx::msrp::Message> got;
    function.connect(local, server_uri, on([&](const mcx::msrp::Message &m) { got.push_back(m); }));
    pump(*c, {&function}, [&] { return !got.empty(); });
    check(got.size() == 1, round == 0 ? "the SDS goes on the participating function's connection to the session"
                                      : "the next communication over the session uses the listener again");
    // the communication ends (the participating function's re-INVITE "terminate-request", clause 9.2.5.4.1.2)
    c->mcdata_pre_drop_media();
    check(!c->mcdata_media_ && c->mcdata_pre_->listener && c->mcdata_pre_->listener->port() == local.port &&
              !c->mcdata_pre_->listener->connected() && c->mcdata_pre_usable(),
          "TS 24.582 12.1: the communication's end gives the listener back to the session, which stays usable");
  }
}

//------------------------------------------------------------------------------
// RFC 4975 section 14 with TS 24.282 clause 9.2.3.2.2 1)b): "TCP/TLS/MSRP": answered "TCP/TLS/MSRP" (an msrps URI) and
// accepted as the TLS server with the client's credentials; the pre-established session's listener too (mcdata.msrp_tls).
void test_tls_server() {
  Pki pki;
  const auto client_tls = pki.entity("alice.mcx.test");
  const auto server_tls = pki.entity("mcdata-server.mcx.test", "alice.mcx.test");
  const auto with_credentials = [&](bool offer_tls) {
    return [&, offer_tls](mcx::Json &cfg) {
      cfg["tls"] = {
          {"ca_file", client_tls.ca_file}, {"cert_file", client_tls.cert_file}, {"key_file", client_tls.key_file}};
      if (offer_tls) cfg["mcdata"]["msrp_tls"] = true;
    };
  };
  {
    auto c = data_client(with_credentials(false));
    const Uri server_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 9, true};
    const auto response = c->mcdata_media_invite(
        sds_invite("active", server_uri, true, mcx::msrp::certificate_fingerprint(server_tls.cert_file)));
    check(response.status_code == 200, "an SDS offered TCP/TLS/MSRP a=setup:active is accepted");
    if (response.status_code != 200 || !c->mcdata_media_) return;
    const auto answer = answer_of(response);
    check(answer.secure && answer.setup == "passive" && answer.path.starts_with("msrps://"),
          "TS 24.282 9.2.3.2.2 1)b): answered TCP/TLS/MSRP with an msrps URI");
    check(mcx::msrp::same_fingerprint(answer.fingerprint, mcx::msrp::certificate_fingerprint(client_tls.cert_file)),
          "RFC 4975 14.4: the msrps answer carries the fingerprint of the client's certificate");
    Endpoint server;
    std::string trouble;
    server.connect(mcx::msrp::parse_uri(answer.path), server_uri, on({}, [&](std::string_view r) { trouble = r; }),
                   &server_tls);
    server.send_parts(sds_bodies("over TLS"));
    pump(*c, {&server}, [&] { return !c->mcdata_media_received_.empty() || !trouble.empty(); });
    check(trouble.empty() && c->mcdata_media_received_.size() == 1 && c->mcdata_media_ && c->mcdata_media_->secure() &&
              server.secure(),
          "RFC 4975 14: the client accepts the msrps connection as the TLS server with its own certificate");
  }
  {
    // RFC 4975 14.4: the offer's fingerprint is not the connector's certificate: the connection is not taken
    auto c = data_client(with_credentials(false));
    const auto other = pki.entity("other.mcx.test");
    const Uri server_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 9, true};
    const auto response = c->mcdata_media_invite(
        sds_invite("active", server_uri, true, mcx::msrp::certificate_fingerprint(other.cert_file)));
    if (response.status_code == 200 && c->mcdata_media_) {
      Endpoint server;
      std::string trouble;
      server.connect(mcx::msrp::parse_uri(answer_of(response).path), server_uri,
                     on({}, [&](std::string_view r) { trouble = r; }), &server_tls);
      server.send_parts(sds_bodies("not this one"));
      pump(*c, {&server}, [&] { return !c->mcdata_media_received_.empty() || !trouble.empty(); });
      check(c->mcdata_media_received_.empty() && !(c->mcdata_media_ && c->mcdata_media_->connected()),
            "RFC 4975 14.4: a connector whose certificate is not the offer's fingerprint is not taken");
    } else {
      check(false, "an SDS offered TCP/TLS/MSRP a=setup:active with a fingerprint is accepted");
    }
  }
  {
    // the pre-established session offered TCP/TLS/MSRP, answered "active"
    auto c = data_client(with_credentials(true));
    const Uri server_uri{"127.0.0.1", mcx::msrp::random_ident(), "tcp", 9, true};
    establish_pre(*c, "active", server_uri);
    check(c->mcdata_pre_ && c->mcdata_pre_->local.secure && c->mcdata_pre_->local.path.starts_with("msrps://") &&
              c->mcdata_pre_usable(),
          "mcdata.msrp_tls: the pre-established session is offered TCP/TLS/MSRP and, answered active, usable");
    if (!c->mcdata_pre_usable()) return;
    c->mcdata_media_result_ = mcx::Json::object();
    c->mcdata_media_pre_ = true;
    c->mcdata_pre_->communication = "established";
    c->mcdata_pre_connect();
    c->mcdata_media_pending_ = sds_bodies("over the TLS pre-established session");
    Endpoint function;
    std::vector<mcx::msrp::Message> got;
    std::string trouble;
    function.connect(
        mcx::msrp::parse_uri(c->mcdata_pre_->local.path), server_uri,
        on([&](const mcx::msrp::Message &m) { got.push_back(m); }, [&](std::string_view r) { trouble = r; }),
        &server_tls);
    pump(*c, {&function}, [&] { return !got.empty() || !trouble.empty(); });
    check(got.size() == 1 && trouble.empty() && function.secure(),
          "RFC 4975 14 / TS 24.582 12.1: the session's listener is the TLS server of the participating function's "
          "connection");
  }
}

} // namespace

int main() {
  const std::pair<const char *, void (*)()> tests[] = {
      {"terminating_offer_active", test_terminating_offer_active},
      {"originating_answer_active", test_originating_answer_active},
      {"pre_established_answer_active", test_pre_established_answer_active},
      {"tls_server", test_tls_server}};
  for (const auto &[name, test] : tests) {
    try {
      test();
    } catch (const std::exception &error) {
      harness::check(false, (std::string(name) + " threw: " + error.what()).c_str());
    }
  }
  return harness::finish("mcdata_msrp_passive");
}
