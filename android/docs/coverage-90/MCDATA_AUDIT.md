# MCData coverage-90: Android gap audit

Read-only: nothing was edited, built or run. Every status comes from reading code. Confidence is high unless the row says otherwise.

Path prefixes:
- **A** = /home/ab/openmcx/worktrees/c90a-client/android/core/src/main/kotlin/org/openmcx/client
- **App** = /home/ab/openmcx/worktrees/c90a-client/android/app/src/main/kotlin/org/openmcx/client/app
- **L** = /home/ab/openmcx/worktrees/c90a-client/linux/src/client
- **S** = /home/ab/openmcx/worktrees/c90a-server/src

Kotlin files without a directory are in A/mcdata. Linux files without a directory are in L/mcdata. "~" marks an approximate line. "Test" = an Android unit test exists today. "Check" = bench/lab, or unit test only. Clauses are TS 24.282 unless stated.

## Fix first
1. **D12 (security):** in an SDS session the phone did not start, it sends SDS in clear even with payload protection on.
2. **D28a:** with the pre-established session up, an ad hoc or alias target goes out as a literal REFER URI.
3. **D16:** cancelling a group emergency always cancels the user's alert too.
4. **D20:** a one-to-one re-INVITE without `emergency-ind` clears the emergency.
5. **D1/D3:** valid messages are refused with 400.
6. **D4/D5:** data for an unknown application is shown to the user.

## Codecs, SDS, FD

