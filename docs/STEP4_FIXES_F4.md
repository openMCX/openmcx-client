# Step 4 fixes, agent F4: the last client faults

Branch `step4-fix-client-2`, from `step4-fix-client` (cb39eb5, the F1 and F2 fixes merged). Fix commit 2247937.
The faults come from the real-server run `mcptt-real-fixcli-20261201` (suite worktree suite-fix-bench, client image
fix-cb39eb5) and from the suite's bench note on P.4.10 after P.4.8 (suite commit 8a448d5). The fixes follow TS 24.379
V19.7.0.

Tests: ctest in openmcx-dev:0.5 against openmcx-server main 5f50cfa, 12 of 12 pass. Negative control: with the two source
files of cb39eb5 and the new tests, private_states fails (4 new checks) and emergency_states aborts (the old client
read `adhoc-alert cancel <user>` as an origination with the criteria "cancel <user>"); group_states passes, as
expected for fault 1.

| # | fault | spec item | fix | test | result |
|---|---|---|---|---|---|
| 1 | P.12.2 step 16 (frame #1619): chat group call REFER over the pre-established session with an implicit floor request "carries no location-info" | 10.1.2.2.2.1 3)c)iii); also 10.1.1.2.2.1 (prearranged, as 10.1.2.2.2.1) and 17.2.2.2.1 13)a) (ad hoc) | none | group_states test_pre_session_refer_location (new; also test_pre_session_refer_long_entry of F1) | not a client fault: a suite check fault, see below |
| 2 | after a forwarding or transfer request whose call was never placed, the user's next private call carries `<call-forwarding-ind>` (or `<call-transfer-ind>`) and is refused 403 "173" | 11.1.1.2.1.1 14A), 14B)a), 14C), 14)b1); 11.1.9.2.2 3), 4), 1)e)ii)C); 11.1.8.2.2 4), 1)e)ii)C) | `report_followup` drops everything prepared for the follow-up call (`next_call_service_`, `next_call_replaces_`, `next_priv_answer_mode_`, `next_forwarding_lists_`); an announced transfer whose call is not placed drops its `<transfer-announced-ind>` | private_states test_failed_followup_leaves_no_indicator | fixed (F2's changes did not fix it: they added the lists, not the clearing) |
| 3 | no way to cancel another user's ad hoc group emergency alert | 12.1A.1.2 4)a)-e), 6), 7); 6.2.8.1.19 (`<allow-cancel-adhoc-group-emergency-alert>`) | new CLI form `adhoc-alert cancel <originator> [<ad hoc group>]`: `<originated-by>` the originator; the group named, else the one alert of that user the client was notified of (12.1A.1.3 1)); AH-MEA untouched (7)); every cancellation (own or another user's) now checks `<allow-cancel-adhoc-group-emergency-alert>` | emergency_states test_adhoc_alert_cancel_other_user | fixed in the client; the real server refuses it (below) |

| 2a | regression of fault 2's fix (image fix2-fbc19e6, run mcptt-real-fix4-20261201 P.4.14 step 31, frame #1068): the forwarded call's REFER over the pre-established session without `<call-forwarding-ind>` and without the `<forwarding-other-list>` entry for B | 11.1.1.2.2.1 8)II), 8)VI)F), G)III), IV); 11.1.9.2.2 4), 1)e)ii) | a follow-up is reported "fail" by the end of a call over the session (TS 24.380 Disconnect while "calling", or a REFER refused) only once its own call is placed (`ServiceFollowup::placed`, set as the follow-up places its call) | private_states test_pre_session_forwarding_refer | fixed; see below |

## Fault 2a: the forwarding request comes before the end of the call it forwards

P.4.14, client fix2-fbc19e6: the UE calls B over the session (REFER, frame #1040); B forwards by manual input to C.
The participating function sends the forwarding request (frame #1054: `<forwarded-by-mcptt-id>` B,
`<forwarding-target-id>` C, `<forwarding-reason>` manual-input) and then ends the call to B over the session with a
TS 24.380 Disconnect while the UE's call is still "calling". The Disconnect handler (`pre_session_message`,
"a Disconnect in place of the Connect: the call over the session failed") called `report_followup(false)`, and the
follow-up was by then the new forwarding request, not yet placed (its call goes 500 ms later). So the UE sent
`<forwarding-call-outcome>` "fail" to B before even trying (frame #1060, decrypted with the run's CSK), and, with the
fix of fault 2, the clearing in `report_followup` dropped the indicator and the lists before the REFER of #1068 was
built. With fix-cb39eb5 the same wrong "fail" was sent (`report_followup` marked the follow-up reported) but the
indicator survived, which is why step 31 passed there.

The cause is the wrong attribution, not the clearing: the end of the call to B is not the outcome of the forwarding
(11.1.9.2.2: the outcome is the response to the call "the procedures of clause 11.1.1.2.1.1 or clause 11.1.1.2.2.1"
originate for it). The two pre-established failure paths (Disconnect while calling, REFER final response >= 300) now
report only a follow-up whose own call has been placed. The on-demand path already compared the follow-up's target
with the failed call's. Fault 2's clearing is kept.

## Fault 1: the location is in the REFER, the check looks in the wrong place

Clause 10.1.2.2.2.1 3) puts all the call's bodies in the hname "body" parameter of the single `<entry>` "uri" of the
resource list the Refer-To names: "c) an hname "body" parameter populated with: i) [the SDP offer] ii) [the MCPTT-Info]
iii) if: A) implicit floor control is required; and B) [...] <allow-location-info-when-talking> [...] "true"; then
shall include an application/vnd.3gpp.mcptt-location-info+xml MIME body with a <Report> element". The REFER's own
body is the application/resource-lists+xml only.

