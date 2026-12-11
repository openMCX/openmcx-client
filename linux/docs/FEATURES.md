# The OpenMCS Linux client features

What the Linux client `mcx-client` supports, and how it is verified. It is an on-network MC service client for the
[OpenMCS servers](https://github.com/openMCS/openmcs-server), written from the 3GPP Release 19 specifications: a
headless MC UE in a container, driven by commands. This page is a map, not a conformance claim: see
[what it does not do](#what-is-not-supported).

| | |
|---|---|
| **Form** | Container image `openmcx-client`, one MC UE per container |
| **Driven by** | Commands (`mcx-client --command ...`) and a status file |
| **Services** | MCPTT, MCData, MCVideo, in one MC system |
| **Verified by** | The lab scenarios of openmcs-server, which run this client in every lab |

## Common

- **Identity** (TS 24.482): OIDC authorization code with PKCE at the IdMS.
- **Documents** (TS 24.484, TS 24.481): the MCPTT, MCData and MCVideo user profiles from the CMS; group documents from
  the GMS.
- **Registration and service authorisation** (TS 24.379 clause 7.2, TS 24.282 clause 7.2, TS 24.281 clause 7.2): one
  SIP registration for all services, over mutual TLS, then service authorisation and affiliation (TS 24.379
  clause 9.2.1). Besides the selected group, MCPTT can affiliate to other groups of the user profile (`monitor`):
  their group calls, priority and emergency alerts are received, one call at a time, without protected media. A refused service authorisation that can be transient (403, 408, 480, 500, 503) is retried after a
  growing delay (5, 10, 20, then every 60 s, or the Retry-After of a 500 or 503). With `mcptt.authorise_by_register`
  each service's authorisation is carried in a REGISTER of its own (clause 7.2.1) instead of the poc-settings PUBLISH.
- **SIP digest** (TS 33.203 annex N, RFC 7616; the SIP engine of the server repository, `src/sip`): of the challenges
  of a 401 or 407 the first supported one is answered (the SIP core lists SHA-256 before MD5), with qop "auth" when
  offered. The 2xx to a REGISTER answered with qop "auth" has to carry the home network's response digest
  (Authentication-Info, clauses N.2.1.1 and N.2.2.2): without a valid one the registration fails ("SIP registration:
  403", the engine's "Network authentication failed") and is not refreshed. A registrar that offers no qop (an
  OpenMCS 1.0.0 SIP core) is accepted as before. The client's TLS certificate is sent only where the SIP core asks
  for it (the default; not with the site's `"client_certificates": "none"`, annex O.2.1).
- **Certificate revocation** (TS 33.310 clauses 6.1a, 6.3.1, 7.1 and 7.6, TS 33.180 clause 6.1.1; `mcx/crl.hpp` of
  the server repository): the HTTPS servers' and the SIP core's certificates that name a CRL distribution point are
  checked against its CRL, fetched over plain HTTP and cached. With `tls.crl_file` (PEM) every certificate of those
  chains needs a current CRL of its issuer in the file, which is read again for each request and each SIP TLS
  handshake, and a current CRL there spares the fetch. Not checked: the MSRP TLS (`msrps`).
- **Media**: AMR-WB speech over RTP (RFC 4867), H.264 video (RFC 6184); floor control (TS 24.380) and transmission and
  reception control (TS 24.581). Another participant's transmission is announced by the Media Transmission
  Notification (clause 6.2.5.3.2): with automatic reception the client receives at once, with manual reception it
  sends Receive Media Request (unless `mcvideo.auto_receive` is false).
- **Received speech** (RFC 3550 section 5.1): by unicast a speech packet that comes ahead of a gap waits for the
  missing ones for `media.reorder_ms` (default 160; 0: off), so the speech is decoded in the order sent; a copy, or a
  packet that comes after that wait, is dropped; each packet lost (a gap in the sequence numbers whose RTP timestamps
  advance by one frame for each, whenever the next packet arrives) becomes 20 ms of silence in the received audio
  (`received_wav`, `media.speech_dir`), which keeps its timing. Status: `rtp_reordered`, `rtp_concealed_frames`,
  `rtp_late_dropped`, `rtp_duplicates_dropped`, `rtp_out_of_order`.
- **Behind a NAT** (RFC 6263 sections 4.3 and 4.6; off unless `media.nat_keepalive_s` is set): in an MCPTT call the
  client sends keepalives on its floor control and speech ports (an RTCP receiver report without report blocks,
  under the floor key when floor control is protected; an RTP header with a payload type the session does not use),
  from which a server that latches (openmcs-server `media.latching`, RFC 4961) learns its address.
  `media.server_source` `port` accepts the server's packets from a rewritten address.
- **Location** (TS 24.379 clause 13, TS 24.282 clause 17, TS 24.281 clause 18): configurations, triggers, reports and
  requests, for each service.
- **Key management** (TS 33.180): the KMS, key material and group keys from the GMS. Each MCPTT, MCVideo and MCData
  service authorisation, the renewals with a new access token included, uploads a new CSK (TS 24.379, TS 24.281 and
  TS 24.282 clause 7.2.2 step 3); a CSK key download from the server replaces the CSK (TS 33.180 clause 9.2.1.4, the floor control of the
  calls kept re-keyed), and a CSK the server has not renewed 30 s before its Expiry time is replaced by a renewed
  service authorisation (integrity protection only, where TS 24.379 clause 7.3.7 lets the server send no key download;
  always for MCData, whose server sends none). The MCData CSK replaced still opens what is received, within its Expiry
  time, until the server answers and for 30 s after its 200 (OK) (OpenMCS's choice; no specification gives a grace
  period).

Everything the OpenMCS servers offer, as their [feature list](https://github.com/openMCS/openmcs-server/blob/main/docs/FEATURES.md)
has it: the lab scenarios run each server feature through this client.

### MCPTT (TS 24.379, TS 24.380)

- Group calls: prearranged, chat and broadcast, with floor control, floor priority, queueing and pre-emption; ad hoc
  group calls with participants or criteria, and their modification
- Acknowledged group calls (TS 24.379 clause 6.3.3.3, the controlling function's timer TNG1): a 2xx to a group call
  request with warning "111 group call proceeded without all required group members" is shown
  (`acknowledged_call.proceeded_without_required` in the status); the controlling function's SIP INFO request in the
  call's dialog (Info-Package `g.3gpp.mcptt-info`) with the `<non-acknowledged-user>` elements is answered 200 (OK)
  and its MCPTT IDs are shown (`acknowledged_call.non_acknowledged_users`); an abandoned call is the 480 with warning
  112 in `last_call_failure`. The clause states nothing for the client beyond receiving these; not shown for a call
  over the pre-established session (the server sends no list there)
- End-to-end protected ad hoc group calls (TS 24.379 clauses 17.2.2.1.1 step 10 c) iii) and 17.2.2.1.2 step 7, TS 33.180
  clause 5.7): with protected media the offer carries `<end-to-end-security>` "true"; the speech is keyed with the GMK
  of the preconfigured group the controlling function names in `<preconfigured-group-id>` (the 2xx, or the
  invitation), whose GMK is subscribed to from the start when listed in `mcptt.adhoc_security_groups`; without the
  element or the GMK the call ends (originator) or is refused (invitee)
- Each protected group call keyed with its own group's GMK (TS 33.180 clauses 7.3.4, 7.3.5, 7.3.11, 7.3.12 and
  7.4.2): the selected group's, a monitored group's, a regroup's preconfigured group's, and the broadcast group's of a
  group-broadcast or user-broadcast hierarchy call. The client learns of a broadcast group only from the hierarchy
  call's invitation (through its selected group, `<associated-group-id>`): it answers 183 (Session Progress),
  subscribes to the group's `<GKTPs>` (TS 24.481 clause 6.3.13.2.1), and answers the call once the GMK is installed;
  a refused subscription, or no GMK within 10 s, refuses the call with 488. The subscription is kept for later calls
  on the group (status `broadcast_key_groups`)
- Private calls: automatic, manual and forced commencement, with and without floor control; first-to-answer
- Ambient listening (locally and remotely initiated); remotely initiated private and group calls
- Emergency and imminent-peril calls (group and private), emergency alerts and their cancellation by an authorised
  user, ad hoc group emergency alerts
- Call-back, call transfer and call forwarding. The announced transfer (TS 24.379 clause 11.1.8.2.3): `transfer
  <target> announced` holds the call and calls the target (step 2), `transfer <target> complete` sends the transfer
  request with the target's `<replaces-header-value>`, `transfer <target> cancel` ends the call with the target and
  resumes the held call. To a user the client is already in a call with (step 3): the client has two calls only
  during an announced transfer, so `transfer <held user> announced` then announces the transfer of the current call's
  user to the held user: the current call is held, the held one becomes the current call and is re-INVITEd with
  `<transfer-announced-ind>` "true" and its media as established; the `<replaces-header-value>` of the 200 (OK) goes
  to the transfer request (status `announced_transfer` with `existing`). Without the value, or with the re-INVITE
  refused, the failure is reported and the transfer announced before stays as it was (step 3 d)). `cancel` of a
  step 3 announcement ends no call (the clause has no step for it): the two calls change places again. Over the
  pre-established session: the hold and the step 3 re-INVITE of a call over the session go in the session's dialog;
  an announcing call over the session takes the target's `<replaces-header-value>` from the 2xx to its REFER; a call
  over the session is left by REFER "BYE" once the transfer is done. Not built: as the target of an announced
  transfer whose announcing call came over the client's own session, the client refuses the transferred user's
  INVITE with Replaces naming the session (486)
- Functional aliases (activation, takeover, calls to an alias, the users of an alias followed with `fa follow <alias>
  [fetch]` and `fa unfollow <alias>`, TS 24.379 clause 9A.2.1.3 step 2a, status `alias_users`); regroups and temporary
  groups
- Pre-established sessions (TS 24.379 clause 8, TS 24.380 clause 9): `pre-establish`, `pre-session-modify`,
  `pre-session-release`, with ICE; group, broadcast, chat (emergency, imminent peril, functional alias), private,
  first-to-answer and ambient listening calls over the session by REFER, received by Connect, re-INVITE or INVITE with
  Replaces. In a call over the session, the user's emergency or imminent peril upgrade or cancel (group and private
  calls, TS 24.379 clauses 10.1.1.2.1.3 to 10.1.1.2.1.5, 10.1.2.2.1.3 to 10.1.2.2.1.5, 11.1.1.2.1.4, 11.1.1.2.1.5),
  the ad hoc call's modification, the private call's hold and resume for an announced transfer and
  `refresh-reinvite` go as a re-INVITE in the session's dialog (to the URI identifying the session) with the session's
  negotiated SDP; the participating function's priority re-INVITE in that dialog (clause 6.3.3.1.6) is answered with
  the session's media and sets the group's or, in a private call, the MEPP priority state
