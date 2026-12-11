//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// The MCData signalling and payload messages of TS 24.282 clause 15 as the client codes them (openmcs-server
// src/protocol/mcdata.cpp, used by src/client/mcdata/service.cpp, media.cpp, alert.cpp, file_distribution.cpp,
// release.cpp and dispatch.cpp):
// - every message the client sends (SDS SIGNALLING PAYLOAD, DATA PAYLOAD, SDS NOTIFICATION, FD SIGNALLING PAYLOAD,
//   FD NOTIFICATION, FD HTTP TERMINATION, COMMUNICATION RELEASE, DEFERRED DATA REQUEST), with the IEs each send path
//   puts in it, is encoded and checked octet by octet against its table of clause 15.1 (IEI, presence, format, order,
//   length) and the IE codings of clause 15.2 (values, lengths);
// - every message the client receives (the same, and FD NETWORK NOTIFICATION and DEFERRED DATA RESPONSE), built here
//   octet by octet, is decoded field by field; the receiver rules: an IE the message does not define, of any format, is
//   skipped and an IE out of sequence read (TS 24.379 annex I.2.2.7, I.2.2.8, the MONP rules of TS 24.282 clause
//   15.1.1), a reserved value discards the message (clause 15.2.1), as do a repeated IE and a truncated one; odd
//   lengths (empty and maximum TLV-E contents, the 40-bit date and time).
// Not covered: SDS OFF-NETWORK MESSAGE / NOTIFICATION and the GROUP EMERGENCY ALERT messages (off-network, which the
// Linux client does not implement), the protected forms (bits 7 and 8 of the message type, IEI 7A), which
// src/client/mcdata/protection.cpp seals and opens around this codec, and the XML bodies (annex D), which the suite's
// schema check covers.
//
// Specifications: TS 24.282 V19.7.0 (Rel-19), TS 24.379 V19.7.0 (Rel-19), RFC 9562, RFC 5547.

#include "client_rules.hpp"
#include "mcx/mcdata.hpp"

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

namespace {
using namespace mcx::mcdata;
int failures = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
void check(bool ok, const std::string &what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what.c_str());
}

//------------------------------------------------------------------------------
// Helper: count and report an input that is not refused.
void refused(const std::function<void()> &fn, const std::string &what) {
  try {
    fn();
  } catch (const std::exception &) {
    return;
  }
  ++failures;
  std::fprintf(stderr, "FAILED (not refused): %s\n", what.c_str());
}

std::string bytes(std::initializer_list<int> values) {
  std::string out;
  for (int value : values) out += static_cast<char>(value);
  return out;
}

Uuid ids(int first) {
  Uuid id;
  for (int index = 0; index < 16; ++index) id[index] = static_cast<std::uint8_t>(first + index);
  return id;
}

std::string uuid(int first) {
  const auto id = ids(first);
  return std::string(id.begin(), id.end());
}

//------------------------------------------------------------------------------
// TS 24.379 annex I.2.2.2 (TS 24.282 clause 15.1.1): a TLV-E IE written out by hand: IEI, two length octets, value.
std::string tlv_e(int iei, const std::string &value) {
  return bytes({iei, int(value.size() >> 8), int(value.size() & 0xff)}) + value;
}

// TS 24.282 clause 15.2.8: the Date and time value 0x0102030405 in 5 octets, most significant first (clause 15.2.1).
constexpr std::uint64_t kWhen = 0x0102030405ULL;
const std::string kWhenOctets = bytes({1, 2, 3, 4, 5});

std::string hex(const std::string &b) {
  std::string s;
  char buf[4];
  for (unsigned char c : b) {
    std::snprintf(buf, sizeof buf, "%02x", c);
    s += buf;
  }
  return s;
}

void same(const std::string &got, const std::string &expected, const std::string &what) {
  check(got == expected, what + ": " + hex(got) + " != " + hex(expected));
}

