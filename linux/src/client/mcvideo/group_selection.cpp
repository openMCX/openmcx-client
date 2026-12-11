//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// MCVideo functional alias to group binding (TS 24.281 clause 20.4) and the user's own selection of a group; the remote
// change of a user's selected group (TS 24.281 clause 9.2.4) is shared with MCPTT (core/group_selection.cpp). Member
// functions of Client (declared in client.hpp).
//
// Specifications: TS 24.281 V19.6.0 (Rel-19), TS 24.484 V19.6.0 (Rel-19).

#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// mcvideo-group <group> [affiliate]: the user selects the group the client uses for group calls (TS 24.281 clause
// 9.2.1.2.1.1 with no group named) and emergency alerts (clauses 11.2.1.1, 11.2.1.2, and the
// "UseCurrentlySelectedGroup" target of clause 6.2.8.1.6 2) b)). TS 24.281 has no procedure for it: the selected group
// is the client's own (only its remote change, clause 9.2.4.2.2, is signalled), so the selection sends nothing and
// leaves the affiliation as it is: the groups the user is interested in (clause 8.2.1.2 p4 5) c)) stay the same, the
// group selected before among them when it was, the group selected now only when it already was. With affiliate, a
// group the client is not affiliated to is then affiliated by the procedure of clause 8.2.1.2 (the user indicates
// interest in it).
void Client::mcvideo_select_group(const std::string &group, bool affiliate) {
  if (group.empty()) throw std::runtime_error("mcvideo-group <group> [affiliate]");
  std::set<std::string> interested(mcvideo_extra_groups_.begin(), mcvideo_extra_groups_.end());
  if (mcvideo_desired_affiliation_ && !mcvideo_left_selected_) interested.insert(mcvideo_group());
  const auto previous = mcvideo_group();
  mcvideo_selected_group_ = group;
  mcvideo_extra_groups_ = interested;
  mcvideo_extra_groups_.erase(group);
  // The selected group is in the PUBLISH while wanted and not left: wanted when the user was interested in it.
  mcvideo_desired_affiliation_ = interested.contains(group);
  mcvideo_left_selected_ = false;
  mcvideo_affiliated_ = mcvideo_groups_.contains(group);
  status_["mcvideo_selected_group"] = group;
  event("mcvideo_group_selected", {{"group", group}, {"previous", previous}, {"affiliated", mcvideo_affiliated_}});
  if (affiliate && !mcvideo_groups_.contains(group) && !interested.contains(group)) mcvideo_affiliate(true, group);
}

//------------------------------------------------------------------------------
// TS 24.281 clauses 20.4.2.1.2 (binding) and 20.4.2.1.3 (unbinding): the MCVideo client sends a SIP MESSAGE with
// <request-type> "fa-group-binding-req", the <binding-ind> and the functional alias, and the groups in a
// resource-lists body. Clauses 20.4.2.1.2 p1 and 20.4.2.1.3 p1: with the <allow-functional-alias-binding-with-group>
// element of the <ruleset> absent or "false", "the MCVideo client shall inform the MCVideo user and shall exit this
// procedure" (nothing sent; the indication is mcvideo_not_authorised, as for the other rights).
void Client::mcvideo_alias_binding(bool bind, const std::string &alias, const std::vector<std::string> &groups) {
  if (!mcvideo_authorized_) throw std::runtime_error("functional alias binding requires MCVideo service authorisation");
  if (alias.empty() || groups.empty()) throw std::runtime_error("mcvideo-fa-bind|unbind <alias> <group>[,<group>...]");
  require_mcvideo_profile("allow-functional-alias-binding-with-group",
                          bind ? "functional alias binding" : "functional alias unbinding");
  if (bind && !mcvideo_aliases_.contains(alias))
    throw std::runtime_error("a functional alias must be activated to be bound");
  McpttInfo info;
  info.client_id = client_id();
  info.functional_alias = mcvideo_presented_alias();
  info.service["request-type"] = "fa-group-binding-req";
  info.service["binding-ind"] = bind ? "true" : "false";
  info.service[bind ? "binding-fa-uri" : "unbinding-fa-uri"] = alias;
  const std::vector<BodyPart> parts{{mcvideo_service.info_mime, service_info_xml(info, mcvideo_service)},
                                    {resource_lists_mime, resource_list_xml(groups)}};
  const auto boundary = "mcx-" + random_id();
  const auto action = bind ? "bind" : "unbind";
  mcvideo_binding_result_ = {{"action", action}, {"alias", alias}, {"groups", groups},
                             {"status", 0},      {"warning", ""},  {"request", ++mcvideo_binding_requests_}};
  sip_.request("MESSAGE", mcvideo_service_uri(), "multipart/mixed; boundary=" + boundary,
               multipart_body(parts, boundary), mcvideo_call_headers(), [this](const SipResponse &response) {
                 if (response.status_code < 200) return;
                 mcvideo_binding_result_["status"] = response.status_code;
                 mcvideo_binding_result_["warning"] = std::string(get_header(response.headers, "Warning"));
                 event("mcvideo_functional_alias_binding_result", mcvideo_binding_result_);
               });
  event("mcvideo_functional_alias_binding_requested", {{"action", action}, {"alias", alias}, {"groups", groups}});
}

} // namespace mcx
