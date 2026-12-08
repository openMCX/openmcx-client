# MCVideo gap audit: Linux coverage-90 vs Android (read-only)

Nothing was run: every status is from reading code. Confidence is high unless the row says otherwise. Nothing was edited.

**Paths**
- Android core is `/home/ab/openmcx/worktrees/c90a-client/android/core/src/main/kotlin/org/openmcx/client/`; `app/` is `/home/ab/openmcx/worktrees/c90a-client/android/app/src/main/kotlin/org/openmcx/client/app/`.
- MS = mcvideo/McvideoService.kt, TP = mcvideo/TransmissionParticipant.kt, TX = mcvideo/Transmission.kt, VMS = mcvideo/VideoMediaSession.kt, EA = alert/EmergencyAlerts.kt, PS = mcptt/PriorityStates.kt.
- L: = `/home/ab/openmcx/worktrees/c90a-client/linux/src/client/`. Server = `/home/ab/openmcx/worktrees/c90a-server/`.
- Where a row has no Linux line number, I noted only the file.

**Columns:** "Test" = an Android unit test exists today. "Check" = how the port can be verified.

**Main findings**
- **V1 looks like a live break** on labs with protect_floor and the new server.
- **V35 is a wrong answer on the wire:** Android answers 488 to a valid server MESSAGE.
- The two large blocks are the priority states (V27-V37) and the pre-established session (V39).

## A. Transmission control (TS 24.581)

| id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| V1 | 24.581 13.3.2 2. | Push/pull call with the server: control under the CSK whenever protect_floor is set. Server now does the same, and sends 488 without a CSK | **Wrong** | MS:757, 764 (`withServer` gives null); docs/VIDEO.md:291 states the old rule. L:mcvideo/session.cpp:1105, 1228; server src/mcvideo/video_push_pull.cpp:103-115 | Use `protection(null, ...)`: CSK for control, media clear. Fix the doc | S | No | Protected lab (push-server, pull-server) |
| V2 | 6.2.4.1 p20, 6.2.5.1 p8 | Out-of-state control messages discarded with no ack | **Partial** (Granted, Rejected, Revoked, EndRequest already gated) | TP:267 acks before any state check; TP:370 and TP:390 act in any reception state. L:session.cpp:1243-1292 | Gate before the ack. Keep V8 and V9 | S | No | Unit; lab `tc-*` |
| V3 | 6.2.5.1 p8, 6.2.5.5.5 4., 6.2.5.3.5 2. | RTP video outside "has permission to receive" discarded and counted | **Missing** | VMS receiveVideo ~:194, receiveAudio ~:238 gate only on own transmit state. L:session.cpp `mcvideo_video_packet` | Gate on reception state, only with transmission control. Whether Linux also gates audio: not established | S | No | Unit; lab `tc-reception-end` |
| V4 | 6.2.5.3.2 | Automatic reception gives permission | **Present** | TP:350-353 | - | - | TransmissionParticipantTest:75 | - |
| V5 | 6.2.5.3.2 | Receive Media Request for each new transmission | **Present** | TP:354-357 | Optional second-transmission test | - | Manual mode only (:90) | - |
| V6 | 6.2.5.3.2 7. | A notification does not stop own transmission | **Present** | TP:338-343 | - | - | :102 | - |
| V7 | 6.2.4.2.2 4. | Implicit request gives pending + T100 | **Present** | VMS ~:137, MS:769, 1049-1050. Linux also needs mc_implicit_request in the remote SDP; Android documents not doing so for a pulled user | - | - | TransmissionTimersTest:65 | - |
| V8 | 6.2.4 | Unrequested Granted taken | **Present** | TP:271 | - | - | :52 | - |
| V9 | 6.2.4 | Repeated Granted acked, state kept | **Present** | TP:267-271 | Add a test before V2 | - | No | Unit |
| V10 | 4.3.3.1 p7 | Unique control SSRC | **Partial**, medium confidence | MS:420 `McvideoSdp.newSsrc()`. McvideoSsrcTest asserts that issued values do not repeat; no check against other parties' SSRCs seen | Probably nothing | S | McvideoSsrcTest | Unit |
| V11 | 9.1.4 step 3; 9.2.3.10, 9.2.3.18 | A bad field is ignored, the rest used; field values validated | **Wrong** | TX:107-117 throws, so the whole message is lost. Server src/media/transmission.cpp validate/decode | Skip the bad field; add checks for message type/name, priority, result, queue info, reject cause | S | No | Unit |
| V12 | 9.2.31 | Ack has Source, Message Name (field 16), Message Type | **Wrong**: no Message Name | TX:159-160. L:session.cpp:1297-1305 (older Linux code, newly tested) | Add the field | S | No | Bench/lab `tc-ack` |
| V13 | 6.2.4.5.5 4b | Revoked cause 7: Queue Position Request, then queued | **Missing** | TP:333-337 always ends. L:session.cpp:1357-1375 (older, newly tested) | Add the branch | S | No | Lab `tc-revoke <user> 7` |
| V14a | 6.2.5.3.4 | Transmission end notify handled | **Missing** | TP:399 | Handle it | S | No | Unit |
| V14b | 6.2.5 | Receive Media Response judged by Result first | **Partial** | TP:372 uses Reject Cause only | Read Result | S | No | Unit |
| V14c | 9.2 | End Response names user and SSRC | **Partial** | TP:306 | Add the fields | S | No | Bench |
| V15 | 6.2.4/6.2.5 | Call release ends timers | **Present**, but `stop()` leaves the reception state set | TP:256-266 | Reset it, for V3 | S | stopEndsTheTimers | Unit |
| V16 | f6d59d8 | Server streams a pull only after notification and permission | **Present** | TP:338-359 | None. On a protected lab it needs V1 | - | V4-V6 tests | Lab pull-server |

