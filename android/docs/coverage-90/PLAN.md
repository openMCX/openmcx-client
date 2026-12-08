# Plan: the coverage-90 Linux client changes in the Android client

Branch `conformance-90-android` in openmcx-client and openmcx-server, both from the merged local main (client f6324d6,
server 1f85ae6). Source: client commits 3ae6824, 58ef180, c175bd3, fcb6aba, and the libmcx parts of server commits
96a4c96, 028010e, a834e73, 7b294d1. Baseline: 757 core unit tests, all passing.

The items (P = MCPTT, V = MCVideo, D = MCData), with clauses, files and evidence, are in
[MCPTT_AUDIT.md](MCPTT_AUDIT.md), [MCVIDEO_AUDIT.md](MCVIDEO_AUDIT.md) and [MCDATA_AUDIT.md](MCDATA_AUDIT.md). They come
from reading the code; the clause is re-read in the spec, and the fault reproduced by a failing test, before each change.
73 items are ported: 7 MCPTT, 29 MCVideo, 37 MCData.

## Phases

| Phase | Items | Size |
|---|---|---|
| 0. Faults in today's behaviour | D12 (session SDS in clear), V1 (server push/pull on a protected lab), V35's 200 (valid MESSAGE answered 488), D28a, D20, D1 | S |
| 1a. MCPTT | P5, P4, P6, P8; P2 (with X3, X4), P1; P7 | M |
| 1b. MCVideo transmission control | V9's test, V2, V15, V3, V11-V14 | M |
| 1c. MCData messages and files | D2-D11, D14, D15, D37 | M |
| 2a. MCVideo calls and priority states | V21-V26, V40; then V27 + V34, V28-V33, rest of V35, V36, V37 | L |
| 2b. MCData rights and priority | D24, one MDEA store, D16-D19, D31, D21-D23, D25, D26 | L |
| 3a. MCVideo features | V18, V20; V39 (pre-established session) | L |
| 3b. MCData ad hoc | D30, D29, D27, D28b; D34-D36, D39, D40 | L |
| 4. Verification | below | M |

Phases run in order; the parts of one phase run in parallel, each on its own sub-branch and worktree, merged into
`conformance-90-android` when its tests pass. They are cut so that one part owns each large file (McpttService,
McvideoService, McdataMediaService). EmergencyAlerts, PriorityStates, McxClient and DebugControl are shared between
2a and 2b, and 3a and 3b: keep those edits small, merge the a part first.

## Server branch

No server function is missing, and the server binaries of the branch are those of `openmcx-all:cov90-merge-d24151c`.
Lab fixtures: the new checks of D24, D26, D31, V18, V20, V23 need the rights in the lab users' profiles and service
configuration, or existing scenarios (S65, S72, S84) break; V39 needs `pre_session_adhoc_reinvite`. Check what
`tools/prepare-prearranged-test.py` writes already before phase 2.

## Verification

- Each item: a unit test that fails before the change; the core tests pass before each merge.
- After phase 0: the Android regression (`tools/regress.py --all --server-tree` the server branch), as the lab baseline.
- After each later phase: the regression units of the services touched; at the end `--all`, and the MCPTT, MCVideo and
  MCData conformance suite on the Android client compared with the last Android run.
- Phase 4 adds the schema tests of the MCVideo and MCData bodies (V17, D43; schemas in linux/tests/schemas) and updates
  CONFORMANCE.md, VIDEO.md, PARITY_PLAN.md and TEST_REPORT.md.
- P8 needs one line in the suite's Android adapter (FLOOR_EVENTS). P7 can only be unit tested: the server refuses a
  call on a regrouped group.

## Not included

Not coverage-90 changes: end-to-end security of MCData ad hoc communications and acknowledged group calls (main,
74b73f0; Android cannot open protected ad hoc data a Linux client sends), X1, X2, X5, X6, MCVideo regroup. Lab-only
Linux commands (PCK key log).