| Id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| D1 | 15.1.1; TS 24.379 I.2.2.7-8 | Skips unknown IEs | **Wrong**: throws, so 400 | Messages.kt:114,160,207; FdMessages.kt:56,96,115,170 / S/protocol/mcdata.cpp `skip_unknown`. Release.kt decoder not read | Shared skip in the Reader; duplicates still rejected | S | MessagesTest.rejectsReservedDuplicateAndUnknown (and FdMessagesTest) assert the old rule: change | Unit |
| D2 | 15.2.24 | Extended application ID = type octet + data; reserved type rejected | **Partial**: raw bytes in SDS, dropped in FD | Messages.kt:85,111; FdMessages.kt:55,95,169 / L/core/client_rules.hpp:945 | Typed value; keep it in FD | S | No | Unit |
| D3 | 12.4.4, 15.1.9 | FD NETWORK NOTIFICATION with 0x7D, given to application or user | **Wrong**: anything but 0x22 gives 400 | FdMessages.kt:114-118 / dispatch.cpp:272-283 | Decode both IDs; deliver by target | S | No | Unit |
| D4 | 9.2.1.2; 6.2.2.1 7); 6.2.3.1 9) | Sends app/ext-app IDs; discards unknown application; echoes IDs in the notification | **Wrong** (received) / **Missing** (sent) | McdataService.kt:311-324 ignores the IDs, notify :354, send :124 / dispatch.cpp:502,1207 | Known-application list; discard; echo; send parameter. The plain app-ID discard predates coverage-90 | M | No | Lab, with new debug options |
| D5 | 10.2.1.2.2 6)b), 10.2.1.2.3 2A) | Same discard for FD | **Partial** (HTTP: app ID only) / **Wrong** (media) | FdService.kt ~505; FdMedia.kt:92-106 / file_distribution.cpp:513 | Use D4's check in both | S | No | Unit; lab possible |
| D6 | 6.2.2.2, 6.2.2.3 3),5),7) | FD as a reply or for an application | **Missing**: fields exist, never set | FdService.kt:267; FdMedia.kt:54 / media.cpp ~700-800 | Parameters and debug options | S-M | No | Bench D.4.6 |
| D7 | 6.2.2.4 3); 13.2.2.3.2.1.2 3); 13.2.3.3.2.1 3) | FD HTTP TERMINATION carries stored app ID (a "may"); match on conversation + message + URL | **Missing**: message ID only | FdService.kt:391,420-432 / dispatch.cpp:264 | Store IDs; match on all three | S | No | Unit |
| D8 | 9.2.1.2 3)-4); 10.2.1.2.2 1)-2) | Conversation threads | **Partial**: IDs kept, no thread; FD InReplyTo dropped | McdataService.kt:46-53 / dispatch.cpp:528 | Thread map; low priority | S | No | Unit |
| D9 | 6.2.2.1 2)-3), 15.2.9 | Called side uses the session's conversation | **Partial**: random ID, never adopted | McdataMediaService.kt:180,872-885 / test_mcdata_24282.cpp:309 | Make it mutable; adopt from first SDS | S | No | Bench 6.1.10, 6.1.12, D.12.2 |
| D10 | 6.1.1.2.2 1.e; 6.2.2.1 7)a) | Session SDS reply/application | **Missing** | McdataMediaService.kt:561 / dispatch.cpp:1122 | Parameters (after D4) | S | No | Lab |
| D11 | 9.2.1.1 2)b) | Any oversized SDS moves to media plane, type/app/reply kept | **Partial**: content type lost (TEXT fixed); ad hoc uses only the provisioned limit | McdataService.kt:147-151; McdataMediaService.kt:476; Adhoc.kt:92 / media.cpp:833 | Pass type and IDs; use mcdataTxLimits | S | Text only (McdataMediaServiceTest) | Lab |
| **D12** | 6.2.2.1 p3 2); TS 33.180 8.3/8.4 | Session SDS never in clear without a key; called side uses the PCK/GMK | **Wrong** | `c.key` is set only at McdataMediaService.kt:305-306 (originating); incoming 708-718 and 741-750 never set it; payload() 310-313 then sends clear / media_session.cpp:371-402, media.cpp:657 | Called side: peer PCK or gmkFor(group); refuse a one-to-one send with no key; key lookup in McdataProtection | S-M | No | Protected lab (S62/S63, reply from callee); bench 6.1.10 |
| D13 | TS 24.582 6.1.1.2.1, 7.1.2.1 | Wait for bind 200; one chunk per 200 | **Present** | A/msrp/MsrpSession.kt:119-158 / media_session.cpp ~696 | None | - | Yes, MsrpTest | Unit |
| D14 | 9.2.3.2.3 p7, 9.2.4.2.3 p9, 10.2.5.2.3 p8 | SEND refused: user told; originator's BYE has Reason `SIP;cause=480;text="transmission failed"` | **Partial**: BYE without Reason; session case only throws; FD does not release priority | McdataMediaService.kt:477-481,564; FdMedia.kt:73-76 / media_session.cpp:723 | One shared failure path; called side keeps the session | S | No | Lab: SDS above group limit gives MSRP 403 |
| D15 | 9.2.4.2.4 3); TS 33.180 5.2.8.2.5 | KMS Redirect (488): new I_MESSAGE, retry | **Missing** in MCData | Reuse A/mcvideo/KmsRedirect.kt, McvideoService.kt:719-755,838-842, A/security/Kms.kt:416 / protection.cpp:447 | Move KmsRedirect to shared; one retry | S-M | No (MCData) | Bench D.1.9 step 3 |
| D37 | 6.2.2.2 11), 15.2.17 | FD Metadata has date, availability, description | **Missing** | FileMetadata.kt encode; McdataRules.kt ~24 / file_distribution.cpp:43,345 | Write them; read `<default-file-availability>` | S | FileMetadataTest, extend | Bench FD tests |

## Emergency states and alerts

