```
  ___                   __  __  ____ ____
 / _ \ _ __   ___ _ __ |  \/  |/ ___/ ___|
| | | | '_ \ / _ \ '_ \| |\/| | |   \___ \
| |_| | |_) |  __/ | | | |  | | |___ ___) |
 \___/| .__/ \___|_| |_|_|  |_|\____|____/
      |_|
```

# The OpenMCS Linux client

`mcx-client`, the headless on-network MC service client of the project **OpenMCS**, for the
[OpenMCS servers](https://github.com/openMCS/openmcs-server): **MCPTT** (mission-critical push to talk), **MCData**
(mission-critical data) and **MCVideo** (mission-critical video) in one MC system. It is a headless MC UE that runs in
a container, driven by commands; the OpenMCS lab scenarios use it for every feature the servers support. It is
written from the 3GPP Release 19 specifications and is not an interoperability-certified implementation: see what it
supports, and what not, in the [feature list](docs/FEATURES.md).

## What it does

### MCPTT

- Prearranged, chat, broadcast and ad hoc group calls, with floor control and queueing
- Private calls (automatic, manual and forced commencement, with or without floor control), first-to-answer, ambient listening and remotely initiated calls
- Emergency and imminent-peril calls, emergency alerts, ad hoc group emergency alerts
- Call-back, transfer and forwarding; functional aliases; regroups and temporary groups
- Location reporting and requests, SEAL location, emergency alert and group geographic areas
- End-to-end protected media (GMK and PCK) and protected XML signalling

### MCData

- Short data (SDS) over the signalling and media planes: one-to-one, group, ad hoc and sessions
- File distribution over HTTP and over the media plane, with disposition notifications
- Emergency alerts, IP connectivity, enhanced status, communication release, functional aliases
- Message store, location

### MCVideo

- Prearranged, chat and ad hoc group calls, with transmission and reception control; private calls
- Emergency and imminent-peril calls, emergency alerts, ad hoc group emergency alerts
- Video pull and push, to and from the server with its recording; ambient viewing; remote transmission
- Functional aliases, regroups, remote group selection, location
- End-to-end protected video (GMK and PCK) and protected signalling

### Settings for the dispatcher

The [dispatcher](../dispatcher) uses the client as its engine, through settings that are off unless configured:
`media.live` (live audio over UDP), `sip.register_expires`, `mcptt.group_from_profile`, `oauth.forget_password`, and
`oauth.authorization` with `--authorization-request` (sign-in on IdMS's page).
Without them the client behaves as a plain client.

### Settings for an agent

[mcx-agent](../agent) uses the client as the engine of a voice or camera agent, through settings that are off unless
configured:

- `media.speech_dir`: each talk burst received in an MCPTT call is written there as a WAV file (16 kHz, 16-bit,
  mono) when it ends (the floor passes on or goes idle; without floor control after `media.speech_gap_ms`, 1500 ms;
  at `media.speech_max_s`, 120 s), with a `speech_received` event naming the file, the talker, the call type and its
  group or peer.
- `mcvideo.live` `{fifo, width, height, frame_rate, bitrate, key_frame_interval}`: while the client has the
  permission to transmit, its MCVideo pictures are the latest raw I420 picture written to the FIFO (created if
  missing) instead of the test pattern, encoded at that size (default 320 x 240, even, at most 1280 x 720) and rate
  (15, at most 30); black before the first. The status file's `mcvideo_live` counts the pictures taken.
- `mcvideo.live_receive` `{send_host, send_port}` (for the [client page](../dispatcher)): each received MCVideo picture,
  from an IDR picture on, goes in one UDP datagram to that port: a byte 1 for an IDR picture (else 0), the RTP
  timestamp (4 bytes, big-endian), then the picture's NAL units in H.264 annex B.

### Subscription durations

The xcap-diff subscriptions (RFC 5875) ask for durations the specifications leave to the subscriber (RFC 5875
section 4.5, RFC 6665 section 3.1.1): `subscriptions.group_documents_expires_s` (600 s by default),
`subscriptions.configuration_documents_expires_s` and `subscriptions.group_keys_expires_s` (3600 s each).

### Transport and integrity keys (TrK, InK)

The TrK and InK pre-provisioned for KMS traffic (TS 33.180 clauses 5.3.2 and 5.3.3) are configured per MC service
user URI: `"security": {"transport_keys": {"<user URI>": {"trk": {"file": "<path>", "id": <32-bit identifier>},
"ink": {"file": "<path>", "id": <32-bit identifier>}}}}`, either key optional. Each file holds the key in hexadecimal
(TrK 256 bits, InK 128 or 256 bits) and must be a regular file (or a link to one) readable by its owner only. The
client checks them at start and the status file's `transport_keys` shows which are configured and lists entries that
name no identity of the client (`unmatched`). It reads them again for each KMS exchange and does not keep them in
memory (clause 5.11.1). With an InK or TrK, the client signs its KMS requests (TS 33.180 annex D.2.2), verifies signed
KMS responses and unwraps a key set wrapped under the TrK (annexes D.3.1 and D.3.3.2); an unsigned response is still
accepted over TLS. Not sent: the Signature-ID and TrK-ID elements, whose text form the specification does not give;
the key-wrap padding and the reference to the schema's Id attribute follow the ETSI test suite for TS 37.579, as no
3GPP text gives them (Known limitations of the server repository). `"security": {"kms_id": "<KMS URI>"}` gives the
KMS URI the KMS's documents carry (TS 33.180 clause 3.1), when it differs from the address the KMS is contacted at
(`kms_uri`); by default the two are the same.

Four options follow the ETSI test system for TS 37.579 where the 3GPP texts leave the detail open (Known limitations
of the server repository); each is that test system's reading, not a 3GPP rule:
- the UID form: the client finds at key provisioning whether the KMS's keys are for the UID's 32 octets or its base64
  text, and uses that form for ECCSI and SAKKE (status file: `key_management.uid_form`, `raw` or `text`);
- `"security": {"kms_via_proxy": true}` (off by default): the KMS requests through the home HTTP proxy (`http.proxy`),
  with a TrK required for each MC service user (TS 33.180 clause 5.3.2); refused at start otherwise;
- `"cms": {"subscription_psi": "<SIP URI>"}`: the target of the configuration management SUBSCRIBE (TS 24.484 clause
  6.3.13.2.2 step b) 2)); by default the MCPTT server's PSI.
