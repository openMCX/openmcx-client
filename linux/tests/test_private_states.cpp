//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCPTT client's private call states and stored data that no capture shows (the class 3 items of
// clauses 6.2.8.3 and 11.1 in the conformance suite's docs/mcptt/STEP4_P23_*.csv): the emergency private call states
// MEPC, MEPP and MPEA (annex G.10 to G.12) on the requests, responses, INFO and re-INVITE requests of clauses 6.2.8.3
// and 11.1.1; the MEPP saved and restored for a first-to-answer call; the private call call-back entries (clause
// 11.1.5); the ambient listening caches (clause 11.1.6); the outcome of remotely initiated, transfer and forwarding
// requests (clauses 11.1.7 to 11.1.9); the MIKEY-SAKKE I_MESSAGE of a private call (TS 33.180 clause 7.2), with a KMS
// stand-in over HTTPS. Each check drives the Client (tests/client_harness.hpp) as the cited item says and asserts what
// the item requires, read from the specification's text; a check the client does not meet is kept as a client fault
// (harness::client_fault, reported in docs/STEP4_UNIT_TESTS.md).
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19).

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

#include <tuple>

namespace {

using harness::check;
using mcx::Client;
using mcx::McpttInfo;
using mcx::SipCallState;
using mcx::SipMessage;
using mcx::SipResponse;

const std::string alice = "sip:alice.mcptt@mcx.test";
const std::string bob = "sip:bob.mcptt@mcx.test";
const std::string carol = "sip:carol.mcptt@mcx.test";
const char *mcptt_mime = "application/vnd.3gpp.mcptt-info+xml";

//------------------------------------------------------------------------------
// Helper: the client, authorised (TS 24.379 clause 7.2), with the media server address its checks expect.
std::unique_ptr<Client> authorised_client() {
  auto c = harness::client([](mcx::Json &cfg) { cfg["server_address"] = "127.0.0.1"; });
  c->authorized_ = true;
  c->registered_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  return c;
}

//------------------------------------------------------------------------------
// Helper: the jobs the client scheduled (immediate and timed), run as its run loop would.
void run_jobs(Client &c) {
  for (int round = 0; round < 20; ++round) {
    for (auto &[at, job] : c.timed_) c.pending_.push_back(std::move(job));
    c.timed_.clear();
    if (c.pending_.empty()) return;
    auto jobs = std::move(c.pending_);
    c.pending_.clear();
    for (auto &job : jobs) job();
  }
}

//------------------------------------------------------------------------------
// Helper: the server's media of a call (its address is the configured server_address).
mcx::MediaDescription server_media(const Client &c) {
  auto media = c.local_;
  media.address = media.floor_address = "127.0.0.1";
  media.audio_port = 31000;
  media.rtcp_port = 31001;
  media.floor_port = 31002;
  media.floor_ssrc = 0x1234;
  media.audio_ssrc = 0x5678;
  return media;
}

//------------------------------------------------------------------------------
// Helper: a received request with an application/vnd.3gpp.mcptt-info+xml body.
SipMessage request(const std::string &method, const McpttInfo &info, const std::string &dialog = {},
                   std::vector<mcx::SipHeader> headers = {}) {
  SipMessage m;
  m.method = method;
  m.dialog_id = dialog;
  m.call_id = dialog.empty() ? "call-" + method : dialog;
  m.request_uri = alice;
  m.from_uri = "sip:mcptt@mcx.test";
  m.to_uri = alice;
  m.content_type = mcptt_mime;
  m.body = mcx::mcptt_info_xml(info);
  m.parts = {{mcptt_mime, m.body}};
  m.headers = std::move(headers);
  return m;
}

//------------------------------------------------------------------------------
// Helper: an answer with an mcptt-info body carrying <emergency-ind>.
SipResponse response_with_emergency(int status, bool emergency) {
  McpttInfo info;
  info.emergency = emergency;
  return harness::response(status, {}, mcx::mcptt_info_xml(info));
}

//------------------------------------------------------------------------------
// Helper: the client in an established on-demand private call with bob, the states given.
void in_private_call(Client &c, int mepc, int mepp, int mpea) {
  c.dialog_ = "private-dialog";
  c.call_type_ = "private";
  c.private_peer_ = bob;
  c.remote_ = server_media(c);
  c.status_["call_state"] = "active";
  c.mepc_ = mepc;
  c.mepp_ = mepp;
  c.mpea_ = mpea;
}

McpttInfo service_info(const std::string &from, std::map<std::string, std::string> service) {
  McpttInfo info;
  info.calling_user = from;
  info.service = std::move(service);
  return info;
}

//------------------------------------------------------------------------------
// Helper: the kinds of the events the client writes to its event stream (mcx::event, stdout) while [run] runs.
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
    } catch (const std::exception &) {}
  }
  return kinds;
}

bool contains(const std::vector<std::string> &kinds, std::string_view kind) {
  return std::find(kinds.begin(), kinds.end(), kind) != kinds.end();
}

// The indications the client gives its user (the MMI of the items "shall not give any indication [...] to the MCPTT
// user"): its event stream and the call state of its status file, which a user interface presents. A call
// established: "call_active" (call state "active"); a call in progress: the call state "calling", "progress" or
// "ringing" (checked on the status by each test), or an event naming progress or ringing; an ambient listening call
// terminated: "ambient_call_terminated" (the listened-to user's end is "ambient_call_cleared", the release of the
// dialog "call_disconnected", neither the end of an ambient listening call); a remotely initiated call request
// received: "private_service_request".
bool indicates_established(const std::vector<std::string> &kinds) { return contains(kinds, "call_active"); }

bool indicates_progress(const std::vector<std::string> &kinds) {
  for (const auto &kind : kinds)
    if (kind.find("progress") != std::string::npos || kind.find("ringing") != std::string::npos) return true;
  return false;
}

bool indicates_ambient_end(const std::vector<std::string> &kinds) { return contains(kinds, "ambient_call_terminated"); }

