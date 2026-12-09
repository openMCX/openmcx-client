# MCPTT audit

MCPTT coverage-90 gap audit, Linux client against the Android client (read-only; nothing was run, edited or committed). Verdicts come from reading the code.

## Result
- **Needed ports, 6, all S or S-M:** P1, P2, P4, P5, P6, P7. P3 is optional and P8 is mostly a bench/reporting change.
- **Already present or not applicable:** everything else.
- 58ef180, fcb6aba, 028010e and 361b070 add no new MCPTT client behaviour to port, apart from the P12 receipt edge.

Paths:
- Android `A/` = android/core/src/main/kotlin/org/openmcx/client/mcptt/; tests are in android/core/src/test/kotlin/org/openmcx/client/.
- Linux `L/` = linux/src/client/.
- libmcx = c90a-server/src/media/floor.cpp.

## Table

| id | Clause | Linux now | Android | Evidence | Change in Android | Effort | Android unit test | Bench or unit |
|---|---|---|---|---|---|---|---|---|
| P1 | 24.380 14.2.6 p1 (24.379 11.1.2.2 p2 2)) | No-floor private or first-to-answer call over the pre-established session keeps m=application. The fmtp is `mc_no_floor_ctrl` only: no mc_floor_ssrc, priority, queueing or implicit | **Missing** | L/mcptt/pre_established.cpp:521 on. A/McpttService.kt:795 sets `floorControl=false`, so A/McpttSdp.kt:139 drops the m= line; A/McpttPreSession.kt:204-205 also drops its ICE candidate | Add a "no floor control" flag to LocalMedia, separate from `floorControl=false` (which stays for on-demand calls). In the pre-session offer emit m=application with the session's floor port, fmtp `MCPTT mc_no_floor_ctrl` and its candidate. Only when the session itself has a control section | S | None for the offer (the answer side is covered by McpttPreSessionTest:310) | Bench 6.2.9, 6.2.10; unit |
| P2 | 24.380 14.3.8, 14.2.6/14.3.7 (parsing) | mc_floor_ssrc in the session answer only if the offer had one. libmcx accepts SDP without it | **Wrong** | L/mcptt/pre_established.cpp:234-248, c90a-server/src/protocol/sdp.cpp:535-542. A/McpttSdp.kt:181 throws "no mc_floor_ssrc" for any m=application without it, so the request gets 488, even with `mc_no_floor_ctrl`. A/McpttSdp.kt:130 always writes it. The existing test hides this: its offer has both attributes | Make the remote floorSsrc optional; omit the attribute from the answer when not offered. When absent, send our own SSRC (client_rules.hpp:765 `floor_ssrc_to_send`) instead of 0 in FloorParticipant and PreSessionControl | S-M | None | P.9.2 and P.10.3 cite 14.3.8 (not checked that they drive this case). The OpenMCX server may always offer it, so treat as unit |
| P3 | 24.380 14.3.1 p1 | No mc_implicit_request, mc_granted or mc_ssrc in the answer to an UPDATE or re-INVITE on the session | **Present** | L as P2. A/McpttSdp.kt:166 passes neither implicit nor granted; priority and queueing only if offered | None; optionally add an assertion with an implicit session | S | Partial: McpttPreSessionTest:768 checks mc_priority only | Bench 5.4 |
| P4 | 24.380 6.2.4.4.11 7. (6.2.1 NOTE) | `ptt preempt`: request marked pre-emptive at the negotiated maximum priority; a Floor Taken in pending Request leaves it there with T101 running | **Missing** | L/core/commands.cpp:925-926, libmcx floor.cpp:1025, 1120. A/FloorParticipant.kt:135, 304: Taken always cancels T101 and goes to no-permission | `request(preemptive)` flag; on Taken in pending Request with the flag, do not cancel or move, still update talker and SSRC. Clear it on the next request or `startImplicit`. Add to `McpttService.pttPress` and DebugControl `floor preempt [wav]`. The priority part is already there: every Android request carries the negotiated mc_priority | S | None (`denyAndTakenWhilePending` covers "otherwise") | Unit; I found no suite step that asks for a pre-emptive request |
| P5 | 24.380 6.2.4.7.2 1., 3. | Hangup stops all floor timers and messages at once, 'Releasing' until the BYE or REFER BYE completes | **Wrong** | L/core/commands.cpp:951, 969, libmcx floor.cpp:1181. A/McpttService.kt:1809 and 1821-1825: `floor.release()` starts T100, then up to 5 s awaiting the BYE answer; `floor.stop()` only in `release()` (:1889). A pending or queued request also keeps T101/T104. No RELEASING in A/FloorParticipant.kt:17 | Add RELEASING and `releaseCall()`, called in both hangup branches just before the BYE/REFER. **Trap:** `retransmit()` sends from a launched job (:343), so cancelling it at once can lose the one Floor Release; send it synchronously first. RELEASING must ignore received messages, as START_STOP does | S-M | None | P.8.13; P.3.1, P.3.2, P.3.9, P.4.5 cite it. The fault shows on the wire only if the BYE answer takes >1 s; unit test is decisive |
| P6 | 24.380 6.2.4.6.6 1. | RTP in pending Release is rendered, following the first sender heard | **Wrong** | L/mcptt/call_media.cpp:982. A/FloorParticipant.kt: `currentMediaSsrc` stays our own SSRC after release, revoke or T100 expiry until the next Taken or Idle; A/MediaSession.kt:217-219 drops every other SSRC | Clear `currentMediaSsrc` when entering pending Release (:208). null already means "accept any" in MediaSession. Two interleaved senders would flip the jitter buffer, so latch the first | S | None | P.8.5 step 10, but only with P8 (no MMI now) |
| P7 | 24.380 13.3.3 2.A | Call on a constituent group uses the temporary group's GMK once held (from `<on-network-regrouped>`), which is subscribed to; else its own GMK | **Missing** | L/core/protected_call.cpp:206, 243, 366; group_management.cpp:650-666. A/../documents/Documents.kt:166 parses `regroupedInto`, but nothing reads it; A/Regroups.kt:217 and A/McpttService.kt:768, 1262 only handle the preconfigured group | `callKeyGroupOf(group)`: the regroup result first, else `regroupedInto` if `groupKeys.active(it)` is held, else the group; use in originate and incoming. Subscribe (`obtainGroupKey`) when a read or NOTIFY shows a temporary group (McxClient.kt:980, 1678). Set `securityGroup` so senders resolve, and fix the "regroup ... preconfigured" event text. Do not wait for the key | S-M | None | **Unit only:** the server refuses a new call on a regrouped constituent, 403/148 (sip_dispatch.cpp:1813) |
| P8 | 24.380 6.2.4.x "R: RTP Media" | `media_rendering` reported per talk burst and per floor state | **Partial** (renders, not reported) | L/mcptt/call_media.cpp:1005, 693. A/MediaSession.kt:207 plays and records `bursts` per SSRC; no floor event. Suite mcvc/adapters/android.py:115 FLOOR_EVENTS has no entry | Floor event "rendering <state>", reset on Taken, Idle and own Granted. **Suite change:** one FLOOR_EVENTS line. Without both, the check is "unchecked", not failed | S | None | P.8.5 |
| P9 | 24.380 9.2.2.3.2 | Connect on the session during an on-demand call is acknowledged 'Busy' | **Present** (unprotected); see X1 | L/mcptt/pre_established.cpp:720 on. Linux had a shared-socket bug; Android binds separate sockets per session (A/McpttPreSession.kt:158, 480) and answers BUSY (:519) | None; add an end-to-end test | S | State machine only (McpttPreSessionTest:813) | P.16.6 |
| P10 | 24.380 6.2.4.2.3, 6.2.4.2.1 | New participant for each terminating group call | **N/A** (Linux bug) | A/MediaSession.kt:151 makes one per call, sequence included | None | - | No dedicated test | - |
| P11 | 24.380 6.2.4.9.4 6. | T103 kept on a queued grant after a Taken with the G-bit | **N/A** | libmcx floor.cpp:1092. Android has no T103 ("optional") and no dual floor reception (A/MediaSession.kt:218, A/FloorParticipant.kt:305) | None unless dual floor is taken up (X2) | - | - | Unit |
| P12 | 24.379 12.1.3.2 1) b) (server 028010e) | Server receipt of a refused alert cancel: alert-ind true, alert-ind-rcvd true, emergency-ind false | **Present**, small edge | alert/EmergencyAlerts.kt:579: alert goes to MEA 3, group to MEG 1. Edge: `stateCancels` is cleared only by the emergency-ind-rcvd receipt, so `alertCancelPending()` stays stale | Remove the group from `stateCancels` on that receipt. Optional | S | None found for this shape | Hard to reach: the client pre-checks the cancel right |
| P13 | 24.380 8.3.3.4 | Test only: Warning Text padding ignored | **Present** | media/RtcpApp.kt decode | Optional test | S | Round trip only | Unit |
| P14 | 24.380 9.2.2.2.2 to 9.2.2.4.5 | Test only: session state machine | **Present** | A/PreEstablishedControl.kt:171, A/McpttPreSession.kt:406-438 (a Disconnect before the REFER's 2xx also ends not in use) | Optional item-level tests | S | Partial: theClientsStateMachine, call tests | Existing pre-established cases |
| P15 | 24.379 6.2.9.1 2) c) | 58ef180: MCPTT emergency report, refactor only | **Present** | location/Reporter.kt:133, app Engine.kt:369, 391 | None | - | LocationTest:112 | - |
| P16 | 24.379 10.1.4.2.1 1, 1A | group_selection.cpp: the new checks are MCVideo's; MCPTT unchanged | **Present** | A/PrivateServices.kt:534-546 | None | - | PrivateServicesTest:1095 | - |
| P17 | adhoc_refer.hpp | Service parameter added for MCVideo/MCData; MCPTT output unchanged | **N/A** | See X5 | None | - | - | - |
| P18 | location.cpp, client_rules.hpp, client.cpp, `mcptt/` files | MCVideo/MCData rules, MCData states, lab-only PCK key log | **N/A for MCPTT** | - | None here (MCVideo/MCData audits) | - | - | - |
| P19 | 028010e GKTP replacement; 361b070 SEAL long poll | Server-only | **N/A** | - | None | - | - | - |

