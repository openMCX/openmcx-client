//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCPTT client's floor participant (TS 24.380 clause 6.2.4, 'Floor participant state transition
// diagram for basic operation') for the items no capture shows: the states entered and kept, the timers started and
// stopped (T100, T101, T103) with their counters, the data stored (the granted party's Audio SSRC, the dual floor
// indications) and the life of the state machine instance over a call. The Client is driven in-process
// (tests/client_harness.hpp): a floor control message of the floor control server is handed to Client::floor_message,
// RTP media to Client::audio_packet (from the server's media address of the call), the user's PTT and hangup to their
// commands, and the call's SIP to Client::incoming, the recorded response handlers and Client::call_state.
//
// How the client keeps the participant (read from the client only to know where to look): Client::floor_timers_ (the
// libmcx FloorParticipantTimers of openmcx-server include/mcx/floor.hpp): its state(), the T100/T101 (and T104)
// retransmissions and their counters' expiry seen through tick(), T103 (End of RTP media) through
// remote_media_active(); 'Start-stop' is the call's absence: no call media (Client::remote_), a fresh instance (no
// state but the initial one, no timer). The Audio SSRC of the granted party is Client::receive_ssrc_ (and the talkers
// of a dual floor call, Client::talkers_); the dual floor indications are Client::floor_overriding_ ('overriding
// without revoke') and Client::floor_overridden_ ('overridden without revoke').
//
// Specifications: TS 24.380 V19.2.0 (Rel-19), TS 24.379 V19.7.0 (Rel-19).

#include "client_harness.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <ctime>

