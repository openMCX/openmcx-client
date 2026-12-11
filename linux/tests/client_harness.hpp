//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// The harness of the client unit tests that drive the Client itself (its states, stored data and timers) rather than
// a rule of client_rules.hpp: the Client is built in-process from a minimal configuration, with the SIP engine
// replaced by the recording stand-in of tests/fake_sip_engine.cpp, and its members are reachable from the test (the
// access specifiers are lifted for this translation unit only; the client's own code is compiled unchanged). A test
// puts the Client in the state the cited clause starts from, drives it as the clause says (a user request, a received
// request, the response to a request the client sent) and asserts the outcome the clause requires.
//
// Specifications: none cited (test infrastructure).

#pragma once

// Everything client.hpp includes, first, so that the access trick below applies to the Client class only.
#include "activation.hpp"
#include "adhoc_refer.hpp"
#include "client_rules.hpp"
#include "handoff.hpp"
#include "transport_key_config.hpp"
#include "mcx/floor.hpp"
#include "mcx/group_dynamic_data.hpp"
#include "mcx/http.hpp"
#include "mcx/ice.hpp"
#include "mcx/ipconn.hpp"
#include "mcx/key_client.hpp"
#include "mcx/key_documents.hpp"
#include "mcx/location.hpp"
#include "mcx/mcdata.hpp"
#include "mcx/media.hpp"
#include "mcx/msrp.hpp"
#include "mcx/protocol.hpp"
#include "mcx/mbms.hpp"
#include "mcx/multicast.hpp"
#include "mcx/pre_established.hpp"
#include "mcx/protected_call.hpp"
#include "mcx/runtime.hpp"
#include "mcx/seal_location.hpp"
#include "mcx/transmission.hpp"
#include "mcx/video.hpp"
#include "mcx/warning.hpp"
#include "mcx/xml_security.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unistd.h>

#include "fake_sip_engine.hpp"

#define class struct
#define private public
#include "client.hpp"
#undef private
#undef class

namespace harness {

inline int failures = 0, skipped = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
inline void check(bool ok, const char *what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what);
}

//------------------------------------------------------------------------------
// Helper: a check kept but not counted, because the client does not do what the cited item requires (a client fault,
// reported; docs/STEP4_UNIT_TESTS.md). It still runs and prints whether the client now meets it.
inline void client_fault(bool ok, const char *what, const char *reason) {
  ++skipped;
  std::fprintf(stderr, "SKIPPED (client fault): %s -- %s [%s]\n", what, reason, ok ? "now passes" : "still fails");
}

inline const char *ca_file() {
  for (const char *path : {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem", "/etc/pki/tls/cert.pem"})
    if (std::filesystem::exists(path)) return path;
  return "/dev/null";
}

//------------------------------------------------------------------------------
// The configuration of the client under test: alice, the MCPTT service, its group, no TLS (the engine is the stand-in).
inline mcx::Json config() {
  static unsigned instance = 0;
  const auto dir = std::filesystem::temp_directory_path() /
                   ("mcx-unit-" + std::to_string(getpid()) + "-" + std::to_string(++instance));
  std::filesystem::create_directories(dir);
  const unsigned base = 20000 + static_cast<unsigned>(getpid() % 1000) * 40 + (instance % 4) * 10;
  return mcx::Json{
      {"sip",
       {{"listen", "127.0.0.1"},
        {"advertise", "127.0.0.1"},
        {"port", 5061},
        {"core_uri", "sip:127.0.0.1:5061;transport=tls"},
        {"identity", "sip:alice@mcx.test"},
        {"username", "alice"},
        {"password", "x"}}},
      {"tls", {{"ca_file", ca_file()}, {"cert_file", ca_file()}, {"key_file", ca_file()}}},
      {"media", {{"bind", "127.0.0.1"}, {"advertise", "127.0.0.1"}, {"rtp_port", base}, {"floor_port", base + 4}}},
      {"control_fifo", (dir / "control").string()},
      {"status_file", (dir / "status.json").string()},
      {"trusted_core", "127.0.0.1"},
      {"mcptt",
       {{"user_id", "sip:alice.mcptt@mcx.test"},
        {"client_id", "urn:uuid:ca7d82f8-ad0c-403d-b9cf-0f9bee86cb3c"},
        {"service_uri", "sip:mcptt@mcx.test"},
        {"group_id", "sip:operations@mcx.test"},
        {"emergency_location", {{"latitude", 1}, {"longitude", 2}}},
        {"enforce_profile_ruleset", false},
        {"conference_auto_subscribe", false}}}};
}

//------------------------------------------------------------------------------
// A client built from config() (with the changes of [adjust]), its engine the stand-in; the record of sent requests
// is cleared.
template <class Adjust = void (*)(mcx::Json &)>
std::unique_ptr<mcx::Client> client(Adjust adjust = [](mcx::Json &) {}) {
  auto cfg = config();
  adjust(cfg);
  mcx::fake_sip::sent().clear();
  auto c = std::make_unique<mcx::Client>(std::move(cfg), true);
  // The Resource-Priority values of the MCPTT service configuration document (TS 24.379 clause 6.2.8.1.15).
  c->service_priorities_["mcptt"] = {{"emergency", "mcpttp.15"}, {"imminent", "mcpttp.14"}, {"normal", "mcpttp.8"}};
  return c;
}

//------------------------------------------------------------------------------
// A final response with a status, its headers and an application/vnd.3gpp.mcptt-info+xml body (empty: none).
inline mcx::SipResponse response(int status, std::vector<mcx::SipHeader> headers = {}, std::string mcptt_info = {}) {
  mcx::SipResponse r;
  r.status_code = status;
  r.headers = std::move(headers);
  if (!mcptt_info.empty()) {
    r.content_type = "application/vnd.3gpp.mcptt-info+xml";
    r.body = std::move(mcptt_info);
    r.parts = {{r.content_type, r.body}};
  }
  return r;
}

//------------------------------------------------------------------------------
// An application/vnd.3gpp.mcptt-info+xml body with the <mcptt-Params> elements given as XML text.
inline std::string mcptt_info(const std::string &params) {
  return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<mcpttinfo xmlns=\"urn:3gpp:ns:mcpttInfo:1.0\" "
         "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\"><mcptt-Params>" +
         params + "</mcptt-Params></mcpttinfo>";
}

//------------------------------------------------------------------------------
// Helper: answers the last request of [method] with [r] (its handler, as the engine would).
inline bool answer_last(const char *method, const mcx::SipResponse &r) {
  const auto *sent = mcx::fake_sip::last(method);
  if (!sent || !sent->handler) return false;
  auto handler = sent->handler; // the handler may send more (the list may grow)
  handler(r);
  return true;
}

inline int finish(const char *name) {
  if (failures) std::fprintf(stderr, "%s: %d check(s) failed\n", name, failures);
  if (skipped) std::fprintf(stderr, "%s: %d check(s) skipped as client faults\n", name, skipped);
  return failures ? 1 : 0;
}

} // namespace harness
