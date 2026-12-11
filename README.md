```
  ___                   __  __  ____ ____
 / _ \ _ __   ___ _ __ |  \/  |/ ___/ ___|
| | | | '_ \ / _ \ '_ \| |\/| | |   \___ \
| |_| | |_) |  __/ | | | |  | | |___ ___) |
 \___/| .__/ \___|_| |_|_|  |_|\____|____/
      |_|
```

# The OpenMCS clients — 3GPP Release 19 MCx clients

The project **OpenMCS** implements **3GPP Release 19 mission-critical services (MCx)** for an IP network. This
repository holds its **clients**: an Android app for phones, a dispatcher position in the browser, and `mcx-client`,
a headless Linux MC UE that the server's lab scenarios drive. All three speak **MCPTT** (mission-critical push to
talk), **MCData** (mission-critical data) and **MCVideo** (mission-critical video) on-network, written from the
3GPP Release 19 specifications. Off-network (ProSe) operation is outside this build.

This is the **standalone edition**: the clients work in one MC system. Interconnection between MC systems and
migration to a partner system are not part of it. The servers are in
[openmcs-server](https://github.com/openMCS/openmcs-server) and MCX Admin, which provisions and activates the
clients, in [openmcs-admin](https://github.com/openMCS/openmcs-admin).

**Containerised** Linux client and dispatcher (Docker); the **Android** app for Android 11 and later (tested on Android 13 and 16 phones, an Android 11 emulator and Android 12 containers), built in Docker
too ([building](docs/DEVELOPER_GUIDE.md#81-build)).

**Try it**: [Tutorial 1: MCX over WLAN with the Android app](https://github.com/openMCS/openmcs-server/blob/main/tutorials/end-to-end/01-mcx-over-wlan-android/README.md)
puts the app on two phones against the system from the Docker Hub images, and
[Tutorial 2](https://github.com/openMCS/openmcs-server/blob/main/tutorials/end-to-end/02-dispatcher-with-android/README.md) adds the
dispatcher position ([all tutorials](https://github.com/openMCS/openmcs-server/blob/main/tutorials/README.md)). The
ready-built app is [`android/apk/openmcx-client-v1.apk`](android/apk), release 1.0.0, which needs Android 13 or later (on
Android 11 and 12 its activation fails); [`openmcx-client-develop.apk`](android/apk), the `main` branch with the `develop`
images, runs on Android 11 and later.

It is not an interoperability-certified implementation: see the limits in each client's documentation.

## Clients

### Android app ([`android/`](android))

- Start-up as TS 24.482 and TS 24.484 describe: OIDC with PKCE, activation from an MCX Admin link or QR code, the
  CMS user profiles and service configuration, the GMS group documents, registration and service authorisation
- MCPTT private calls (automatic, manual and forced commencement), prearranged and ad hoc group calls, floor control
  with AMR-WB speech
- Emergency and imminent-peril calls, emergency alerts and their cancellation
- Functional aliases in MCPTT, MCVideo and MCData: activation, take-over and deactivation, an alias presented on calls
  and messages, calls and short data to an alias
- MCData short data (one-to-one and group, with delivery and read notifications) and file distribution
- MCVideo private, group and chat calls, push and pull, ambient viewing, camera switching, protected video
- Location reporting; calls through Android's telecom stack; one outbound TLS flow (RFC 5626), the phone never listens

### Dispatcher ([`dispatcher/`](dispatcher))

- A position in the browser, bound to MCX Admin: activation from a link, operator sign-in and sign-out
- Group calls (normal, imminent peril, emergency) with hold to talk on the browser microphone, private calls
- Emergency alerts, SDS one-to-one and group, file distribution
- Runs `mcx-client` as its engine; on the operator's computer or another one on the network

### Linux client `mcx-client` ([`linux/`](linux))

- Every MCPTT, MCData and MCVideo procedure the OpenMCS servers support, driven by commands: the client of the
  server's automated lab scenarios
- MCPTT group, private, ad hoc, broadcast and remotely initiated calls, ambient listening, call-back, transfer and
  forwarding, functional aliases, regroups, pre-established sessions
- MCData SDS over the signalling and media planes, file distribution, IP connectivity, enhanced status, message store
  and notification channels
- MCVideo with transmission and reception control, video push and pull, ambient viewing, remote transmission
- Emergency and imminent-peril communications, alerts, location, end-to-end protection (GMK, PCK, XML signalling)

## Documentation

- **[Developer guide](docs/DEVELOPER_GUIDE.md)**: architecture of the three clients, request flow, state machines and how to add or fix a procedure
- **[Android app](android/README.md)**: features, build, labs and tests; [wire contracts](android/docs/wire), [conformance](android/docs/CONFORMANCE.md), [test report](android/docs/TEST_REPORT.md)
- **[Dispatcher](dispatcher/README.md)**: scope, limits, API and labs
- **[mcx-agent](agent/README.md)**: MCData for AI agents over MCP and a CLI; [build your first agent](https://github.com/openMCS/openmcs-server/blob/main/tutorials/agents/02-first-agent/README.md), [API contract](agent/API.md)
- **[Linux client feature list](linux/docs/FEATURES.md)** and [coding style](linux/docs/CODING_STYLE.md)
- **[Tutorials](https://github.com/openMCS/openmcs-server/blob/main/tutorials/README.md)**: the Android app and the dispatcher end to end, the Linux client in unit tests
- **[3GPP correction candidates](https://github.com/openMCS/openmcs-server/blob/main/docs/3GPP_CORRECTION_CANDIDATES.pdf)**: Release 19, AI-assisted review, awaiting expert confirmation

## Licence

The OpenMCS clients are licensed under the [GNU Affero General Public License v3.0 or later](LICENSE).
Third-party software and its licences: [NOTICE](NOTICE).

Contact: [contact@openmcx.com](mailto:contact@openmcx.com)