- Ad hoc group calls over the pre-established session (TS 24.379 clauses 17.2.2.2.1, 17.2.2.2.2, 17.2.3.2.1,
  17.2.4.2.1, 17.2.5.2.1, 6.2.8.1.26): with an established session not in use, the same commands as on demand go
  over it, as the other calls do (`mcptt.calls_over_pre_established`, default true; a broadcast ad hoc call, which
  clause 17.2.2.2.1 does not have, stays on demand): `adhoc [emergency|imminent] <MCPTT ID|functional alias>...`,
  `adhoc [emergency|imminent] criteria <criteria>` and `adhoc alert-group` send the REFER of clause 17.2.2.2.1 (a
  resource list of entries with the two Accept-Contact header fields, or the MCPTT-Info with the criteria, named by
  the Refer-To's cid URL; the MCPTT-Info, an SDP offer with an implicit floor request and the location as bodies of
  the REFER; Require "multiple-refer", Target-Dialog, the Contact's MCPTT feature tags), `hangup` leaves (REFER
  "BYE", clause 6.2.4.2), `adhoc-release` releases for all (REFER "BYE" with Reason "User requested release"),
  `rejoin` rejoins (Refer-To the session identity with the MCPTT-Info in its hname "body"); a re-INVITE offering an
  ad hoc call is answered as on demand (clause 17.2.2.1.2), and the priority re-INVITE of the participating function
  sets the ad hoc priority states (clause 6.2.8.1.26; status `adhoc_priority_states`: MEAGC, MEAG, MIAGC, MIAG, also
  for on-demand calls, clauses 6.2.8.1.21 to 6.2.8.1.27). Clause 17.2.2.2.1 asks for
  `<allow-adhoc-group-call-support>` "true" in the MCPTT service configuration, else the call is refused
  (`last_call_failure`); `mcptt.adhoc_support` `"assume"` is a lab aid for a configuration management server that does
  not write the element (default `"service-config"`)
