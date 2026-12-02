# Step 4 client fix C7: remote group selection without an affiliation status subscription (suite P.12.15)

Branch `fix-affil-resubscribe` (from client main 0fef79b). Fix commit 56aedc2. Specification: TS 24.379 V19.7.0
(TS 24.281 V19.6.0 for MCVideo, same code). Test: linux/tests/test_group_states.cpp
`test_remote_selection_affiliation_subscription` (ctest `group_states`). All 12 client ctest programs pass
(openmcx-dev:0.5, against server main 402505e). Image `openmcx-client:fix-c7-56aedc2`.

| # | fault | spec item | fix (code) | test | result |
|---|---|---|---|---|---|
| 1 | P.12.15 (real bench `mcptt-real-bench-20261201`): the client's own affiliation status subscription had ended (in-dialog SUBSCRIBE Expires 0, then the terminating NOTIFY). The group selection change request with `<affiliation-required>` "true" was answered 200 and got a PUBLISH, but no SUBSCRIBE. The NOTIFY with the PUBLISH's `<p-id>` never came, so no change and no group selection change response were sent | 10.1.4.2.2 1)b) -> 9.2.1.3; then 1)c), 2), 3) | core/group_selection.cpp: `selection_subscribed` (own subscription in force) and `selection_subscribe` (initial SUBSCRIBE of 9.2.1.3 / 8.2.1.3, then the PUBLISH of 1)a) once granted). A refused SUBSCRIBE: PUBLISH, then response "fail". `subscribe_affiliation` / `mcvideo_subscribe` take an optional granted callback | subscription ended -> SUBSCRIBE, then PUBLISH; a NOTIFY without the p-id or with another one waits; the matching one gives "success". With a subscription in force: PUBLISH only. SUBSCRIBE refused: PUBLISH and "fail" | fixed |
| 2 | (found with 1) after a 412 to the affiliation PUBLISH, the client sent the PUBLISH again with a new `<p-id>`, but the selection still waited for the old one: no response | 10.1.4.2.2 1)c) (with RFC 3903 section 5) | mcptt/service.cpp `affiliate()`: the pending selection takes the new PUBLISH's p-id | 412, then a new PUBLISH and its NOTIFY: "success" | fixed |

Reading of 1)b): "if the MCPTT client has not already invoked the procedures of clause 9.2.1.3" is taken as "holds
no subscription of clause 9.2.1.3 in force". The only way 9.2.1.3 delivers the NOTIFY that step 1)c) waits for is a
live subscription. A subscription that ended (de-subscribed with Expires 0, terminated by the server, or refused)
delivers nothing, so it does not count as invoked. The order (SUBSCRIBE granted, then PUBLISH) follows from 1)c) with
9.2.2.2.5: the server sends the NOTIFY with the PUBLISH's `<p-id>` only to the subscriptions it holds when it handles
that PUBLISH.

Response in every branch of 10.1.4.2.2: affiliation not required (2) then 3)); affiliation required with success,
failure (refused PUBLISH), refused SUBSCRIBE, or a 412 and a new PUBLISH; the change in 2)a) failing ("fail"). Each
branch ends in the response of step 3). Two cases send no response. (a) The request has no
`<mcptt-calling-user-id>` or `<mcptt-calling-group-id>`: 3)d) and 3)e)i) cannot be built from it. (b) The awaited
NOTIFY never comes, for example the server does not notify or the subscription ends while the client waits. The spec
defines no timer for that, and none was added.