| Id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| **D16** | 6.2.8.1.3 p3-p5; 6.2.7.2 p4,p6 | Three group-cancel cases by own alert; MDEA 4; 4xx reverts | **Wrong**: always alert-ind false | Priority.kt:173-195,201-209 / media.cpp:512-629 | Three cases and responses | M | McdataPriorityTest covers the old rule | Bench D.5.9, D.5.10 |
| D17 | 6.2.7.1 3)a); 6.2.8.1.1 3) | Alert with an in-session group upgrade | **Missing** | McdataMediaService.kt:597; App/DebugControl.kt `sds-session-priority` / media.cpp ~512 | alert parameter, MDEA 2 | S-M | No | Bench D.5.9, D.5.10 step 6 |
| D18 | 6.2.7.4 p2 3)b)ii)B) | Re-INVITE cancel with originated-by = self sets MDEA 1 | **Missing**; MESSAGE case Present | Priority.kt:110-120; A/alert/EmergencyAlerts.kt:575-596 / media_session.cpp | Handle in groupReceived | S | No | Bench |
| D19 | 6.2.8.3.2 5), .3.4, .3.5, .4.3 | Full MDEPP transitions | **Partial**: upgrade does not set MDEPP 3; refused cancel ignores the 4xx body | Priority.kt:216-221 / media.cpp:405-501 | Two fixes | S | McdataPriorityTest.theUsersPrivatePriorityChanges, extend | Unit |
| **D20** | 6.2.8.4.2 p2 1)-2) | One-to-one re-INVITE without emergency-ind changes nothing | **Wrong**: null treated as false (group path OK) | McdataMediaService.kt:777 / media_session.cpp ~152 | Three-valued test | S | No | Unit |
| D21 | 6.2.8.3.1.3, .3.2 3), .3.4-.3.8, 6.2.8.4.2-4, 6.2.8.1.18, 9.2.5.2.1.1 | One-to-one emergency alert, MDPEA machine | **Missing**; one-to-one alert refused, no mdpea | McdataMediaService.kt:500,602; Priority.kt / media.cpp:248,405-501, priority.cpp:72,124, pre_established.cpp:631-690 | Do in three parts: request/responses; cancel cases; INFO/release/pre-established | L | No | Mostly unit; lab for the basic flow |
| D22 | 6.2.8.3.7 | INFO package also `g.3gpp.mcdatainfo` (spec defect) | **Missing** | McdataMediaService.kt:671 / L/mcptt/incoming_calls.cpp:413-416 | Accept both names | S | No | Unit |
| D23 | 6.2.8.4.2 p2 2)a)iii) | User told whose alert was cancelled | **Missing** | as D20 / media_session.cpp ~152 | With D21 | S | No | Unit |
| D24 | 6.2.8.1.8 (and 6.2.8.3.1.1, .1.6, .1.10, 11.1 1)) | Emergency, imminent peril and alert only if the MCData profile allows | **Missing**: profile read only for location rules | A/client/LocationRuleProcedures.kt:107,120 / L/mcptt/priority.cpp:137,152 | McdataProfile + authorisation; pattern A/mcvideo/McvideoProfile.kt, McvideoAuthorisation.kt | M | No | Unit + lab |
| D30 | 16.2A.1.2 4)a),e) | Cancel another user's ad hoc alert | **Missing with its base**: no MCData ad hoc alert, sent or received | EmergencyAlerts.kt:179,190-194,510; App/alert/AlertCenter.kt; McdataInfo.kt / alert.cpp | Port MCPTT's; the base predates coverage-90 | M-L | No (MCData) | Bench D.7.10 |
| D31 | 16.2.1.1 p3 | Alert group: user's, else profile's, else latest group used, else refused | **Wrong**: selected, else first group | AlertCenter.kt `groupFor`; EmergencyAlerts.kt:405-406; App/Engine.kt:367 / alert.cpp:44, service.cpp:105,216,370 | Selection rule + last group | M | No | Bench 16.2.1.5 area alert |
| D32 | 16.2.1.2 p3 | Ambiguous cancel refused | **N/A**: app cancels each own alert by group | AlertCenter.kt `cancel` / alert.cpp:32 | None | - | - | - |
| D33 | 16.2.1.3 2) | Combined cancel notice keeps its alert part | **Present** | EmergencyAlerts.kt:540-553 / alert.cpp:167 | None | - | Not checked | Lab |

## Ad hoc and pre-established session

