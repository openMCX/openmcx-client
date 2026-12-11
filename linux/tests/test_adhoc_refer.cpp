//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Unit tests of src/client/core/adhoc_refer.hpp: the SIP REFER requests of an MCPTT ad hoc group call over a
// pre-established session, checked item by item against TS 24.379 clauses 17.2.2.2.1 (setup), 17.2.3.2.1 with 6.2.5.2
// (release) and 17.2.5.2.1 (rejoin), and the prearranged group call rejoin of clause 10.1.1.2.4.2, read back with the
// parser of the participating function (mcx/refer.hpp, TS 24.379 clauses 17.3.2.2.1 and 17.3.4.2.1).
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), RFC 2392, RFC 3261, RFC 3326, RFC 3515, RFC 4488, RFC 4538, RFC 5366.

#include "adhoc_refer.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int failures = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
void check(bool ok, const char *what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what);
}

//------------------------------------------------------------------------------
// Helper: the values of a header field, in order.
std::vector<std::string> values(const std::vector<mcx::SipHeader> &headers, const std::string &name) {
  std::vector<std::string> out;
  for (const auto &header : headers)
    if (header.name == name) out.push_back(header.value);
  return out;
}

const mcx::DialogIdentifiers session{"callid-1", "local-1", "remote-1"};
const std::string bob = "sip:bob@mcx.test", carol = "sip:carol@mcx.test", contact = "sip:alice@10.0.0.2:5060";
const std::string accept_mcptt = "*;+g.3gpp.mcptt;require;explicit";
const std::string accept_icsi = "*;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcptt\";require;explicit";

