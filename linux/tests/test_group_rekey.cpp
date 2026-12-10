//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// A GMK re-key in the middle of a protected group call, as the client meets it (TS 33.180 clause 5.7.2: the GMS
// sends a new GMK of the group, src/client/mcptt/incoming_calls.cpp and src/client/mcvideo/service.cpp select it
// with ProtectedCall::set_group): the two ends of the call switch at different instants, so for a while one sends
// under the GMK the other no longer (or does not yet) send under. TS 33.180 clause 7.4.2: "To identify the security
// context from the media stream, a SRTP Master Key Identifier (MKI) is required" (GMK-ID || GUK-ID): a received
// packet is opened under the GMK its MKI names, any held and in use (annex E.6.9, E.6.10); clause 5.7.1: the client
// "shall use the active GMK with the most recent Activation Time" when encrypting, so sending follows the
// selection. No packet is lost in either order, for MCPTT and MCVideo (the CS-IDs 4 and 5 of table E.1.3-1).
//
// Specifications: TS 33.180 V19.4.0 (Rel-19); RFC 3711, RFC 7714.

#include "mcx/protected_call.hpp"

#include <cstdio>
#include <ctime>
#include <stdexcept>
#include <string>

namespace {
using Bytes = std::vector<std::uint8_t>;
int failures = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
void check(bool ok, const std::string &what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what.c_str());
}

// The clock of the key times the calls use (ProtectedCall::set_clock): each end has its own.
std::uint64_t alice_now = 0, bob_now = 0;
std::uint64_t alice_clock() { return alice_now; }
std::uint64_t bob_clock() { return bob_now; }

const std::string alice = "sip:alice@example.org";
const std::string group = "sip:group@example.org";

//------------------------------------------------------------------------------
// A GMK (TS 33.180 annex G purpose tag '0') of [group] with the GMK-ID [id], active from [activation] (annex E.6.4)
// and for an hour (annex E.6.10).
mcx::keying::KeyMessage gmk(std::uint32_t id, std::uint8_t seed, std::uint64_t activation) {
  mcx::keying::KeyMessage message;
  message.csb_id = id;
  for (unsigned index = 0; index < 16; ++index) {
    message.key[index] = std::uint8_t(seed + index);
    message.random[index] = std::uint8_t(seed + index + 16);
  }
  message.ntp_seconds = activation + 2208988800ULL;
  message.properties = mcx::keying::KeyProperties{0, 1, activation, activation + 3600, "", {group}};
  return message;
}

//------------------------------------------------------------------------------
// An RTP packet (RFC 3550 section 5.1) of SSRC 0x12345678 with the sequence number [sequence].
Bytes rtp(std::uint16_t sequence) {
  return {0x80, 0x60, std::uint8_t(sequence >> 8), std::uint8_t(sequence), 0, 0, 1, 0x40, 0x12, 0x34, 0x56, 0x78,
          1, 2, 3, 4, 5, 6, 7, 8};
}

//------------------------------------------------------------------------------
// TS 33.180 clause 7.4.2: the GMK-ID of a protected group media packet, the first half of its 64-bit MKI, which the
// 4-octet ROC follows (TS 33.180 table E.2.2-1, RCCm3).
std::uint32_t gmk_id_of(const Bytes &packet) {
  const auto at = packet.size() - 12;
  return (std::uint32_t(packet[at]) << 24) | (std::uint32_t(packet[at + 1]) << 16) |
         (std::uint32_t(packet[at + 2]) << 8) | packet[at + 3];
}

//------------------------------------------------------------------------------
// Alice sends [count] packets from [sequence] on; Bob receives them. Returns how many Bob could not open, and checks
// that each went under the GMK-ID [expected].
unsigned send(mcx::ProtectedCall &tx, mcx::ProtectedCall &rx, std::uint16_t &sequence, unsigned count,
              std::uint32_t expected, const std::string &what) {
  unsigned lost = 0;
  for (unsigned index = 0; index < count; ++index, ++sequence) {
    const auto packet = rtp(sequence);
    const auto wire = tx.protect_media(packet, alice);
    check(gmk_id_of(wire) == expected, what + ": sent under GMK-ID " + std::to_string(gmk_id_of(wire)));
    try {
      if (rx.unprotect_media(wire, alice) != packet) ++lost;
    } catch (const std::exception &) {
      ++lost;
    }
  }
  return lost;
}

