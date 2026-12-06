//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the MCVideo transmission participant (TS 24.581 clauses 6.2.4 and 6.2.5) as the client runs it: the
// 'Transmission participant state transition diagram for basic transmission control operation', the general and the
// basic reception control machines, the timers T100 to T104 with the counters C100 to C104 (clauses 11.1.1, 11.2.1;
// mcx::transmission::ParticipantTimers of openmcx-server src/media/transmission.cpp, driven by
// src/client/mcvideo/session.cpp), and the uniqueness of the SSRC the client allocates for its media plane control
// channel (clauses 4.3.3.1, 14.2.7, 14.3.9). These are the internal ('unit-test') rows of the conformance suite's
// docs/mcvideo/TRIAGE_24581.csv, plus TS 24.281 clause 22.2.2.1.1 p4 1) (re-triaged there under TS 24.581).
//
// The Client is built in-process (tests/client_harness.hpp) with an MCVideo call whose media are negotiated as the
// SIP engine would report them; the transmission control server is a UDP socket of this test: what the client sends
// is read from it and decoded, what the server sends is handed to the client as a datagram from it. The timers run
// on a test clock: each expire() is one expiry of whichever participant timer runs (configured at 1000 ms, counter
// limits 3, the defaults of table 11.2.1-1). The states are those of ParticipantTimers (the client keeps no other):
// NoPermission 'U: has no permission to transmit', PendingRequest 'U: pending request to transmit', HasPermission 'U:
// has permission to transmit', PendingEnd 'U: pending end of transmission', Queued 'U: queued transmission',
// CallReleasing 'Call releasing'; reception Idle 'U: reception controller' (no basic instance), PendingRequest 'U:
// pending request to receive', HasPermission 'U: has permission to receive', PendingRelease 'U: pending reception
// release', Terminated 'terminated'.
//
// Specifications: TS 24.581 V19.2.0 (Rel-19), TS 24.281 V19.6.0 (Rel-19).

#include "client_harness.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>

namespace {

using harness::check;
using mcx::transmission::Packet;
using mcx::transmission::ParticipantState;
using mcx::transmission::ReceptionState;
using mcx::transmission::Type;
namespace transmission = mcx::transmission;

const std::string me = "sip:alice.mcvideo@mcx.test", psi = "sip:mcvideo@mcx.test", group = "sip:video-ops@mcx.test",
                  bob = "sip:bob.mcvideo@mcx.test";
constexpr std::uint32_t kServerSsrc = 0x5e5e5e5e, kBobAudio = 0xb0b0a0a0, kBobVideo = 0xb0b0b0b0;
constexpr std::uint16_t kServerVideoPort = 41002;

//------------------------------------------------------------------------------
// An MCVideo client signed in and affiliated, with transmission timers of 1000 ms and counter limits of 3, and the
// transmission control server's socket.
struct Bench {
  std::unique_ptr<mcx::Client> c;
  std::unique_ptr<mcx::UdpSocket> server;
  std::uint64_t clock = 0;

  Bench() {
    static unsigned instance = 0;
    const unsigned base = 11000 + static_cast<unsigned>(getpid() % 50) * 192 + (instance++ % 16) * 12;
    c = harness::client([base](mcx::Json &cfg) {
      cfg["media"]["rtp_port"] = base + 6;
      cfg["media"]["floor_port"] = base + 10;
      cfg["mcvideo"] = {{"user_id", me},
                        {"service_uri", psi},
                        {"group_id", group},
                        {"media", {{"audio_port", base}, {"video_port", base + 2}, {"control_port", base + 4}}},
                        {"transmission_timers",
                         {{"t100", 1000}, {"t101", 1000}, {"t102", 1000}, {"t103", 1000}, {"t104", 1000},
                          {"c100", 3}, {"c101", 3}, {"c102", 3}, {"c103", 3}, {"c104", 3}}}};
    });
    c->mcvideo_authorized_ = c->mcvideo_affiliated_ = true;
    c->mcvideo_selected_group_ = group;
    c->token_ = "token";
    c->expires_ = std::time(nullptr) + 3600;
    c->service_priorities_["mcvideo"] = {{"emergency", "mcpttp.15"}, {"imminent", "mcpttp.14"}, {"normal", "mcpttp.8"}};
    c->service_adhoc_["mcvideo"].supported = true;
    server = std::make_unique<mcx::UdpSocket>("127.0.0.1", 0);
  }

  // The media the SIP engine reports for the call: the server's control channel on this test's socket.
  mcx::MediaDescription media(bool implicit = false) const {
    mcx::MediaDescription m;
    m.control = mcx::MediaControl::transmission;
    m.address = m.floor_address = "127.0.0.1";
    m.audio_port = 41000;
    m.floor_port = server->port();
    m.floor_ssrc = kServerSsrc;
    m.implicit_request = implicit;
    mcx::VideoMedia video;
    video.port = kServerVideoPort;
    video.payload_type = c->mcvideo_call_ ? c->mcvideo_call_->local.video->payload_type : 97;
    video.ssrc = 0x11110000;
    m.video = video;
    return m;
  }

  // An active call of this client (prearranged group call), originated or answered, its media then negotiated.
  // [implicit]: the INVITE was an implicit Transmission request and the answer accepted it.
  void call(bool originating = true, bool implicit = false, const std::string &video_mode = {}) {
    c->mcvideo_call_ = c->new_mcvideo_call();
    auto &call = *c->mcvideo_call_;
    call.type = video_mode.empty() ? "prearranged" : "private";
    call.group = video_mode.empty() ? group : std::string{};
    call.peer = video_mode.empty() ? std::string{} : bob;
    call.video_mode = video_mode;
    call.state = "active";
    call.dialog = "dialog-1";
    call.local.implicit_request = implicit;
    call.requesting = implicit && video_mode.empty(); // a group call's implicit request (session.cpp call.requesting)
    call.answered_offer = !originating;
    c->mcvideo_media("dialog-1", media(implicit));
    sent(); // nothing yet
  }