## B. Call control (TS 24.281)

| id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| V17 | Annex F | Bodies validated against XSD | **Test-only** | linux/tests/test_xml_schemas.cpp; schemas in linux/tests/schemas are reusable. Whether Kotlin bodies validate: unknown | Optional test suite | M | No | Unit |
| V18 | 20.4.2.1.2/.3 p1 | Bind/unbind alias to group, with the right checked | **Missing**, the whole procedure | No "fa-group-binding" in any Kotlin. L:mcvideo/group_selection.cpp | Request type and binding-ind in McvideoInfo; right `allow-functional-alias-binding-with-group`; debug command | M | No | Lab (server scenario d45368d) |
| V19 | 11.2, 12.1A | Alias in alerts and cancels | **Present** | MS:1179-1182, EA:212-217 | - | - | Not checked | - |
| V20 | 9.2.4.2.1, 9.2.4.2.2 | Remote selected-group change, steps 1) and 1A) | **Missing** for MCVideo | MCPTT only: mcptt/PrivateServices.kt:73-74, 146, 201, 534-541. McvideoProfile does not parse RemoteGroupSelectionURIList; no MCVideo selected group. L:core/group_selection.cpp | Generalise PrivateServices; add a selected group. The Linux `enforce_profile_ruleset=false` hook is test-only | M | MCPTT only | Lab MV-SG-* |
| V21 | 9.2.1.2.1.2 p3 2), 9.2.2.2.1.6, 10.2.2.2.2 2), 15.2.1.2 2)a)i) | Busy 486 with warning 103 (group) or 124 (one-to-one, ambient) | **Partial**: ad hoc only | MS:969-974 | Follow mcptt/BusyRefusal.kt (its 103 text says MCPTT) | S | MCVideo no | Bench |
| V22 | 10.2.2.2.2 8)c) | Priv-Answer-Mode Manual forces ringing | **Missing** | MS:1022-1029. L:mcvideo/session.cpp, incoming call | Read the header | S | No | Bench |
| V23 | 15.2.1.1 p1, p2 | Ambient viewing rights checked before sending | **Missing** | MS:699-704 | `authorise` on allow-request-remote-initiated- / -locally-initiated-ambient-viewing | S | No | Lab (d45368d) |
| V24 | 15.2.1.1 p6 3), 15.2.1.2 8), .3, .4 | Viewed-to side hidden, also for local-init and Alert-Info `<file:///dev/null>` | **Partial**: remote-init only | MS:83. `hidden` also drives MS:735 (release) and MS:1050 (implicit request), so it must be split. App users: Engine.kt:229, 326, Notifications.kt:101, McxService.kt:52, ui/UiModel.kt:671 | Split into "concealed" and "remote-init viewed-to". UI effect: the user who starts a local-init call no longer sees it, so a way to end it is needed | S-M | No | Lab |
| V25 | 6.2.9.1 | Alert location follows EmergencyLocationInformation | **Present** for standalone and ad hoc alerts | MS:1184-1185, EA:218, app/Engine.kt:369-370. Gap: refused without coordinates even if a report exists (MS:1162, EA:442) | Relax the check | S | Not checked | Lab |
| V26 | 11.2.1.2 4)c), 5) | Cancel another user's alert outside a call | **Partial**: `<originated-by>` present, and `video-alert off ... for <id>` exposes it | MS:1159-1196, app/DebugControl.kt:480. Missing: optional `<emergency-ind>` false with allow-cancel-group-emergency. The alert is dropped at the 2xx, not at the receipt | Add both. Linux `mcvideo-group` selection is lab-only | S | Not checked | Lab |

