//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

// Unit tests of the emergency alert on a group whose group document carries <preconfigured-group-use-only> "true"
// (TS 24.481 clause 7.2.4.2): TS 24.379 clause 12.1.1.1 p1 (MCPTT) and TS 24.281 clause 11.2.1.1 p1 (MCVideo):
//
//   "Upon receiving a request from the MCPTT user to send an MCPTT emergency alert to the indicated MCPTT group shall
//   determine whether the group document contains a <list-service> element that contains a
//   <preconfigured-group-use-only> element. If a <preconfigured-group-use-only> element exists and is set to the value
//   "true", then the MCPTT client:
//     1) should indicate to the MCPTT user that alerts are not allowed on the indicated group; and
//     2) shall skip the remainder of this procedure."
//
// The Client is driven in-process (tests/client_harness.hpp): the user's request, then what was sent and the states
// asserted. The expected outcome is the specification's: nothing sent (the SIP MESSAGE of p3 9) is part of the
// remainder), no state of the remainder set (p3 6) the MCPTT emergency state, p3 7) "MEA 2"), the user told (status and
// event alert_not_allowed). The group document is the one the client keeps per group (preconfigured_use_only_, as the
// call path reads it); the tests set it as a read document would, without HTTP.
//
// Specifications: TS 24.379 V19.7.0, TS 24.281 V19.6.0 (Rel-19).

#include "client_harness.hpp"

namespace {

using harness::check;
using mcx::McpttInfo;

const std::string group = "sip:operations@mcx.test", preconf = "sip:operations-preconf@mcx.test",
                  dedicated = "sip:operations-alert@mcx.test", vgroup = "sip:video-preconf@mcx.test";

//------------------------------------------------------------------------------
// A client signed in and affiliated to its group, idle, with the <preconfigured-group-use-only> of its group as given.
std::unique_ptr<mcx::Client> group_client(bool selected_preconfigured) {
  auto c = harness::client();
  c->authorized_ = c->affiliated_ = c->registered_ = true;
  c->preconfigured_use_only_[group] = selected_preconfigured;
  return c;
}

std::string profile(const std::string &info, const std::string &uri) {
  return "<mcptt-user-profile><MCPTT-group-call><EmergencyAlert><entry entry-info=\"" + info + "\"><uri-entry>" + uri +
         "</uri-entry></entry></EmergencyAlert></MCPTT-group-call></mcptt-user-profile>";
}

// Helper: the user's request; whether it was refused.
template <class F> bool refused(F &&request) {
  try {
    request();
    return false;
  } catch (const std::exception &) {
    return true;
  }
}

bool told(const mcx::Client &c, const std::string &on) {
  return c.status_.contains("alert_not_allowed") && c.status_["alert_not_allowed"].value("group", "") == on &&
         c.status_["alert_not_allowed"].value("reason", "") == "preconfigured-group-use-only";
}

bool untouched(const mcx::Client &c) {
  return !c.emergency_state_ && c.alert_pending_.empty() && !c.own_alert_initiated_ && c.alert_pending_group_.empty();
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.1 p1: the selected group (p3 4)a)ii), no <EmergencyAlert>) is preconfigured-use-only.
void test_alert_on_selected_preconfigured_group() {
  auto c = group_client(true);
  const bool was_refused = refused([&] { c->change_alert(true); });
  check(mcx::fake_sip::count("MESSAGE") == 0,
        "TS 24.379 12.1.1.1 p1 2): preconfigured-group-use-only \"true\": the remainder skipped, no alert MESSAGE sent");
  check(untouched(*c),
        "TS 24.379 12.1.1.1 p1 2): the remainder skipped: no MCPTT emergency state (p3 6)), MEA 1 kept (not p3 7) MEA 2)");
  check(was_refused && told(*c, group),
        "TS 24.379 12.1.1.1 p1 1): the user is told that alerts are not allowed on the indicated group");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.1 p1 with p3 4)a)i)A): the alert's group is the <EmergencyAlert> "DedicatedGroup"; that is