- Rejoin of a prearranged group call within the pre-established session (TS 24.379 clause 10.1.1.2.4.2): with an
  established session not in use, `rejoin` of a left prearranged (or broadcast) group call sends the REFER of clause
  10.1.1.2.2.1 whose Refer-To is the MCPTT session identity with the MCPTT-Info (`<session-type>` "prearranged") in
  its hname "body" and the two Accept-Contact header fields, without SDP offer; the call comes with the Connect. A
  chat group call's `rejoin`, and any rejoin without a usable session, stays the on-demand INVITE to the session
  identity (clause 10.1.1.2.4.1)
- Application priority (`<user-requested-priority>`, TS 24.379 annex F.1): `app-priority <n>|none` (or
  `mcptt.user_requested_priority` from the start; status `app_priority`) requests the application priority n, sent
  "if the MCPTT user has requested an application priority" in the MCPTT-Info of group, chat, private and
  first-to-answer calls (on demand and over the pre-established session), ad hoc group calls, emergency alerts, ad
  hoc group emergency alerts and regroup creations (clauses 10.1.1.2.1.1 14) f), 10.1.2.2.1.1 13) f), 10.1.2.2.2.1
  3) c) ii) E), 11.1.1.2.1.1 14) c) ii) C), 15) b) iii), 11.1.1.2.2.1 8) c) ii) H), 12.1.1.1 4) e), 12.1A.1.1 4) e),
  16.2.1.1 6) c), 16.3.1.1, 17.2.2.1.1 10) d) ii), 17.2.2.2.1 12) c) ii)); the `<used-priority>` the controlling
  function returns is not acted on (clause 17.2.2.1.2: "may perform further actions outside the scope")
