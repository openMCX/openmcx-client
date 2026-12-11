# Contributing to the OpenMCS (formerly OpenMCX) clients

Thank you for helping. This file says how a change gets into openmcs-client: the Linux client, the dispatcher and the
Android app. How the code works is in the [developer guide](DEVELOPER_GUIDE.md); the same steps for every OpenMCS
repository are on [openmcs.com/community/contribute](https://openmcs.com/community/contribute/).

## 1. Before you start

- For anything larger than a small fix, open an issue first, or write to contact@openmcs.com, so the approach is agreed
  before you spend time on it.
- Read the [developer guide](DEVELOPER_GUIDE.md) for the client you want to change, and the README of that client:
  [Linux](../linux/README.md), [dispatcher](../dispatcher/README.md), [Android](../android/README.md).
- The clients build and are tested against [openmcs-server](https://github.com/openMCS/openmcs-server), checked out
  beside this repository (`../openmcs-server`).

## 2. Contributor licence agreement

A pull request can be merged only once its author is covered by a signed contributor licence agreement. Sign once; it
covers every OpenMCS repository.

- [Individual CLA](https://openmcs.com/community/contribute/cla-individual/): you contribute on your own behalf.
- [Entity CLA](https://openmcs.com/community/contribute/cla-entity/): an organisation lets its people contribute and
  lists who is covered.

## 3. Build

Docker is the only build requirement; nothing is installed on the host
([developer guide section 8.1](DEVELOPER_GUIDE.md#81-build)):

```bash
linux/tools/build-image -t openmcx-client:<tag> [--server <openmcs-server checkout>]
docker build -t openmcx-dispatcher:<tag> --build-arg CLIENT_IMAGE=openmcx-client:<tag> dispatcher
android/tools/gradle-docker.sh :app:assembleDebug
```

## 4. Tests

How the clients are tested is in the [developer guide, section 7](DEVELOPER_GUIDE.md#7-testing).

### Required: the regression test

The behaviour of the clients is tested by the regression of
[openmcs-server](https://github.com/openMCS/openmcs-server), which starts the servers and several client containers per
lab and checks the clients' state and the messages on the wire. Run it with the client image built from your change,
and report its result in the pull request:

```bash
# in openmcs-server, beside this repository
tools/fetch-dependencies.py
tools/regress.py --images <tag> --client-image openmcx-client:<your tag> --all --transport both --jobs 2
```

For a change to the Android app, add `--android <this checkout>` to run the Android regression as well. While you work,
`--select smoke` or `--select =<lab>` runs a part of the matrix; run the full regression before you open the pull
request. For a new procedure, add a scenario in openmcs-server that covers it, including the negative case.

## 5. Style

- Follow the OpenMCS coding style (openmcs-server `docs/CODING_STYLE.md`) with the same `.clang-format`, `.clang-tidy`
  and `ruff.toml` ([developer guide section 8.2](DEVELOPER_GUIDE.md#82-coding-style)). `linux/tools/format
  [--check]` and `linux/tools/lint [--strict] [cpp|py]` run in the `openmcx-lint` image.
- Cite the specification: the file header names the specifications and versions, and every function names the deepest
  clause it implements. Mark deviations and gaps as the guide shows.
- Follow the Release 19 text; where the code must differ, mark the deviation
  ([section 8.3](DEVELOPER_GUIDE.md#83-strict-3gpp-compliance)).

## 6. Commits and pull requests

- Work on a branch off `main`.
- A commit subject starts with the area and says what the client now does, with the clause when it helps, for example
  `linux: MCVideo transmission end on-network with Transmission end request (TS 24.581 6.2.4.5.3)`. Areas in use:
  `linux:`, `Android:`, `Android APK:`, `Dispatcher page:`, `Clients:`, `README:`, `Docs:`.
- The pull request says what changed, why, and which tests and labs you ran. A maintainer reviews it; once accepted it
  is merged to `main`.

## 7. Licence

The OpenMCS clients are licensed under the GNU Affero General Public License v3 ([LICENSE](../LICENSE), [NOTICE](../NOTICE)).
Your contribution is distributed under the same licence, and under the terms of the contributor licence agreement you
signed.

## 8. Questions

Open an issue, or write to contact@openmcs.com.