// the indicated group, and its document decides, not the selected group's.
void test_alert_on_dedicated_preconfigured_group() {
  auto c = group_client(false);
  c->profile_body_ = profile("DedicatedGroup", preconf);
  c->preconfigured_use_only_[preconf] = true;
  const bool was_refused = refused([&] { c->change_alert(true); });
  check(mcx::fake_sip::count("MESSAGE") == 0 && untouched(*c),
        "TS 24.379 12.1.1.1 p1 2) (p3 4)a)i)A)): the DedicatedGroup is preconfigured-group-use-only: no alert MESSAGE");
  check(was_refused && told(*c, preconf), "TS 24.379 12.1.1.1 p1 1): the user is told (the dedicated group)");

  // The selected group preconfigured-use-only, the dedicated group not: the alert goes to the dedicated group.
  auto d = group_client(true);
  d->profile_body_ = profile("DedicatedGroup", dedicated);
  d->preconfigured_use_only_[dedicated] = false;
  d->change_alert(true);
  check(mcx::fake_sip::count("MESSAGE") == 1,
        "TS 24.379 12.1.1.1 p1, p3 4)a)i)A): the dedicated group allows alerts: the alert MESSAGE is sent (p3 9))");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.1 p1: <preconfigured-group-use-only> absent or "false": the procedure goes on (p3 9) the
// MESSAGE, p3 7) "MEA 2"). A group document that cannot be read leaves the decision to the server.
void test_alert_on_ordinary_group() {
  auto c = group_client(false);
  c->change_alert(true);
  check(mcx::fake_sip::count("MESSAGE") == 1 && c->alert_pending_ == "start" && c->emergency_state_,
        "TS 24.379 12.1.1.1 p1: not preconfigured-use-only: the alert MESSAGE is sent (p3 9)), MEA 2 (p3 7))");
  check(!c->status_.contains("alert_not_allowed"), "12.1.1.1 p1 1): no indication for an ordinary group");

  auto u = group_client(false);
  u->profile_body_ = profile("DedicatedGroup", dedicated); // no document of the dedicated group read, none readable
  u->change_alert(true);
  check(mcx::fake_sip::count("MESSAGE") == 1, "12.1.1.1 p1: a group document not readable: the alert is sent");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.2 p1: the cancellation is conditioned on the authorisation alone (no
// <preconfigured-group-use-only> step): the user's alert on a group whose document became preconfigured-use-only is
// still cancelled (p2 8)).
void test_cancel_not_conditioned() {
  auto c = group_client(false);
  c->change_alert(true);
  harness::answer_last("MESSAGE", harness::response(200));
  c->preconfigured_use_only_[group] = true; // the group document changed while the alert is active
  c->change_alert(false);
  check(mcx::fake_sip::count("MESSAGE") == 2 && c->alert_pending_ == "cancel",
        "TS 24.379 12.1.1.2 p1, p2 8): the cancellation is sent (no preconfigured-group-use-only condition), MEA 4");
}

//------------------------------------------------------------------------------
// TS 24.379 clause 12.1.1.6 p1 1)a)ii): entry into an emergency alert area "shall initiate the emergency alert
// origination procedure as specified in clause 12.1.1.1", whose p1 then skips it on a preconfigured-use-only group.
void test_alert_area_entry_on_preconfigured_group() {
  auto c = group_client(true);
  McpttInfo info;
  info.emergency_alert_area = true;
  c->area_notice(info);
  check(mcx::fake_sip::count("MESSAGE") == 0 && untouched(*c),
        "TS 24.379 12.1.1.6 p1 1)a)ii) -> 12.1.1.1 p1 2): no alert MESSAGE on a preconfigured-use-only group");
  check(told(*c, group), "TS 24.379 12.1.1.6 -> 12.1.1.1 p1 1): the user is told");
}

//------------------------------------------------------------------------------
// TS 24.281 clause 11.2.1.1 p1 (the MCVideo text of TS 24.379 clause 12.1.1.1 p1): "1) should indicate to the MCVideo
// user that alerts are not allowed on the indicated group; and 2) shall skip the remainder of this procedure". The
// MCVideo client alerts its selected MCVideo group; the profile authorises the alert (clause 6.2.8.1.6, DedicatedGroup
// the group), so that only the group document decides.
void test_mcvideo_alert_on_preconfigured_group() {
  const auto mcvideo_client = [](bool preconfigured) {
    auto c = harness::client([](mcx::Json &cfg) {
      cfg["mcvideo"] = {{"user_id", "sip:alice.mcvideo@mcx.test"},
                        {"service_uri", "sip:mcvideo@mcx.test"},
                        {"group_id", vgroup}};
    });
    c->mcvideo_authorized_ = c->mcvideo_affiliated_ = true;
    c->mcvideo_selected_group_ = vgroup;
    c->mcvideo_profile_ = {
        {"actions", {"allow-activate-emergency-alert", "allow-cancel-emergency-alert"}},
        {"targets", {{"group_emergency_alert", {{"entry_info", "DedicatedGroup"}, {"uri", vgroup}}}}}};
    c->preconfigured_use_only_[vgroup] = preconfigured;
    return c;
  };
  auto c = mcvideo_client(true);
  const bool was_refused = refused([&] { c->mcvideo_alert(true); });
  check(mcx::fake_sip::count("MESSAGE") == 0 && !c->mcvideo_alerting_ && !c->mcvideo_emergency_state_,
        "TS 24.281 11.2.1.1 p1 2): preconfigured-group-use-only \"true\": the remainder skipped, no alert MESSAGE");
  check(was_refused && told(*c, vgroup),
        "TS 24.281 11.2.1.1 p1 1): the user is told that alerts are not allowed on the indicated group");

  auto d = mcvideo_client(false);
  d->mcvideo_alert(true);
  check(mcx::fake_sip::count("MESSAGE") == 1,
        "TS 24.281 11.2.1.1 p1: not preconfigured-use-only: the alert MESSAGE is sent (p3 9))");
  d->preconfigured_use_only_[vgroup] = true; // the group document changed while the alert is active
  d->mcvideo_alert(false);
  check(mcx::fake_sip::count("MESSAGE") == 2,
        "TS 24.281 11.2.1.2: the cancellation has no preconfigured-group-use-only condition: it is sent");
}

} // namespace

int main() {
  test_alert_on_selected_preconfigured_group();
  test_alert_on_dedicated_preconfigured_group();
  test_alert_on_ordinary_group();
  test_cancel_not_conditioned();
  test_alert_area_entry_on_preconfigured_group();
  test_mcvideo_alert_on_preconfigured_group();
  return harness::finish("alert_preconfigured");
}