//------------------------------------------------------------------------------
// The messages the client sends, as its send paths fill them.
void test_sent() {
  // SDS SIGNALLING PAYLOAD (table 15.1.2.1-1), as mcdata_send_sds (service.cpp) builds it with every optional IE the
  // client can set: InReplyTo, Application ID, disposition, Extended application ID, Application metadata container.
  {
    SdsSignalling sds;
    sds.date_time = kWhen;
    sds.conversation = ids(0x10);
    sds.message = ids(0x20);
    sds.in_reply_to = ids(0x30);
    sds.application_id = 7;
    sds.disposition = DispositionRequest::DeliveryAndRead;
    sds.extended_application_id = extended_application_id(
        mcx::client_rules::extended_application_is_uri("urn:x:app") ? ExtendedApplicationType::Uri
                                                                      : ExtendedApplicationType::Text,
        "urn:x:app");
    sds.application_metadata = "{}job=42;";
    const auto out = encode(sds);
    // TS 24.282 15.2.2 table 15.2.2-1: SDS SIGNALLING PAYLOAD '000001', bits 7 and 8 '0' (not protected, not
    // authenticated); 15.2.8, 15.2.9, 15.2.10: the mandatory V fields of 5, 16 and 16 octets in table order
    same(out.substr(0, 38), bytes({0x01}) + kWhenOctets + uuid(0x10) + uuid(0x20),
         "TS 24.282 15.1.2.1 table 15.1.2.1-1: SDS SIGNALLING PAYLOAD mandatory part");
    // TS 24.282 15.2.11: InReplyTo message ID, TV, IEI 21, 17 octets
    same(out.substr(38, 17), bytes({0x21}) + uuid(0x30), "TS 24.282 15.2.11: InReplyTo message ID (TV 17)");
    // TS 24.282 15.2.7: Application ID, TV, IEI 22, 2 octets
    same(out.substr(55, 2), bytes({0x22, 0x07}), "TS 24.282 15.2.7: Application ID (TV 2)");
    // TS 24.282 15.2.3 table 15.2.3-1: SDS disposition request type, type 1, IEI 8-, DELIVERY AND READ '0011'
    same(out.substr(57, 1), bytes({0x83}), "TS 24.282 15.2.3: SDS disposition request type (TV 1)");
    // TS 24.282 15.2.24 tables 15.2.24-1, 15.2.24-2: Extended application ID, TLV-E, IEI 7D, content type URI '02'
    same(out.substr(58, 13), tlv_e(0x7d, bytes({0x02}) + "urn:x:app"),
         "TS 24.282 15.2.24: Extended application ID (TLV-E, content type URI)");
    // TS 24.282 15.2.28: Application metadata container, TLV-E, IEI 53, last in table order
    same(out.substr(71), tlv_e(0x53, "{}job=42;"), "TS 24.282 15.2.28: Application metadata container (TLV-E)");
    for (auto [value, octet] :
         {std::pair{DispositionRequest::Delivery, 0x81}, std::pair{DispositionRequest::Read, 0x82}}) {
      SdsSignalling one;
      one.disposition = value;
      same(encode(one).substr(38), bytes({octet}), "TS 24.282 15.2.3 table 15.2.3-1: DELIVERY '0001', READ '0010'");
    }
    // the plain user SDS: the mandatory IEs only, 38 octets (presence O of every other IE)
    SdsSignalling plain;
    check(encode(plain).size() == 38, "TS 24.282 15.1.2.1: an SDS SIGNALLING PAYLOAD of the mandatory IEs, 38 octets");
    // an SDS of an open session (media.cpp mcdata_session_send): the Sender MCData user ID, TLV-E, IEI 51 (15.2.15)
    SdsSignalling session;
    session.disposition = DispositionRequest::Read;
    session.sender = "sip:a@x";
    same(encode(session).substr(38), bytes({0x82}) + tlv_e(0x51, "sip:a@x"),
         "TS 24.282 15.2.15: Sender MCData user ID (TLV-E), after the disposition in table order");
    // TS 24.282 15.2.1: a reserved value is not sent
    SdsSignalling reserved;
    reserved.disposition = static_cast<DispositionRequest>(4);
    refused([&] { (void)encode(reserved); }, "TS 24.282 15.2.1, table 15.2.3-1: reserved disposition request not sent");
    SdsSignalling late;
    late.date_time = 1ULL << 40;
    refused([&] { (void)encode(late); }, "TS 24.282 15.2.8: a date and time over 5 octets not sent");
    late.date_time = (1ULL << 40) - 1;
    same(encode(late).substr(1, 5), bytes({0xff, 0xff, 0xff, 0xff, 0xff}),
         "TS 24.282 15.2.8: the largest date and time");
    SdsSignalling no_type;
    no_type.extended_application_id = "urn:x:app";
    refused([&] { (void)encode(no_type); },
            "TS 24.282 15.2.1, table 15.2.24-2: an Extended application ID without its content type not sent");
  }
  // TS 24.282 table 15.2.24-2: the client's choice of content type for an ext-app= given as text (dispatch.cpp)
  check(mcx::client_rules::extended_application_is_uri("urn:x:app") &&
            mcx::client_rules::extended_application_is_uri("https://x/app") &&
            !mcx::client_rules::extended_application_is_uri("tracker") &&
            !mcx::client_rules::extended_application_is_uri("9x:y") &&
            !mcx::client_rules::extended_application_is_uri(":y"),
        "TS 24.282 table 15.2.24-2: URI when the text has an RFC 3986 scheme, else TEXT");
  same(extended_application_id(ExtendedApplicationType::Text, "tracker"), bytes({0x01}) + "tracker",
       "TS 24.282 table 15.2.24-1: content type TEXT '01' then the data");

  // TS 24.282 15.2.9, 15.2.10: Conversation ID and Message ID are RFC 9562 UUIDs (random_uuid, version 4, variant 10)
  {
    const auto id = random_uuid();
    check((id[6] >> 4) == 4 && (id[8] >> 6) == 2, "TS 24.282 15.2.9, 15.2.10: an RFC 9562 version 4 UUID");
    check(random_uuid() != id, "TS 24.282 15.2.9: a new Conversation ID each time");
  }

  // DATA PAYLOAD (table 15.1.4.1-1): Number of payloads, then a Payload IE per payload, for each content the client
  // sends (dispatch.cpp mcdata_sds_command: text, binary, hyperlinks, location; release.cpp: the remaining amount of
  // data as TEXT).
  {
    struct Case {
      ContentType type;
      int octet;
      std::string data;
    };
    const Case cases[] = {{ContentType::Text, 0x01, "Hello"},
                          {ContentType::Binary, 0x02, mcx::client_rules::hex_bytes("00ff10")},
                          {ContentType::Hyperlinks, 0x03, "https://x/y"},
                          {ContentType::Location, 0x05, mcx::client_rules::location_payload("45,-90")}};
    for (const auto &c : cases) {
      const auto out = encode(DataPayload{{{c.type, c.data}}});
      // TS 24.282 15.2.2: DATA PAYLOAD '000011'; 15.2.12: Number of payloads 1; 15.2.13: Payload IEI 78, TLV-E, the
      // length covering the content type octet (table 15.2.13-2) and the data
      same(out, bytes({0x03, 0x01}) + tlv_e(0x78, bytes({c.octet}) + c.data),
           "TS 24.282 15.1.4.1, 15.2.12, 15.2.13: DATA PAYLOAD of content type " + std::to_string(c.octet));
    }
    // TS 24.282 table 15.2.13-3: LOCATION, 3 octets of latitude and 3 of longitude (TS 23.032 6.1)
    same(mcx::client_rules::location_payload("45,-90"), bytes({0x40, 0x00, 0x00, 0xc0, 0x00, 0x00}),
         "TS 24.282 table 15.2.13-3: LOCATION 45 N 90 W in 6 octets");
    refused([] { (void)encode(DataPayload{{{ContentType::Location, "12345"}}}); },
            "TS 24.282 table 15.2.13-3: a LOCATION of 5 octets not sent");
    refused([] { (void)encode(DataPayload{}); }, "TS 24.282 15.2.12: Number of payloads 0 not sent");
    refused([] { (void)encode(DataPayload{{{static_cast<ContentType>(11), "x"}}}); },
            "TS 24.282 15.2.1, table 15.2.13-2: reserved content type not sent");
    // TS 24.282 15.2.13: the TLV-E length covers the content type octet, so the data is at most 65534 octets
    check(encode(DataPayload{{{ContentType::Binary, std::string(65534, 'x')}}}).size() == 2 + 3 + 65535,
          "TS 24.282 15.2.13: the largest Payload IE, contents of 65535 octets");
    refused([] { (void)encode(DataPayload{{{ContentType::Binary, std::string(65535, 'x')}}}); },
            "TS 24.282 15.2.13: Payload contents over 65535 octets not sent");
  }

  // SDS NOTIFICATION (table 15.1.5.1-1), as mcdata_notify (alert.cpp) builds it: the notification type, date and time,
  // the received message's conversation and message IDs, Application ID and Extended application ID of the message,
  // and the Sender MCData user ID.
  {
    SdsNotification notice;
    notice.type = DispositionNotification::Delivered;
    notice.date_time = kWhen;
    notice.conversation = ids(0x10);
    notice.message = ids(0x20);
    notice.application_id = 9;
    notice.extended_application_id = extended_application_id(ExtendedApplicationType::Text, "tracker");
    notice.sender = "sip:b@x";
    same(encode(notice),
         bytes({0x05, 0x02}) + kWhenOctets + uuid(0x10) + uuid(0x20) + bytes({0x22, 0x09}) +
             tlv_e(0x7d, bytes({0x01}) + "tracker") + tlv_e(0x51, "sip:b@x"),
         "TS 24.282 15.1.5.1 table 15.1.5.1-1: SDS NOTIFICATION '000101', type, 15.2.8-15.2.10, 22, 7D, 51 in order");
    for (int type : {1, 2, 3, 4, 5}) {
      SdsNotification one;
      one.type = static_cast<DispositionNotification>(type);
      check(encode(one).size() == 39 && encode(one)[1] == char(type),
            "TS 24.282 15.2.5 table 15.2.5-1: SDS disposition notification type " + std::to_string(type) + " (V 1)");
    }
    for (int type : {0, 6}) {
      SdsNotification one;
      one.type = static_cast<DispositionNotification>(type);
      refused([&] { (void)encode(one); }, "TS 24.282 15.2.1, table 15.2.5-1: reserved notification type not sent");
    }
  }

  // FD SIGNALLING PAYLOAD (table 15.1.3.1-1), as mcdata_send_file (file_distribution.cpp) builds it for FD over HTTP:
  // Application ID, the FD disposition request type, Mandatory download, the FILEURL Payload, Metadata and the
  // Application metadata container.
  {
    FdSignalling fd;
    fd.date_time = kWhen;
    fd.conversation = ids(0x10);
    fd.message = ids(0x20);
    fd.application_id = 3;
    fd.completion_requested = true;
    fd.mandatory_download = true;
    fd.file_url = "https://msf/f1";
    fd.metadata = file_metadata("a.txt", 5, "application/octet-stream", "", 0, std::string(64, 'a'));
    fd.application_metadata = "{}k=v;";
    const auto out = encode(fd);
    same(out.substr(0, 38), bytes({0x02}) + kWhenOctets + uuid(0x10) + uuid(0x20),
         "TS 24.282 15.1.3.1 table 15.1.3.1-1: FD SIGNALLING PAYLOAD '000010' and the mandatory part");
    same(out.substr(38, 4), bytes({0x22, 0x03, 0x91, 0xa1}),
         "TS 24.282 15.2.7, 15.2.4 (9-, FILE DOWNLOAD COMPLETED UPDATE '0001'), "
         "15.2.16 (A-, MANDATORY DOWNLOAD '0001')");
    same(out.substr(42, 18), tlv_e(0x78, bytes({0x04}) + "https://msf/f1"),
         "TS 24.282 15.2.13: Payload IEI 78 of content type FILEURL '04'");
    same(out.substr(60, 3 + fd.metadata->size()), tlv_e(0x79, *fd.metadata),
         "TS 24.282 15.2.17: Metadata IEI 79 (TLV-E)");
    same(out.substr(63 + fd.metadata->size()), tlv_e(0x53, "{}k=v;"),
         "TS 24.282 15.2.28: Application metadata container last in table order");
    // TS 24.282 table 15.2.17-1: the file-selector of RFC 5547 (name, type, size, hash with upper-case hex pairs)
    check(fd.metadata->starts_with("file-selector:name:\"a.txt\" type:application/octet-stream size:5 "
                                   "hash:sha-256:AA:AA"),
          "TS 24.282 table 15.2.17-1: the RFC 5547 file-selector");
    const auto timed = file_metadata("a.txt", 5, "", "note", 1790000000);
    check(timed.find("\r\nfile-description:note") != std::string::npos &&
              timed.find("\r\nfile-availability:") != std::string::npos &&
              metadata_availability(timed) == 1790000000ULL,
          "TS 24.282 table 15.2.17-1: file-description and file-availability (an RFC 5322 date-time)");
    // FD over the media plane (media.cpp mcdata_send_media_file, TS 24.282 6.2.2.3): no Payload, no Metadata IE
    FdSignalling media;
    media.mandatory_download = true;
    same(encode(media).substr(38), bytes({0xa1}), "TS 24.282 15.1.3.1: Payload and Metadata (presence O) left out");
  }

  // FD NOTIFICATION (table 15.1.6.1-1), as mcdata_fd_notify (file_distribution.cpp) builds it.
  {
    FdNotification notice;
    notice.type = FdNotificationType::Deferred;
    notice.date_time = kWhen;
    notice.conversation = ids(0x10);
    notice.message = ids(0x20);
    notice.application_id = 3;
    notice.sender = "sip:b@x";
    same(encode(notice),
         bytes({0x06, 0x04}) + kWhenOctets + uuid(0x10) + uuid(0x20) + bytes({0x22, 0x03}) + tlv_e(0x51, "sip:b@x"),
         "TS 24.282 15.1.6.1 table 15.1.6.1-1: FD NOTIFICATION '000110', FILE DOWNLOAD DEFERRED, 22, 51");
    for (int type : {1, 2, 3}) {
      FdNotification one;
      one.type = static_cast<FdNotificationType>(type);
      check(encode(one)[1] == char(type), "TS 24.282 15.2.6 table 15.2.6-1: FD disposition notification type " +
                                              std::to_string(type));
    }
    FdNotification bad;
    bad.type = static_cast<FdNotificationType>(5);
    refused([&] { (void)encode(bad); }, "TS 24.282 15.2.1, table 15.2.6-1: reserved FD notification type not sent");
  }

  // FD HTTP TERMINATION (table 15.1.13.1-1), as mcdata_cancel_file (file_distribution.cpp) builds it: no date and time,
  // the termination type after the IDs, the Extension response type of an extension response, the FILEURL Payload.
  {
    struct Case {
      TerminationType type;
      std::optional<ExtensionResponse> extension;
      std::string tail;
    };
    const Case cases[] = {{TerminationType::Request, {}, bytes({0x01})},
                          {TerminationType::IntentToRelease, {}, bytes({0x04})},
                          {TerminationType::ExtensionRequest, {}, bytes({0x05})},
                          {TerminationType::ExtensionResponse, ExtensionResponse::Accepted, bytes({0x06, 0xc1})},
                          {TerminationType::ExtensionResponse, ExtensionResponse::Rejected, bytes({0x06, 0xc2})},
                          {TerminationType::AuthorisedUserRequest, {}, bytes({0x07})}};
    for (const auto &c : cases) {
      FdHttpTermination request;
      request.conversation = ids(0x10);
      request.message = ids(0x20);
      request.type = c.type;
      request.extension = c.extension;
      request.file_url = "https://msf/f1";
      same(encode(request),
           bytes({0x0d}) + uuid(0x10) + uuid(0x20) + c.tail + tlv_e(0x78, bytes({0x04}) + "https://msf/f1"),
           "TS 24.282 15.1.13.1 table 15.1.13.1-1, 15.2.22 table 15.2.22-1, 15.2.21 (C-): FD HTTP TERMINATION type " +
               std::to_string(int(c.type)));
    }
    FdHttpTermination bad;
    bad.type = static_cast<TerminationType>(8);
    refused([&] { (void)encode(bad); }, "TS 24.282 15.2.1, table 15.2.22-1: reserved termination type not sent");
  }

  // COMMUNICATION RELEASE (table 15.1.10.1-1), as mcdata_release_command (release.cpp) builds it.
  {
    CommunicationRelease intent{CommReleaseType::IntentToRelease, true, {}};
    same(encode(intent), bytes({0x0a, 0x01, 0xb1}),
         "TS 24.282 15.1.10.1, 15.2.20 (INTENT TO RELEASE '01'), 15.2.19 (B-, REMAINING AMOUNT OF DATA '0001')");
    same(encode(CommunicationRelease{CommReleaseType::ExtensionRequest, false, {}}), bytes({0x0a, 0x02}),
         "TS 24.282 15.2.20: EXTENSION REQUEST '02', no optional IE");
    same(encode(CommunicationRelease{CommReleaseType::ExtensionResponse, false, ExtensionResponse::Accepted}),
         bytes({0x0a, 0x03, 0xc1}), "TS 24.282 15.2.20, 15.2.21: EXTENSION RESPONSE '03' with C- ACCEPTED '0001'");
    same(encode(CommunicationRelease{CommReleaseType::ExtensionResponse, false, ExtensionResponse::Rejected}),
         bytes({0x0a, 0x03, 0xc2}), "TS 24.282 15.2.21: C- REJECTED '0010'");
    same(encode(CommunicationRelease{CommReleaseType::AuthUserReleaseRequest, false, {}}), bytes({0x0a, 0x04}),
         "TS 24.282 15.2.20: AUTH USER RELEASE REQ '04'");
    refused([] { (void)encode(CommunicationRelease{static_cast<CommReleaseType>(5), false, {}}); },
            "TS 24.282 15.2.1, table 15.2.20-1: reserved comm release information type not sent");
  }

  // DEFERRED DATA REQUEST (table 15.1.11.1-1), as mcdata_request_deferred_list (file_distribution.cpp) sends it.
  same(encode_deferred_list_request(), bytes({0x0b}),
       "TS 24.282 15.1.11.1, table 15.2.2-1: DEFERRED DATA REQUEST, the message type '001011' only");
}

