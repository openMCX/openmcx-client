//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// The MCVideo transmission control messages as the client codes them (openmcs-server src/media/transmission.cpp,
// used by src/client/mcvideo/session.cpp, call.cpp and service.cpp):
// - every message the client sends (MCV0 of table 9.2.2.1-1 and MCV2 of table 9.2.2.1-3, with the fields the client
//   puts in them) is encoded octet by octet as TS 24.581 clauses 9.1.2, 9.1.3, 9.2.2.1 and 9.2.3 code it: V=2, P=0,
//   PT=204, the RTCP length, the APP name, the subtype with the acknowledgement bit '0', every field ID, length value,
//   value and zero padding;
// - every message the client receives (MCV1 of table 9.2.2.1-2 and MCV2), built here octet by octet with each field
//   its table draws, is decoded field by field;
// - the receiver rules of clause 9.1.4: an unknown or void message is ignored (item 1.), an unspecified field is kept
//   for the caller to ignore (item 2.), a syntactically incorrect field is left out and the rest of the message
//   processed (item 3.); odd value lengths (URI fields, a Reject Cause phrase) and the two-octet length value of a
//   field ID of 192 and above.
//
// Specifications: TS 24.581 V19.2.0 (Rel-19), RFC 3550.

#include "mcx/transmission.hpp"

#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using mcx::FloorField;
using namespace mcx::transmission;
using Bytes = std::vector<std::uint8_t>;
int failures = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
void check(bool ok, const std::string &what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what.c_str());
}

constexpr std::uint32_t kSsrc = 0x11223344;

//------------------------------------------------------------------------------
// TS 24.581 clause 9.1.3: a field written out by hand: ID, length value (two octets from ID 192), value, zero padding
// to a multiple of 4 octets.
Bytes field(std::uint8_t id, const Bytes &value) {
  Bytes out{id};
  if (id >= 192) out.push_back(std::uint8_t(value.size() >> 8));
  out.push_back(std::uint8_t(value.size()));
  out.insert(out.end(), value.begin(), value.end());
  while (out.size() % 4) out.push_back(0);
  return out;
}

Bytes text(const std::string &s) { return {s.begin(), s.end()}; }
Bytes ssrc6(std::uint32_t v) { return {std::uint8_t(v >> 24), std::uint8_t(v >> 16), std::uint8_t(v >> 8), std::uint8_t(v), 0, 0}; }