## C. Priority states (annex G)
Android MCVideo holds only `_alerting`, `_emergencyState`, `imminentStates` and `call.priority`. The pure state machines in PS and mcptt/GroupPriorityStore.kt look reusable, but I did not compare every transition with TS 24.281. Linux for all rows: L:mcvideo/call.cpp and session.cpp.

| id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| V27 | 6.2.8.1.1, .4, .5, .9 | MVEG/MVEGC/MVIG/MVIGC/MVEA on originating and on the answer; emergency call with `<alert-ind>` true and location | **Missing** | MS:1235-1240 (alert always false, imminent-ind always sent) | Give MCVideo a GroupPriorityStore | L | MCVideo no | Unit; wire parts bench |
| V28 | 9.2.1.2.1.1 12), 13); 9.2.2.2.1.1 11) | Resource-Priority from group/emergency state | **Missing** | MS:811 | After V27 | S | No | Bench |
| V29 | 6.2.8.1.13 | SIP INFO moves the states | **Partial**: call priority only | MS:943-953 | After V27 | S | No | Unit/bench |
| V30 | 6.2.8.1.3, .11, .14; 9.2.1.2.1.3-5; 9.2.2.2.1.3-5 | In-call upgrade/cancel with pending and refused states, warning 149 | **Partial**: re-INVITE sent, answer body and 149 ignored | MS:1291-1353 | After V27 | M | No | Unit + bench |
| V31 | 9.2.1.2.1.2, .6; 9.2.2.2.1.2, .6; 10.2.2.2.2, .3 | Received indications move the states; canceller's alert removed without `<originated-by>` | **Partial** | MS:1253-1285 (MS:1255 returns early) | After V27 | S | No | Bench |
| V32 | 6.2.8.1.17, .18 | Release while a request is pending | **Missing** | MS:1413 | After V27, V33 | S | No | Unit |
| V33 | 6.2.8.3.2, .4, .5, .6, .8; 10.2.2.2.1, .4, .5 | Private MVEPP/MVEPC/MVPEA | **Missing** | MCVideo has no such state; PS PrivatePriorityStates is the MCPTT one | Reuse it | M | MCVideo no | Unit mainly |
| V34 | 11.2.1.1 7), 8); 11.2.1.2 7), p3, p4 | Alert states; `<alert-ind-rcvd>` receipt; 403 for another client's receipt | **Wrong** | MS:1193-1196 settles at the 2xx; McvideoInfo has no alert-ind-rcvd | Add the field, settle at the receipt | M | No | Unit + lab (server now sends receipts) |
| V35 | 11.2.1.3 3)-6), 9.2.5.2.2 | Emergency/imminent MESSAGE for a group not in a call is taken | **Wrong, wire-visible: answered 488** | MS:1205 returns false without `<alert-ind>`; EA:81, 543 skip MCVideo; client/McxClient.kt:2349-2352 sends 488 | Accept with 200 and apply `PriorityTransitions.notified`. The 200 can go first, without V27. Also read these indications when `<alert-ind>` is present | S (200) / M (states) | No | Bench |
| V36 | 12.1A.1.2, .3 | Ad hoc alert AH-MEA and receipt | **Missing** for MCVideo | EA:110 `adhocStates` MCPTT only; EA:505 ends at the 2xx | Enable for MCVideo | S-M | MCVideo no | Unit + lab |
| V37 | 6.2.8.1.19-.21, .23, .25 | Ad hoc call MVEAG/MVEAGC/MVIAG/MVIAGC | **Missing** | `call.priority` only; reuse PS AdhocPriorityTransitions | Wire in | M | MCVideo no | Unit |
| V38 | 22.2.2.1.1 p3, p4 | Ad hoc call answers | **Present** (Linux change was test-only) | MS:856-875 | - | - | Not checked | - |

## D. Features