- Location reporting and requests, emergency alert areas and group geographic areas
- SEAL location management client (TS 24.545 V19.4.0, over HTTP): the location reporting configuration and its
  triggers (clauses 6.2.2.2.1 and 7.4: periodic, distance travelled, NR cell and tracking area change, area entry and
  exit, initial log-on, configuration received) under the minimum-report-interval timer (clause 6.2.2.1), reports
  naming each trigger met (clause 6.2.2.2.2), answers to the server's on-demand requests (clause 6.2.3.1), the
  cancellation of the triggers (clause 6.2.5.1), requests for another user's location (clause 6.2.4.1, `seal request
  <MCPTT ID>`) and history reports (clause 6.2.20.2). The server's requests arrive as the answers of a long poll at
  the request URI of the configuration (an OpenMCS extension; the client has no HTTP listener). Not followed: the
  PLMN, MBMS service area and MBSFN area triggers, `<valid-period>`, `<any-other-event>`; a request cannot set
  another user's triggers; no CoAP and no SIP binding
- End-to-end protection: media and floor control (GMK, PCK), XML signalling confidentiality and integrity
- Service settings (TS 24.379 clauses 7.2.3, 7.2.4): the poc-settings with the answer mode and the selected user
  profile's index, the settings-only PUBLISH (`settings-publish [remove]`, also on `answer-mode`), the settings
  subscription (`settings-subscribe|resubscribe|unsubscribe [fetch]`, status `service_settings`)
- Affiliation of other users (clauses 9.2.1.2 to 9.2.1.5): `affiliation-subscribe|unsubscribe <MCPTT ID>`,
  `affiliate-remote <MCPTT ID> <group> affiliate|deaffiliate mandatory|negotiated`, a received negotiated-mode request
  answered with `affiliation-accept [<group>...]` or `affiliation-decline` (status `affiliation_command`)
- Subscription to group dynamic data (`gdd-subscribe|resubscribe|unsubscribe <group>`, clause 9.2.1.6)
- `<gw-mcptt-usage>` in the service authorisation when configured (`mcptt.via_gateway_ue`, clause 5.6)
- `mc_granted` in the initial offer with an implicit floor request (TS 24.380 clause 14.2.4; `mcptt.offer_granted`,
  default false): the floor granted in the SIP 200 (OK) is taken as a Floor Granted (clause 6.2.4.4.2), with the
  answer's `mc_ssrc` and `mc_priority` (fixed: the grant used to be refused as a Floor Granted without its fields,
  so the call never got the floor; covered by the server lab `implicit-floor-granted`)

### MCData (TS 24.282, TS 24.582)

- Short data service over the signalling plane and the media plane (MSRP): one-to-one, group and ad hoc, and SDS
  sessions; delivery and read notifications
- File distribution over HTTP and over the media plane: offers, acceptance, rejection, deferral, extension and release
- MSRP either endpoint (RFC 6135, RFC 4145; TS 24.582 clauses 6.1.1.2.1 2., 6.1.1.3.1 2., 7.1.2.1 2)): offered or
  answered `a=setup:active`, the client listens, takes only the connection whose binding SEND names its session in
  To-Path and the peer's `a=path` in From-Path (else 481, RFC 4975 sections 5.4, 7.3), and releases the communication
  if none comes within 15 s; the pre-established session's listener serves every communication when the
  participating function answers `active`. `TCP/TLS/MSRP` (answered as offered; offered with `mcdata.msrp_tls`): the
  client is the TLS server or client with its own credentials (`tls.cert_file`, `tls.key_file`, `tls.ca_file`;
  its SDP carries its certificate's `a=fingerprint` and the peer's pins the peer's certificate, RFC 4975 section 14.4;
  without one, `mcdata.msrp_tls_name` is the name it expects of a server it connects to, default the peer's host)
- Emergency alerts, emergency and imminent-peril communications
- IP connectivity, enhanced status, communication release
- Pre-established session for SDS (TS 24.282 clauses 18.3 and 9.2.5, TS 24.582 clause 12): `mcdata-pre-establish`,
  `mcdata-pre-release`; while it is established, standalone SDS over the media plane and SDS sessions (one-to-one and
  group, normal priority) go over it by REFER, the participating function's re-INVITE reporting or offering the
  communication; released by REFER "BYE" or the server's re-INVITE; a re-INVITE without SDP answered with the session's
  offer in the 2xx (TS 24.282 clause 9.2.5.1.2); the participating function's SIP INFO in the session's dialog that
  corrects the priority of the communication over it taken (clause 6.2.8.1.13). Not built: ICE connectivity checks (the offer
  carries the MSRP listener's host candidate), emergency and imminent peril communications over the session
- Functional aliases (status subscription, outcome by NOTIFY, take-over once offered), message store (storage control, object search with the OMA NMS selection criteria, folder content by `listFilter`, and notification channels), location
- End-to-end protected payloads and signalling
- End-to-end protected ad hoc group data communications (TS 24.282 clauses 24.1, 24.2.2.1.1, 24.2.2.1.2 and 24.2.7.2,
  TS 33.180 clause 8.4) with `mcdata.protect_payload`: the payloads of an ad hoc group are under the GMK of its
  preconfigured group, whose GMK is subscribed to from the start when listed in `mcdata.adhoc_security_groups`. An ad
  hoc group SDS over the signalling plane to users or criteria is preceded by the ad hoc group determination
  (`mcdata-adhoc-determine`, done by itself when such groups are configured), and goes to the determined ad hoc group
  with its `<preconfigured-group>` (clause 9.2.2.2.1 3A), written `<preconfigured-group-id>`); a standalone SDS, an
  SDS session and a file over the media plane ask for `<end-to-end-security>` and are protected under the first
  configured group (the group's own for `adhoc=group=<ad hoc group>`), which the 2xx must name in
  `<preconfigured-group-id>`: the payload and the file are protected before the INVITE, so an answer naming another
  group, or none, ends the communication with nothing sent. A recipient uses the group named in the SDS or the
  invitation, keeps it for its replies to the ad hoc group, and does not render a payload in the clear on such a group.
  A client configured with `mcdata.adhoc_security_groups` sends no ad hoc group SDS in the clear; without the setting
  (and without a group learned for the ad hoc group) ad hoc group communications stay in the clear, as before. The
  Android client does the same (android/docs/CONFORMANCE.md). Status: `mcdata_adhoc_security`, `mcdata_adhoc_key_ids`, `key_group` of the sent and
  received messages

### MCVideo (TS 24.281, TS 24.581)

- Prearranged and chat group calls with transmission control (queueing with Queue Position Request, revocation,
  implicit request) and reception control, with the participant timers T100 to T104 and counters C100 to C104
  (`mcvideo.transmission_timers`); automatic and manual commencement (`Answer-Mode`, `mcvideo.answer_mode`) for
  group and private calls; private calls with and without transmission control
- Ad hoc group calls, also emergency and imminent peril (`mcvideo-adhoc emergency|imminent`), with participant list or
  criteria modification (`mcvideo-adhoc-modify`)
- End-to-end protected ad hoc group calls (TS 24.281 clauses 22.2.2.1.1 step 10 d) iii) and 2xx step 3, 22.2.2.1.2
  step 8; TS 33.180 clause 5.7): with protected media the offer (a re-join's too) is RTP/SAVP with
  `<end-to-end-security>` "true"; the video is keyed with the GMK of the preconfigured group named in
  `<preconfigured-group-id>` of the 2xx (originator; without it or its GMK the call ends with a BYE) or of the INVITE
  (invitee; else 488). The GMKs of `mcvideo.adhoc_security_groups` (absent: `mcptt.adhoc_security_groups`) and of
  every group a `<preconfigured-group-id>` named are subscribed to from the start; status `mcvideo_call_protected`,
  `mcvideo_security_group`, `mcvideo_adhoc_security_groups`
- Each protected group call keyed with its own group's GMK (TS 24.281 clause 4.7.1, TS 33.180 clause 5.7): one GKTP
  subscription for each group the client is affiliated to (the selected group, those added with `mcvideo-affiliate`),
  for each regroup's preconfigured group and each temporary group; status `mcvideo_group_keys`
- Emergency and imminent-peril calls with pre-emptive transmission, emergency alerts, ad hoc group emergency alerts
  with participant criteria modification (`mcvideo-adhoc-alert modify`); cancelling another user's emergency and
  emergency alert (`mcvideo-emergency off alert=<MCVideo ID>`); cancelling a group's imminent peril state without a
  call (`mcvideo-imminent-cancel`); the user profile's `<ruleset>` authorisations and `<MCVideoGroupInitiation>`,
  `<EmergencyAlert>` and `<MCVideoPrivateRecipient>` target entries checked before each of them
- Received emergency and imminent peril ad hoc group calls (per-group emergency states, the group's security
  information); ad hoc call redirection notifications
- Transmission cancel request notify while queued
- Emergency private calls with an emergency alert (`mcvideo-private <id> <mode> emergency alert`,
  `mcvideo-emergency on|off alert`) and the controlling function's SIP INFO on the alert's outcome
- Media plane control messages with unknown subtypes, names or fields ignored (TS 24.581 9.1.4); `mc_granted` in the
  initial offer with an implicit request (`mcvideo.offer_granted`) and the SSRCs of the SDP answer
- XML integrity protection: a body with a failed or unverifiable signature is refused (403, warning 139)
- XML confidentiality protection of every element and attribute of TS 24.281 clause 4.8; a body that cannot be
  decrypted is refused (403, warning 140)
- The KMS of a private call's target from the user profile (`<PrivateCallKMSURI>`), other KMSs' certificates from
  the KMS CertCache, and KMS redirect (488 with a KRR)
- Leaving and rejoining an ad hoc group call (`mcvideo-rejoin`)
- Transmission and reception priority (`mc_priority`, `mc_reception_priority`) offered from the user profile's
  `<Priority>`, negotiated, and used in Transmission and Receive Media Requests
- Settings-only PUBLISH (`mcvideo-settings-publish [remove]`) and the settings of each client from the poc-settings
  NOTIFY; remote affiliation requests accepted per group (`mcvideo-affiliation-accept [<group>...]`),
  de-affiliation from one group (`mcvideo-deaffiliate <group>`)
- MCVideo group documents in group management (`group-create ... mcvideo`, `temporary-create ... mcvideo`)
- Subscription to group dynamic data (`mcvideo-gdd-subscribe`, TS 24.281 clause 8.2.1.6)
- `<gw-mcvideo-usage>` in the service authorisation when configured (`mcvideo.via_gateway_ue`)
- Video pull and push, one-to-one and to or from the server with its recording; ambient viewing; remote transmission
- Functional aliases, regroups, remote group selection, location
- End-to-end protected video (GMK, PCK), protected transmission control and XML signalling

## What is not supported

- Off-network (ProSe) operation
- Interconnection between MC systems and migration to a partner system: the client works in one MC system
- MCVideo pre-established sessions (and ambient viewing over them)
- A jitter buffer with a playout delay, decoder-based loss concealment (the lost speech is silence), and reordering
  or concealment for multi-talker mixing, live audio (`media.live`) and video
- NAT keepalives for MCVideo, MCData and pre-established sessions; ICE outside pre-established sessions
- The `<MCDataPrivateRecipient>` check before an MCData private emergency communication (TS 24.282 §6.2.8.3.1.1 a), b)):
  only `<allow-emergency-private-call>` is checked; the recipient entry of the profile's
  `<One-to-One-Communication>/<anyExt>/<EmergencyCall>` is not read (to be fixed; the shared profile parser,
  `McdataProfile` in the server's `include/mcx/protocol.hpp` and `src/protocol/profiles.cpp`, does not parse it yet)
- Whatever the OpenMCS servers do not support either: see their
  [limitations](https://github.com/openMCS/openmcs-server/blob/main/docs/LIMITATIONS.md)
