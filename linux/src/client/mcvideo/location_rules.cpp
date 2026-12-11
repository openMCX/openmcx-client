//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// MCVideo rules based affiliation: the affiliation rules of the MCVideo user profile (TS 24.281 clause 8.2.1.7.2) with
// the suppression of a manual de-affiliation a rule holds (clause 8.2.1.2), evaluated when a functional alias is
// activated or deactivated (clause 20.2.1.3) and, for the rules' location criteria, when the position changes; and the
// group documents' geographic areas (clause 8.2.1.7.3). Member functions of Client (declared in client.hpp).
//
// TS 24.281 clause 8.2.1.7.2 names functional alias based criteria only; the profile's rules also carry a
// <ListOfLocationCriteria> (TS 24.484 clause 9.3.2.7, "upon a change in geographical area or a change in functional
// alias activation status ... to evaluate the rules"), evaluated here as the MCData client does (TS 24.282 clause
// 8.2.6.2): entering an <EnterSpecificArea> or leaving an <ExitSpecificArea> meets the location criterion.
//
// Specifications: TS 24.281 V19.6.0, TS 24.484 V19.6.0, TS 24.481 V19.3.0 (Rel-19).

#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// TS 24.484 clause 9.3.2.1 item 9 b vi: the affiliation rules of the <MCVideoGroupInfo> elements of the MCVideo user
// profile read, with the manual de-affiliation locks (the functional aliases' location criteria are read with the
// profile, core/client.cpp). The areas are evaluated from the next position: the first one only sets where the client
// is. A profile that cannot be read for them leaves none.
void Client::take_mcvideo_profile_rules(const std::string &profile) {
  try {
    mcvideo_location_rules_ = parse_mcvideo_profile_rules(profile);
  } catch (const std::exception &error) {
    mcvideo_location_rules_ = {};
    event("profile_warning", {{"reason", std::string("MCVideo affiliation rules: ") + error.what()}});
  }
  mcvideo_location_rules_.functional_aliases.clear();
  mcvideo_rule_area_inside_.clear();
  mcvideo_group_areas_.clear();
  Json rules = Json::array();
  for (const auto &rule : mcvideo_location_rules_.affiliation_rules)
    rules.push_back({{"group", rule.group},
                     {"affiliate", rule.affiliate},
                     {"enter_areas", rule.location.enter.size()},
                     {"exit_areas", rule.location.exit.size()},
                     {"speed_or_heading_areas", rule.location.constrained},
                     {"aliases", rule.aliases}});
  status_["mcvideo_location_rules"] = {
      {"affiliation_rules", rules},
      {"manual_deaffiliation_locked", mcvideo_location_rules_.manual_deaffiliation_locked}};
}

//------------------------------------------------------------------------------
// Helper: whether the position (lat, lon) crossed into (entry) or out of (!entry) one of `areas` since the last
// position; where the client now is, for each area, is kept under `key`. With no last position nothing is crossed.
bool Client::mcvideo_rule_area_crossed(const std::string &key, const std::vector<location::Area> &areas, bool entry,
                                       double lat, double lon) {
  bool crossed = false;
  for (std::size_t index = 0; index < areas.size(); ++index) {
    const auto slot = key + "|" + std::to_string(index);
    const bool inside = location::inside(areas[index], lat, lon);
    const auto previous = mcvideo_rule_area_inside_.find(slot);
    if (previous != mcvideo_rule_area_inside_.end() && previous->second != inside && inside == entry) crossed = true;
    mcvideo_rule_area_inside_[slot] = inside;
  }
  return crossed;
}

//------------------------------------------------------------------------------
// Helper: whether the functional alias criterion of a rule is met: no alias listed, or one of them active for this
// user (the last per-user NOTIFY, or the accepted PUBLISH without a status subscription).
bool Client::mcvideo_rule_aliases_met(const McpttAffiliationRule &rule) const {
  return rule.aliases.empty() || std::any_of(rule.aliases.begin(), rule.aliases.end(),
                                             [&](const auto &alias) { return mcvideo_aliases_.contains(alias); });
}

//------------------------------------------------------------------------------
// The position changed: the location criteria of the rules (a rule whose location criterion the position meets, an
// area entered or left, is fulfilled when its functional alias criterion is met too), then the group documents'
// geographic areas (TS 24.281 clause 8.2.1.7.3).
void Client::mcvideo_location_rules(const location::Point &position) {
  if (!mcvideo_enabled()) return;
  mcvideo_last_position_ = position;
  const double lat = position.lat(), lon = position.lon();
  std::map<std::string, std::pair<bool, bool>> fulfilled; // group -> (affiliate, de-affiliate)
  for (std::size_t index = 0; index < mcvideo_location_rules_.affiliation_rules.size(); ++index) {
    const auto &rule = mcvideo_location_rules_.affiliation_rules[index];
    const auto key = "rule|" + std::to_string(index);
    const bool crossed = mcvideo_rule_area_crossed(key + "|enter", rule.location.enter, true, lat, lon) |
                         mcvideo_rule_area_crossed(key + "|exit", rule.location.exit, false, lat, lon);
    if (crossed && mcvideo_rule_aliases_met(rule))
      (rule.affiliate ? fulfilled[rule.group].first : fulfilled[rule.group].second) = true;
  }
  mcvideo_apply_affiliation_rules(fulfilled, "location");
  mcvideo_group_areas();
}