| id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| V39 | items below | MCVideo pre-established session | **Missing** entirely; listed in PARITY_PLAN.md:238 | L:mcvideo/pre_established.cpp, L:core/adhoc_refer.hpp. Pattern: mcptt/McpttPreSession.kt (901 lines), incl. `originateAdhoc`, `offeredByReinvite`, `handOver` | New McvideoPreSession.kt. 24.581 has no Connect: the call is up on the REFER's 2xx | L | No | Lab (server 028010e) |
| V39a | session | Establish/release to the PSI `<service>;mcvideo-pre-established`, protected SDP if media are | Missing | " | | M | | |
| V39b | 15.2.2.1 | Ambient call by REFER + PCK | Missing | " | | M | | |
| V39c | 22.2.2.2.1, 22.2.5.2.1 | Ad hoc by REFER (list, criteria, priority, alias, e2e security); rejoin | Missing here (rejoin outside a session exists) | " | | M | | |
| V39d | 6.2.5.2, 15.2.2.3, 22.2.3.2.1, 22.2.4.2.1 | REFER "BYE": leave, release for all | Missing | " | | S | | |
| V39e | 15.2.2.4/.5 | INFO `<release-reason>` | Missing | " | | S | | |
| V39f | 6.2.8.1.24, 22.2.2.2.2 | re-INVITE granting priority or inviting | Missing | " | Needs V37 | M | | |
| V39g | 6.2.3.1.1 6), 9) | INVITE with Replaces | Missing | " | | S | | |
| V40 | 8.2.1.7.2, .3; 8.2.1.2 p3 | Rules based affiliation; de-affiliation lock | **Partial**: trigger plumbing and lock are generic | location/LocationRules.kt:77-90 has no MCVideo branch; client/LocationRuleProcedures.kt:51, 112, 136-145, 176 areas MCPTT-only. `video-deaffiliate` (app/DebugControl.kt:696-704) bypasses the lock; `deaffiliate <group> mcvideo` (:526-529) honours it | Parse `<MCVideoGroupInfo>`/`<MCVideo-Group-ID>`; areas on for MCVideo; route `video-deaffiliate` through `userAffiliation` | S-M | LocationRulesTest, not MCVideo | Lab |
| V41 | - | PCK key log | **N/A**, lab-only (needed only if the bench must decrypt an Android private call) | - | - | - | - | - |

**N/A:** GKTP subscription replacement (server side); Linux's throw on a body-less refusal; Linux status_ keys. test_mcvideo_internal.cpp came with no client source change. I did not audit each of its assertions against Android, beyond noticing one existing gap: MCVideo regroup (21.2.1.3/.4) seems absent in Kotlin, as mcptt/Regroups.kt is MCPTT-only.

## Shared Kotlin files (conflict risk)
- **MS**: nearly every B and C row, plus V1 and V39. Do not split it between parallel workers.
- **TP, TX, VMS**: V2, V3, V11-V15. One worker; independent of the rest.
- **McvideoInfo.kt**: V18, V20, V34, V39. **McvideoProfile.kt**: V20 (its `actions` already holds the rights for V18 and V23).
- **EA, app/Engine.kt**: V35, V36, and the store wiring of V27 (as MCPTT's at Engine.kt:355-400).
- **PS, GroupPriorityStore.kt, PrivateServices.kt**: V20, V27-V37; shared with MCPTT, so MCPTT regressions are needed.
- **LocationRules.kt, LocationRuleProcedures.kt**: V40 only. **app/DebugControl.kt**: new commands for V18, V20, V39, and the V40 fix.

## Order
1. V1, and V35's 200 answer.
2. V9 test, then V2; V15 reset; then V3 (it discards video if the reception state is wrong). V11-V14 alongside.
3. Independent small items: V21-V24, V26's emergency-ind, V40.
4. V27 + V34 as the state base, then V28-V31, V33, V32 and the rest of V35; V36, V37 alongside.
5. V18; V20 (needs an MCVideo selected group).
6. V39 last, after V23, V24, V37.

## Needed from the server
No missing server function found. Lab requirements:
- An image with a834e73, 028010e and f6d59d8.
- `pre_session_adhoc_reinvite` on (off by default) for V39f, and the pre-established PSI.
- Profiles with the ambient viewing and alias-binding rights and RemoteGroupSelectionURIList; MCVideo group rules from the CMS.
- The `tc-*` lab commands.

Also: android CONFORMANCE.md ~:396 contradicts :320 on the group geographic area notice. EA `area()` does handle it for MCVideo, so a line saying otherwise is stale.
