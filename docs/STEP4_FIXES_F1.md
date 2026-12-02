# Step 4 fixes, agent F1: group, emergency, alert, ad hoc, pre-established and affiliation faults

Client branch `step4-fix-group` from main a365184. The faults come from the real-server runs of step 4 (suite
results/mcptt-real-grp-20261201, mcptt-real-priv-20261201) and from the client unit tests kept as
`harness::client_fault` (docs/STEP4_UNIT_TESTS.md). Each fix follows TS 24.379 V19.7.0. Fix commits: dfee5e7 (faults 1-4, 6-13), 8b024d1 (fault 5).

Tests: ctest in openmcx-dev:0.5 against server snapshot 5f50cfa, 12 of 12 pass. Every F1 `client_fault` check in
test_emergency_states.cpp, test_group_states.cpp and test_rest_states.cpp is now a normal check. The 6 private call
`client_fault` checks in test_private_states.cpp belong to agent F2 and are still skipped.

| # | fault | spec item | test | result |
|---|---|---|---|---|
| 1 | no `<functional-alias-URI>` with an alias in use | 12.1.1.1 4)d), 12.1.1.2 4)d), 16.2.1.1 6)b), 16.2.1.2 8)b), 16.3.1.1 6)b), 12.1A.1.1 4)d), 12.1A.1.2 4)d) | emergency_states test_emergency_alert_alias_and_target; group_states test_regroup_removal_and_alias, test_adhoc_alert_alias | fixed |
| 2 | no combined emergency and own-alert cancel for group calls | 6.2.8.1.3 (third case) 1), 2)a)-c), 4); 10.1.1.2.1.4 2) and its 2xx 4), 4xx 2), 3); 12.1.1.5 6), 8) and its receipt 3) | emergency_states test_combined_emergency_alert_cancel | fixed: new CLI form `emergency off alert` for a group, in a call (re-INVITE) or outside one (MESSAGE) |
| 3 | regroup removal sent in the in-progress emergency state | 16.2.1.2 1)a) | group_states test_regroup_removal_and_alias | fixed: refused locally, user told (event regroup_remove_refused) |
| 4 | alert not sent to the EmergencyAlert DedicatedGroup | 12.1.1.1 4)a)i)A), B), ii) | emergency_states test_emergency_alert_alias_and_target | fixed: the dedicated group is the target (and the group checked by 6.2.8.1.6); its cancel and receipt name it |
| 5 | REFER refused locally "invalid conference URI" (chat group call with an implicit floor request; local ambient listening) | 10.1.2.2.2.1 2), 3)c)i)-iii), 12) (also 10.1.1.2.2.1, 11.1.1.2.2.1 8), 11.1.6.2.2.1) | group_states test_pre_session_refer_long_entry | fixed in the client (shared path pre_session_refer_call); see below |
| 6 | manual de-affiliation / alias deactivation while a rule locks them | 9.2.1.2 p3, 9A.2.1.2 p3 | rest_states test_manual_locks | 9.2.1.2: was already in place for `deaffiliate`, now also covers `monitor`; 9A.2.1.2: fixed (it was missing) |
| 7 | warning 149: MEA must stay 2 | 6.2.8.1.4 1)b); 6.2.8.1.13 2)a) | emergency_states test_emergency_alert_info_pending | fixed |
| 7 | release after the 2xx with warning 149 | 6.2.8.1.17 1)c) | same | not a fault: the check misread the item. 1) applies only in "MEGC 2: emergency-call-requested". After the 2xx the call is in MEGC 3 (6.2.8.1.4 1)c)), and releasing it (3)) changes no MEA state. The check now expects MEA 2 kept, not MEA 3. The MEGC 2 release (MEA 1) is checked by test_priority_group_call_released_while_requested and also holds for a REFER released before its re-INVITE |
| 8 | pre-established re-INVITE states | 6.2.8.1.16 1)a)i), 1)b)i), 2)a)ii) | emergency_states test_pre_session_priority_reinvite, test_pre_session_imminent_record | fixed: the REFER path enters MEA 2; the first re-INVITE after a priority REFER follows 6.2.8.1.16 |
| 9 | stale per-group MIG record | 6.2.8.1.13 3)a)i); 10.1.1.2.1.2 4)c); 10.1.1.2.1.6 1)d), 4)b); 10.1.2.2.1.2 1)d), 4)b); 10.1.2.2.1.6 3)c) | emergency_states test_imminent_group_call_and_info_correction; group_states test_*_invite_priority, test_*_reinvite_priority | fixed |
| 10 | own alert not cleared by a re-INVITE with `<originated-by>` this user | 10.1.1.2.1.6 3)b)ii)B), 10.1.2.2.1.2 3)b)ii)B) | group_states test_prearranged_reinvite_priority, test_chat_reinvite_priority (on demand and pre-established) | fixed |
| 11 | ad hoc alert cancel notice with `<originated-by>` this user | 12.1A.1.3 2)b) | emergency_states test_adhoc_group_emergency_alert | fixed |
| 12 | terminating ad hoc call MEAG / MIAG | 17.2.2.1.2 4)b), 5)b) | group_states test_adhoc_terminating_priority | fixed |
| 13 | another user's affiliation with two clients: NOTIFY dropped | 9.2.1.3 p5 | rest_states test_affiliation_status_determined | fixed: every `<tuple>` is read per client (status `target_affiliations.<ID>.clients`); a mandatory-mode change targets the same client as before |

## Fault 5: the shared cause

The REFER of 10.1.2.2.2.1 (and of 11.1.6.2.2.1 for local ambient listening) carries the SDP offer, the MCPTT-Info and,
with an implicit floor request, the location-info. All three go in the hname "body" of the single resource-list
entry URI (3)c)). With XML protection on, as on the lab, both XML bodies are encrypted (clause 6.6.2.1). The escaped
entry URI then comes to 4141 characters (measured with the client's own builders: mcptt-info 1184 bytes encrypted,
location-info 1236). Without the location it stays under 4096, which is why the same call without the implicit request
works (P.12.13).

Both calls build the list in `Client::pre_session_refer_call` with the protocol library's `refer_resource_list_part`
(openmcx-server `src/protocol/refer.cpp`). That function applies `conference_uri()` (`src/protocol/xml_support.cpp`,
at most 4096 characters, "invalid conference URI") to the whole entry URI, so the client refused before sending.
RFC 3261, RFC 4826 and RFC 5366 set no such bound, and the spec requires these bodies in the URI.

The participating function's parser (`parse_pre_established_refer` -> `entry_uris`, `parse_refer_entry_uri`) bounds
only the entry's target. So the client now builds the same resource list itself (`pre_session_refer_list` in
`mcptt/pre_established.cpp`): the entry URI still comes from `refer_entry_uri` (target checked), the list is capped at
64 entries and at the 64 KiB protocol body bound, and there is no 4096 cap on the URI. This is a unit-test result only:
no lab run was made. The library's writer (`refer_resource_list_of`) still has the cap for its other callers (the ad
hoc REFERs of `core/adhoc_refer.hpp`). Raising it there would be a change to openmcx-server.