## Adjacent gaps (not coverage-90 changes; decide separately)
- **X1, protected labs:** A/McpttPreSession.kt:487 and 500 open and seal control messages only through a call's protection. With no call on the session, a CSK-protected Connect is unreadable, so neither 'Busy' nor 'Not Accepted' is sent (24.380 13.3.3 D). P.16.6 is affected only on a protected lab. Linux protects these (pre_established.cpp:713-719).
- **X2:** no dual floor or multi-talker reception, and no 'Releasing' after a broadcast call's Floor Idle (6.2.4.6.4 6.). Linux had these before 3ae6824, whose tests assert them (6.2.4.5.3, 6.2.4.5.6). Memory notes say multi-talker is deferred.
- **X3:** an on-demand INVITE with `mc_no_floor_ctrl` is answered so, but still treated as floor-controlled (A/McpttService.kt:1228, 1375). Easy to fold into P2.
- **X4:** for a manual no-floor call the server re-INVITEs with `m=application 0` (c90a-server/src/server/pre_session.cpp:1472-1481). Android's answer drops the m= line (A/McpttSdp.kt:164-166), against RFC 3264. Read, not observed failing.
- **X5:** the ad hoc REFER after an emergency alert over the session (24.379 17.2.2.2.1 9)) is documented as not implemented; such calls go on demand.
- **X6:** a new GMK during a call does not re-key it (`keyNotify` only stores it); Linux does (incoming_calls.cpp:643).
- **X7:** 74b73f0 (main, not coverage-90) added acknowledged group calls to Linux only (Warning 111, `<non-acknowledged-user>`). I found no sign of them in Android core. Done on branch c90c-ack (warning 111 and 112, the SIP INFO list, the in-dialog MESSAGE notice; lab S120).

