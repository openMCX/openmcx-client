//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Every XML MIME body the Linux MCPTT and MCVideo client builds, validated against its XML schema: TS 24.379 annex F (F.1
// mcptt-info, F.3 location-info, F.4 affiliation command, F.6 signed, F.7 regroup), clauses 9.3.1.2 and 9A.3.1.2
// (PIDF extensions), 7.4.1.2.2 (poc-settings extension) and 17.5.2 (resource-lists extension), and the IETF and W3C
// schemas they build on (RFC 3863 PIDF, RFC 4661 simple-filter, RFC 4826 resource-lists, RFC 4354 poc-settings,
// xmlenc, xmldsig).
//
// MCVideo (mcvideo_bodies): TS 24.281 annex F (F.1 mcvideo-info, F.3 location-info, F.4 affiliation command, F.6
// regroup), the mcvideo-info and location bodies also encrypted with the MCVideo signalling profile (TS 24.281 clause
// 6.6.2.1). TS 24.281 F.1.2 needs correction XSD-7 to compile (a GKTP namespace no spec defines), F.4.2 is TS 24.379
// F.4.2 (same_as), and F.6.2 shares the regroup namespace with TS 24.379 F.7.2 (SPEC_DEFECTS.md N-7, N-8).
//
// The schemas (tests/schemas) are those of the conformance suite openmcx-conformance-tests (mcvc/schemas at commit
// 51e9117), verbatim, with their sources, pins and licences (MANIFEST.toml), the minimum corrections three
// schemas need to compile (corrections.toml, applied here as the suite applies them) and the spec defects found
// (SPEC_DEFECTS.md). As in the suite, one schema set imports every namespace, so an element an <xs:any
// processContents="lax"> wildcard lets in (the <anyExt> of annex F) is validated whenever its namespace is known;
// schemaLocation URLs map to the vendored files and nothing is fetched.
//
// Each body is built as the client builds it (the protocol library functions of openmcs-server the client calls and
// src/client/core/bodies.hpp, with the values of the client procedure named), validated in clear and, for the bodies
// the client encrypts (TS 24.379 clause 4.8), encrypted under a CSK with the client's own profile (TS 33.180 clause
// 9.3.4); the signed body (TS 24.379 clause 6.6.3) of the bodies is validated as well. Only the errors the core itself
// makes the client produce are expected, each where it occurs, and nothing else (spec_defect): SPEC_DEFECTS.md XSD-3,
// the PIDF <tuple> "id" set to the MCPTT client ID (TS 24.379 clauses 9.3.1.2 5) and 9A.3.1.2 5)), a UUID URN, which is
// no xs:ID (RFC 3863 section 4.4); and XSD-4, <GeographicalAreaChange> mandatory in the F.3.2 schema but optional in
// annex F.3.3.
//
// Usage: test_xml_schemas <schemas directory>
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.281 V19.6.0 (Rel-19), TS 33.180 V19.4.0 (Rel-19), IETF RFC 3863, RFC 4354, RFC 4661, RFC 4826.

#include "bodies.hpp"

#include "mcx/group_dynamic_data.hpp"
#include "mcx/location.hpp"
#include "mcx/protocol.hpp"
#include "mcx/refer.hpp"
#include "mcx/xml_security.hpp"

#include <libxml/parser.h>
#include <libxml/xmlschemas.h>
#include <openssl/evp.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
int failures = 0;
int checked = 0;

//------------------------------------------------------------------------------
// Helper: count and report a failed check.
void check(bool ok, const std::string &what) {
  if (ok) return;
  ++failures;
  std::fprintf(stderr, "FAILED: %s\n", what.c_str());
}

//------------------------------------------------------------------------------
// Helper: a file's content.
std::string read_file(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

//------------------------------------------------------------------------------
// Helper: the SHA-256 of a text, in lower-case hexadecimal (the pins of MANIFEST.toml).
std::string sha256_hex(const std::string &text) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  EVP_Digest(text.data(), text.size(), digest, &size, EVP_sha256(), nullptr);
  static const char *hex = "0123456789abcdef";
  std::string out;
  for (unsigned int index = 0; index < size; ++index) {
    out += hex[digest[index] >> 4];
    out += hex[digest[index] & 15];
  }
  return out;
}

//------------------------------------------------------------------------------
// The manifest and corrections (TOML) of tests/schemas, read as far as this test needs: the [[schema]] and
// [[correction]] tables and their string values, basic ("...") or multi-line literal ('''...''').
using Table = std::map<std::string, std::string>;

std::vector<Table> toml_tables(const std::string &text, const std::string &array) {
  std::vector<Table> tables;
  const std::string header = "[[" + array + "]]";
  std::istringstream in(text);
  std::string line;
  bool inside = false;
  while (std::getline(in, line)) {
    if (line.starts_with("[[")) {
      inside = line == header;
      if (inside) tables.emplace_back();
      continue;
    }
    if (!inside || line.empty() || line.starts_with('#')) continue;
    const auto equals = line.find(" = ");
    if (equals == std::string::npos) continue;
    const auto key = line.substr(0, equals);
    auto value = line.substr(equals + 3);
    if (value.starts_with("'''")) {
      value.erase(0, 3);
      while (value.find("'''") == std::string::npos) {
        std::string more;
        if (!std::getline(in, more)) throw std::runtime_error("unterminated ''' in " + array);
        value += "\n" + more;
      }
      value.erase(value.find("'''"));
    } else if (value.starts_with("\"\"\"")) {
      while (value.find("\"\"\"", 3) == std::string::npos && std::getline(in, line)) value += "\n" + line;
      continue; // prose (defect, correction): not needed here
    } else if (value.starts_with('"')) {
      value = value.substr(1, value.rfind('"') - 1);
    }
    tables.back()[key] = value;
  }
  return tables;
}

//------------------------------------------------------------------------------
// The compiled schema set, in a temporary directory: each vendored schema with its corrections, and a driver schema
// importing every namespace (the W3C base namespaces first, as the others import them).
fs::path staged;

// mcvc/xsd.py _URL_FILES: the vendored files by the basename of the schemaLocation URLs the schemas use.
const std::map<std::string, std::string> url_files{{"xmldsig-core-schema.xsd", "w3c/xmldsig-core-schema.xsd"},
                                                   {"xml.xsd", "w3c/xml.xsd"},
                                                   {"common-policy.xsd", "ietf/rfc4745-common-policy.xsd"},
                                                   {"resource-lists.xsd", "ietf/rfc4826-resource-lists.xsd"}};

xmlExternalEntityLoader default_loader = nullptr;

//------------------------------------------------------------------------------
// Helper: libxml2's loader, with the http(s) schemaLocation URLs mapped to the vendored files; any other network
// location is refused (nothing is fetched).
xmlParserInputPtr local_loader(const char *url, const char *id, xmlParserCtxtPtr context) {
  const std::string location = url ? url : "";
  if (location.starts_with("http://") || location.starts_with("https://")) {
    const auto found = url_files.find(location.substr(location.rfind('/') + 1));
    if (found == url_files.end()) return nullptr;
    const auto path = (staged / found->second).string();
    return default_loader(path.c_str(), id, context);
  }
  return default_loader(url, id, context);
}

std::vector<std::string> collected;

//------------------------------------------------------------------------------
// Helper: libxml2's structured errors, collected one per line.
void collect(void *, const xmlError *error) {
  if (error->level == XML_ERR_WARNING) return; // a namespace imported twice: the vendored file is used
  std::string message = error->message ? error->message : "";
  while (!message.empty() && message.back() == '\n') message.pop_back();
  collected.push_back(message);
}