namespace {

using harness::check;
using mcx::Client;
using mcx::FloorPacket;
using mcx::FloorParticipantState;
using mcx::FloorType;
using mcx::McpttInfo;
using mcx::SipCallState;
using mcx::SipMessage;

const std::string alice = "sip:alice.mcptt@mcx.test";
const std::string bob = "sip:bob.mcptt@mcx.test";
const std::string carol = "sip:carol.mcptt@mcx.test";
const std::string operations = "sip:operations@mcx.test";

// TS 24.380 table 8.2.3.15-2: bit A (Normal call) and bit G (Dual floor) of the Floor Indicator.
constexpr std::uint16_t indicator_normal = 0x8000, indicator_dual_floor = 0x0200;
// The SSRCs of the other talkers' RTP media.
constexpr std::uint32_t bob_ssrc = 0x2222, carol_ssrc = 0x3333;

//------------------------------------------------------------------------------
// Helper: the client under test, authorised and affiliated to its group.
std::unique_ptr<Client> ready_client() {
  auto c = harness::client([](mcx::Json &cfg) {
    cfg["server_address"] = "127.0.0.1";
    cfg["mcptt"]["allowed_groups"] = {operations};
  });
  c->authorized_ = c->affiliated_ = c->registered_ = true;
  c->expires_ = std::time(nullptr) + 3600;
  c->preconfigured_use_only_[operations] = false; // the group document read: calls allowed (no HTTP in the test)
  return c;
}

//------------------------------------------------------------------------------
// The server's media of a call: the lab's address, its floor control SSRC.
mcx::MediaDescription server_media(const Client &c, std::optional<std::uint8_t> floor_priority = 5) {
  auto m = c.local_;
  m.address = m.floor_address = "127.0.0.1";
  m.audio_port = 31000;
  m.rtcp_port = 31001;
  m.floor_port = 31002;
  m.floor_ssrc = 0x1234;
  m.audio_ssrc = 0x5678;
  m.queueing = false;
  m.implicit_request = m.granted = false;
  m.floor_priority = floor_priority;
  return m;
}

//------------------------------------------------------------------------------
// Helper: a group call of alice's in progress (dialog "fake-dialog-in"), its media negotiated, the participant the
// call's fresh one ('U: has no permission').
void in_group_call(Client &c, const std::string &type = "prearranged") {
  c.dialog_ = "fake-dialog-in";
  c.call_type_ = type;
  c.remote_ = server_media(c);
  c.status_["call_state"] = "active";
  c.floor_timers_ = c.participant_timers();
}

//------------------------------------------------------------------------------
// A talk burst for "ptt <wav>" (100 ms of silence).
const std::string &wav() {
  static const auto path = [] {
    const auto file =
        std::filesystem::temp_directory_path() / ("mcx-unit-floor24380-" + std::to_string(getpid()) + ".wav");
    mcx::write_wav(file, std::vector<std::int16_t>(1600, 0));
    return file.string();
  }();
  return path;
}

//------------------------------------------------------------------------------
// Floor control messages of the floor control server (with the fields clause 8.2 makes mandatory).
std::uint16_t next_sequence = 1;

constexpr std::uint32_t server_floor_ssrc = 0x1234; // server_media's

FloorPacket server_packet(const Client &, FloorType type) {
  FloorPacket packet;
  packet.type = type;
  packet.ssrc = server_floor_ssrc;
  return packet;
}

FloorPacket taken(const Client &c, const std::string &party, std::uint32_t audio_ssrc, std::uint16_t indicator = 0) {
  auto packet = server_packet(c, FloorType::Taken);
  packet.fields = {mcx::granted_party_identity_field(party), mcx::audio_ssrc_field(audio_ssrc),
                   mcx::message_sequence_field(next_sequence++)};
  if (indicator) packet.fields.push_back(mcx::floor_indicator_field(indicator));
  return packet;
}

FloorPacket granted(const Client &c, std::uint16_t indicator = 0) {
  auto packet = server_packet(c, FloorType::Granted);
  packet.fields = {mcx::duration_field(30), mcx::priority_field(0), mcx::audio_ssrc_field(c.local_.audio_ssrc)};
  if (indicator) packet.fields.push_back(mcx::floor_indicator_field(indicator));
  return packet;
}

FloorPacket idle(const Client &c, std::uint16_t indicator = 0) {
  auto packet = server_packet(c, FloorType::Idle);
  packet.fields = {mcx::message_sequence_field(next_sequence++)};
  if (indicator) packet.fields.push_back(mcx::floor_indicator_field(indicator));
  return packet;
}

FloorPacket with_cause(const Client &c, FloorType type) {
  auto packet = server_packet(c, type);
  packet.fields = {mcx::reject_cause_field(1)};
  return packet;
}

FloorPacket queue_position(const Client &c) {
  auto packet = server_packet(c, FloorType::QueuePositionInfo);
  packet.fields = {mcx::queue_info_field(1, 0)};
  return packet;
}

//------------------------------------------------------------------------------
// Helper: one RTP media packet of AMR-WB silence from the server's media address, of the SSRC given.
void rtp(Client &c, std::uint32_t ssrc) {
  static std::uint16_t sequence = 100;
  mcx::AmrWbCodec codec;
  const auto frame = codec.encode(std::vector<std::int16_t>(320, 0));
  mcx::RtpPacket packet;
  packet.payload_type = c.local_.payload_type;
  packet.sequence = sequence++;
  packet.timestamp = sequence * 320u;
  packet.ssrc = ssrc;
  packet.payload = mcx::pack_amr_wb(frame, c.local_.octet_aligned);
  mcx::Datagram datagram;
  datagram.bytes = mcx::encode_rtp(packet);
  datagram.source.sin_family = AF_INET;
  datagram.source.sin_port = htons(c.remote_->audio_port);
  inet_pton(AF_INET, c.remote_->address.c_str(), &datagram.source.sin_addr);
  c.audio_packet(datagram, false);
}

unsigned received(const Client &c) { return c.status_.value("received_packets", 0u); }

//------------------------------------------------------------------------------
// Helper: the user presses the PTT button ('U: has no permission' -> 'U: pending Request').
void ptt(Client &c) { c.ptt_command("ptt " + wav()); }

//------------------------------------------------------------------------------
// Helper: the floor requested and granted ('U: has permission').
void granted_floor(Client &c, std::uint16_t indicator = 0) {
  ptt(c);
  c.floor_message(granted(c, indicator), false);
}

//------------------------------------------------------------------------------
// Helper: the messages the participant's timers send from [from] for [span] ms, ticked every 100 ms; the counters'
// expiries (take_failed) are added to [failed].
std::vector<FloorPacket> ticks(Client &c, std::uint64_t from, std::uint64_t span,
                               std::vector<FloorType> *failed = nullptr) {
  std::vector<FloorPacket> sent;
  for (std::uint64_t at = from; at <= from + span; at += 100) {
    for (auto &packet : c.floor_timers_.tick(at)) sent.push_back(std::move(packet));
    for (const auto type : c.floor_timers_.take_failed())
      if (failed) failed->push_back(type);
  }
  return sent;
}

std::size_t count(const std::vector<FloorPacket> &packets, FloorType type) {
  return static_cast<std::size_t>(
      std::count_if(packets.begin(), packets.end(), [type](const FloorPacket &p) { return p.type == type; }));
}

//------------------------------------------------------------------------------
// Helper: the participant has no timer running: nothing is (re)sent and no counter expires for a minute.
bool no_timer(Client &c) {
  const bool t103 = c.floor_timers_.remote_media_active(), t132 = c.floor_timers_.awaiting_user_confirmation(),
             t134 = c.floor_timers_.queued_requests_pending();
  std::vector<FloorType> failed;
  return !t103 && !t132 && !t134 && ticks(c, mcx::monotonic_ms(), 60000, &failed).empty() && failed.empty();
}

//------------------------------------------------------------------------------
// Helper: a participant left over in another state, with T100 running ('U: pending Release').
void stale_participant(Client &c) {
  FloorPacket release;
  release.type = FloorType::Release;
  release.ssrc = 0x4444;
  c.floor_timers_.send(release, mcx::monotonic_ms());
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.2.2 ("When a call is initiated as described in 3GPP TS 24.379 [2], the floor participant: 1.
// shall create an instance of the 'Floor participant state transition diagram for basic operation'; [...] 3. if the
// established MCPTT call is a chat group call and the SIP INVITE request is not an implicit floor request, shall enter
// the 'U: has no permission' state; and 4. if [...] the SIP INVITE request is an implicit floor request: a. shall start
// timer T101 [...]; b. shall enter the 'U: pending Request' state"; and its last paragraph: "When the floor participant
// is rejoining an ongoing MCPTT call as described in 3GPP TS 24.379 [2] the floor participant shall enter the 'U: has
// no permission' state". Driven: a prearranged call, a chat call joined without and with an implicit floor request,
// and a rejoin of an ongoing call with an implicit floor request configured (TS 24.380 clause 6.2.1 item 2: none for a
// rejoin), each answered 200 (OK) with its SDP answer.
void established(Client &c, bool implicit_answer) {
  const auto dialog = c.dialog_;
  harness::answer_last("INVITE", harness::response(200));
  auto media = server_media(c, std::nullopt);
  media.implicit_request = implicit_answer;
  mcx::fake_sip::callbacks().on_media(dialog, media);
  c.call_state(dialog, SipCallState::confirmed, 200);
}

void test_call_initiated() {
  {
    auto c = ready_client();
    stale_participant(*c);
    c->group_call_command("call");
    check(!c->dialog_.empty() && mcx::fake_sip::last("INVITE"), "TS 24.379 10.1.1.2.1.1: the group call's INVITE sent");
    check(c->floor_timers_.state() == FloorParticipantState::NoPermission && no_timer(*c),
          "TS 24.380 6.2.4.2.2 1.: \"shall create an instance of the 'Floor participant state transition diagram for "
          "basic operation'\" for the call initiated: nothing of an earlier participant (its 'U: pending Release', T100) "
          "carries over");
  }
  {
    auto c = ready_client();
    stale_participant(*c);
    c->group_call_command("chat");
    check(c->floor_timers_.state() == FloorParticipantState::NoPermission && no_timer(*c),
          "TS 24.380 6.2.4.2.2 1.: a chat group call joined: a new instance of the participant");
    established(*c, false);
    check(c->status_.value("call_state", "") == "active", "TS 24.379 10.1.2.2.1.1: the chat group call established");
    check(c->floor_timers_.state() == FloorParticipantState::NoPermission && !c->requesting_ && !c->talking_ &&
              no_timer(*c),
          "TS 24.380 6.2.4.2.2 3.: \"if the established MCPTT call is a chat group call and the SIP INVITE request is "
          "not an implicit floor request, shall enter the 'U: has no permission' state\"");
  }
  {
    auto c = ready_client();
    c->next_implicit_ = Client::ImplicitChoice{true, wav()};
    c->group_call_command("chat");
    check(c->implicit_offered_, "TS 24.379 10.1.2.2.1.1: the chat join with an implicit floor request");
    established(*c, true);
    check(c->floor_timers_.state() == FloorParticipantState::PendingRequest && c->requesting_,
          "TS 24.380 6.2.4.2.2 4.b. (the contrast of item 3.): with the implicit floor request, 'U: pending Request'");
  }
  {
    auto c = ready_client();
    c->session_uri_ = "sip:session-7@mcx.test";
    c->status_["session_uri"] = c->session_uri_;
    c->last_call_type_ = "prearranged";
    c->next_implicit_ = Client::ImplicitChoice{true, wav()};
    c->group_call_command("rejoin");
    check(mcx::fake_sip::last("INVITE") && !c->implicit_offered_,
          "TS 24.379 10.1.1.2.4.1: the rejoin's INVITE, without an implicit floor request (TS 24.380 6.2.1 2.)");
    established(*c, false);
    check(c->status_.value("call_state", "") == "active" &&
              c->floor_timers_.state() == FloorParticipantState::NoPermission && !c->requesting_ && no_timer(*c),
          "TS 24.380 6.2.4.2.2 p2: \"When the floor participant is rejoining an ongoing MCPTT call [...] the floor "
          "participant shall enter the 'U: has no permission' state\"");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.2.3: "When an MCPTT call is established, the terminating floor participant: 1. shall create an
// instance of a 'Floor participant state transition diagram for basic operation'; and 2. shall enter the 'U: has no
// permission' state" (NOTE: established when the application and signalling plane sends the SIP 200 (OK) response).
// Driven: a group call INVITE of the participating function accepted (200 OK) while a participant of an earlier
// state ('U: pending Release', T100 running) was left over; then the user's PTT sends a Floor Request (6.2.4.3.5).
void test_call_established_terminating() {
  for (const std::string type : {"prearranged", "chat"}) {
    auto c = ready_client();
    stale_participant(*c);
    McpttInfo info;
    info.session_type = type;
    info.request_uri = alice;
    info.calling_user = bob;
    info.calling_group = operations;
    SipMessage m;
    m.method = "INVITE";
    m.request_uri = "sip:alice@mcx.test";
    m.from_uri = c->service();
    m.to_uri = "sip:alice@mcx.test";
    m.call_id = m.dialog_id = "fake-dialog-in";
    m.source_address = "127.0.0.1";
    m.headers = {{"P-Asserted-Identity", "<" + c->service() + ">"}};
    m.content_type = mcx::mcptt_mime;
    m.body = mcx::mcptt_info_xml(info);
    m.parts = {{m.content_type, m.body}};
    m.remote_media = server_media(*c);
    const auto response = c->incoming(m);
    check(response.status_code == 200, "TS 24.379 10.1.1.2.1.2: the group call accepted, 200 (OK)");
    mcx::fake_sip::callbacks().on_media("fake-dialog-in", server_media(*c));
    c->call_state("fake-dialog-in", SipCallState::confirmed, 200);
    check(c->remote_.has_value() && c->floor_timers_.state() != FloorParticipantState::PendingRelease && no_timer(*c),
          (type == "prearranged" ? "TS 24.380 6.2.4.2.3 1.: \"shall create an instance of a 'Floor participant state "
                                   "transition diagram for basic operation'\": nothing of an earlier participant (its "
                                   "'U: pending Release', T100) carries over"
                                 : "TS 24.380 6.2.4.2.3 1.: a chat group call: a new instance of the participant"));
    check(c->floor_timers_.state() == FloorParticipantState::NoPermission && !c->requesting_ && !c->talking_,
          "TS 24.380 6.2.4.2.3 2.: \"shall enter the 'U: has no permission' state\"");
    ptt(*c);
    check(c->floor_timers_.state() == FloorParticipantState::PendingRequest,
          "TS 24.380 6.2.4.2.3 2. (with 6.2.4.3.5): from 'U: has no permission' the PTT sends a Floor Request");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.2.1: "when the call is released the state machine shall return to the Start-stop state";
// clause 6.2.4.7.2 ('MCPTT call release - 1', the call going to be released, in any state): "1. shall stop sending
// floor control messages and stop all running timers; 2. [...]; and 3. shall enter the 'Releasing' state"; clause
// 6.2.4.8.2 ('MCPTT call release - 2', in 'Releasing'): "1. shall release all resources including any running timers
// associated with the MCPTT call; and 2. shall enter the 'Start-stop' state and terminate the current instance of the
// 'Floor control state machine – basic'". Driven: the user hangs up while talking (the Floor Release sent, T100
// started), then the BYE completes; and a call released by the server (BYE received) in 'U: pending Request'.
void test_call_release() {
  {
    auto c = ready_client();
    in_group_call(*c);
    granted_floor(*c);
    check(c->floor_timers_.state() == FloorParticipantState::HasPermission && c->talking_,
          "TS 24.380 6.2.4.4.2: the floor granted");
    c->floor_message(taken(*c, bob, bob_ssrc), false); // T103 running too (a talker heard)
    c->hangup_command();
    check(mcx::fake_sip::last("BYE") != nullptr, "TS 24.379 10.1.1.2.3.1: the BYE sent");
    check(c->floor_timers_.state() == FloorParticipantState::Releasing,
          "TS 24.380 6.2.4.7.2 3.: the call going to be released: \"shall enter the 'Releasing' state\"");
    check(no_timer(*c), "TS 24.380 6.2.4.7.2 1.: \"shall stop sending floor control messages and stop all running "
                        "timers\" (T100 of the Floor Release sent at the hangup, T103)");
    c->call_state("fake-dialog-in", SipCallState::disconnected, 200);
    check(!c->remote_ && c->dialog_.empty() && c->floor_timers_.state() == FloorParticipantState::NoPermission &&
              no_timer(*c),
          "TS 24.380 6.2.4.8.2 2.: the BYE completed: \"shall enter the 'Start-stop' state and terminate the current "
          "instance\" (no call media, a fresh instance)");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    c->floor_message(taken(*c, bob, bob_ssrc), false);
    ptt(*c);
    check(c->floor_timers_.state() == FloorParticipantState::PendingRequest, "6.2.4.3.5: 'U: pending Request'");
    c->call_state("fake-dialog-in", SipCallState::disconnected, 200); // the server's BYE
    check(!c->remote_ && c->floor_timers_.state() == FloorParticipantState::NoPermission && no_timer(*c) &&
              !c->requesting_ && c->receive_ssrc_ == 0,
          "TS 24.380 6.2.4.2.1 p1: \"when the call is released the state machine shall return to the Start-stop state\" "
          "(T101, T103 and the stored talker gone with the instance)");
    mcx::Datagram late; // as received on the call's floor control port
    late.bytes = mcx::encode_floor(granted(*c));
    late.source.sin_family = AF_INET;
    late.source.sin_port = htons(31002);
    inet_pton(AF_INET, "127.0.0.1", &late.source.sin_addr);
    c->floor_packet(late);
    check(!c->talking_ && c->floor_timers_.state() == FloorParticipantState::NoPermission,
          "TS 24.380 6.2.4.8.2 2.: the instance terminated: a late Floor Granted of the released call has no effect");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.3 ('U: has no permission'). 6.2.4.3.2 (Floor Idle): "3. shall stop the optional timer T103
// (End of RTP media), if it is running; and 4. shall remain in the 'U: has no permission' state". 6.2.4.3.3 (Floor
// Taken): "6. shall store the Audio SSRC of the Granted Participant, to be able to associate received RTP media
// packets with this communication in case of multiplexing; 7. should start the optional timer T103 [...]; and 8. shall
// remain in the 'U: has no permission' state". 6.2.4.3.4 (RTP media): "1. shall request the MCPTT client to start
// rendering the received RTP media packets; 2. should restart/start the optional timer T103 [...]; and 3. shall remain
// in the 'U: has no permission' state".
void test_no_permission() {
  auto c = ready_client();
  in_group_call(*c);
  c->floor_message(taken(*c, bob, bob_ssrc), false);
  check(c->receive_ssrc_ == bob_ssrc,
        "TS 24.380 6.2.4.3.3 6.: \"shall store the Audio SSRC of the Granted Participant\" (bob's 0x2222)");
  check(c->floor_timers_.state() == FloorParticipantState::NoPermission,
        "TS 24.380 6.2.4.3.3 8.: \"shall remain in the 'U: has no permission' state\"");
  check(c->floor_timers_.remote_media_active(), "TS 24.380 6.2.4.3.3 7.: T103 started for the talker");
  const auto before = received(*c);
  rtp(*c, carol_ssrc);
  check(received(*c) == before,
        "TS 24.380 6.2.4.3.3 6.: RTP media of an SSRC other than the stored one is not associated with the talk burst");
  rtp(*c, bob_ssrc);
  check(received(*c) == before + 1 && c->status_.value("media_rendering", false),
        "TS 24.380 6.2.4.3.3 6. with 6.2.4.3.4 1.: the stored SSRC's RTP media is associated with the call and rendered");
  check(c->floor_timers_.state() == FloorParticipantState::NoPermission && c->floor_timers_.remote_media_active(),
        "TS 24.380 6.2.4.3.4 3.: RTP media received: \"shall remain in the 'U: has no permission' state\" (2.: T103 "
        "restarted)");
  c->floor_message(idle(*c), false);
  check(!c->floor_timers_.remote_media_active(),
        "TS 24.380 6.2.4.3.2 3.: Floor Idle: \"shall stop the optional timer T103 (End of RTP media), if it is "
        "running\"");
  check(c->floor_timers_.state() == FloorParticipantState::NoPermission && no_timer(*c),
        "TS 24.380 6.2.4.3.2 4.: \"shall remain in the 'U: has no permission' state\"");
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.3.5 (PTT button pressed in 'U: has no permission'): "1. shall send the Floor Request message
// [...]; 2. shall start timer T101 (Floor Request) and initialise counter C101 (Floor Request) to 1; and 3. shall enter
// the 'U: pending Request' state". T101 is the configured mcptt.floor_request_retry_ms (default 1 s) and the upper limit
// of C101 mcptt.floor_transmissions (default 3, table 11.2.1-1): T101 runs from the Floor Request, and with C101 at 1
// it expires twice with a Floor Request sent again (6.2.4.4.5: C101 2 and 3) before the third expiry, C101 at its
// limit, ends the request (6.2.4.4.6).
void test_floor_request() {
  auto c = ready_client();
  in_group_call(*c);
  const auto start = mcx::monotonic_ms();
  ptt(*c);
  check(c->floor_timers_.state() == FloorParticipantState::PendingRequest && c->requesting_,
        "TS 24.380 6.2.4.3.5 3.: \"shall enter the 'U: pending Request' state\"");
  check(c->floor_timers_.tick(start + 900).empty(), "TS 24.380 6.2.4.3.5 2.: T101 running, not yet expired");
  std::vector<FloorType> failed;
  const auto sent = ticks(*c, start + 1100, 3000, &failed);
  check(count(sent, FloorType::Request) == 2 && failed == std::vector<FloorType>{FloorType::Request},
        "TS 24.380 6.2.4.3.5 2.: \"shall start timer T101 (Floor Request) and initialise counter C101 (Floor Request) "
        "to 1\": two retransmissions, then C101 reaches its upper limit of 3");
  check(c->floor_timers_.state() == FloorParticipantState::NoPermission, "TS 24.380 6.2.4.4.6: 'U: has no permission'");
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.4 ('U: pending Request'). 6.2.4.4.2 (Floor Granted): "4. if the G-bit in the Floor Indicator
// is set to '1' (Dual floor) shall store an indication that the participant is overriding without revoke; 5. shall
// stop the optional timer T103 (End of RTP media), if running; [...] 8. shall enter the 'U: has permission' state".
// 6.2.4.4.4 (Floor Deny): "4. shall stop timer T101 (Floor Request); and 5. shall enter the 'U: has no permission'
// state". 6.2.4.4.9 (Floor Queue Position Info): "3A. shall stop timer T101 (Floor Request); and 4. shall enter the
// 'U: queued' state". 6.2.4.4.11 (Floor Taken): "6. if the identity of the floor participant is not included in the
// List of Granted Users, shall stop timer T100 (Floor Release)".
void test_pending_request() {
  for (const bool dual : {false, true}) {
    auto c = ready_client();
    in_group_call(*c);
    c->floor_message(taken(*c, bob, bob_ssrc), false);
    ptt(*c);
    check(c->floor_timers_.remote_media_active(), "6.2.4.3.3 7.: T103 running for bob when the floor is requested");
    c->floor_message(granted(*c, dual ? indicator_dual_floor : 0), false);
    check(c->floor_overriding_ == dual,
          dual ? "TS 24.380 6.2.4.4.2 4.: the G-bit set: \"shall store an indication that the participant is "
                 "overriding without revoke\""
               : "TS 24.380 6.2.4.4.2 4.: without the G-bit no overriding indication is stored");
    check(!c->floor_timers_.remote_media_active(),
          "TS 24.380 6.2.4.4.2 5.: \"shall stop the optional timer T103 (End of RTP media), if running\"");
    check(c->floor_timers_.state() == FloorParticipantState::HasPermission && c->talking_ && no_timer(*c),
          "TS 24.380 6.2.4.4.2 8.: \"shall enter the 'U: has permission' state\" (6.: T101 stopped)");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    ptt(*c);
    c->floor_message(with_cause(*c, FloorType::Deny), false);
    check(c->floor_timers_.state() == FloorParticipantState::NoPermission && !c->requesting_ && no_timer(*c),
          "TS 24.380 6.2.4.4.4 5.: Floor Deny: \"shall enter the 'U: has no permission' state\" (4.: T101 stopped)");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    ptt(*c);
    c->floor_message(queue_position(*c), false);
    check(c->floor_timers_.state() == FloorParticipantState::Queued && c->requesting_,
          "TS 24.380 6.2.4.4.9 4.: Floor Queue Position Info: \"shall enter the 'U: queued' state\"");
    check(ticks(*c, mcx::monotonic_ms(), 5000).empty(), "TS 24.380 6.2.4.4.9 3A.: T101 stopped");
  }
  for (const bool preempt : {false, true}) {
    auto c = ready_client();
    in_group_call(*c);
    c->ptt_command(std::string(preempt ? "ptt preempt " : "ptt ") + wav());
    c->floor_message(taken(*c, bob, bob_ssrc), false);
    std::vector<FloorType> failed;
    const auto sent = ticks(*c, mcx::monotonic_ms(), 10000, &failed);
    check(count(sent, FloorType::Release) == 0 &&
              std::find(failed.begin(), failed.end(), FloorType::Release) == failed.end(),
          preempt ? "TS 24.380 6.2.4.4.11 6.: Floor Taken naming another participant, a pre-emptive request kept "
                    "pending: T100 (Floor Release) not running"
                  : "TS 24.380 6.2.4.4.11 6.: Floor Taken naming another participant: T100 (Floor Release) not "
                    "running");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.5 ('U: has permission'). 6.2.4.5.3 (PTT button released): "2. shall remove the indication
// that the participant is overriding without revoke if this indication is stored; 3. shall remove the indication that
// the participant is overridden without revoke if this indication is stored; 4. shall start timer T100 (Floor Release)
// and initialize counter C100 (Floor Release) to 1". 6.2.4.5.4 (Floor Revoke): "6. shall start timer T100 (Floor
// Release) and initialize counter C100 (Floor Release) to 1; and 7. shall enter the 'U: pending Release' state". T100
// is mcptt.floor_release_retry_ms (default 1 s), the upper limit of C100 mcptt.floor_transmissions (3).
void test_has_permission_release() {
  {
    auto c = ready_client();
    in_group_call(*c);
    granted_floor(*c, indicator_dual_floor);
    check(c->floor_overriding_, "6.2.4.4.2 4.: the overriding indication stored");
    const auto start = mcx::monotonic_ms();
    c->release();
    check(!c->floor_overriding_,
          "TS 24.380 6.2.4.5.3 2.: \"shall remove the indication that the participant is overriding without revoke\"");
    check(c->floor_timers_.state() == FloorParticipantState::PendingRelease,
          "TS 24.380 6.2.4.5.3 5.: 'U: pending Release'");
    check(c->floor_timers_.tick(start + 900).empty(), "TS 24.380 6.2.4.5.3 4.: T100 running, not yet expired");
    std::vector<FloorType> failed;
    const auto sent = ticks(*c, start + 1100, 3000, &failed);
    check(count(sent, FloorType::Release) == 2 && failed == std::vector<FloorType>{FloorType::Release},
          "TS 24.380 6.2.4.5.3 4.: \"shall start timer T100 (Floor Release) and initialize counter C100 (Floor "
          "Release) to 1\": two retransmissions, then C100 reaches its upper limit of 3");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    granted_floor(*c);
    c->floor_message(taken(*c, carol, carol_ssrc, indicator_dual_floor), false);
    check(c->floor_overridden_, "6.2.4.5.8 1.: Floor Taken with the G-bit: the overridden indication stored");
    c->release();
    check(!c->floor_overridden_,
          "TS 24.380 6.2.4.5.3 3.: \"shall remove the indication that the participant is overridden without revoke\"");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    granted_floor(*c);
    const auto start = mcx::monotonic_ms();
    c->floor_message(with_cause(*c, FloorType::Revoke), false);
    check(!c->talking_ && c->floor_timers_.state() == FloorParticipantState::PendingRelease,
          "TS 24.380 6.2.4.5.4 7.: Floor Revoke: \"shall enter the 'U: pending Release' state\"");
    check(c->floor_timers_.tick(start + 900).empty(), "TS 24.380 6.2.4.5.4 6.: T100 running, not yet expired");
    std::vector<FloorType> failed;
    const auto sent = ticks(*c, start + 1100, 3000, &failed);
    check(count(sent, FloorType::Release) == 2 && failed == std::vector<FloorType>{FloorType::Release},
          "TS 24.380 6.2.4.5.4 6.: the Floor Release sent on the Floor Revoke: \"shall start timer T100 (Floor "
          "Release) and initialize counter C100 (Floor Release) to 1\"");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.5.6 (RTP media in 'U: has permission'): "1. shall request the MCPTT client, based on
// configuration, either to continue rendering or stop the rendering and start storing the received RTP media packets
// if an indication is stored that the participant is overriding without revoke" (the client is configured to continue
// rendering: it offers no storing; NOTE: the configuration is out of scope); "2. shall request the MCPTT client to
// render the received RTP media packets if an indication is stored that the participant is overridden without revoke;
// and 3. shall remain in the 'U: has permission' state".
void test_has_permission_media() {
  {
    auto c = ready_client();
    in_group_call(*c);
    c->floor_message(taken(*c, bob, bob_ssrc), false); // bob talking: this client's grant overrides him
    granted_floor(*c, indicator_dual_floor);
    check(c->floor_overriding_ && c->talking_, "6.2.4.4.2 4.: overriding without revoke");
    const auto before = received(*c);
    rtp(*c, bob_ssrc);
    check(received(*c) == before + 1 && c->status_.value("media_rendering", false),
          "TS 24.380 6.2.4.5.6 1.: overriding without revoke: the overridden talker's RTP media continues to be "
          "rendered (the configured choice)");
    check(c->floor_timers_.state() == FloorParticipantState::HasPermission && c->talking_,
          "TS 24.380 6.2.4.5.6 3.: \"shall remain in the 'U: has permission' state\"");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    granted_floor(*c);
    c->floor_message(taken(*c, carol, carol_ssrc, indicator_dual_floor), false); // carol overrides this client
    check(c->floor_overridden_ && c->talking_, "6.2.4.5.8 1.: overridden without revoke");
    const auto before = received(*c);
    rtp(*c, carol_ssrc);
    check(received(*c) == before + 1 && c->status_.value("media_rendering", false),
          "TS 24.380 6.2.4.5.6 2.: overridden without revoke: \"shall request the MCPTT client to render the received "
          "RTP media packets\" (carol's)");
    check(c->floor_timers_.state() == FloorParticipantState::HasPermission && c->talking_,
          "TS 24.380 6.2.4.5.6 3.: overridden, \"shall remain in the 'U: has permission' state\"");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.6 ('U: pending Release'). 6.2.4.6.4 (Floor Idle): "4. shall stop timer T100 (Floor
// Release); 5. if the session is not a broadcast group call or if the A-bit in the Floor Indicator field is set to '1'
// (Normal call), shall enter the 'U: has no permission' state". 6.2.4.6.5 (Floor Taken): "6. shall store the Audio SSRC
// of the Granted Participant, to be able to associate received RTP media packets with this communication in case of
// multiplexing; [...] 9. shall enter the 'U: has no permission' state".
void test_pending_release() {
  for (const std::string type : {"prearranged", "broadcast"}) {
    auto c = ready_client();
    in_group_call(*c, type);
    granted_floor(*c);
    c->release();
    check(c->floor_timers_.state() == FloorParticipantState::PendingRelease, "6.2.4.5.3 5.: 'U: pending Release'");
    c->floor_message(idle(*c, type == "broadcast" ? indicator_normal : 0), false);
    check(c->floor_timers_.state() == FloorParticipantState::NoPermission && no_timer(*c),
          type == "broadcast" ? "TS 24.380 6.2.4.6.4 5.: a broadcast group call's Floor Idle with the A-bit (Normal "
                                "call): \"shall enter the 'U: has no permission' state\" (4.: T100 stopped)"
                              : "TS 24.380 6.2.4.6.4 5.: not a broadcast group call: \"shall enter the 'U: has no "
                                "permission' state\" (4.: T100 stopped)");
  }
  {
    auto c = ready_client();
    in_group_call(*c);
    granted_floor(*c);
    c->release();
    c->floor_message(taken(*c, carol, carol_ssrc), false);
    check(c->receive_ssrc_ == carol_ssrc,
          "TS 24.380 6.2.4.6.5 6.: \"shall store the Audio SSRC of the Granted Participant\" (carol's 0x3333)");
    const auto before = received(*c);
    rtp(*c, bob_ssrc);
    rtp(*c, carol_ssrc);
    check(received(*c) == before + 1,
          "TS 24.380 6.2.4.6.5 6.: only the stored SSRC's RTP media is associated with the call");
    check(c->floor_timers_.state() == FloorParticipantState::NoPermission &&
              count(ticks(*c, mcx::monotonic_ms(), 5000), FloorType::Release) == 0,
          "TS 24.380 6.2.4.6.5 9.: \"shall enter the 'U: has no permission' state\" (8.: T100 stopped)");
  }
}

//------------------------------------------------------------------------------
// TS 24.380 clause 6.2.4.9 ('U: queued'). 6.2.4.9.3 (Floor Taken): "5. shall store the Audio SSRC of the Granted
// Participant, to be able to associate received RTP media packets with this communication in case of multiplexing;
// [...] 7. shall remain in the 'U: queued' state". 6.2.4.9.4 (Floor Granted): "6. shall stop the optional timer T103
// (End of RTP media), if running, and if associated to a participant for which the previously received Floor Taken did
// not include a Floor Indicator field with the G-bit set to '1' (Dual floor); [...] 9. shall remain in the 'U: queued'
// state".
void test_queued() {
  {
    auto c = ready_client();
    in_group_call(*c);
    ptt(*c);
    c->floor_message(queue_position(*c), false);
    c->floor_message(taken(*c, carol, carol_ssrc), false);
    check(c->receive_ssrc_ == carol_ssrc,
          "TS 24.380 6.2.4.9.3 5.: \"shall store the Audio SSRC of the Granted Participant\" (carol's 0x3333)");
    const auto before = received(*c);
    rtp(*c, bob_ssrc);
    rtp(*c, carol_ssrc);
    check(received(*c) == before + 1,
          "TS 24.380 6.2.4.9.3 5.: the stored SSRC's RTP media is associated with the call, another SSRC's not");
    check(c->floor_timers_.state() == FloorParticipantState::Queued, "TS 24.380 6.2.4.9.3 7.: 'U: queued' kept");
  }
  for (const bool dual : {false, true}) {
    auto c = ready_client();
    in_group_call(*c);
    ptt(*c);
    c->floor_message(queue_position(*c), false);
    c->floor_message(taken(*c, carol, carol_ssrc, dual ? indicator_dual_floor : 0), false);
    check(c->floor_timers_.remote_media_active(), "6.2.4.9.3 6.: T103 started for the talker");
    c->floor_message(granted(*c), false);
    check(c->floor_timers_.state() == FloorParticipantState::Queued && c->floor_timers_.awaiting_user_confirmation(),
          "TS 24.380 6.2.4.9.4 9.: 'U: queued' kept (5.: T132 started)");
    check(c->floor_timers_.remote_media_active() == dual,
          dual ? "TS 24.380 6.2.4.9.4 6.: the previous Floor Taken had the G-bit (Dual floor): T103 of that talker is "
                 "not stopped"
               : "TS 24.380 6.2.4.9.4 6.: \"shall stop the optional timer T103 (End of RTP media), if running\" (the "
                 "previous Floor Taken without the G-bit)");
  }
}

} // namespace

int main() {
  // Each test on its own: an exception (a refused floor transition) fails that test and the others still run.
  for (const auto &[name, test] : std::initializer_list<std::pair<const char *, void (*)()>>{
           {"call_initiated", test_call_initiated},
           {"call_established_terminating", test_call_established_terminating},
           {"call_release", test_call_release},
           {"no_permission", test_no_permission},
           {"floor_request", test_floor_request},
           {"pending_request", test_pending_request},
           {"has_permission_release", test_has_permission_release},
           {"has_permission_media", test_has_permission_media},
           {"pending_release", test_pending_release},
           {"queued", test_queued}}) {
    try {
      test();
    } catch (const std::exception &error) {
      std::fprintf(stderr, "FAILED: %s: unexpected exception: %s\n", name, error.what());
      ++harness::failures;
    }
  }
  std::filesystem::remove(wav());
  return harness::finish("floor_24380");
}