| Id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| D26 | 24.2.2.1.1 p1 | Ad hoc only if the service config allows | **Missing** | pattern A/documents/Documents.kt:184, A/client/McxClient.kt ~945 (MCPTT) / service.cpp:317 | Same for `<allow-adhoc-group-data-comn-support>` | S | No | Unit + lab |
| D27 | 24.2.5.1.1 | Ad hoc rejoin names the ad hoc group | **Missing**: no MCData rejoin | pattern A/mcptt/McpttService.kt:693 / media.cpp:132,215 | Keep session URI; rejoin command | M | No | Lab |
| **D28a** | 24.2.2.2.1 | (Android fault) | **Wrong**: `adhoc=`/`fa=` text used as the REFER entry URI when the session is usable | McdataMediaService.kt:470,519; PreEstablished.kt:243-252 | Go on demand for these targets | S | No | Lab |
| D28b | 24.2.2.2.1, 24.2.3.2.1, 24.2.4.2.1, 24.2.5.2.1 | Ad hoc SDS/FD within the session by REFER; the 2xx establishes it; REFER BYE | **Missing** | PreEstablished.kt:278 waits for an establish-success that does not come, :300 drops the BYE Reason; FdMedia never uses the session / pre_established.cpp:301-373, media.cpp:799,914 | Port; pattern A/mcptt/McpttPreSession.kt | L | No; Linux test_adhoc_refer.cpp is the model | Bench D.7.17 |
| D29 | 24.2.2.2.1 10); 24.2.2.1.1 5)e)ii) | Ad hoc target = the alert's group | **Missing** | McdataInfo.kt / media.cpp | Element + target; pattern MCPTT alert-group (McpttService.kt:646-659) | S-M | No | Lab |
| D36 | 18.3.4.1.2 1) | Unacceptable modification offer: 488 | **Partial**: re-INVITE ignores accept-types; UPDATE unchecked | PreEstablished.kt:340-345,409 / pre_established.cpp:78,496,611 | One check for both | S | No | Unit |

## Other

| Id | Clause | Linux now | Android | Evidence | Change | Effort | Test | Check |
|---|---|---|---|---|---|---|---|---|
| D25 | 10.2.2.1 p2, 10.2.4.1 | Content server from `<MCDataContentServerURI>` | **Missing** | FdService.kt:170 / file_distribution.cpp:58,186 | Read from D24 | S | No | Lab |
| D34 | 6.2.5.1 p2 4)c) | Location answer always has CurrentCoordinate | **Missing** (MCData) | A/location Reporter.kt:138-151, LocationClient.kt:118 / L/core/location.cpp:406 | Force it, MCData only | S | No | Bench 6.5.1 steps 24-25 |
| D35 | 20.2.1 p6 | IPCONN BYE Reason FAILURE_CAUSE;cause=1 | **Missing** | IpConnectivity.kt:340 / ipconn.cpp:124-127 | Add header | S | No | Unit |
| D38 | 22.2.1.3 p6 | Status of each alias given to the user | **Present in effect**: derivable from active/standing/takeOverPossible | A/mcptt/FunctionalAlias.kt `notified` / alert.cpp:351 | Optional: show it in debug status | S | Not checked | Lab |
| D39 | 22.2.1.2 p3 | Location lock survives an early NOTIFY | **Partial** (medium): an empty NOTIFY is harmless when no alias was active, but any change of the active set before the alias is active drops its lock | A/location/LocationRules.kt:302 `retainAll(after)` / alert.cpp:340 | Keep aliases still awaited | S | No | Unit; bench D.8.2 |
| D40 | 8.2.7 p4 | MCData group dynamic data parsed | **Missing with base** | McxClient.kt ~429 (MCDATA gives null); parser at A/client/ServiceProcedures.kt:299 / settings_affiliation.cpp:419 | ServiceProcedures for MCData | S-M | No (MCData) | Lab |
| D41 | - | PCK key log, pck-forget | **N/A**, lab-only | McdataProtection.kt:96 already has forget | None | - | - | - |
| D42 | 33.180 I_MESSAGE; 7.2.5 | Test-only on Linux | I_MESSAGE refusal **Present**, but a group INVITE with key-mgmt gets 488 without the warning; key download 7.2.5 not implemented (older gap) | McdataMediaService.kt:708-717; McdataService.kt:271-279; McxClient.kt ~2316 / test_mcdata_24282.cpp:795,920 | Optional | S | Not checked | Unit |
| D43 | annex D | Test-only: schema validation | **Undetermined**: element order looks right; leaf types not compared, no XSD test | McdataInfo.kt:66-103 / linux/tests/schemas/24.282 | Add an XSD test | S | No | Unit |