//------------------------------------------------------------------------------
// TS 24.581 clause 9.1.2 (table 9.1.2-1): an RTCP APP packet written out by hand: V=2, P=0, the subtype, PT=204, the
// length in 32-bit words minus one, the SSRC, the name and the application-dependent data.
Bytes app(const char *name, std::uint8_t subtype, const std::vector<Bytes> &fields, std::uint32_t ssrc = kSsrc) {
  Bytes body;
  for (const auto &f : fields) body.insert(body.end(), f.begin(), f.end());
  const std::size_t words = (12 + body.size()) / 4 - 1;
  Bytes out{std::uint8_t(0x80 | subtype), 204, std::uint8_t(words >> 8), std::uint8_t(words),
            std::uint8_t(ssrc >> 24), std::uint8_t(ssrc >> 16), std::uint8_t(ssrc >> 8), std::uint8_t(ssrc),
            std::uint8_t(name[0]), std::uint8_t(name[1]), std::uint8_t(name[2]), std::uint8_t(name[3])};
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

std::string hex(const Bytes &b) {
  std::string s;
  char buf[4];
  for (auto c : b) {
    std::snprintf(buf, sizeof buf, "%02x", c);
    s += buf;
  }
  return s;
}

//------------------------------------------------------------------------------
// The messages the client sends, with the fields it sends them with (src/client/mcvideo/session.cpp
// mcvideo_send_control and its callers; call.cpp mcvideo_request_fields, mcvideo_reception_fields,
// mcvideo_indicator_fields; service.cpp the reception end request), against their coding written out by hand.
void test_encode_sent() {
  struct Case {
    const char *what;
    Packet packet;
    Bytes expected;
  };
  const std::string alice = "sip:alice@mcx.test";   // 18 octets: no padding
  const std::string bob = "sip:bob@mcx.test.x";     // 18 octets
  const std::string odd = "sip:carol@mcx.test";     // 18 octets
  const std::string five = "a:bcd";                  // 5 octets: 3 padding octets (9.2.3.8 p10: 2 + 4k with the header)
  const std::vector<Case> cases = {
      // TS 24.581 clause 9.2.4: Transmission Request: no field, then the Transmission Priority (9.2.3.2: the priority
      // and a spare octet) and the Transmission Indicator (9.2.3.11: B broadcast, D emergency, E imminent peril)
      {"Transmission Request (9.2.4)", {Type::Request, false, kSsrc, {}}, app("MCV0", 0, {})},
      {"Transmission Request with priority and indicator (9.2.4, 9.2.3.2, 9.2.3.11)",
       {Type::Request, false, kSsrc, {{0, {5, 0}}, mcx::floor_indicator_field(0x4000 | 0x1000)}},
       app("MCV0", 0, {field(0, {5, 0}), field(13, {0x50, 0x00})})},
      {"Transmission Request, imminent peril (9.2.3.11 bit E)",
       {Type::Request, false, kSsrc, {mcx::floor_indicator_field(0x0800)}}, app("MCV0", 0, {field(13, {0x08, 0})})},
      // TS 24.581 clause 9.2.11: Queue Position Request: no field
      {"Queue Position Request (9.2.11)", {Type::QueuePositionRequest, false, kSsrc, {}}, app("MCV0", 3, {})},
      // TS 24.581 clause 9.2.14: Receive Media Request: the Reception Priority (9.2.3.19) and Transmission Indicator
      {"Receive Media Request (9.2.14)", {Type::ReceiveMediaRequest, false, kSsrc, {}}, app("MCV0", 4, {})},
      {"Receive Media Request with reception priority (9.2.14, 9.2.3.19)",
       {Type::ReceiveMediaRequest, false, kSsrc, {{19, {7, 0}}, mcx::floor_indicator_field(0x4000)}},
       app("MCV0", 4, {field(19, {7, 0}), field(13, {0x40, 0})})},
      // TS 24.581 clauses 9.2.22 and 9.2.24: Remote Transmission (cancel) request: the User ID (9.2.3.8), a URI whose
      // length value excludes the padding
      {"Remote Transmission request (9.2.22, 9.2.3.8)",
       {Type::RemoteRequest, false, kSsrc, {mcx::user_id_field(bob)}}, app("MCV0", 7, {field(6, text(bob))})},
      {"Remote Transmission cancel request, 5-octet URI (9.2.24, 9.2.3.8 p10)",
       {Type::RemoteCancelRequest, false, kSsrc, {mcx::user_id_field(five)}}, app("MCV0", 8, {field(6, text(five))})},
      // TS 24.581 clause 9.2.20: Transmission end request: no field
      {"Transmission end request (9.2.20)", {Type::EndRequest, false, kSsrc, {}}, app("MCV2", 0, {})},
      // TS 24.581 clause 9.2.21: Transmission end response: the User Id of the Transmitting User (9.2.3.6) and the
      // Video SSRC of the Transmitting User (9.2.3.23: SSRC and 16 spare bits)
      {"Transmission end response (9.2.21, 9.2.3.6, 9.2.3.23)",
       {Type::EndResponse, false, kSsrc, {transmitting_user_field(alice), video_ssrc_field(0xCAFEBABE)}},
       app("MCV2", 1, {field(4, text(alice)), field(23, ssrc6(0xCAFEBABE))})},
      // TS 24.581 clauses 9.2.26 and 9.2.27: Media reception end request and response: the transmitting user, the
      // Audio SSRC (9.2.3.16) and the Video SSRC
      {"Media reception end request (9.2.26, 9.2.3.16)",
       {Type::ReceptionEndRequest, false, kSsrc,
        {transmitting_user_field(odd), mcx::audio_ssrc_field(0x01020304), video_ssrc_field(0x05060708)}},
       app("MCV2", 2, {field(4, text(odd)), field(14, ssrc6(0x01020304)), field(23, ssrc6(0x05060708))})},
      {"Media reception end response, 5-octet user (9.2.27, 9.2.3.6 p9)",
       {Type::ReceptionEndResponse, false, kSsrc, {transmitting_user_field(five), video_ssrc_field(9)}},
       app("MCV2", 3, {field(4, text(five)), field(23, ssrc6(9))})},
      // TS 24.581 clause 9.2.31: Transmission control ack (subtype 00100, no acknowledgement bit): Source '0'
      // (9.2.3.12), Message Name (9.2.3.18: the APP name and 16 spare bits), Message Type (9.2.3.10: "000", the
      // subtype with its first bit '0'), as session.cpp builds it for an acknowledged Transmission Granted
      {"Transmission control ack (9.2.31, 9.2.3.10, 9.2.3.12, 9.2.3.18)",
       {Type::Ack, false, kSsrc,
        {{10, {0, 0}}, {16, {'M', 'C', 'V', '1', 0, 0}}, {12, {0, 0}}}},
       app("MCV2", 4, {field(10, {0, 0}), field(16, {'M', 'C', 'V', '1', 0, 0}), field(12, {0, 0})})},
  };
  for (const auto &c : cases) {
    const auto bytes = encode(c.packet);
    check(bytes == c.expected, std::string(c.what) + ": " + hex(bytes) + " != " + hex(c.expected));
    // TS 24.581 clause 9.1.2: V=2, P=0, PT=204, the length; 9.1.3: a multiple of 4 octets
    check(bytes.size() % 4 == 0 && (bytes[0] >> 6) == 2 && !(bytes[0] & 0x20) && bytes[1] == 204 &&
              std::size_t((bytes[2] << 8 | bytes[3]) + 1) * 4 == bytes.size(),
          std::string(c.what) + ": RTCP header");
    check(!(bytes[0] & 0x10), std::string(c.what) + ": acknowledgement bit '0' (9.2.2.1)");
    check(from_participant(c.packet.type), std::string(c.what) + ": a participant's message (table 9.2.2.1-1/-3)");
    // and back: the receiver reads what was sent
    check(decode(bytes) == c.packet, std::string(c.what) + ": decodes to itself");
  }
  // TS 24.581 clause 9.2.2.1: the x bit asks for an acknowledgement; the Transmission control ack has none
  check(encode({Type::Request, true, kSsrc, {}})[0] == 0x90, "Transmission Request with x set: subtype 10000");
  bool refused = false;
  try {
    (void)encode({Type::Ack, true, kSsrc, {}});
  } catch (const std::runtime_error &) {
    refused = true;
  }
  check(refused, "a Transmission control ack asking for an ack is refused (table 9.2.2.1-3: subtype 00100)");
  // TS 24.581 clauses 9.2.3.16, 9.2.3.23: an SSRC field of another size is refused
  refused = false;
  try {
    (void)encode({Type::EndResponse, false, kSsrc, {{23, {1, 2, 3, 4}}}});
  } catch (const std::runtime_error &) {
    refused = true;
  }
  check(refused, "a Video SSRC field of 4 octets is refused (9.2.3.23: length value '6')");
}

//------------------------------------------------------------------------------
// Every message the client receives (MCV1, and MCV2 from the server), with every field its table draws, decoded
// field by field.
void test_decode_received() {
  const std::string user = "sip:dave@mcx.test";      // 17 octets
  const Bytes reject = {0, 3, 'B', 'u', 's', 'y'};   // cause 3 and a 4-octet phrase (9.2.3.4)
  const Bytes reject_odd = {0, 1, 'x'};              // cause 1 and a 1-octet phrase
  struct Case {
    const char *what;
    const char *name;
    std::uint8_t subtype;
    Type type;
    std::vector<std::pair<std::uint8_t, Bytes>> fields;
  };
  const std::vector<Case> cases = {
      {"Transmission Granted (9.2.5)", "MCV1", 0, Type::Granted,
       {{1, {0, 30}}, {14, ssrc6(1)}, {23, ssrc6(2)}, {0, {3, 0}}, {6, text(user)}, {7, {0, 2}},
        {9, text("sip:q@x")}, {3, {1, 4}}, {13, {0x80, 0}}, {11, {0, 4, 1, 0, 0, 0, 0, 0}}}},
      {"Transmission Rejected (9.2.6)", "MCV1", 1, Type::Rejected,
       {{2, reject}, {6, text(user)}, {13, {0x10, 0}}}},
      {"Transmission Arbitration Taken (9.2.8)", "MCV1", 2, Type::ArbitrationTaken,
       {{4, text(user)}, {5, {0, 1}}, {6, text("a:b")}, {8, {0, 9}}, {13, {0x40, 0}}, {14, ssrc6(5)}, {23, ssrc6(6)}}},
      {"Transmission Arbitration Release (9.2.9)", "MCV1", 3, Type::ArbitrationRelease,
       {{6, text(user)}, {8, {1, 0}}, {13, {0x08, 0}}}},
      {"Transmission Revoked (9.2.10)", "MCV1", 4, Type::Revoked, {{2, reject_odd}, {13, {0x80, 0}}}},
      {"Queue Position Info (9.2.12)", "MCV1", 5, Type::QueuePositionInfo,
       {{6, text(user)}, {9, text("sip:queued@mcx.test")}, {3, {2, 7}}, {13, {0x80, 0}}}},
      {"Media transmission notification (9.2.13)", "MCV1", 6, Type::MediaTransmissionNotification,
       {{4, text(user)}, {14, ssrc6(7)}, {23, ssrc6(8)}, {5, {0, 1}}, {13, {0x20, 0}}, {21, text("urn:fa:x")},
        {22, {0, 1}}}},
      {"Receive media response (9.2.15)", "MCV1", 7, Type::ReceiveMediaResponse,
       {{15, {1, 0}}, {2, reject}, {4, text(user)}, {14, ssrc6(9)}, {23, ssrc6(10)}, {13, {0x80, 0}}}},
      {"Media reception notification (9.2.16)", "MCV1", 8, Type::MediaReceptionNotification,
       {{6, text(user)}, {14, ssrc6(11)}, {23, ssrc6(12)}, {21, text("urn:fa:y")}}},
      {"Transmission cancel request notify (9.2.19)", "MCV1", 10, Type::CancelRequestNotify, {}},
      {"Remote Transmission response (9.2.23, with the Result 9.2.3.17)", "MCV1", 11, Type::RemoteResponse,
       {{15, {1, 0}}}},
      {"Remote Transmission cancel response (9.2.25)", "MCV1", 12, Type::RemoteCancelResponse, {{15, {0, 0}}}},
      {"Media reception override notification (9.2.28)", "MCV1", 13, Type::ReceptionOverrideNotification,
       {{6, text(user)}, {17, text("sip:over@mcx.test")}, {18, text("sip:under@mcx.test.")}}},
      {"Transmission end notify (9.2.29)", "MCV1", 14, Type::EndNotify,
       {{4, text(user)}, {14, ssrc6(13)}, {23, ssrc6(14)}}},
      {"Transmission idle (9.2.30)", "MCV1", 15, Type::Idle, {{8, {0, 3}}, {13, {0x80, 0}}}},
      {"Transmission end request from the server (9.2.20)", "MCV2", 0, Type::EndRequest,
       {{4, text(user)}, {14, ssrc6(15)}, {23, ssrc6(16)}, {2, reject}}},
      {"Transmission end response from the server (9.2.21)", "MCV2", 1, Type::EndResponse,
       {{4, text(user)}, {23, ssrc6(17)}}},
      {"Media reception end request from the server (9.2.26)", "MCV2", 2, Type::ReceptionEndRequest,
       {{4, text(user)}, {14, ssrc6(18)}, {23, ssrc6(19)}, {13, {0x80, 0}}}},
      {"Media reception end response from the server (9.2.27)", "MCV2", 3, Type::ReceptionEndResponse,
       {{4, text(user)}, {14, ssrc6(20)}, {23, ssrc6(21)}}},
      {"Transmission control ack from the server (9.2.31)", "MCV2", 4, Type::Ack,
       {{10, {0, 1}}, {16, {'M', 'C', 'V', '0', 0, 0}}, {12, {0, 0}}}},
  };
  for (const auto &c : cases) {
    for (const bool ack : {false, true}) {
      if (ack && c.type == Type::Ack) continue;
      std::vector<Bytes> raw;
      for (const auto &[id, value] : c.fields) raw.push_back(field(id, value));
      const auto bytes = app(c.name, std::uint8_t(c.subtype | (ack ? 0x10 : 0)), raw, 0xA0B0C0D0);
      std::string what = std::string(c.what) + (ack ? " with x set" : "");
      try {
        const auto packet = decode(bytes);
        check(packet.type == c.type, what + ": type");
        check(packet.ack_required == ack, what + ": acknowledgement bit (9.2.2.1)");
        check(packet.ssrc == 0xA0B0C0D0, what + ": RTCP SSRC");
        check(from_server(packet.type), what + ": a server's message (table 9.2.2.1-2/-3)");
        check(packet.fields.size() == c.fields.size(), what + ": " + std::to_string(packet.fields.size()) + " of " +
                                                           std::to_string(c.fields.size()) + " fields");
        for (std::size_t i = 0; i < c.fields.size() && i < packet.fields.size(); ++i)
          check(packet.fields[i].id == c.fields[i].first && packet.fields[i].value == c.fields[i].second,
                what + ": field " + std::to_string(c.fields[i].first) + " value");
        // the readers the client uses
        if (const auto *f = find(packet, Field::TransmittingUserId))
          check(read_transmitting_user(*f) == std::string(f->value.begin(), f->value.end()),
                what + ": User Id of the Transmitting User (9.2.3.6)");
        if (const auto *f = find(packet, Field::VideoSsrc))
          check(read_video_ssrc(*f) == std::uint32_t(f->value[3]), what + ": Video SSRC (9.2.3.23)");
        if (const auto *f = find(packet, Field::AudioSsrc))
          check(mcx::read_audio_ssrc(*f) == std::uint32_t(f->value[3]), what + ": Audio SSRC (9.2.3.16)");
        if (const auto *f = find(packet, Field::RejectCause))
          check(mcx::read_reject_cause(*f).cause == (f->value[1]), what + ": Reject Cause (9.2.3.4)");
        if (const auto *f = find(packet, Field::Result))
          check(read_result(*f) == (f->value[0] == 1), what + ": Result (9.2.3.17)");
        if (const auto *f = find(packet, Field::ReceptionMode))
          check(read_reception_mode(*f) == (f->value[1] == 0), what + ": Reception Mode (9.2.3.22)");
      } catch (const std::exception &error) {
        check(false, what + ": " + error.what());
      }
    }
  }
}

//------------------------------------------------------------------------------
// TS 24.581 clause 9.1.4: the receiver's rules for unknown messages and fields and for incorrect fields.
void test_receiver_rules() {
  const auto refused = [](const Bytes &bytes) {
    try {
      (void)decode(bytes);
    } catch (const std::runtime_error &) {
      return true;
    }
    return false;
  };
  // item 1.: an unknown message (an unknown subtype, the void MCV1 x1001, an MCV name of no message set) is ignored
  check(refused(app("MCV1", 9, {})), "9.1.4 1.: MCV1 subtype 01001 (void in table 9.2.2.1-2) ignored");
  check(refused(app("MCV1", 0x19, {field(100, {0, 0})})), "9.1.4 1.: MCV1 subtype 11001 ignored");
  check(refused(app("MCV2", 0x1C, {})), "9.1.4 1.: MCV2 subtype 11100 ignored");
  check(refused(app("MCV2", 9, {})), "9.1.4 1.: MCV2 subtype 01001 ignored");
  check(refused(app("MCV9", 0, {})), "9.1.4 1.: APP name MCV9 ignored");
  check(refused(app("MCV2", 0x14, {})), "table 9.2.2.1-3: a Transmission control ack with x set (10100) ignored");
  // item 2.: an unspecified field is kept for the caller to ignore; the rest of the message is read
  {
    const auto packet =
        decode(app("MCV1", 0, {field(100, {0, 0}), field(23, ssrc6(42)), field(200, text("abc")), field(1, {0, 9})}));
    check(packet.type == Type::Granted && packet.fields.size() == 4, "9.1.4 2.: unknown fields 100 and 200 kept");
    const auto *video = find(packet, Field::VideoSsrc);
    check(video && read_video_ssrc(*video) == 42, "9.1.4 2.: the Video SSRC after an unknown field read");
    check(packet.fields[2].id == 200 && packet.fields[2].value == text("abc"),
          "9.1.3: field ID 200 with a two-octet length value and a 3-octet value");
  }
  // item 3.: a syntactically incorrect field is left out, the rest of the message processed
  {
    const auto packet = decode(app("MCV1", 0,
                                   {field(23, {1, 2, 3, 4}),          // Video SSRC of 4 octets (9.2.3.23: '6')
                                    field(14, {0, 0, 0, 1, 0, 1}),     // Audio SSRC with a spare bit set
                                    field(0, {3}),                     // Priority of 1 octet (9.2.3.2: '2')
                                    field(15, {2, 0}),                 // Result 2 (9.2.3.17: '0' or '1')
                                    field(4, {}),                      // empty User Id of the Transmitting User
                                    field(2, {0}),                     // Reject Cause of 1 octet (9.2.3.4)
                                    field(22, {0, 2}),                 // Reception Mode 2 (9.2.3.22)
                                    field(1, {0, 30})}));              // a correct Duration
    check(packet.type == Type::Granted && packet.fields.size() == 1 && packet.fields[0].id == 1,
          "9.1.4 3.: the incorrect fields left out, the Duration kept (" + std::to_string(packet.fields.size()) +
              " field(s))");
  }
  // item 3. for the fields of the Transmission control ack: a Message Name (9.2.3.18: length value '6', the APP name
  // and 16 spare bits) or Message Type (9.2.3.10: length value '2', "000" and a subtype whose first bit is '0', 8
  // spare bits) coded otherwise is left out
  {
    const auto packet = decode(app("MCV2", 4,
                                   {field(10, {0, 0}),
                                    field(16, {'M', 'C', 'V', '1'}),            // Message Name of 4 octets
                                    field(12, {0x20, 0}),                        // Message Type with "001" first
                                    field(16, {'M', 'C', 'V', '1', 0, 0}), field(12, {3, 0})}));
    check(packet.fields.size() == 3 && packet.fields[1].value.size() == 6 && packet.fields[2].value[0] == 3,
          "9.1.4 3.: an incorrect Message Name and Message Type left out (" + std::to_string(packet.fields.size()) +
              " field(s))");
  }
  // TS 24.581 clause 9.1.2: a header the codec cannot read (P=1, a wrong RTCP length, not a multiple of 4 octets)
  {
    auto bytes = app("MCV1", 15, {field(8, {0, 1})});
    auto p = bytes;
    p[0] |= 0x20;
    check(refused(p), "9.1.2: P=1 refused");
    auto len = bytes;
    len[3] += 1;
    check(refused(len), "9.1.2: an RTCP length beyond the packet refused");
    auto cut = bytes;
    cut.resize(cut.size() - 2);
    check(refused(cut), "9.1.3: a packet that ends inside a field refused");
  }
  // Video SSRC as field ID 024 (decimal in table 9.2.3.1-1; binary 00010111 is 23, GAPS.md G-VSSRC): kept as an
  // unspecified field, not read as the Video SSRC
  {
    const auto packet = decode(app("MCV1", 14, {field(4, text("a:b")), field(24, ssrc6(5))}));
    check(packet.fields.size() == 2 && !find(packet, Field::VideoSsrc),
          "G-VSSRC: field ID 24 kept, the Video SSRC read from ID 23 only");
  }
}
} // namespace

int main() {
  try {
    test_encode_sent();
    test_decode_received();
    test_receiver_rules();
  } catch (const std::exception &error) {
    std::fprintf(stderr, "FAILED: %s\n", error.what());
    ++failures;
  }
  if (failures) std::fprintf(stderr, "%d check(s) failed\n", failures);
  else std::puts("all transmission control coding checks passed");
  return failures ? 1 : 0;
}
