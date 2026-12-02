# Step 4 client fixes, agent F6: faults found on the SS emulator

Branch `fix-emu-faults` (from client main 8fed07b). Fix commits 967acce, d38608c (one wait per 480, 3 s). Specification: TS 24.379 V19.7.0.
Tests: linux/tests/test_private_states.cpp (ctest `private_states`), linux/tests/test_group_states.cpp (ctest
`group_states`). All 12 client ctest programs pass (openmcx-dev:0.5, against server main 8515cec).

| # | fault | spec item | fix (code) | test | result |
|---|---|---|---|---|---|
| 1 | after a 480 "175 call is forwarded" and no forwarding request, no forwarding private call response "fail" (P.4.16 steps 4, 9) | 11.1.1.2.1.1 and 11.1.1.2.2.1 (480 "175") 1) to 4) | await_forwarding_request (mcptt/private_services.cpp), armed on the 480 of the INVITE (private_call_response) and of the REFER (pre_session_refer_call); a forwarding request, before or after the 480, ends the wait; the time is mcptt.forwarding_request_wait_ms (default 10 s); the `<response-type>` is the annex F.1.2 value "forward-private-call-response" | test_forwarded_without_request | fixed |
| 1b | (found with 1) a 480 "175"/"191" to the REFER of a follow-up's call reported "fail" | 11.1.9.2.2 (and 11.1.8.2.2, 11.1.7.2.2) | pre_session_refer_call: such a 480 is a success, as on the INVITE path | (existing tests) | fixed |
| 2 | forwarded INVITE without `<called-functional-alias-URI>` from `<forwarding-target-orig-id>` (P.4.18 step 4) | 11.1.1.2.1.1 14C)e)ii)F); 11.1.1.2.2.1 8)c)ii)G)VI) | private_service_received reads `<forwarding-target-is-functional-alias>` from the MESSAGE body (the server's MCPTT-Info codec drops it); private_call_service_request sets the called alias for the call (also 14)c)ii)D): a MESSAGE's own `<called-functional-alias-URI>`) | test_forwarding_to_functional_alias | fixed |
| 3 | ad hoc group call re-INVITE over the pre-established session rejected 488 without a warning (P.6.7 step 24) | 17.2.2.2.2 -> 17.2.2.1.2 1)c), 2), 5b), 9)a) | the client refused the re-INVITE because it had no `<mcptt-calling-user-id>`, which 17.2.2.1.2 only displays (5b), "may"). Now accepted; Answer-Mode "Auto" with automatic answering gives 200 (OK) at once; every refusal of an ad hoc invitation (re-INVITE or INVITE) has a 4.4.2 warning (150, or 100 without security information for the preconfigured group) | test_adhoc_pre_session_offer | fixed (client); the emulator's re-INVITE also departs from the spec, see below |

Emulator note for 3: a conformant participating function (6.3.2.2.6.3 3)) copies the controlling function's MCPTT-Info,
which has `<mcptt-calling-user-id>` (17.4.2.1.1 NOTE 6, 6.3.3.1.2). It also sends no Answer-Mode in a re-INVITE
(6.3.2.2.6.3 NOTE 1: "A SIP re-INVITE request cannot include an Answer-Mode header field"). Under automatic commencement
it sends no re-INVITE at all (6.3.2.2.5.3). The SS stimulus in P.6.7 step 24 (mcss/mcptt.py pre_session_reinvite,
kind 'adhoc', answer_mode 'Auto') does all three differently.

## SS emulator re-verification

Image `openmcx-client:emu-fix-d38608c` on lab `mcptem`, suite worktree suite-h3 (branch emulator-type1 1b2fbdc), run
`results/mcptt-emu-step4-fix`:

| test | before (mcptt-emu-step4-5 / -3) | after | the items |
|---|---|---|---|
| P.4.16 | Fail (steps 4, 9: no MESSAGE) | Fail (step 5 only) | steps 4 and 9 pass (the "fail" MESSAGE 3 s after each 480). Step 5 fails because of the suite: steps 3 and 8 (`wait=30`, no action) are not window boundaries, so mcvc/runner.py skips their wait. The pre-established session INVITE of step 5 (frame 484) then comes before the client's MESSAGE (frame 494). Step 4 matches the MESSAGE after that INVITE, and step 5 finds no INVITE after it |
| P.4.18 | Fail (step 4) | Pass | step 4 `<called-functional-alias-URI>` = `<forwarding-target-orig-id>` |
| P.6.7 | Fail (step 24: 488, no warning) | Pass | step 24: 200 (OK) to the re-INVITE |