  // The transmission control messages the client sent since the last call.
  std::vector<Packet> sent() {
    std::vector<Packet> out;
    while (auto datagram = server->receive()) out.push_back(transmission::decode(datagram->bytes));
    return out;
  }
  std::vector<Type> sent_types() {
    std::vector<Type> out;
    for (const auto &p : sent()) out.push_back(p.type);
    return out;
  }

  // A transmission control message of the server, received from its address and port.
  void receive(Type type, std::vector<mcx::FloorField> fields = {}) {
    const Packet packet{type, false, c->mcvideo_call_->local.floor_ssrc, std::move(fields)};
    mcx::Datagram datagram;
    datagram.bytes = transmission::encode(packet);
    datagram.source.sin_family = AF_INET;
    datagram.source.sin_port = htons(server->port());
    inet_pton(AF_INET, "127.0.0.1", &datagram.source.sin_addr);
    c->mcvideo_control_packet(datagram);
  }

  // Media Transmission Notification of bob's transmission, Reception Mode '0' (automatic) or '1' (manual).
  void notification(bool automatic) {
    receive(Type::MediaTransmissionNotification,
            {transmission::transmitting_user_field(bob), mcx::audio_ssrc_field(kBobAudio),
             transmission::video_ssrc_field(kBobVideo), transmission::reception_mode_field(automatic)});
  }

  // An RTP video packet relayed by the server (a non-IDR slice of bob's stream).
  void video(std::uint16_t sequence) {
    mcx::RtpPacket rtp;
    rtp.payload_type = c->mcvideo_call_->local.video->payload_type;
    rtp.marker = true;
    rtp.sequence = sequence;
    rtp.timestamp = 3000u * sequence;
    rtp.ssrc = kBobVideo;
    rtp.payload = {0x41, 0x9a, 0x02, 0x04};
    mcx::Datagram datagram;
    datagram.bytes = mcx::encode_rtp(rtp);
    datagram.source.sin_family = AF_INET;
    datagram.source.sin_port = htons(kServerVideoPort);
    inet_pton(AF_INET, "127.0.0.1", &datagram.source.sin_addr);
    c->mcvideo_video_packet(datagram, false);
  }
  // Whether bob's relayed video was taken in (the stream's decoder started on it), not discarded.
  bool video_taken() const { return c->mcvideo_call_->received_ssrc == kBobVideo; }

  // One expiry of the running participant timer(s); returns what was sent again.
  std::vector<Type> expire() {
    clock = std::max(clock, mcx::monotonic_ms()) + 1001;
    c->mcvideo_timers_tick(clock);
    return sent_types();
  }

  ParticipantState state() const { return c->mcvideo_call_->timers->state(); }
  ReceptionState reception() const { return c->mcvideo_call_->timers->reception_state(); }
  bool timed_out(const char *what) const {
    const auto &t = c->mcvideo_call_->timeouts;
    return std::find(t.begin(), t.end(), what) != t.end();
  }