//------------------------------------------------------------------------------
// TS 24.281 clause 20.2.1.3: "If the MCVideo client detected a functional alias activation or deactivation, it shall
// perform the procedure specified in clause 8.2.1.7"; clause 8.2.1.7.2: "These rules are evaluated whenever a
// functional alias is activated or deactivated ... A rule is fulfilled if any of the functional alias based criteria
// are met". A rule is evaluated when one of the aliases of its <ListOfActiveFunctionalAliasCriteria> changed (TS 24.484
// clause 9.3.2.7: "the functional alias whose activation or deactivation triggers evaluation of the rules"); its
// criterion is met while one of them is active, and its location criterion, when it has one, at the last position
// (inside an area of <EnterSpecificArea>, outside one of <ExitSpecificArea>; one whose areas all carry a speed or a
// heading is never met).
void Client::mcvideo_rules_aliases_changed(const std::set<std::string> &before) {
  std::map<std::string, std::pair<bool, bool>> fulfilled;
  for (const auto &rule : mcvideo_location_rules_.affiliation_rules) {
    if (rule.aliases.empty()) continue;
    const bool changed = std::any_of(rule.aliases.begin(), rule.aliases.end(), [&](const auto &alias) {
      return mcvideo_aliases_.contains(alias) != before.contains(alias);
    });
    if (!changed || !mcvideo_rule_aliases_met(rule)) continue;
    bool location_met = rule.location.empty() && rule.location.constrained == 0;
    if (!location_met && mcvideo_last_position_) {
      const double lat = mcvideo_last_position_->lat(), lon = mcvideo_last_position_->lon();
      location_met = std::any_of(rule.location.enter.begin(), rule.location.enter.end(),
                                 [&](const auto &area) { return location::inside(area, lat, lon); }) ||
                     std::any_of(rule.location.exit.begin(), rule.location.exit.end(),
                                 [&](const auto &area) { return !location::inside(area, lat, lon); });
    }
    if (location_met) (rule.affiliate ? fulfilled[rule.group].first : fulfilled[rule.group].second) = true;
  }
  mcvideo_apply_affiliation_rules(fulfilled, "functional alias");
}

//------------------------------------------------------------------------------
// Helper: the functional aliases active for this user changed from `before` (a NOTIFY of clause 20.2.1.3, or the
// accepted PUBLISH of clause 20.2.1.2 without a status subscription): the rules evaluated once the change is applied.
void Client::mcvideo_aliases_changed(const std::set<std::string> &before) {
  if (before == mcvideo_aliases_ || mcvideo_location_rules_.affiliation_rules.empty()) return;
  event("mcvideo_functional_alias_change_detected",
        {{"before", Json(before)}, {"active", Json(mcvideo_aliases_)}});
  schedule([this, before] { mcvideo_rules_aliases_changed(before); });
}

//------------------------------------------------------------------------------
// Helper: TS 24.281 clause 8.2.1.7.2: "If, any defined rule is fulfilled, the MCVideo client shall initiate the
// affiliation status change procedure as specified in clause 8.2.1.2": one PUBLISH (clause 8.2.1.2 5) c): all the
// groups of interest) affiliating to the groups an affiliation rule fulfilled names (where clause 8.2.1.7.3 allows it)
// and de-affiliating from those a de-affiliation rule names (both at once for one group: nothing).
void Client::mcvideo_apply_affiliation_rules(const std::map<std::string, std::pair<bool, bool>> &fulfilled,
                                             const char *trigger) {
  if (!mcvideo_authorized_) return;
  std::vector<std::string> joins, leaves;
  for (const auto &[group, wanted] : fulfilled) {
    const auto [join, leave] = wanted;
    if (join == leave) continue;
    event("mcvideo_affiliation_rule_fulfilled", {{"group", group}, {"affiliate", join}, {"trigger", trigger}});
    if (join && !mcvideo_affiliation_allowed_here(group)) {
      event("mcvideo_affiliation_rule_refused", {{"group", group}, {"reason", "outside the group's geographic area"}});
      continue;
    }
    (join ? joins : leaves).push_back(group);
  }
  if (joins.empty() && leaves.empty()) return;
  try {
    const bool sent = mcvideo_change_affiliation(joins, leaves);
    for (const auto &group : leaves) mcvideo_rule_affiliated_groups_.erase(group);
    if (sent) mcvideo_rule_affiliated_groups_.insert(joins.begin(), joins.end());
  } catch (const std::exception &error) {
    event("mcvideo_affiliation_rule_failed", {{"reason", error.what()}});
  }
  status_["mcvideo_rule_affiliated_groups"] = mcvideo_rule_affiliated_groups_;
}