//==============================================================================
// Emergency private call states (TS 24.379 clauses 6.2.8.3.2 to 6.2.8.3.8, 11.1.1.2.1.1, 11.1.1.2.1.3 to 11.1.1.2.1.5)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.3.2: "the MCPTT client: 1) shall set the MCPTT emergency state if not already set; [...]
// 5) if the MCPTT emergency private priority state of this private call is set to a value other than "MEPP 2:
// in-progress" shall set the MCPTT emergency private priority state to "MEPP 4: confirm-pending"." Then clause 6.2.8.3.4
// on the 2xx: "1) shall set [...] "MEPP 2: in-progress" if it was not already set; 2) shall set [...] "MEPC 3:
// emergency-pc-granted"; and 3) if [...] "MPEA 2: emergency-alert-confirm-pending" and the SIP 2xx response [...] does
// not contain a Warning header field [...] with the warning text containing the mcptt-warn-code set to "149" [...]
// shall set [...] "MPEA 3: emergency-alert-initiated"".
void test_emergency_private_call_granted() {
  auto c = authorised_client();
  check(!c->emergency_state_, "start: MCPTT emergency state clear");
  c->private_call(bob + " auto emergency alert");
  // TS 24.379 6.2.8.3.2 1)
  check(c->emergency_state_, "TS 24.379 6.2.8.3.2 1): the MCPTT emergency state set by the emergency private call");
  // TS 24.379 6.2.8.3.2 5)
  check(c->mepp_ == 4, "TS 24.379 6.2.8.3.2 5): MEPP 1 -> MEPP 4: confirm-pending");
  check(c->mepc_ == 2 && c->mpea_ == 2, "6.2.8.3.2: MEPC 2 and, with the alert, MPEA 2");
  check(harness::answer_last("INVITE", harness::response(200)), "the INVITE answered");
  // TS 24.379 6.2.8.3.4 1), 2), 3)
  check(c->mepp_ == 2, "TS 24.379 6.2.8.3.4 1): the 2xx sets MEPP 2: in-progress");
  check(c->mepc_ == 3, "TS 24.379 6.2.8.3.4 2): the 2xx sets MEPC 3: emergency-pc-granted");
  check(c->mpea_ == 3, "TS 24.379 6.2.8.3.4 3): MPEA 2 and no warning 149: MPEA 3: emergency-alert-initiated");
  // TS 24.379 11.1.1.2.1.1 p4 3): on the 200 (OK) with MEPC 2, the actions of clause 6.2.8.3.4 (checked above).
  check(
      c->mepp_ == 2 && c->mepc_ == 3 && c->mpea_ == 3,
      "TS 24.379 11.1.1.2.1.1 p4 3): the 200 (OK) to the INVITE with MEPC 2: the actions of clause 6.2.8.3.4 (MEPP 2, "
      "MEPC 3, MPEA 3)");

  // TS 24.379 6.2.8.3.4 3): with warning 149 the alert stays confirm-pending (an INFO follows, clause 6.2.8.3.7).
  c = authorised_client();
  c->private_call(bob + " auto emergency alert");
  harness::answer_last("INVITE", harness::response(200, {{"Warning", "399 mcx \"149 SIP INFO request pending\""}}));
  check(c->mepp_ == 2 && c->mepc_ == 3, "TS 24.379 6.2.8.3.4 1), 2) with warning 149");
  check(c->mpea_ == 2, "TS 24.379 6.2.8.3.4 3): warning 149: MPEA stays 2: emergency-alert-confirm-pending");

  // TS 24.379 6.2.8.3.2 1) "if not already set" and 5) through the upgrade of a private call in progress (clause
  // 11.1.1.2.1.5, the re-INVITE of clause 6.2.8.3.2).
  c = authorised_client();
  in_private_call(*c, 1, 1, 1);
  c->emergency_state_ = true; // already set (an emergency alert of the user, annex G.1)
  c->change_private_priority(true, false);
  check(c->emergency_state_, "TS 24.379 6.2.8.3.2 1): the MCPTT emergency state kept set");
  check(c->mepp_ == 4, "TS 24.379 6.2.8.3.2 5): upgrade: MEPP 1 -> MEPP 4: confirm-pending");
  harness::answer_last("re-INVITE", harness::response(200));
  check(c->mepp_ == 2 && c->mepc_ == 3, "TS 24.379 6.2.8.3.4 1), 2): the upgrade's 2xx: MEPP 2, MEPC 3");
  check(c->mepp_ == 2 && c->mepc_ == 3, "TS 24.379 11.1.1.2.1.5 p3 2): the 2xx to the upgrade re-INVITE: the actions "
                                        "of clause 6.2.8.3.4 (MEPP 2, MEPC 3)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.3.5: "Upon receiving a SIP 4xx response, SIP 5xx response or SIP 6xx response to a SIP request
// for an MCPTT emergency private call the MCPTT client: 1) shall set the MCPTT emergency private call state to "MEPC
// 1: emergency-pc-capable"; 2) if the MCPTT emergency private priority state of the private call is "MEPP 4:
// confirm-pending" shall set [...] "MEPP 1: no-emergency"; and 3) if the sent SIP request [...] contained [...] an
// <alert-ind> element set to a value of "true", shall set the MCPTT private emergency alert state to "MPEA 1:
// no-alert"." Reached from clause 11.1.1.2.1.1 (a 4xx-6xx to the INVITE; its step 2) with MEPC 3) and clause
// 11.1.1.2.1.5 (a 4xx-6xx to the upgrade re-INVITE).
void test_emergency_private_call_refused() {
  auto c = authorised_client();
  c->private_call(bob + " auto emergency alert");
  check(harness::answer_last("INVITE", harness::response(486)), "the INVITE refused");
  check(c->mepc_ == 1, "TS 24.379 6.2.8.3.5 1): MEPC 2 -> MEPC 1: emergency-pc-capable");
  check(c->mepp_ == 1, "TS 24.379 6.2.8.3.5 2): MEPP 4: confirm-pending -> MEPP 1: no-emergency");
  check(c->mpea_ == 1, "TS 24.379 6.2.8.3.5 3): <alert-ind> true sent: MPEA 1: no-alert");

  // TS 24.379 clause 11.1.1.2.1.1 (4xx-6xx to the INVITE) 2): "if the MCPTT emergency private call state is set to
  // "MEPC 3: emergency-pc-granted"; the MCPTT client shall perform the actions specified in clause 6.2.8.3.5".
  c = authorised_client();
  c->private_call(bob + " auto emergency alert");
  c->mepc_ = 3;
  harness::answer_last("INVITE", harness::response(603));
  check(c->mepc_ == 1 && c->mepp_ == 1 && c->mpea_ == 1,
        "TS 24.379 11.1.1.2.1.1 2) (4xx-6xx to the INVITE): MEPC 3 and a 4xx-6xx: the actions of 6.2.8.3.5 (MEPC 1, MEPP 1, MPEA 1)");

  // TS 24.379 clause 11.1.1.2.1.5 (on a 4xx-6xx to the upgrade re-INVITE): "shall perform the actions specified in
  // clause 6.2.8.3.5".
  c = authorised_client();
  in_private_call(*c, 1, 1, 1);
  c->change_private_priority(true, true);
  check(c->mepc_ == 2 && c->mepp_ == 4 && c->mpea_ == 2, "11.1.1.2.1.5: the upgrade with the alert requested");
  harness::answer_last("re-INVITE", harness::response(480));
  check(c->mepc_ == 1, "TS 24.379 11.1.1.2.1.5 p4 -> 6.2.8.3.5 1): the 4xx-6xx to the upgrade: MEPC 1");
  check(c->mepp_ == 1, "TS 24.379 11.1.1.2.1.5 p4 -> 6.2.8.3.5 2): the 4xx-6xx to the upgrade: MEPP 4 -> MEPP 1");
  check(c->mpea_ == 1, "TS 24.379 11.1.1.2.1.5 p4 -> 6.2.8.3.5 3): the 4xx-6xx to the upgrade: MPEA 1");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.3.6, the three cases of the user's cancel of the emergency private call (MEPC 3):
//   MPEA 1: "2) shall clear the MCPTT emergency state; and 3) shall set [...] "MEPP 3: cancel-pending"";
//   MPEA other than 1, the call only: "2) shall set [...] "MEPP 3: cancel-pending"";
//   MPEA other than 1, the alert too: "2) [...] b) set the MCPTT private emergency alert state to "MPEA 4:
//   emergency-alert-cancel-pending"; [...] 4) shall set [...] "MEPP 3: cancel-pending"; and 5) shall clear the MCPTT
//   emergency state".
// And clause 11.1.1.2.1.4 (4xx-6xx to the cancel re-INVITE) 1): "if the SIP 4xx response [...] contains [...] an
// <emergency-ind> element set to a value of "true", the MCPTT client shall set the MCPTT emergency private priority
// state as "MEPP 2: in-progress"".
void test_emergency_private_call_cancel() {
  auto c = authorised_client();
  in_private_call(*c, 3, 2, 1);
  c->emergency_state_ = true;
  c->change_private_priority(false, false);
  check(!c->emergency_state_, "TS 24.379 6.2.8.3.6 2) (first case): MPEA 1: the MCPTT emergency state cleared");
  check(c->mepp_ == 3, "TS 24.379 6.2.8.3.6 3) (first case): MEPP 3: cancel-pending");
  // TS 24.379 11.1.1.2.1.4 (4xx-6xx) 1)
  harness::answer_last("re-INVITE", response_with_emergency(403, true));
  check(c->mepp_ == 2, "TS 24.379 11.1.1.2.1.4 1) (4xx-6xx to the cancel): a 4xx with <emergency-ind> true: MEPP 2: in-progress");

  // The call only, the alert initiated (MPEA 3).
  c = authorised_client();
  in_private_call(*c, 3, 2, 3);
  c->emergency_state_ = true;
  c->change_private_priority(false, false);
  check(c->mepp_ == 3, "TS 24.379 6.2.8.3.6 2) (second case): MPEA 3, the call only: MEPP 3: cancel-pending");
  check(c->mpea_ == 3, "6.2.8.3.6 second case: the alert untouched");

  // The call and the alert (MPEA 3).
  c = authorised_client();
  in_private_call(*c, 3, 2, 3);
  c->emergency_state_ = true;
  c->change_private_priority(false, true);
  check(c->mpea_ == 4, "TS 24.379 6.2.8.3.6 2)b) (third case): MPEA 3 -> MPEA 4: emergency-alert-cancel-pending");
  check(c->mepp_ == 3, "TS 24.379 6.2.8.3.6 4) (third case): MEPP 3: cancel-pending");
  check(!c->emergency_state_, "TS 24.379 6.2.8.3.6 5) (third case): the MCPTT emergency state cleared");

  // The call and the alert with the alert still confirm-pending (MPEA 2: a 2xx with warning 149, no INFO yet): the
  // third case applies to "a value other than "MPEA 1: no-alert"".
  c = authorised_client();
  in_private_call(*c, 3, 2, 2);
  c->emergency_state_ = true;
  c->change_private_priority(false, true);
  check(c->mepp_ == 3 && !c->emergency_state_, "TS 24.379 6.2.8.3.6 4), 5) (third case) with MPEA 2");
  check(c->mpea_ == 4, "TS 24.379 6.2.8.3.6 2)b) (third case): MPEA 2 -> MPEA 4: emergency-alert-cancel-pending");

  // The user asks to cancel the call and the alert with "MPEA 1: no-alert" (the alert ended by an INFO): the first
  // case applies: 1) <emergency-ind> "false" only, 2) the MCPTT emergency state cleared, 3) "MEPP 3"; MPEA stays 1.
  c = authorised_client();
  in_private_call(*c, 3, 2, 1);
  c->emergency_state_ = true;
  c->run_command("emergency off alert");
  const auto *reinvite = mcx::fake_sip::count("re-INVITE") ? mcx::fake_sip::last("re-INVITE") : nullptr;
  std::string text = reinvite ? reinvite->body : std::string{};
  if (reinvite)
    for (const auto &part : reinvite->parts) text += "\n" + part.body;
  check(reinvite && text.find("emergency-ind") != std::string::npos && text.find("alert-ind") == std::string::npos,
        "TS 24.379 6.2.8.3.6 1) (first case): MPEA 1: the re-INVITE without <alert-ind>");
  check(c->mepp_ == 3 && !c->emergency_state_ && c->mpea_ == 1,
        "TS 24.379 6.2.8.3.6 2), 3) (first case): MEPP 3, the MCPTT emergency state cleared, MPEA 1 kept");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.4, the responses to the re-INVITE that cancels the emergency private call (sent without
// <originated-by>). On a 2xx: "2) shall set the MCPTT emergency private priority state of the MCPTT private call to
// "MEPP 1: no-emergency"; 3) shall set the MCPTT emergency private call state of the call to "MEPC 1:
// emergency-pc-capable"; and 4) if the MCPTT emergency alert state is set to "MPEA 4: Emergency-alert-cancel-pending",
// the sent SIP re-INVITE request did not contain an <originated-by> element [...] and the SIP 2xx response [...] does
// not contain a Warning header field [...] "149", shall set the MCPTT emergency alert state to "MPEA 1: no-alert"". On a
// 4xx, 5xx or 6xx: "2) if the [response] contains [...] an <alert-ind> element set to a value of "true" and the sent
// SIP re-INVITE request did not contain an <originated-by> element [...], the MCPTT client shall set the MCPTT
// emergency alert state to "MPEA 3: emergency-alert-initiated"; and 3) if the [response] did not contain an
// application/vnd.3gpp.mcptt-info+xml MIME body, shall set the MCPTT emergency private priority state as "MEPP 2:
// in-progress" and the MCPTT emergency alert (MPEA) state shall revert to its value prior to entering the current
// procedure".
void test_emergency_private_call_cancel_responses() {
  // The call and the alert cancelled (clause 6.2.8.3.6 third case: MPEA 4), granted.
  auto c = authorised_client();
  in_private_call(*c, 3, 2, 3);
  c->private_alerts_.insert(alice);
  c->change_private_priority(false, true);
  check(c->mpea_ == 4 && c->mepp_ == 3, "11.1.1.2.1.4: the cancel of the call and the alert sent (MPEA 4, MEPP 3)");
  harness::answer_last("re-INVITE", harness::response(200));
  check(c->mepp_ == 1, "TS 24.379 11.1.1.2.1.4 p4 2): the 2xx: MEPP 1: no-emergency");
  check(c->mepc_ == 1, "TS 24.379 11.1.1.2.1.4 p4 3): the 2xx: MEPC 3 -> MEPC 1: emergency-pc-capable");
  check(c->mpea_ == 1, "TS 24.379 11.1.1.2.1.4 p4 4): MPEA 4, no <originated-by>, no warning 149: MPEA 1: no-alert");

  // The 2xx with warning 149: the alert state is settled by the INFO (clause 6.2.8.3.7), MPEA 4 kept.
  c = authorised_client();
  in_private_call(*c, 3, 2, 3);
  c->change_private_priority(false, true);
  harness::answer_last("re-INVITE", harness::response(200, {{"Warning", "399 mcx \"149 SIP INFO request pending\""}}));
  check(c->mepp_ == 1 && c->mepc_ == 1, "TS 24.379 11.1.1.2.1.4 p4 2), 3): the 2xx with warning 149: MEPP 1, MEPC 1");
  check(c->mpea_ == 4, "TS 24.379 11.1.1.2.1.4 p4 4): the 2xx with warning 149: MPEA 4 kept (not MPEA 1)");

  // A 4xx with <alert-ind> "true", the cancel sent without <originated-by>: MPEA 3, for a cancel entered from MPEA 3
  // and for one entered from MPEA 2 (clause 6.2.8.3.6 third case, "a value other than "MPEA 1: no-alert"").
  for (const int before : {3, 2}) {
    c = authorised_client();
    in_private_call(*c, 3, 2, before);
    c->change_private_priority(false, true);
    McpttInfo refusal;
    refusal.alert = true;
    harness::answer_last("re-INVITE", harness::response(403, {}, mcx::mcptt_info_xml(refusal)));
    if (before == 3)
      check(c->mpea_ == 3,
            "TS 24.379 11.1.1.2.1.4 p5 2): a 4xx with <alert-ind> true: MPEA 3: emergency-alert-initiated");
    else
      check(c->mpea_ == 3, "TS 24.379 11.1.1.2.1.4 p5 2): a 4xx with <alert-ind> true (the cancel entered from MPEA 2): "
                           "MPEA 3: emergency-alert-initiated");
  }

  // A 4xx without an MCPTT-Info body: MEPP 2 and the MPEA state of before the cancel.
  c = authorised_client();
  in_private_call(*c, 3, 2, 3);
  c->change_private_priority(false, true);
  harness::answer_last("re-INVITE", harness::response(486));
  check(c->mepp_ == 2, "TS 24.379 11.1.1.2.1.4 p5 3): a 4xx without an MCPTT-Info body: MEPP 2: in-progress");
  check(c->mpea_ == 3, "TS 24.379 11.1.1.2.1.4 p5 3): a 4xx without an MCPTT-Info body: MPEA back to MPEA 3");
}

void with_pre_session(Client &c);

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.2.1, the emergency private call over the pre-established session (the REFER, clause
// 6.2.8.3.2: MEPC 2, MEPP 4, with the alert MPEA 2). "On receiving a SIP 4xx response, SIP 5xx response or a SIP 6xx
// response to the SIP REFER request for an MCPTT emergency private call: 1) if the MCPTT emergency private call state
// is set to "MEPC 2: emergency-pc-requested", the MCPTT client shall perform the actions specified in clause 6.2.8.3.5
// [1) MEPC 1, 2) MEPP 4 -> MEPP 1, 3) <alert-ind> "true" sent: MPEA 1]; and 2) shall skip the remaining steps". "Upon
// receipt of a SIP re-INVITE request within the pre-established session targeted by the sent SIP REFER request, the
// MCPTT client: [...] 2) if the sent SIP REFER request was a request for an MCPTT emergency private call: a) if the
// MCPTT emergency private call state is set to "MEPC 2: emergency-pc-requested" or "MEPC 3: emergency-pc-granted": i)
// shall set the MCPTT emergency private priority state of the call to "MEPP 2: in-progress" if it was not already set;
// ii) shall set the MCPTT emergency private call state to "MEPC 3: emergency-pc-granted"; and iii) if the MCPTT private
// emergency alert state is set to "MPEA 2: emergency-alert-confirm-pending" and: A) if the SIP re-INVITE request
// contains an <alert-ind> element set to a value of "true" or does not contain an <alert-ind> element, shall set [...]
// "MPEA 3: emergency-alert-initiated"; or B) if [...] "false", shall set [...] "MPEA 1: no-alert"".
void test_emergency_private_call_refer() {
  const auto refer_call = [] {
    auto c = authorised_client();
    with_pre_session(*c);
    c->private_call(bob + " auto emergency alert");
    check(mcx::fake_sip::count("REFER") == 1 && c->call_over_pre_session(),
          "11.1.1.2.2.1: the emergency private call goes over the pre-established session (REFER)");
    check(c->mepc_ == 2 && c->mepp_ == 4 && c->mpea_ == 2, "6.2.8.3.2: the REFER sent: MEPC 2, MEPP 4, MPEA 2");
    return c;
  };
  // The REFER refused.
  auto c = refer_call();
  const auto invites = mcx::fake_sip::count("INVITE"), refers = mcx::fake_sip::count("REFER");
  harness::answer_last("REFER", harness::response(486));
  check(
      c->mepc_ == 1 && c->mepp_ == 1 && c->mpea_ == 1,
      "TS 24.379 11.1.1.2.2.1 p9 1): a 4xx to the REFER with MEPC 2: the actions of clause 6.2.8.3.5 (MEPC 1, MEPP 1, "
      "MPEA 1)");
  check(c->dialog_.empty() && mcx::fake_sip::count("INVITE") == invites && mcx::fake_sip::count("REFER") == refers,
        "TS 24.379 11.1.1.2.2.1 p9 2): a 4xx to the REFER: the remaining steps skipped (the call ended, nothing sent)");

  // The participating function's re-INVITE for the REFER (clause 6.3.2.1.8.x), its MCPTT-Info with <emergency-ind>
  // "true" and <alert-ind> "true", none, or "false".
  for (const std::optional<bool> alert :
       {std::optional<bool>(true), std::optional<bool>(), std::optional<bool>(false)}) {
    c = refer_call();
    harness::answer_last("REFER", harness::response(200));
    McpttInfo info;
    info.emergency = true;
    info.alert = alert;
    auto reinvite = request("INVITE", info, "pre-session-dialog");
    reinvite.remote_media = server_media(*c);
    const auto answer = c->pre_session_request(reinvite);
    check(answer && answer->status_code == 200, "11.1.1.2.2.1: the re-INVITE for the REFER answered 200 (OK)");
    check(c->mepp_ == 2, "TS 24.379 11.1.1.2.2.1 p10 2)a)i): the re-INVITE for the REFER: MEPP 2: in-progress");
    check(c->mepc_ == 3,
          "TS 24.379 11.1.1.2.2.1 p10 2)a)ii): the re-INVITE for the REFER: MEPC 3: emergency-pc-granted");
    if (alert != false)
      check(c->mpea_ == 3,
            "TS 24.379 11.1.1.2.2.1 p10 2)a)iii)A): MPEA 2, <alert-ind> true or none: MPEA 3: emergency-alert-initiated");
    else
      check(c->mpea_ == 1, "TS 24.379 11.1.1.2.2.1 p10 2)a)iii)B): MPEA 2, <alert-ind> false: MPEA 1: no-alert");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.3.8 (the cancel of the emergency private call state by a third party, the other user having
// started the emergency): "2) shall set the MCPTT emergency private priority state of the MCPTT emergency private call
// to "MEPP 3: cancel-pending"".
void test_third_party_cancel() {
  auto c = authorised_client();
  in_private_call(*c, 1, 2, 1);
  c->private_emergency_offered_ = true; // bob's emergency private call (clause 11.1.1.2.1.2)
  c->third_party_cancel(false, {});
  check(c->mepp_ == 3, "TS 24.379 6.2.8.3.8 2): MEPP 2 -> MEPP 3: cancel-pending");
  const auto *sent = mcx::fake_sip::last("re-INVITE");
  check(sent && !sent->parts.empty() && mcx::parse_mcptt_info(sent->parts.front().body).emergency == false,
        "6.2.8.3.8 1): the re-INVITE says <emergency-ind> false");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 6.2.8.3.7 (an INFO in the dialog of the priority private call): "1) if [...] "MPEA 2:
// emergency-alert-confirm-pending": [...] b) if the <alert-ind> element set to a value of "true", shall set [...]
// "MPEA 3: emergency-alert-initiated"; and 2) if [...] "MPEA 4: Emergency-alert-cancel-pending": a) if the <alert-ind>
// element is set to a value of "true", shall set [...] "MPEA 3: emergency-alert-initiated"; and b) if [...] "false",
// shall set [...] "MPEA 1: no-alert"."
void test_private_priority_info() {
  const auto info_with_alert = [](bool alert) {
    McpttInfo info;
    info.alert = alert;
    info.emergency = true;
    return request("INFO", info, "private-dialog", {{"Info-Package", "g.3gpp.mcptt-info"}});
  };
  struct Case {
    int from;
    bool alert;
    int to;
    const char *what;
  };
  for (const auto &[from, alert, to, what] :
       {Case{2, true, 3, "TS 24.379 6.2.8.3.7 1)b): MPEA 2, <alert-ind> true -> MPEA 3: emergency-alert-initiated"},
        Case{2, false, 1, "TS 24.379 6.2.8.3.7 1)a): MPEA 2, <alert-ind> false -> MPEA 1: no-alert"},
        Case{4, true, 3, "TS 24.379 6.2.8.3.7 2)a): MPEA 4, <alert-ind> true -> MPEA 3: emergency-alert-initiated"},
        Case{4, false, 1, "TS 24.379 6.2.8.3.7 2)b): MPEA 4, <alert-ind> false -> MPEA 1: no-alert"}}) {
    auto c = authorised_client();
    in_private_call(*c, 3, 2, from);
    const auto answer = c->private_priority_info(info_with_alert(alert));
    check(answer.status_code == 200 && c->mpea_ == to, what);
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.3 (a re-INVITE for an existing private call): "1) if [...] <emergency-ind> [...] "true":
// [...] b) shall set the MCPTT emergency private priority state to "MEPP 2: in-progress" for this private call; 2) if
// [...] "false": a) [...] iii) if [...] an <originated-by> element: [...] B) if the MCPTT ID contained in the
// <originated-by> element is the MCPTT ID of the receiving MCPTT user, shall set the MCPTT emergency alert state to
// "MPEA 1: no-alert"; b) shall set [...] "MEPP 1: no-emergency" for this private call; and c) if the MCPTT emergency
// private call state of the call is set to "MEPC 3: emergency-call-granted", shall set [...] "MEPC 1:
// emergency-pc-capable"".
void test_private_call_reinvite() {
  const auto reinvite = [](Client &c, bool emergency, std::optional<bool> alert, const std::string &originated_by) {
    McpttInfo info;
    info.session_type = "private";
    info.request_uri = alice;
    info.calling_user = bob;
    info.emergency = emergency;
    info.alert = alert;
    info.originated_by = originated_by;
    auto message = request("INVITE", info, "private-dialog");
    message.remote_media = *c.remote_;
    return c.private_call_reinvite(message);
  };
  auto c = authorised_client();
  in_private_call(*c, 1, 1, 1);
  check(reinvite(*c, true, false, {}).status_code == 200, "11.1.1.2.1.3 5): the upgrade accepted");
  check(c->mepp_ == 2, "TS 24.379 11.1.1.2.1.3 1)b): <emergency-ind> true: MEPP 2: in-progress");
  check(reinvite(*c, false, std::nullopt, {}).status_code == 200, "11.1.1.2.1.3 5): the downgrade accepted");
  check(c->mepp_ == 1, "TS 24.379 11.1.1.2.1.3 2)b): <emergency-ind> false: MEPP 1: no-emergency");

  // This client's own emergency private call with its alert (MEPC 3, MEPP 2, MPEA 3), cancelled by bob as a third
  // party (clause 6.2.8.3.8 at bob: <alert-ind> false, <originated-by> alice).
  c = authorised_client();
  in_private_call(*c, 3, 2, 3);
  c->private_alerts_.insert(alice);
  check(reinvite(*c, false, false, alice).status_code == 200, "11.1.1.2.1.3 5): the third-party cancel accepted");
  check(c->mepp_ == 1, "TS 24.379 11.1.1.2.1.3 2)b): MEPP 1: no-emergency");
  check(c->mpea_ == 1, "TS 24.379 11.1.1.2.1.3 2)a)iii)B): <originated-by> is this user: MPEA 3 -> MPEA 1: no-alert");
  check(c->mepc_ == 1, "TS 24.379 11.1.1.2.1.3 2)c): MEPC 3: emergency-pc-granted -> MEPC 1: emergency-pc-capable");

  // <originated-by> another user: this client's alert state stays (2)a)iii)B) applies to the receiving user only).
  c = authorised_client();
  in_private_call(*c, 3, 2, 3);
  check(reinvite(*c, false, false, carol).status_code == 200, "11.1.1.2.1.3 5): the downgrade accepted");
  check(c->mpea_ == 3 && c->mepc_ == 1,
        "TS 24.379 11.1.1.2.1.3 2)a)iii)B), 2)c): <originated-by> another user: MPEA 3 kept; MEPC 3 -> MEPC 1");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.3 ("covers both on-demand session and pre-established sessions"), items 5) and 5A) for a
// re-INVITE without <emergency-ind> (items 1) and 2) apply only "if" it carries one): "5) shall accept the SIP
// re-INVITE request and generate a SIP 200 (OK) response [...]; 5A) shall, if the incoming SIP re-INVITE request
// contains a <transfer-announced-ind> element set to a value of "true" in the <anyExt> element [...], set the value of
// the <replaces-header-value> element [...] to the following value: The Call-ID header field, and the value of the
// from-tag [...] contained in the incoming SIP INVITE request. The value of the to-tag is the one set by the MCPTT
// client in the 200 (OK) response." The re-INVITE is the transferring user's of clause 11.1.8.2.3 3) a) (i): the
// <transfer-announced-ind> "true"; ii): "an SDP offer with the media parameters as currently established").
void test_private_call_reinvite_transfer() {
  const auto transfer_info = [] {
    McpttInfo info;
    info.session_type = "private";
    info.request_uri = alice;
    info.calling_user = bob;
    info.service["transfer-announced-ind"] = "true";
    return info;
  };
  // The <replaces-header-value> of the 200 (OK) (annex F.1.3 ad): Call-ID, from-tag and to-tag, ";"-delimited). The
  // stack's answer to a re-INVITE offer carries the response's parts only (not dialog_parts); the dialog's tags are
  // the fake engine's dialog_identifiers ("local-tag": this client's to-tag, "remote-tag": the re-INVITE's from-tag).
  const auto replaces = [](const SipResponse &answer) -> std::string {
    for (const auto &part : answer.parts) {
      const auto info = mcx::parse_mcptt_info(part.body);
      if (const auto value = info.service.find("replaces-header-value"); value != info.service.end())
        return value->second;
    }
    return {};
  };
  const auto reinvite = [](Client &c, const McpttInfo &info) {
    auto message = request("INVITE", info, "private-dialog");
    message.remote_media = *c.remote_;
    return c.private_call_reinvite(message);
  };
  {
    auto c = authorised_client();
    in_private_call(*c, 1, 1, 1);
    const auto answer = reinvite(*c, transfer_info());
    check(answer.status_code == 200 && answer.local_media,
          "TS 24.379 11.1.1.2.1.3 p2 5): a re-INVITE without <emergency-ind> (<transfer-announced-ind> true) accepted, "
          "200 (OK) with an SDP answer");
    check(replaces(answer) == "private-dialog;remote-tag;local-tag",
          "TS 24.379 11.1.1.2.1.3 p2 5A): <transfer-announced-ind> true: <replaces-header-value> Call-ID;from-tag of the "
          "re-INVITE;to-tag of the 200 (OK)");
    check(c->mepp_ == 1 && c->mepc_ == 1 && c->mpea_ == 1,
          "TS 24.379 11.1.1.2.1.3 p2 1), 2): no <emergency-ind>: the emergency states unchanged");
  }
  {
    // An emergency private call (MEPP 2) transferred: still in progress, the states unchanged.
    auto c = authorised_client();
    in_private_call(*c, 3, 2, 3);
    const auto answer = reinvite(*c, transfer_info());
    check(answer.status_code == 200 && !replaces(answer).empty() && c->mepp_ == 2 && c->mepc_ == 3 && c->mpea_ == 3,
          "TS 24.379 11.1.1.2.1.3 p2 5), 5A): the emergency private call's transfer re-INVITE accepted, MEPP 2 kept");
  }
  {
    // No <transfer-announced-ind> (or "false"): accepted, no <replaces-header-value>.
    auto c = authorised_client();
    in_private_call(*c, 1, 1, 1);
    auto info = transfer_info();
    info.service.clear();
    auto answer = reinvite(*c, info);
    check(answer.status_code == 200 && replaces(answer).empty(),
          "TS 24.379 11.1.1.2.1.3 p2 5), 5A): no <transfer-announced-ind>: accepted, no <replaces-header-value>");
    info.service["transfer-announced-ind"] = "false";
    answer = reinvite(*c, info);
    check(answer.status_code == 200 && replaces(answer).empty(),
          "TS 24.379 11.1.1.2.1.3 p2 5), 5A): <transfer-announced-ind> false: accepted, no <replaces-header-value>");
  }
  {
    // RFC 3264 section 6.1 with RFC 5359 section 2.1: a hold ("sendonly") answered "recvonly".
    auto c = authorised_client();
    in_private_call(*c, 1, 1, 1);
    auto message = request("INVITE", transfer_info(), "private-dialog");
    message.remote_media = *c->remote_;
    message.remote_media->direction = "sendonly";
    const auto answer = c->private_call_reinvite(message);
    check(answer.status_code == 200 && answer.local_media && answer.local_media->direction == "recvonly",
          "TS 24.379 11.1.1.2.1.3 p2 5), 6): a hold re-INVITE accepted, the answer recvonly (RFC 3264 6.1)");
  }
  {
    // Still refused (488): a re-INVITE that names another call, or changes the media as currently established.
    auto c = authorised_client();
    in_private_call(*c, 1, 1, 1);
    auto info = transfer_info();
    info.request_uri = carol;
    check(reinvite(*c, info).status_code == 488, "11.1.1.2.1.3: a re-INVITE for another user refused");
    info = transfer_info();
    info.calling_group = "sip:group@mcx.test";
    check(reinvite(*c, info).status_code == 488, "11.1.1.2.1.3: a re-INVITE naming a group refused");
    info = transfer_info();
    info.session_type = "prearranged";
    check(reinvite(*c, info).status_code == 488, "11.1.1.2.1.3: a re-INVITE of a group session type refused");
    auto message = request("INVITE", transfer_info(), "private-dialog");
    message.remote_media = *c->remote_;
    message.remote_media->audio_port += 2;
    check(c->private_call_reinvite(message).status_code == 488,
          "11.1.8.2.3 3)a)ii): a re-INVITE changing the media as currently established refused");
  }
  {
    // Over the pre-established session (the private call by REFER, clause 11.1.1.2.2.1).
    auto c = authorised_client();
    with_pre_session(*c);
    c->private_call(bob + " auto");
    check(mcx::fake_sip::count("REFER") == 1 && c->call_over_pre_session(),
          "11.1.1.2.2.1: the private call goes over the pre-established session (REFER)");
    harness::answer_last("REFER", harness::response(200));
    auto message = request("INVITE", transfer_info(), "pre-session-dialog");
    message.remote_media = server_media(*c);
    const auto answer = c->pre_session_request(message);
    check(answer && answer->status_code == 200 && replaces(*answer) == "pre-session-dialog;remote-tag;local-tag",
          "TS 24.379 11.1.1.2.1.3 p2 5), 5A), 7): over the pre-established session: accepted, <replaces-header-value> "
          "Call-ID;from-tag;to-tag");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.8.2.3, the requesting side. Step 2: the call with bob held (step 1, RFC 5359 section 2.1),
// carol called with <transfer-announced-ind> (a)), her dialog from the 200 (OK) (b)). Step 3, "If the requesting MCPTT
// user already has a call to the target MCPTT user established": the transfer of carol to bob, this client's held
// call: the call with carol held (step 1), "a) shall generate a SIP re-INVITE request [...] i) shall include a
// <transfer-announced-ind> element [...] set to a value of "true": and ii) shall include an SDP offer with the media
// parameters as currently established"; "c) if present in the the 200 (OK) response [...], shall provide the content
// of the <replaces-header-value> element [...] to the procedure in clause 11.1.8.2.1"; "d) if no
// <replaces-header-value> element was received [...], should indicate to the requesting MCPTT user failure of
// invoking the private call transfer request and shall not continue with the rest of the steps". Over the
// pre-established session (clause 11.1.1.2.2) step 2 b)'s value comes in the REFER's 2xx.
void test_announced_transfer_existing() {
  const auto service_of = [](const mcx::fake_sip::Sent *sent) {
    McpttInfo info;
    if (sent)
      for (const auto &part : sent->parts)
        if (part.content_type == mcptt_mime) info = mcx::parse_mcptt_info(part.body);
    return info;
  };
  const auto answer_with = [](const char *method, const std::string &replaces) {
    McpttInfo info;
    if (!replaces.empty()) info.service["replaces-header-value"] = replaces;
    return harness::answer_last(method, harness::response(200, {}, replaces.empty() ? "" : mcx::mcptt_info_xml(info)));
  };
  // Step 2 to carol, then step 3 to bob; true once the re-INVITE in bob's call was sent.
  const auto announcing = [&](Client &c) {
    in_private_call(c, 1, 1, 1);
    c.private_service_command("transfer " + carol + " announced");
    answer_with("re-INVITE", {});
    run_jobs(c);
    check(c.held_ && c.held_->private_peer == bob && c.dialog_ != "private-dialog",
          "TS 24.379 11.1.8.2.3 1), 2) a): bob's call held, carol called");
    answer_with("INVITE", "carol-call;carol-from;carol-to");
    check(c.announced_replaces_ == "carol-call;carol-from;carol-to",
          "TS 24.379 11.1.8.2.3 2) b): carol's dialog from the 200 (OK)");
    const auto carol_call = c.dialog_;
    c.remote_ = server_media(c);
    c.status_["call_state"] = "active";
    const auto reinvites = mcx::fake_sip::count("re-INVITE");
    c.private_service_command("transfer " + bob + " announced");
    const auto *hold = mcx::fake_sip::last("re-INVITE");
    check(mcx::fake_sip::count("re-INVITE") == reinvites + 1 && hold->dialog == carol_call && hold->media &&
              hold->media->direction == "sendonly",
          "TS 24.379 11.1.8.2.3 1): the call with carol, the new transferred user, put on hold");
    answer_with("re-INVITE", {});
    run_jobs(c);
    const auto *announce = mcx::fake_sip::last("re-INVITE");
    const auto info = service_of(announce);
    check(mcx::fake_sip::count("re-INVITE") == reinvites + 2 && announce->dialog == "private-dialog" &&
              info.service.contains("transfer-announced-ind") && info.service.at("transfer-announced-ind") == "true" &&
              announce->media && announce->media->direction == "sendonly" &&
              announce->media->audio_port == c.local_.audio_port,
          "TS 24.379 11.1.8.2.3 3) a) i), ii), b): a re-INVITE in bob's call, <transfer-announced-ind> true, the media "
          "as established (held)");
    return carol_call;
  };
  {
    auto c = authorised_client();
    const auto carol_call = announcing(*c);
    answer_with("re-INVITE", "private-dialog;bob-from;bob-to");
    run_jobs(*c);
    check(c->dialog_ == "private-dialog" && c->held_ && c->held_->dialog == carol_call &&
              c->announced_target_ == bob && c->announced_replaces_ == "private-dialog;bob-from;bob-to" &&
              c->status_["announced_transfer"].value("existing", false),
          "TS 24.379 11.1.8.2.3 3) c): bob's dialog for the transfer of carol, the held call");
    c->private_service_command("transfer " + bob + " complete");
    const auto *message = mcx::fake_sip::last("MESSAGE");
    check(message && message->body.find("transfer-private-call-request") != std::string::npos &&
              message->body.find("<replaces-header-value>private-dialog;bob-from;bob-to</replaces-header-value>") !=
                  std::string::npos &&
              message->body.find("<mcptt-called-party-id type=\"Normal\"><mcpttURI>" + bob) != std::string::npos &&
              message->body.find("<entry uri=\"" + carol + "\"/>") != std::string::npos,
          "TS 24.379 11.1.8.2.3 3) c), 11.1.8.2.1 3) d) ii) C): the transfer request to carol names bob and his dialog");
    harness::answer_last("MESSAGE", harness::response(200));
    const auto byes = mcx::fake_sip::count("BYE");
    c->service_message(
        service_info(carol, {{"response-type", "transfer-private-call-response"}, {"transfer-call-outcome", "success"}}));
    check(mcx::fake_sip::count("BYE") == byes + 2 && !c->held_ && c->announced_target_.empty() &&
              !c->announced_existing_,
          "TS 24.379 11.1.8.2.1 2), 2) a): the transfer done: both calls ended");
  }
  {
    // 3) d): no <replaces-header-value>: the failure indicated, carol's call taken off hold, the transfer before kept.
    auto c = authorised_client();
    const auto carol_call = announcing(*c);
    answer_with("re-INVITE", {});
    run_jobs(*c);
    const auto *resume = mcx::fake_sip::last("re-INVITE");
    check(c->dialog_ == carol_call && c->held_ && c->held_->dialog == "private-dialog" &&
              c->announced_target_ == carol && c->announced_replaces_ == "carol-call;carol-from;carol-to" &&
              resume->dialog == carol_call && resume->media && resume->media->direction == "sendrecv",
          "TS 24.379 11.1.8.2.3 3) d): no <replaces-header-value>: failure, carol's call resumed, the transfer of bob "
          "to carol as before");
  }
  {
    // A refused re-INVITE, the same.
    auto c = authorised_client();
    const auto carol_call = announcing(*c);
    harness::answer_last("re-INVITE", harness::response(488));
    run_jobs(*c);
    check(c->dialog_ == carol_call && c->held_ && c->held_->dialog == "private-dialog" && c->announced_target_ == carol,
          "TS 24.379 11.1.8.2.3 3) d): the re-INVITE refused: carol's call resumed");
  }
  {
    // Cancelled: no call ended (the call with bob is not one step 2 a) placed), the roles swapped back.
    auto c = authorised_client();
    const auto carol_call = announcing(*c);
    answer_with("re-INVITE", "private-dialog;bob-from;bob-to");
    run_jobs(*c);
    const auto byes = mcx::fake_sip::count("BYE");
    c->private_service_command("transfer " + bob + " cancel");
    check(mcx::fake_sip::count("BYE") == byes && c->dialog_ == carol_call && c->held_ &&
              c->held_->dialog == "private-dialog" && c->announced_target_ == carol &&
              c->announced_replaces_ == "carol-call;carol-from;carol-to" && !c->announced_existing_,
          "TS 24.379 11.1.8.2.3 3): the announcement withdrawn, no call ended, the transfer of bob to carol as before");
  }
  {
    // Step 2 b) over the pre-established session: the target's dialog in the REFER's 2xx.
    auto c = authorised_client();
    with_pre_session(*c);
    in_private_call(*c, 1, 1, 1);
    c->private_service_command("transfer " + carol + " announced");
    answer_with("re-INVITE", {});
    run_jobs(*c);
    check(c->call_over_pre_session() && c->held_, "TS 24.379 11.1.8.2.3 2) a): carol called over the session (REFER)");
    answer_with("REFER", "carol-call;carol-from;carol-to");
    check(c->announced_replaces_ == "carol-call;carol-from;carol-to" &&
              c->status_["announced_transfer"].value("replaces", false),
          "TS 24.379 11.1.8.2.3 2) b): over the session, carol's dialog from the REFER's 2xx");
    // The transfer done: the call with carol, over the session, is left by REFER "BYE" (clauses 11.1.3.1.2.1, 6.2.5.2).
    c->session_uri_ = "sip:carol-call@mcx.test";
    c->status_["call_state"] = "active";
    c->private_service_command("transfer " + carol + " complete");
    harness::answer_last("MESSAGE", harness::response(200));
    const auto byes = mcx::fake_sip::count("BYE");
    const auto refers = mcx::fake_sip::count("REFER");
    c->service_message(
        service_info(bob, {{"response-type", "transfer-private-call-response"}, {"transfer-call-outcome", "success"}}));
    const auto *leave = mcx::fake_sip::last("REFER");
    check(mcx::fake_sip::count("BYE") == byes + 1 && mcx::fake_sip::count("REFER") == refers + 1 &&
              std::string(mcx::get_header(leave->headers, "Refer-To")).find("sip:carol-call@mcx.test") !=
                  std::string::npos &&
              std::string(mcx::get_header(leave->headers, "Refer-To")).find("method=BYE") != std::string::npos,
          "TS 24.379 11.1.8.2.1 2), 2) a): bob's call ended by BYE, carol's over the session by REFER \"BYE\"");
  }
  {
    // The held call over the session: held in the session's dialog (clause 11.1.1.2.1.5), the target called on demand,
    // and once the transfer is done left by REFER "BYE" naming its MCPTT session identity.
    auto c = authorised_client();
    with_pre_session(*c);
    c->private_call(bob + " auto");
    harness::answer_last("REFER", harness::response(200));
    check(c->call_over_pre_session(), "TS 24.379 11.1.1.2.2.1: the call with bob over the session");
    c->remote_ = server_media(*c);
    c->session_uri_ = "sip:bob-call@mcx.test";
    c->status_["call_state"] = "active";
    c->private_service_command("transfer " + carol + " announced");
    const auto *hold = mcx::fake_sip::last("re-INVITE");
    check(hold && hold->dialog == "pre-session-dialog" && hold->media && hold->media->direction == "sendonly",
          "TS 24.379 11.1.8.2.3 1): bob's call over the session held in the session's dialog");
    answer_with("re-INVITE", {});
    run_jobs(*c);
    check(c->held_ && c->held_->dialog.starts_with("pre-call-") && !c->call_over_pre_session() &&
              mcx::fake_sip::count("INVITE") == 1,
          "TS 24.379 11.1.8.2.3 2) a): carol called on demand, the session being in use");
    answer_with("INVITE", "carol-call;carol-from;carol-to");
    c->remote_ = server_media(*c);
    c->status_["call_state"] = "active";
    c->private_service_command("transfer " + carol + " complete");
    harness::answer_last("MESSAGE", harness::response(200));
    const auto byes = mcx::fake_sip::count("BYE");
    const auto refers = mcx::fake_sip::count("REFER");
    c->service_message(
        service_info(bob, {{"response-type", "transfer-private-call-response"}, {"transfer-call-outcome", "success"}}));
    const auto *leave = mcx::fake_sip::last("REFER");
    check(mcx::fake_sip::count("BYE") == byes + 1 && mcx::fake_sip::count("REFER") == refers + 1 && !c->held_ &&
              std::string(mcx::get_header(leave->headers, "Refer-To")).find("sip:bob-call@mcx.test") !=
                  std::string::npos &&
              std::string(mcx::get_header(leave->headers, "Refer-To")).find("method=BYE") != std::string::npos,
          "TS 24.379 11.1.8.2.1 2) a): the held call over the session left by REFER \"BYE\", carol's by BYE");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.2 (a first-to-answer invitation): "3) [...] b) if the session was established with a
// <session-type> of "first-to-answer"; shall temporarily save the current value of the MCPTT emergency private priority
// (MEPP) state; c) shall set the MCPTT emergency private priority state to "MEPP 2: in-progress" for this private
// call" (an emergency invitation); on a CANCEL "2) [...] a) shall restore the MCPTT emergency private priority (MEPP)
// state to the temporary [...] value; and b) shall discard the temporary [...] value"; on a BYE with <release-reason>
// "not selected for call" "1) a) i) if a temporary [...] value was saved in step 3) b) above, shall restore the [...]
// (MEPP) state to the temporary [...] value saved in step 3) b) above".
// The client accepts an invitation only when it has no call (486 otherwise), so the saved MEPP is that of no private
// call: "MEPP 1: no-emergency".
void test_first_to_answer_mepp() {
  const auto invitation = [](Client &c, bool emergency) {
    McpttInfo info;
    info.session_type = "first-to-answer";
    info.request_uri = alice;
    info.calling_user = bob;
    if (emergency) info.emergency = true;
    auto message = request("INVITE", info, "fta-dialog", {{"Priv-Answer-Mode", "Manual"}});
    message.remote_media = server_media(c);
    return c.incoming_private(message, mcx::message_info(message));
  };
  // CANCEL before the user answers.
  auto c = authorised_client();
  const auto saved = c->mepp_;
  const auto ringing = invitation(*c, true);
  check(ringing.status_code == 180, "11.1.1.2.1.2: the first-to-answer invitation rings (Priv-Answer-Mode Manual)");
  check(c->saved_mepp_ == saved, "TS 24.379 11.1.1.2.1.2 3)b): the current MEPP saved");
  check(c->mepp_ == 2, "TS 24.379 11.1.1.2.1.2 3)c): MEPP 2: in-progress for this private call");
  c->call_state("fta-dialog", SipCallState::disconnected, 487); // the CANCEL ends the early dialog
  check(c->mepp_ == saved, "TS 24.379 11.1.1.2.1.2 p3 2)a): the CANCEL: MEPP restored to the saved value");
  check(!c->saved_mepp_, "TS 24.379 11.1.1.2.1.2 p3 2)b): the CANCEL: the saved value discarded");

  // BYE "not selected for call" after the user answered.
  c = authorised_client();
  invitation(*c, true);
  c->status_["call_state"] = "active"; // answered
  McpttInfo bye_info;
  bye_info.release_reason = "not selected for call";
  check(c->incoming_clear_bye(request("BYE", bye_info, "fta-dialog")).status_code == 200, "the BYE answered");
  c->call_state("fta-dialog", SipCallState::disconnected, 200);
  check(c->mepp_ == saved && !c->saved_mepp_,
        "TS 24.379 11.1.1.2.1.2 p4 1)a)i): the BYE, not selected for call: MEPP restored to the value saved in 3)b)");
}

//==============================================================================
// Private call call-back (TS 24.379 clause 11.1.5)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.5.2.1: "7) shall store a "PCCB requesting client entry" containing the MCPTT ID of the
// targeted user and: a) if the request is a private call call-back request, shall set the private call call-back
// requesting client state to "PCCB-I2: confirm-pending"; and b) if the request is a private call call-back cancel
// request, shall set [...] "PCCB-I4: cancel-pending""; "On receiving a SIP 4xx response [...] shall set [...] to
// "PCCB-I1: no-call-back", shall delete the "PCCB requesting client entry""; on the call-back response with "PCCB-I2:
// confirm-pending", "shall set [...] "PCCB-I3: confirmed""; on the call-back cancel response with "PCCB-I4:
// cancel-pending", "shall set [...] "PCCB-I1: no-call-back" and shall delete the "PCCB requesting client entry"".
void test_callback_requesting_entry() {
  auto c = authorised_client();
  c->private_service_command("callback " + bob + " high");
  check(c->pccb_requesting_.contains(bob), "TS 24.379 11.1.5.2.1 7): a PCCB requesting client entry for the target");
  check(c->pccb_requesting_.value(bob, "") == "PCCB-I2: confirm-pending",
        "TS 24.379 11.1.5.2.1 7)a): call-back request: PCCB-I2: confirm-pending");
  harness::answer_last("MESSAGE", harness::response(200));
  check(c->pccb_requesting_.value(bob, "") == "PCCB-I2: confirm-pending", "11.1.5.2.1: the 2xx leaves PCCB-I2");
  c->service_message(service_info(bob, {{"response-type", "private-call-call-back-response"}}));
  check(c->pccb_requesting_.value(bob, "") == "PCCB-I3: confirmed",
        "TS 24.379 11.1.5.2.1 p6: the call-back response: PCCB-I2 -> PCCB-I3: confirmed");
  c->private_service_command("callback-cancel " + bob);
  check(c->pccb_requesting_.value(bob, "") == "PCCB-I4: cancel-pending",
        "TS 24.379 11.1.5.2.1 7)b): call-back cancel request: PCCB-I4: cancel-pending");
  harness::answer_last("MESSAGE", harness::response(200));
  c->service_message(service_info(bob, {{"response-type", "private-call-call-back-cancel-response"}}));
  check(!c->pccb_requesting_.contains(bob),
        "TS 24.379 11.1.5.2.1 p7: the call-back cancel response: PCCB-I4 -> PCCB-I1, the entry deleted");

  // 4xx-6xx to the MESSAGE.
  c = authorised_client();
  c->private_service_command("callback " + carol);
  harness::answer_last("MESSAGE", harness::response(404));
  check(
      !c->pccb_requesting_.contains(carol),
      "TS 24.379 11.1.5.2.1 p5: a 4xx-6xx to the MESSAGE: PCCB-I1: no-call-back, the requesting client entry deleted");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.5.2.2 (the target of a call-back request): "1) shall store a "PCCB target client entry"
// containing: a) the MCPTT ID set to the MCPTT ID contained in the <mcptt-calling-user-id> element [...]; b) the
// private call call-back receiving client state set to "PCCB-I2: private-call-pending" (the target client states are
// PCCB-R1/PCCB-R2, annex G; the item's "PCCB-I2" label is the spec's, its state name "private-call-pending"); c) the
// urgency set to the value of the <urgency-ind> element [...]; and d) the time-of-request set to the value of the
// <time-of-request> element"; on a call-back cancel request with "PCCB-R2: private-call-pending" "shall set [...]
// "PCCB-R1: no-call-back" and shall delete the "PCCB target client entry"".
void test_callback_target_entry() {
  auto c = authorised_client();
  c->service_message(service_info(bob, {{"request-type", "private-call-call-back-request"},
                                        {"urgency-ind", "high"},
                                        {"time-of-request", "2026-12-01T10:00:00"}}));
  check(c->pccb_target_.contains(bob), "TS 24.379 11.1.5.2.2 1)a): the entry of the <mcptt-calling-user-id>");
  const auto entry = c->pccb_target_.value(bob, mcx::Json::object());
  check(entry.value("state", "").ends_with("private-call-pending"),
        "TS 24.379 11.1.5.2.2 1)b): the state private-call-pending (PCCB-R2)");
  check(entry.value("urgency", "") == "high", "TS 24.379 11.1.5.2.2 1)c): the urgency of <urgency-ind>");
  check(entry.value("time", "") == "2026-12-01T10:00:00", "TS 24.379 11.1.5.2.2 1)d): the <time-of-request>");
  c->service_message(service_info(bob, {{"request-type", "private-call-call-back-cancel-request"}}));
  check(!c->pccb_target_.contains(bob),
        "TS 24.379 11.1.5.2.2 p2: the cancel request: PCCB-R2 -> PCCB-R1, the target client entry deleted");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.5.2.3: "Upon sending a SIP 200 (OK) response to the request for establishment of a private
// call [...], if the "PCCB requesting client entry" of the target MCPTT user contains [...] "PCCB-I3: confirmed", then
// the requesting MCPTT client shall set [...] "PCCB-I1: no-call-back" and shall delete the "PCCB requesting client
// entry"" and "Upon receiving a SIP 2xx response to the SIP INVITE request [...] for establishment of the private call
// [...], if the "PCCB target client entry" of the requesting MCPTT user contains [...] "PCCB-R2: private-call-pending",
// then the target MCPTT client shall set [...] "PCCB-R1: no-call-back" and shall delete the "PCCB target client
// entry"".
void test_callback_fulfilment() {
  const auto call_from_bob = [](Client &c, const char *mode) {
    McpttInfo info;
    info.session_type = "private";
    info.request_uri = alice;
    info.calling_user = bob;
    auto message = request("INVITE", info, "bob-call", {{"Answer-Mode", mode}});
    message.remote_media = server_media(c);
    return c.incoming_private(message, mcx::message_info(message));
  };
  // The requesting client answers bob's call (automatic commencement: the 200 (OK) at once).
  auto c = authorised_client();
  c->pccb_requesting_[bob] = "PCCB-I3: confirmed";
  check(call_from_bob(*c, "Auto").status_code == 200, "11.1.5.2.3: bob's call answered 200 (OK)");
  check(!c->pccb_requesting_.contains(bob),
        "TS 24.379 11.1.5.2.3 p2: the 200 (OK) sent: PCCB-I3 -> PCCB-I1, the requesting client entry deleted");
  // Manual commencement: the call rings; no 200 (OK) has been sent yet.
  c = authorised_client();
  c->pccb_requesting_[bob] = "PCCB-I3: confirmed";
  check(call_from_bob(*c, "Manual").status_code == 180, "11.1.5.2.3: bob's call rings (manual commencement)");
  check(c->pccb_requesting_.value(bob, "") == "PCCB-I3: confirmed",
        "TS 24.379 11.1.5.2.3 (200 (OK) sent): the entry kept until the 200 (OK) is sent");
  c->answer_command("answer");
  const auto *answered = mcx::fake_sip::last("ANSWER");
  check(answered && answered->response.status_code == 200 && !c->pccb_requesting_.contains(bob),
        "TS 24.379 11.1.5.2.3 p2: the 200 (OK) sent on the user's answer: PCCB-I3 -> PCCB-I1, the entry deleted");
  // Declined (480 "110 user declined the call invitation"): no 200 (OK) is sent, the call-back stays confirmed.
  c = authorised_client();
  c->pccb_requesting_[bob] = "PCCB-I3: confirmed";
  call_from_bob(*c, "Manual");
  c->answer_command("reject");
  check(c->pccb_requesting_.value(bob, "") == "PCCB-I3: confirmed",
        "TS 24.379 11.1.5.2.3: a declined call sends no 200 (OK): the entry kept");

  // The target client calls bob back; bob's 2xx fulfils the request.
  c = authorised_client();
  c->pccb_target_[bob] = {{"state", "PCCB-R2: private-call-pending"}, {"urgency", "normal"}, {"time", ""}};
  c->private_call(bob + " auto");
  check(c->pccb_target_.contains(bob), "11.1.5.2.3: the entry kept while the INVITE is pending");
  harness::answer_last("INVITE", harness::response(200));
  check(!c->pccb_target_.contains(bob),
        "TS 24.379 11.1.5.2.3 p3: the 2xx received: PCCB-R2 -> PCCB-R1, the target client entry deleted");
}

//==============================================================================
// Remotely initiated call, transfer and forwarding outcomes (TS 24.379 clauses 11.1.7.2.1, 11.1.8.2.1, 11.1.9.2.1)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.7.2.1: "Upon receiving a "SIP MESSAGE request for remotely initiated private call response
// for terminating client", the MCPTT client: 1) shall determine the success or failure of the sent remotely initiated
// private call request from the value of the <remotely-initiated-call-outcome> element"; clause 11.1.8.2.1 the same
// with <transfer-call-outcome>, clause 11.1.9.2.1 with <forwarding-call-outcome>.
void test_service_outcomes() {
  auto c = authorised_client();
  c->private_service_command("remote-call " + bob + " " + carol);
  harness::answer_last("MESSAGE", harness::response(200));
  c->service_message(service_info(bob, {{"response-type", "remotely-initiated-private-call-response"},
                                        {"remotely-initiated-call-outcome", "fail"}}));
  check(c->service_outcomes_.value("remotely-initiated-private-call-response", "") == "fail",
        "TS 24.379 11.1.7.2.1 1): <remotely-initiated-call-outcome> fail: the request failed");
  c->service_message(service_info(bob, {{"response-type", "remotely-initiated-private-call-response"},
                                        {"remotely-initiated-call-outcome", "success"}}));
  check(c->service_outcomes_.value("remotely-initiated-private-call-response", "") == "success",
        "TS 24.379 11.1.7.2.1 1): <remotely-initiated-call-outcome> success: the request succeeded");

  // Transfer: the outcome decides whether this client's call with the transferred user ends (clause 11.1.8.2.1).
  c = authorised_client();
  in_private_call(*c, 1, 1, 1);
  c->private_service_command("transfer " + carol);
  harness::answer_last("MESSAGE", harness::response(200));
  const auto byes = mcx::fake_sip::count("BYE");
  c->service_message(
      service_info(bob, {{"response-type", "transfer-private-call-response"}, {"transfer-call-outcome", "fail"}}));
  check(c->service_outcomes_.value("transfer-private-call-response", "") == "fail" &&
            mcx::fake_sip::count("BYE") == byes,
        "TS 24.379 11.1.8.2.1 1): <transfer-call-outcome> fail: the transfer failed, the call kept");
  c->service_message(
      service_info(bob, {{"response-type", "transfer-private-call-response"}, {"transfer-call-outcome", "success"}}));
  check(c->service_outcomes_.value("transfer-private-call-response", "") == "success" &&
            mcx::fake_sip::count("BYE") == byes + 1,
        "TS 24.379 11.1.8.2.1 1): <transfer-call-outcome> success: the transfer succeeded (the call released)");

  // Forwarding.
  c = authorised_client();
  c->service_message(
      service_info(bob, {{"response-type", "forward-private-call-response"}, {"forwarding-call-outcome", "success"}}));
  check(c->service_outcomes_.value("forward-private-call-response", "") == "success",
        "TS 24.379 11.1.9.2.1 1): <forwarding-call-outcome> success: the forwarding succeeded");
  c->service_message(
      service_info(bob, {{"response-type", "forward-private-call-response"}, {"forwarding-call-outcome", "fail"}}));
  check(c->service_outcomes_.value("forward-private-call-response", "") == "fail",
        "TS 24.379 11.1.9.2.1 1): <forwarding-call-outcome> fail: the forwarding failed");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.7.2.2, a "SIP MESSAGE request for remotely initiated private call request for terminating
// client" with <notify-remote-user> "false". On-demand: "3) [...] with the following clarifications: a) if the
// <notify-remote-user> element [...] is set to a value of "false": i) shall not indicate to the remote MCPTT user that a
// remotely initiated private call request to call the identified MCPTT user has been received; and ii) if a SIP 180
// (Ringing) response or SIP 183 (Session Progress) response is received to the to the sent SIP INVITE request, shall not
// give any indication to the remote MCPTT user that the remotely initiated private call origination is in progress".
// Over the pre-established session: "4) [...] a) [...] i) [the same]; and ii) shall not give any indication to the
// remote MCPTT user that the remotely initiated private call origination is in progress". The remote MCPTT user is
// this client's user; the indications are the client's event stream and call state (indicates_progress).
void test_remote_call_silent() {
  const auto silent_request = [] {
    auto info = service_info(bob, {{"request-type", "remotely-initiated-private-call-request"},
                                   {"notify-remote-user", "false"},
                                   {"ric-commencement-mode", "auto-mode"}});
    info.called_party = carol;
    return info;
  };
  const auto in_progress = [](const Client &c, const std::vector<std::string> &kinds) {
    const auto state = c.status_.value("call_state", "");
    return indicates_progress(kinds) || state == "calling" || state == "progress" || state == "ringing" ||
           contains(kinds, "private_call_requested");
  };
  for (const bool over_session : {false, true}) {
    auto c = authorised_client();
    if (over_session) with_pre_session(*c);
    const auto received = events_of([&] { c->service_message(silent_request()); });
    std::vector<std::string> placed;
    placed = events_of([&] { run_jobs(*c); });
    const bool sent = over_session ? mcx::fake_sip::count("REFER") == 1 : mcx::fake_sip::count("INVITE") == 1;
    check(sent, "11.1.7.2.2: the requested private call placed");
    if (!over_session) {
      check(!contains(received, "private_service_request"),
            "TS 24.379 11.1.7.2.2 p1 3)a), 3)a)i): <notify-remote-user> false: no indication that the remotely "
            "initiated private call request has been received");
      const auto progress = events_of([&] {
        harness::answer_last("INVITE", harness::response(180));
        harness::answer_last("INVITE", harness::response(183));
      });
      check(!in_progress(*c, placed) && !in_progress(*c, progress),
            "TS 24.379 11.1.7.2.2 p1 3)a)ii): <notify-remote-user> false, 180 and 183 received: no indication that "
            "the remotely initiated private call origination is in progress");
    } else {
      check(!contains(received, "private_service_request"),
            "TS 24.379 11.1.7.2.2 p1 4)a), 4)a)i): <notify-remote-user> false (pre-established session): no "
            "indication that the remotely initiated private call request has been received");
      check(!in_progress(*c, placed),
            "TS 24.379 11.1.7.2.2 p1 4)a)ii): <notify-remote-user> false (pre-established session): no indication "
            "that the remotely initiated private call origination is in progress");
    }
  }
}

//------------------------------------------------------------------------------
// Helper: the application/vnd.3gpp.mcptt-info+xml body of a request the client sent (empty: none).
std::string sent_info(const mcx::fake_sip::Sent *sent) {
  if (sent)
    for (const auto &part : sent->parts)
      if (part.content_type == mcptt_mime) return part.body;
  return {};
}

// Helper: the content of the first <name> element of xml, or nullopt when there is none.
std::optional<std::string> element(const std::string &xml, const std::string &name) {
  const auto open = "<" + name + ">", close = "</" + name + ">";
  const auto at = xml.find(open);
  if (at == std::string::npos) return std::nullopt;
  const auto end = xml.find(close, at);
  if (end == std::string::npos) return std::nullopt;
  return xml.substr(at + open.size(), end - at - open.size());
}

// Helper: the REFER's resource list with its URI escapes undone (the entry's hname "body" carries the bodies).
std::string refer_text(const mcx::fake_sip::Sent *refer) {
  std::string text;
  if (refer)
    for (const auto &part : refer->parts) text += part.body;
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i)
    if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
      out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else
      out += text[i];
  return out;
}

// Helper: a "SIP MESSAGE request for forwarding private call request for terminating client" (TS 24.379 clause
// 6.3.2.6): the forwarded-by user, the target and the reason.
McpttInfo forwarding_request(const std::string &by, const std::string &target, const std::string &reason) {
  return service_info("sip:mcptt@mcx.test", {{"request-type", "forward-private-call-request"},
                                             {"forwarding-reason", reason},
                                             {"forwarded-by-mcptt-id", by},
                                             {"forwarding-target-orig-id", target},
                                             {"forwarding-target-id", target}});
}

const std::string dave = "sip:dave.mcptt@mcx.test";
const char *call_forwarded = "399 mcptt-server \"175 call is forwarded\"";

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.1 14C) (the call placed on accepting a forwarding request): "b) if [the request]
// contained a <forwarding-reason> with a value of "immediate", shall append an entry containing the MCPTT ID of the
// forwarded MCPTT user and an <anyExt> element containing [i) the <forwarding-sequence-number>, ii) the
// <forwarded-by-mcptt-id>, ...] to the <forwarding-immediate-list>; c) [...] "no-answer", or "manual-input", append an
// entry [...] to the <forwarding-other-list> [with also vii) the <forwarding-reason>]; d) shall cache both the
// <forwarding-immediate-list> and the <forwarding-other-list> until a final response for the SIP INVITE is received;
// and e) [...] ii) an <anyExt> element containing: [...] B) the <call-forwarding-ind> element set to "true"; C) the
// <forwarding-immediate-list> element; D) the <forwarding-other-list> element". 14B): a call on the user's own
// request starts with no forwarding. The entry names the user whose call is forwarded (<forwarded-by-mcptt-id>, clause
// 6.3.2.6 1) c) i) D)). Clause 11.1.1.2.2.1 8) c) ii) E) to G) the same for the REFER over the pre-established
// session ("I) shall cache both [...] until a final response for the SIP REFER is received").
void test_forwarding_lists_cached() {
  // The user calls carol, whose calls the network forwards at once to dave (480 "175 call is forwarded" and the
  // forwarding request, clause 11.1.1.3.2 4)); dave's client forwards it by manual input to bob.
  auto c = authorised_client();
  c->private_call(carol + " auto");
  check(!element(sent_info(mcx::fake_sip::last("INVITE")), "forwarding-immediate-list"),
        "11.1.1.2.1.1 14B): the user's own call carries no forwarding list");
  const auto first = c->dialog_;
  harness::answer_last("INVITE", harness::response(480, {{"Warning", call_forwarded}}));
  c->call_state(first, SipCallState::disconnected, 480);
  c->service_message(forwarding_request(carol, dave, "immediate"));
  run_jobs(*c);
  const auto to_dave = sent_info(mcx::fake_sip::last("INVITE"));
  const auto immediate = element(to_dave, "forwarding-immediate-list");
  const auto other = element(to_dave, "forwarding-other-list");
  check(element(to_dave, "call-forwarding-ind") == "true", "TS 24.379 11.1.1.2.1.1 14C)e)ii)B): <call-forwarding-ind>");
  check(immediate && other, "TS 24.379 11.1.1.2.1.1 14C)e)ii)C), D): both forwarding lists in the INVITE");
  check(immediate && element(*immediate, "uri-entry") == carol &&
            element(*immediate, "forwarding-sequence-number") == "1" &&
            element(*immediate, "forwarded-by-mcptt-id") == carol && element(*immediate, "forwarding-target-id") == dave &&
            element(*immediate, "forwarding-target-orig-id") == dave && !element(*immediate, "forwarding-reason"),
        "TS 24.379 11.1.1.2.1.1 14C)b): the immediate list's entry: the forwarded user, i) the sequence number, ii) "
        "the forwarded-by user, iv) the original and vi) the target");
  check(other && other->empty(), "TS 24.379 11.1.1.2.1.1 14C)e)ii)D): the other list, without an entry");
  // TS 24.379 11.1.1.2.1.1 14C)d): cached while the INVITE is pending.
  check(c->forwarding_lists_.immediate.size() == 1 && c->forwarding_lists_.other.empty(),
        "TS 24.379 11.1.1.2.1.1 14C)d): both forwarding lists cached until the final response");

  // dave's client forwards the call to bob (manual input): the lists of the call to dave, with an entry appended.
  const auto second = c->dialog_;
  harness::answer_last("INVITE", harness::response(480, {{"Warning", call_forwarded}}));
  c->call_state(second, SipCallState::disconnected, 480);
  check(c->forwarding_lists_.immediate.size() == 1,
        "11.1.1.2.1.1 14C)d): a 480 \"175 call is forwarded\" keeps the lists for the forwarding that follows");
  c->service_message(forwarding_request(dave, bob, "manual-input"));
  run_jobs(*c);
  const auto to_bob = sent_info(mcx::fake_sip::last("INVITE"));
  const auto immediate2 = element(to_bob, "forwarding-immediate-list");
  const auto other2 = element(to_bob, "forwarding-other-list");
  check(immediate2 && element(*immediate2, "uri-entry") == carol,
        "TS 24.379 11.1.1.2.1.1 14C)e)ii)C): the immediate list carried on");
  check(other2 && element(*other2, "uri-entry") == dave && element(*other2, "forwarding-sequence-number") == "2" &&
            element(*other2, "forwarded-by-mcptt-id") == dave && element(*other2, "forwarding-reason") == "manual-input",
        "TS 24.379 11.1.1.2.1.1 14C)c): the other list's entry: the forwarded user, i) the sequence number 2, ii) "
        "the forwarded-by user, vii) the reason");
  check(c->forwarding_lists_.immediate.size() == 1 && c->forwarding_lists_.other.size() == 1,
        "TS 24.379 11.1.1.2.1.1 14C)d): both lists cached while the INVITE to bob is pending");
  harness::answer_last("INVITE", harness::response(200));
  check(c->forwarding_lists_.immediate.empty() && c->forwarding_lists_.other.empty(),
        "TS 24.379 11.1.1.2.1.1 14C)d): the cache ends with the final response");

  // Over the pre-established session (clause 11.1.9.2.2 4)): the REFER's entry carries the lists.
  c = authorised_client();
  c->pre_session_ = std::make_unique<Client::PreSession>();
  auto &session = *c->pre_session_;
  session.dialog = "pre-session-1";
  session.uri = "sip:pre-session-1@127.0.0.1";
  session.local = c->local_;
  session.remote = c->local_;
  session.state = "established";
  session.control = std::make_unique<mcx::PreEstablishedClient>(c->local_.floor_ssrc);
  session.control->started();
  c->service_message(forwarding_request(bob, carol, "manual-input"));
  run_jobs(*c);
  const auto refer = refer_text(mcx::fake_sip::last("REFER"));
  const auto other3 = element(refer, "forwarding-other-list");
  check(mcx::fake_sip::count("REFER") == 1 && element(refer, "forwarding-immediate-list") && other3 &&
            element(*other3, "uri-entry") == bob && element(*other3, "forwarding-reason") == "manual-input",
        "TS 24.379 11.1.1.2.2.1 8)c)ii)F), G)III), IV): the REFER's MCPTT-Info has both lists, the other list's entry "
        "the forwarded user");
  check(c->forwarding_lists_.other.size() == 1,
        "TS 24.379 11.1.1.2.2.1 p4 8)+3I): both forwarding lists cached until the final response (REFER)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.2 8) (a first-to-answer invitation): "b) shall not forward the first-to-answer call".
// The private call forwarding on manual input (clause 11.1.9.2.1) applies to a ringing private call only.
void test_first_to_answer_not_forwarded() {
  const auto ringing = [](Client &c, const char *session_type) {
    McpttInfo info;
    info.session_type = session_type;
    info.request_uri = alice;
    info.calling_user = bob;
    auto message = request("INVITE", info, "incoming-call", {{"Priv-Answer-Mode", "Manual"}});
    message.remote_media = server_media(c);
    return c.incoming_private(message, mcx::message_info(message)).status_code;
  };
  auto c = authorised_client();
  check(ringing(*c, "first-to-answer") == 180, "11.1.1.2.1.2 8)a): the first-to-answer call rings");
  bool refused = false;
  try {
    c->private_service_command("forward " + carol);
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused && mcx::fake_sip::count("MESSAGE") == 0 && mcx::fake_sip::count("ANSWER") == 0,
        "TS 24.379 11.1.1.2.1.2 8)b): the first-to-answer call is not forwarded (no forwarding request, no 480 175)");
  // The same command forwards a ringing private call (clause 11.1.9.2.1).
  c = authorised_client();
  check(ringing(*c, "private") == 180, "the private call rings");
  c->private_service_command("forward " + carol);
  check(mcx::fake_sip::count("MESSAGE") == 1, "11.1.9.2.1: a ringing private call is forwarded");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.2: "1) may reject the SIP INVITE request if [...] a) MCPTT client is already occupied in
// another session and the number of simultaneous sessions exceeds <MaxCall> [...]; 2) if the SIP INVITE request is
// rejected in step 1), shall respond [...] either with appropriate reject code as specified in 3GPP TS 24.229 [4] and
// warning texts as specified in clause 4.4.2 or with SIP 480 [...] not including warning texts if the user is
// authorised to restrict the reason for failure"; "8) [first-to-answer] c) if the MCPTT user is busy on another call,
// shall send a SIP 486 (Busy Here)". Clause 11.1.6.2.1.2 2) a) i) the same for an ambient listening call. The client
// has one call at a time; the user is not authorised to restrict the reason (no <allow-failure-restriction>).
void test_busy_rejection() {
  const auto invite = [](Client &c, const char *session_type, const char *mode_header) {
    McpttInfo info;
    info.session_type = session_type;
    info.request_uri = alice;
    info.calling_user = carol;
    if (std::string(session_type) == "ambient-listening") info.ambient_listening_type = "local-init";
    auto message = request("INVITE", info, "second-call", {{"Priv-Answer-Mode", mode_header}});
    message.remote_media = server_media(c);
    const auto parsed = mcx::message_info(message);
    return std::string(session_type) == "ambient-listening" ? c.incoming_ambient(message, parsed)
                                                             : c.incoming_private(message, parsed);
  };
  struct Case {
    const char *session_type, *mode, *what;
  };
  for (const auto &[session_type, mode, what] :
       {Case{"private", "Auto",
             "TS 24.379 11.1.1.2.1.2 2): busy: a private call rejected with a reject code and a clause 4.4.2 warning"},
        Case{"first-to-answer", "Manual", "TS 24.379 11.1.1.2.1.2 8)c), 2): busy: a first-to-answer call rejected 486"},
        Case{"ambient-listening", "Auto",
             "TS 24.379 11.1.6.2.1.2 2)a)i): busy: an ambient listening call rejected with a reject code and a clause "
             "4.4.2 warning"}}) {
    auto c = authorised_client();
    in_private_call(*c, 1, 1, 1);
    const auto answer = invite(*c, session_type, mode);
    const auto warning = mcx::get_header(answer.headers, "Warning");
    check(answer.status_code == 486 && mcx::client_rules::has_warning(warning, 124) && c->dialog_ == "private-dialog",
          what);
  }
  // The user authorised to restrict the reason for failure (<allow-failure-restriction>, TS 24.484): "SIP 480
  // (Temporarily unavailable) response not including warning texts"; a first-to-answer call keeps step 8) c)'s 486.
  for (const auto &[session_type, mode, status, what] :
       {std::tuple{"private", "Auto", 480,
                   "TS 24.379 11.1.1.2.1.2 2): busy, <allow-failure-restriction>: 480 without a warning text"},
        std::tuple{"first-to-answer", "Manual", 486,
                   "TS 24.379 11.1.1.2.1.2 8)c): busy first-to-answer call, <allow-failure-restriction>: still 486"},
        std::tuple{"ambient-listening", "Auto", 480,
                   "TS 24.379 11.1.6.2.1.2 2)a)ii): busy, <allow-failure-restriction>: 480 without a warning text"}}) {
    auto c = authorised_client();
    c->profile_loaded_ = true;
    c->profile_actions_.insert("allow-failure-restriction");
    in_private_call(*c, 1, 1, 1);
    const auto answer = invite(*c, session_type, mode);
    const auto warning = mcx::get_header(answer.headers, "Warning");
    check(answer.status_code == status && (status == 480) == warning.empty() && c->dialog_ == "private-dialog", what);
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.8.2.2 (the transferred user's client): "Once the procedures of clause 11.1.1.2.1.1 [...]
// resulted in receiving a response: [...] SIP 480 (Temporarily Unavailable) including the warning text set to "175
// call is forwarded" [...] indicate that the call transfer was successful", then "1) shall generate a SIP MESSAGE
// request" with "<transfer-call-outcome> [...] "success"". The network's forwarding request for the transfer target
// (clause 11.1.1.3.2 4)) may arrive before its 480: the transfer is still reported, once.
void test_transfer_leg_forwarded() {
  const auto transfer_responses = [] {
    std::size_t success = 0, any = 0;
    for (const auto &sent : mcx::fake_sip::sent())
      if (sent.method == "MESSAGE" && sent.body.find("transfer-private-call-response") != std::string::npos) {
        ++any;
        if (sent.body.find("<transfer-call-outcome>success</transfer-call-outcome>") != std::string::npos) ++success;
      }
    return std::pair{success, any};
  };
  for (const bool request_first : {true, false}) {
    auto c = authorised_client();
    in_private_call(*c, 1, 1, 1);
    auto transfer = service_info(bob, {{"request-type", "transfer-private-call-request"}});
    transfer.called_party = carol;
    c->service_message(transfer);
    run_jobs(*c);
    const auto *to_carol = mcx::fake_sip::last("INVITE");
    check(to_carol && element(sent_info(to_carol), "call-transfer-ind") == "true",
          "11.1.8.2.2 4): the transferred user calls the target");
    auto handler = to_carol ? to_carol->handler : nullptr;
    if (request_first) c->service_message(forwarding_request(carol, dave, "immediate"));
    if (handler) handler(harness::response(480, {{"Warning", call_forwarded}}));
    if (!request_first) c->service_message(forwarding_request(carol, dave, "immediate"));
    const auto [success, any] = transfer_responses();
    check(success == 1 && any == 1,
          request_first ? "TS 24.379 11.1.8.2.2 (response) 1): the transfer leg forwarded (request before the 480): "
                          "one transfer response, outcome success"
                        : "TS 24.379 11.1.8.2.2 (response) 1): the transfer leg answered 480 \"175 call is forwarded\": "
                          "one transfer response, outcome success");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.9.2.2 (forwarding) and clause 11.1.8.2.2 (transfer): the client accepts the request and
// originates the call of clause 11.1.1.2.1.1 "upon accepting a request to perform a private call transfer or a private
// call forwarding", whose 14A) a), b) ii) B) (<call-transfer-ind>, the Priv-Answer-Mode), 14) b1) (Replaces) and 14C)
// a), a1), b) to e) (<call-forwarding-ind>, the incremented <forwarding-sequence-number>, both lists) apply to that
// call only. When that call cannot be placed (the client busy in a group call), the outcome is "fail" (clause
// 11.1.9.2.2 1) e) ii) C), 11.1.8.2.2 1) e) ii) C)), and the user's next private call is one "upon a request from an
// MCPTT user": 14B) a) <forwarding-sequence-number> 0, none of the above (the real participating function refuses a
// call with a stale <call-forwarding-ind> 403 "173", clause 11.1.1.3.1.1).
void test_failed_followup_leaves_no_indicator() {
  const auto outcome_sent = [](const char *response_type) {
    for (const auto &sent : mcx::fake_sip::sent()) {
      if (sent.method != "MESSAGE") continue;
      auto text = sent.body;
      for (const auto &part : sent.parts) text += part.body;
      if (text.find(response_type) != std::string::npos && text.find(">fail<") != std::string::npos) return true;
    }
    return false;
  };
  for (const bool forward : {true, false}) {
    auto c = authorised_client();
    c->dialog_ = "group-call";
    c->call_type_ = "prearranged";
    c->status_["call_state"] = "active";
    if (forward) {
      c->service_message(forwarding_request(carol, dave, "immediate"));
    } else {
      auto transfer = service_info(bob, {{"request-type", "transfer-private-call-request"},
                                         {"replaces-header-value", "old-call@mcx.test;to-tag=a1;from-tag=b2"}});
      transfer.called_party = dave;
      c->service_message(transfer);
    }
    run_jobs(*c);
    check(mcx::fake_sip::count("INVITE") == 0 &&
              outcome_sent(forward ? "forward-private-call-response" : "transfer-private-call-response"),
          forward ? "TS 24.379 11.1.9.2.2 1)e)ii)C): busy, the forwarded call not placed: outcome fail"
                  : "TS 24.379 11.1.8.2.2 1)e)ii)C): busy, the transferred call not placed: outcome fail");
    // The group call ends; the user calls bob.
    c->dialog_.clear();
    c->call_type_.clear();
    c->status_["call_state"] = "idle";
    c->private_call(bob + " auto");
    const auto *invite = mcx::fake_sip::last("INVITE");
    const auto info = sent_info(invite);
    check(invite && !element(info, "call-forwarding-ind") && !element(info, "call-transfer-ind") &&
              !element(info, "forwarding-immediate-list") && !element(info, "forwarding-other-list") &&
              element(info, "forwarding-sequence-number") == "0",
          forward ? "TS 24.379 11.1.1.2.1.1 14B)a): the user's next private call after a failed forwarding: "
                    "<forwarding-sequence-number> 0, no <call-forwarding-ind>, no forwarding list"
                  : "TS 24.379 11.1.1.2.1.1 14B)a): the user's next private call after a failed transfer: "
                    "<forwarding-sequence-number> 0, no <call-transfer-ind>");
    check(invite && mcx::get_header(invite->headers, "Replaces").empty() &&
              mcx::get_header(invite->headers, "Priv-Answer-Mode").empty() &&
              mcx::get_header(invite->headers, "Answer-Mode") == "Auto",
          "TS 24.379 11.1.1.2.1.1 14)b)i): the user's own call has the Answer-Mode the user asked for, no Replaces "
          "and no Priv-Answer-Mode of the transferred or forwarded call (14A)a), 14C)a), 14)b1))");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.9.2.2 4) over the pre-established session (suite P.4.14 step 31): the user calls bob over the
// session (REFER); bob forwards the call by manual input to carol. The participating function sends the forwarding
// request (clause 11.1.1.3.2) and then ends the call to bob over the session (TS 24.380 Disconnect, the call still
// "calling"). That Disconnect ends the call to bob, not the follow-up: the forwarding is not reported "fail", and the
// REFER of the forwarded call (clause 11.1.1.2.2.1 8)) carries in its entry's MCPTT-Info c) ii) the
// <call-forwarding-ind> "true" (8) II)) and both lists, the <forwarding-other-list> with the entry for bob (8) VI) F),
// G) III), IV)). The follow-up's state is dropped only once the follow-up is over (test_failed_followup_leaves_no_
// indicator).
void test_pre_session_forwarding_refer() {
  auto c = authorised_client();
  c->pre_session_ = std::make_unique<Client::PreSession>();
  auto &session = *c->pre_session_;
  session.dialog = "pre-session-1";
  session.uri = "sip:pre-session-1@127.0.0.1";
  session.local = c->local_;
  session.remote = server_media(*c);
  session.state = "established";
  session.control = std::make_unique<mcx::PreEstablishedClient>(c->local_.floor_ssrc);
  session.control->started();
  session.control->set_ssrc(session.remote->floor_ssrc);
  c->private_call(bob + " auto");
  check(mcx::fake_sip::count("REFER") == 1 && c->call_over_pre_session(), "11.1.1.2.2.1: the call to bob by REFER");
  harness::answer_last("REFER", harness::response(200));
  c->service_message(forwarding_request(bob, carol, "manual-input"));
  mcx::PreEstablishedMessage disconnect;
  disconnect.type = mcx::PreEstablishedMessageType::Disconnect;
  disconnect.session_identity = "sip:session-1@mcx.test";
  c->pre_session_message(disconnect);
  check(c->dialog_.empty(),
        "TS 24.380 9.2.2.4.5 (the REFER answered 2xx: in use, 9.2.2.3.5 2.): the call to bob ended by the Disconnect");
  bool failed = false;
  for (const auto &sent : mcx::fake_sip::sent())
    if (sent.method == "MESSAGE") {
      auto text = sent.body;
      for (const auto &part : sent.parts) text += part.body;
      failed = failed || (text.find("forward-private-call-response") != std::string::npos &&
                          text.find(">fail<") != std::string::npos);
    }
  check(!failed, "TS 24.379 11.1.9.2.2: the end of the forwarded call is not the forwarding's outcome (no \"fail\")");
  run_jobs(*c);
  check(mcx::fake_sip::count("REFER") == 2, "TS 24.379 11.1.9.2.2 4): the forwarded call over the session (REFER)");
  const auto refer = refer_text(mcx::fake_sip::last("REFER"));
  const auto other = element(refer, "forwarding-other-list");
  check(element(refer, "call-forwarding-ind") == "true" && element(refer, "forwarding-immediate-list") && other &&
            element(*other, "uri-entry") == bob && element(*other, "forwarding-reason") == "manual-input",
        "TS 24.379 11.1.1.2.2.1 8)II), 8)VI)F), G)III), IV): the forwarded call's REFER entry has <call-forwarding-ind> "
        "\"true\" and both lists, the other list's entry bob");
}

//------------------------------------------------------------------------------
// Helper: the forwarding private call responses "fail" the client sent (TS 24.379 clause 11.1.1.2.1.1, 480 "175 call
// is forwarded" 2)), each with the text of its bodies.
std::vector<const mcx::fake_sip::Sent *> forwarding_fail_messages() {
  std::vector<const mcx::fake_sip::Sent *> out;
  for (const auto &sent : mcx::fake_sip::sent())
    if (sent.method == "MESSAGE") {
      auto text = sent.body;
      for (const auto &part : sent.parts) text += part.body;
      if (text.find("forward-private-call-response") != std::string::npos &&
          text.find("<forwarding-call-outcome>fail</forwarding-call-outcome>") != std::string::npos)
        out.push_back(&sent);
    }
  return out;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.1 (on-demand) and clause 11.1.1.2.2.1 (over the pre-established session): "On receiving
// of a SIP 480 (Temporarily Unavailable) response including warning text set to "175 call is forwarded" shall: 1) if
// the MCPTT client receives a SIP MESSAGE request for forwarding private call within a time decided by the client
// implementation, the MCPTT client shall follow the actions specified in clause 11.1.9.2.2; 2) if the MCPTT client does
// not receive a SIP MESSAGE request for forwarding private call within a time decided by the client implementation,
// the MCPTT client shall generate a SIP MESSAGE request [...]: a) [...] P-Preferred-Service [...]; b) [...]
// Accept-Contact header field with the g.3gpp.icsi-ref media feature tag [...] "require" and "explicit" [...]; d)
// [...] the MCPTT ID that was previously called; and e) [...] A) the <response-type> element set to a value of
// "forwarding-private-call-response"; and B) a <forwarding-call-outcome> element set to a value of "fail"; 3) shall
// set the Request-URI to the public service identity identifying the participating MCPTT function serving the MCPTT
// user; and 4) shall send the SIP MESSAGE request". The <response-type> is annex F.1.2's
// "forward-private-call-response" (the enumeration has no "forwarding-private-call-response"). run_jobs stands for the
// time running out.
void test_forwarded_without_request() {
  const auto fail_message_ok = [](const mcx::fake_sip::Sent *sent, const std::string &called) {
    if (!sent) return false;
    auto text = sent->body;
    for (const auto &part : sent->parts) text += part.body;
    bool pps = false, ac = false;
    for (const auto &header : sent->headers) {
      pps = pps || (header.name == "P-Preferred-Service" && header.value == "urn:urn-7:3gpp-service.ims.icsi.mcptt");
      ac = ac || (header.name == "Accept-Contact" && header.value.find("+g.3gpp.icsi-ref=") != std::string::npos &&
                  header.value.find("require;explicit") != std::string::npos);
    }
    return pps && ac && sent->target == "sip:mcptt@mcx.test" && text.find("uri=\"" + called + "\"") != std::string::npos;
  };
  {
    auto c = authorised_client();
    c->private_call(bob + " auto");
    const auto call = c->dialog_;
    harness::answer_last("INVITE", harness::response(480, {{"Warning", call_forwarded}}));
    c->call_state(call, SipCallState::disconnected, 480);
    check(forwarding_fail_messages().empty() && !c->timed_.empty(),
          "TS 24.379 11.1.1.2.1.1 (480 175) 1): the client waits for the forwarding request");
    run_jobs(*c);
    const auto sent = forwarding_fail_messages();
    check(sent.size() == 1 && fail_message_ok(sent.front(), bob),
          "TS 24.379 11.1.1.2.1.1 (480 175) 2)a), b), d), e), 3), 4): no forwarding request in time: the forwarding "
          "private call response \"fail\" to the participating PSI, naming the user called");
  }
  {
    // Each 480 has its own wait: a second call answered 480 "175" before the first wait ends leaves the first.
    auto c = authorised_client();
    for (const auto &called : {bob, carol}) {
      c->private_call(called + " auto");
      const auto call = c->dialog_;
      harness::answer_last("INVITE", harness::response(480, {{"Warning", call_forwarded}}));
      c->call_state(call, SipCallState::disconnected, 480);
    }
    run_jobs(*c);
    const auto sent = forwarding_fail_messages();
    check(sent.size() == 2 && fail_message_ok(sent[0], bob) && fail_message_ok(sent[1], carol),
          "TS 24.379 11.1.1.2.1.1 (480 175) 2): one \"fail\" per forwarded call without a forwarding request");
  }
  {
    // 1): the forwarding request in time: clause 11.1.9.2.2, no "fail".
    auto c = authorised_client();
    c->private_call(bob + " auto");
    const auto call = c->dialog_;
    harness::answer_last("INVITE", harness::response(480, {{"Warning", call_forwarded}}));
    c->call_state(call, SipCallState::disconnected, 480);
    c->service_message(forwarding_request(bob, carol, "immediate"));
    run_jobs(*c);
    check(forwarding_fail_messages().empty() && mcx::fake_sip::count("INVITE") == 2,
          "TS 24.379 11.1.1.2.1.1 (480 175) 1): the forwarding request in time: the forwarded call, no \"fail\"");
  }
  {
    // 1): the forwarding request before the 480 (the order of the two is not fixed, clause 11.1.1.3.2 4)).
    auto c = authorised_client();
    c->private_call(bob + " auto");
    const auto *invite = mcx::fake_sip::last("INVITE");
    auto handler = invite ? invite->handler : nullptr;
    const auto call = c->dialog_;
    c->service_message(forwarding_request(bob, carol, "immediate"));
    if (handler) handler(harness::response(480, {{"Warning", call_forwarded}}));
    c->call_state(call, SipCallState::disconnected, 480);
    run_jobs(*c);
    check(forwarding_fail_messages().empty(),
          "TS 24.379 11.1.1.2.1.1 (480 175) 1): the forwarding request before the 480: no \"fail\"");
  }
  {
    // Clause 11.1.1.2.2.1: the REFER over the pre-established session answered 480 "175 call is forwarded".
    auto c = authorised_client();
    c->pre_session_ = std::make_unique<Client::PreSession>();
    auto &session = *c->pre_session_;
    session.dialog = "pre-session-1";
    session.uri = "sip:pre-session-1@127.0.0.1";
    session.local = c->local_;
    session.remote = server_media(*c);
    session.state = "established";
    session.control = std::make_unique<mcx::PreEstablishedClient>(c->local_.floor_ssrc);
    session.control->started();
    session.control->set_ssrc(session.remote->floor_ssrc);
    c->private_call(bob + " auto");
    check(mcx::fake_sip::count("REFER") == 1, "11.1.1.2.2.1: the call to bob by REFER");
    harness::answer_last("REFER", harness::response(480, {{"Warning", call_forwarded}}));
    check(forwarding_fail_messages().empty(), "TS 24.379 11.1.1.2.2.1 (480 175) 1): the client waits (REFER)");
    run_jobs(*c);
    const auto sent = forwarding_fail_messages();
    check(sent.size() == 1 && fail_message_ok(sent.front(), bob),
          "TS 24.379 11.1.1.2.2.1 (480 175) 2)a), b), d), e), 3), 4): no forwarding request in time: the forwarding "
          "private call response \"fail\" (REFER)");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.1 14C) e) ii) F) (the call placed on accepting a forwarding request): "if the
// <forwarding-target-is-functional-alias> element contained in the <anyExt> element [...] of the incoming SIP MESSAGE
// request, is present and has a value of "true", shall include a <called-functional-alias-URI> element [...] set to the
// value of the <forwarding-target-orig-id> element [...] of the incoming SIP MESSAGE request"; 14C) c) v): the entry
// of the <forwarding-other-list> with "the <forwarding-target-is-functional-alias> element set to [its value] [...],
// if present". Clause 11.1.1.2.2.1 8) c) ii) G) VI) the same for the REFER. The request comes as a SIP MESSAGE from the
// participating function (Client::private_service_received reads the element from its body).
void test_forwarding_to_functional_alias() {
  const std::string alias = "sip:duty-officer.alias@mcx.test";
  const auto message = [&](Client &c) {
    auto info = forwarding_request(bob, carol, "manual-input");
    info.service["forwarding-target-orig-id"] = alias;
    info.request_uri = c.user();
    auto m = request("MESSAGE", info);
    m.from_uri = c.service();
    m.headers = {{"P-Asserted-Identity", "<" + c.service() + ">"}};
    const auto at = m.body.rfind("</anyExt>");
    if (at != std::string::npos)
      m.body.insert(at, "<forwarding-target-is-functional-alias>true</forwarding-target-is-functional-alias>");
    m.parts = {{mcptt_mime, m.body}};
    return m;
  };
  {
    auto c = authorised_client();
    const auto m = message(*c);
    check(c->private_service_received(m, mcx::message_info(m)).status_code == 200, "11.1.9.2.2: the request accepted");
    run_jobs(*c);
    const auto invite = sent_info(mcx::fake_sip::last("INVITE"));
    check(invite.find("<mcpttURI>" + alias + "</mcpttURI></called-functional-alias-URI>") != std::string::npos,
          "TS 24.379 11.1.1.2.1.1 14C)e)ii)F): <called-functional-alias-URI> the <forwarding-target-orig-id>");
    const auto other = element(invite, "forwarding-other-list");
    check(other && element(*other, "forwarding-target-is-functional-alias") == "true",
          "TS 24.379 11.1.1.2.1.1 14C)c)v): the entry's <forwarding-target-is-functional-alias>");
  }
  {
    auto c = authorised_client();
    c->pre_session_ = std::make_unique<Client::PreSession>();
    auto &session = *c->pre_session_;
    session.dialog = "pre-session-1";
    session.uri = "sip:pre-session-1@127.0.0.1";
    session.local = c->local_;
    session.remote = server_media(*c);
    session.state = "established";
    session.control = std::make_unique<mcx::PreEstablishedClient>(c->local_.floor_ssrc);
    session.control->started();
    const auto m = message(*c);
    c->private_service_received(m, mcx::message_info(m));
    run_jobs(*c);
    const auto refer = refer_text(mcx::fake_sip::last("REFER"));
    check(refer.find("<mcpttURI>" + alias + "</mcpttURI></called-functional-alias-URI>") != std::string::npos,
          "TS 24.379 11.1.1.2.2.1 8)c)ii)G)VI): the REFER's <called-functional-alias-URI> the <forwarding-target-orig-id>");
  }
  {
    // Without the element (or "false"): no <called-functional-alias-URI>.
    auto c = authorised_client();
    c->service_message(forwarding_request(bob, carol, "manual-input"));
    run_jobs(*c);
    check(sent_info(mcx::fake_sip::last("INVITE")).find("called-functional-alias-URI") == std::string::npos,
          "TS 24.379 11.1.1.2.1.1 14C)e)ii)F): no <forwarding-target-is-functional-alias>: no "
          "<called-functional-alias-URI>");
  }
}

//------------------------------------------------------------------------------
// Helper: a WAV file for the talk burst of an implicit floor request, and the client set to send its location when
// talking: <allow-location-info-when-talking> "true" in its user profile and a known position.
std::string implicit_wav() {
  const auto path = std::filesystem::temp_directory_path() / ("mcx-unit-implicit-" + std::to_string(getpid()) + ".wav");
  const std::vector<std::int16_t> pcm(320, 0);
  mcx::write_wav(path, pcm);
  return path.string();
}

void talking_location(Client &c) {
  c.profile_loaded_ = true;
  c.profile_actions_.insert("allow-location-info-when-talking");
  c.location_.position(mcx::location::Point::at(45.0, 10.0), 1);
}

bool has_report(const std::vector<mcx::BodyPart> &parts) {
  return std::any_of(parts.begin(), parts.end(), [](const mcx::BodyPart &part) {
    return part.content_type == mcx::mcptt_location_mime && part.body.find("Report") != std::string::npos;
  });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.5 (the upgrade to an emergency private call): "4) if an implicit floor request is
// required, shall indicate this as specified in clause 6.4 and: a) if the <allow-location-info-when-talking> element
// [...] is set to a value of "true", and b) if location information has not yet been included in the SIP re-INVITE
// request; then shall include an application/vnd.3gpp.mcptt-location-info+xml MIME body with a <Report> element".
// Clause 11.1.1.2.2.1 13) for the REFER over the pre-established session: "a) implicit floor control is required; b)
// the pre-established session was not established with an implicit floor request; and c) location information has
// not yet been included".
void test_private_location_with_implicit_request() {
  const auto wav = implicit_wav();
  auto c = authorised_client();
  in_private_call(*c, 1, 1, 1);
  talking_location(*c);
  c->next_implicit_ = Client::ImplicitChoice{true, wav};
  c->change_private_priority(true, false);
  const auto *upgrade = mcx::fake_sip::last("re-INVITE");
  check(upgrade && has_report(upgrade->parts),
        "TS 24.379 11.1.1.2.1.5 4)a), 4)b): the upgrade re-INVITE with an implicit floor request has the location");
  c = authorised_client();
  in_private_call(*c, 1, 1, 1);
  talking_location(*c);
  c->change_private_priority(true, false);
  upgrade = mcx::fake_sip::last("re-INVITE");
  check(upgrade && !has_report(upgrade->parts), "11.1.1.2.1.5 4): no implicit floor request, no location");

  // The emergency private call over the pre-established session (REFER).
  for (const bool session_implicit : {false, true}) {
    c = authorised_client();
    c->pre_session_ = std::make_unique<Client::PreSession>();
    auto &session = *c->pre_session_;
    session.dialog = "pre-session-1";
    session.uri = "sip:pre-session-1@127.0.0.1";
    session.local = c->local_;
    session.local.implicit_request = session_implicit;
    session.remote = c->local_;
    session.state = "established";
    session.control = std::make_unique<mcx::PreEstablishedClient>(c->local_.floor_ssrc);
    session.control->started();
    talking_location(*c);
    c->next_implicit_ = Client::ImplicitChoice{true, wav};
    c->private_call(bob + " auto emergency");
    const auto refer = refer_text(mcx::fake_sip::last("REFER"));
    const bool located = refer.find("mcptt-location-info+xml") != std::string::npos &&
                         refer.find("Report") != std::string::npos;
    if (session_implicit)
      check(!located, "TS 24.379 11.1.1.2.2.1 13)b): a session established with an implicit floor request: no "
                      "location in the REFER");
    else
      check(mcx::fake_sip::count("REFER") == 1 && located,
            "TS 24.379 11.1.1.2.2.1 13): the emergency private call's REFER with an implicit floor request has the "
            "location");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.3 (prearranged group) "7) if an implicit floor request is required, shall indicate this
// as specified in clause 6.4 and a) if the <allow-location-info-when-talking> element [...] is set to a value of
// "true", shall include an application/vnd.3gpp.mcptt-location-info+xml MIME body with a <Report> element"; clause
// 10.1.2.2.1.4 (chat group) 7) a), b) the same, with "b) if location information has not yet been included".
void test_group_location_with_implicit_request() {
  const auto wav = implicit_wav();
  for (const char *type : {"prearranged", "chat"}) {
    for (const bool emergency : {true, false}) {
      auto c = authorised_client();
      c->affiliated_ = true;
      c->dialog_ = "call-1";
      c->remote_ = c->local_;
      c->status_["call_state"] = "active";
      c->call_type_ = type;
      talking_location(*c);
      c->next_implicit_ = Client::ImplicitChoice{true, wav};
      c->change_priority(emergency, true, "", false);
      const auto *upgrade = mcx::fake_sip::last("re-INVITE");
      check(upgrade && has_report(upgrade->parts),
            std::string(type) == "chat"
                ? "TS 24.379 10.1.2.2.1.4 7)a), 7)b): the chat group call's upgrade with an implicit floor request has "
                  "the location"
                : "TS 24.379 10.1.1.2.1.3 7)a): the prearranged group call's upgrade with an implicit floor request "
                  "has the location");
    }
  }
}

//==============================================================================
// Ambient listening (TS 24.379 clause 11.1.6)
//==============================================================================

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.1.1, on the 200 (OK): "4) if the <ambient-listening-type> element [...] was set to a
// value of "local-init": a) shall cache the value of "listened-to MCPTT user" as the ambient listening client role
// for this call; or b) if [...] "remote-init" shall cache the value of "listening MCPTT user" [...]; and 5) shall cache
// the value contained in the <ambient-listening-type> element [...] as the ambient listening type of this call".
// Clause 11.1.6.2.1.3, the user's release, on the 200 (OK) to the BYE: "4) shall clear the cache of the data stored as:
// a) ambient listening client role; and b) ambient listening type".
void test_ambient_originating() {
  for (const auto &[kind, role] : {std::pair{"local", "listened-to"}, std::pair{"remote", "listening"}}) {
    auto c = authorised_client();
    c->ambient_call(std::string(kind) + " " + bob);
    const bool local = std::string(kind) == "local";
    // TS 24.379 11.1.6.2.1.1 p5 1): a 183 (Session Progress) with Alert-Info "<file:///dev/null>": no indication of
    // the progress of the call setup (no event, the call state the user sees unchanged).
    const auto before = c->status_.value("call_state", "");
    const auto progress = events_of(
        [&] { harness::answer_last("INVITE", harness::response(183, {{"Alert-Info", "<file:///dev/null>"}})); });
    check(progress.empty() && c->status_.value("call_state", "") == before,
          local
              ? "TS 24.379 11.1.6.2.1.1 p5 1): 183 with Alert-Info <file:///dev/null> (local-init): no indication of "
                "the call setup's progress"
              : "TS 24.379 11.1.6.2.1.1 p5 1): 183 with Alert-Info <file:///dev/null> (remote-init): no indication of "
                "the call setup's progress");
    const auto established = events_of([&] {
      harness::answer_last(
          "INVITE", harness::response(200, {{"Feature-Caps", "*;+g.3gpp.mcptt.ambient-listening-call-release"}}));
      c->call_state(c->dialog_, SipCallState::confirmed, 200);
    });
    if (local)
      check(!indicates_established(established) && c->status_.value("call_state", "") != "active",
            "TS 24.379 11.1.6.2.1.1 p6 3): the 200 (OK) of a locally initiated ambient listening call: no indication "
            "that the call is established");
    else
      check(indicates_established(established), "11.1.6.2.1.1: the listening user is told the call is established");
    check(c->ambient_ && c->ambient_->role == role,
          local ? "TS 24.379 11.1.6.2.1.1 4)a): local-init: the role cached as listened-to MCPTT user"
                : "TS 24.379 11.1.6.2.1.1 4)b): remote-init: the role cached as listening MCPTT user");
    check(c->ambient_ && c->ambient_->type == std::string(kind) + "-init",
          "TS 24.379 11.1.6.2.1.1 p6 5): the ambient listening type cached");
    // The user's release (clause 11.1.6.2.1.3), the BYE answered 200 (OK).
    const auto dialog = c->dialog_;
    c->hangup_command();
    check(mcx::fake_sip::count("BYE") == 1, "11.1.6.2.1.3: the BYE sent");
    check(c->ambient_.has_value(), "11.1.6.2.1.3: the cache kept until the 200 (OK) to the BYE");
    const auto ended = events_of([&] { c->call_state(dialog, SipCallState::disconnected, 200); });
    if (local)
      check(!indicates_ambient_end(ended) && contains(ended, "ambient_call_cleared"),
            "TS 24.379 11.1.6.2.1.3 p3 2): the 200 (OK) to the BYE, listened-to MCPTT user: no indication that the "
            "ambient listening call has been terminated");
    else
      check(indicates_ambient_end(ended), "11.1.6.2.1.3: the listening user is told the call has been terminated");
    check(!c->ambient_, "TS 24.379 11.1.6.2.1.3 4)a): the ambient listening client role cleared");
    check(!c->ambient_, "TS 24.379 11.1.6.2.1.3 4)b): the ambient listening type cleared");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.1.2 (an ambient listening call received): "7) if [...] "remote-init": a) shall cache the
// value of "listened-to MCPTT user" as the ambient listening client role for this call; [...] 8) if [...] "local-init":
// a) shall cache the value of "listening MCPTT user" [...]; 9) shall cache as the ambient listening type for the call
// the value contained in the <ambient-listening-type> element". Clause 11.1.6.2.1.4 (a BYE in the dialog of the
// ambient listening session): "4) shall clear the cache of the data stored as: a) ambient listening client role; and
// b) ambient listening type".
void test_ambient_terminating() {
  for (const auto &[type, role] : {std::pair{"remote-init", "listened-to"}, std::pair{"local-init", "listening"}}) {
    auto c = authorised_client();
    McpttInfo info;
    info.session_type = "ambient-listening";
    info.request_uri = alice;
    info.calling_user = bob;
    info.ambient_listening_type = type;
    const bool remote = std::string(type) == "remote-init";
    // The listened-to user's INVITE (remote-init) with Alert-Info "<file:///dev/null>" (clause 11.1.6.2.1.2 6)).
    std::vector<mcx::SipHeader> headers = {{"Priv-Answer-Mode", "Auto"}};
    if (remote) headers.push_back({"Alert-Info", "<file:///dev/null>"});
    auto message = request("INVITE", info, "ambient-dialog", headers);
    message.remote_media = server_media(*c);
    int status = 0;
    const auto offered =
        events_of([&] { status = c->incoming_ambient(message, mcx::message_info(message)).status_code; });
    check(status == 200, "11.1.6.2.1.2: accepted");
    if (remote)
      check(
          !indicates_progress(offered) && !indicates_established(offered) &&
              c->status_.value("call_state", "") == "idle",
          "TS 24.379 11.1.6.2.1.2 p2 6): the INVITE with Alert-Info <file:///dev/null>: no indication of the progress "
          "of the call (call state idle, no call event for the user)");
    check(c->ambient_ && c->ambient_->role == role,
          remote ? "TS 24.379 11.1.6.2.1.2 7)a): remote-init: the role cached as listened-to MCPTT user"
                 : "TS 24.379 11.1.6.2.1.2 8)a): local-init: the role cached as listening MCPTT user");
    check(c->ambient_ && c->ambient_->type == type,
          "TS 24.379 11.1.6.2.1.2 9): the <ambient-listening-type> cached as the ambient listening type");
    const auto ended = events_of([&] {
      check(c->incoming_clear_bye(request("BYE", McpttInfo{}, "ambient-dialog")).status_code == 200,
            "the BYE answered");
      c->call_state("ambient-dialog", SipCallState::disconnected, 200);
    });
    if (remote)
      check(!indicates_ambient_end(ended) && contains(ended, "ambient_call_cleared"),
            "TS 24.379 11.1.6.2.1.4 p2 2): the BYE, listened-to MCPTT user: no indication that the ambient listening "
            "call "
            "has been terminated");
    else
      check(indicates_ambient_end(ended), "11.1.6.2.1.4: the listening user is told the call has been terminated");
    check(!c->ambient_, "TS 24.379 11.1.6.2.1.4 4)a): the BYE clears the ambient listening client role");
    check(!c->ambient_, "TS 24.379 11.1.6.2.1.4 4)b): the BYE clears the ambient listening type");
  }
}

//------------------------------------------------------------------------------
// Helper: an established pre-established session (TS 24.379 clause 8.2.1) not in use, with the participating
// function's media.
void with_pre_session(Client &c) {
  auto session = std::make_unique<Client::PreSession>();
  session->dialog = "pre-session-dialog";
  session->uri = "sip:pre-session@mcx.test";
  session->local = c.local_;
  session->remote = server_media(c);
  session->control = std::make_unique<mcx::PreEstablishedClient>(session->local.floor_ssrc);
  session->control->started();
  session->state = "established";
  c.pre_session_ = std::move(session);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.2.2 p2 (a first-to-answer call without floor control using a pre-established session): "2)
// step 9a) is re-written as: if the SDP parameters of the pre-established session contain a media-level section of a
// media-floor control entity, an application/sdp MIME body containing the SDP parameters of the pre-established
// session [...]. If the pre-established session was established with implicit floor control, then the
// application/sdp MIME body shall not contain the implicit floor request". Clause 11.1.1.2.2.1 9) a) (with floor
// control): the SDP "if the SDP parameters of the pre-established session do not contain a media-level section of a
// media-floor control entity". Each entry of the REFER (one per targeted user) carries it.
void test_first_to_answer_pre_session_sdp() {
  const auto sdp_count = [](const std::string &text) {
    std::size_t n = 0;
    for (auto at = text.find("application/sdp"); at != std::string::npos; at = text.find("application/sdp", at + 1))
      ++n;
    return n;
  };
  struct Case {
    bool without_floor, session_floor;
    std::size_t sdps;
    const char *what;
  };
  for (const auto &[without_floor, session_floor, sdps, what] :
       {Case{true, true, 2,
             "TS 24.379 11.1.2.2 p2 2) -> 11.1.1.2.2.1 p4 9)a): a first-to-answer call without floor control over a "
             "session with a media-floor control section: each entry with the session's SDP"},
        Case{true, false, 0,
             "TS 24.379 11.1.2.2 p2 2): a session without a media-floor control section: no SDP in the entries"},
        Case{false, true, 0,
             "TS 24.379 11.1.1.2.2.1 p4 9)a): with floor control, no implicit floor request, a session with a "
             "media-floor control section: no SDP in the entries"},
        Case{false, false, 2,
             "TS 24.379 11.1.1.2.2.1 p4 9)a): with floor control over a session without a media-floor control "
             "section: each entry with the session's SDP"}}) {
    auto c = authorised_client();
    with_pre_session(*c);
    c->pre_session_->local.control = session_floor ? mcx::MediaControl::floor : mcx::MediaControl::none;
    c->pre_session_->remote->control = c->pre_session_->local.control;
    c->next_implicit_ = Client::ImplicitChoice{false, {}};
    c->first_to_answer_call(bob + " " + carol + (without_floor ? " no-floor" : ""));
    check(mcx::fake_sip::count("REFER") == 1 && c->call_over_pre_session(),
          "11.1.1.2.2.1: the first-to-answer call goes over the pre-established session (REFER)");
    const auto refer = refer_text(mcx::fake_sip::last("REFER"));
    check(sdp_count(refer) == sdps && refer.find("mc_implicit_request") == std::string::npos, what);
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 14.2.6 p1: "When the MCPTT user wants to make a private call or a first-to-answer call without
// floor control using a pre-established session, the MCPTT client shall include the "mc_no_floor_ctrl" fmtp attribute
// in SDP offer of a SIP request. The floor control related fmtp attributes shall not be included." With TS 24.379
// clause 11.1.2.2 p2 2) (the SDP parameters of the pre-established session): the media-floor control section stays.
void test_no_floor_pre_session_offer() {
  const auto entry_sdps = [](const std::string &refer) {
    std::vector<std::string> sdps;
    for (auto at = refer.find("v=0"); at != std::string::npos; at = refer.find("v=0", at + 1)) {
      const auto end = refer.find("--", at);
      sdps.push_back(refer.substr(at, end == std::string::npos ? std::string::npos : end - at));
    }
    return sdps;
  };
  for (const bool first_to_answer : {false, true}) {
    auto c = authorised_client();
    with_pre_session(*c);
    c->pre_session_->local.control = c->pre_session_->remote->control = mcx::MediaControl::floor;
    c->pre_session_->local.implicit_request = true;
    c->pre_session_->local.queueing = true;
    c->pre_session_->local.floor_priority = 5;
    if (first_to_answer)
      c->first_to_answer_call(bob + " " + carol + " no-floor");
    else
      c->private_call(bob + " auto no-floor");
    const auto refer = refer_text(mcx::fake_sip::last("REFER"));
    const auto sdps = entry_sdps(refer);
    bool ok = mcx::fake_sip::count("REFER") == 1 && !sdps.empty();
    for (const auto &sdp : sdps)
      ok = ok && sdp.find("m=application") != std::string::npos && sdp.find("mc_no_floor_ctrl") != std::string::npos &&
           sdp.find("mc_priority") == std::string::npos && sdp.find("mc_queueing") == std::string::npos &&
           sdp.find("mc_implicit_request") == std::string::npos && sdp.find("mc_granted") == std::string::npos &&
           sdp.find("mc_ssrc") == std::string::npos && sdp.find("mc_floor_ssrc") == std::string::npos;
    check(ok, first_to_answer
                  ? "TS 24.380 14.2.6 p1: a first-to-answer call without floor control using a pre-established session: "
                    "each entry's SDP offer has \"mc_no_floor_ctrl\" and no floor control related fmtp attribute"
                  : "TS 24.380 14.2.6 p1: a private call without floor control using a pre-established session: the "
                    "SDP offer has \"mc_no_floor_ctrl\" and no floor control related fmtp attribute");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 14.3.1 p1: "the answerer may associate an SDP fmtp attribute with the media description. The SDP
// fmtp attribute shall not include parameters that were not present in the associated SDP offer." TS 24.379 clause
// 8.3.1.2 2) a): the 200 (OK) to the participating function's UPDATE or re-INVITE modifying the pre-established
// session; the session was established with an implicit floor request (the client's own offer), the server's offer
// has neither "mc_implicit_request" nor "mc_granted" (TS 37.579-2 test 5.4 step 8). Clause 14.3.8: without
// "mc_floor_ssrc" in the offer, none in the answer.
void test_pre_session_modify_answer_fmtp() {
  for (const char *method : {"UPDATE", "INVITE"})
    for (const bool offered_floor_ssrc : {true, false}) {
      auto c = authorised_client();
      with_pre_session(*c);
      c->pre_session_->local.implicit_request = true;
      c->pre_session_->local.floor_ssrc = 0x4321;
      SipMessage message;
      message.method = method;
      message.dialog_id = c->pre_session_->dialog;
      message.remote_media = server_media(*c);
      message.remote_media->implicit_request = message.remote_media->granted = false;
      message.remote_media->granted_audio_ssrc = 0;
      message.remote_media->floor_priority = 3;
      if (!offered_floor_ssrc) message.remote_media->floor_ssrc = 0;
      const auto answer = c->pre_session_request(message);
      check(answer && answer->status_code == 200 && answer->local_media && !answer->local_media->implicit_request &&
                !answer->local_media->granted && !answer->local_media->granted_audio_ssrc &&
                answer->local_media->floor_priority == 3,
            (std::string("TS 24.380 14.3.1 p1: the 200 (OK) to the session's ") + method +
             " has no \"mc_implicit_request\", \"mc_granted\" or \"mc_ssrc\" the offer lacked (14.3.3: the offered "
             "\"mc_priority\" returned)")
                .c_str());
      check(answer && answer->local_media && (answer->local_media->floor_ssrc != 0) == offered_floor_ssrc,
            (std::string("TS 24.380 14.3.8 p1: the answer to the session's ") + method +
             (offered_floor_ssrc ? " with" : " without") + " \"mc_floor_ssrc\" in the offer " +
             (offered_floor_ssrc ? "has" : "has no") + " \"mc_floor_ssrc\"")
                .c_str());
      check(c->pre_session_->local.implicit_request,
            "TS 24.380 14.3.1: the session's own offer is unchanged, only the answer leaves the parameter out");
    }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.6.2.2.1 (over the pre-established session), "On call establishment by interaction with the
// media plane": "3) if the <ambient-listening-type> element [...] in the sent SIP REFER request was set to a value of
// "local-init": a) shall cache the value of "listened-to MCPTT user" as the ambient listening client role for this
// call; or b) if [...] "remote-init" shall cache the value of "listening MCPTT user" [...]". Clause 11.1.6.2.2.3 (the
// user's release over the session): "If the procedures of clause 6.2.5.2 were successful: [...] 3) shall clear the
// cache of the data stored as: a) ambient listening client role; and b) ambient listening type".
void test_ambient_pre_session() {
  for (const auto &[kind, role] : {std::pair{"local", "listened-to"}, std::pair{"remote", "listening"}}) {
    auto c = authorised_client();
    with_pre_session(*c);
    check(c->pre_session_usable(), "8.2.1: the pre-established session usable");
    c->ambient_call(std::string(kind) + " " + bob);
    check(c->call_over_pre_session() && mcx::fake_sip::count("REFER") == 1, "11.1.6.2.2.1: the REFER sent");
    const bool local_init = std::string(kind) == "local";
    const auto accepted = events_of([&] {
      harness::answer_last(
          "REFER", harness::response(200, {{"Feature-Caps", "*;+g.3gpp.mcptt.ambient-listening-call-release"}}));
    });
    if (local_init)
      check(!indicates_progress(accepted) && !indicates_established(accepted) &&
                c->status_.value("call_state", "") == "idle",
            "TS 24.379 11.1.6.2.2.1 p8 2): the 2xx to the REFER of a locally initiated ambient listening call: no "
            "indication that the call setup is in progress");
    mcx::PreEstablishedMessage connect;
    connect.type = mcx::PreEstablishedMessageType::Connect;
    connect.session_type = mcx::PreEstablishedSessionType::Private;
    connect.session_identity = "sip:session-1@mcx.test";
    connect.inviting_user = alice;
    connect.invited_user = bob;
    const auto connected = events_of([&] { c->pre_session_message(connect); });
    // The Connect is that of this client's own REFER, accepted whatever the call state shows (a locally initiated
    // call shows none): the call established over the session, its session identity taken.
    check(c->session_uri_ == connect.session_identity,
          "11.1.6.2.2.1 p9 (TS 24.380 9.2.2.3.5): the Connect of this client's own REFER accepted, the call "
          "established over the session");
    const bool local = local_init;
    if (local)
      check(!indicates_established(connected) && c->status_.value("call_state", "") != "active",
            "TS 24.379 11.1.6.2.2.1 p9 1): the call established, locally initiated: no indication to the user that it "
            "has been successfully established");
    else
      check(indicates_established(connected) && c->status_.value("call_state", "") == "active",
            "TS 24.379 11.1.6.2.2.1 p9 2): the call established, remotely initiated: the user is told it has been "
            "successfully established");
    check(c->ambient_ && c->ambient_->type == std::string(kind) + "-init",
          "TS 24.379 11.1.6.2.2.1 p9 4): the <ambient-listening-type> of the REFER cached as the call's ambient "
          "listening "
          "type");
    check(c->ambient_ && c->ambient_->role == role,
          local ? "TS 24.379 11.1.6.2.2.1 3)a): local-init: the role cached as listened-to MCPTT user"
                : "TS 24.379 11.1.6.2.2.1 3)b): remote-init: the role cached as listening MCPTT user");
    // The user's release over the session (clause 6.2.5.2: REFER "BYE"), successful on its 2xx.
    if (c->ambient_) c->ambient_->release_allowed = true;
    const auto refers = mcx::fake_sip::count("REFER");
    c->hangup_command();
    check(mcx::fake_sip::count("REFER") == refers + 1, "11.1.6.2.2.3 2): the REFER of clause 6.2.5.2 sent");
    harness::answer_last("REFER", harness::response(200));
    check(!c->ambient_, "TS 24.379 11.1.6.2.2.3 3)a): the ambient listening client role cleared");
    check(!c->ambient_, "TS 24.379 11.1.6.2.2.3 3)b): the ambient listening type cleared");
  }
}


//==============================================================================
// MIKEY-SAKKE I_MESSAGE of a private call (TS 24.379 clauses 11.1.1.2.1.1, 11.1.1.2.1.2, 11.1.6.2.1.1, 11.1.6.2.1.2
// with TS 33.180 clause 7.2.2 and annex E)
//==============================================================================

const std::string kms_uri = "https://kms.test:8443";

// The current time in NTP seconds (since 1900).
std::uint64_t ntp_now() {
  return static_cast<std::uint64_t>(std::time(nullptr)) + 2208988800ULL;
}

//------------------------------------------------------------------------------
// A KMS stand-in (TS 33.180 annex D: KMSInit, KMSKeyProv, KmsCertCache) over HTTPS on 127.0.0.1, with a self-signed
// certificate for kms.test; the client reaches it through its address map. The key material of each identity (the
// one the access token names) is issued by mcx_keying from the stand-in's KMS authority.
struct KmsStandIn {
  mcx::keying::Authority authority = mcx::keying::create_authority({kms_uri, 2592000, 0});
  std::string ca_file;
  int port = 0;
  std::map<std::string, std::vector<std::string>> requests; // identity -> request paths
  std::mutex mutex;

  KmsStandIn() {
    const auto dir = std::filesystem::temp_directory_path() / ("mcx-kms-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    ca_file = (dir / "kms.crt").string();
    // A self-signed certificate (the trust anchor of the client's HTTPS) for kms.test.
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
// Helper: a client with protected media, its identity keys provisioned by its own procedure (TS 33.180 clause 5.3.3,
// Client::provision_identity_keys) from the KMS stand-in with its access token.
std::unique_ptr<Client> protected_client(KmsStandIn &kms) {
  auto c = harness::client([&kms](mcx::Json &cfg) {
    cfg["server_address"] = "127.0.0.1";
    cfg["tls"]["ca_file"] = kms.ca_file;
    cfg["address_map"] = kms.address_map();
    cfg["security"] = kms.security();
  });
  c->authorized_ = true;
  c->registered_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  c->token_ = alice; // the stand-in KMS provisions the identity the token names
  c->provision_identity_keys();
  return c;
}

// The peer's key management client (bob), provisioned by the same KMS.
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

// Helper: the base64 I_MESSAGE of the first "a=key-mgmt:mikey" line in a text (an SDP, or a REFER's entry), or none.
std::string key_mgmt_of_sdp(const std::string &text) {
  const std::string tag = "a=key-mgmt:mikey ";
  const auto at = text.find(tag);
  if (at == std::string::npos) return {};
  auto end = at + tag.size();
  while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '+' ||
                               text[end] == '/' || text[end] == '='))
    ++end;
  return text.substr(at + tag.size(), end - at - tag.size());
}

// Helper: whether the peer's key management client accepts the I_MESSAGE as signed by the expected initiator, and
// the PCK it extracts.
std::optional<mcx::keying::KeyMessage> peer_accepts(Peer &peer, const std::string &expected,
                                                    const std::string &message) {
  try {
    return peer.keys.accept_pck(expected, message).first;
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.1 step 11 (the originated private call, end-to-end protected): "a) if necessary, shall
// instruct the key management client to request keying material from the key management server as described in
// 3GPP TS 33.180; b) shall use the keying material to generate a PCK"; clause 11.1.6.2.1.1 step 10 (the ambient
// listening call) "a) [...]; b) [...]; [...] g) shall sign the MIKEY-SAKKE I_MESSAGE using the originating MCPTT user's
// signing key provided in the keying material together with a time related parameter, and add this to the MIKEY-SAKKE
// payload". Checked by the invited user's key management client (bob, the same KMS): the I_MESSAGE in a=key-mgmt
// opens as signed by alice, with the PCK and PCK-ID the client bound to the call; a tampered copy does not.
void test_mikey_originating(KmsStandIn &kms, Peer &bob_keys) {
  auto c = protected_client(kms);
  check(c->keys_ != nullptr, "the key management client provisioned");
  check(kms.count(alice, "/init") >= 1 && kms.count(alice, "/keyprov") >= 1,
        "TS 24.379 11.1.1.2.1.1 11)a): the keying material requested from the KMS (KMSInit, KMSKeyProv)");
  c->private_call(bob + " auto");
  const auto *invite = mcx::fake_sip::last("INVITE");
  const auto message = invite && invite->media ? invite->media->key_mgmt : std::string{};
  check(!message.empty(), "11.1.1.2.1.1 11): the I_MESSAGE in the SDP offer");
  const auto pck = peer_accepts(bob_keys, alice, message);
  check(pck.has_value(), "TS 24.379 11.1.1.2.1.1 11)b): a PCK generated from the keying material, opened by bob");
  check(pck && c->status_.value("private_key_id", 0u) == pck->csb_id,
        "11.1.1.2.1.1 11)b): the PCK bound to the call is the one sent");
  check(!peer_accepts(bob_keys, alice, tampered(message)), "11.1.1.2.1.1 11)g): a tampered I_MESSAGE is refused");

  // The ambient listening call.
  c = protected_client(kms);
  const auto before = kms.count(alice, "/keyprov");
  check(before >= 1, "TS 24.379 11.1.6.2.1.1 10)a): the keying material requested from the KMS");
  c->ambient_call("remote " + bob);
  invite = mcx::fake_sip::last("INVITE");
  const auto ambient = invite && invite->media ? invite->media->key_mgmt : std::string{};
  const auto ambient_pck = peer_accepts(bob_keys, alice, ambient);
  check(ambient_pck.has_value(), "TS 24.379 11.1.6.2.1.1 10)b): a PCK generated from the keying material");
  check(ambient_pck && mcx::KeyClient::initiator(ambient) == alice && !peer_accepts(bob_keys, alice, tampered(ambient)),
        "TS 24.379 11.1.6.2.1.1 10)g): the I_MESSAGE signed with alice's signing key (a tampered copy fails)");
  check(!peer_accepts(bob_keys, carol, ambient),
        "11.1.6.2.1.1 10)g): the signature is alice's, not another user's");

  // TS 24.379 clause 11.1.1.2.2.1 (the private call over the pre-established session, a REFER) "If the MCPTT user is
  // initiating a private call and an end-to-end security context needs to be established the MCPTT client: 1) if
  // necessary, shall instruct the key management client to request keying material from the key management server
  // [...]; 2) shall use the keying material to generate a PCK [...]; [...] 7) shall sign the MIKEY-SAKKE I_MESSAGE using
  // the originating MCPTT user's signing key provided in the keying material together with a time related parameter";
  // clause 11.1.6.2.2.1 (the ambient listening call over the session) p5 the same. The I_MESSAGE is in the SDP offer of
  // the REFER's entry (its hname "body").
  for (const bool ambient_call : {false, true}) {
    c = protected_client(kms);
    with_pre_session(*c);
    const auto keyprov = kms.count(alice, "/keyprov");
    if (ambient_call)
      c->ambient_call("remote " + bob);
    else
      c->private_call(bob + " auto");
    const auto refer = refer_text(mcx::fake_sip::last("REFER"));
    const auto key_mgmt = key_mgmt_of_sdp(refer);
    check(mcx::fake_sip::count("REFER") == 1 && !key_mgmt.empty(),
          "11.1.1.2.2.1, 11.1.6.2.2.1: the REFER's SDP offer carries the I_MESSAGE");
    const auto opened = peer_accepts(bob_keys, alice, key_mgmt);
    if (!ambient_call) {
      check(keyprov >= 1 && c->keys_ != nullptr,
            "TS 24.379 11.1.1.2.2.1 p3 1): the keying material requested from the KMS (REFER path)");
      check(opened && c->status_.value("private_key_id", 0u) == opened->csb_id,
            "TS 24.379 11.1.1.2.2.1 p3 2): a PCK generated from the keying material, bound to the call (REFER path)");
      check(opened && !peer_accepts(bob_keys, alice, tampered(key_mgmt)) && !peer_accepts(bob_keys, carol, key_mgmt),
            "TS 24.379 11.1.1.2.2.1 p3 7): the I_MESSAGE signed with alice's signing key (REFER path)");
    } else {
      check(keyprov >= 1 && c->keys_ != nullptr,
            "TS 24.379 11.1.6.2.2.1 p5 1): the keying material requested from the KMS (ambient listening, REFER path)");
      check(opened && c->status_.value("private_key_id", 0u) == opened->csb_id,
            "TS 24.379 11.1.6.2.2.1 p5 2): a PCK generated from the keying material (ambient listening, REFER path)");
      check(opened && !peer_accepts(bob_keys, alice, tampered(key_mgmt)) && !peer_accepts(bob_keys, carol, key_mgmt),
            "TS 24.379 11.1.6.2.2.1 p5 7): the I_MESSAGE signed with alice's signing key (ambient listening, REFER "
            "path)");
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.2 step 4 (a received protected private call) and clause 11.1.6.2.1.2 step 3 (a received
// ambient listening call): "a) shall extract the MCPTT ID of the originating MCPTT user from the initiator field
// (IDRi) of the I_MESSAGE [...]; b) shall convert the MCPTT ID to a UID [...]; c) shall use the UID to validate the
// signature of the MIKEY-SAKKE I_MESSAGE [...]; [...] e) [...] i) shall extract and decrypt the encapsulated PCK using
// the terminating user's (KMS provisioned) UID key [...]; and ii) shall extract the PCK-ID, from the payload".
// Step 4 d): a failed authentication is refused (488, warning 136).
void test_mikey_terminating(KmsStandIn &kms, Peer &bob_keys) {
  struct Kind {
    const char *session_type, *answer_mode, *a, *b, *c, *ei, *eii;
  };
  for (const auto &kind :
       {Kind{"private", "Answer-Mode", "TS 24.379 11.1.1.2.1.2 4)a): IDRi extracted: the call's I_MESSAGE from bob",
             "TS 24.379 11.1.1.2.1.2 4)b): bob's MCPTT ID converted to the UID that validates",
             "TS 24.379 11.1.1.2.1.2 4)c): the signature validated (a tampered I_MESSAGE refused, 488)",
             "TS 24.379 11.1.1.2.1.2 4)e)i): the PCK decrypted with alice's UID key",
             "TS 24.379 11.1.1.2.1.2 4)e)ii): the PCK-ID extracted"},
        Kind{"ambient-listening", "Priv-Answer-Mode",
             "TS 24.379 11.1.6.2.1.2 3)a): IDRi extracted: the call's I_MESSAGE from bob",
             "TS 24.379 11.1.6.2.1.2 3)b): bob's MCPTT ID converted to the UID that validates",
             "TS 24.379 11.1.6.2.1.2 3)c): the signature validated (a tampered I_MESSAGE refused, 488)",
             "TS 24.379 11.1.6.2.1.2 3)e)i): the PCK decrypted with alice's UID key",
             "TS 24.379 11.1.6.2.1.2 3)e)ii): the PCK-ID extracted"}}) {
    const bool ambient = std::string(kind.session_type) == "ambient-listening";
    const auto offer = [&](Client &c, const std::string &key_mgmt, const std::string &calling) {
      McpttInfo info;
      info.session_type = kind.session_type;
      info.request_uri = alice;
      info.calling_user = calling;
      if (ambient) info.ambient_listening_type = "local-init";
      auto message = request("INVITE", info, "protected-call", {{kind.answer_mode, "Auto"}});
      message.remote_media = server_media(c);
      message.remote_media->key_mgmt = key_mgmt;
      return ambient ? c.incoming_ambient(message, mcx::message_info(message))
                     : c.incoming_private(message, mcx::message_info(message));
    };
    auto [pck, message] = bob_keys.keys.make_pck(alice);
    auto c = protected_client(kms);
    const auto accepted = offer(*c, message, bob);
    check(accepted.status_code == 200, kind.a);
    check(accepted.status_code == 200, kind.b);
    check(c->status_.value("private_key_id", 0u) == pck.csb_id, kind.eii);
    // The member the call path runs (Client::accept_private_key), on another client of alice (the first refuses the
    // same I_MESSAGE again as a replay, TS 33.180 annex E.6.10).
    const auto opened = protected_client(kms)->accept_private_key(message, bob);
    check(opened.key == pck.key && opened.csb_id == pck.csb_id, kind.ei);
    // IDRi not the calling user's MCPTT ID: refused.
    c = protected_client(kms);
    const auto wrong_sender = offer(*c, message, carol);
    check(wrong_sender.status_code == 488, kind.a);
    // The signature does not validate.
    c = protected_client(kms);
    const auto refused = offer(*c, tampered(message), bob);
    check(refused.status_code == 488 && harness::response(488).status_code == 488 &&
              std::string(mcx::get_header(refused.headers, "Warning")).find("136") != std::string::npos,
          kind.c);
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.1, on the 200 (OK) of a first-to-answer call, step 2): "a) shall extract the MCPTT ID of
// the sender of the SIP 200 (OK) response from the initiator field (IDRi) of the I_MESSAGE [...]; b) shall convert
// the MCPTT ID to a UID [...]; c) shall use the UID to validate the signature of the MIKEY-SAKKE I_MESSAGE [...]; [...]
// e) [...] i) shall extract and decrypt the encapsulated PCK using the originating user's (KMS provisioned) UID key
// [...]; and ii) shall extract the PCK-ID". And clause 11.1.1.2.1.2 step 5) (the invitee of a first-to-answer call
// answers with a PCK): "a) if necessary, shall instruct the key management client to request keying material [...];
// b) shall use the keying material to generate a PCK [...]; [...] g) shall sign the MIKEY-SAKKE I_MESSAGE using the
// MCPTT user's signing key provided in the keying material together with a time related parameter".
void test_mikey_first_to_answer(KmsStandIn &kms, Peer &bob_keys) {
  // The caller (alice) and bob's PCK in his 200 (OK). One client at a time (each holds its media ports).
  struct Answered {
    bool ok = false, failure_recorded = false;
    std::uint32_t key_id = 0;
  };
  const auto answered = [&](const std::string &key_mgmt) {
    auto c = protected_client(kms);
    c->dialog_ = "fta-call";
    c->call_type_ = "private";
    c->first_to_answer_ = true;
    c->awaiting_answer_key_ = true;
    c->answer_key_senders_ = {bob, carol};
    auto media = server_media(*c);
    media.key_mgmt = key_mgmt;
    Answered result;
    result.ok = c->answer_private_key(media);
    result.failure_recorded = c->status_.contains("last_call_failure");
    result.key_id = c->status_.value("private_key_id", 0u);
    return result;
  };
  auto [pck, message] = bob_keys.keys.make_pck(alice);
  const auto valid = answered(message);
  check(valid.ok, "TS 24.379 11.1.1.2.1.1 2)a) (200 (OK) of a first-to-answer call): the sender bob taken from IDRi, an invited user");
  check(valid.ok, "TS 24.379 11.1.1.2.1.1 2)b) (200 (OK) of a first-to-answer call): bob's MCPTT ID converted to the UID that validates");
  check(valid.key_id == pck.csb_id, "TS 24.379 11.1.1.2.1.1 2)e)ii) (200 (OK) of a first-to-answer call): the PCK-ID extracted");
  check(protected_client(kms)->accept_private_key(message, bob).key == pck.key,
        "TS 24.379 11.1.1.2.1.1 2)e)i) (200 (OK) of a first-to-answer call): the PCK decrypted with alice's UID key");
  const auto tamper = answered(tampered(message));
  check(!tamper.ok && tamper.failure_recorded,
        "TS 24.379 11.1.1.2.1.1 2)c) (200 (OK) of a first-to-answer call): a signature that does not validate: the call released (step 2)d))");
  Peer dave(kms, "sip:dave.mcptt@mcx.test");
  auto [dave_pck, dave_message] = dave.keys.make_pck(alice);
  check(!answered(dave_message).ok, "TS 24.379 11.1.1.2.1.1 2)a) (200 (OK) of a first-to-answer call): IDRi names a user not invited: refused");

  // The invitee (alice) of bob's first-to-answer call answers with a PCK to bob.
  auto c = protected_client(kms);
  check(kms.count(alice, "/keyprov") >= 1,
        "TS 24.379 11.1.1.2.1.2 5)a): the keying material requested from the KMS");
  McpttInfo info;
  info.session_type = "first-to-answer";
  info.request_uri = alice;
  info.calling_user = bob;
  auto invitation = request("INVITE", info, "fta-invite", {{"Priv-Answer-Mode", "Manual"}});
  invitation.remote_media = server_media(*c);
  check(c->incoming_private(invitation, mcx::message_info(invitation)).status_code == 180, "the invitation rings");
  c->answer_command("answer");
  const auto *answer = mcx::fake_sip::last("ANSWER");
  const auto answer_key = answer && answer->response.local_media ? answer->response.local_media->key_mgmt : "";
  const auto opened = peer_accepts(bob_keys, alice, answer_key);
  check(opened.has_value(), "TS 24.379 11.1.1.2.1.2 5)b): a PCK generated from the keying material, opened by bob");
  check(opened && c->status_.value("private_key_id", 0u) == opened->csb_id, "11.1.1.2.1.2 5): the PCK bound");
  check(opened && !peer_accepts(bob_keys, alice, tampered(answer_key)) && !peer_accepts(bob_keys, carol, answer_key),
        "TS 24.379 11.1.1.2.1.2 5)g): the I_MESSAGE signed with alice's signing key");
}

//------------------------------------------------------------------------------
// The emergency first-to-answer call (clause 6.2.8.3.2: MEPC 2, MEPP 4, with the alert MPEA 2) whose answering
// invitee's I_MESSAGE fails authentication. TS 24.379 clause 11.1.1.2.1.1, on the 200 (OK): "2) [...] d) if
// authentication verification of the MIKEY-SAKKE I_MESSAGE fails: i) if the sent SIP INVITE request was a request for
// an MCPTT emergency private call and if the MCPTT emergency private call state is set to "MEPC 2:
// emergency-pc-requested, the MCPTT client: A) shall set the MCPTT emergency private call state to "MEPC 1:
// emergency-pc-capable"; B) if the MCPTT emergency private priority state of the private call is "MEPP 4:
// confirm-pending" shall set [...] "MEPP 1: no-emergency"; and C) if the sent SIP request for an MCPTT emergency private
// call contained [...] an <alert-ind> element set to a value of "true", shall set the MCPTT private emergency alert state
// to "MPEA 1: no-alert"". Driven as the SIP engine delivers a 2xx: the answer's media (on_media), the dialog confirmed,
// then the INVITE's response handler. Clause 11.1.1.2.2.1 (over the pre-established session, the REFER), on the
// re-INVITE in the session targeted by the REFER: "1) if the sent SIP REFER request was a request to originate a
// first-to-answer call: a) if the received SIP re-INVITE request contains an SDP offer including an a=key-mgmt
// attribute field with a "mikey" attribute value containing a MIKEY-SAKKE I_MESSAGE: i) shall extract the MCPTT ID of
// the sender of the SIP 200 (OK) response from the initiator field (IDRi) of the I_MESSAGE [...]; ii) shall convert the
// MCPTT ID to a UID [...]; iii) shall use the UID to validate the signature of the MIKEY-SAKKE I_MESSAGE [...]; iv) if
// authentication verification of the MIKEY-SAKKE I_MESSAGE fails: A) [MEPC 1]; B) [MEPP 4 -> MEPP 1]; C) [<alert-ind>
// "true" sent: MPEA 1]; and v) if the signature of the MIKEY-SAKKE I_MESSAGE was successfully validated: A) shall
// extract and decrypt the encapsulated PCK using the originating user's (KMS provisioned) UID key [...]; and B) shall
// extract the PCK-ID, from the payload".
void test_mikey_first_to_answer_emergency(KmsStandIn &kms, Peer &bob_keys) {
  auto [pck, message] = bob_keys.keys.make_pck(alice);
  // On-demand: the 200 (OK) with a tampered I_MESSAGE.
  {
    auto c = protected_client(kms);
    c->first_to_answer_call(bob + " " + carol + " emergency alert");
    check(mcx::fake_sip::count("INVITE") == 1 && c->mepc_ == 2 && c->mepp_ == 4 && c->mpea_ == 2,
          "6.2.8.3.2: the emergency first-to-answer INVITE with the alert: MEPC 2, MEPP 4, MPEA 2");
    const auto dialog = c->dialog_;
    auto media = server_media(*c);
    media.key_mgmt = tampered(message);
    mcx::fake_sip::callbacks().on_media(dialog, media);
    c->call_state(dialog, SipCallState::confirmed, 200);
    harness::answer_last("INVITE", harness::response(200));
    check(c->status_.contains("last_call_failure"),
          "11.1.1.2.1.1 2)d): the I_MESSAGE that fails authentication refused");
    check(c->mepc_ == 1,
          "TS 24.379 11.1.1.2.1.1 p4 2)d)i)A): the I_MESSAGE fails authentication: MEPC 1: emergency-pc-capable");
    check(c->mepp_ == 1,
          "TS 24.379 11.1.1.2.1.1 p4 2)d)i)B): the I_MESSAGE fails authentication: MEPP 4 -> MEPP 1: no-emergency");
    check(c->mpea_ == 1, "TS 24.379 11.1.1.2.1.1 p4 2)d)i)C): the I_MESSAGE fails authentication, <alert-ind> true "
                         "sent: MPEA 1: no-alert");
  }
  // Over the pre-established session: the re-INVITE for the REFER.
  const auto reinvite_for_refer = [&](Client &c, const std::string &key_mgmt) {
    harness::answer_last("REFER", harness::response(200));
    auto reinvite = request("INVITE", McpttInfo{}, "pre-session-dialog");
    reinvite.remote_media = server_media(c);
    reinvite.remote_media->key_mgmt = key_mgmt;
    return c.pre_session_request(reinvite);
  };
  {
    auto c = protected_client(kms);
    with_pre_session(*c);
    c->first_to_answer_call(bob + " " + carol);
    check(mcx::fake_sip::count("REFER") == 1 && c->call_over_pre_session(),
          "11.1.1.2.2.1: the first-to-answer call goes over the pre-established session (REFER)");
    const auto answer = reinvite_for_refer(*c, message);
    const bool accepted = answer && answer->status_code == 200;
    check(accepted, "TS 24.379 11.1.1.2.2.1 p10 1)a)i): the re-INVITE's I_MESSAGE: the sender bob taken from IDRi, an "
                    "invited user");
    check(accepted, "TS 24.379 11.1.1.2.2.1 p10 1)a)ii): bob's MCPTT ID converted to the UID that validates");
    check(accepted, "TS 24.379 11.1.1.2.2.1 p10 1)a)iii): the signature validated with the UID");
    check(c->status_.value("private_key_id", 0u) == pck.csb_id,
          "TS 24.379 11.1.1.2.2.1 p10 1)a)v)B): the PCK-ID extracted from the payload");
    // The PCK the client bound is bob's: the protection layer refuses another key under the same PCK-ID.
    bool same_key = true;
    try {
      c->protection_.set_private(pck, true);
    } catch (const std::exception &) {
      same_key = false;
    }
    check(accepted && same_key,
          "TS 24.379 11.1.1.2.2.1 p10 1)a)v)A): the PCK decrypted with alice's UID key (the bound PCK is bob's)");
  }
  {
    auto c = protected_client(kms);
    with_pre_session(*c);
    c->first_to_answer_call(bob + " " + carol + " emergency alert");
    check(c->mepc_ == 2 && c->mepp_ == 4 && c->mpea_ == 2,
          "6.2.8.3.2: the emergency first-to-answer REFER: MEPC 2, MEPP 4, MPEA 2");
    const auto answer = reinvite_for_refer(*c, tampered(message));
    check(answer && answer->status_code == 488,
          "TS 24.379 11.1.1.2.2.1 p10 1)a)iii): a signature that does not validate: the re-INVITE refused");
    check(c->mepc_ == 1,
          "TS 24.379 11.1.1.2.2.1 p10 1)a)iv)A): the I_MESSAGE fails authentication: MEPC 1: emergency-pc-capable");
    check(c->mepp_ == 1, "TS 24.379 11.1.1.2.2.1 p10 1)a)iv)B): the I_MESSAGE fails authentication: MEPP 4 -> MEPP 1");
    check(c->mpea_ == 1,
          "TS 24.379 11.1.1.2.2.1 p10 1)a)iv)C): the I_MESSAGE fails authentication, <alert-ind> true sent: MPEA 1");
  }
  // Clause 11.1.1.2.2.1 p10 1)a)iv): "D) shall release the session as specified in the procedures of clause
  // 11.1.3.1.2.1 with the following clarifications: I) shall include in the SIP BYE request an
  // application/vnd.3gpp.mcptt-info+xml MIME body containing a <release-reason> element set to a value of
  // "authentication of the MIKEY-SAKE I_MESSAGE failed"; and II) shall skip the remaining steps in the present clause".
  // Clause 11.1.3.1.2.1 -> clause 6.2.5.2: "2) shall generate an initial SIP REFER request outside a dialog [...]; 3)
  // shall set the Request-URI of the SIP REFER request to the public service identity identifying the pre-established
  // session [...]; 6) shall set the Refer-To header field of the SIP REFER request to the MCPTT session identity to
  // release; 7) shall include the "method" SIP URI parameter with the value "BYE" in the URI in the Refer-To header
  // field; 8) shall include a Target-Dialog header field". The BYE the REFER asks for carries the MCPTT-Info: the
  // Content-Type and hname "body" of the Refer-To URI (RFC 3261 19.1.1). Suite P.1.10 step 12 (emulator).
  {
    auto c = protected_client(kms);
    with_pre_session(*c);
    c->first_to_answer_call(bob + " " + carol);
    const auto refers = mcx::fake_sip::count("REFER");
    const auto byes = mcx::fake_sip::count("BYE");
    const auto answer = reinvite_for_refer(*c, tampered(message));
    while (!c->pending_.empty()) {
      auto task = std::move(c->pending_.front());
      c->pending_.pop_front();
      task();
    }
    check(answer && answer->status_code != 200,
          "TS 24.379 11.1.1.2.2.1 p10 1)a)iv)D)II): the remaining steps skipped: the re-INVITE not accepted (no 200)");
    const auto *release = mcx::fake_sip::count("REFER") == refers + 1 ? mcx::fake_sip::last("REFER") : nullptr;
    const auto refer_to = release ? std::string(mcx::get_header(release->headers, "Refer-To")) : std::string();
    check(release && release->target == "sip:pre-session@mcx.test" && refer_to.find(";method=BYE") != std::string::npos &&
              !std::string(mcx::get_header(release->headers, "Target-Dialog")).empty() &&
              mcx::get_header(release->headers, "Refer-Sub") == "false",
          "TS 24.379 11.1.1.2.2.1 p10 1)a)iv)D) -> 11.1.3.1.2.1 -> 6.2.5.2 2), 3), 4), 6), 7), 8): the call released "
          "by a REFER to the pre-established session, Refer-To method \"BYE\", Target-Dialog");
    check(mcx::fake_sip::count("BYE") == byes, "11.1.1.2.2.1 p10 1)a)iv)D): the pre-established session is kept (no "
                                               "BYE of its dialog)");
    const auto decoded = mcx::unescape_uri_header(refer_to);
    check(release && decoded.find("Content-Type=application/vnd.3gpp.mcptt-info+xml") != std::string::npos &&
              decoded.find("<release-reason>authentication of the MIKEY-SAKE I_MESSAGE failed</release-reason>") !=
                  std::string::npos,
          "TS 24.379 11.1.1.2.2.1 p10 1)a)iv)D)I): the BYE asked for carries the MCPTT-Info <release-reason> "
          "\"authentication of the MIKEY-SAKE I_MESSAGE failed\" (the hname \"body\" of the Refer-To URI)");
  }
}

} // namespace

int main() {
  const std::pair<const char *, void (*)()> tests[] = {
      {"emergency_private_call_granted", test_emergency_private_call_granted},
      {"emergency_private_call_refused", test_emergency_private_call_refused},
      {"emergency_private_call_cancel", test_emergency_private_call_cancel},
      {"emergency_private_call_cancel_responses", test_emergency_private_call_cancel_responses},
      {"emergency_private_call_refer", test_emergency_private_call_refer},
      {"third_party_cancel", test_third_party_cancel},
      {"private_priority_info", test_private_priority_info},
      {"private_call_reinvite", test_private_call_reinvite},
      {"private_call_reinvite_transfer", test_private_call_reinvite_transfer},
      {"announced_transfer_existing", test_announced_transfer_existing},
      {"first_to_answer_mepp", test_first_to_answer_mepp},
      {"callback_requesting_entry", test_callback_requesting_entry},
      {"callback_target_entry", test_callback_target_entry},
      {"callback_fulfilment", test_callback_fulfilment},
      {"service_outcomes", test_service_outcomes},
      {"remote_call_silent", test_remote_call_silent},
      {"forwarding_lists_cached", test_forwarding_lists_cached},
      {"first_to_answer_not_forwarded", test_first_to_answer_not_forwarded},
      {"busy_rejection", test_busy_rejection},
      {"transfer_leg_forwarded", test_transfer_leg_forwarded},
      {"failed_followup_leaves_no_indicator", test_failed_followup_leaves_no_indicator},
      {"pre_session_forwarding_refer", test_pre_session_forwarding_refer},
      {"forwarded_without_request", test_forwarded_without_request},
      {"forwarding_to_functional_alias", test_forwarding_to_functional_alias},
      {"private_location_with_implicit_request", test_private_location_with_implicit_request},
      {"group_location_with_implicit_request", test_group_location_with_implicit_request},
      {"ambient_originating", test_ambient_originating},
      {"ambient_terminating", test_ambient_terminating},
      {"ambient_pre_session", test_ambient_pre_session},
      {"first_to_answer_pre_session_sdp", test_first_to_answer_pre_session_sdp},
      {"no_floor_pre_session_offer", test_no_floor_pre_session_offer},
      {"pre_session_modify_answer_fmtp", test_pre_session_modify_answer_fmtp},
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
    const std::pair<const char *, MikeyTest> mikey_tests[] = {
        {"mikey_originating", test_mikey_originating},
        {"mikey_terminating", test_mikey_terminating},
        {"mikey_first_to_answer", test_mikey_first_to_answer},
        {"mikey_first_to_answer_emergency", test_mikey_first_to_answer_emergency}};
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
  return harness::finish("private_states");
}
