//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// The XML MIME bodies the Linux client builds itself rather than through the shared protocol library (openmcx-server
// include/mcx/protocol.hpp), and the XML protection it applies, kept apart from the Client class so that
// tests/test_xml_schemas.cpp can validate them against their schemas (TS 24.379 annex F and the IETF schemas it builds
// on): the affiliation command (affiliation_command_xml, TS 24.379 annex F.4), the simple-filter restricting presence
// notifications to this client (client_filter_xml, TS 24.379 clause 9.3.2.2), and the XML elements and URI attributes
// the client encrypts and the bodies it encrypts (mcptt_xml_profile, mcptt_xml_part, TS 24.379 clause 4.8).
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.281 V19.6.0 (Rel-19), IETF RFC 4661.

#pragma once

#include "mcx/protocol.hpp"
#include "mcx/service.hpp"
#include "mcx/xml_security.hpp"

#include <string>
#include <vector>

namespace mcx::bodies {

//------------------------------------------------------------------------------
// TS 24.379 annex F.4 (TS 24.281 annex F.4): a <command-list> with the groups to affiliate to or de-affiliate from.
inline std::string affiliation_command_xml(const std::vector<std::string> &affiliate,
                                           const std::vector<std::string> &leave) {
  std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<command-list xmlns=\"urn:3gpp:ns:affiliationCommand:1.0\">";
  const auto list = [&xml](const char *name, const std::vector<std::string> &groups) {
    if (groups.empty()) return;
    xml += std::string("<") + name + ">";
    for (const auto &group : groups) xml += "<group>" + xml_escape(group) + "</group>";
    xml += std::string("</") + name + ">";
  };
  list("affiliate", affiliate);
  list("de-affiliate", leave);
  return xml + "</command-list>";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 9.3.2.2 (TS 24.281 clause 8.3.2.2, RFC 4661): the simple-filter restricting presence notifications
// to this client: the "pidf" and the service's presence bindings ("mcpttPI10", "mcvideoPI10"), one <filter> (an id, no
// uri or domain) including this client's tuple (item 7 B: //pidf:presence/pidf:tuple[@id="<client ID>"]).
inline std::string client_filter_xml(const ServiceProfile &service, const std::string &client_id,
                                     const std::string &filter_id) {
  const bool video = service.service == Service::mcvideo;
  return std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<filter-set xmlns=\"urn:ietf:params:xml:ns:simple-filter\"><ns-bindings>"
                     "<ns-binding prefix=\"pidf\" urn=\"urn:ietf:params:xml:ns:pidf\"/>") +
         (video ? "<ns-binding prefix=\"mcvideoPI10\" urn=\"urn:3gpp:ns:mcvideoPresInfo:1.0\"/>"
                : "<ns-binding prefix=\"mcpttPI10\" urn=\"urn:3gpp:ns:mcpttPresInfo:1.0\"/>") +
         "</ns-bindings><filter id=\"" + xml_escape(filter_id) +
         "\"><what><include>//pidf:presence/pidf:tuple[@id=&quot;" + xml_escape(client_id) +
         "&quot;]</include></what></filter></filter-set>";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 4.8: the MCPTT XML MIME bodies that carry sensitive application data to encrypt.
inline bool mcptt_xml_part(const std::string &type) {
  return type == mcptt_mime || type == resource_lists_mime || type == "application/pidf+xml" ||
         type == mcptt_location_mime || type == "application/conference-info+xml";
}

//------------------------------------------------------------------------------
// TS 24.379 clause 4.8 and clause 6.6.2.3.3: the XML elements and the URI attributes that are encrypted.
inline const xmlsec::Profile &mcptt_xml_profile() {
  static const xmlsec::Profile profile{{"mcptt-access-token",
                                        "mcptt-request-uri",
                                        "mcptt-calling-user-id",
                                        "mcptt-called-party-id",
                                        "mcptt-calling-group-id",
                                        "mcptt-client-id",
                                        "originated-by",
                                        "associated-group-id",
                                        "location-of-functional-alias-URI",
                                        "emergency-ind",
                                        "alert-ind",
                                        "imminentperil-ind",
                                        "CurrentServingEcgi",
                                        "NeighbouringEcgi",
                                        "MbmsSaId",
                                        "MbsfnArea",
                                        "CL_5GMbsfsaArea",
                                        "CurrentServingNcgi",
                                        "CL_NeighbouringNcgi",
                                        "CL_BearingAndSpeed",
                                        "longitude",
                                        "latitude",
                                        "altitude",
                                        "horizontalaccuracy",
                                        "verticalaccuracy"},
                                       {{"entry", "uri"},
                                        {"presence", "entity"},
                                        {"affiliation", "group"},
                                        {"functionalAlias", "functionalAliasID"},
                                        {"user", "entity"}}};
  return profile;
}

} // namespace mcx::bodies