//------------------------------------------------------------------------------
// Helper: TS 24.281 clause 8.2.1.7.3 at the last position: whether the client may be affiliated to the group: not when
// its document has a <permitted-geographic-area> the client is outside of ("is allowed to affiliate" only within it),
// nor a <mandatory-geographic-area> it is outside of (it "shall de-affiliate" there). Without a position or a document
// read, allowed.
bool Client::mcvideo_affiliation_allowed_here(const std::string &group) const {
  const auto found = mcvideo_group_areas_.find(group);
  if (found == mcvideo_group_areas_.end() || !mcvideo_last_position_) return true;
  const double lat = mcvideo_last_position_->lat(), lon = mcvideo_last_position_->lon();
  const auto within = [&](const std::vector<location::Area> &areas) {
    return areas.empty() ||
           std::any_of(areas.begin(), areas.end(), [&](const auto &area) { return location::inside(area, lat, lon); });
  };
  return within(found->second.permitted) && within(found->second.mandatory);
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.7.3: "If the <mandatory-geographic-area> element of the <list-service> element of an MCS
// group document is present and the MCVideo client is not within the area specified in the
// <mandatory-geographic-area> element the MCVideo client shall de-affiliate from the group": each MCVideo group of
// interest (the selected group while wanted, the other groups affiliated) is checked at the position, its document
// read (TS 24.481 clause 6.3.13.2) the first time. A group left so is affiliated again when the client is back where it
// may be (the user's interest in it stands; the permitted area allows it).
void Client::mcvideo_group_areas() {
  if (!mcvideo_authorized_ || !mcvideo_last_position_) return;
  std::set<std::string> candidates(mcvideo_extra_groups_.begin(), mcvideo_extra_groups_.end());
  if (mcvideo_desired_affiliation_ && !mcvideo_left_selected_ && !mcvideo_group().empty())
    candidates.insert(mcvideo_group());
  candidates.insert(mcvideo_area_left_groups_.begin(), mcvideo_area_left_groups_.end());
  for (const auto &candidate : candidates) {
    if (!mcvideo_group_areas_.contains(candidate)) {
      const auto document = http_.request("GET", groups_xcap() + "/global/byGroupID/" + xcap_segment(candidate), {},
                                          {{"Authorization", bearer()}});
      if (document.status != 200) continue;
      try {
        mcvideo_group_areas_[candidate] = parse_group_geographic_areas(document.body);
      } catch (const std::exception &error) {
        mcvideo_group_areas_[candidate] = {};
        event("group_document_warning",
              {{"group", candidate}, {"reason", std::string("geographic areas: ") + error.what()}});
      }
    }
    const bool allowed = mcvideo_affiliation_allowed_here(candidate);
    try {
      if (!allowed && !mcvideo_area_left_groups_.contains(candidate)) {
        event("mcvideo_group_area_left", {{"group", candidate}});
        mcvideo_change_affiliation({}, {candidate});
        mcvideo_area_left_groups_.insert(candidate);
        mcvideo_rule_affiliated_groups_.erase(candidate);
      } else if (allowed && mcvideo_area_left_groups_.contains(candidate)) {
        event("mcvideo_group_area_entered", {{"group", candidate}});
        mcvideo_area_left_groups_.erase(candidate);
        mcvideo_change_affiliation({candidate}, {});
      }
    } catch (const std::exception &error) {
      event("mcvideo_group_area_affiliation_failed", {{"group", candidate}, {"reason", error.what()}});
    }
  }
  status_["mcvideo_groups_left_for_area"] = mcvideo_area_left_groups_;
}

//------------------------------------------------------------------------------
// TS 24.281 clause 8.2.1.2: "When the MCVideo user indicates that he is no longer interested in one or more MCVideo
// group(s) at the MCVideo client, the MCVideo client shall first check value of the
// <manual-deaffiliation-not-allowed-if-affiliation-rules-are-met> element ... If the affiliation to the group has been
// activated due to a rule being fulfilled and the ... element is present and is set to a value of "true", the MCVideo
// client shall suppress the MCVideo user's request": the user is told (NOTE 1) by the command failing, and no PUBLISH
// is sent.
void Client::mcvideo_check_manual_deaffiliation(const std::vector<std::string> &groups) {
  for (const auto &candidate : groups)
    if (mcvideo_rule_affiliated_groups_.contains(candidate) &&
        mcvideo_location_rules_.manual_deaffiliation_locked.contains(candidate)) {
      event("mcvideo_deaffiliation_suppressed", {{"group", candidate}});
      throw std::runtime_error("de-affiliation from " + candidate +
                               " is not allowed while its affiliation rules are met");
    }
}

} // namespace mcx