Not established:
- **FD success BYE:** Android sends no Reason (FdMedia.kt:80-82). Not compared with Linux.
- **Server diff:** I did not read the profiles.cpp diff or the tail of the mcdata.cpp diff (file date, file metadata). D24 and D37 could miss a detail.

Older gaps outside coverage-90: DEFERRED DATA REQUEST/list, 6.2.7.5.

## 74b73f0 (separate)
Its commit message says the Android client was not changed.
- **Acknowledged group calls** (Warning 111, INFO non-acknowledged-user): missing. No D item depends on it.
- **MCData ad hoc end-to-end security:** missing. Ad hoc is always in clear (McdataMediaService.kt:303, Adhoc.kt, FdMedia.kt:152), so protected ad hoc data from a Linux client cannot be opened. Android already has this for MCPTT and MCVideo (AdhocSecurity, `adhoc_security_groups`), which is reusable.
- **Dependency:** no D item strictly needs it. D12 and D28b touch the same key selection, so do D12 first. D27/D28b need it only with protected ad hoc peers.

## Shared Kotlin files
- **McdataMediaService.kt:** D9-D12, D14-D17, D20-D23, D27, D28. The main conflict point: one owner at a time.
- **Priority.kt:** D16-D21
- **Messages.kt, FdMessages.kt:** D1-D3 (D4-D7 build on them)
- **McdataService.kt:** D4, D8, D11
- **FdService.kt, FdMedia.kt:** D3, D5-D7, D14, D25, D28b, D37
- **PreEstablished.kt:** D21, D28, D36
- **McdataInfo.kt:** D29, D30
- **EmergencyAlerts.kt, AlertCenter.kt, Engine.kt:** D16-D18, D30, D31
- **McdataRules.kt:** D37; D26 possibly
- **McxClient.kt:** D26, D40
- **DebugControl.kt, McdataCommands.kt:** bench options (alert on upgrade/cancel, app/ext-app/reply, ad hoc alert and rejoin)

## Ordering
1. D12, D28a, D20, D1: independent and small.
2. D1/D2, then D3-D7, D10, D11.
3. D24 before D16 (the authorised-alert case), D17, D21, D25, D31.
4. **Unify MDEA before D16-D18.** It is held twice today: Priority.kt, and the EmergencyAlerts group store. Engine.kt:388 already shares that store with MCPTT; do the same for MCData.
5. D19/D20, then D21, then D22/D23.
6. D26, then D27 with D28b. D30, then D29, then D28b's alert target.
7. Any time: D14, D15, D34-D37, D39, D40, D43.

## Needed from the server
I found **no missing server function**. 7b294d1 has ad hoc within the pre-established session, MCData group dynamic data, ad hoc alerts and alert pass-on in a group upgrade. The phone never listening is fine: the server answers passive.

**Lab fixtures are needed**, or the new local checks will break S65, S72 and S84:
- D24/D31: Android lab MCData profiles need the MCData-group-call emergency and imminent peril initiation entries, One-To-One-EmergencyAlert and GroupEmergencyAlert.
- D26: the MCData service configuration needs `<adhoc-group-data-comn>` with support true (or a client override, like Linux `mcdata.adhoc_support`).

I did not check whether the lab generator already writes these.