//------------------------------------------------------------------------------
// The messages the client receives, built octet by octet and decoded field by field.
void test_received() {
  const auto head = kWhenOctets + uuid(0x10) + uuid(0x20);

  // SDS SIGNALLING PAYLOAD (dispatch.cpp mcdata_sds_received, media_session.cpp): every IE of table 15.1.2.1-1.
  {
    const auto in = bytes({0x01}) + head + bytes({0x21}) + uuid(0x30) + bytes({0x22, 0x07, 0x81}) +
                    tlv_e(0x7d, bytes({0x02}) + "urn:x:app") + tlv_e(0x7e, "<loc/>") + tlv_e(0x51, "sip:a@x") +
                    tlv_e(0x53, "{}k=v;");
    check(message_type(in) == MessageType::SdsSignalling, "TS 24.282 15.2.2: message type '000001' read");
    const auto sds = decode_sds_signalling(in);
    check(sds.date_time == kWhen, "TS 24.282 15.2.8: Date and time read");
    check(sds.conversation == ids(0x10) && sds.message == ids(0x20), "TS 24.282 15.2.9, 15.2.10: IDs read");
    check(sds.in_reply_to == ids(0x30), "TS 24.282 15.2.11: InReplyTo message ID read");
    check(sds.application_id == 7, "TS 24.282 15.2.7: Application ID read");
    check(sds.disposition == DispositionRequest::Delivery, "TS 24.282 15.2.3: SDS disposition request type read");
    check(sds.extended_application_id && (*sds.extended_application_id)[0] == 2 &&
              extended_application_data(*sds.extended_application_id) == "urn:x:app",
          "TS 24.282 15.2.24: Extended application ID content type and data read");
    check(sds.user_location == "<loc/>", "TS 24.282 15.2.25: User location read");
    check(sds.sender == "sip:a@x", "TS 24.282 15.2.15: Sender MCData user ID read");
    check(sds.application_metadata == "{}k=v;", "TS 24.282 15.2.28: Application metadata container read");
    // TS 24.379 annex I.2.2.8: an IE out of sequence is no error by itself
    const auto reordered =
        decode_sds_signalling(bytes({0x01}) + head + tlv_e(0x51, "sip:a@x") + bytes({0x83, 0x22, 0x04}));
    check(reordered.sender == "sip:a@x" && reordered.application_id == 4 &&
              reordered.disposition == DispositionRequest::DeliveryAndRead,
          "TS 24.379 annex I.2.2.8: IEs out of sequence read");
    // TS 24.282 15.2.15: odd lengths: an empty sender, a sender of 1 octet
    check(decode_sds_signalling(bytes({0x01}) + head + tlv_e(0x51, "")).sender == "",
          "TS 24.282 15.2.15: a TLV-E of length 0 read");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head + bytes({0x84})); },
            "TS 24.282 15.2.1 p13, table 15.2.3-1: a reserved SDS disposition request type discards the message");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head + bytes({0x80})); },
            "TS 24.282 15.2.1, table 15.2.3-1: SDS disposition request type '0000' (reserved) discards the message");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head + tlv_e(0x7d, bytes({0x03}) + "x")); },
            "TS 24.282 15.2.1 p13, table 15.2.24-2: a reserved Extended application ID content type discards the message");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head + tlv_e(0x7d, "")); },
            "TS 24.282 table 15.2.24-1: an Extended application ID without content type discards the message");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head + bytes({0x22, 1, 0x22, 2})); },
            "TS 24.282 15.2.1: an IE present more than once");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head.substr(0, 36)); },
            "TS 24.282 15.1.2.1: a mandatory Message ID cut short");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head + bytes({0x21}) + uuid(0x30).substr(0, 15)); },
            "TS 24.282 15.2.11: an InReplyTo message ID of 16 octets");
    refused([&] { decode_sds_signalling(bytes({0x01}) + head + bytes({0x51, 0x00, 0x09, 'x'})); },
            "TS 24.379 annex I.2.2.2: a TLV-E length beyond the message");
    refused([&] { decode_sds_signalling(bytes({0x02}) + head); }, "TS 24.282 15.2.2: another message type");
  }

  // DATA PAYLOAD (dispatch.cpp, media_session.cpp, release.cpp): two payloads, every content type of table 15.2.13-2.
  {
    const auto two = decode_data_payload(bytes({0x03, 0x02}) + tlv_e(0x78, bytes({0x01}) + "Hi") +
                                         tlv_e(0x78, bytes({0x02}) + bytes({0, 1})));
    check(two.payloads.size() == 2 && two.payloads[0].type == ContentType::Text && two.payloads[0].data == "Hi" &&
              two.payloads[1].type == ContentType::Binary && two.payloads[1].data == bytes({0, 1}),
          "TS 24.282 9.2.1.2 p2 5); TS 24.582 6.1.1.3.2 p1 5); TS 24.282 15.1.4.1, 15.2.12, 15.2.13: two Payload IEs read in order");
    const std::pair<int, std::string> types[] = {{1, "t"}, {2, "b"}, {3, "h"}, {4, "u"}, {5, "123456"}, {6, "s"},
                                                 {7, "i"}, {8, "12"}, {9, bytes({1}) + "x"},
                                                 {10, bytes({0, 106}) + "x"}};
    for (const auto &[type, data] : types) {
      const auto one = decode_data_payload(bytes({0x03, 0x01}) + tlv_e(0x78, bytes({type}) + data));
      check(one.payloads.size() == 1 && int(one.payloads[0].type) == type && one.payloads[0].data == data,
            "TS 24.282 table 15.2.13-2: content type " + std::to_string(type) + " read");
    }
    for (int type : {0, 11, 0xff})
      refused([&] { decode_data_payload(bytes({0x03, 0x01}) + tlv_e(0x78, bytes({type}) + "x")); },
              "TS 24.282 15.2.1, table 15.2.13-2: reserved content type " + std::to_string(type));
    refused([] { decode_data_payload(bytes({0x03, 0x01}) + tlv_e(0x78, bytes({5}) + "12345")); },
            "TS 24.282 table 15.2.13-3: a LOCATION of 5 octets");
    refused([] { decode_data_payload(bytes({0x03, 0x01}) + tlv_e(0x78, bytes({8}) + "123")); },
            "TS 24.282 table 15.2.13-3: a LOCATION ALTITUDE of 3 octets");
    refused([] { decode_data_payload(bytes({0x03, 0x01}) + tlv_e(0x78, bytes({10}) + "x")); },
            "TS 24.282 table 15.2.13-3: a CODED TEXT without its 2-octet character set");
    refused([] { decode_data_payload(bytes({0x03, 0x01}) + tlv_e(0x78, "")); },
            "TS 24.282 table 15.2.13-1: a Payload IE without content type");
    refused([] { decode_data_payload(bytes({0x03, 0x00})); }, "TS 24.282 15.2.12: Number of payloads 0");
    refused([] { decode_data_payload(bytes({0x03, 0x02}) + tlv_e(0x78, bytes({1}) + "x")); },
            "TS 24.282 15.1.4.1 NOTE 1: Number of payloads 2 with one Payload IE");
    refused([] { decode_data_payload(bytes({0x03})); }, "TS 24.282 15.1.4.1: Number of payloads missing");
  }

  // SDS NOTIFICATION (dispatch.cpp mcdata_sds_notification_received, media_session.cpp): every type of table 15.2.5-1.
  {
    for (int type : {1, 2, 3, 4, 5}) {
      const auto notice =
          decode_sds_notification(bytes({0x05, type}) + head + bytes({0x22, 0x09}) +
                                  tlv_e(0x7d, bytes({0x01}) + "tracker") + tlv_e(0x51, "sip:b@x"));
      check(int(notice.type) == type && notice.date_time == kWhen && notice.conversation == ids(0x10) &&
                notice.message == ids(0x20) && notice.application_id == 9 &&
                extended_application_data(*notice.extended_application_id) == "tracker" && notice.sender == "sip:b@x",
            "TS 24.282 15.1.5.1, 15.2.5: SDS NOTIFICATION of type " + std::to_string(type) + " read field by field");
    }
    for (int type : {0, 6, 0x41})
      refused([&] { decode_sds_notification(bytes({0x05, type}) + head); },
              "TS 24.282 15.2.1, table 15.2.5-1: reserved SDS disposition notification type " + std::to_string(type));
    refused([&] { decode_sds_notification(bytes({0x05, 0x02}) + head.substr(0, 20)); },
            "TS 24.282 15.1.5.1: a mandatory Conversation ID cut short");
  }

  // FD SIGNALLING PAYLOAD (dispatch.cpp mcdata_file_received, media_session.cpp, the Deferred FD signalling payload):
  // every IE of table 15.1.3.1-1.
  {
    const auto in = bytes({0x02}) + head + bytes({0x21}) + uuid(0x30) + bytes({0x22, 0x03, 0x91, 0xa1}) +
                    tlv_e(0x78, bytes({0x04}) + "https://msf/f1") + tlv_e(0x79, "file-selector:name:\"a\"") +
                    tlv_e(0x7d, bytes({0x01}) + "app") + tlv_e(0x7e, "<loc/>") + tlv_e(0x51, "sip:a@x") +
                    tlv_e(0x53, "{}k=v;");
    const auto fd = decode_fd_signalling(in);
    check(fd.date_time == kWhen && fd.conversation == ids(0x10) && fd.message == ids(0x20) &&
              fd.in_reply_to == ids(0x30) && fd.application_id == 3,
          "TS 24.282 15.1.3.1: the mandatory IEs, InReplyTo message ID and Application ID read");
    check(fd.completion_requested, "TS 24.282 15.2.4: FILE DOWNLOAD COMPLETED UPDATE read");
    check(fd.mandatory_download, "TS 24.282 15.2.16: MANDATORY DOWNLOAD read");
    check(fd.file_url == "https://msf/f1", "TS 24.282 15.2.13: the FILEURL Payload read");
    check(fd.metadata == "file-selector:name:\"a\"", "TS 24.282 15.2.17: Metadata read");
    check(extended_application_data(*fd.extended_application_id) == "app" && fd.user_location == "<loc/>" &&
              fd.sender == "sip:a@x" && fd.application_metadata == "{}k=v;",
          "TS 24.282 15.2.24, 15.2.25, 15.2.15, 15.2.28: the TLV-E IEs read");
    const auto bare = decode_fd_signalling(bytes({0x02}) + head);
    check(!bare.completion_requested && !bare.mandatory_download && bare.file_url.empty() && !bare.metadata,
          "TS 24.282 15.1.3.1: an FD SIGNALLING PAYLOAD of the mandatory IEs (media plane FD)");
    refused([&] { decode_fd_signalling(bytes({0x02}) + head + bytes({0x92})); },
            "TS 24.282 15.2.1, table 15.2.4-1: FD disposition request type '0010' (reserved)");
    refused([&] { decode_fd_signalling(bytes({0x02}) + head + bytes({0xa0})); },
            "TS 24.282 15.2.1 p13, table 15.2.16-1: Mandatory download '0000' (reserved)");
    refused([&] { decode_fd_signalling(bytes({0x02}) + head + bytes({0x91, 0x91})); },
            "TS 24.282 15.2.1: the FD disposition request type present twice");
    refused([&] { decode_fd_signalling(bytes({0x02}) + head + tlv_e(0x78, bytes({0x01}) + "x")); },
            "TS 24.282 10.2.1.2.1 p1 4): an FD SIGNALLING PAYLOAD Payload that is not a FILEURL");
    refused([&] { decode_fd_signalling(bytes({0x02}) + head + tlv_e(0x78, bytes({0x04}) + "a") +
                                       tlv_e(0x78, bytes({0x04}) + "b")); },
            "TS 24.282 10.2.1.2.1 p1 3); TS 24.282 10.2.4.4.2 6): two file URLs");
    refused([&] { decode_fd_signalling(bytes({0x02}) + head + tlv_e(0x79, "abc").substr(0, 4)); },
            "TS 24.282 15.2.17: a Metadata IE cut short");
  }

  // FD NOTIFICATION (dispatch.cpp mcdata_fd_notification_received): every type of table 15.2.6-1.
  {
    for (int type : {1, 2, 3, 4}) {
      const auto notice =
          decode_fd_notification(bytes({0x06, type}) + head + bytes({0x22, 0x03}) +
                                 tlv_e(0x7d, bytes({0x02}) + "urn:a") + tlv_e(0x51, "sip:b@x"));
      check(int(notice.type) == type && notice.date_time == kWhen && notice.conversation == ids(0x10) &&
                notice.message == ids(0x20) && notice.application_id == 3 &&
                extended_application_data(*notice.extended_application_id) == "urn:a" && notice.sender == "sip:b@x",
            "TS 24.282 15.1.6.1, 15.2.6: FD NOTIFICATION of type " + std::to_string(type) + " read field by field");
    }
    for (int type : {0, 5})
      refused([&] { decode_fd_notification(bytes({0x06, type}) + head); },
              "TS 24.282 15.2.1, table 15.2.6-1: reserved FD disposition notification type " + std::to_string(type));
  }

  // FD NETWORK NOTIFICATION (dispatch.cpp mcdata_fd_network_notification_received): table 15.1.9.1-1 with its
  // Extended application ID (IEI 7D).
  {
    for (int type : {1, 2}) {
      const auto notice = decode_fd_network_notification(bytes({0x09, type}) + head + bytes({0x22, 0x03}) +
                                                         tlv_e(0x7d, bytes({0x01}) + "app"));
      check(int(notice.type) == type && notice.date_time == kWhen && notice.conversation == ids(0x10) &&
                notice.message == ids(0x20) && notice.application_id == 3,
            "TS 24.282 15.1.9.1, 15.2.18: FD NETWORK NOTIFICATION of type " + std::to_string(type) + " read");
      check(notice.extended_application_id && extended_application_data(*notice.extended_application_id) == "app",
            "TS 24.282 table 15.1.9.1-1: the Extended application ID (7D) of an FD NETWORK NOTIFICATION read");
    }
    for (int type : {0, 3})
      refused([&] { decode_fd_network_notification(bytes({0x09, type}) + head); },
              "TS 24.282 15.2.1, table 15.2.18-1: reserved notification type " + std::to_string(type));
  }

  // FD HTTP TERMINATION (dispatch.cpp mcdata_fd_termination_received): every type of table 15.2.22-1, the Release
  // Response Type of a TERMINATION RESPONSE and the Extension response type of an EXTENSION RESPONSE.
  {
    const auto ids_part = uuid(0x10) + uuid(0x20);
    for (int type = 1; type <= 7; ++type) {
      const auto termination = decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({type, 0x22, 0x03}) +
                                                          tlv_e(0x78, bytes({0x04}) + "https://msf/f1") +
                                                          tlv_e(0x7d, bytes({0x01}) + "app"));
      check(int(termination.type) == type && termination.conversation == ids(0x10) &&
                termination.message == ids(0x20) && termination.application_id == 3 &&
                termination.file_url == "https://msf/f1" &&
                extended_application_data(*termination.extended_application_id) == "app",
            "TS 24.282 15.1.13.1, 15.2.22: FD HTTP TERMINATION of type " + std::to_string(type) + " read");
    }
    const auto success = decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({0x02, 0xd1}));
    const auto failed = decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({0x02, 0xd2}));
    check(success.release == ReleaseResponse::Success && failed.release == ReleaseResponse::Failed,
          "TS 24.282 15.2.23 table 15.2.23-1: RELEASE SUCCESS '0001', RELEASE FAILED '0010' (IEI D-)");
    const auto accepted = decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({0x06, 0xc1}));
    const auto rejected = decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({0x06, 0xc2}));
    check(accepted.extension == ExtensionResponse::Accepted && rejected.extension == ExtensionResponse::Rejected,
          "TS 24.282 15.2.21 table 15.2.21-1: ACCEPTED '0001', REJECTED '0010' (IEI C-)");
    refused([&] { decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({0x08})); },
            "TS 24.282 15.2.1, table 15.2.22-1: reserved termination information type 8");
    refused([&] { decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({0x02, 0xd3})); },
            "TS 24.282 15.2.1, table 15.2.23-1: reserved release response type");
    refused([&] { decode_fd_http_termination(bytes({0x0d}) + ids_part + bytes({0x06, 0xc0})); },
            "TS 24.282 15.2.1, table 15.2.21-1: reserved extension response type");
    refused([&] { decode_fd_http_termination(bytes({0x0d}) + ids_part); },
            "TS 24.282 15.1.13.1: the mandatory Termination information type missing");
  }

  // COMMUNICATION RELEASE (release.cpp mcdata_com_release_received): every type of table 15.2.20-1 from the server.
  {
    const auto intent = decode_communication_release(bytes({0x0a, 0x01, 0xb1}));
    check(intent.type == CommReleaseType::IntentToRelease && intent.remaining_data_query && !intent.extension,
          "TS 24.282 15.1.10.1, 15.2.20, 15.2.19: INTENT TO RELEASE with REMAINING AMOUNT OF DATA read");
    check(decode_communication_release(bytes({0x0a, 0x02})).type == CommReleaseType::ExtensionRequest,
          "TS 24.282 15.2.20: EXTENSION REQUEST read");
    const auto response = decode_communication_release(bytes({0x0a, 0x03, 0xc2}));
    check(response.type == CommReleaseType::ExtensionResponse && response.extension == ExtensionResponse::Rejected,
          "TS 24.282 15.2.20, 15.2.21: EXTENSION RESPONSE REJECTED read");
    check(decode_communication_release(bytes({0x0a, 0x04})).type == CommReleaseType::AuthUserReleaseRequest,
          "TS 24.282 15.2.20: AUTH USER RELEASE REQ read");
    // TS 24.282 15.2.21: the receiver can ignore the Extension response type with another information type
    check(decode_communication_release(bytes({0x0a, 0x01, 0xc1})).type == CommReleaseType::IntentToRelease,
          "TS 24.282 15.2.21: an Extension response type with INTENT TO RELEASE does not refuse the message");
    for (int type : {0, 5})
      refused([&] { decode_communication_release(bytes({0x0a, type})); },
              "TS 24.282 15.2.1, table 15.2.20-1: reserved comm release information type " + std::to_string(type));
    refused([] { decode_communication_release(bytes({0x0a, 0x01, 0xb2})); },
            "TS 24.282 15.2.1, table 15.2.19-1: reserved data query type");
    refused([] { decode_communication_release(bytes({0x0a, 0x01, 0xb1, 0xb1})); },
            "TS 24.282 15.2.1: the Data query type present twice");
    refused([] { decode_communication_release(bytes({0x0a})); },
            "TS 24.282 15.1.10.1: the mandatory Comm release information type missing");
  }

  // DEFERRED DATA RESPONSE (file_distribution.cpp mcdata_deferred_list_received): table 15.1.12.1-1 with Deferred FD
  // signalling payloads (15.2.27, each an FD SIGNALLING PAYLOAD), MCData group IDs (15.2.14) and, for backward
  // compatibility (NOTE), FILEURL Payload IEs.
  {
    const auto fd1 = bytes({0x02}) + head + tlv_e(0x78, bytes({0x04}) + "https://msf/f1");
    const auto fd2 =
        bytes({0x02}) + kWhenOctets + uuid(0x40) + uuid(0x50) + tlv_e(0x78, bytes({0x04}) + "https://msf/f2");
    const auto list = decode_deferred_list_response(bytes({0x0c, 0x02}) + tlv_e(0x52, fd1) + tlv_e(0x7b, "sip:g1@x") +
                                                    tlv_e(0x52, fd2) + tlv_e(0x7b, "sip:g2@x"));
    check(list.count == 2 && list.fd_payloads.size() == 2 && list.groups.size() == 2 && list.groups[1] == "sip:g2@x",
          "TS 24.282 15.1.12.1, 15.2.12, 15.2.14, 15.2.27: two deferred entries and their groups read");
    check(decode_fd_signalling(list.fd_payloads[1]).file_url == "https://msf/f2" &&
              decode_fd_signalling(list.fd_payloads[1]).message == ids(0x50),
          "TS 24.282 15.2.27: a Deferred FD signalling payload read as an FD SIGNALLING PAYLOAD");
    const auto legacy = decode_deferred_list_response(
        bytes({0x0c, 0x01}) + tlv_e(0x78, bytes({0x04}) + "https://msf/f0") + tlv_e(0x7b, "sip:g@x"));
    check(legacy.file_urls.size() == 1 && legacy.file_urls[0] == "https://msf/f0",
          "TS 24.282 15.1.12.1 NOTE: a FILEURL Payload IE of an earlier release read");
    const auto secured = decode_deferred_list_response(bytes({0x0c, 0x01}) + tlv_e(0x7a, std::string(32, 'k')) +
                                                       tlv_e(0x52, fd1));
    check(secured.fd_payloads.size() == 1, "TS 24.282 15.1.12.1: a Security parameters and Payload IE passed over");
    refused([] { decode_deferred_list_response(bytes({0x0c})); },
            "TS 24.282 15.1.12.1: the mandatory Number of payloads missing");
  }
}

