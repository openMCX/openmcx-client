# Step 4 client fixes, agent F2: private call and location with an implicit floor request

Branch `step4-fix-private` (from client main a365184). Fix commit 2a78094. Specification: TS 24.379 V19.7.0.
Tests: linux/tests/test_private_states.cpp (ctest `private_states`). All 12 client ctest programs pass
(openmcx-dev:0.5, against server main 5f50cfa). Negative control: the 27 new or changed checks were built against
the client sources of a365184 and all 27 fail there.

| # | fault | spec item | fix (code) | test | result |
|---|---|---|---|---|---|
| 1 | a ringing first-to-answer call is forwarded (forwarding MESSAGE + 480 "175"), P.4.8 step 14 | 11.1.1.2.1.2 8)b) | `forward` command refuses a first-to-answer call (mcptt/private_services.cpp) | test_first_to_answer_not_forwarded | fixed |
| 2a | forwarded INVITE without `<forwarding-immediate-list>` / `<forwarding-other-list>`, P.4.11 steps 4, 9 | 11.1.1.2.1.1 14C)b), c), e)ii)C), D) | the forwarding request appends its entry to the forwarded call's lists (next_forwarding_lists_); private_call_parts writes both lists into the MCPTT-Info `<anyExt>` (add_forwarding_lists) | test_forwarding_lists_cached | fixed |
| 2b | REFER over the pre-established session without the `<forwarding-other-list>` entry, P.4.14 step 31 | 11.1.1.2.2.1 8)c)ii)F), G)III), IV) | same code path (private_call_parts) | test_forwarding_lists_cached (REFER part) | fixed |
| 2c | lists not cached while the request is pending (unit-test faults) | 11.1.1.2.1.1 14C)d); 11.1.1.2.2.1 8)c)ii)G)I) | Client::forwarding_lists_: the lists of the request last sent, cleared on a final response other than 480 "175"/"191" | test_forwarding_lists_cached | fixed (client_fault checks now normal checks) |
| 3a | emergency private upgrade re-INVITE with implicit floor request lacks location-info, P.4.13 step 5 | 11.1.1.2.1.5 4)a), 4)b) | change_private_priority: with_talking_location(parts, implicit) | test_private_location_with_implicit_request | fixed |
| 3b | emergency private call REFER over the session lacks location-info, P.4.14 step 12 | 11.1.1.2.2.1 13)a)-c) | private_call REFER path: with_talking_location when implicit and the session was not established with an implicit floor request | test_private_location_with_implicit_request | fixed |
| 3c | group upgrade re-INVITE lacks location-info (emulator evidence, P.12.2) | 10.1.1.2.1.3 7)a); 10.1.2.2.1.4 7)a), 7)b) | change_priority (active call): with_talking_location(info_parts(info), implicit) | test_group_location_with_implicit_request | fixed |
| 4 | no transfer response after the transfer leg got 480 "175", P.4.4 step 4 | 11.1.8.2.2 (response) 1) | root cause (capture frames 552, 556): the real participating function sends the forwarding request for the transfer target before its 480; the request replaced the transfer follow-up. Now a forwarding request whose `<forwarded-by-mcptt-id>` is the pending follow-up's target reports that follow-up as a success first (clauses 11.1.1.3.2 4)b)-c), 6.3.2.6 1)c)i)D)) | test_transfer_leg_forwarded (both orders) | fixed |
| 5 | busy client rejects a private / ambient listening INVITE 486 without a Warning header field | 11.1.1.2.1.2 2); 11.1.6.2.1.2 2)a)i) | 486 with `Warning: 399 mcx "124 maximum number of private calls reached"` (table 4.4.2-2) when busy in another call; also for a first-to-answer INVITE (8)c) 486, step 2) warning) | test_busy_rejection | fixed |
| 6 | emergency private call cancel from MPEA 2 stays MPEA 2 | 6.2.8.3.6 2)b) | MPEA 4 from any MPEA other than MPEA 1 | test_emergency_private_call_cancel | fixed (client_fault -> check) |
| 7 | downgrade re-INVITE leaves MPEA 3 and MEPC 3 | 11.1.1.2.1.3 2)a)iii)B), 2)c) | update_private_priority on `<emergency-ind>` false: MPEA 1 for `<originated-by>` this user, MEPC 3 -> MEPC 1 | test_private_call_reinvite | fixed (client_fault -> check) |
| 8 | PCCB requesting entry deleted on the 180 | 11.1.5.2.3 p2 | entry deleted when the 200 (OK) is sent: at once (automatic) or in answer_command (manual); kept for a declined call | test_callback_fulfilment | fixed (client_fault -> check) |

## Readings of the text

- 14C)b), c) "an entry containing the MCPTT ID of the forwarded MCPTT user": the entry's `<uri-entry>` is the user whose
  call is forwarded, the request's `<forwarded-by-mcptt-id>` (6.3.2.6 1)c)i)D): the called user). The same ID is also
  item ii) of the entry's `<anyExt>`, so either reading puts it in the entry.
- 14C)d) caches the lists "until a final response for the SIP INVITE is received", yet the forwarding request that
  appends to them is acted on after that final response (the 480 "175 call is forwarded", clause 11.1.1.2.1.1 "On
  receiving of a SIP 480 ... 175"). The client keeps the cache past a 480 with warning 175 or 191 and drops it on any
  other final response; every new call request replaces it.
- Warning text for a busy client: table 4.4.2-2 has no "busy" text; 124 "maximum number of private calls reached" is
  the one matching step 1)a) (<MaxCall> exceeded). The client does not implement <allow-failure-restriction> (480
  without a warning).

## Not done here

- The REFER's cache is not cleared on the REFER's final response (pre_established.cpp is F1's): every new call request
  replaces the cache, so a stale one is never sent.
- docs/STEP4_UNIT_TESTS.md "Counts" line left as it was (F1 changes the same line); after this branch alone: client
  fault 18, unit test added 203.
- No real-server rerun (no labs for this agent).
