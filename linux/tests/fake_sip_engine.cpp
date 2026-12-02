//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// A recording stand-in for the SipEngine of openmcx-server (include/mcx/sip.hpp), linked into the client unit tests
// in place of the real engine (tests/client_harness.hpp): nothing goes on a network; every request, response and
// dialog operation of the client is recorded in fake_sip::sent(), and a test answers a request by calling its handler
// with the response the cited clause of the specification is about. The client's own code (src/client) is linked
// unchanged.
//
// Specifications: none cited (test infrastructure).

#include "fake_sip_engine.hpp"

namespace mcx {

namespace fake_sip {

std::vector<Sent> &sent() {
  static std::vector<Sent> list;
  return list;
}

SipCallbacks &callbacks() {
  static SipCallbacks current;
  return current;
}

const Sent *last(std::string_view method) {
  auto &list = sent();
  for (auto it = list.rbegin(); it != list.rend(); ++it)
    if (it->method == method) return &*it;
  return nullptr;
}

std::size_t count(std::string_view method) {
  std::size_t n = 0;
  for (const auto &item : sent())
    if (item.method == method) ++n;
  return n;
}

namespace {
unsigned next_dialog = 0;

Sent &record(std::string method, std::string target) {
  auto &list = sent();
  list.push_back({});
  list.back().method = std::move(method);
  list.back().target = std::move(target);
  return list.back();
}
} // namespace

std::string new_dialog() { return "fake-dialog-" + std::to_string(++next_dialog); }

} // namespace fake_sip

struct SipEngine::Impl {
  bool running = false;
};

SipEngine::SipEngine(SipConfig, SipCallbacks callbacks) : impl_(std::make_unique<Impl>()) {
  fake_sip::callbacks() = std::move(callbacks);
}

SipEngine::~SipEngine() noexcept = default;

void SipEngine::start() { impl_->running = true; }
void SipEngine::stop() noexcept { impl_->running = false; }
bool SipEngine::running() const noexcept { return impl_->running; }
void SipEngine::poll(std::chrono::milliseconds) {}
void SipEngine::poll(std::chrono::milliseconds, std::span<const int>) {}
std::size_t SipEngine::subscription_count() const noexcept { return 0; }
void SipEngine::set_body_filters(SipBodyFilter, SipBodyFilter) {}

void SipEngine::register_account(unsigned, SipResponseHandler handler) {
  fake_sip::record("REGISTER", "").handler = std::move(handler);
}

void SipEngine::register_account(unsigned, std::string_view content_type, std::string_view body,
                                 SipResponseHandler handler) {
  auto &sent = fake_sip::record("REGISTER", "");
  sent.content_type = content_type;
  sent.body = body;
  sent.handler = std::move(handler);
}

void SipEngine::unregister_account(SipResponseHandler handler) {
  fake_sip::record("UNREGISTER", "").handler = std::move(handler);
}

void SipEngine::registration_ended() { fake_sip::record("REGISTRATION-ENDED", ""); }

void SipEngine::request(std::string_view method, std::string_view request_uri, std::string_view content_type,
                        std::string_view body, const std::vector<SipHeader> &headers, SipResponseHandler handler) {
  auto &sent = fake_sip::record(std::string(method), std::string(request_uri));
  sent.content_type = content_type;
  sent.body = body;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

void SipEngine::refer(std::string_view request_uri, const std::vector<BodyPart> &parts,
                      const std::vector<SipHeader> &headers, SipResponseHandler handler) {
  auto &sent = fake_sip::record("REFER", std::string(request_uri));
  sent.parts = parts;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

void SipEngine::publish(std::string_view request_uri, std::string_view content_type, std::string_view body,
                        const std::vector<SipHeader> &headers, SipResponseHandler handler) {
  auto &sent = fake_sip::record("PUBLISH", std::string(request_uri));
  sent.content_type = content_type;
  sent.body = body;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

void SipEngine::request_in_dialog(std::string_view dialog_id, std::string_view method, std::string_view type,
                                  std::string_view body, const std::vector<SipHeader> &headers,
                                  SipResponseHandler handler) {
  auto &sent = fake_sip::record(std::string(method), "");
  sent.dialog = dialog_id;
  sent.content_type = type;
  sent.body = body;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

std::string SipEngine::subscribe(std::string_view request_uri, std::string_view event, unsigned,
                                 const std::vector<SipHeader> &headers, SipResponseHandler handler,
                                 std::string_view content_type, std::string_view body) {
  auto &sent = fake_sip::record("SUBSCRIBE", std::string(request_uri));
  sent.event = event;
  sent.headers = headers;
  sent.content_type = content_type;
  sent.body = body;
  sent.handler = std::move(handler);
  sent.dialog = fake_sip::new_dialog();
  return sent.dialog;
}

void SipEngine::notify(std::string_view dialog_id, std::string_view event, std::string_view, std::string_view content_type,
                       std::string_view body, const std::vector<SipHeader> &headers, SipResponseHandler handler) {
  auto &sent = fake_sip::record("NOTIFY", "");
  sent.dialog = dialog_id;
  sent.event = event;
  sent.content_type = content_type;
  sent.body = body;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

std::string SipEngine::invite(std::string_view request_uri, const MediaDescription &local_media,
                              const std::vector<BodyPart> &application_parts, SipResponseHandler handler,
                              const std::vector<SipHeader> &headers) {
  auto &sent = fake_sip::record("INVITE", std::string(request_uri));
  sent.media = local_media;
  sent.parts = application_parts;
  sent.headers = headers;
  sent.handler = std::move(handler);
  sent.dialog = fake_sip::new_dialog();
  return sent.dialog;
}

std::string SipEngine::invite_sdp(std::string_view request_uri, std::string_view sdp,
                                  const std::vector<BodyPart> &application_parts, SipResponseHandler handler,
                                  const std::vector<SipHeader> &headers) {
  auto &sent = fake_sip::record("INVITE", std::string(request_uri));
  sent.body = sdp;
  sent.parts = application_parts;
  sent.headers = headers;
  sent.handler = std::move(handler);
  sent.dialog = fake_sip::new_dialog();
  return sent.dialog;
}

void SipEngine::answer(std::string_view dialog_id, const SipResponse &response) {
  auto &sent = fake_sip::record("ANSWER", "");
  sent.dialog = dialog_id;
  sent.response = response;
}

void SipEngine::reinvite(std::string_view dialog_id, const MediaDescription &media, const std::vector<BodyPart> &parts,
                         SipResponseHandler handler, const std::vector<SipHeader> &headers) {
  auto &sent = fake_sip::record("re-INVITE", "");
  sent.dialog = dialog_id;
  sent.media = media;
  sent.parts = parts;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

void SipEngine::update(std::string_view dialog_id, const MediaDescription &media, SipResponseHandler handler,
                       const std::vector<SipHeader> &headers) {
  auto &sent = fake_sip::record("UPDATE", "");
  sent.dialog = dialog_id;
  sent.media = media;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

void SipEngine::reinvite_sdp(std::string_view dialog_id, std::string_view sdp, const std::vector<BodyPart> &parts,
                             SipResponseHandler handler, const std::vector<SipHeader> &headers) {
  auto &sent = fake_sip::record("re-INVITE", "");
  sent.dialog = dialog_id;
  sent.body = sdp;
  sent.parts = parts;
  sent.headers = headers;
  sent.handler = std::move(handler);
}

void SipEngine::respond(std::string_view transaction_id, const SipResponse &response) {
  auto &sent = fake_sip::record("RESPOND", "");
  sent.dialog = transaction_id;
  sent.response = response;
}

std::string SipEngine::contact_target() const { return "sip:fake@127.0.0.1:5060"; }

std::optional<DialogIdentifiers> SipEngine::dialog_identifiers(std::string_view dialog_id) const {
  return DialogIdentifiers{std::string(dialog_id), "local-tag", "remote-tag"};
}

std::optional<SipSecurityStatus> SipEngine::security_status() const { return std::nullopt; }

void SipEngine::bye(std::string_view dialog_id, SipResponseHandler handler, const std::vector<SipHeader> &headers,
                    const std::vector<BodyPart> &parts) {
  auto &sent = fake_sip::record("BYE", "");
  sent.dialog = dialog_id;
  sent.headers = headers;
  sent.parts = parts;
  sent.handler = std::move(handler);
}

} // namespace mcx