//------------------------------------------------------------------------------
// Helper: the MCPTT-Info of an ad hoc group call REFER (TS 24.379 clause 17.2.2.2.1 step 12 a), b)).
mcx::McpttInfo adhoc_info() {
  mcx::McpttInfo info;
  info.session_type = "adhoc";
  info.client_id = "urn:uuid:3e4a8a3c-6d0b-4d55-9a0e-0b1fe0b1a001";
  return info;
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1, the header fields every setup REFER has.
void check_common_headers(const std::vector<mcx::SipHeader> &headers) {
  check(values(headers, "Refer-Sub") == std::vector<std::string>{"false"}, "17.2.2.2.1 2): Refer-Sub \"false\"");
  check(values(headers, "Supported") == std::vector<std::string>{"norefersub"}, "17.2.2.2.1 3): Supported norefersub");
  check(values(headers, "Require") == std::vector<std::string>{"multiple-refer"}, "17.2.2.2.1 4): Require multiple-refer");
  check(values(headers, "P-Preferred-Service") == std::vector<std::string>{"urn:urn-7:3gpp-service.ims.icsi.mcptt"},
        "17.2.2.2.1 6): P-Preferred-Service the MCPTT ICSI");
  const auto dialog = values(headers, "Target-Dialog");
  check(dialog.size() == 1 && mcx::parse_target_dialog(dialog.front()) == session,
        "17.2.2.2.1 16): Target-Dialog identifies the pre-established session");
  const auto contacts = values(headers, "Contact");
  check(contacts.size() == 1 && contacts.front() == "<" + contact + ">;+g.3gpp.mcptt;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-"
                                                                    "service.ims.icsi.mcptt\"",
        "17.2.2.2.1 17): Contact with g.3gpp.mcptt and g.3gpp.icsi-ref the MCPTT ICSI");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1 step 7: a list of MCPTT IDs, with an implicit floor request (step 14) and a location
// (step 13); read back as the participating function reads it (clause 17.3.2.2.1 condition 1 a)).
void test_list() {
  mcx::adhoc_refer::Request request;
  request.users = {bob, carol};
  auto info = adhoc_info();
  info.adhoc_emergency = true;
  request.info_xml = mcx::mcptt_info_xml(info);
  request.sdp = "v=0\r\n";
  request.others = {{mcx::mcptt_location_mime, "<location-info/>"}};
  const auto refer = mcx::adhoc_refer::setup_refer(request, session, "rl1@mcx", contact);
  check_common_headers(refer.headers);
  const auto refer_to = values(refer.headers, "Refer-To");
  check(refer_to == std::vector<std::string>{"<cid:rl1@mcx>"}, "17.2.2.2.1 7)a): Refer-To a cid URL");
  check(values(refer.headers, "Accept-Contact").empty(), "17.2.2.2.1 7): no Accept-Contact in the REFER itself");
  check(refer.parts.size() == 4, "17.2.2.2.1 12) to 15): SDP, resource list, MCPTT-Info, location-info");
  if (refer.parts.size() != 4) return;
  check(refer.parts[0].content_type == "application/sdp", "6.5 4) (17.2.2.2.1 15)): the SDP offer first");
  check(refer.parts[1].content_type == mcx::resource_lists_mime && refer.parts[1].content_id == "rl1@mcx",
        "17.2.2.2.1 7)a), c): the resource list carries the Content-ID of the cid URL");
  check(refer.parts[2].content_type == mcx::mcptt_mime && refer.parts[2].content_id.empty(),
        "17.2.2.2.1 12): the MCPTT-Info a body of the REFER");
  check(mcx::parse_mcptt_info(refer.parts[2].body).adhoc_emergency == true,
        "17.2.2.2.1 10) (6.2.8.1.21 2)): <adhoc-emergency-ind> in the REFER's MCPTT-Info");
  check(refer.parts[3].content_type == mcx::mcptt_location_mime, "17.2.2.2.1 13): the location-info body");
  const auto entries = mcx::refer_resource_list_entries(refer.parts[1].body);
  check(entries.size() == 2, "17.2.2.2.1 7)b): one <entry> per targeted user");
  const auto parsed = mcx::parse_pre_established_refer(refer.headers, refer.parts);
  check(!parsed.leave && parsed.entry_uris.size() == 2, "17.3.2.2.1 1)a): the participating function reads the list");
  check(parsed.entry.target == bob && parsed.entry.body.empty(),
        "17.2.2.2.1 7)b): the entry's uri the MCPTT ID, no hname body (the MCPTT-Info is the REFER's)");
  check(values(parsed.entry.headers, "Accept-Contact") == std::vector<std::string>{accept_mcptt, accept_icsi},
        "17.2.2.2.1 7)b)i), ii): the entry's two Accept-Contact header fields");
  const auto second = mcx::parse_refer_entry_uri(entries[1]);
  check(second.target == carol && values(second.headers, "Accept-Contact").size() == 2,
        "17.2.2.2.1 7)b): every entry has its Accept-Contact header fields");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1 step 8: the criteria, without an SDP offer (no implicit floor request, step 14).
void test_criteria() {
  mcx::adhoc_refer::Request request;
  request.target = mcx::adhoc_refer::Target::criteria;
  auto info = adhoc_info();
  info.participant_criteria = "district-7,medics";
  info.imminent_peril = true;
  request.info_xml = mcx::mcptt_info_xml(info);
  const auto refer = mcx::adhoc_refer::setup_refer(request, session, "info1@mcx", contact);
  check_common_headers(refer.headers);
  check(values(refer.headers, "Refer-To") == std::vector<std::string>{"<cid:info1@mcx>"},
        "17.2.2.2.1 8)a): Refer-To a cid URL");
  check(refer.parts.size() == 1 && refer.parts[0].content_type == mcx::mcptt_mime &&
            refer.parts[0].content_id == "info1@mcx",
        "17.2.2.2.1 8)a), d): the cid URL points to the MCPTT-Info body; no SDP without implicit floor request (14))");
  if (refer.parts.empty()) return;
  const auto parsed = mcx::parse_mcptt_info(refer.parts[0].body);
  check(parsed.participant_criteria == "district-7,medics", "17.2.2.2.1 8)f): <call-participants-criterias>");
  check(parsed.imminent_peril == true, "17.2.2.2.1 11) (6.2.8.1.25 1)a)): <imminentperil-ind> \"true\"");
  check(parsed.session_type == "adhoc" && !parsed.client_id.empty(),
        "17.2.2.2.1 12)a), b): <session-type> \"adhoc\" and <mcptt-client-id>");
  check(values(refer.headers, "Accept-Contact") == std::vector<std::string>{accept_mcptt, accept_icsi},
        "17.2.2.2.1 8)b), c): the two Accept-Contact header fields (in the REFER: no entry URI)");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.2.2.1 step 9: the call following an ad hoc group emergency alert.
void test_alert_group() {
  mcx::adhoc_refer::Request request;
  request.target = mcx::adhoc_refer::Target::alert_group;
  request.users = {"sip:adhoc-17@mcx.test"};
  auto info = adhoc_info();
  info.adhoc_emergency_alert_group = true;
  request.info_xml = mcx::mcptt_info_xml(info);
  const auto refer = mcx::adhoc_refer::setup_refer(request, session, "rl2@mcx", contact);
  check_common_headers(refer.headers);
  const auto parsed = mcx::parse_pre_established_refer(refer.headers, refer.parts);
  check(parsed.entry_uris.size() == 1 && parsed.entry.target == "sip:adhoc-17@mcx.test",
        "17.2.2.2.1 9)a), b): a single <entry>, the ad hoc group learnt with the alert");
  check(values(parsed.entry.headers, "Accept-Contact").size() == 2, "17.2.2.2.1 9)b)i), ii): its Accept-Contact");
  check(refer.parts.size() == 2 && mcx::parse_mcptt_info(refer.parts[1].body).adhoc_emergency_alert_group == true,
        "17.2.2.2.1 9)d): <adhoc-grp-emg-alert-grp-ind> \"true\"");
  request.users.push_back(bob);
  bool thrown = false;
  try {
    (void)mcx::adhoc_refer::setup_refer(request, session, "rl2@mcx", contact);
  } catch (const std::invalid_argument &) {
    thrown = true;
  }
  check(thrown, "17.2.2.2.1 9)b): only one entry");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.5.2.1: the rejoin REFER; read back as clause 17.3.4.2.1 reads it.
void test_rejoin() {
  const std::string identity = "sip:mcptt-server@mcx.test;mcptt-session=ab12";
  auto info = adhoc_info();
  info.request_uri = "sip:adhoc-17@mcx.test";
  const auto xml = mcx::mcptt_info_xml(info);
  const auto refer = mcx::adhoc_refer::rejoin_refer(identity, xml, xml, session, contact);
  check_common_headers(refer.headers);
  const auto refer_to = values(refer.headers, "Refer-To");
  check(refer_to.size() == 1, "17.2.5.2.1: one Refer-To");
  if (refer_to.size() != 1) return;
  const auto to = mcx::parse_refer_to(refer_to.front());
  check(to.content_id.empty() && to.method.empty(), "17.2.5.2.1 1): the Refer-To a URI, not a cid URL, no method");
  // The protocol library's parse_refer_to keeps the URI without its headers portion: the name-addr is read here.
  const auto &value = refer_to.front();
  check(value.front() == '<' && value.back() == '>', "RFC 3515 section 2.1: the Refer-To a name-addr");
  const auto entry = mcx::parse_refer_entry_uri(std::string_view(value).substr(1, value.size() - 2));
  check(entry.target == identity, "17.2.5.2.1 1): the URI of the MCPTT session identity to rejoin");
  check(entry.body.size() == 1 && entry.body.front().content_type == mcx::mcptt_mime,
        "17.2.5.2.1 2): Content-Type application/vnd.3gpp.mcptt-info+xml in the headers portion");
  if (entry.body.size() == 1)
    check(mcx::parse_mcptt_info(entry.body.front().body).session_type == "adhoc",
          "17.2.5.2.1 2): the hname body's <mcpttinfo> with <session-type> \"adhoc\"");
  check(values(entry.headers, "Accept-Contact") == std::vector<std::string>{accept_mcptt, accept_icsi},
        "17.2.5.2.1 (17.2.2.2.1 7)b)): the Accept-Contact header fields of the URI");
  check(refer.parts.size() == 1 && refer.parts[0].content_type == mcx::mcptt_mime,
        "17.2.5.2.1 (17.2.2.2.1 12)): the MCPTT-Info a body of the REFER as well");
  bool thrown = false;
  try {
    (void)mcx::adhoc_refer::rejoin_refer_to("sip:x@y?a=b", xml);
  } catch (const std::invalid_argument &) {
    thrown = true;
  }
  check(thrown, "a session identity with a headers portion is refused");
  // 17.2.5.2.1 -> 17.2.2.2.1 10) -> 6.2.8.1.21 2), 5): a rejoin in the MCPTT emergency state.
  auto emergency = info;
  emergency.adhoc_emergency = true;
  const auto emergency_xml = mcx::mcptt_info_xml(emergency);
  const auto priority_refer =
      mcx::adhoc_refer::rejoin_refer(identity, emergency_xml, emergency_xml, session, contact, "mcpttp.15");
  check(values(priority_refer.headers, "Resource-Priority") == std::vector<std::string>{"mcpttp.15"},
        "6.2.8.1.21 5): the emergency Resource-Priority of the rejoin");
  const auto priority_to = values(priority_refer.headers, "Refer-To").front();
  const auto priority_entry =
      mcx::parse_refer_entry_uri(std::string_view(priority_to).substr(1, priority_to.size() - 2));
  check(priority_entry.body.size() == 1 &&
            mcx::parse_mcptt_info(priority_entry.body.front().body).adhoc_emergency == true,
        "6.2.8.1.21 2): <adhoc-emergency-ind> \"true\" in the hname body's MCPTT-Info");
  check(values(refer.headers, "Resource-Priority").empty(), "no Resource-Priority outside the emergency state");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.4.2: the rejoin of a prearranged group call within the pre-established session, the REFER
// of clause 10.1.1.2.2.1 (clause 10.1.2.2.2.1) with the Refer-To 1) the session identity and 2) the MCPTT-Info
// <session-type> "prearranged" in the headers portion; read back as the participating function reads it.
void test_prearranged_rejoin() {
  const std::string identity = "sip:mcptt-server@mcx.test;mcptt-session=cd34";
  mcx::McpttInfo info;
  info.session_type = "prearranged";
  info.request_uri = "sip:fire@mcx.test";
  info.client_id = "urn:uuid:00000000-0000-4000-8000-000000000001";
  info.user_requested_priority = 6; // clause 10.1.2.2.2.1 3) c) ii) E)
  const auto xml = mcx::mcptt_info_xml(info);
  const auto headers = mcx::adhoc_refer::prearranged_rejoin_headers(identity, xml, session);
  const auto refer_to = values(headers, "Refer-To");
  check(refer_to.size() == 1, "10.1.1.2.4.2: one Refer-To");
  if (refer_to.size() != 1) return;
  const auto to = mcx::parse_refer_to(refer_to.front());
  check(to.content_id.empty() && to.method.empty(),
        "10.1.1.2.4.2 1): the Refer-To the session identity, not the cid URL of 10.1.2.2.2.1 2), no method");
  const auto &value = refer_to.front();
  const auto entry = mcx::parse_refer_entry_uri(std::string_view(value).substr(1, value.size() - 2));
  check(entry.target == identity, "10.1.1.2.4.2 1): the URI of the MCPTT session identity to rejoin");
  check(entry.body.size() == 1 && entry.body.front().content_type == mcx::mcptt_mime,
        "10.1.1.2.4.2 2): Content-Type application/vnd.3gpp.mcptt-info+xml in the headers portion");
  if (entry.body.size() == 1) {
    const auto read = mcx::parse_mcptt_info(entry.body.front().body);
    check(read.session_type == "prearranged", "10.1.1.2.4.2 2): <session-type> \"prearranged\" in the hname body");
    check(read.user_requested_priority == 6u, "10.1.2.2.2.1 3) c) ii) E): <user-requested-priority> in the hname body");
  }
  check(values(entry.headers, "Accept-Contact") == std::vector<std::string>{accept_mcptt, accept_icsi},
        "10.1.2.2.2.1 3) a), b): the Accept-Contact header fields of the URI");
  check(values(headers, "Refer-Sub") == std::vector<std::string>{"false"}, "10.1.2.2.2.1 9) b): Refer-Sub \"false\"");
  check(values(headers, "Supported") == std::vector<std::string>{"norefersub"},
        "10.1.2.2.2.1 9) a): Supported norefersub");
  check(values(headers, "Target-Dialog").size() == 1, "10.1.2.2.2.1 10): Target-Dialog");
  check(values(headers, "P-Preferred-Service") == std::vector<std::string>{"urn:urn-7:3gpp-service.ims.icsi.mcptt"},
        "10.1.2.2.2.1 8): P-Preferred-Service");
  check(values(headers, "Require").empty(), "no Require \"multiple-refer\": the Refer-To names no resource list");
  const auto parsed = mcx::parse_pre_established_refer(headers, {});
  check(parsed.rejoin && !parsed.leave && parsed.session_identity == identity,
        "the participating function reads a rejoin of the session identity");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 17.2.3.2.1 with clause 6.2.5.2: the release REFER.
void test_release() {
  const std::string identity = "sip:mcptt-server@mcx.test;mcptt-session=ab12";
  const auto headers = mcx::adhoc_refer::release_refer_headers(identity, session);
  const auto refer_to = values(headers, "Refer-To");
  check(refer_to.size() == 1, "6.2.5.2 6): one Refer-To");
  if (refer_to.size() == 1) {
    const auto to = mcx::parse_refer_to(refer_to.front());
    check(to.uri == identity && to.method == "BYE", "6.2.5.2 6), 7): the session identity with method \"BYE\"");
  }
  check(values(headers, "Refer-Sub") == std::vector<std::string>{"false"}, "6.2.5.2 4): Refer-Sub \"false\"");
  check(values(headers, "Supported") == std::vector<std::string>{"norefersub"}, "6.2.5.2 5): Supported norefersub");
  check(values(headers, "Target-Dialog").size() == 1, "6.2.5.2 8): Target-Dialog");
  check(values(headers, "Reason") == std::vector<std::string>{"SIP;cause=200;text=\"User requested release\""},
        "17.2.3.2.1 1): Reason SIP, cause 200, \"User requested release\"");
  check(mcx::parse_pre_established_refer(headers, {}).leave, "17.3.x: the participating function reads a REFER BYE");
}

//------------------------------------------------------------------------------
// TS 24.282 clause 24.2.2.2.1 (MCData ad hoc group SDS within the pre-established session): the list and criteria
// forms, with the SDS subservice's feature tags, read back by the participating function's parser.
const std::string accept_sds = "*;+g.3gpp.mcdata.sds;require;explicit";
const std::string accept_sds_icsi =
    "*;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata.sds\";require;explicit";
const std::string mcdata_info = "<mcdatainfo><mcdata-Params><request-type>adhoc-group-sds-session</request-type>"
                                "</mcdata-Params></mcdatainfo>";

void check_mcdata_common(const std::vector<mcx::SipHeader> &headers) {
  check(values(headers, "Refer-Sub") == std::vector<std::string>{"false"}, "24.2.2.2.1 2): Refer-Sub \"false\"");
  check(values(headers, "Supported") == std::vector<std::string>{"norefersub"}, "24.2.2.2.1 3): Supported norefersub");
  check(values(headers, "Require") == std::vector<std::string>{"multiple-refer"}, "24.2.2.2.1 4): multiple-refer");
  check(values(headers, "P-Preferred-Service") ==
            std::vector<std::string>{"urn:urn-7:3gpp-service.ims.icsi.mcdata.sds"},
        "24.2.2.2.1 6) b): P-Preferred-Service the SDS ICSI");
  check(values(headers, "Target-Dialog").size() == 1, "24.2.2.2.1 15): Target-Dialog");
  const auto contacts = values(headers, "Contact");
  check(contacts.size() == 1 && contacts.front().find("+g.3gpp.mcdata.sds") != std::string::npos &&
            contacts.front().find(";+g.3gpp.mcdata;") != std::string::npos &&
            contacts.front().find("icsi.mcdata.sds,urn%3Aurn-7%3A3gpp-service.ims.icsi.mcdata\"") != std::string::npos,
        "24.2.2.2.1 6) a), 16): Contact with the SDS and MCData tags and both ICSIs");
}

void test_mcdata_list() {
  mcx::adhoc_refer::Request request;
  request.users = {bob, carol};
  request.info_xml = mcdata_info;
  request.sdp = "v=0\r\n";
  const auto refer = mcx::adhoc_refer::mcdata_setup_refer(request, session, "list1@mcx", contact);
  check_mcdata_common(refer.headers);
  check(values(refer.headers, "Accept-Contact").empty(), "24.2.2.2.1 8): no Accept-Contact in the REFER of a list");
  const auto parsed = mcx::parse_pre_established_refer(refer.headers, refer.parts);
  check(!parsed.criteria && !parsed.rejoin && parsed.entry_uris.size() == 2, "8) a), c): the cid names the list");
  if (parsed.entry_uris.size() == 2) {
    const auto entry = mcx::parse_refer_entry_uri(parsed.entry_uris.front());
    check(entry.target == bob, "8) b): the entry is the called user");
    check(values(entry.headers, "Accept-Contact") == std::vector<std::string>{accept_sds, accept_sds_icsi},
          "8) b) i) A), B): the entry's Accept-Contact header fields, require and explicit");
    check(entry.body.empty(), "8) b): no body in the entry");
  }
  bool sdp = false, info = false;
  for (const auto &part : refer.parts) {
    sdp = sdp || part.content_type == "application/sdp";
    info = info || part.content_type == mcx::mcdata::info_mime;
  }
  check(sdp && info, "11), 12): the MCData-Info and the SDP offer are bodies of the REFER");
}

void test_mcdata_criteria() {
  mcx::adhoc_refer::Request request;
  request.target = mcx::adhoc_refer::Target::criteria;
  request.info_xml = mcdata_info;
  request.sdp = "v=0\r\n";
  const auto refer = mcx::adhoc_refer::mcdata_setup_refer(request, session, "crit1@mcx", contact);
  check_mcdata_common(refer.headers);
  check(values(refer.headers, "Accept-Contact") == std::vector<std::string>{accept_sds, accept_sds_icsi},
        "24.2.2.2.1 9) b): the Accept-Contact header fields in the REFER");
  const auto parsed = mcx::parse_pre_established_refer(refer.headers, refer.parts);
  check(parsed.criteria && parsed.referred_parts.size() == 1 &&
            parsed.referred_parts.front().content_type == mcx::mcdata::info_mime,
        "9) a), c): the cid names the MCData-Info");
}

void test_mcdata_rejoin_and_release() {
  const std::string identity = "sip:mcdata-server@mcx.test;mcdata-session=ab12";
  const auto refer = mcx::adhoc_refer::mcdata_rejoin_refer(identity, mcdata_info, mcdata_info, "v=0\r\n", session,
                                                           contact);
  const auto parsed = mcx::parse_pre_established_refer(refer.headers, refer.parts);
  check(parsed.rejoin && parsed.session_identity == identity, "24.2.5.2.1 1): the Refer-To the session identity");
  check(parsed.entry.body.size() == 1 && parsed.entry.body.front().content_type == mcx::mcdata::info_mime &&
            parsed.entry.body.front().body == mcdata_info,
        "24.2.5.2.1 2): Content-Type and body (the MCData-Info) in the headers portion");
  for (const bool release : {true, false}) {
    const auto headers = mcx::adhoc_refer::mcdata_bye_headers(identity, session, contact, release);
    const auto bye = mcx::parse_pre_established_refer(headers, {});
    check(bye.leave && bye.session_identity == identity, "24.2.3.2.1 6), 7) / 24.2.4.2.1: Refer-To with BYE");
    check(values(headers, "Refer-Sub") == std::vector<std::string>{"false"} &&
              values(headers, "Supported") == std::vector<std::string>{"norefersub"} &&
              values(headers, "Target-Dialog").size() == 1,
          "24.2.3.2.1 4), 5), 8): Refer-Sub, Supported, Target-Dialog");
    check(values(headers, "Reason") ==
              (release ? std::vector<std::string>{"SIP;cause=200;text=\"User requested release\""}
                       : std::vector<std::string>{}),
          "24.2.3.2.1 8A): the Reason of a release only (none in the leave of 24.2.4.2.1)");
  }
}

} // namespace

int main() {
  test_list();
  test_criteria();
  test_alert_group();
  test_rejoin();
  test_prearranged_rejoin();
  test_release();
  test_mcdata_list();
  test_mcdata_criteria();
  test_mcdata_rejoin_and_release();
  if (failures) std::fprintf(stderr, "%d check(s) failed\n", failures);
  return failures ? 1 : 0;
}