## Shared files
- `FloorParticipant.kt`: P4, P5, P6 (P2 for SSRC 0). One owner.
- `McpttSdp.kt`: P1, P2, X3, X4.
- `McpttPreSession.kt`: P1, P2, P5 (if the stop is placed in `leave()`), X1.
- `McpttService.kt`: P1 (:795), P4 (:1856), P5 (:1802), P7 (:768, :1262), P8 (`newMedia`).
- `MediaSession.kt`: P6, P8. `Regroups.kt`, `McxClient.kt`: P7. `DebugControl.kt`: P4.
- Tests: FloorParticipantTest, McpttSdpTest, McpttPreSessionTest; P7 needs a new one.

## Order
1. **Floor:** P5 (new state), then P4 and P6, then P8, which needs P6 for P.8.5 step 10 and the suite adapter line.
2. **SDP:** P2 before P1, so an answer with `mc_no_floor_ctrl` and no mc_floor_ssrc can be parsed. X3 and X4 fit here.
3. **P7** is independent.

The tracks overlap only in McpttService.kt (and McpttPreSession.kt if P5 uses `leave()`).

## Needed from the server
- **Nothing blocks the ports.** The server already reads `mc_no_floor_ctrl` in a REFER entry and SDP without mc_floor_ssrc.
- **P7 cannot be shown in the lab** while the server refuses calls on a regrouped constituent. That refusal follows 24.379 10.1.1.4.2 5b per the server's comment, so I would not change it.

## Confidence
- **High:** P1, P4, P5, P6, P7 as code differences; spec text checked for 6.2.4.4.11, 6.2.4.6.6 and 6.2.4.7.2. For 13.3.3 I read only item 1; item 2.A is as the Linux test quotes it.
- **Medium:** P2's visibility on the bench; P12's edge; X4.
- **Not established:** whether current Android bench runs fail on P1, P5 or P6. I did not look at run verdicts.