//------------------------------------------------------------------------------
// The receiving end selects the new GMK first: the sender's packets, still under the old GMK, are opened under it.
// Then the sender switches: its packets under the new GMK are opened too, and a late packet of the old GMK as well.
void receiver_first(bool mcvideo) {
  const std::string service = mcvideo ? "MCVideo" : "MCPTT";
  alice_now = bob_now = 1'900'000'000;
  mcx::ProtectedCall tx(mcvideo), rx(mcvideo);
  tx.set_clock(alice_clock);
  rx.set_clock(bob_clock);
  const auto first = gmk(1, 0x10, alice_now - 60), second = gmk(2, 0x40, alice_now);
  tx.set_group(first);
  rx.set_group(first);
  std::uint16_t sequence = 100;
  check(send(tx, rx, sequence, 10, 1, service + " before") == 0, service + ": packets lost before the re-key");

  rx.set_group(second); // Bob's GKTP NOTIFY arrives first
  const auto late = tx.protect_media(rtp(sequence++), alice);
  const auto lost = send(tx, rx, sequence, 10, 1, service + " receiver first");
  std::printf("%s receiver switched first: %u of 10 packets under the old GMK lost\n", service.c_str(), lost);
  check(lost == 0, service + ": packets under the old GMK lost after the receiver switched");

  tx.set_group(second); // then Alice's
  check(send(tx, rx, sequence, 10, 2, service + " both") == 0, service + ": packets under the new GMK lost");
  bool opened = false;
  try {
    opened = rx.unprotect_media(late, alice) == rtp(std::uint16_t(110));
  } catch (const std::exception &) {}
  check(opened, service + ": a late packet under the old GMK, after both switched, lost");
  // Its replay is refused under the old GMK as before.
  bool replayed = true;
  try {
    rx.unprotect_media(late, alice);
  } catch (const std::exception &) {
    replayed = false;
  }
  check(!replayed, service + ": a replayed packet under the old GMK accepted");
}

//------------------------------------------------------------------------------
// The sending end switches first: the receiver holds the new GMK already but waits for its Activation time (annex
// E.6.4) by its own clock, which is behind the sender's: the packets under the new GMK are opened under it. Each end
// sends under the GMK it selects (clause 5.7.1).
void sender_first(bool mcvideo) {
  const std::string service = mcvideo ? "MCVideo" : "MCPTT";
  alice_now = bob_now = 1'900'000'000;
  mcx::ProtectedCall tx(mcvideo), rx(mcvideo);
  tx.set_clock(alice_clock);
  rx.set_clock(bob_clock);
  const auto first = gmk(1, 0x10, alice_now - 60), second = gmk(2, 0x40, alice_now + 10);
  tx.set_group(first);
  rx.set_group(first);
  tx.set_group(second);
  rx.set_group(second);
  std::uint16_t sequence = 100;
  check(send(tx, rx, sequence, 5, 1, service + " before") == 0, service + ": packets lost before activation");
  alice_now += 10; // Alice's clock reaches the Activation time first
  const auto lost = send(tx, rx, sequence, 10, 2, service + " sender first");
  std::printf("%s sender switched first: %u of 10 packets under the new GMK lost\n", service.c_str(), lost);
  check(lost == 0, service + ": packets under the new GMK lost before the receiver's Activation time");
  bob_now += 10;
  check(send(tx, rx, sequence, 5, 2, service + " both") == 0, service + ": packets lost after both switched");
}

//------------------------------------------------------------------------------
// What the MKI selection must not open: a packet under a GMK not held (the receiver has not received it), and one
// under a held GMK that has expired (annex E.6.10) or been revoked (annex E.6.9).
void refusals() {
  alice_now = bob_now = 1'900'000'000;
  mcx::ProtectedCall tx, rx;
  tx.set_clock(alice_clock);
  rx.set_clock(bob_clock);
  const auto first = gmk(1, 0x10, alice_now - 60), second = gmk(2, 0x40, alice_now);
  tx.set_group(first);
  rx.set_group(first);
  std::uint16_t sequence = 100;
  tx.set_group(second);
  check(send(tx, rx, sequence, 3, 2, "unknown") == 3, "packets under a GMK not held opened");

  // Bob selects the new GMK; the old one is revoked by a re-delivery: its packets are refused.
  mcx::ProtectedCall tx2, rx2;
  tx2.set_clock(alice_clock);
  rx2.set_clock(bob_clock);
  tx2.set_group(first);
  rx2.set_group(first);
  rx2.set_group(second);
  auto revoked = first;
  revoked.properties->status = 0;
  rx2.set_group(revoked);
  rx2.set_group(second);
  check(send(tx2, rx2, sequence, 3, 1, "revoked") == 3, "packets under a revoked GMK opened");
}
} // namespace

int main() {
  try {
    receiver_first(false);
    receiver_first(true);
    sender_first(false);
    sender_first(true);
    refusals();
  } catch (const std::exception &error) {
    std::fprintf(stderr, "FAILED: %s\n", error.what());
    return 1;
  }
  if (failures) return 1;
  std::puts("group_rekey: all checks passed");
  return 0;
}
