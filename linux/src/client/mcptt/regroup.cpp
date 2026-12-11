//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Group and user regroup using a preconfigured group: the MCPTT client's requests and the notices it receives.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19).

#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// TS 24.379 clause 16.2.1.3 and clause 16.2.1.4: the MCPTT client receives the notice of creation or removal of a
// regroup using a preconfigured group and stores or forgets it.
void Client::regroup_notified(const Regroup &regroup) {
  // TS 24.379 clause 16.2.1.3 step 3: a notice naming users is a user regroup (clause 16.3.1.3), and
  // step 4: the client is affiliated with the regroup either way.
  if (regroup.action == "create") {
    // The count records repeated notices, such as the copy of TS 24.379 clause 10.1.2.4.1 step
    // 4c-ii sent when a call is attempted on a constituent group.
    const auto seen =
        regroups_.contains(regroup.regroup_uri) ? regroups_.at(regroup.regroup_uri).value("notifications", 0u) : 0u;
    // The regroup's in-progress emergency state known so far (clause 16.2.1.2 1)) stays with a repeated notice.
    const bool emergency =
        regroups_.contains(regroup.regroup_uri) && regroups_.at(regroup.regroup_uri).value("emergency", false);
    regroups_[regroup.regroup_uri] = {{"preconfigured", regroup.preconfigured_group},
                                      {"groups", regroup.groups},
                                      {"users", regroup.users},
                                      {"notifications", seen + 1},
                                      {"emergency", emergency}};
  } else {
    regroups_.erase(regroup.regroup_uri);
  }
  status_["regroups"] = regroups_;
  // TS 33.180 clauses 7.3.11 and 7.3.12: the GMK of the regroup's preconfigured group is obtained for its calls.
  update_key_subscriptions();
  event("regroup_notification", {{"regroup", regroup.regroup_uri},
                                 {"action", regroup.action},
                                 {"groups", regroup.groups},
                                 {"users", regroup.users}});
}

//------------------------------------------------------------------------------
// TS 24.379 clause 16.2.1.1, clause 16.3.1.1 and clause 16.2.1.2: ask this user's participating function to
// create a group or user regroup using a preconfigured group, or to remove one (SIP MESSAGE).
void Client::regroup_command(const std::string &action, const std::string &tgi, const std::string &preconfigured,
                             const std::vector<std::string> &groups, const std::vector<std::string> &users) {
  // TS 24.379 clause 16.2.1.2 1) (clause 16.3.1.2 for a user regroup): "if the MCPTT client can determine that the
  // in-progress emergency state of the regroup is set to a value of "true": a) should notify the user, and shall not
  // proceed with the remaining steps": the regroup's emergency state as last learned (its calls, their re-INVITEs and
  // INFOs, the notices of the group, update_priority), or the live state of the regroup selected or in a call.
  if (action == "remove") {
    const bool known = regroups_.contains(tgi) && regroups_.at(tgi).value("emergency", false);
    const bool live = active_group() == tgi && emergency_ && !selected_priority_;
    if (known || live) {
      status_["regroup_result"] = {{"action", action}, {"regroup", tgi}, {"status", 0}, {"warning", ""},
                                   {"refused", "in-progress emergency state"}};
      event("regroup_remove_refused", {{"regroup", tgi}, {"reason", "in-progress emergency state"}});
      throw std::runtime_error("the regroup " + tgi + " is in the in-progress emergency state: not removed");
    }
  }
  Regroup regroup;
  regroup.action = action;
  regroup.regroup_uri = tgi;
  regroup.preconfigured_group = preconfigured;
  regroup.groups = groups;
  regroup.users = users;
  McpttInfo info;
  info.client_id = client_id();
  // TS 24.379 clauses 16.2.1.1 6) c) and 16.3.1.1 (the request to create a regroup): the application priority the user
  // requested.
  if (action == "create") request_app_priority(info);
  // TS 24.379 clauses 16.2.1.1 6) b), 16.3.1.1 6) b) and 16.2.1.2 8) b): the active functional alias the user uses.
  info.functional_alias = functional_alias_;
  const std::vector<BodyPart> parts{{mcptt_mime, mcptt_info_xml(info)}, {regroup_mime, regroup_xml(regroup)}};
  const auto boundary = "mcx-" + random_id();
  regroup_result_ = {{"action", action}, {"regroup", tgi}, {"status", 0}, {"warning", ""}};
  status_["regroup_result"] = regroup_result_;
  sip_.request("MESSAGE", service(), "multipart/mixed; boundary=" + boundary, multipart_body(parts, boundary),
               {{"Accept-Contact", "*;+g.3gpp.mcptt;require;explicit"},
                {"Accept-Contact", "*;+g.3gpp.icsi-ref=\"" + url_encode(mcptt_icsi) + "\";require;explicit"},
                {"P-Preferred-Service", mcptt_icsi}},
               [this, action, tgi](const SipResponse &response) {
                 if (response.status_code < 200) return;
                 regroup_result_ = {{"action", action},
                                    {"regroup", tgi},
                                    {"status", response.status_code},
                                    {"warning", std::string(get_header(response.headers, "Warning"))}};
                 status_["regroup_result"] = regroup_result_;
                 event("regroup_result", regroup_result_);
               });
}

} // namespace mcx