  // 'U: has permission to transmit': a user request granted.
  void granted() {
    c->mcvideo_request_transmission();
    sent();
    receive(Type::Granted, {transmission::video_ssrc_field(0x0a0a0a0a)});
  }
  // 'U: queued transmission': a user request queued.
  void queued() {
    c->mcvideo_request_transmission();
    sent();
    receive(Type::QueuePositionInfo, {mcx::queue_info_field(2, 1)});
  }
  // 'U: has permission to receive': bob's transmission, the user's Receive Media Request granted.
  void receiving() {
    notification(false); // mcvideo.auto_receive: the Receive Media Request at once
    sent();
    receive(Type::ReceiveMediaResponse, {transmission::result_field(true)});
  }
};

std::vector<Type> types(std::initializer_list<Type> list) { return list; }

//==============================================================================
// Call establishment and release: TS 24.581 clauses 6.2.1, 6.2.4.2, 6.2.4.8, 6.2.5.2 and 6.2.5.9
//==============================================================================

void test_establishment() {
  {
    Bench b;
    b.call(true);
    check(b.c->mcvideo_call_->timers.has_value(),
          "TS 24.581 6.2.1 p1: at call establishment a new instance of the basic transmission control and of the "
          "reception control state diagrams is created for the call");
    check(b.c->mcvideo_call_->timers.has_value(),
          "TS 24.581 6.2.4.2.2 1.: the originating participant creates an instance of the basic transmission control "
          "state diagram");
    check(b.reception() == ReceptionState::Idle,
          "TS 24.581 6.2.5.2.3 1.: the originating participant creates an instance of the general reception control "
          "state diagram");
    check(b.reception() == ReceptionState::Idle,
          "TS 24.581 6.2.5.2.3 2.: the originating participant enters 'U: reception controller'");
    check(b.state() == ParticipantState::NoPermission && b.sent().empty(),
          "TS 24.581 6.2.4.2.2: an originated call without an implicit request: no request, no timer");
  }
  {
    Bench b;
    b.call(false);
    check(b.c->mcvideo_call_->timers.has_value(),
          "TS 24.581 6.2.4.2.3 1.: the terminating participant creates an instance of the basic transmission "
          "control state diagram");
    check(b.state() == ParticipantState::NoPermission,
          "TS 24.581 6.2.4.2.3 2.: the terminating participant enters 'U: has no permission to transmit'");
    check(b.c->mcvideo_call_->timers.has_value() && b.reception() == ReceptionState::Idle,
          "TS 24.581 6.2.5.2.2 1.: the terminating participant creates an instance of the general reception control "
          "state diagram");
    check(b.reception() == ReceptionState::Idle,
          "TS 24.581 6.2.5.2.2 2.: the terminating participant enters 'U: reception controller'");
    check(b.expire().empty(), "TS 24.581 6.2.4.2.3: no participant timer runs in 'U: has no permission to transmit'");
  }
  // Clause 6.2.4.2.2 step 4: a group call whose INVITE was an implicit Transmission request.
  {
    Bench b;
    b.call(true, true);
    check(b.state() == ParticipantState::PendingRequest,
          "TS 24.581 6.2.4.2.2 4.b.: an implicit Transmission request: 'U: pending request to transmit'");
    check(b.sent().empty(), "TS 24.581 6.2.4.2.2 4.: the implicit request sends no Transmission Request at once");
    check(b.expire() == types({Type::Request}) && b.expire() == types({Type::Request}) && b.expire().empty(),
          "TS 24.581 6.2.4.2.2 4.a.: T100 started with C100 at 1: two expiries resend the Transmission Request, the "
          "third (C100 = 3) gives up");
    check(b.state() == ParticipantState::NoPermission && b.timed_out("transmission request timeout"),
          "TS 24.581 6.2.4.4.4: T100 expired C100 times: a timeout to the user, 'U: has no permission to transmit'");
  }
  // The pushing caller of a one-to-one video push: its INVITE carries an implicit Transmission request (the one-to-one
  // video push of TS 24.281) that the answer accepted (TS 24.581 clause 6.2.1 step 1).
  {
    Bench b;
    b.call(true, true, "one-to-one video push");
    check(b.state() == ParticipantState::PendingRequest,
          "TS 24.581 6.2.4.2.2 4.b.: the push caller's implicit Transmission request: 'U: pending request to transmit'");
    check(b.expire() == types({Type::Request}),
          "TS 24.581 6.2.4.2.2 4.a.: the push caller's T100 runs: its expiry sends the Transmission Request");
    b.receive(Type::Granted, {transmission::video_ssrc_field(0x0b0b0b0b)});
    check(b.state() == ParticipantState::HasPermission && b.c->mcvideo_call_->granted &&
              b.c->mcvideo_call_->video_ssrc == 0x0b0b0b0b,
          "TS 24.581 6.2.4.4.6: the grant of the implicit request: 'U: has permission to transmit' with its SSRC");
  }
  // Clause 6.2.4.2.2 p2 with clause 6.2.1 step 2: a re-join (here of an ad hoc group call) is never an
  // implicit Transmission request.
  {
    Bench b;
    b.c->mcvideo_rejoin_uri_ = "sip:session-7@mcx.test";
    b.c->mcvideo_rejoin_type_ = "adhoc";
    b.c->mcvideo_rejoin_group_ = "sip:adhoc-7@mcx.test";
    b.c->mcvideo_rejoin_call();
    check(b.c->mcvideo_call_.has_value() && !b.c->mcvideo_call_->local.implicit_request,
          "TS 24.581 6.2.1 2.: the re-join INVITE is no implicit Transmission request");
    if (b.c->mcvideo_call_) {
      b.c->mcvideo_call_->state = "active";
      b.c->mcvideo_media(b.c->mcvideo_call_->dialog, b.media(true));
      check(b.c->mcvideo_call_->timers && b.state() == ParticipantState::NoPermission && b.sent().empty(),
            "TS 24.581 6.2.4.2.2 p2: re-joining an ongoing call: 'U: has no permission to transmit'");
    }
  }
}

// Clauses 6.2.4.7.2, 6.2.4.8.2, 6.2.5.3.5 and 6.2.5.9.2: MCVideo call release steps 1 and 2.
void test_release() {
  {
    Bench b;
    b.call(true);
    b.granted();
    b.notification(true);
    b.c->mcvideo_call_->timers->release(); // MCVideo call release step 1 (mcvideo_end_call's first action)
    check(b.state() == ParticipantState::CallReleasing,
          "TS 24.581 6.2.4.7.2: release step 1: the basic transmission control machine enters 'Call releasing'");
    check(b.reception() == ReceptionState::CallReleasing,
          "TS 24.581 6.2.5.3.5 3.: release step 1: the reception control machine enters 'Call releasing'");
    b.video(1);
    check(!b.video_taken(),
          "TS 24.581 6.2.5.3.5 2.: release step 1: the MCVideo client stops receiving RTP media packets");
    b.receive(Type::EndRequest);
    b.receive(Type::ReceptionEndRequest);
    check(b.sent().empty(), "TS 24.581 6.2.4.7.2 1. and 6.2.5.3.5 1.: no more transmission or reception control "
                            "messages in 'Call releasing'");
    b.c->mcvideo_end_call("hangup"); // release step 2
    check(!b.c->mcvideo_call_,
          "TS 24.581 6.2.4.8.2 2.: release step 2: 'Start-stop', the basic transmission control instance terminated");
    check(!b.c->mcvideo_call_,
          "TS 24.581 6.2.5.9.2 2.: release step 2: every basic reception control instance terminated");
    check(!b.c->mcvideo_call_,
          "TS 24.581 6.2.5.9.2 3.: release step 2: 'Start-stop', the general reception control instance terminated");
  }
  {
    Bench b;
    b.call(true);
    b.c->mcvideo_request_transmission();
    b.receiving();
    b.sent();
    b.c->mcvideo_end_call("hangup");
    check(!b.c->mcvideo_call_,
          "TS 24.581 6.2.4.2.1 p1: when the call is released the transmission control state machine returns to "
          "'Start-stop'");
    check(!b.c->mcvideo_call_,
          "TS 24.581 6.2.5.2.1 p1: when the call is released the general reception control state machine returns to "
          "'Start-stop'");
    b.call(true);
    check(b.state() == ParticipantState::NoPermission && b.reception() == ReceptionState::Idle &&
              b.expire().empty(),
          "TS 24.581 6.2.4.2.1 p1: the next call starts a new instance from 'Start-stop' (no state or timer of the "
          "released one)");
  }
}

//==============================================================================
// The basic transmission control machine: clauses 6.2.4.3 to 6.2.4.9
//==============================================================================

void test_request() {
  Bench b;
  b.call(true);
  b.c->mcvideo_request_transmission();
  check(b.sent_types() == types({Type::Request}), "TS 24.581 6.2.4.3.2 2.: the Transmission Request sent");
  check(b.state() == ParticipantState::PendingRequest,
        "TS 24.581 6.2.4.3.2 4.: 'U: pending request to transmit'");
  b.c->mcvideo_timers_tick(mcx::monotonic_ms());
  check(b.sent().empty(), "TS 24.581 6.2.4.3.2 3.: T100 runs, not yet expired");
  check(b.expire() == types({Type::Request}),
        "TS 24.581 6.2.4.4.3 1.: T100 expired below C100: the Transmission Request sent again");
  check(b.state() == ParticipantState::PendingRequest,
        "TS 24.581 6.2.4.4.3 3.: after a T100 expiry the participant remains in 'U: pending request to transmit'");
  check(b.expire() == types({Type::Request}) && b.expire().empty(),
        "TS 24.581 6.2.4.3.2 3.: T100 started with C100 initialised to 1: two resends, then the limit (3)");
  check(b.state() == ParticipantState::NoPermission,
        "TS 24.581 6.2.4.4.4 2.: T100 expired C100 times: 'U: has no permission to transmit'");

  // Transmission rejected (clause 6.2.4.4.2).
  Bench r;
  r.call(true);
  r.c->mcvideo_request_transmission();
  r.sent();
  r.receive(Type::Rejected, {mcx::reject_cause_field(1)});
  check(r.expire().empty(), "TS 24.581 6.2.4.4.2 4.: Transmission rejected: T100 stopped");
  check(r.state() == ParticipantState::NoPermission,
        "TS 24.581 6.2.4.4.2 5.: Transmission rejected: 'U: has no permission to transmit'");

  // Queue Position Info (clause 6.2.4.4.5).
  Bench q;
  q.call(true);
  q.queued();
  check(q.state() == ParticipantState::Queued, "TS 24.581 6.2.4.4.5 4.: Queue Position Info: 'U: queued transmission'");
  check(q.expire().empty(), "TS 24.581 6.2.4.4.5: T100 stops on entering 'U: queued transmission' (table 11.1.1-1)");

  // Granted (clause 6.2.4.4.6).
  Bench g;
  g.call(true);
  g.granted();
  check(g.state() == ParticipantState::HasPermission && g.c->mcvideo_call_->granted && g.expire().empty(),
        "TS 24.581 6.2.4.4.6: Transmission Granted: T100 stopped, 'U: has permission to transmit'");

  // The user ends the pending request (clause 6.2.4.4.7).
  Bench e;
  e.call(true);
  e.c->mcvideo_request_transmission();
  e.sent();
  e.c->mcvideo_end_transmission();
  check(e.sent_types() == types({Type::EndRequest}), "TS 24.581 6.2.4.4.7 1.: the Transmission end request sent");
  check(e.state() == ParticipantState::PendingEnd,
        "TS 24.581 6.2.4.4.7 4.: the request ended: 'U: pending end of transmission'");
  const auto first = e.expire();
  check(first == types({Type::EndRequest}),
        "TS 24.581 6.2.4.4.7 2.: T100 stopped (its expiry sends no Transmission Request)");
  check(first == types({Type::EndRequest}) && e.expire() == types({Type::EndRequest}) && e.expire().empty(),
        "TS 24.581 6.2.4.4.7 3.: T101 started with C101 initialised to 1: two resends, then the limit (3)");
  check(e.state() == ParticipantState::NoPermission,
        "TS 24.581 6.2.4.6.3 1.: T101 expired C101 times: 'U: has no permission to transmit'");
}

void test_permission() {
  // Sending media (clause 6.2.4.5.2).
  {
    Bench b;
    b.call(true);
    b.granted();
    const auto frames = b.c->mcvideo_call_->sent;
    b.c->mcvideo_tick(mcx::monotonic_ms() + 100);
    check(b.c->mcvideo_call_->sent > frames, "TS 24.581 6.2.4.5.2 1.: encoded video forwarded to the server");
    check(b.state() == ParticipantState::HasPermission,
          "TS 24.581 6.2.4.5.2 2.: sending media, the participant remains in 'U: has permission to transmit'");
  }
  // The user ends the permission (clause 6.2.4.5.3), then T101 and the Transmission end response (6.2.4.6).
  {
    Bench b;
    b.call(true);
    b.granted();
    b.c->mcvideo_end_transmission();
    check(b.sent_types() == types({Type::EndRequest}), "TS 24.581 6.2.4.5.3 1.: the Transmission end request sent");
    check(b.state() == ParticipantState::PendingEnd,
          "TS 24.581 6.2.4.5.3 3.: the permission ended: 'U: pending end of transmission'");
    check(b.expire() == types({Type::EndRequest}),
          "TS 24.581 6.2.4.6.2 1.: T101 expired below C101: the Transmission end request sent again");
    check(b.state() == ParticipantState::PendingEnd,
          "TS 24.581 6.2.4.6.2 3.: after a T101 expiry the participant remains in 'U: pending end of transmission'");
    check(b.expire() == types({Type::EndRequest}) && b.expire().empty(),
          "TS 24.581 6.2.4.5.3 2.: T101 started with C101 initialised to 1: two resends, then the limit (3)");
  }
  {
    Bench b;
    b.call(true);
    b.granted();
    b.c->mcvideo_end_transmission();
    b.sent();
    b.receive(Type::EndResponse);
    check(b.expire().empty(), "TS 24.581 6.2.4.6.4 4.: Transmission end response: T101 stopped");
    check(b.state() == ParticipantState::NoPermission,
          "TS 24.581 6.2.4.6.4 5.: Transmission end response (not a broadcast call): 'U: has no permission to "
          "transmit'");
  }
  // Transmission Revoked (clause 6.2.4.5.5): terminate the RTP stream, or queue the transmission (cause #7).
  {
    Bench b;
    b.call(true);
    b.granted();
    b.receive(Type::Revoked, {mcx::reject_cause_field(2)});
    check(!b.c->mcvideo_call_->granted, "TS 24.581 6.2.4.5.5 3.: Transmission Revoked: no more media sent");
    check(b.sent_types() == types({Type::EndRequest}),
          "TS 24.581 6.2.4.5.5 4.a.i.: terminate the RTP stream: the Transmission end request sent");
    check(b.state() == ParticipantState::PendingEnd,
          "TS 24.581 6.2.4.5.5 4.a.: revoked to terminate the RTP stream: 'U: pending end of transmission'");
    check(b.expire() == types({Type::EndRequest}) && b.expire() == types({Type::EndRequest}) && b.expire().empty(),
          "TS 24.581 6.2.4.5.5 4.a.ii.: T101 started with C101 initialised to 1: two resends, then the limit (3)");
  }
  {
    Bench b;
    b.call(true);
    b.granted();
    b.receive(Type::Revoked, {mcx::reject_cause_field(7)});
    check(b.sent_types() == types({Type::QueuePositionRequest}),
          "TS 24.581 6.2.4.5.5 4.b.i.: queue the transmission: the Queue Position Request sent");
    check(b.state() == ParticipantState::Queued,
          "TS 24.581 6.2.4.5.5 4.b.: revoked to queue the transmission: 'U: queued transmission'");
    check(b.expire() == types({Type::QueuePositionRequest}) && b.expire() == types({Type::QueuePositionRequest}),
          "TS 24.581 6.2.4.5.5 4.b.ii.: T102 started with C102 initialised to 1: two resends");
    check(b.expire() == types({Type::EndRequest}) && b.state() == ParticipantState::PendingEnd,
          "TS 24.581 6.2.4.5.5 4.b.ii.: at the limit of C102 (3) the queued timeout of clause 6.2.4.9.8");
  }
  // Media Reception Notification (clause 6.2.4.5.6) and Media Transmission Notification (clause 6.2.5.3.2 step 7)
  // while transmitting.
  {
    Bench b;
    b.call(true);
    b.granted();
    b.receive(Type::MediaReceptionNotification, {mcx::user_id_field(bob)});
    check(b.state() == ParticipantState::HasPermission && b.c->mcvideo_call_->granted,
          "TS 24.581 6.2.4.5.6 2.: Media Reception notification: remains in 'U: has permission to transmit'");
  }
  {
    Bench b;
    b.call(true);
    b.granted();
    b.notification(false);
    check(b.state() == ParticipantState::HasPermission && b.c->mcvideo_call_->granted,
          "TS 24.581 6.2.5.3.2 7.: a Media transmission notification is the reception controller's (it remains in "
          "'U: reception controller'): this client's own transmission goes on");
    const auto frames = b.c->mcvideo_call_->sent;
    b.c->mcvideo_tick(mcx::monotonic_ms() + 100);
    check(b.c->mcvideo_call_->sent > frames,
          "TS 24.581 6.2.4.1 p20: no transmission procedure for it: 'U: has permission to transmit' kept, media sent");
  }
  // The server's Transmission End Request (clause 6.2.4.5.7).
  {
    Bench b;
    b.call(true);
    b.granted();
    b.receive(Type::EndRequest);
    check(b.sent_types() == types({Type::EndResponse}),
          "TS 24.581 6.2.4.5.7 4.: the Transmission End Response sent to the server");
    check(b.state() == ParticipantState::NoPermission && !b.c->mcvideo_call_->granted,
          "TS 24.581 6.2.4.5.7 5.: not a broadcast group call: 'U: has no permission to transmit'");
  }
}

void test_queued() {
  {
    Bench b;
    b.call(true);
    b.queued();
    b.c->mcvideo_queue_position_request();
    check(b.sent_types() == types({Type::QueuePositionRequest}), "TS 24.581 6.2.4.9.3 1.: Queue Position Request sent");
    check(b.state() == ParticipantState::Queued,
          "TS 24.581 6.2.4.9.3 3.: the participant remains in 'U: queued transmission'");
    check(b.expire() == types({Type::QueuePositionRequest}),
          "TS 24.581 6.2.4.9.7 1.: T102 expired below C102: Queue Position Request sent again");
    check(b.state() == ParticipantState::Queued,
          "TS 24.581 6.2.4.9.7 3.: after a T102 expiry the participant remains in 'U: queued transmission'");
    check(b.expire() == types({Type::QueuePositionRequest}) && b.expire() == types({Type::EndRequest}),
          "TS 24.581 6.2.4.9.3 2.: T102 started with C102 initialised to 1: two resends, then the limit (3)");
    check(b.timed_out("queued timeout") && b.state() == ParticipantState::PendingEnd,
          "TS 24.581 6.2.4.9.8 1.: T102 expired C102 times: a queued timeout, the Transmission end request");
  }
  {
    Bench b;
    b.call(true);
    b.queued();
    b.c->mcvideo_queue_position_request();
    b.sent();
    b.receive(Type::QueuePositionInfo, {mcx::queue_info_field(1, 1)});
    check(b.expire().empty(), "TS 24.581 6.2.4.9.2 3.: Queue Position Info: T102 stopped");
    check(b.state() == ParticipantState::Queued && b.c->mcvideo_call_->queue_position == 1u,
          "TS 24.581 6.2.4.9.2 4.: Queue Position Info: remains in 'U: queued transmission'");
    b.receive(Type::Granted, {transmission::video_ssrc_field(0x0c0c0c0c)});
    check(b.expire().empty(), "TS 24.581 6.2.4.9.9 4.: Transmission Granted when queued: T102 stopped");
    check(b.state() == ParticipantState::HasPermission && b.c->mcvideo_call_->granted,
          "TS 24.581 6.2.4.9.9 5.: Transmission Granted when queued: 'U: has permission to transmit'");
  }
  {
    Bench b;
    b.call(true);
    b.queued();
    b.c->mcvideo_queue_position_request();
    b.sent();
    b.receive(Type::Granted, {transmission::video_ssrc_field(0x0c0c0c0c)});
    check(b.expire().empty() && b.state() == ParticipantState::HasPermission,
          "TS 24.581 6.2.4.9.9 4.: Transmission Granted while T102 runs: T102 stopped");
  }
  {
    Bench b;
    b.call(true);
    b.queued();
    b.c->mcvideo_end_transmission();
    check(b.sent_types() == types({Type::EndRequest}), "TS 24.581 6.2.4.9.4 1.: Transmission end request sent");
    check(b.state() == ParticipantState::PendingEnd,
          "TS 24.581 6.2.4.9.4 3.: queued request cancelled: 'U: pending end of transmission'");
    check(b.expire() == types({Type::EndRequest}) && b.expire() == types({Type::EndRequest}) && b.expire().empty(),
          "TS 24.581 6.2.4.9.4 2.: T101 started with C101 initialised to 1: two resends, then the limit (3)");
  }
}

// TS 24.581 clause 6.2.4.1: a transmission control message with no procedure in the current state is discarded, and
// the participant remains in that state.
void test_out_of_state() {
  {
    Bench b;
    b.call(true);
    b.receive(Type::EndRequest);
    check(b.sent().empty() && b.state() == ParticipantState::NoPermission,
          "TS 24.581 6.2.4.1 p20: the server's Transmission End Request in 'U: has no permission to transmit' "
          "discarded (no Transmission End Response)");
    b.receive(Type::Revoked, {mcx::reject_cause_field(7)});
    check(b.sent().empty() && b.state() == ParticipantState::NoPermission && !b.c->mcvideo_call_->requesting,
          "TS 24.581 6.2.4.1 p20: Transmission Revoked in 'U: has no permission to transmit' discarded (no Queue "
          "Position Request)");
  }
  // The exception: an unrequested Transmission Granted in 'U: has no permission to transmit' (TS 24.581 has no
  // procedure for it) is the grant of a remotely initiated transmission (TS 23.281 clause 7.7.1.3.7) and is taken.
  {
    Bench b;
    b.call(true);
    b.receive(Type::Granted, {transmission::video_ssrc_field(0x0d0d0d0d)});
    check(b.state() == ParticipantState::HasPermission && b.c->mcvideo_call_->granted && b.expire().empty(),
          "remote-initiated transmission: an unrequested Transmission Granted taken, without a timer");
    b.receive(Type::Granted, {transmission::video_ssrc_field(0x0d0d0d0d)});
    check(b.state() == ParticipantState::HasPermission && b.c->mcvideo_call_->granted && b.expire().empty(),
          "a repeated Transmission Granted in 'U: has permission to transmit': the state unchanged");
  }
  {
    Bench b;
    b.call(true);
    b.granted();
    b.c->mcvideo_end_transmission();
    b.sent();
    b.receive(Type::Granted, {transmission::video_ssrc_field(0x0e0e0e0e)});
    check(b.state() == ParticipantState::PendingEnd && !b.c->mcvideo_call_->granted,
          "TS 24.581 6.2.4.1 p20: Transmission Granted in 'U: pending end of transmission' discarded (no media)");
  }
  {
    Bench b;
    b.call(true);
    b.queued();
    b.receive(Type::Rejected, {mcx::reject_cause_field(1)});
    check(b.state() == ParticipantState::Queued && b.c->mcvideo_call_->requesting,
          "TS 24.581 6.2.4.1 p20: Transmission rejected in 'U: queued transmission' discarded (the request stays "
          "queued)");
  }
}

//==============================================================================
// The reception control machines: clauses 6.2.5.3 to 6.2.5.8
//==============================================================================

void test_reception() {
  // Automatic reception (clause 6.2.5.3.2 step 5).
  {
    Bench b;
    b.call(true);
    b.notification(true);
    check(b.reception() == ReceptionState::HasPermission,
          "TS 24.581 6.2.5.3.2 5.a.: Reception Mode automatic: a basic reception control instance is created");
    check(b.reception() == ReceptionState::HasPermission,
          "TS 24.581 6.2.5.3.2 5.c.: Reception Mode automatic: 'U: has permission to receive'");
    check(b.sent().empty(), "TS 24.581 6.2.5.3.2: automatic reception sends no Receive Media Request");
    b.video(1);
    check(b.video_taken(), "TS 24.581 6.2.5.5.2 1.: in 'U: has permission to receive' the encoded video is received");
    check(b.reception() == ReceptionState::HasPermission,
          "TS 24.581 6.2.5.5.2 2.: receiving video, the participant remains in 'U: has permission to receive'");
    b.c->mcvideo_reception_command("mcvideo-stop-receiving");
    check(b.sent_types() == types({Type::ReceptionEndRequest}),
          "TS 24.581 6.2.5.5.3 1.: the user ends the reception: Media reception end request sent");
    check(b.reception() == ReceptionState::PendingRelease,
          "TS 24.581 6.2.5.5.3 5.: the user ends the reception: 'U: pending reception release'");
    check(b.expire() == types({Type::ReceptionEndRequest}) && b.expire() == types({Type::ReceptionEndRequest}) &&
              b.expire().empty(),
          "TS 24.581 6.2.5.5.3 4.: T104 started with C104 initialised to 1: two resends, then the limit (3)");
  }
  // Manual reception: the user's request (clause 6.2.5.3.3), T103 (6.2.5.4).
  {
    Bench b;
    b.call(true);
    b.c->mcvideo_reception_command("mcvideo-receive");
    check(b.sent_types() == types({Type::ReceiveMediaRequest}), "TS 24.581 6.2.5.3.3 1.: Receive Media Request sent");
    check(b.reception() == ReceptionState::PendingRequest,
          "TS 24.581 6.2.5.3.3 2.: a basic reception control instance is created ('U: pending request to receive')");
    b.receive(Type::EndNotify);
    b.notification(true); // the reception controller still takes notifications
    check(b.reception() == ReceptionState::PendingRequest && b.c->mcvideo_call_->transmitter == bob,
          "TS 24.581 6.2.5.3.3 4.: the general machine remains in 'U: reception controller'");
    check(b.expire() == types({Type::ReceiveMediaRequest}),
          "TS 24.581 6.2.5.4.3 1.: T103 expired below C103: Receive Media Request sent again");
    check(b.reception() == ReceptionState::PendingRequest,
          "TS 24.581 6.2.5.4.3 3.: after a T103 expiry the participant remains in 'U: pending request to receive'");
    check(b.expire() == types({Type::ReceiveMediaRequest}) && b.expire().empty(),
          "TS 24.581 6.2.5.4.1 p3: T103 started with C103 initialised to 1 on entering 'U: pending request to "
          "receive': two resends, then the limit (3)");
    check(b.reception() == ReceptionState::Terminated && b.timed_out("receive media request timeout"),
          "TS 24.581 6.2.5.4.4 2.: T103 expired C103 times: 'terminated'");
    b.c->mcvideo_reception_command("mcvideo-receive");
    check(b.sent_types() == types({Type::ReceiveMediaRequest}) && b.reception() == ReceptionState::PendingRequest,
          "TS 24.581 6.2.5.8.1 1.: the terminated instance is deleted: a new Receive Media Request creates another");
  }
  {
    Bench b;
    b.call(true);
    b.receiving();
    check(b.expire().empty(), "TS 24.581 6.2.5.4.5 4.: Receive Media Response granted: T103 stopped");
    check(b.reception() == ReceptionState::HasPermission && b.c->mcvideo_call_->receiving,
          "TS 24.581 6.2.5.4.5 5.: Receive Media Response granted: 'U: has permission to receive'");
    b.receive(Type::EndNotify);
    check(b.reception() == ReceptionState::HasPermission && b.sent().empty(),
          "TS 24.581 6.2.5.3.4 2.: Transmission end notify: the general machine remains in 'U: reception "
          "controller' (the basic instance unchanged)");
    // The next transmission (manual reception): the Receive Media Request creates its own basic instance.
    b.notification(false);
    check(b.sent_types() == types({Type::ReceiveMediaRequest}) && b.reception() == ReceptionState::PendingRequest,
          "TS 24.581 6.2.5.3.3 2.: a Receive Media Request for the next transmission creates its basic instance "
          "('U: pending request to receive')");
    b.receive(Type::ReceiveMediaResponse, {transmission::result_field(true)});
    check(b.reception() == ReceptionState::HasPermission && b.c->mcvideo_call_->receiving,
          "TS 24.581 6.2.5.4.5 5.: the next transmission's Receive Media Response granted: 'U: has permission to "
          "receive'");
  }
  // The user cancels the pending Receive Media Request (clause 6.2.5.4.6).
  {
    Bench b;
    b.call(true);
    b.c->mcvideo_reception_command("mcvideo-receive");
    b.sent();
    b.c->mcvideo_reception_command("mcvideo-stop-receiving");
    check(b.sent_types() == types({Type::ReceptionEndRequest}),
          "TS 24.581 6.2.5.4.6 1.: Media reception end request sent");
    check(b.reception() == ReceptionState::PendingRelease,
          "TS 24.581 6.2.5.4.6 6.: the request cancelled: 'U: pending reception release'");
    const auto first = b.expire();
    check(first == types({Type::ReceptionEndRequest}),
          "TS 24.581 6.2.5.4.6 4.: T103 stopped (its expiry sends no Receive Media Request)");
    check(first == types({Type::ReceptionEndRequest}) && b.expire() == types({Type::ReceptionEndRequest}) &&
              b.expire().empty(),
          "TS 24.581 6.2.5.4.6 5.: T104 started with C104 initialised to 1: two resends, then the limit (3)");
  }
  // T104 and the Media reception end response (clause 6.2.5.6).
  {
    Bench b;
    b.call(true);
    b.receiving();
    b.c->mcvideo_reception_command("mcvideo-stop-receiving");
    b.sent();
    check(b.expire() == types({Type::ReceptionEndRequest}),
          "TS 24.581 6.2.5.6.2 1.: T104 expired below C104: Media reception end request sent again");
    check(b.reception() == ReceptionState::PendingRelease,
          "TS 24.581 6.2.5.6.2 3.: after a T104 expiry the participant remains in 'U: pending reception release'");
    b.receive(Type::ReceptionEndResponse);
    check(b.expire().empty(), "TS 24.581 6.2.5.6.4 4.: Media reception end response: T104 stopped");
    check(b.reception() == ReceptionState::Terminated,
          "TS 24.581 6.2.5.6.4 5.: Media reception end response: 'terminated'");
    b.video(5);
    check(!b.video_taken(), "TS 24.581 6.2.5.1 p8: RTP media in 'terminated' discarded");
  }
  // Media reception override notify (clause 6.2.5.5.4).
  {
    Bench b;
    b.call(true);
    b.receiving();
    b.receive(Type::ReceptionOverrideNotification);
    check(b.sent_types() == types({Type::ReceptionEndRequest}),
          "TS 24.581 6.2.5.5.4 3.: overridden: Media reception end request sent");
    check(b.reception() == ReceptionState::PendingRelease,
          "TS 24.581 6.2.5.5.4 5.: overridden: 'U: pending reception release'");
    check(b.expire() == types({Type::ReceptionEndRequest}) && b.expire() == types({Type::ReceptionEndRequest}) &&
              b.expire().empty(),
          "TS 24.581 6.2.5.5.4 4.: T104 started with C104 initialised to 1: two resends, then the limit (3)");
  }
  // The server's Media reception end request (clause 6.2.5.5.5).
  {
    Bench b;
    b.call(true);
    b.notification(true);
    b.video(1);
    b.receive(Type::ReceptionEndRequest,
              {transmission::transmitting_user_field(bob), transmission::video_ssrc_field(kBobVideo)});
    check(b.sent_types() == types({Type::ReceptionEndResponse}),
          "TS 24.581 6.2.5.5.5 5.: Media reception end response sent");
    check(b.reception() == ReceptionState::Terminated, "TS 24.581 6.2.5.5.5 8.: the server ended it: 'terminated'");
    b.c->mcvideo_call_->received_ssrc = 0;
    b.video(2);
    check(!b.video_taken(),
          "TS 24.581 6.2.5.5.5 4.: the reception ended: the RTP media that follows is discarded");
  }
}

// TS 24.581 clause 6.2.5.1: a reception control message or an RTP media packet with no procedure in the current state
// is discarded.
void test_reception_out_of_state() {
  Bench b;
  b.call(true);
  b.video(1);
  check(!b.video_taken(), "TS 24.581 6.2.5.1 p8: RTP media in 'U: reception controller' without permission discarded");
  b.receive(Type::ReceiveMediaResponse, {transmission::result_field(true)});
  check(b.reception() == ReceptionState::Idle && !b.c->mcvideo_call_->receiving,
        "TS 24.581 6.2.5.1 p8: a Receive Media Response with no request pending discarded");
  b.receive(Type::ReceptionEndRequest,
            {transmission::transmitting_user_field(bob), transmission::video_ssrc_field(kBobVideo)});
  check(b.sent().empty(),
        "TS 24.581 6.2.5.1 p8: a Media reception end request without permission to receive discarded (no response)");
  b.receive(Type::ReceptionOverrideNotification);
  check(b.sent().empty() && b.reception() == ReceptionState::Idle,
        "TS 24.581 6.2.5.1 p8: a Media reception override notify without permission to receive discarded (no Media "
        "reception end request)");
}

//==============================================================================
// The SSRC of the media plane control channel (clauses 4.3.3.1, 14.2.7, 14.3.9)
//==============================================================================

void test_control_ssrc() {
  Bench b;
  // The SSRCs this client already expects: an MCVideo pre-established session's and the MCPTT call's.
  b.c->mcvideo_pre_ = std::make_unique<mcx::Client::McvideoPreSession>();
  b.c->mcvideo_pre_->local.floor_ssrc = 0x01020304;
  b.c->local_.floor_ssrc = 0x05060708;
  bool unique = true;
  std::set<std::uint32_t> seen;
  for (int i = 0; i < 200; ++i) {
    const auto call = b.c->new_mcvideo_call();
    const auto ssrc = call.local.floor_ssrc;
    unique = unique && ssrc != 0x01020304 && ssrc != 0x05060708;
    seen.insert(ssrc);
  }
  check(unique && seen.size() > 150,
        "TS 24.581 4.3.3.1 p7: the control channel SSRC allocated by this client differs from every one it already "
        "expects");
  // As offerer (clause 14.2.7) and as answerer (clause 14.3.9): the SSRC of the call's control channel, which the
  // other party uses towards this client, is not the one of the session this client already holds.
  b.call(true);
  check(b.c->mcvideo_call_->local.floor_ssrc != 0x01020304 && b.c->mcvideo_call_->local.floor_ssrc != 0x05060708,
        "TS 24.581 14.2.7 p2: the offerer's assigned control SSRC is unique for the offerer");
  b.c->mcvideo_call_.reset();
  b.call(false);
  check(b.c->mcvideo_call_->local.floor_ssrc != 0x01020304 && b.c->mcvideo_call_->local.floor_ssrc != 0x05060708,
        "TS 24.581 14.3.9 p2: the answerer's assigned control SSRC is unique for the answerer");
}

//==============================================================================
// TS 24.281 clause 22.2.2.1.1 p4: a 4xx-6xx to the ad hoc group call INVITE
//==============================================================================

void test_adhoc_refused() {
  Bench b;
  b.c->mcvideo_adhoc_call({bob}, {}, {});
  check(b.c->mcvideo_call_.has_value(), "an ad hoc group call INVITE");
  try {
    harness::answer_last("INVITE", harness::response(403));
  } catch (const std::exception &) {
  }
  check(!b.c->mcvideo_call_ && b.sent().empty(),
        "TS 24.281 22.2.2.1.1 p4 1): a refused ad hoc group call: no transmission participant is left (no state "
        "machine, no timer, no transmission control message)");
}

} // namespace

int main() {
  test_establishment();
  test_release();
  test_request();
  test_permission();
  test_queued();
  test_out_of_state();
  test_reception();
  test_reception_out_of_state();
  test_control_ssrc();
  test_adhoc_refused();
  return harness::finish("test_mcvideo_24581");
}