- `"sip": {"access_network_info": "<value>"}` (off by default): the P-Access-Network-Info header field value (RFC
  7315 section 5.4) the client inserts in every request but CANCEL and ACK and every response but those to CANCEL,
  the initial REGISTER included; TS 24.229 defines when it is available per access technology, and not for plain IP
  or a VPN.

### IMS AKA (3GPP access)

On 3GPP access (TS 33.180 clause 6.2.1) the client authenticates to the SIP core with IMS AKA instead of digest over
TLS (TS 33.203, TS 24.229 clause 5.1.1.2.2): `"sip": {"auth": "aka", "isim": {"impi": "<user>@<domain>", "k": "<32
hex>", "opc": "<32 hex>", "amf": "8000"}, "pcscf": {"address": "<P-CSCF>", "port": 5060}, "port": <protected server
port>}`. The SIP signalling then runs over TCP inside IPsec ESP security associations that the client sets up in the
kernel, so the container needs `cap_add: NET_ADMIN` (without it the client stops with "IMS AKA needs CAP_NET_ADMIN").
The ISIM keeps its sequence numbers in `isim-sqn.json` next to the status file (or `sip.isim.sqn_file`). Activation
skips the SIP credential for such an identity, the registration asks for 600 000 s unless `sip.register_expires` says
otherwise, and the status file's `sip_security` shows the security associations in use. With `log_level` debug the
ESP keys of each SA are logged, for decrypting a capture. Without `sip.auth` the client stays on digest.
For a conformance test system, `"isim": {"algorithm": "test", "k": "<32 hex>", "res_length": 16}` puts the ISIM on the
test algorithm of TS 34.108 clause 8.1.2 instead of MILENAGE: no `opc`, no sequence number check, AUTS only when the
challenge's AMF is FFFF (AMF_RESYNCH), and a RES of `res_length` bytes (4 to 16, default 16). MILENAGE stays the
default.
`"sip": {"transport": "udp"}` with IMS AKA sends SIP over UDP (TS 24.229 clause 4.2A, TS 33.203 clause 7.1, UDP case):
requests and responses from the protected client port to the P-CSCF's protected server port, everything received on
the protected server port, and requests of 1300 bytes or more over TCP from the protected client port (RFC 3261
section 18.1.1). TCP stays the default; SIP outbound
(`sip.outbound`) is not available over UDP.

### Debug log

Off by default. `"log_level": "debug"` in the client's configuration, or the environment variable `MCX_LOG=debug`,
writes a line on stderr per SIP message sent and received, starting with the date, time and `OpenMCS DEBUG [client]`
(`SIP <-` or `SIP ->`, method or status, From, To, Call-ID, CSeq, peer; never the body). The JSON events on stdout are unchanged. See the server's [using the lab](https://github.com/openMCS/openmcs-server/blob/main/docs/USAGE.md#7-troubleshooting-logs-and-readable-sip),
which also describes the SIP core's TLS key file, a separate switch.

## Layout

| Path | Contents |
|---|---|
| `src/client/` | The client: `core/` (start-up, tokens, SIP dispatch, commands), `mcptt/`, `mcvideo/`, `mcdata/` |
| `tests/` | Unit tests of the client's stateless rules, the schema validation of every XML body the MCPTT client builds (`test_xml_schemas`, against the TS 24.379 annex F and IETF schemas vendored in `tests/schemas` from the conformance suite) and a binary test |
| `docker/`, `tools/build-image` | The image build |
| `tools/` | `format`, `lint` and `check-names.py` ([coding style](docs/CODING_STYLE.md)) |

## Build and test

Check out openmcs-server beside the openmcs-client repository (`../../openmcs-server` from this directory), then
build the image:

```bash
tools/build-image -t openmcx-client:0.1                    # --server <path> if it is elsewhere
```

The image is based on `openmcx-dev:0.6` from openmcs-server (`tools/mcx build`) and holds `/usr/local/bin/mcx-client`
and the lab health check. It builds against the server repository's protocol libraries (`mcx_sip`, `mcx_core`,
`mcx_keying` and `include/mcx`), so build it from the same openmcs-server commit as the server image under test. The
build runs the binary test. A local build and the unit tests inside the dev image, from this directory (the mount holds both repositories):

```bash
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD/../..:/work" -w /work/openmcs-client/linux openmcx-dev:0.6 \
  bash -lc 'cmake -S . -B build && cmake --build build -j4 && (cd build && ctest) && tests/test_binary.py build/mcx-client'
```

The behavioural
tests are openmcs-server's lab scenarios, which run this client in every lab:

```bash
cd ../../openmcs-server
tools/regress.py --image openmcx:<tag> --client-image openmcx-client:<tag> --all --jobs 4
```

## Documentation

- **[Developer guide](../docs/DEVELOPER_GUIDE.md)**: architecture, request flow, state machines and development workflow
- **[Feature list](docs/FEATURES.md)**: what the client supports, how it is verified, and what it does not do
- **[Coding style](docs/CODING_STYLE.md)**
