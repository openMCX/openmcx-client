//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// The recording stand-in for the SipEngine (tests/fake_sip_engine.cpp): what the client under test sent.
//
// Specifications: none cited (test infrastructure).

#pragma once

#include "mcx/sip.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mcx::fake_sip {

// One request (or response, answer, BYE) the client handed to the engine.
struct Sent {
  std::string method, target, dialog, event, content_type, body;
  std::vector<BodyPart> parts;
  std::vector<SipHeader> headers;
  std::optional<MediaDescription> media;
  SipResponse response; // ANSWER, RESPOND
  SipResponseHandler handler;
};

std::vector<Sent> &sent();
// The callbacks the client gave its engine (the last one built).
SipCallbacks &callbacks();
// The last request of that method, or none.
const Sent *last(std::string_view method);
std::size_t count(std::string_view method);
std::string new_dialog();

} // namespace mcx::fake_sip
