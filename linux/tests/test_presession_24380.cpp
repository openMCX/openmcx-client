//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCPTT client's call setup control over a pre-established session (TS 24.380 clause 9.2.2) and of
// its reading of the pre-established session call control messages (TS 24.380 clause 8.3), item by item. The Client
// is driven in-process (tests/client_harness.hpp): the session is set up by the client's own "pre-establish" command
// and the SIP events the engine reports, the participating function's Connect and Disconnect come as "MCPC" RTCP APP
// datagrams on the session's media plane control channel (Client::pre_session_floor), a request the client sends is
// answered through its recorded handler. Each check asserts what the cited item requires, read from the
// specification's text; the item is cited as "TS 24.380 <clause> <item>".
//
// Where the client keeps the state of the clause 9.2.2 state machine: Client::pre_session_->control
// (mcx::PreEstablishedClient, libmcx), one per pre-established session (Client::pre_session_).
//
// Specifications: TS 24.380 V19.2.0 (Rel-19), TS 24.379 V19.7.0 (Rel-19).

#include "client_harness.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <ctime>

namespace {

using harness::check;
using mcx::Client;
using mcx::McpttInfo;
using mcx::PreEstablishedClientState;
using mcx::PreEstablishedMessage;
using mcx::PreEstablishedMessageType;
using mcx::PreEstablishedSessionType;
using mcx::SipCallState;
using mcx::SipMessage;

const std::string bob = "sip:bob.mcptt@mcx.test";
const std::string alice = "sip:alice.mcptt@mcx.test";
const std::string operations = "sip:operations@mcx.test";
const std::string session_identity = "sip:session-1@mcx.test";

//------------------------------------------------------------------------------
// Helper: the client under test, authorised and affiliated to its group, the server's media address the lab's
// (127.0.0.1).
std::unique_ptr<Client> ready_client() {
  auto c = harness::client([](mcx::Json &cfg) { cfg["server_address"] = "127.0.0.1"; });
  c->authorized_ = c->affiliated_ = c->registered_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  c->preconfigured_use_only_[operations] = false; // the group document read: calls allowed (no HTTP in the test)
  return c;
}

//------------------------------------------------------------------------------
// The participating function's media of the session: the lab's address, its floor control port and SSRC.
mcx::MediaDescription server_media(const Client &c) {
  auto m = c.local_;
  m.address = m.floor_address = "127.0.0.1";
  m.audio_port = 31000;
  m.rtcp_port = 31001;
  m.floor_port = 31002;
  m.floor_ssrc = 0x1234;
  m.audio_ssrc = 0x5678;
  m.queueing = false;
  m.implicit_request = m.granted = false;
  m.floor_priority.reset();
  m.ice.reset();
  return m;
}

//------------------------------------------------------------------------------
// Helper: the pre-established session set up as the client does it (TS 24.379 clause 8.2.1): "pre-establish", the
// negotiated media, the 200 (OK) with the session's URI in its Contact, the dialog confirmed. Returns its dialog.
std::string establish(Client &c) {
  c.pre_establish_command("pre-establish");
  const auto dialog = c.pre_session_->dialog;
  mcx::fake_sip::callbacks().on_media(dialog, server_media(c));
  harness::answer_last("INVITE", harness::response(200, {{"Contact", "<sip:pre-session-1@mcx.test>"}}));
  mcx::fake_sip::callbacks().on_call_state(dialog, SipCallState::confirmed, 200);
  return dialog;
}

//------------------------------------------------------------------------------
// Helper: the state of the session's state machine; Start-stop when there is none.
PreEstablishedClientState state_of(const Client &c) {
  return c.pre_session_ && c.pre_session_->control ? c.pre_session_->control->state()
                                                    : PreEstablishedClientState::StartStop;
}

//------------------------------------------------------------------------------
// A Connect or Disconnect of the participating function (TS 24.380 clauses 8.3.4 and 8.3.5).
PreEstablishedMessage pre_message(PreEstablishedMessageType type, bool ack_required = false,
                                  PreEstablishedSessionType session = PreEstablishedSessionType::Chat) {
  PreEstablishedMessage m;
  m.type = type;
  m.ack_required = ack_required;
  m.session_identity = session_identity;
  m.session_type = session;
  if (type == PreEstablishedMessageType::Connect) m.group_identity = operations;
  return m;
}

//------------------------------------------------------------------------------
// Helper: the "MCPC" packet of [message] as the client takes it on the session's control channel (the SSRC its
// pre_session_floor filters on).
std::vector<std::uint8_t> mcpc(const Client &c, PreEstablishedMessage message) {
  message.ssrc = c.pre_session_->local.floor_ssrc;
  return mcx::encode_pre_established(message);
}

//------------------------------------------------------------------------------
// Helper: a datagram from the participating function's floor control port of the session to the client (as
// Client::floor_packet hands it on). False when the client does not take it as the session's.
bool deliver(Client &c, const std::vector<std::uint8_t> &bytes) {
  mcx::Datagram datagram;
  datagram.bytes = bytes;
  datagram.source.sin_family = AF_INET;
  datagram.source.sin_port = htons(31002);
  inet_pton(AF_INET, "127.0.0.1", &datagram.source.sin_addr);
  return c.pre_session_floor(datagram);
}

bool deliver(Client &c, const PreEstablishedMessage &message) {
  return c.pre_session_ && deliver(c, mcpc(c, message));
}

//------------------------------------------------------------------------------
// A re-INVITE of the participating function in the session's dialog offering a prearranged group call of bob's
// (TS 24.379 clause 10.1.1.2.2.2).
SipMessage group_reinvite(const Client &c) {
  McpttInfo info;
  info.session_type = "prearranged";
  info.request_uri = alice;
  info.calling_user = bob;
  info.calling_group = operations;
  SipMessage m;
  m.method = "INVITE";
  m.request_uri = "sip:alice@mcx.test";
  m.from_uri = c.service();
  m.to_uri = "sip:alice@mcx.test";
  m.call_id = m.dialog_id = c.pre_session_->dialog;
  m.transaction_id = "reinvite-1";
  m.source_address = "127.0.0.1";
  m.headers = {{"P-Asserted-Identity", "<" + c.service() + ">"}};
  m.content_type = mcx::mcptt_mime;
  m.body = mcx::mcptt_info_xml(info);
  m.parts = {{m.content_type, m.body}};
  m.remote_media = *c.pre_session_->remote;
  return m;
}

//------------------------------------------------------------------------------
// TS 24.380 clause 8.3.3.4 (Warning Text field): "If the length of the <Warning Text> value is not (2 + multiple of
// 4) bytes, the <Warning Text> value shall be padded to (2 + multiple of 4) bytes. The value of the padding bytes
// should be set to zero. The padding bytes shall be ignored." A Connect of the participating function whose first
// field is a Warning Text of 3 to 6 octets (3 to 0 padding octets, set to zero and, as "should" allows, not zero),
// its MCPTT Session Identity and MCPTT Group Identity after it: the padding is skipped, the Warning Text's value has
// no padding octet, and the fields after it are read: the call offered by the Connect is taken with that session
// identity and group.
void test_warning_text_padding() {
  for (const std::string text : {"abc", "abcd", "abcde", "abcdef"}) {
    for (const std::uint8_t pad : {std::uint8_t{0x00}, std::uint8_t{0xa5}}) {
      const std::string variant = " (Warning Text of " + std::to_string(text.size()) + " octets, " +
                                  std::to_string((4 - (2 + text.size()) % 4) % 4) + " padding octet(s) " +
                                  (pad ? "0xa5" : "zero") + ")";
      auto c = ready_client();
      establish(*c);
      auto bytes = mcpc(*c, pre_message(PreEstablishedMessageType::Connect, true));
      std::vector<std::uint8_t> warning = {2, static_cast<std::uint8_t>(text.size())};
      warning.insert(warning.end(), text.begin(), text.end());
      while (warning.size() % 4) warning.push_back(pad);
      bytes.insert(bytes.begin() + 12, warning.begin(), warning.end());
      const auto words = static_cast<std::uint16_t>(bytes.size() / 4 - 1);
      bytes[2] = static_cast<std::uint8_t>(words >> 8);
      bytes[3] = static_cast<std::uint8_t>(words);

      std::optional<PreEstablishedMessage> decoded;
      try {
        decoded = mcx::decode_pre_established(bytes);
      } catch (const std::exception &) {}
      check(decoded && decoded->warning_text == text,
            ("TS 24.380 8.3.3.4 p11: \"The padding bytes shall be ignored\": the <Warning Text> value read without "
             "its padding" + variant).c_str());
      check(decoded && decoded->session_identity == session_identity && decoded->group_identity == operations,
            ("TS 24.380 8.3.3.4 p11: the padding bytes ignored: the fields after the Warning Text read" + variant)
                .c_str());
      bool taken = false;
      try {
        taken = deliver(*c, bytes);
      } catch (const std::exception &) {}
      check(taken && c->session_uri_ == session_identity && c->call_group_ == operations && c->call_type_ == "chat" &&
                state_of(*c) == PreEstablishedClientState::InUse,
            ("TS 24.380 8.3.3.4 p11: the client ignores the padding of the Connect's Warning Text: the call it offers "
             "taken with the MCPTT Session Identity and MCPTT Group Identity after it" + variant).c_str());
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.1 p10: "The MCPTT client shall create one instance of the call setup control over
// pre-established state machine per pre-established session." Clause 9.2.2.2.2: "When a pre-established session is
// created between the MCPTT client and the participating MCPTT function, as specified in 3GPP TS 24.379 [2], the
// MCPTT client: [...] 2. shall enter the 'U: Pre-established session not in use' state." Clause 9.2.2.3.3: "When the
// associated pre-established session between the MCPTT client and the MCPTT server is released the MCPTT client: [...]
// 2. shall enter the 'Start-stop' state and then the 'Call setup control over pre-established session state machine'
// is released." Driven: "pre-establish", its 200 (OK) and confirmed dialog; a call over it (in use); the
// participating function's BYE (TS 24.379 clause 8.4.1.2); a second session after it.
void test_pre_session_state_machine_lifecycle() {
  auto c = ready_client();
  c->pre_establish_command("pre-establish");
  check(c->pre_session_ && c->pre_session_->control && state_of(*c) == PreEstablishedClientState::StartStop,
        "TS 24.380 9.2.2.1 p10: the session being set up has its own state machine instance, in 'Start-stop' until "
        "the session is created");
  const auto *first = c->pre_session_->control.get();
  const auto dialog = c->pre_session_->dialog;
  mcx::fake_sip::callbacks().on_media(dialog, server_media(*c));
  harness::answer_last("INVITE", harness::response(200, {{"Contact", "<sip:pre-session-1@mcx.test>"}}));
  check(state_of(*c) == PreEstablishedClientState::StartStop,
        "TS 24.380 9.2.2.2.2 p1: the session not created before its dialog is confirmed (TS 24.379 8.2.1): "
        "'Start-stop'");
  mcx::fake_sip::callbacks().on_call_state(dialog, SipCallState::confirmed, 200);
  check(c->pre_session_ && c->pre_session_->state == "established" &&
            state_of(*c) == PreEstablishedClientState::NotInUse,
        "TS 24.380 9.2.2.2.2 2.: the pre-established session created: 'U: Pre-established session not in use'");
  check(c->pre_session_usable(), "TS 24.380 9.2.2.2.2 2.: the session not in use is available for a call");

  bool refused = false;
  try {
    c->pre_establish_command("pre-establish");
  } catch (const std::exception &) {
    refused = true;
  }
  check(refused && c->pre_session_->control.get() == first && state_of(*c) == PreEstablishedClientState::NotInUse,
        "TS 24.380 9.2.2.1 p10: one state machine instance per pre-established session: the session keeps its "
        "instance and state");

  // A call offered over the session (Connect, automatic commencement): 'U: Pre-established session in use'.
  check(deliver(*c, pre_message(PreEstablishedMessageType::Connect, true)) &&
            state_of(*c) == PreEstablishedClientState::InUse,
        "TS 24.380 9.2.2.3.2: the Connect accepted: the session in use");

  // A Connect on the session's control channel, to be sent once the session is released.
  const auto late = mcpc(*c, pre_message(PreEstablishedMessageType::Connect, true));
  // The participating function releases the session (TS 24.379 clause 8.4.1.2: its BYE answered, the dialog ends).
  mcx::fake_sip::callbacks().on_call_state(dialog, SipCallState::disconnected, 200);
  check(!c->pre_session_,
        "TS 24.380 9.2.2.3.3 2.: the session released: the 'Call setup control over pre-established session state "
        "machine' is released");
  check(c->dialog_.empty(), "TS 24.380 9.2.2.3.3 (4.1.2.3): the call over the released session ended with it");
  check(!deliver(*c, late) && c->dialog_.empty(),
        "TS 24.380 9.2.2.3.3 2.: the state machine released: a Connect on the released session's control channel "
        "is no longer taken");

  // The state machine itself (libmcx, as the client runs it): 'Start-stop' on release from either state.
  for (const bool in_use : {false, true}) {
    mcx::PreEstablishedClient machine(0x1111);
    machine.started();
    if (in_use) machine.call_refer_accepted();
    machine.stopped();
    check(machine.state() == PreEstablishedClientState::StartStop,
          in_use ? "TS 24.380 9.2.2.3.3 2.: released while 'U: Pre-established session in use': 'Start-stop'"
                 : "TS 24.380 9.2.2.3.3 2.: released while 'U: Pre-established session not in use': 'Start-stop'");
  }

  // A second session after it: a new instance, not the first one's state ('U: Pre-established session in use').
  c->pre_establish_command("pre-establish");
  check(c->pre_session_ && c->pre_session_->control && state_of(*c) == PreEstablishedClientState::StartStop,
        "TS 24.380 9.2.2.1 p10: the next pre-established session has its own state machine instance (from "
        "'Start-stop', not the released session's 'in use')");
  const auto second = c->pre_session_->dialog;
  mcx::fake_sip::callbacks().on_media(second, server_media(*c));
  harness::answer_last("INVITE", harness::response(200, {{"Contact", "<sip:pre-session-2@mcx.test>"}}));
  mcx::fake_sip::callbacks().on_call_state(second, SipCallState::confirmed, 200);
  check(state_of(*c) == PreEstablishedClientState::NotInUse,
        "TS 24.380 9.2.2.2.2 2.: the second session created: 'U: Pre-established session not in use'");
}

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.3.4: "Upon reception of a Disconnect message the MCPTT client: [...] 2. shall remain in 'U:
// Pre-established session not in use' state." The session not in use, a Disconnect (with and without the
// acknowledgement asked); and a Disconnect while the client's own REFER waits for its 2xx (the session still not in
// use, clause 9.2.2.3.5): the call ends, the session stays not in use and usable.
void test_disconnect_not_in_use() {
  for (const bool ack : {false, true}) {
    auto c = ready_client();
    establish(*c);
    check(deliver(*c, pre_message(PreEstablishedMessageType::Disconnect, ack)) &&
              state_of(*c) == PreEstablishedClientState::NotInUse && c->pre_session_usable() && c->dialog_.empty(),
          ack ? "TS 24.380 9.2.2.3.4 2.: a Disconnect (acknowledgement required) while not in use: the client "
                "remains in 'U: Pre-established session not in use'"
              : "TS 24.380 9.2.2.3.4 2.: a Disconnect while not in use: the client remains in 'U: Pre-established "
                "session not in use'");
  }
  auto c = ready_client();
  establish(*c);
  c->group_call_command("call");
  check(mcx::fake_sip::last("REFER") && c->call_over_pre_session(), "TS 24.379 10.1.1.2.2.1: the group call by REFER");
  check(deliver(*c, pre_message(PreEstablishedMessageType::Disconnect, true)) &&
            state_of(*c) == PreEstablishedClientState::NotInUse && c->pre_session_ && c->dialog_.empty(),
        "TS 24.380 9.2.2.3.4 2.: a Disconnect before the REFER's 2xx: the call set-up ends, the client remains in "
        "'U: Pre-established session not in use'");
}

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.3.5: "Upon reception of a SIP 2xx response for the SIP REFER request sent to initiate an
// MCPTT call session over a pre-established session as specified in 3GPP TS 24.379 [2], (to initiates a pre-arranged
// group call, an adhoc group call, or a private call or to join a chat group call) the MCPTT client: [...] 2. shall
// enter the 'U: Pre-established session in use' state." A prearranged group call and a chat group call's REFER,
// answered 200 and 202: not in use until the 2xx, in use on it.
void test_refer_2xx_in_use() {
  for (const char *command : {"call", "chat"})
    for (const int status : {200, 202}) {
      const std::string variant = std::string(" (") + command + " REFER, " + std::to_string(status) + ")";
      auto c = ready_client();
      establish(*c);
      c->group_call_command(command);
      check(mcx::fake_sip::last("REFER") && c->call_over_pre_session() &&
                state_of(*c) == PreEstablishedClientState::NotInUse,
            ("TS 24.380 9.2.2.3.5 p1: the REFER sent, no 2xx yet: 'U: Pre-established session not in use'" + variant)
                .c_str());
      harness::answer_last("REFER", harness::response(status));
      check(state_of(*c) == PreEstablishedClientState::InUse,
            ("TS 24.380 9.2.2.3.5 2.: the 2xx to the REFER: 'U: Pre-established session in use'" + variant).c_str());
    }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.3.6: "Upon sending the SIP 200 (OK) response to the SIP re-INVITE request for the use of the
// Pre-established session initiating an MCPTT call session as specified in 3GPP TS 24.379 [2] the MCPTT client: [...]
// 2. shall enter the 'U: Pre-established session in use' state." A prearranged group call offered by re-INVITE in the
// session (TS 24.379 clause 10.1.1.2.2.2, manual commencement): not in use while the user's answer is awaited; in use
// once the 200 (OK) is sent; the call declined (480) leaves it not in use.
void test_reinvite_200_in_use() {
  {
    auto c = ready_client();
    establish(*c);
    const auto r = c->incoming(group_reinvite(*c));
    check(r.deferred && c->pending_answer_ && state_of(*c) == PreEstablishedClientState::NotInUse,
          "TS 24.380 9.2.2.3.6 p1: the re-INVITE received, no 200 (OK) sent yet: 'U: Pre-established session not in "
          "use'");
    c->answer_command("answer");
    const auto *sent = mcx::fake_sip::last("RESPOND");
    check(sent && sent->dialog == "reinvite-1" && sent->response.status_code == 200 &&
              state_of(*c) == PreEstablishedClientState::InUse,
          "TS 24.380 9.2.2.3.6 2.: the 200 (OK) to the re-INVITE sent: 'U: Pre-established session in use'");
    check(deliver(*c, pre_message(PreEstablishedMessageType::Connect, true, PreEstablishedSessionType::Prearranged)) &&
              c->session_uri_ == session_identity && state_of(*c) == PreEstablishedClientState::InUse,
          "TS 24.380 9.2.2.3.6 2. (then 9.2.2.4.2): the Connect that follows, in use: the call takes its session "
          "identity");
  }
  {
    auto c = ready_client();
    establish(*c);
    c->incoming(group_reinvite(*c));
    c->answer_command("reject");
    const auto *sent = mcx::fake_sip::last("RESPOND");
    check(sent && sent->response.status_code == 480 && state_of(*c) == PreEstablishedClientState::NotInUse,
          "TS 24.380 9.2.2.3.6 p1: no 200 (OK) sent (the call declined, 480): 'U: Pre-established session not in "
          "use'");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.4.5: "Upon reception of Disconnect message the MCPTT client: [...] 2. shall enter the 'U:
// Pre-established session not in use' state; and". In use by a call offered by Connect, and by the client's own
// REFER (its 2xx and the Connect); the Disconnect, with and without the acknowledgement asked: not in use, the call
// ended, the session kept and usable again.
void test_disconnect_in_use() {
  for (const bool ack : {false, true}) {
    const std::string variant = ack ? " (acknowledgement required)" : " (no acknowledgement required)";
    {
      auto c = ready_client();
      establish(*c);
      deliver(*c, pre_message(PreEstablishedMessageType::Connect, true));
      check(state_of(*c) == PreEstablishedClientState::InUse && !c->dialog_.empty(),
            "TS 24.380 9.2.2.3.2: the call offered by Connect: in use");
      check(deliver(*c, pre_message(PreEstablishedMessageType::Disconnect, ack)) &&
                state_of(*c) == PreEstablishedClientState::NotInUse && c->dialog_.empty() && c->pre_session_usable(),
            ("TS 24.380 9.2.2.4.5 2.: the Disconnect in use (call offered by Connect): 'U: Pre-established "
             "session not in use'" + variant).c_str());
    }
    {
      auto c = ready_client();
      establish(*c);
      c->group_call_command("call");
      harness::answer_last("REFER", harness::response(200));
      deliver(*c, pre_message(PreEstablishedMessageType::Connect, true, PreEstablishedSessionType::Prearranged));
      check(state_of(*c) == PreEstablishedClientState::InUse && c->status_.value("call_state", "") == "active",
            "TS 24.380 9.2.2.3.5, 9.2.2.4.2: the client's own call over the session connected: in use");
      check(deliver(*c, pre_message(PreEstablishedMessageType::Disconnect, ack)) &&
                state_of(*c) == PreEstablishedClientState::NotInUse && c->dialog_.empty() && c->pre_session_usable(),
            ("TS 24.380 9.2.2.4.5 2.: the Disconnect in use (the client's own REFER call): 'U: Pre-established "
             "session not in use'" + variant).c_str());
    }
  }
}

} // namespace

//------------------------------------------------------------------------------
// TS 24.380 clause 9.2.2.3.2: "Upon reception of a Connect message [...] the MCPTT client: 1. if the Connect message
// indicates that acknowledgement is required, shall send an Acknowledge message [...] a. if the MCPTT client does not
// accept the call, with the Reason Code field set to [...] 'Busy' [...] 2. shall remain in the 'U: Pre-established
// session not in use' state". A Connect over the session while an on-demand call is going on, the server sending both
// from one control port: the Connect (the session's SSRC) reaches the state machine and is answered 'Busy'; the
// call's floor control (its own SSRC) still goes to the call. (Real lab P.16.6, run mcptt-real-n1-2-20261203: no
// Acknowledge before this fix.)
void test_connect_during_on_demand_call() {
  auto c = ready_client();
  establish(*c);
  const int peer = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in at{};
  at.sin_family = AF_INET;
  at.sin_port = htons(31002);
  inet_pton(AF_INET, "127.0.0.1", &at.sin_addr);
  const bool bound = bind(peer, reinterpret_cast<sockaddr *>(&at), sizeof at) == 0;
  timeval wait{1, 0};
  setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
  c->dialog_ = "call-on-demand-1"; // an on-demand group call, its own floor SSRC
  c->local_.floor_ssrc = c->pre_session_->local.floor_ssrc + 1;
  c->status_["call_state"] = "active";
  check(deliver(*c, pre_message(PreEstablishedMessageType::Connect, true)),
        "TS 24.380 9.2.2.3.2 1.: a Connect on the session during an on-demand call is the session's");
  std::uint8_t buffer[512];
  const auto n = bound ? recv(peer, buffer, sizeof buffer, 0) : -1;
  close(peer);
  const auto ack = n > 0 ? mcx::decode_pre_established(std::span<const std::uint8_t>(buffer, static_cast<std::size_t>(n)))
                         : std::nullopt;
  check(bound && ack && ack->type == PreEstablishedMessageType::Acknowledge &&
            ack->reason_code == mcx::PreEstablishedReasonCode::Busy,
        "TS 24.380 9.2.2.3.2 1.a.: the Connect during an on-demand call acknowledged 'Busy'");
  check(state_of(*c) == PreEstablishedClientState::NotInUse && c->dialog_ == "call-on-demand-1",
        "TS 24.380 9.2.2.3.2 2.: the client remains in 'U: Pre-established session not in use', the call kept");
  PreEstablishedMessage floor_like = pre_message(PreEstablishedMessageType::Connect);
  floor_like.ssrc = c->local_.floor_ssrc;
  check(!deliver(*c, mcx::encode_pre_established(floor_like)),
        "TS 24.380 4.1.2.1: a message with the on-demand call's floor SSRC is left to the call's floor control");
}

int main() {
  const std::pair<const char *, void (*)()> tests[] = {
      {"warning_text_padding", test_warning_text_padding},
      {"pre_session_state_machine_lifecycle", test_pre_session_state_machine_lifecycle},
      {"disconnect_not_in_use", test_disconnect_not_in_use},
      {"refer_2xx_in_use", test_refer_2xx_in_use},
      {"reinvite_200_in_use", test_reinvite_200_in_use},
      {"disconnect_in_use", test_disconnect_in_use},
      {"connect_during_on_demand_call", test_connect_during_on_demand_call},
  };
  for (const auto &[name, test] : tests) {
    try {
      test();
    } catch (const std::exception &error) {
      harness::check(false, (std::string(name) + " threw: " + error.what()).c_str());
    }
  }
  return harness::finish("presession_24380");
}
