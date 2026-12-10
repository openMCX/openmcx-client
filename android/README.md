# The OpenMCX client for Android

A native Android MC UE: an MCPTT client and an MCData client (with MCVideo, alerts and location, see the feature
documents) sharing one SIP registration, on-network, written from the 3GPP Release 19 specifications, for the
[openmcx-server](https://github.com/openMCX/openmcx-server) servers. It shares no code with the Linux client
(`../linux`) and is not tested against it, except as an optional reference client in video labs. It is not an
interoperability-certified implementation.

| Feature | Procedure |
|---|---|
| MCPTT private call | TS 24.379 §11.1.1.2.1; automatic and manual commencement, and forced commencement where policy allows it |
| MCPTT prearranged group call | TS 24.379 §10.1.1.2.1 |
| MCPTT ad hoc group call | TS 24.379 §17.2 |
| MCData short data service | TS 24.282 §9.2.2, one-to-one and group, with delivery and read notifications (§9.2.1.3, §12.2); over the media plane (MSRP, the phone as the active endpoint): long messages, SDS sessions, files, their emergency and imminent peril and their release (§9.2.3, §9.2.4, §10.2.5, §13.2; [CONFORMANCE.md](docs/CONFORMANCE.md#mcdata-media-plane-phase-4)) |
| Pre-established sessions | MCPTT (TS 24.379 §8: calls by REFER, received by Connect, re-INVITE or INVITE with Replaces) and MCData (TS 24.282 §18.3, §9.2.5: SDS and SDS sessions by REFER, emergency included); host candidates only, the phone still never listens ([CONFORMANCE.md](docs/CONFORMANCE.md#pre-established-sessions-phase-5)) |
| MCData file distribution, MCVideo, emergency alerts, location | [ATTACHMENTS.md](docs/ATTACHMENTS.md), [VIDEO.md](docs/VIDEO.md), [ALERTS.md](docs/ALERTS.md), [LOCATION.md](docs/LOCATION.md) |
| Start-up | OIDC with PKCE (TS 24.482), CMS user profile and GMS group documents, REGISTER, service authorisation by PUBLISH poc-settings, affiliation |
| Floor control | TS 24.380 floor participant; AMR-WB speech (RFC 4867) through the platform codec |
| Transport | One outbound TLS flow with mutual authentication and CRLF keepalives (RFC 5626). The phone never listens for SIP |

What the servers expect on the wire, clause by clause, is in the wire contracts: [start-up](docs/wire/phase1-startup.md),
[MCPTT](docs/wire/phase2-mcptt.md) and [MCData](docs/wire/phase3-mcdata.md).
[CONFORMANCE.md](docs/CONFORMANCE.md) maps requirements to code and evidence. [TEST_REPORT.md](docs/TEST_REPORT.md) has the
results. [SIP_CORE_FLOW_REUSE.md](docs/SIP_CORE_FLOW_REUSE.md) explains why the SIP core must reuse this client's flow, and
how OpenMCX does it. [PHONE.md](docs/PHONE.md) sets up a real phone on your Wi-Fi against the lab.

## Design

- **Outbound-only connectivity.** The phone never listens for SIP. It opens one TLS flow to the SIP core, registers with
  `+sip.instance` and `reg-id` (RFC 5626), and keeps the flow alive with CRLF keepalives. Every request to the phone,
  in-dialog ones included, comes back over that flow. If the flow fails, the client re-registers on a new one. Media
  stays UDP.
- **Android is the platform, not a host.** A foreground service owns the protocol engine. Calls go through Android's
  telecom stack (Jetpack `core-telecom`). Network changes, Doze, process death and permissions are handled.
- **A testable core.** `core` is pure Kotlin on the JVM with no Android imports. Everything that touches the platform
  (sockets and TLS material, codec, audio, storage, clock) sits behind interfaces that `app` implements.
- **Real identity and provisioning.** OIDC authorization code with PKCE in a Custom Tab (RFC 8252, loopback redirect).
  The lab's direct credential post is kept only as a debug-build login for automated tests. The client key lives in
  the Android Keystore. Configuration is bootstrapped from a provisioning bundle and then from the CMS.

## Layout

This directory is `android/` of the openmcx-client repository; the openmcx-server checkout is expected beside it
(`../../openmcx-server`).

| Path | Contents |
|---|---|
| `core` | The protocol engine, in pure Kotlin on the JVM with no Android imports: SIP (`sip/`), bodies (`body/`), SDP (`sdp/`), HTTP, IdMS and documents, MCPTT (`mcptt/`: SDP, floor codec and participant, media session, calls), MCData (`mcdata/`: clause 15 codec, SDS and file distribution), media (`media/`: RTP, AMR-WB packing, jitter buffer, WAV) and the client (`client/`: start-up, refreshes and recovery) |
| `app` | The Android app. It holds the foreground service and engine, MediaCodec AMR-WB and audio devices, the Keystore client certificate, telecom (core-telecom), notifications, PTT inputs, SQLite history, the Compose UI, a Custom Tab login and a debug-only control endpoint |
| `tools` | `gradle-docker.sh` (Dockerised Gradle), `build-image/` (the build image), `instrumented-test.sh` |
| `lab/androidlab.py` | Builds a lab: the OpenMCX servers with redroid (Android 15) containers as the MC UEs, or real phones |
| `lab/nettools`, `lab/capture` | Helper images: nftables and tc for coverage loss and impairment in a client's network namespace; packet capture |
| `tests/` | `scenarios.py` (end-to-end S1-S24), `video.py`, `attachments.py` (phone labs) and `test_androidlab.py` (unit tests of the lab tool) |
| `docs/` | Feature documents, wire contracts, conformance matrix and test report |

## Build

Builds run in Docker; nothing is installed on the host. `tools/gradle-docker.sh` builds the image from
`tools/build-image/Dockerfile` (Temurin JDK 17, Android SDK platform 37, build-tools 37) on first use, keeps the
Gradle cache in the `mcx-android-gradle` volume, and signs debug APKs with the host's `~/.android/debug.keystore`
so they install over existing builds with `adb install -r` (no key is stored in this repository).

```bash
tools/gradle-docker.sh :core:test              # JVM unit tests
tools/gradle-docker.sh :app:assembleDebug      # app/build/outputs/apk/debug/app-debug.apk
tools/instrumented-test.sh <adb-serial>   # instrumented tests (codec, UI, telecom, browser login); leaves the app installed
```

## Run against the OpenMCX servers

Build the server images in `../../openmcx-server` first (`tools/build-images`, see its `docs/BUILD.md`; the lab uses the
images `openmcx-all:0.1`, Kamailio and the user database named by its compose file, or pass `--server-image`). For a
reference client (`--reference-client`), build the client image with `../linux/tools/build-image --server ../../openmcx-server`
and pass it with `--client-image`.

Host prerequisites for redroid and the impairment tests (the lab tools cannot do these without root):

```bash
sudo modprobe binder_linux devices=binder,hwbinder,vndbinder
sudo modprobe sch_netem
DOCKER_BUILDKIT=0 docker build -t mcx-nettools:1 lab/nettools
```

Then:

```bash
lab/androidlab.py create --name a1          # the OpenMCX fixture, provisioning bundles
lab/androidlab.py up a1                     # servers and three redroid clients; installs and provisions the APK
lab/androidlab.py exec a1 client-a status
tests/scenarios.py a1               # S1-S11; results in lab/run/a1/android-scenarios.json
lab/androidlab.py down a1                   # logs the phones off first, then removes the lab and lab/run/a1 (--keep keeps it)
```

The whole set of scenarios, each unit on a fresh lab with a summary: `tools/regress.py` ([docs/REGRESSION.md](docs/REGRESSION.md)).

In the lab, `client-a` is alice, `client-b` is bob and `client-c` is client-c. All three are members of
`sip:operations@mcx.test`. Each redroid container is on the lab network under the reference client's hostname, with its
own address. That matters because the MCPTT server checks the SDP address against the resolved host and does not handle
NAT.

### The SIP core and flow reuse

An outbound-only client needs requests sent back over the flow it registered on. The OpenMCX Kamailio configuration does
this for RFC 5626 clients (a registration with `+sip.instance` or `reg-id`, Contacts with `ob`), with
`fix_nated_register`, `add_contact_alias`, `handle_ruri_alias` and `set_forward_no_connect`; listening clients are
still reached at their Contact. `androidlab.py` uses that configuration unchanged, so `--openmcx` names the openmcx-server
checkout (default `../../openmcx-server`) whose configuration is used. The
client uses a random `.invalid` host in Via and Contact, so the SIP core always adds the alias.

### Debug control endpoint

Debug builds listen on the abstract socket `@mcxclient-control` for one JSON request per line
(`{"cmd": "...", "args": [...]}`). `androidlab.py exec` forwards to it over adb. Release builds have no endpoint.

| Command | Action |
|---|---|
| `status` | Phase, registration, authorisation and affiliation per service, calls (with floor events and payload hashes per talk burst), SDS inbox and outbox |
| `events [N]` | The last N client events, including the SIP start lines |
| `private <mcptt-id> [auto\|manual\|force] [no-floor] [emergency [alert]] [implicit\|explicit] [granted] [<wav>]`, `group [<group>] [emergency\|imminent] [implicit\|explicit] [granted] [<wav>]`, `adhoc <id> <id>…` | Place a call; `implicit` requests the floor in the INVITE (TS 24.380 §14.2.5), `granted` adds `mc_granted` (§14.2.4), the WAV is the burst sent once granted; without either, `mcptt.implicit_floor_request` and `mcptt.offer_granted` decide |
| `answer`, `reject`, `hangup` | Call control |
| `tamper-next-pck [off]` | Test aid: the next first-to-answer answer's I_MESSAGE is altered, so that the caller's authentication of it fails (TS 24.379 §11.1.1.2.1.1 200 (OK) step 2) d), §11.1.1.2.2.1 re-INVITE step 1) a) iv)) |
| `first-to-answer <mcptt-id> <mcptt-id>… [emergency] [no-floor]` | First-to-answer call (TS 24.379 §11.1.1.2.1.1) |
| `chat [<group>] [emergency\|imminent]`, `rejoin [chat\|adhoc]` | Join a chat group call (§10.1.2.2.1.1), leave with `hangup`; join again, or rejoin the ad hoc call left (§17.2.5.1.1) |
| `broadcast [<group>] [emergency\|imminent]` | Broadcast group call (§6.2.8.2) |
| `adhoc [broadcast] [emergency\|imminent] <id>…\|criteria <criteria>`, `adhoc [emergency\|imminent] alert-group [<ad hoc group>]`, `adhoc-modify add\|remove <mcptt-id>…`, `adhoc-modify criteria <criteria>`, `adhoc-leave`, `adhoc-release` | Ad hoc call to users or by criteria (§17.2.2.1.1; emergency §6.2.8.1.21, imminent peril §6.2.8.1.25; over the pre-established session §17.2.2.2.1 when there is one) or, with `alert-group`, to the ad hoc group of an ad hoc group emergency alert (step 10 NOTE 1: this user's own alert's group, else the received one's), its modification (§17.2.6.1.1), leave (§17.2.4.1.1) and release (§17.2.3.1.1) |
| `conference-subscribe [fetch]`, `conference-unsubscribe` | The conference event package of the current group call (§10.1.3.2): subscribe (made at once with `mcptt.conference_auto_subscribe`, the default), fetch the state once, or end the subscription; `status` shows each call's `conference` (`subscribed`, `participants`) |
| `floor-priority <0..255>\|none` | The floor priority offered in group calls (TS 24.380 §14.3.3) |
| `ambient remote\|local <mcptt-id>`, `ambient-source <wav>\|none` | Ambient listening call (TS 24.379 §11.1.6.2.1.1): listen to the user (remote-init) or be listened to (local-init); what this phone sends when it is listened to |
| `callback <mcptt-id> [low\|normal\|high]`, `callback-cancel <mcptt-id>`, `callback-fulfil <mcptt-id>` | Call-back request and its cancel (§11.1.5.2.1); call back a received request (§11.1.5.2.3) |
| `remote-call <remote-id> <target-id> [auto\|manual\|force-auto] [silent] [priority=<ns.value>]`, `remote-group-call <remote-id> <group> [silent] [priority=<ns.value>]` | Ask another user's phone to place a private (§11.1.7.2.1) or group call (§10.1.5.2.1) |
| `transfer <mcptt-id> [fa]`, `transfer <mcptt-id> announced\|complete\|cancel`, `forward <mcptt-id> [fa]` | Transfer the established private call (§11.1.8.2.1); announce it: hold the call and call the target, or re-INVITE the call with a target already in a call with this user (step 3), then complete or cancel it (§11.1.8.2.3; over pre-established sessions too); forward the ringing one (§11.1.9.2.1) |
| `remote-select <mcptt-id> <group>` | Make the group the other user's selected group (§10.1.4.2.1) |
| `emergency-state-cancel [<group>] [alert]`, `imminent-state-cancel [<group>]` | Cancel the group's in-progress emergency state with no call (§12.1.1.5), with the user's own alert on it if `alert`; its imminent peril state (§10.1.6.2.1; in the call if one is ongoing on the group) |
| `call-services` | Call-back requests sent and received, the service requests carried out and the outcomes reported, the groups' emergency and imminent peril states (§12.1.1.3), `selected_group`, `alert_cancel_pending`, `announced_transfer`, the annex G states of each group (`meg`, `megc`, `mig`, `migc`, `mea`); also in `status`, key `call_services` |
| `regroup create <tgi> <preconfigured> <group>,…`, `regroup users <tgi> <preconfigured> <mcptt-id>,…`, `regroup remove <tgi>`, `regroups` | Regroups (TS 24.379 §16.2.1, §16.3.1) and the notices received |
| `temporary-create <document> <tgi> <group>,… [chat] [protected]`, `temporary-delete <document>`, `group-document <group>` | Temporary groups at the GMS (TS 24.481 §6.3.14.2, §6.3.15.2); a group document as read |
| `answer-mode automatic\|manual` | The local answer mode, then the settings-only PUBLISH (TS 24.379 §7.2.3) |
| `settings-publish [remove]`, `settings-subscribe [fetch]`, `settings-resubscribe`, `settings-unsubscribe` | Service settings (§7.2.3, §7.2.4) |
| `monitor <group>…`, `monitor none` | Groups of the user profile affiliated besides the provisioned ones (§9.2.1.2) |
| `affiliation-subscribe <mcptt-id> [fetch]`, `affiliation-unsubscribe <mcptt-id>` | Another user's affiliation (§9.2.1.3) |
| `affiliate-remote <mcptt-id> <group> affiliate\|deaffiliate mandatory\|negotiated` | Change another user's affiliation (§9.2.1.2, §9.2.1.4) |
| `affiliation-accept [<group>…]`, `affiliation-decline` | Answer a received negotiated-mode request (§9.2.1.5), all or some of its groups |
| `gdd-subscribe <group> [fetch] [status] [broadcast] [regroup] [call] [affiliated]`, `gdd-resubscribe <group>`, `gdd-unsubscribe <group>` | Group dynamic data (§9.2.1.6) |
| `procedures` | The state of the procedures above (also in `status`, key `procedures`) |
| `video-affiliate <group>`, `video-deaffiliate <group>` | MCVideo affiliation to or de-affiliation from one group, the others kept (TS 24.281 §8.2.1.2) |
| `video-affiliation-accept [<group>…]`, `video-affiliation-decline` | Answer a received MCVideo negotiated-mode request (§8.2.1.5), all or some of its groups |
| `video-affiliation-subscribe <mcvideo-id> [fetch]`, `video-affiliation-unsubscribe <mcvideo-id>`, `video-affiliate-remote <mcvideo-id> <group> affiliate\|deaffiliate mandatory\|negotiated`, `video-procedures` | The MCVideo instance of the procedures above (§8.2.1.2 to §8.2.1.4) and its state |
| `affiliate <group> [mcptt\|mcdata\|mcvideo]`, `deaffiliate <group> […]` | The user's affiliation change of one group (§9.2.1.2, TS 24.282 §8.2.2), refused outside the group's area (§9.2.1.7.3) or while a locking rule holds it |
| `location-position <lat> <lon>`, `location-position clear`, `location-rules` | Stand in for the phone's position; what the location rules hold (§9A.2.1.4, §9.2.1.7; [LOCATION.md](docs/LOCATION.md)) |
| `seal start\|stop\|offline\|online\|status` | The SEAL location management client (TS 24.545) |
| `ptt <wav> [seconds]`, `floor request\|release`, `audio-next <wav>` | Talk a file (the devices have no microphone) |
| `sds <mcdata-id> <text> [--disposition delivery\|read\|delivery-read]`, `sds-group <group> <text> …`, `display <message-id>` | Short data (over the media plane on its own above the signalling-plane limit) |
| `sds-media <target> <text…>`, `sds-session <target> [emergency\|imminent] [alert]`, `sds-session send [delivery\|read\|both] <text…>`, `sds-session close [all]`, `sds-session-priority emergency\|imminent on\|off`, `fd-media <target> <path> [name=…] [type=…] [mandatory] [completed] [emergency\|imminent]`, `fd-media-answer accept\|decline\|defer [id]`, `fd-media-policy ask\|accept\|decline`, `mcdata-media`, `mcdata-release extend\|now [reason]\|intent [query] [reason]\|accept\|reject` | The MCData media plane (TS 24.282 §9.2.3, §9.2.4, §10.2.5, §6.2.8, §13.2); a target is an MCData ID or `group=<group>` |
| `pre-establish [implicit]`, `pre-session-modify [implicit\|explicit] [update]`, `pre-session-release`, `pre-session` | The MCPTT pre-established session (TS 24.379 §8.2.1, §8.3.1.1, §8.4.1.1); while it is up, calls go over it; also in `status`, key `pre_session` |
| `mcdata-pre-establish`, `mcdata-pre-release`, `mcdata-pre-session` | The MCData pre-established session (TS 24.282 §18.3.2.1, §18.3.3.1.1); while it is up, `sds-media` and `sds-session` go over it; also in `status`, key `mcdata_pre_session` |
| `fd-terminate <id>`, `fd-release <id>`, `fd-extend <id>`, `fd-release-intent <id> [reason]`, `fd-extension-response accept\|reject <id>` | Release and extension of an FD over HTTP (§6.2.2.4, §13.2.4.5, §13.2.5.3, §13.2.6.3) |
| `refresh register\|subscription\|video-subscription\|token`, `drop-flow` | Force a refresh or a new flow |
| `history [N]`, `telecom`, `resolve <host>`, `sip-probe` | Diagnostics |
| `import <path>` | Install a `.mcxprov` provisioning file from the device and restart the engine |

## Using it on a phone

For a phone on your Wi-Fi against the lab, see [PHONE.md](docs/PHONE.md). Provisioning is a bundle in the app's files
(`provisioning/bundle.json`, `ca.crt`, `client.crt`, `client.key`). `androidlab.py` pushes it over adb, or the user
imports a single `.mcxprov` file on the **Logs** tab. An optional `endpoints` map tells the client where to connect for
a server name, while TLS still checks the name. On first start the client key is imported into the Android Keystore and the PEM file is
deleted. If the bundle has no IdMS username, sign-in is interactive: the IdMS login page opens in a Custom Tab and the app
receives the redirect on its loopback redirect URI (RFC 8252 §7.3). The app reaches IdMS trusting the provisioned
`ca.crt` and the system's CAs, the other servers `ca.crt` only. The Custom Tab is the system browser: it trusts the
system's CAs and those the user installed, so an IdMS with a certificate of a private CA needs that CA installed on
the phone (Settings, Encryption & credentials, CA certificate) as well as in `ca.crt`. **Settings** shows the IdMS and,
once signed in, "Signed in at" its host with the access token's expiry.

Pre-provisioned transport keys for the KMS (the TrK and InK of TS 33.180 clause 5.3.2, distributed out of band with
their 32-bit identifiers) come in the `.mcxprov` file's optional `transport_keys` member, per MC service user:
`{"<MC service user ID>": {"trk": {"key": "<hex, 256 bits>", "id": <32-bit id>}, "ink": {"key": "<hex, 128 or 256
bits>", "id": <id>}}}` (`androidlab.py --transport-keys` writes them into the bundle as `transport-keys.json`). On the
next start they move into the Android Keystore as HMAC keys that cannot be read back, and the file is deleted; a new
provisioning file or an MCX Admin activation removes earlier ones. With them the KMS requests are signed (the InK,
else the TrK), signed KMS responses are verified and key sets wrapped under the TrK are unwrapped; Settings shows only
whether transport keys are present. `security.kms_via_proxy` (off by default) sends the KMS requests through the home
HTTP proxy, as the ETSI test system for TS 37.579 expects, and then needs a TrK; `security.kms_id` names the KMS URI
its documents carry when it differs from the address.

Signalling protection follows each service's service configuration document, as the Linux client: XML confidentiality
and integrity under the service's CSK (uploaded with the service authorisation) when its `<confidentiality-protection>`
or `<integrity-protection>` is "true" or absent. A message whose required protection has no usable CSK, or whose
service configuration has not been read, is not sent; received content that fails its signature check or cannot be
decrypted is refused (403, warnings 139 and 140). The configuration management, group document and group key
subscriptions are sent without XML protection (no identity hiding). MCData options in the provisioning, all off by
default: `mcdata.protect_payload` (one-to-one SDS and files under a PCK, group SDS under the group's GMK, which needs
the group key subscriptions of protected media), `mcdata.protect_signalling` (MCData signalling with the MCData server
under the MCData CSK), `mcdata.authenticate_payload` (payloads signed with the user's ECCSI key) and
`mcdata.pck_lifetime_s` (how long a PCK context with a peer is used, 3600 s by default, or until the PCK's expiry).
`mcdata.adhoc_security_groups` (with `protect_payload`) lists the preconfigured groups whose GMK protects the payloads
of ad hoc group data communications (TS 24.282 clause 24.1): subscribed to from the start, the first expected for a new
ad hoc group; with it no ad hoc group payload goes in the clear.
`security.key_parameter_profile.algorithm_256` names the profile's code of DP_AES_256_GCM, accepted only for MCData
signalling under the CSK. Settings shows "Signalling protection" and, with payload protection, "Message protection";
the debug command `keys` reports `xml_protection` and `mcdata_protection` counters.

Speech uses the microphone through `AudioRecord` (`VOICE_COMMUNICATION`) and plays through `AudioTrack` (voice
communication usage). Calls are registered with Android telecom as a self-managed account. PTT comes from:

- the on-screen button (press and hold)
- a headset button while the app is in front
- the PTT key broadcasts of rugged handsets (`android.intent.action.PTT.down`/`up`, `com.sonim.intent.action.PTT_KEY_DOWN`/`UP`)
- the app's own `org.openmcx.client.action.PTT_DOWN`/`UP`

With no call up, PTT calls the selected group.