Frames #1613 and #1619 of P.12.2 (#1619 is the REFER resent with credentials after the 407), read with the suite's
own `mcvc.procedures_ptt.refer_entries` and the run's CSK key log: the entry `sip:operations-chat@mcx.test` carries
application/sdp, application/vnd.3gpp.mcptt-info+xml and application/vnd.3gpp.mcptt-location-info+xml with
`<location-info><Report ReportType="NonEmergency"><CurrentLocation>...` (the coordinates encrypted, 6.6.2.1). The
client sent it; it has done so since 2026-11-17 (commands.cpp, `pre_session_refer_call(..., with_talking_location(...))`).

The check (suite `testcases/mcptt/_lib_p12.py` `location_included` -> `location_report`) looks for the location body
among the REFER's top-level parts (`m.part(LOC)`), hence its "actual" application/resource-lists+xml. For a REFER of
10.1.1.2.2.1 / 10.1.2.2.2.1 it has to read the entry's hname body (`refer_entries(m, csks)[0][2].part(LOC)`). Step 17B
(the ad hoc REFER) passes because 17.2.2.2.1 puts the location in the REFER's own multipart body (13)), as the client
does. The prearranged REFER over the session (10.1.1.2.2.1, which builds the REFER as 10.1.2.2.2.1) takes the same
client code path; the new unit test covers both, with the session established with and without an implicit floor
request.

## Fault 2: what the next call shall carry

11.1.1.2.1.1 sets apart the call placed "upon accepting a request to perform a private call transfer or a private
call forwarding" (first paragraph; 11.1.8.2.2 4), 11.1.9.2.2 3), 4)): only it carries 14A) a) the Priv-Answer-Mode of
the transferred call and b) ii) B) `<call-transfer-ind>` "true", 14) b1) the Replaces header field, 14C) a) the
Priv-Answer-Mode of the forwarded call, a1) the incremented `<forwarding-sequence-number>`, b), c) the list entries and
e) ii) B) `<call-forwarding-ind>` "true", C), D) both lists. A call "upon a request from an MCPTT user" has 14B) a)
`<forwarding-sequence-number>` 0 and none of these. When the follow-up call cannot be placed (the client busy: the
call of P.4.8 steps 1-2; or the call refused locally), the client reports "fail" (11.1.9.2.2 / 11.1.8.2.2 1) e) ii) C))
and the follow-up is over. The values prepared for it stayed set and went with the user's next own private call; the
real participating function refused that call 403 "173 user not authorised to make a private call forwarding
request" (11.1.1.3.1.1). The suite's cleanup restarts such a client (suite 8a448d5); with this fix that restart is no
longer needed for this client.

## Fault 3: the request, and the server

`adhoc-alert cancel <originator> [<ad hoc group>]` sends the 12.1A.1.2 SIP MESSAGE to the participating function's
PSI (6)) with 4) a) `<mcptt-request-uri>` the ad hoc group, b) `<adhoc-alert-ind>` "false", c) the client ID, d) the
functional alias in use, e) `<originated-by>` the originator. The ad hoc group is the one given, else that of the one
outstanding alert of that user the client was told of (`received_adhoc_alerts_`, 12.1A.1.3 1) a), b)); none or
several: the command fails, nothing is sent. `adhoc-alert cancel` and `adhoc-alert cancel <own MCPTT ID>` stay the
own cancellation.

- Authorisation: 12.1A.1.2 first paragraph and 6.2.8.1.19 apply to any cancellation; unauthorised, 1) the user is
  told (the command fails) and 2) nothing is sent. The client did not check it before, also not for the user's own
  alert (12.1A.1.2 NOTE 2 covers a user allowed to raise but not to clear an alert). On the lab, client-a is the only
  user with the ad hoc alert rights, and it has both (openmcx-server tools/prepare-prearranged-test.py), so the own
  cancellations of the suite are unaffected.
- AH-MEA: step 4) f) sets "AH-MEA 4" unconditionally, step 7) only "if the generated SIP MESSAGE request does not
  contain an <originated-by> element"; the receipt and 4xx rules of the clause likewise apply only without
  `<originated-by>`. The AH-MEA state is the user's own alert's, so the client follows 7): cancelling another user's
  alert leaves it unchanged.
- The group alert counterpart, 12.1.1.2 4) e), already exists: `alert off <user> [<group>]` (change_alert,
  `<originated-by>` the user, authorised by `<allow-cancel-emergency-alert>` through require_priority_right), checked by
  emergency_states test_emergency_alert_cancellation. Both forms now behave alike (authorisation before sending,
  `<originated-by>` the originator, the group named or derived).
- Server: openmcx-server `src/server/adhoc.cpp` (McServer ad hoc alert cancel, around line 801) answers 404 when the
  sender is not the alert's initiator and ignores `<originated-by>`; 12.1A.3.2 4) b) has the controlling function clear
  the alert of "the MCPTT user identified by the <originated-by> element" (after the authorisation of 6.3.3.1.13.9).
  Until the server is changed, a real-server run of this request gets 404. Not changed here (a server fault).

Suite adapter (openmcx_mcptt.py), for a test of 12.1A.1.2 4) e): action `adhoc_alert_cancel` with an optional `user`
(and `group`): `adhoc-alert cancel {_who(px, user)}` or `adhoc-alert cancel {_who(px, user)} <ad hoc group URI>`;
without `user` it stays `adhoc-alert cancel`.

## Not done here

- No lab run (no labs for this agent). The image is built for the suite's rerun.
- The suite check of P.12.2 step 16 (fault 1) is not changed here (suite repository).