xmlSchemaPtr load_schemas(const fs::path &source) {
  const auto manifest = toml_tables(read_file(source / "MANIFEST.toml"), "schema");
  const auto corrections = toml_tables(read_file(source / "corrections.toml"), "correction");
  check(manifest.size() >= 20, "MANIFEST.toml lists the schemas");
  check(corrections.size() == 3, "corrections.toml has XSD-1, XSD-2 and XSD-7");
  staged = fs::temp_directory_path() / ("openmcx-xsd-" + std::to_string(::getpid()));
  fs::create_directories(staged);
  std::vector<std::pair<int, std::string>> imports;
  // The main files of each namespace: several when schemas share one (TS 24.281 F.6.2 and TS 24.379 F.7.2,
  // preconfiguredRegroup), imported through an aggregate that includes them all (mcvc/xsd.py namespace_files).
  std::vector<std::pair<std::string, std::vector<std::string>>> namespaces;
  for (const auto &entry : manifest) {
    const auto &file = entry.at("file");
    auto text = read_file(source / file);
    check(sha256_hex(text) == entry.at("file_sha256"), file + ": content matches its MANIFEST.toml pin");
    // same_as: the schema of another file with another prefix (TS 24.281 F.4.2 = TS 24.379 F.4.2): not loaded twice.
    if (entry.contains("same_as")) continue;
    for (const auto &correction : corrections) {
      if (correction.at("file") != file) continue;
      const auto &old_text = correction.at("old");
      const auto at = text.find(old_text);
      check(at != std::string::npos && text.find(old_text, at + 1) == std::string::npos,
            correction.at("id") + ": its text occurs once in " + file);
      if (at != std::string::npos) text.replace(at, old_text.size(), correction.at("new"));
    }
    // includes: the <xs:include> of another spec's file (TS 24.281 F.6.2 includes the TS 24.379 F.7.2 common part).
    if (entry.contains("includes")) {
      const auto &target = entry.at("includes");
      const auto name = "schemaLocation=\"" + target.substr(target.rfind('/') + 1) + "\"";
      std::string up;
      for (auto depth = std::count(file.begin(), file.end(), '/'); depth > 0; --depth) up += "../";
      const auto at = text.find(name);
      check(at != std::string::npos && text.find(name, at + 1) == std::string::npos,
            file + ": one <xs:include> of " + target);
      if (at != std::string::npos) text.replace(at, name.size(), "schemaLocation=\"" + up + target + "\"");
    }
    fs::create_directories((staged / file).parent_path());
    std::ofstream(staged / file, std::ios::binary) << text;
    if (entry.contains("included_by")) continue;
    const auto &ns = entry.at("namespace");
    const auto known = std::find_if(namespaces.begin(), namespaces.end(), [&](const auto &n) { return n.first == ns; });
    if (known == namespaces.end())
      namespaces.push_back({ns, {file}});
    else
      known->second.push_back(file);
  }
  for (std::size_t i = 0; i < namespaces.size(); ++i) {
    const auto &[ns, files] = namespaces[i];
    auto location = files.front();
    if (files.size() > 1) {
      location = "ns-" + std::to_string(i) + ".xsd";
      std::string aggregate = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<xs:schema "
                              "xmlns:xs=\"http://www.w3.org/2001/XMLSchema\" targetNamespace=\"" +
                              ns + "\">\n";
      for (const auto &file : files) aggregate += "  <xs:include schemaLocation=\"" + file + "\"/>\n";
      std::ofstream(staged / location) << aggregate << "</xs:schema>\n";
    }
    const int order = ns == "http://www.w3.org/XML/1998/namespace" ? 0
                      : ns == "http://www.w3.org/2000/09/xmldsig#"  ? 1
                      : ns == "http://www.w3.org/2001/04/xmlenc#"   ? 2
                                                                    : 9;
    imports.emplace_back(order, "<xs:import namespace=\"" + ns + "\" schemaLocation=\"" + location + "\"/>");
  }
  std::stable_sort(imports.begin(), imports.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  std::string driver = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<xs:schema "
                       "xmlns:xs=\"http://www.w3.org/2001/XMLSchema\" targetNamespace=\"urn:openmcx:xsd-driver\">\n";
  for (const auto &import : imports) driver += "  " + import.second + "\n";
  driver += "</xs:schema>\n";
  std::ofstream(staged / "driver.xsd") << driver;

  default_loader = xmlGetExternalEntityLoader();
  xmlSetExternalEntityLoader(local_loader);
  collected.clear();
  auto *context = xmlSchemaNewParserCtxt((staged / "driver.xsd").c_str());
  xmlSchemaSetParserStructuredErrors(context, reinterpret_cast<xmlStructuredErrorFunc>(collect), nullptr);
  auto *schema = xmlSchemaParse(context);
  xmlSchemaFreeParserCtxt(context);
  for (const auto &error : collected) std::fprintf(stderr, "schema: %s\n", error.c_str());
  check(schema != nullptr, "the schema set compiles");
  return schema;
}

xmlSchemaPtr schemas = nullptr;

//------------------------------------------------------------------------------
// The root element each MIME type has (mcvc/xsd.py DOC_TYPES), in Clark notation.
const std::map<std::string, std::string> roots{
    {"application/vnd.3gpp.mcptt-info+xml", "{urn:3gpp:ns:mcpttInfo:1.0}mcpttinfo"},
    {"application/vnd.3gpp.mcptt-location-info+xml", "{urn:3gpp:ns:mcpttLocationInfo:1.0}location-info"},
    {"application/vnd.3gpp.mcptt-affiliation-command+xml", "{urn:3gpp:ns:affiliationCommand:1.0}command-list"},
    {"application/vnd.3gpp.mcptt-signed+xml", "{urn:3gpp:ns:mcpttSignedDoc:1.0}signatures"},
    {"application/vnd.3gpp.mcptt-regroup+xml", "{urn:3gpp:ns:preconfiguredRegroup:1.0}mcpttregroup"},
    {"application/resource-lists+xml", "{urn:ietf:params:xml:ns:resource-lists}resource-lists"},
    {"application/simple-filter+xml", "{urn:ietf:params:xml:ns:simple-filter}filter-set"},
    {"application/poc-settings+xml", "{urn:oma:params:xml:ns:poc:poc-settings}poc-settings"},
    {"application/pidf+xml", "{urn:ietf:params:xml:ns:pidf}presence"},
    {"application/vnd.3gpp.mcvideo-info+xml", "{urn:3gpp:ns:mcvideoInfo:1.0}mcvideoinfo"},
    {"application/vnd.3gpp.mcvideo-location-info+xml", "{urn:3gpp:ns:mcvideoLocationInfo:1.0}location-info"},
    {"application/vnd.3gpp.mcvideo-affiliation-command+xml", "{urn:3gpp:ns:affiliationCommand:1.0}command-list"},
    {"application/vnd.3gpp.mcvideo-regroup+xml", "{urn:3gpp:ns:preconfiguredRegroup:1.0}mcvideoregroup"}};

//------------------------------------------------------------------------------
// The schema errors the core itself makes the client produce (spec defects, not client faults); the id of the defect,
// or "" for any other error.
//   XSD-3 (SPEC_DEFECTS.md): the PIDF <tuple> "id" (an xs:ID, RFC 3863 section 4.4) set to the MCPTT client ID, a UUID
//         URN (TS 24.379 clauses 9.3.1.2 5), 9A.3.1.2 5) and 3.1).
//   XSD-4 (not yet in the suite's SPEC_DEFECTS.md): TS 24.379 annex F.3.3 3) i) makes <GeographicalAreaChange> "an
//         optional element" of <TriggeringCriteria> (and so of <EmergencyTriggeringCriteria>, of the same type,
//         item 4) a)), while the F.3.2 schema declares it without minOccurs="0": a configuration without an area
//         trigger, as the semantics allow, misses it. The error names it as the one child still expected.
std::string spec_defect(const std::string &type, const std::string &error) {
  if (type == "application/pidf+xml" &&
      error.starts_with("Element '{urn:ietf:params:xml:ns:pidf}tuple', attribute 'id': 'urn:uuid:") &&
      error.find("is not a valid value of the atomic type 'xs:ID'") != std::string::npos)
    return "XSD-3";
  // XSD-4 holds for TS 24.281 F.3.2 and F.3.3 as well (SPEC_DEFECTS.md N-9).
  for (const auto &[mime, uri] : {std::pair<std::string, std::string>{mcx::mcptt_location_mime,
                                                                       "urn:3gpp:ns:mcpttLocationInfo:1.0"},
                                  {mcx::mcvideo_service.location_mime, "urn:3gpp:ns:mcvideoLocationInfo:1.0"}}) {
    const std::string ns = "Element '{" + uri + "}";
    if (type == mime &&
        (error.starts_with(ns + "TriggeringCriteria'") || error.starts_with(ns + "EmergencyTriggeringCriteria'")) &&
        error.find("Missing child element(s).") != std::string::npos &&
        error.ends_with("{" + uri + "}GeographicalAreaChange )."))
      return "XSD-4";
  }
  return "";
}

//------------------------------------------------------------------------------
// Helper: the schema errors of a body of the MIME type; those of the spec defects go to `defects`.
std::vector<std::string> schema_errors(const std::string &type, const std::string &xml,
                                       std::set<std::string> *defects = nullptr) {
  std::vector<std::string> errors;
  auto *doc = xmlReadMemory(xml.data(), static_cast<int>(xml.size()), "body.xml", nullptr, XML_PARSE_NONET);
  if (doc == nullptr) return {"not well-formed XML"};
  const auto *root = xmlDocGetRootElement(doc);
  const std::string name = std::string("{") + (root->ns ? reinterpret_cast<const char *>(root->ns->href) : "") + "}" +
                           reinterpret_cast<const char *>(root->name);
  const auto found = roots.find(type);
  if (found == roots.end())
    errors.push_back("no schema for " + type);
  else if (found->second != name)
    errors.push_back("root element " + name + " is not " + found->second);
  collected.clear();
  auto *context = xmlSchemaNewValidCtxt(schemas);
  xmlSchemaSetValidStructuredErrors(context, reinterpret_cast<xmlStructuredErrorFunc>(collect), nullptr);
  xmlSchemaValidateDoc(context, doc);
  xmlSchemaFreeValidCtxt(context);
  xmlFreeDoc(doc);
  for (const auto &error : collected) {
    if (const auto defect = spec_defect(type, error); !defect.empty()) {
      if (defects) defects->insert(defect);
      continue;
    }
    errors.push_back(error);
  }
  return errors;
}

//------------------------------------------------------------------------------
// The CSK the bodies are protected under (TS 33.180 clause 9.3): a fixed key for the test.
const mcx::xmlsec::Key csk{{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}, 0x2a000001,
                           "sip:alice@mcx.test"};

struct Body {
  std::string what, type, xml;
  std::set<std::string> defects{}; // the spec defects (spec_defect) the body shows
};

//------------------------------------------------------------------------------
// Helper: validates a body: valid but for exactly its spec defects, in clear and, when the client encrypts the body
// (TS 24.379 clause 4.8), encrypted with the client's profile.
void validate(const Body &body) {
  const auto run = [&](const std::string &form, const std::string &xml) {
    std::set<std::string> defects;
    const auto errors = schema_errors(body.type, xml, &defects);
    ++checked;
    for (const auto &error : errors) check(false, body.what + " (" + form + "): " + error);
    check(defects == body.defects, body.what + " (" + form + "): exactly its expected spec defects");
  };
  run("clear", body.xml);
  // TS 24.281 clause 6.6.2.1 and 4.8: the MCVideo client encrypts its mcvideo-info and location bodies with the
  // MCVideo signalling profile (src/client/core/xml_protection.cpp mcvideo_xml_profile, rebuilt here as it is built).
  if (body.type == mcx::mcvideo_service.info_mime || body.type == mcx::mcvideo_service.location_mime) {
    static const mcx::xmlsec::Profile profile = [] {
      auto out = mcx::xmlsec::signalling_profile("mcvideo");
      out.elements.insert({"functional-alias-URI", "partner-mcvideo-id", "primary-mcvideo-id"});
      return out;
    }();
    const auto encrypted = mcx::xmlsec::encrypt(body.xml, csk, profile);
    if (encrypted != body.xml) run("encrypted", encrypted);
    return;
  }
  if (mcx::bodies::mcptt_xml_part(body.type)) {
    const auto encrypted = mcx::xmlsec::encrypt(body.xml, csk, mcx::bodies::mcptt_xml_profile());
    if (encrypted == body.xml) return; // nothing in it is encrypted
    run("encrypted", encrypted);
  }
}

const std::string alice = "sip:alice@mcx.test", bob = "sip:bob@mcx.test", carol = "sip:carol@mcx.test";
const std::string group = "sip:operations@mcx.test", group2 = "sip:logistics@mcx.test";
const std::string client_id = "urn:uuid:3e4a8a3c-6d0b-4d55-9a0e-0b1fe0b1a001";
const std::string other_client_id = "urn:uuid:3e4a8a3c-6d0b-4d55-9a0e-0b1fe0b1a002";
const std::string alias = "sip:dispatcher@mcx.test", token = "eyJhbGciOiJSUzI1NiJ9.e30.c2ln";

//------------------------------------------------------------------------------
// Helper: an MCPTT information body as the client builds it.
Body info(const std::string &what, const mcx::McpttInfo &value) {
  return {"mcptt-info: " + what, mcx::mcptt_mime, mcx::mcptt_info_xml(value)};
}

//------------------------------------------------------------------------------
// TS 24.379 annex F.1: every <mcpttinfo> variant the MCPTT client sends, with the values its procedures set.
std::vector<Body> mcptt_info_bodies() {
  using mcx::McpttInfo;
  std::vector<Body> out;
  McpttInfo base;
  base.client_id = client_id;

  // Service authorisation and affiliation PUBLISH (mcptt/service.cpp publish_body; TS 24.379 clauses 7.2.2, 9.2.1.2).
  McpttInfo authorisation = base;
  authorisation.access_token = token;
  authorisation.gateway_usage = false;
  out.push_back(info("service authorisation PUBLISH (7.2.2)", authorisation));
  McpttInfo affiliation = base;
  affiliation.access_token = token;
  affiliation.request_uri = alice;
  out.push_back(info("affiliation PUBLISH (9.2.1.2)", affiliation));

  // Group calls (core/commands.cpp call; TS 24.379 clauses 10.1.1.2.1.1, 10.1.2.2.1.1): prearranged, chat, broadcast,
  // emergency with alert, imminent peril, a regroup's constituent group, a functional alias, a remotely initiated one.
  McpttInfo call = base;
  call.session_type = "prearranged";
  call.request_uri = group;
  out.push_back(info("prearranged group call INVITE", call));
  McpttInfo chat = call;
  chat.session_type = "chat";
  out.push_back(info("chat group call INVITE", chat));
  McpttInfo broadcast = call;
  broadcast.broadcast = true;
  out.push_back(info("broadcast group call INVITE", broadcast));
  McpttInfo emergency = call;
  emergency.emergency = true;
  emergency.alert = true;
  emergency.functional_alias = alias;
  out.push_back(info("emergency group call INVITE with alert and functional alias", emergency));
  McpttInfo imminent = chat;
  imminent.imminent_peril = true;
  out.push_back(info("imminent peril chat group call INVITE", imminent));
  McpttInfo regrouped = call;
  regrouped.associated_group = group2;
  regrouped.remotely_initiated_call_request = true;
  out.push_back(info("regroup and remotely initiated group call INVITE", regrouped));
  McpttInfo rejoin = base;
  rejoin.session_type = "adhoc";
  rejoin.request_uri = group;
  out.push_back(info("ad hoc group call rejoin INVITE", rejoin));

  // Emergency and imminent peril state changes, emergency alerts (mcptt/priority.cpp; TS 24.379 clauses 10.1.1.2.1.3,
  // 10.1.2.2.1.4, 11.1.3.1.1, 12.1.1.1, 12.1.1.2) and the cancellation of another user's alert (originated-by).
  McpttInfo upgrade = call;
  upgrade.emergency = true;
  upgrade.alert = false;
  out.push_back(info("emergency upgrade re-INVITE", upgrade));
  McpttInfo cancel = call;
  cancel.emergency = false;
  cancel.alert = false;
  cancel.originated_by = bob;
  out.push_back(info("emergency cancel re-INVITE of another user's alert", cancel));
  McpttInfo imminent_cancel = call;
  imminent_cancel.imminent_peril = false;
  out.push_back(info("imminent peril cancel re-INVITE", imminent_cancel));
  McpttInfo private_emergency = base;
  private_emergency.session_type = "private";
  private_emergency.emergency = true;
  private_emergency.alert = true;
  out.push_back(info("private emergency upgrade re-INVITE", private_emergency));
  McpttInfo alert = base;
  alert.request_uri = group;
  alert.alert = true;
  out.push_back(info("emergency alert MESSAGE (12.1.1.1)", alert));
  McpttInfo alert_cancel = alert;
  alert_cancel.alert = false;
  alert_cancel.originated_by = bob;
  out.push_back(info("emergency alert cancel MESSAGE of another user's alert (12.1.1.2)", alert_cancel));
  McpttInfo imminent_message = base;
  imminent_message.request_uri = group;
  imminent_message.imminent_peril = false;
  imminent_message.functional_alias = alias;
  out.push_back(info("imminent peril cancel MESSAGE (10.1.2.2.1.4)", imminent_message));
  McpttInfo trigger = base;
  trigger.request_uri = group;
  trigger.service = {{"req-type", "emergency-remote-floor-request-trigger"}};
  trigger.functional_alias = alias;
  out.push_back(info("emergency remote floor request trigger MESSAGE (18.1.1.1)", trigger));

  // Ad hoc group emergency alerts (mcptt/adhoc.cpp; TS 24.379 clauses 12.1A.1.1, 12.1A.1.2, 12.1A.1.5) and ad hoc
  // group calls (clause 17.2.1.1, 17.2.6.1.1).
  McpttInfo adhoc_alert = base;
  adhoc_alert.adhoc_alert = true;
  adhoc_alert.participant_criteria = "district-7";
  out.push_back(info("ad hoc group emergency alert MESSAGE (12.1A.1.1)", adhoc_alert));
  McpttInfo adhoc_cancel = base;
  adhoc_cancel.request_uri = group;
  adhoc_cancel.adhoc_alert = false;
  out.push_back(info("ad hoc group emergency alert cancel MESSAGE (12.1A.1.2)", adhoc_cancel));
  McpttInfo adhoc_modify = base;
  adhoc_modify.request_uri = group;
  adhoc_modify.adhoc_alert = true;
  adhoc_modify.service["req-type"] = "ad-hoc-emergency-alert-participant-criteria-modification";
  adhoc_modify.functional_alias = alias;
  adhoc_modify.participant_criteria = "district-8";
  out.push_back(info("ad hoc group emergency alert participant criteria modification MESSAGE (12.1A.1.5)",
                     adhoc_modify));
  McpttInfo adhoc_call = base;
  adhoc_call.session_type = "adhoc";
  adhoc_call.adhoc_emergency = true;
  adhoc_call.end_to_end_security = true;
  adhoc_call.functional_alias = alias;
  out.push_back(info("ad hoc group emergency call INVITE (17.2.1.1)", adhoc_call));
  McpttInfo adhoc_criteria = base;
  adhoc_criteria.session_type = "adhoc";
  adhoc_criteria.imminent_peril = true;
  adhoc_criteria.participant_criteria = "district-7";
  adhoc_criteria.adhoc_emergency_alert_group = true;
  out.push_back(info("ad hoc group call by criteria INVITE", adhoc_criteria));
  McpttInfo adhoc_change = base;
  adhoc_change.session_type = "adhoc";
  adhoc_change.calling_group = group;
  adhoc_change.participant_criteria = "district-9";
  out.push_back(info("ad hoc group call criteria modification re-INVITE (17.2.6.1.1)", adhoc_change));

  // Ad hoc group calls over the pre-established session (mcptt/adhoc.cpp adhoc_pre_session_refer and
  // adhoc_pre_session_rejoin; TS 24.379 clauses 17.2.2.2.1 step 12 with steps 8 f), 9 d), 10, 11, and 17.2.5.2.1 2)):
  // the MCPTT-Info of the REFER, without <mcptt-request-uri> (steps 7 d), 8 e)).
  McpttInfo refer_list = base;
  refer_list.session_type = "adhoc";
  refer_list.adhoc_emergency = true;
  refer_list.end_to_end_security = true;
  refer_list.functional_alias = alias;
  out.push_back(info("ad hoc group emergency call REFER over the pre-established session (17.2.2.2.1)", refer_list));
  McpttInfo refer_criteria = base;
  refer_criteria.session_type = "adhoc";
  refer_criteria.imminent_peril = true;
  refer_criteria.participant_criteria = "district-7,medics";
  out.push_back(info("ad hoc group imminent peril call REFER by criteria (17.2.2.2.1 8))", refer_criteria));
  McpttInfo refer_alert = base;
  refer_alert.session_type = "adhoc";
  refer_alert.adhoc_emergency_alert_group = true;
  out.push_back(info("ad hoc group call REFER following an emergency alert (17.2.2.2.1 9))", refer_alert));
  McpttInfo refer_rejoin = base;
  refer_rejoin.session_type = "adhoc";
  refer_rejoin.request_uri = group;
  out.push_back(info("ad hoc group call rejoin REFER, Refer-To hname body (17.2.5.2.1 2))", refer_rejoin));
  // TS 24.379 clause 10.1.1.2.4.2 2) (mcptt/pre_established.cpp pre_session_rejoin): the prearranged rejoin REFER's
  // Refer-To hname body, with the application priority of clause 10.1.2.2.2.1 3) c) ii) E).
  McpttInfo prearranged_rejoin = base;
  prearranged_rejoin.session_type = "prearranged";
  prearranged_rejoin.request_uri = group;
  prearranged_rejoin.user_requested_priority = 5;
  out.push_back(info("prearranged group call rejoin REFER, Refer-To hname body (10.1.1.2.4.2 2))", prearranged_rejoin));
  // <user-requested-priority> (annex F.1.2, xs:nonNegativeInteger in <anyExt>) where the clauses ask for it, together
  // with the other <anyExt> elements of those requests.
  McpttInfo priority_group = base;
  priority_group.session_type = "prearranged";
  priority_group.request_uri = group;
  priority_group.functional_alias = alias;
  priority_group.user_requested_priority = 0;
  out.push_back(info("prearranged group call INVITE with <user-requested-priority> (10.1.1.2.1.1 14) f))",
                     priority_group));
  McpttInfo priority_adhoc = base;
  priority_adhoc.session_type = "adhoc";
  priority_adhoc.end_to_end_security = true;
  priority_adhoc.user_requested_priority = 12;
  out.push_back(info("ad hoc group call REFER with <user-requested-priority> (17.2.2.2.1 12) c) ii))", priority_adhoc));
  McpttInfo priority_private = base;
  priority_private.session_type = "private";
  priority_private.call_to_functional_alias = true;
  priority_private.user_requested_priority = 3;
  out.push_back(info("private call INVITE with <user-requested-priority> (11.1.1.2.1.1 14) c) ii) C))",
                     priority_private));
  McpttInfo priority_alert = base;
  priority_alert.request_uri = group;
  priority_alert.alert = true;
  priority_alert.user_requested_priority = 9;
  out.push_back(info("emergency alert MESSAGE with <user-requested-priority> (12.1.1.1 4) e))", priority_alert));
  McpttInfo priority_adhoc_alert = base;
  priority_adhoc_alert.adhoc_alert = true;
  priority_adhoc_alert.participant_criteria = "district-8";
  priority_adhoc_alert.user_requested_priority = 9;
  out.push_back(info("ad hoc group emergency alert MESSAGE with <user-requested-priority> (12.1A.1.1 4) e))",
                     priority_adhoc_alert));
  McpttInfo priority_regroup = base;
  priority_regroup.user_requested_priority = 4;
  out.push_back(info("regroup MESSAGE MCPTT-Info with <user-requested-priority> (16.2.1.1 6) c))", priority_regroup));

  // Private calls (mcptt/private_call.cpp; TS 24.379 clauses 11.1.1.2.1.1, 11.1.6, 11.1.7) and the private call
  // services (mcptt/private_services.cpp; clauses 11.1.5, 11.1.8, 11.1.9, 11.1.10, 11.1.11).
  McpttInfo private_call = base;
  private_call.session_type = "private";
  private_call.functional_alias = alias;
  private_call.call_to_functional_alias = true;
  private_call.called_functional_alias = "sip:medic@mcx.test";
  out.push_back(info("private call INVITE to a functional alias", private_call));
  McpttInfo private_forwarded = base;
  private_forwarded.session_type = "private";
  private_forwarded.call_to_functional_alias = false;
  private_forwarded.service = {{"forwarding-sequence-number", "0"}};
  private_forwarded.remotely_initiated_call_request = true;
  out.push_back(info("private call INVITE (remotely initiated, forwarding sequence)", private_forwarded));
  McpttInfo first_to_answer = base;
  first_to_answer.session_type = "first-to-answer";
  first_to_answer.emergency = true;
  first_to_answer.alert = false;
  out.push_back(info("first-to-answer emergency call INVITE", first_to_answer));
  McpttInfo ambient = base;
  ambient.session_type = "ambient-listening";
  ambient.ambient_listening_type = "remote-init";
  out.push_back(info("ambient listening call INVITE", ambient));
  McpttInfo call_back = base;
  call_back.called_party = bob;
  call_back.service = {{"request-type", "private-call-call-back-request"}, {"urgency-ind", "high"},
                       {"time-of-request", "2026-11-30T10:00:00Z"}};
  out.push_back(info("private call call-back request MESSAGE", call_back));
  McpttInfo call_back_cancel = base;
  call_back_cancel.called_party = bob;
  call_back_cancel.service = {{"request-type", "private-call-call-back-cancel-request"}};
  out.push_back(info("private call call-back cancel MESSAGE", call_back_cancel));
  McpttInfo remote_group = base;
  remote_group.request_uri = group;
  remote_group.called_party = bob;
  remote_group.service = {{"request-type", "remotely-initiated-group-call-request"}, {"notify-remote-user", "true"},
                          {"ric-app-level-priority", "mcpttp.5"}};
  out.push_back(info("remotely initiated group call request MESSAGE", remote_group));
  McpttInfo remote_private = base;
  remote_private.called_party = bob;
  remote_private.service = {{"request-type", "remotely-initiated-private-call-request"},
                            {"notify-remote-user", "false"},
                            {"ric-commencement-mode", "force-auto-mode"}};
  out.push_back(info("remotely initiated private call request MESSAGE", remote_private));
  McpttInfo remote_answer = base;
  remote_answer.request_uri = group;
  remote_answer.service = {{"response-type", "remotely-initiated-group-call-response"},
                           {"remotely-initiated-call-outcome", "success"}};
  out.push_back(info("remotely initiated group call response MESSAGE", remote_answer));
  McpttInfo transfer = base;
  transfer.called_party = carol;
  transfer.call_to_functional_alias = false;
  transfer.service = {{"request-type", "transfer-private-call-request"},
                      {"replaces-header-value", "a84b4c76e66710;from-tag=1928301774;to-tag=a6c85cf"}};
  out.push_back(info("private call transfer request", transfer));
  McpttInfo transfer_answer = base;
  transfer_answer.called_party = carol;
  transfer_answer.service = {{"response-type", "transfer-private-call-response"}, {"transfer-call-outcome", "fail"}};
  out.push_back(info("private call transfer response", transfer_answer));
  McpttInfo forward = base;
  forward.called_party = carol;
  forward.call_to_functional_alias = true;
  forward.service = {{"request-type", "forward-private-call-request"}, {"forwarding-reason", "manual-input"},
                     {"forwarded-by-functional-alias", alias}};
  out.push_back(info("private call forwarding request", forward));
  McpttInfo forward_answer = base;
  forward_answer.called_party = carol;
  forward_answer.service = {{"response-type", "forward-private-call-response"},
                            {"forwarding-call-outcome", "success"}};
  out.push_back(info("private call forwarding response", forward_answer));
  McpttInfo announced;
  announced.service["replaces-header-value"] = "a84b4c76e66710;1928301774;a6c85cf";
  out.push_back(info("announced transfer 200 (OK) (11.1.8.2.3)", announced));

  // Group selection (core/group_selection.cpp; TS 24.379 clause 10.1.4), functional aliases
  // (mcptt/functional_alias.cpp; clauses 9A.2.1.2, 9A.2.1.3, 9A.4.2.1), location requests naming a functional alias
  // (core/location.cpp; clause 13.2.3.2), the key-material and protected-call bodies (core/protected_call.cpp;
  // clause 6.6.4.4, 11.1.1.4.2), group management (core/group_management.cpp), the MBMS and multicast bodies
  // (core/mbms.cpp, mcptt/multicast.cpp) and the regroup request (mcptt/regroup.cpp).
  McpttInfo selection = base;
  selection.request_uri = group;
  selection.service["request-type"] = "group-selection-change-request";
  out.push_back(info("group selection change request MESSAGE", selection));
  McpttInfo selection_answer = base;
  selection_answer.request_uri = group;
  selection_answer.service = {{"response-type", "group-selection-change-response"},
                              {"selected-group-change-outcome", "success"}};
  out.push_back(info("group selection change response MESSAGE", selection_answer));
  McpttInfo determination = base;
  determination.request_uri = alice;
  determination.service["request-type"] = "functional-alias-status-determination";
  out.push_back(info("functional alias status determination SUBSCRIBE", determination));
  McpttInfo binding = base;
  binding.functional_alias = alias;
  binding.service = {{"request-type", "fa-group-binding-req"}, {"binding-ind", "true"}};
  out.push_back(info("functional alias to group binding MESSAGE", binding));
  McpttInfo location = base;
  location.request_uri = alice;
  location.location_of_functional_alias = alias;
  out.push_back(info("location request MESSAGE naming a functional alias (13.2.3.2)", location));
  McpttInfo key_subscription = base;
  key_subscription.access_token = token;
  key_subscription.request_uri = group;
  out.push_back(info("group key SUBSCRIBE", key_subscription));
  McpttInfo release;
  release.release_reason = "authentication of the MIKEY-SAKE I_MESSAGE failed";
  out.push_back(info("private call refusal: MIKEY-SAKE authentication failed", release));
  McpttInfo usage;
  usage.request_uri = alice;
  out.push_back(info("MBMS listening status / multicast MESSAGE", usage));
  McpttInfo regroup = base;
  out.push_back(info("regroup request MESSAGE (16.2)", regroup));
  return out;
}

//------------------------------------------------------------------------------
// The other XML bodies the MCPTT client sends.
std::vector<Body> other_bodies() {
  namespace location = mcx::location;
  std::vector<Body> out;

  // TS 24.379 annex F.3: the emergency location of an alert or emergency call, a report, a request, a configuration.
  out.push_back({"location-info: emergency location", mcx::mcptt_location_mime,
                 mcx::emergency_location_xml({location::encode_latitude(48.85), location::encode_longitude(2.35)})});
  location::Report report;
  report.id = "req-1";
  report.emergency = true;
  report.triggers = {"periodic-1"};
  report.location.serving_ecgi = "001010" + std::string(27, '0') + "1";
  report.location.serving_ncgi = "001010" + std::string(35, '0') + "1";
  report.location.neighbouring_ecgi = {"001010" + std::string(26, '0') + "10"};
  report.location.coordinate = location::Point::at(48.85, 2.35);
  report.location.coordinate->altitude = 35;
  report.location.coordinate->horizontal_accuracy = 10;
  report.location.timestamp = "2026-11-30T10:00:00Z";
  report.location.functional_alias = alias;
  out.push_back(
      {"location-info: report", mcx::mcptt_location_mime, location::to_xml(report, location::Service::Mcptt)});
  location::Request request;
  request.id = "a1b2c3";
  request.refresh = true;
  request.filter = location::Filter{"area-1", true};
  out.push_back(
      {"location-info: request", mcx::mcptt_location_mime, location::to_xml(request, location::Service::Mcptt)});
  location::Configuration configuration;
  configuration.non_emergency = location::Requested{};
  configuration.non_emergency->coordinate = true;
  configuration.non_emergency->serving_ecgi = true;
  configuration.non_emergency->minimum_interval = 5;
  location::Trigger periodic;
  periodic.kind = location::Trigger::Kind::Periodic;
  periodic.id = "periodic-1";
  periodic.amount = 30;
  configuration.triggers = {periodic};
  out.push_back({"location-info: configuration without an area trigger", mcx::mcptt_location_mime,
                 location::to_xml(configuration, location::Service::Mcptt), {"XSD-4"}});
  location::Trigger enter;
  enter.kind = location::Trigger::Kind::EnterArea;
  enter.id = "area-1";
  enter.area.polygon = {location::Point::at(48.80, 2.30), location::Point::at(48.90, 2.30),
                        location::Point::at(48.90, 2.40)};
  location::Trigger exit = enter;
  exit.kind = location::Trigger::Kind::ExitArea;
  exit.id = "area-2";
  configuration.triggers.push_back(enter);
  configuration.emergency = configuration.non_emergency;
  configuration.emergency_triggers = {exit};
  configuration.full = false;
  out.push_back({"location-info: configuration with area triggers", mcx::mcptt_location_mime,
                 location::to_xml(configuration, location::Service::Mcptt)});

  // TS 24.379 annex F.4: the affiliation command of the remote affiliation change (core/settings_affiliation.cpp).
  out.push_back({"affiliation-command: affiliate", "application/vnd.3gpp.mcptt-affiliation-command+xml",
                 mcx::bodies::affiliation_command_xml({group, group2}, {})});
  out.push_back({"affiliation-command: de-affiliate", "application/vnd.3gpp.mcptt-affiliation-command+xml",
                 mcx::bodies::affiliation_command_xml({}, {group})});

  // TS 24.379 clause 9.3.1.2: the affiliation PIDF (mcptt/service.cpp publish_body, core/settings_affiliation.cpp):
  // groups, the withdrawal with an empty <status>, the change for another user.
  out.push_back({"pidf: affiliation", "application/pidf+xml",
                 mcx::affiliation_xml({alice, client_id, "p1d", {group, group2}, {}}, false), {"XSD-3"}});
  out.push_back({"pidf: affiliation withdrawal", "application/pidf+xml",
                 mcx::affiliation_xml({alice, client_id, "p1e", {}, {}}, false), {"XSD-3"}});
  out.push_back({"pidf: affiliation of another user", "application/pidf+xml",
                 mcx::affiliation_xml({bob, other_client_id, "p1f", {group}, {}}, false), {"XSD-3"}});

  // TS 24.379 clause 9A.3.1.2: the functional alias status change request (mcptt/functional_alias.cpp).
  mcx::FunctionalAliasRequest activation{alice, client_id, "pidfa1", {alias, "sip:medic@mcx.test"}, true};
  out.push_back({"pidf: functional alias activation with take-over", "application/pidf+xml",
                 mcx::functional_alias_xml(activation), {"XSD-3"}});
  mcx::FunctionalAliasRequest deactivation{alice, client_id, "pidfa2", {}, false};
  out.push_back({"pidf: functional alias deactivation of all", "application/pidf+xml",
                 mcx::functional_alias_xml(deactivation), {"XSD-3"}});

  // RFC 4661 with TS 24.379 clause 9.3.2.2: the per-client filter (affiliation status subscriptions) and the
  // per-group dynamic data filter.
  out.push_back({"simple-filter: this client's tuple", "application/simple-filter+xml",
                 mcx::bodies::client_filter_xml(mcx::mcptt_service, client_id, "0123456789ab")});
  mcx::GroupDynamicDataFilter dynamic;
  dynamic.group = group;
  dynamic.group_status = dynamic.broadcast_alias = dynamic.regroup_alias = dynamic.call_ongoing = dynamic.affiliated =
      true;
  out.push_back({"simple-filter: group dynamic data", "application/simple-filter+xml",
                 mcx::group_dynamic_data_filter_xml(dynamic, mcx::Service::mcptt)});
  mcx::GroupDynamicDataFilter all;
  all.group = group;
  out.push_back({"simple-filter: all group dynamic data", "application/simple-filter+xml",
                 mcx::group_dynamic_data_filter_xml(all, mcx::Service::mcptt)});

  // RFC 4826: the targets of ad hoc group calls and alerts, private call services, location requests and
  // configurations, functional alias bindings, and an ad hoc call's participant changes (RFC 5366 "method").
  out.push_back({"resource-lists: targets", mcx::resource_lists_mime, mcx::resource_list_xml({bob, carol})});
  out.push_back({"resource-lists: ad hoc participant changes", mcx::resource_lists_mime,
                 mcx::resource_list_xml({bob + ";method=INVITE", carol + ";method=BYE"})});
  // TS 24.379 clause 17.2.2.2.1 steps 7 b) and 9 b) (src/client/core/adhoc_refer.hpp): the resource list of the ad hoc
  // group call REFER over the pre-established session, each entry's uri with its two Accept-Contact header fields.
  out.push_back({"resource-lists: ad hoc group call REFER over the pre-established session (17.2.2.2.1 7))",
                 mcx::resource_lists_mime,
                 mcx::refer_resource_list_part(std::vector<mcx::ReferEntry>{{bob, mcx::refer_accept_contacts(), {}},
                                                                            {carol, mcx::refer_accept_contacts(), {}}},
                                               "rl@mcx", "mcx-entry")
                     .body});

  // RFC 4354 with TS 24.379 clause 7.4.1.2.2 (mcptt/service.cpp mcptt_poc_settings).
  out.push_back({"poc-settings: automatic answer", "application/poc-settings+xml",
                 mcx::poc_settings_xml(client_id, 0, false, true)});
  out.push_back({"poc-settings: manual answer", "application/poc-settings+xml",
                 mcx::poc_settings_xml(client_id, 3, true, false)});

  // TS 24.379 annex F.7 (mcptt/regroup.cpp): a group regroup and a user regroup.
  out.push_back({"regroup: group regroup", mcx::regroup_mime,
                 mcx::regroup_xml({"create", "sip:tg-1@mcx.test", "sip:pre-1@mcx.test", {group, group2}, {}})});
  out.push_back({"regroup: user regroup", mcx::regroup_mime,
                 mcx::regroup_xml({"create", "sip:tg-2@mcx.test", "sip:pre-2@mcx.test", {}, {bob, carol}})});
  return out;
}

//------------------------------------------------------------------------------
// Helper: an MCVideo information body as the MCVideo client builds it (service_info_xml with the MCVideo profile).
Body vinfo(const std::string &what, const mcx::McpttInfo &value) {
  return {"mcvideo-info: " + what, mcx::mcvideo_service.info_mime, mcx::service_info_xml(value, mcx::mcvideo_service)};
}

//------------------------------------------------------------------------------
// TS 24.281 annexes F.1, F.3, F.4 and F.6: every XML body the MCVideo client (src/client/mcvideo) sends, with the
// values its procedures set. The shared bodies (PIDF, resource-lists, simple-filter, poc-settings) are those above.
std::vector<Body> mcvideo_bodies() {
  using mcx::McpttInfo;
  namespace location = mcx::location;
  std::vector<Body> out;
  McpttInfo base;
  base.client_id = client_id;

  // Service authorisation, affiliation and the group key subscription (mcvideo/service.cpp; TS 24.281 clauses 7.2.1,
  // 8.2.1.2, TS 33.180 clause 5.7), with the gateway usage of a client behind an MCVideo gateway UE (7.2.1 4)).
  McpttInfo authorisation = base;
  authorisation.access_token = token;
  out.push_back(vinfo("service authorisation PUBLISH (7.2.1)", authorisation));
  McpttInfo gateway = authorisation;
  gateway.gateway_usage = true;
  out.push_back(vinfo("service authorisation PUBLISH via a gateway UE (<gw-mcvideo-usage>)", gateway));
  McpttInfo affiliation = authorisation;
  affiliation.request_uri = alice;
  out.push_back(vinfo("affiliation PUBLISH (8.2.1.2)", affiliation));
  McpttInfo key = authorisation;
  key.request_uri = group;
  out.push_back(vinfo("group key SUBSCRIBE", key));

  // Group calls (mcvideo/session.cpp; TS 24.281 clauses 9.2.1.2.1.1, 9.2.2.2.1.1): prearranged, chat, broadcast,
  // emergency with alert, imminent peril, a functional alias.
  McpttInfo call = base;
  call.session_type = "prearranged";
  call.request_uri = group;
  call.functional_alias = alias;
  out.push_back(vinfo("prearranged group call INVITE with functional alias", call));
  McpttInfo chat = call;
  chat.session_type = "chat";
  out.push_back(vinfo("chat group call INVITE", chat));
  McpttInfo broadcast = call;
  broadcast.broadcast = true;
  out.push_back(vinfo("broadcast group call INVITE", broadcast));
  McpttInfo emergency = call;
  emergency.emergency = true;
  emergency.alert = true;
  out.push_back(vinfo("emergency group call INVITE with alert", emergency));
  McpttInfo imminent = chat;
  imminent.imminent_peril = true;
  out.push_back(vinfo("imminent peril chat group call INVITE", imminent));

  // Emergency and imminent peril changes in a call (mcvideo/call.cpp; TS 24.281 clauses 6.2.8.1.14, 6.2.8.3.8),
  // emergency alerts (11.2.1.1, 11.2.1.2) and the imminent peril cancel MESSAGE.
  McpttInfo upgrade = base;
  upgrade.session_type = "prearranged";
  upgrade.request_uri = group;
  upgrade.emergency = true;
  upgrade.alert = false;
  out.push_back(vinfo("emergency upgrade re-INVITE", upgrade));
  McpttInfo cancel = upgrade;
  cancel.emergency = false;
  cancel.originated_by = bob;
  out.push_back(vinfo("emergency cancel re-INVITE of another user's alert (6.2.8.1.14 3))", cancel));
  McpttInfo private_emergency = base;
  private_emergency.session_type = "private";
  private_emergency.emergency = true;
  private_emergency.alert = true;
  out.push_back(vinfo("private emergency upgrade re-INVITE", private_emergency));
  McpttInfo alert = base;
  alert.request_uri = group;
  alert.alert = true;
  out.push_back(vinfo("emergency alert MESSAGE (11.2.1.1)", alert));
  McpttInfo imminent_cancel = base;
  imminent_cancel.request_uri = group;
  imminent_cancel.imminent_peril = false;
  imminent_cancel.functional_alias = alias;
  out.push_back(vinfo("imminent peril cancel MESSAGE", imminent_cancel));

  // Private calls, to a user or a functional alias, and video pull (mcvideo/call.cpp; TS 24.281 clauses 10.2.2,
  // 9A, video pull 9.2.3).
  McpttInfo private_call = base;
  private_call.session_type = "private";
  private_call.functional_alias = alias;
  out.push_back(vinfo("private call INVITE", private_call));
  McpttInfo to_alias = private_call;
  to_alias.call_to_functional_alias = true;
  to_alias.called_functional_alias = "sip:medic@mcx.test";
  out.push_back(vinfo("private call INVITE to a functional alias", to_alias));
  McpttInfo private_alert = private_call;
  private_alert.emergency = true;
  private_alert.alert = true;
  out.push_back(vinfo("private emergency call INVITE with alert", private_alert));
  McpttInfo pull = base;
  pull.session_type = "private";
  pull.video_pull_url = "sip:camera-1@mcx.test";
  out.push_back(vinfo("video pull INVITE (<video-pull-url>)", pull));

  // Ad hoc group calls and alerts (mcvideo/service.cpp, mcvideo/session.cpp, mcvideo/location.cpp; TS 24.281 clauses
  // 22.2.2.1.1, 22.2.3, 11.2.2): by list, by criteria, with end-to-end security, emergency, imminent peril, the rejoin,
  // the criteria modification.
  McpttInfo adhoc = base;
  adhoc.session_type = "adhoc";
  adhoc.functional_alias = alias;
  adhoc.end_to_end_security = true;
  out.push_back(vinfo("ad hoc group call INVITE with end-to-end security", adhoc));
  McpttInfo adhoc_emergency = adhoc;
  adhoc_emergency.adhoc_emergency = true;
  out.push_back(vinfo("ad hoc group emergency call INVITE", adhoc_emergency));
  McpttInfo adhoc_criteria = base;
  adhoc_criteria.session_type = "adhoc";
  adhoc_criteria.imminent_peril = true;
  adhoc_criteria.participant_criteria = "district-7";
  out.push_back(vinfo("ad hoc group imminent peril call INVITE by criteria", adhoc_criteria));
  McpttInfo rejoin = base;
  rejoin.session_type = "adhoc";
  rejoin.request_uri = group;
  out.push_back(vinfo("ad hoc group call rejoin INVITE", rejoin));
  McpttInfo adhoc_alert = base;
  adhoc_alert.request_uri = group;
  adhoc_alert.adhoc_alert = true;
  adhoc_alert.participant_criteria = "district-7";
  out.push_back(vinfo("ad hoc group emergency alert MESSAGE", adhoc_alert));
  McpttInfo adhoc_alert_change = adhoc_alert;
  adhoc_alert_change.functional_alias = alias;
  adhoc_alert_change.service["req-type"] = "ad-hoc-emergency-alert-participant-criteria-modification";
  out.push_back(vinfo("ad hoc emergency alert participant criteria modification MESSAGE", adhoc_alert_change));
  McpttInfo adhoc_alert_cancel = base;
  adhoc_alert_cancel.request_uri = group;
  adhoc_alert_cancel.adhoc_alert = false;
  out.push_back(vinfo("ad hoc group emergency alert cancel MESSAGE", adhoc_alert_cancel));

  // Ambient viewing (mcvideo/session.cpp; TS 24.281 clause 15.2.1.1 steps 7, 8).
  McpttInfo ambient = base;
  ambient.session_type = "ambient-viewing";
  ambient.ambient_listening_type = "remote-init";
  out.push_back(vinfo("remotely initiated ambient viewing INVITE (<ambient-viewing-type>)", ambient));

  // Functional aliases, group selection, location and multicast (mcvideo/functional_alias.cpp, group_selection.cpp,
  // location.cpp, multicast.cpp).
  McpttInfo determination = base;
  determination.request_uri = alice;
  determination.service["req-type"] = "functional-alias-status-determination";
  out.push_back(vinfo("functional alias status determination SUBSCRIBE", determination));
  McpttInfo user_status = base;
  user_status.request_uri = alias;
  user_status.service["req-type"] = "fa-user-status-determination";
  out.push_back(vinfo("functional alias user status determination SUBSCRIBE", user_status));
  McpttInfo binding = base;
  binding.functional_alias = alias;
  binding.service = {{"request-type", "fa-group-binding-req"}, {"binding-ind", "true"}, {"binding-fa-uri", alias}};
  out.push_back(vinfo("functional alias to group binding MESSAGE", binding));
  McpttInfo unbinding = binding;
  unbinding.service = {{"request-type", "fa-group-binding-req"}, {"binding-ind", "false"}, {"unbinding-fa-uri", alias}};
  out.push_back(vinfo("functional alias to group unbinding MESSAGE", unbinding));
  McpttInfo to_user;
  to_user.request_uri = alice;
  out.push_back(vinfo("location report / MBMS listening status MESSAGE", to_user));
  McpttInfo regroup_info = base;
  out.push_back(vinfo("regroup request MESSAGE (21.2.1.1)", regroup_info));

  // TS 24.281 annex F.3 (mcvideo/location.cpp, location::Service::Mcvideo): a report, a request, a configuration.
  const auto vloc = mcx::mcvideo_service.location_mime;
  location::Report report;
  report.id = "req-1";
  report.emergency = true;
  report.triggers = {"periodic-1"};
  report.location.serving_ecgi = "001010" + std::string(27, '0') + "1";
  report.location.serving_ncgi = "001010" + std::string(35, '0') + "1";
  report.location.coordinate = location::Point::at(48.85, 2.35);
  report.location.timestamp = "2026-12-03T10:00:00Z";
  report.location.functional_alias = alias;
  out.push_back({"mcvideo location-info: report", vloc, location::to_xml(report, location::Service::Mcvideo)});
  location::Request request;
  request.id = "a1b2c3";
  request.refresh = true;
  request.filter = location::Filter{"area-1", true};
  out.push_back({"mcvideo location-info: request", vloc, location::to_xml(request, location::Service::Mcvideo)});
  location::Configuration configuration;
  configuration.non_emergency = location::Requested{};
  configuration.non_emergency->coordinate = true;
  configuration.non_emergency->serving_ecgi = true;
  configuration.non_emergency->minimum_interval = 5;
  location::Trigger periodic;
  periodic.kind = location::Trigger::Kind::Periodic;
  periodic.id = "periodic-1";
  periodic.amount = 30;
  configuration.triggers = {periodic};
  out.push_back({"mcvideo location-info: configuration without an area trigger", vloc,
                 location::to_xml(configuration, location::Service::Mcvideo), {"XSD-4"}});
  location::Trigger enter;
  enter.kind = location::Trigger::Kind::EnterArea;
  enter.id = "area-1";
  enter.area.polygon = {location::Point::at(48.80, 2.30), location::Point::at(48.90, 2.30),
                        location::Point::at(48.90, 2.40)};
  location::Trigger exit = enter;
  exit.kind = location::Trigger::Kind::ExitArea;
  exit.id = "area-2";
  configuration.triggers.push_back(enter);
  configuration.emergency = configuration.non_emergency;
  configuration.emergency_triggers = {exit};
  out.push_back({"mcvideo location-info: configuration with area triggers", vloc,
                 location::to_xml(configuration, location::Service::Mcvideo)});

  // TS 24.281 annex F.4 (core/settings_affiliation.cpp with the MCVideo profile) and annex F.6 (mcvideo/session.cpp
  // mcvideo_regroup_command; clauses 21.2.1.1, 21.3.1.1).
  out.push_back({"mcvideo affiliation-command: affiliate", "application/vnd.3gpp.mcvideo-affiliation-command+xml",
                 mcx::bodies::affiliation_command_xml({group, group2}, {})});
  const auto vregroup = mcx::regroup_mime_of(mcx::mcvideo_service);
  out.push_back({"mcvideo regroup: group regroup", vregroup,
                 mcx::regroup_xml({"create", "sip:tg-1@mcx.test", "sip:pre-1@mcx.test", {group, group2}, {}},
                                  mcx::mcvideo_service)});
  out.push_back({"mcvideo regroup: user regroup", vregroup,
                 mcx::regroup_xml({"create", "sip:tg-2@mcx.test", "sip:pre-2@mcx.test", {}, {bob, carol}},
                                  mcx::mcvideo_service)});
  out.push_back({"mcvideo regroup: removal", vregroup,
                 mcx::regroup_xml({"remove", "sip:tg-1@mcx.test", "sip:pre-1@mcx.test", {}, {}},
                                  mcx::mcvideo_service)});
  return out;
}

//------------------------------------------------------------------------------
// The validator catches the faults this client once had (the shared library's own forms), so a pass means valid.
void check_controls() {
  // TS 24.379 annex F.1.2 and F.1.3 2) a), c): <req-type> and <resp-type> are of contentType. The library writes
  // them so; the bare-text form (that of older peers, and of this library before) is invalid.
  mcx::McpttInfo modify;
  modify.client_id = client_id;
  modify.adhoc_alert = true;
  modify.service["req-type"] = "ad-hoc-emergency-alert-participant-criteria-modification";
  const auto written = mcx::mcptt_info_xml(modify);
  const std::string content_type = "<req-type type=\"Normal\"><mcpttString>ad-hoc-emergency-alert-participant-"
                                   "criteria-modification</mcpttString></req-type>";
  check(written.find(content_type) != std::string::npos,
        "<req-type> is a contentType with type Normal and <mcpttString> (F.1.3 2) a), c))");
  if (const auto at = written.find(content_type); at != std::string::npos) {
    auto bare = written;
    bare.replace(at, content_type.size(),
                 "<req-type>ad-hoc-emergency-alert-participant-criteria-modification</req-type>");
    check(!schema_errors(mcx::mcptt_mime, bare).empty(), "control: a bare-text <req-type> is invalid (F.1.2)");
  }
  mcx::McpttInfo answer;
  answer.service["resp-type"] = "ad-hoc-emergency-alert-participant-criteria-modification";
  const auto response = mcx::mcptt_info_xml(answer);
  check(response.find("<resp-type type=\"Normal\"><mcpttString>") != std::string::npos,
        "<resp-type> is a contentType as well");
  check(schema_errors(mcx::mcptt_mime, response).empty(), "the <resp-type> body is valid");
  check(mcx::service_info_xml(modify, mcx::mcvideo_service).find("<req-type type=\"Normal\"><mcvideoString>") !=
            std::string::npos,
        "MCVideo: <req-type> in <mcvideoString> (TS 24.281 annex F.1.2)");

  // TS 24.379 clause 9A.3.1.2 with RFC 3863 sections 4.1.1 and 4.4: <p-id-fa> follows the <tuple>; before it, the
  // document is invalid.
  mcx::FunctionalAliasRequest request{alice, client_id, "pidfa1", {alias}, false};
  const auto after = mcx::functional_alias_xml(request);
  check(after.find("</tuple><fa:p-id-fa>pidfa1</fa:p-id-fa></presence>") != std::string::npos,
        "<p-id-fa> follows the <tuple>");
  const std::string element = "<fa:p-id-fa>pidfa1</fa:p-id-fa>";
  if (const auto at = after.find(element); at != std::string::npos) {
    auto before = after;
    before.erase(at, element.size());
    before.insert(before.find("<tuple"), element);
    std::set<std::string> defects;
    check(!schema_errors("application/pidf+xml", before, &defects).empty(),
          "control: <p-id-fa> before <tuple> is invalid (RFC 3863 section 4.4)");
  }
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: test_xml_schemas <schemas directory>\n");
    return 2;
  }
  schemas = load_schemas(argv[1]);
  if (schemas == nullptr) return 1;

  check_controls();
  auto bodies = mcptt_info_bodies();
  for (auto &body : other_bodies()) bodies.push_back(std::move(body));
  for (auto &body : mcvideo_bodies()) bodies.push_back(std::move(body));
  std::vector<mcx::xmlsec::SignedBody> signable;
  for (const auto &body : bodies) {
    validate(body);
    signable.push_back({"b" + std::to_string(signable.size()) + "@mcx", body.xml});
  }
  // TS 24.379 clause 6.6.3.3.3 and annex F.6: the signatures of a request's XML bodies (one, and several).
  validate({"mcptt-signed: one signature", "application/vnd.3gpp.mcptt-signed+xml",
            mcx::xmlsec::sign({signable.front()}, csk, "urn:3gpp:ns:mcpttSignedDoc:1.0")});
  validate({"mcptt-signed: four signatures", "application/vnd.3gpp.mcptt-signed+xml",
            mcx::xmlsec::sign({signable.end() - 4, signable.end()}, csk, "urn:3gpp:ns:mcpttSignedDoc:1.0")});
  xmlSchemaFree(schemas);
  fs::remove_all(staged);
  std::printf("%d bodies (%d validations), %d failures\n", static_cast<int>(bodies.size()) + 2, checked, failures);
  return failures == 0 ? 0 : 1;
}