//------------------------------------------------------------------------------
// TS 24.379 annex I.2.2.7 and I.2.2.8 (TS 24.282 clause 15.1.1): in every message the client receives, an IE of an IEI
// the message does not define is skipped by its format (bit 8 set: one octet; bits 7 to 4 set: TLV-E; else TLV) and the
// IEs after it read; the MCData IEIs '21', '22', '51'-'53' keep their own format where the message does not define
// them.
void test_unknown_ies() {
  const auto head = kWhenOctets + uuid(0x10) + uuid(0x20);
  // one of each format: '9F'/'E5' type 1 or 2, '7F' TLV-E (bits 7-4 '1111'), '40' TLV, '52' TLV-E as MCData codes it
  const auto unknown = bytes({0xe5}) + tlv_e(0x7f, "xyz") + bytes({0x40, 0x02, 'a', 'b'}) + tlv_e(0x52, "q");
  check(decode_sds_signalling(bytes({0x01}) + head + unknown + bytes({0x22, 0x05})).application_id == 5,
        "TS 24.282 E.1 p23; TS 24.282 E.2 p23; TS 24.379 annex I.2.2.7: unknown IEs in an SDS SIGNALLING PAYLOAD skipped, the next IE read");
  check(decode_sds_signalling(bytes({0x01}) + head + bytes({0x9f}) + bytes({0x81})).disposition ==
            DispositionRequest::Delivery,
        "TS 24.379 annex I.2.2.7: a type 1 IE ('9-', not of SDS SIGNALLING PAYLOAD) skipped");
  check(decode_data_payload(bytes({0x03, 0x01}) + unknown + tlv_e(0x78, bytes({1}) + "x")).payloads.size() == 1,
        "TS 24.379 annex I.2.2.7: unknown IEs in a DATA PAYLOAD skipped");
  check(decode_sds_notification(bytes({0x05, 0x02}) + head + unknown + tlv_e(0x53, "m") + bytes({0x22, 0x01}))
                .application_id == 1,
        "TS 24.379 annex I.2.2.7: unknown IEs (and '53', not of SDS NOTIFICATION) in an SDS NOTIFICATION skipped");
  check(decode_fd_signalling(bytes({0x02}) + head + unknown + bytes({0xa1})).mandatory_download,
        "TS 24.379 annex I.2.2.7: unknown IEs in an FD SIGNALLING PAYLOAD skipped");
  check(decode_fd_notification(bytes({0x06, 0x01}) + head + unknown + bytes({0x21}) + uuid(0x30) + bytes({0x22, 0x02}))
                .application_id == 2,
        "TS 24.379 annex I.2.2.7: unknown IEs (and '21', TV 17) in an FD NOTIFICATION skipped");
  check(decode_fd_network_notification(bytes({0x09, 0x01}) + head + unknown + tlv_e(0x51, "s") + bytes({0x22, 0x02}))
                .application_id == 2,
        "TS 24.379 annex I.2.2.7: unknown IEs (and '51') in an FD NETWORK NOTIFICATION skipped");
  check(decode_fd_http_termination(bytes({0x0d}) + uuid(0x10) + uuid(0x20) + bytes({0x02}) + unknown + bytes({0xd1}))
                .release == ReleaseResponse::Success,
        "TS 24.379 annex I.2.2.7: unknown IEs in an FD HTTP TERMINATION skipped");
  check(decode_communication_release(bytes({0x0a, 0x01}) + unknown + bytes({0xb1})).remaining_data_query,
        "TS 24.379 annex I.2.2.7: unknown IEs in a COMMUNICATION RELEASE skipped");
  check(decode_deferred_list_response(bytes({0x0c, 0x01, 0xe5, 0x40, 0x00}) + tlv_e(0x7b, "g")).groups.size() == 1,
        "TS 24.379 annex I.2.2.7: unknown IEs in a DEFERRED DATA RESPONSE skipped");
  // an unknown IE repeated is no error (TS 24.282 15.2.1 restricts the IEs of the message)
  check(decode_sds_notification(bytes({0x05, 0x02}) + head + bytes({0x40, 0x00, 0x40, 0x00})).type ==
            DispositionNotification::Delivered,
        "TS 24.379 annex I.2.2.8: an unknown IE twice is no error");
  // an unknown IE whose length runs past the message is a truncated message
  refused([&] { decode_sds_notification(bytes({0x05, 0x02}) + head + bytes({0x40, 0x05, 'a'})); },
          "TS 24.379 annex I.2.2.7: an unknown TLV IE beyond the message");
  refused([&] { decode_sds_notification(bytes({0x05, 0x02}) + head + bytes({0x7f, 0x00})); },
          "TS 24.379 annex I.2.2.7: an unknown TLV-E IE without its second length octet");

  // TS 24.282 15.2.2 table 15.2.2-1: the message types the client reads; all other values are reserved
  for (int type : {0x01, 0x02, 0x03, 0x05, 0x06, 0x09, 0x0a, 0x0b, 0x0c, 0x0d})
    check(int(message_type(bytes({type}))) == type, "TS 24.282 table 15.2.2-1: message type " + std::to_string(type));
  for (int type : {0x00, 0x04, 0x0e, 0x0f, 0x10, 0x15, 0x3f})
    refused([&] { (void)message_type(bytes({type})); },
            "TS 24.282 table 15.2.2-1: reserved message type " + std::to_string(type));
  refused([] { (void)message_type(""); }, "TS 24.282 15.2.2: an empty message");
}
} // namespace

int main() {
  try {
    test_sent();
    test_received();
    test_unknown_ies();
  } catch (const std::exception &error) {
    std::fprintf(stderr, "FAILED: %s\n", error.what());
    ++failures;
  }
  if (failures) std::fprintf(stderr, "%d check(s) failed\n", failures);
  else std::puts("all MCData message coding checks passed");
  return failures ? 1 : 0;
}
