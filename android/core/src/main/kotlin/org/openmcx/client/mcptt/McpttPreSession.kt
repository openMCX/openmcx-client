//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.body.McService
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.Icsi
import org.openmcx.client.ice.IceAgent
import org.openmcx.client.ice.IceLocalSockets
import org.openmcx.client.ice.IceSdp
import org.openmcx.client.ice.IceState
import org.openmcx.client.ice.IceStream
import org.openmcx.client.ice.Stun
import org.openmcx.client.ice.StunAddress
import org.openmcx.client.mcvideo.CallProtection
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.SrtpError
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.net.DatagramPacket
import java.net.InetAddress
import java.net.InetSocketAddress

// The MCPTT client's pre-established session (TS 24.379 §8): establishment (§8.2.1), modification by the user
// (§8.3.1.1) or by the participating function (§8.3.1.2), release by either side (§8.4.1.1, §8.4.1.2); the calls over
// it: originated by REFER (§10.1.1.2.2.1 prearranged, §10.1.2.2.2.1 chat, §11.1.1.2.2.1 private and first-to-answer,
// §11.1.6.2.2.1 ambient listening; a broadcast group call is a prearranged one) and left by REFER "BYE" (§6.2.4.2),
// received by Connect (automatic commencement, TS 24.380 §9.2.2.3.2), by re-INVITE (manual, TS 24.379 §10.1.1.2.2.2)
// or by an on-demand INVITE with Replaces naming the session (§6.3.2.2.5.3 step 1: an emergency or Priv-Answer-Mode
// call; the session is then ended and made again after the call); the media plane control of TS 24.380 §9.2.2
// (PreEstablishedControl.kt).
//
// The media: the session's speech, RTCP and floor sockets are bound for its lifetime; a call over it uses them (its
// MediaSession keeps them open at the end). The control channel has one reader, this class's: "MCPC" messages go to the
// state machine, floor control to the call's floor participant.
//
// ICE (TS 24.379 §4.9, §8.2.1 steps 1 and 9; RFC 8445), as the Linux client's pre_session_agent: this client is the
// controlling agent (the offerer), its host candidates on the speech RTP, RTCP and floor sockets ([IceAgent], a port of
// the OpenMCX agent the Linux client runs). The checks start on the first answer with ICE attributes (§6.1.4); the
// participating function's checks are answered from the start (early checks, §7.3); new credentials in the
// participating function's offer or in an answer restart ICE (§9) with a new agent and new credentials of this client.
// STUN on the session's sockets (RFC 7983) goes to the agent: the floor socket's through this class's reader, the
// speech socket's through the call's MediaSession during a call ([MediaSession.stunSink]) and this class's reader
// outside one, the RTCP socket's through this class's reader. Once ICE completed, the control channel and the calls'
// media go to the selected pair's addresses ([selectedRemote]; with host candidates on both sides they are the SDP's).
// The status reports the agent's state ("ice"), as the Linux client's.
//
// Lifecycle: as the MCData session (mcdata/PreEstablished.kt): the refresh on the wall clock (Doze), the dialog kept
// across a lost flow and refreshed with the new Contact, or made anew, on the next MCPTT authorisation.
//
// Protected calls offered by Connect are keyed (the PCK I_MESSAGE of a private call's Connect, the group's GMK).
//
// Protected calls go over the session as the Linux client: those this client originates (a group call under its GMK,
// a private call's PCK in the entry's SDP offer, a first-to-answer call keyed by the participating function's key
// re-INVITE), and those offered by re-INVITE (manual commencement: the PCK of its offer, the group's GMK, an ad hoc
// call's preconfigured group's GMK).
//
// Not implemented: server-reflexive candidates (no STUN server is provisioned; as the Linux client) and consent
// freshness (RFC 7675: keep-alives only, as the Linux client); the updated offer of RFC 8445 §8.1.2 when the
// nominated local candidate is peer-reflexive (the Linux client reports it only); the location of the REFER
// (§11.1.1.2.2.1 step 13, §17.2.2.2.1 13)).
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), TS 24.380 V19.2.0 (Rel-19), RFC 3515, RFC 4488, RFC 4538, RFC 2392,
// RFC 5366, RFC 5368, RFC 3891, RFC 8445, RFC 8839, RFC 4028.

/** The MCPTT pre-established session as the status and the UI show it. */
data class McpttPreSessionStatus(
    /** establishing, established, releasing, suspended (flow lost), replaced (by a call's INVITE), released, failed. */
    val state: String,
    val uri: String? = null,
    val callId: String? = null,
    /** TS 24.380 §9.2.2: start-stop, not-in-use, in-use. */
    val control: String = "start-stop",
    val implicit: Boolean = false,
    val callIdOver: Int? = null,
    val calls: Int = 0,
    val lastControl: String? = null,
    val floorPriority: Int? = null,
    val refreshes: Int = 0,
    val modified: Int = 0,
    val resumed: Int = 0,
    val reestablished: Int = 0,
    val error: String? = null,
    val releaseReason: String? = null,
    val audioPort: Int? = null,
    val floorPort: Int? = null,
    /** RFC 8445: the session's ICE agent: none, gathered, checking, completed, failed (as the Linux client's status). */
    val ice: String = "none",
    /** RFC 8445 §8.1.2: a nominated local candidate is not the SDP's default (a NAT's mapping, peer-reflexive). */
    val iceNeedsUpdatedOffer: Boolean = false,
    /** The selected pair's remote address of the speech RTP, once ICE completed ("host:port"). */
    val iceSelected: String? = null,
    /** ICE restarts (RFC 8445 §9): new credentials in an offer or an answer. */
    val iceRestarts: Int = 0,
)

class McpttPreSession internal constructor(private val svc: McpttService) {
    private val _status = MutableStateFlow<McpttPreSessionStatus?>(null)
    val status: StateFlow<McpttPreSessionStatus?> = _status
    private val mutex = Mutex()
    @Volatile var wanted = false
        private set
    @Volatile private var implicit = false
    @Volatile internal var dialog: Dialog? = null
    @Volatile private var uri: String? = null
    @Volatile private var ports: MediaPorts? = null
    @Volatile internal var local: LocalMedia? = null
    @Volatile internal var remote: RemoteMedia? = null
    @Volatile private var phase = "idle"
    private val control = PreSessionControl(0)
    /** The call over the session; [pending] its Connect while this client's REFER or answer waits for it. */
    @Volatile internal var call: Call? = null
    @Volatile private var pending: CompletableDeferred<McpcMessage?>? = null
    @Volatile private var calls = 0
    @Volatile private var lastControl: String? = null
    @Volatile private var refreshes = 0
    @Volatile private var modified = 0
    @Volatile private var resumed = 0
    @Volatile private var reestablished = 0
    @Volatile private var error: String? = null
    @Volatile private var releaseReason: String? = null
    @Volatile private var sessionExpires = 0
    private var reader: Job? = null
    private var refresher: Job? = null
    private val origin = McpttSdp.Origin()
    /** RFC 8445: the session's ICE agent (null: none, an address that is not IPv4); [iceJob] its readers and timer. */
    @Volatile internal var ice: IceAgent? = null
    @Volatile private var iceRemote: String? = null
    @Volatile private var iceRestarts = 0
    private var iceJob: Job? = null
    /** Without an agent (an IPv6 address): the host candidates are still offered, with these credentials. */
    private val ufrag = newId().take(8)
    private val password = newId() + newId().take(8)

    /** The CSK protection of the session's control channel ([controlKeys]), kept from one session to the next. */
    private var controlKeys: CallProtection? = null

    private val preUri get() = "${svc.config.psi};mcptt-pre-established"
    private fun event(text: String) = svc.event("pre-established session: $text")

    private fun publish() {
        _status.value = McpttPreSessionStatus(phase, uri, dialog?.callId, control.state.name.lowercase().replace('_', '-'), implicit,
            call?.id, calls, lastControl, local?.floorPriority, refreshes, modified, resumed, reestablished, error, releaseReason,
            ports?.audioPort, ports?.floorPort, ice?.state?.name?.lowercase() ?: "none", ice?.needsUpdatedOffer() == true,
            ice?.selected(IceStream.AUDIO, 1)?.toString(), iceRestarts)
    }

    /**
     * An established session, not in use (TS 24.380 §9.2.2.3), its media negotiated: calls go over it. Protected
     * calls too (see the header).
     */
    val usable: Boolean get() = phase == "established" && call == null && remote != null && ports != null &&
        control.state == PreSessionControlState.NOT_IN_USE

    /** The session has a media plane control channel: its answer took the media-floor control section. */
    internal val hasControl: Boolean get() = remote?.floorControl == true

    /** The session's media for a call over it: its ports and its local media (TS 24.379 §6.3.2.1.1.2). */
    internal fun media(): Pair<MediaPorts, LocalMedia> = (ports ?: throw CallError("no pre-established session")) to
        (local ?: throw CallError("no pre-established session")).copy(implicitRequest = false, granted = false, floorPriority = null)

    // Establishment (TS 24.379 §8.2.1).

    /**
     * TS 24.379 §8.2.1: step 1 the media (speech, RTCP and floor sockets) and host candidates; steps 2-10 an initial
     * INVITE to the PSI identifying pre-established session set-up (§6.3.1.1) with an SDP offer only (TS 37.579-1 table
     * 5.3.3.4-1: Accept "application/sdp"): the MCPTT feature tag and ICSI, Supported "timer" and Session-Expires, an
     * implicit floor request when asked (§6.4). The 2xx: the session's URI in its Contact (§8.2.2 step 9 a).
     */
    suspend fun establish(implicitFloor: Boolean = false): McpttPreSessionStatus = mutex.withLock {
        if (phase in setOf("establishing", "established", "releasing")) throw CallError("a pre-established session already exists")
        wanted = true
        implicit = implicitFloor
        establishLocked()
        _status.value!!
    }

    private suspend fun establishLocked() {
        phase = "establishing"; error = null; releaseReason = null; call = null
        val flow = svc.ua.flow ?: throw CallError("not connected")
        val address = flow.connection.localHost
        ports?.close()
        val bound = MediaPorts.bind(InetAddress.getByName(address), svc.client.config.media.portRange)
        // A call's audio reader ends within this when its call does, leaving the socket to the next call.
        bound.audio.soTimeout = SOCKET_TIMEOUT_MS
        bound.floor.soTimeout = SOCKET_TIMEOUT_MS
        ports = bound
        // TS 24.379 §8.2.1 step 4 with §6.2.1: with protected media the speech is offered RTP/SAVP (TS 33.180 §7.5), the
        // calls over the session being keyed end to end (as the Linux client's session offer).
        local = LocalMedia(address, bound.audioPort, bound.floorPort, McpttSdp.newFloorSsrc(), queueing = svc.client.mcpttFloorQueue,
            implicitRequest = implicit, protected = svc.protectedMedia)
        // TS 24.379 §8.2.1 step 1 (RFC 8445 §5.1.1.1): the agent and its host candidates; its checks answered at once.
        newAgent(); iceRemote = null
        startIce(bound)
        publish()
        val request = svc.ua.newRequest("INVITE", preUri, NameAddr(preUri))
        svc.commonHeaders(request, initialInvite = true)
        request.headers.add("Session-Expires", svc.config.sessionExpires.coerceAtLeast(90).toString()).add("Min-SE", "90")
            .add("Accept", "application/sdp").add("Content-Type", "application/sdp")
        val invite = SipRequest(request.method, request.uri, request.headers, offer().toByteArray())
        val response = try { svc.ua.send(invite) } catch (e: Exception) { fail(e.message ?: "INVITE failed"); throw CallError("pre-established session: ${e.message}") }
        if (!response.isSuccess) {
            fail("${response.status} ${response.reason}" + (response.headers["Warning"]?.let { " ($it)" } ?: ""))
            throw CallError("pre-established session: $error", response.status)
        }
        val sent = svc.ua.lastSent[invite.callId] ?: invite
        val d = Dialog.fromResponse(sent, response)
        svc.ua.ack(d, sent)
        dialog = d
        uri = response.headers["Contact"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() } ?: d.remoteTarget
        remote = sdpOf(response)?.let { runCatching { McpttSdp.remote(it) }.getOrNull() }
        if (remote != null) iceMedia(sdpOf(response)!!)
        if (remote == null) { runCatching { svc.ua.send(svc.ua.inDialog(d, "BYE"), d) }; fail("2xx without a usable SDP answer"); throw CallError("pre-established session: $error") }
        // TS 24.380 §4.3: the Acknowledge carries the participating function's "mc_floor_ssrc".
        control.ssrc = controlSsrc(remote!!)
        control.started()
        phase = "established"
        startReader()
        timer(response.headers["Session-Expires"], ourRequest = true)
        publish()
        event("$uri established (audio ${bound.audioPort}, floor ${bound.floorPort})")
    }

    /** The SSRC of our control messages: the participating function's "mc_floor_ssrc", without one our own (§14.3.8). */
    private fun controlSsrc(remote: RemoteMedia): Long = remote.floorSsrc ?: local?.floorSsrc ?: 0L

    private fun fail(why: String) {
        error = why; phase = "failed"
        stopIce()
        ports?.close(); ports = null
        publish()
        event("failed: $why")
    }

    private fun sdpOf(message: org.openmcx.client.sip.SipMessage) =
        Multipart.parse(message.contentType, message.body).firstOrNull { it.mediaType == "application/sdp" }?.text

    /** TS 24.379 §8.2.1 steps 9-10 with RFC 8839 §5.1, §5.4: the session's offer with its agent's credentials and candidates. */
    private fun offer(media: LocalMedia = local!!): String = iceSdp(McpttSdp.offer(media, origin), media, media.floorControl)

    /** The session's answer to the participating function's offer (§8.3.1.2 step 2 a), its "mc_priority" returned (TS 24.380 §14.3.3). */
    private fun answer(offer: RemoteMedia, media: LocalMedia = local!!): String =
        iceSdp(McpttSdp.answer(offer, media, origin), media, offer.floorControl && media.floorControl)

    private fun iceSdp(sdp: String, media: LocalMedia, control: Boolean): String = ice?.let { IceSdp.write(sdp, it.local, control) }
        ?: withIce(sdp, ufrag, password, media.address, media.audioPort, media.audioPort + 1, if (control) media.floorPort else null)

    // ICE (RFC 8445), as the Linux client's pre-established session.

    /** RFC 8445 §5.1.1.1, §5.3: a controlling agent with host candidates on the session's sockets (null for a non-IPv4 address). */
    private fun newAgent() {
        val p = ports ?: return
        val l = local ?: return
        ice = runCatching {
            IceAgent(true, IceLocalSockets(l.address, p.audioPort, p.audioPort + 1, p.floorPort), sender = { stream, component, packet, to ->
                val socket = when { stream == IceStream.CONTROL -> p.floor; component == 2 -> p.rtcp; else -> p.audio }
                socket.send(DatagramPacket(packet, packet.size, InetSocketAddress(java.net.InetAddress.getByAddress(to.ip), to.port)))
            })
        }.onFailure { event("no ICE agent: ${it.message}") }.getOrNull()
    }

    /**
     * TS 24.379 §8.2.1 ("Upon receiving a SIP 2xx response ... shall interact with the media plane"), §8.3.1.1, §8.3.1.2
     * (as the Linux client's pre_session_media): the ICE attributes of the participating function's answer or offer: the
     * first starts the checks (RFC 8445 §6.1.4); new credentials restart them (§9) with a new agent of this client, whose
     * credentials the next answer or offer carries. Returns whether ICE restarted.
     */
    private fun iceMedia(sdp: String): Boolean {
        val agent = ice ?: return false
        val described = runCatching { IceSdp.parse(sdp) }.onFailure { event("ICE attributes refused: ${it.message}") }.getOrNull() ?: return false
        val previous = iceRemote
        iceRemote = described.ufrag
        try {
            if (agent.state == IceState.GATHERED) {
                agent.start(described)
                event("ICE checks started (${described.audio.size + described.control.size} candidates of the participating function)")
            } else if (described.ufrag != previous) {
                newAgent()
                ice?.start(described)
                iceRestarts++
                event("ICE restarted (new credentials of the participating function)")
                publish()
                return true
            }
        } catch (e: Exception) { event("ICE not started: ${e.message}") }
        publish()
        return false
    }

    /** The session's STUN readers (RFC 7983: RTCP always, speech outside a call) and the agent's timer; the outcome reported once. */
    private fun startIce(p: MediaPorts) {
        iceJob?.cancel()
        p.rtcp.soTimeout = SOCKET_TIMEOUT_MS
        iceJob = svc.scope.launch(Dispatchers.IO) {
            launch { stunReader(p.rtcp, IceStream.AUDIO, 2) { false } }
            // The speech socket is the call's while its media runs (its MediaSession reads it and hands STUN on).
            launch { stunReader(p.audio, IceStream.AUDIO, 1, speech = true) { call?.media?.isStarted == true } }
            var last: IceState? = null
            while (isActive && !p.audio.isClosed) {
                val agent = ice
                agent?.tick()
                val state = agent?.state
                if (state != last) {
                    if (state == IceState.COMPLETED || state == IceState.FAILED)
                        event("ICE ${state.name.lowercase()}" + (agent.selected(IceStream.AUDIO, 1)?.let { ", speech to $it" } ?: "") +
                            if (agent.needsUpdatedOffer()) " (nominated local candidate not the default)" else "")
                    last = state
                    publish()
                }
                delay(if (state == IceState.CHECKING) IceAgent.TA else 200)
            }
        }
    }

    private fun stopIce() { iceJob?.cancel(); iceJob = null; ice = null; iceRemote = null }

    private suspend fun stunReader(socket: java.net.DatagramSocket, stream: IceStream, component: Int, speech: Boolean = false,
                                   paused: () -> Boolean) {
        val buffer = ByteArray(1500)
        iceReaders.incrementAndGet()
        try { while (kotlinx.coroutines.currentCoroutineContext().isActive && !socket.isClosed) {
            if (paused()) { delay(50); continue }
            val packet = DatagramPacket(buffer, buffer.size)
            try { socket.receive(packet) } catch (e: java.net.SocketTimeoutException) { continue } catch (e: Exception) { if (socket.isClosed) return else continue }
            if (Stun.isStun(buffer, packet.length)) stun(stream, component, buffer.copyOf(packet.length), packet.socketAddress as InetSocketAddress)
            // The first speech of a call whose media started while this reader waited goes to the call; outside a call
            // (none is sent to an idle session) it is dropped.
            else if (speech) call?.media?.audioPacket(buffer.copyOf(packet.length))
        } } finally { iceReaders.decrementAndGet() }
    }

    /** The ICE readers of the session's sockets still reading (none once the sockets are handed over). */
    private val iceReaders = java.util.concurrent.atomic.AtomicInteger()
    internal val iceReading: Boolean get() = iceReaders.get() > 0

    /** RFC 8445 §7: a STUN packet of the session's sockets to its agent. */
    internal fun stun(stream: IceStream, component: Int, packet: ByteArray, from: InetSocketAddress) {
        val agent = ice ?: return
        val address = from.address?.address ?: return
        agent.receive(stream, component, packet, StunAddress(address, from.port))
    }

    /** A call's speech socket's STUN ([MediaSession.stunSink]). */
    internal fun audioStun(packet: ByteArray, from: InetSocketAddress) = stun(IceStream.AUDIO, 1, packet, from)

    /**
     * RFC 8445 §8.1.1 / §12: once ICE completed, the media go to the selected pairs: the speech and control addresses
     * of [r] replaced by theirs (the same as the SDP's with host candidates on both sides).
     */
    internal fun selectedRemote(r: RemoteMedia): RemoteMedia {
        val agent = ice?.takeIf { it.state == IceState.COMPLETED } ?: return r
        val speech = agent.selected(IceStream.AUDIO, 1)
        val control = agent.selected(IceStream.CONTROL, 1)
        // RemoteMedia has one address for both: a selection splitting them keeps the SDP's.
        if (speech != null && control != null && speech.host != control.host) return r
        val host = (speech ?: control)?.host ?: return r
        return r.copy(address = host, audioPort = speech?.port ?: r.audioPort, floorPort = control?.port ?: r.floorPort)
    }

    // The session timer (RFC 4028), as the MCData session's.

    private fun timer(value: String?, ourRequest: Boolean) {
        val interval = value?.substringBefore(';')?.trim()?.toIntOrNull() ?: 0
        if (interval <= 0) { if (ourRequest) { sessionExpires = 0; refresher?.cancel() }; return }
        sessionExpires = interval
        val named = value!!.substringAfter("refresher=", "").substringBefore(';').trim().lowercase()
        val ours = if (ourRequest) named != "uas" else named == "uas"
        refresher?.cancel()
        if (!ours) return
        val due = System.currentTimeMillis() + interval * 500L
        refresher = svc.scope.launch {
            while (System.currentTimeMillis() < due) delay(minOf(30_000L, maxOf(1L, due - System.currentTimeMillis())))
            refresh()
        }
    }

    /** RFC 4028 §10 with TS 24.379 §8.3.1.1: a re-INVITE in the session's dialog with its media (a new Contact after a new flow). */
    private suspend fun refresh(media: LocalMedia? = local): Boolean {
        val d = dialog ?: return false
        val m = media ?: return false
        val request = svc.ua.inDialog(d, "INVITE")
        request.headers.add("Contact", svc.client.sessionContact(McService.MCPTT)).add("Supported", "timer")
            .add("Session-Expires", "${if (sessionExpires > 0) sessionExpires else svc.config.sessionExpires.coerceAtLeast(90)};refresher=uac")
            .add("Content-Type", "application/sdp")
        val reinvite = SipRequest("INVITE", request.uri, request.headers, offer(m).toByteArray())
        val response = runCatching { svc.ua.send(reinvite, d) }.getOrElse { event("refresh: ${it.message}"); return false }
        if (!response.isSuccess) {
            event("refresh: ${response.status} ${response.reason}")
            if (response.status == 481 || response.status == 408) ended("refresh ${response.status}")
            return false
        }
        svc.ua.ack(d, svc.ua.lastSent[reinvite.callId] ?: reinvite)
        sdpOf(response)?.let { sdp -> runCatching { McpttSdp.remote(sdp) }.getOrNull()?.let { remote = it; control.ssrc = controlSsrc(it); iceMedia(sdp) } }
        refreshes++
        timer(response.headers["Session-Expires"], ourRequest = true)
        publish()
        return true
    }

    /**
     * TS 24.379 §8.3.1.1: the user modifies the session outside a call: the session's offer asking (or no longer asking)
     * for implicit floor control (§6.4), by re-INVITE or by UPDATE (RFC 3311); the previous media kept until the 2xx.
     */
    suspend fun modify(implicitFloor: Boolean? = null, update: Boolean = false): McpttPreSessionStatus = mutex.withLock {
        val d = dialog?.takeIf { phase == "established" } ?: throw CallError("no established pre-established session to modify")
        if (call != null) throw CallError("the pre-established session carries a call")
        val media = local!!.copy(implicitRequest = implicitFloor ?: implicit)
        val request = svc.ua.inDialog(d, if (update) "UPDATE" else "INVITE")
        request.headers.add("Contact", svc.client.sessionContact(McService.MCPTT)).add("Content-Type", "application/sdp")
        val sent = SipRequest(request.method, request.uri, request.headers, offer(media).toByteArray())
        val response = svc.ua.send(sent, d)
        if (!update && response.isSuccess) svc.ua.ack(d, svc.ua.lastSent[sent.callId] ?: sent)
        if (!response.isSuccess) throw CallError("modification: ${response.status} ${response.reason}", response.status)
        implicit = media.implicitRequest
        local = media
        sdpOf(response)?.let { sdp -> runCatching { McpttSdp.remote(sdp) }.getOrNull()?.let { remote = it; iceMedia(sdp) } }
        modified++
        publish()
        event("modified by ${request.method}: implicit floor request $implicit")
        _status.value!!
    }

    // Release (TS 24.379 §8.4.1.1).

    /** TS 24.379 §8.4.1.1: BYE in the session's dialog (steps 1-3); the media plane resources go (step 4). */
    suspend fun release(): McpttPreSessionStatus = mutex.withLock {
        wanted = false
        val d = dialog ?: throw CallError("no pre-established session to release")
        phase = "releasing"; publish()
        call?.let { svc.release(it, "released with the pre-established session") }
        runCatching { withTimeoutOrNull(5_000) { svc.ua.send(svc.ua.inDialog(d, "BYE"), d) } }
        ended("released by the user")
        _status.value!!
    }

    /** TS 24.379 §8.4.1.2 / TS 24.380 §9.2.2.3.3: the session ended; its media plane resources released, a call over it with them. */
    private fun ended(why: String, keepPorts: Boolean = false) {
        refresher?.cancel(); refresher = null
        control.stopped()
        pending?.complete(null); pending = null
        call?.let { c -> svc.scope.launch { svc.release(c, "pre-established session ended: $why") } }
        call = null
        dialog = null
        reader?.cancel(); reader = null
        stopIce()
        if (!keepPorts) { ports?.close(); ports = null }
        phase = "released"; releaseReason = why
        publish()
        event("released: $why")
    }

    // Protection (TS 24.380 §13.3.3): the control channel's messages, call control and floor control, under the CSK.

    /** The session's control protection, under the CSK in use; null without one (nothing is then sent or accepted). */
    @Synchronized private fun controlKeys(): CallProtection? {
        val csk = svc.client.cskOf(McService.MCPTT) ?: return controlKeys
        val keys = controlKeys ?: CallProtection(csk, null, null, mcvideo = false).also { controlKeys = it }
        cskChanged(csk)
        return keys
    }

    /** The CSK changed (TS 24.379 §7.2.5): the session's control goes on under it. */
    @Synchronized internal fun cskChanged(csk: KeyMessage) {
        try {
            if (controlKeys?.rekeyControl(csk, goesOn = call != null) == true) event("control re-keyed to the CSK %08x".format(csk.csbId))
        } catch (e: Exception) { event("control not re-keyed: ${e.message}") }
    }

    /**
     * The protection [keys] of a call on the session's media. The SSRCs of its floor control are the session's, so it
     * goes on from the session's and the earlier calls' (RFC 3711 §3.4): no SRTCP index is used twice under the CSK.
     */
    internal fun continued(keys: CallProtection?): CallProtection? {
        if (keys?.protectsControl != true) return keys
        val held = controlKeys() ?: throw CallError("no MCPTT CSK for protected floor control")
        try { keys.continueControl(held) } catch (e: SrtpError) { throw CallError("floor control: ${e.message}") }
        controlKeys() // a CSK that changed since [keys] were made
        return keys
    }

    // Calls over the session (TS 24.379 §10.1.1.2.2.1, §10.1.2.2.2.1, §11.1.1.2.2.1, §11.1.6.2.2.1).

    /**
     * The REFER outside a dialog to the session's identity: Refer-To a cid URL naming the resource list whose entries
     * are the targets (one: the group or the called user; several: a first-to-answer call, §11.1.1.2.2.1 step 9), each
     * with [entryHeaders] (the group call's two Accept-Contact; the private call's Answer-Mode or Priv-Answer-Mode) and
     * the hname "body" with the MCPTT-Info (protected under the CSK, §6.6.2.1) and the SDP offer (the session's media,
     * with the call's implicit floor request, floor priority and direction, §6.4); Refer-Sub "false", Supported
     * "norefersub", Require "multiple-refer", Target-Dialog, P-Preferred-Service, To the PSI of the session's INVITE
     * (TS 37.579-1 table 5.5.2.12-1), the Resource-Priority of a priority call (§10.1.2.2.2.1 steps 5, 7).
     *
     * Its 2xx: 'U: Pre-established session in use' (TS 24.380 §9.2.2.3.5) and the Connect follows with the call's
     * session identity (§4.1.2.2); a Disconnect instead is a refusal (§9.2.2.3.4).
     */
    internal suspend fun originate(c: Call, targets: List<String>, info: McpttInfo, offered: LocalMedia, entryHeaders: List<Pair<String, String>>,
                                   resourcePriority: String?, accepted: (() -> Unit)? = null): McpcMessage {
        val d = dialog ?: throw CallError("no pre-established session")
        val session = uri ?: throw CallError("no pre-established session")
        val entryBody = svc.client.protection.mcpttBodies(listOf(
            Part("application/sdp", offer(offered).toByteArray(), listOf("Content-ID" to "<${newId()}@mcx>")),
            Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray(), listOf("Content-ID" to "<${newId()}@mcx>"))))
        val contentId = "${newId()}@mcx"
        val list = ResourceLists.encode(targets.map { entryUri(it, entryHeaders, entryBody) })
        val request = svc.ua.newRequest("REFER", session, NameAddr(preUri))
        request.headers.add("Refer-To", "<cid:$contentId>").add("Refer-Sub", "false").add("Supported", "norefersub")
            .add("Require", "multiple-refer").add("Target-Dialog", targetDialog(d)).add("P-Preferred-Service", Icsi.MCPTT)
            .add("Contact", svc.client.sessionContact(McService.MCPTT))
        resourcePriority?.let { request.headers.add("Resource-Priority", it) }
        val (type, body) = Multipart.encode(listOf(Part(ResourceLists.CONTENT_TYPE, list.toByteArray(), listOf("Content-ID" to "<$contentId>"))))
        request.headers.add("Content-Type", type)
        event("call ${c.id}: REFER to ${targets.joinToString()} (${info.sessionType})")
        val (connect, response) = refer(c, SipRequest("REFER", request.uri, request.headers, body), accepted)
        // TS 24.379 §11.1.8.2.3 2) b): the target's dialog, when the answer to a call announcing a transfer names it. Over
        // the session the client gets no 200 (OK) of the target's: only a <replaces-header-value> in the REFER's 2xx
        // counts; without one the announced transfer goes on by 2) d).
        if (info.service["transfer-announced-ind"] == "true")
            c.transferReplaces = runCatching { Multipart.parse(response.contentType, response.body) }.getOrDefault(emptyList())
                .firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }
                ?.let { runCatching { McpttInfo.parse(it.text) }.getOrNull() }?.service?.get("replaces-header-value")
        return connect
    }

    /**
     * TS 24.379 §17.2.2.2.1 (§17.2.5.2.1 for a [rejoin] of the MCPTT session identity it names): the ad hoc group call
     * REFER outside a dialog to the session's identity (1)), Refer-Sub "false" (2)), Supported "norefersub" (3)),
     * Require "multiple-refer" (4)), P-Preferred-Service (6)), Target-Dialog (16)), the Contact with the MCPTT feature
     * tags (17)) and the Resource-Priority of a priority call. Unlike the other calls' REFERs, its MCPTT-Info (12):
     * <session-type> "adhoc", the client ID, the criteria of 8) f)) and SDP offer (14), the session's media with the
     * call's implicit floor request, §6.4; only with one, [offered], as the Linux client) are bodies of the REFER
     * itself, multipart/mixed with the SDP first (15), §6.5):
     *  - 7) the users [targets]: a) the Refer-To a cid URL naming the resource list (c) its Content-ID), b) one entry
     *    per user with the two Accept-Contact header fields in the headers portion of its "uri";
     *  - 8) the [criteria]: a) the Refer-To a cid URL naming the MCPTT-Info body (d) its Content-ID); b), c) the two
     *    Accept-Contact header fields, which have no entry to go in, on the REFER;
     *  - §17.2.5.2.1: the Refer-To the session identity with, in the headers portion of its URI, the two Accept-Contact,
     *    Content-Type "application/vnd.3gpp.mcptt-info+xml" and the hname "body" the MCPTT-Info (<session-type> "adhoc").
     * Its 2xx (§17.2.2.2.1 2xx 3)): the ad hoc group identity in <mcptt-calling-group-id>, if given (else the Connect's).
     * Returned: the Connect and the 2xx's MCPTT-Info (its <preconfigured-group-id>, 2xx 2)).
     */
    internal suspend fun originateAdhoc(c: Call, targets: List<String>, criteria: Boolean, rejoin: String?, info: McpttInfo,
                                        offered: LocalMedia?, resourcePriority: String?): Pair<McpcMessage, McpttInfo?> {
        val d = dialog ?: throw CallError("no pre-established session")
        val session = uri ?: throw CallError("no pre-established session")
        if (rejoin == null && !criteria && targets.isEmpty()) throw CallError("an ad hoc group call names its participants or the criteria for them")
        val contentId = "${newId()}@mcx"
        val infoXml = info.encode().toByteArray()
        val referTo = if (rejoin != null) {
            // The MCPTT-Info in the Refer-To, protected as an entry's (§6.6.2.1).
            val protectedInfo = svc.client.protection.mcpttBodies(listOf(Part(McpttInfo.CONTENT_TYPE, infoXml))).single()
            "<" + uriWithHeaders(rejoin, ADHOC_ACCEPT_CONTACTS + listOf("Content-Type" to protectedInfo.contentType)) +
                "&body=${escapeUriHeader(protectedInfo.content)}>"
        } else "<cid:$contentId>"
        val request = svc.ua.newRequest("REFER", session, NameAddr(preUri))
        request.headers.add("Refer-To", referTo).add("Refer-Sub", "false").add("Supported", "norefersub")
            .add("Require", "multiple-refer").add("Target-Dialog", targetDialog(d)).add("P-Preferred-Service", Icsi.MCPTT)
            .add("Contact", svc.client.sessionContact(McService.MCPTT))
        if (rejoin == null && criteria) ADHOC_ACCEPT_CONTACTS.forEach { (k, v) -> request.headers.add(k, v) }
        resourcePriority?.let { request.headers.add("Resource-Priority", it) }
        val parts = listOfNotNull(offered?.let { Part("application/sdp", offer(it).toByteArray()) }).toMutableList()
        when {
            rejoin != null -> Unit
            criteria -> parts += Part(McpttInfo.CONTENT_TYPE, infoXml, listOf("Content-ID" to "<$contentId>"))
            else -> {
                parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(targets.map { uriWithHeaders(it, ADHOC_ACCEPT_CONTACTS) }).toByteArray(),
                    listOf("Content-ID" to "<$contentId>"))
                parts += Part(McpttInfo.CONTENT_TYPE, infoXml)
            }
        }
        // A rejoin without an implicit floor request has no body (17.2.5.2.1: the MCPTT-Info is in the Refer-To).
        val body = if (parts.isEmpty()) ByteArray(0) else Multipart.encode(parts).let { (type, bytes) -> request.headers.add("Content-Type", type); bytes }
        event("call ${c.id}: ad hoc REFER " + when { rejoin != null -> "rejoining $rejoin"; criteria -> "by criteria ${info.participantCriteria}"
            else -> "to ${targets.joinToString()}" })
        val (connect, response) = refer(c, SipRequest("REFER", request.uri, request.headers, body))
        val answered = runCatching { Multipart.parse(response.contentType, response.body) }.getOrDefault(emptyList())
            .firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { runCatching { McpttInfo.parse(it.text) }.getOrNull() }
        answered?.callingGroupId?.let { c.groupId = it }
        return connect to answered
    }

    /**
     * The REFER of a call over the session, [request]; its 2xx: 'U: Pre-established session in use' (TS 24.380
     * §9.2.2.3.5) and the Connect that follows (§4.1.2.2), returned with the 2xx; a refusal or no Connect: a CallError.
     * [accepted]: told of the 2xx, before the Connect is awaited.
     */
    private suspend fun refer(c: Call, request: SipRequest, accepted: (() -> Unit)? = null): Pair<McpcMessage, SipResponse> {
        val d = dialog ?: throw CallError("no pre-established session")
        val waiting = CompletableDeferred<McpcMessage?>()
        mutex.withLock {
            if (!usable) throw CallError("the pre-established session is in use")
            call = c; pending = waiting
            c.preEstablished = true; c.dialog = d
            publish()
        }
        val response = try { svc.ua.send(request) }
            catch (e: Exception) { free(c); throw CallError("REFER: ${e.message}") }
        if (c.type == CallType.PRIVATE) svc.privateCallAnswered(response.status, response.headers["Warning"])
        if (!response.isSuccess) {
            free(c)
            if (c.type == CallType.PRIVATE) {
                val warning = response.headers["Warning"]
                c.forwardedRefusal = PrivateServiceRules.forwarded(response.status, warning)
                // §11.1.1.2.2.1 (480 "175") 1), 2): a forwarding request is awaited.
                if (PrivateServiceRules.forwardedBy175(response.status, warning)) c.peer?.let { svc.services.awaitForwardingRequest(it) }
            }
            throw CallError("REFER: ${response.status} ${response.reason}" + (response.headers["Warning"]?.let { " (${it})" } ?: ""), response.status)
        }
        control.referAccepted()
        accepted?.invoke()
        // TS 24.379 §11.1.6.2.2.3 step 1 b: an ambient listening call's release capability.
        if (c.ambientType != null) c.mayRelease = PrivateServiceRules.ambientReleaseAllowed(response.headers.values("Feature-Caps"))
        publish()
        val connect = withTimeoutOrNull(CONNECT_TIMEOUT_MS) { waiting.await() }
        if (connect == null) {
            if (call === c) free(c)
            throw CallError(if (lastControl?.startsWith("Disconnect") == true) "refused (Disconnect)" else "no Connect for the call over the pre-established session")
        }
        return connect to response
    }

    /**
     * TS 24.379 §6.2.4.2: the user leaves the call keeping the session: REFER outside a dialog to the session's identity,
     * Refer-To the MCPTT session identity with method "BYE", Refer-Sub "false", Supported "norefersub", Target-Dialog
     * (steps 2-10); its 2xx: 'U: Pre-established session not in use' (TS 24.380 §9.2.2.4.6) and the call ends.
     */
    internal suspend fun leave(c: Call, releaseAll: Boolean = false, releaseReason: String? = null) {
        val d = dialog
        val session = uri
        if (d != null && session != null) {
            val identity = c.sessionUri ?: session
            val request = svc.ua.newRequest("REFER", session, NameAddr(preUri))
            // §11.1.1.2.2.1 (re-INVITE) 1) a) iv) D) I) with §11.1.3.1.2.1: the BYE carries the <release-reason>, in the
            // hname "body" of the Refer-To (protected as an entry's, §6.6.2.1), as the Linux client's pre_session_leave.
            val referTo = if (releaseReason == null) "<$identity;method=BYE>" else {
                val info = svc.client.protection.mcpttBodies(listOf(Part(McpttInfo.CONTENT_TYPE,
                    McpttInfo(releaseReason = releaseReason).encode().toByteArray()))).single()
                "<" + uriWithHeaders("$identity;method=BYE", listOf("Content-Type" to info.contentType)) + "&body=${escapeUriHeader(info.content)}>"
            }
            request.headers.add("Refer-To", referTo).add("Refer-Sub", "false").add("Supported", "norefersub")
                .add("Target-Dialog", targetDialog(d)).add("P-Preferred-Service", Icsi.MCPTT)
                .add("Contact", svc.client.sessionContact(McService.MCPTT))
            // §17.2.3.2.1 1): the originator's release of its ad hoc group session for all (§6.2.5.2) says so.
            if (releaseAll) request.headers.add("Reason", "SIP;cause=200;text=\"User requested release\"")
            val response = runCatching { withTimeoutOrNull(5_000) { svc.ua.send(request) } }.getOrNull()
            event("call ${c.id}: REFER BYE${if (releaseAll) " (release for all)" else ""}: ${response?.status}")
            if (response?.isSuccess == true) control.leaveAccepted()
        }
        free(c)
        svc.release(c, "released")
    }

    /** The call left the session (released, refused): the session is free again, its media kept. */
    internal fun free(c: Call) {
        if (call !== c) return
        call = null; pending = null
        if (control.state == PreSessionControlState.IN_USE) control.leaveAccepted()
        publish()
        // A session replaced by a call's INVITE is made again once that call is over.
        if (phase == "replaced" && wanted && svc.active == null) svc.scope.launch { runCatching { reestablish() } }
    }


    // The media plane control channel (TS 24.380 §4.1.2.1, §9.2.2).

    private fun startReader() {
        reader?.cancel()
        val socket = ports?.floor ?: return
        reader = svc.scope.launch(Dispatchers.IO) {
            val buffer = ByteArray(1500)
            while (isActive && dialog != null && !socket.isClosed) {
                val packet = DatagramPacket(buffer, buffer.size)
                try { socket.receive(packet) } catch (e: java.net.SocketTimeoutException) { continue } catch (e: Exception) { break }
                val raw = buffer.copyOf(packet.length)
                // RFC 7983: an ICE connectivity check (or keep-alive) of the control channel, to the agent.
                if (Stun.isStun(raw)) { stun(IceStream.CONTROL, 1, raw, packet.socketAddress as InetSocketAddress); continue }
                val media = call?.media
                // TS 24.380 §13.3.3: protected, a packet that does not authenticate is dropped, never read in the clear.
                val clear = if (!svc.protectedFloor) raw else controlKeys()?.unprotectControl(raw)
                if (clear == null) { event("control channel: packet failed authentication, dropped"); continue }
                runCatching {
                    if (McpcMessage.isMcpc(clear)) McpcMessage.decode(clear)?.let { control(it) }
                    else media?.floorPacket(clear)
                }.onFailure { event("control channel: ${it.message}") }
            }
        }
    }

    private suspend fun send(message: McpcMessage) {
        val r = remote ?: return
        val clear = message.encode()
        val data = if (!svc.protectedFloor) clear else controlKeys()?.protectControl(clear)
            ?: return event("control: $message not sent: no usable floor key")
        val to = selectedRemote(r)
        withContext(Dispatchers.IO) { ports?.floor?.send(DatagramPacket(data, data.size, InetSocketAddress(to.address, to.floorPort))) }
        event("control → $message")
    }

    /**
     * TS 24.380 §9.2.2.3.2, §9.2.2.4.2, §9.2.2.3.4, §9.2.2.4.5: a Connect or Disconnect, acknowledged as the state
     * machine says. A Connect to this client's own REFER (or re-INVITE answer) confirms its call (§4.1.2.2); one without
     * a call of this client offers one (automatic commencement, TS 24.379 §6.3.2.2.5.3): accepted, unless the user is in
     * another call ('Busy') or it would need end-to-end keys ('Not Accepted'); a Disconnect ends the call over the session.
     */
    private suspend fun control(message: McpcMessage) {
        lastControl = message.toString()
        event("control ← $message")
        when (message.type) {
            McpcType.CONNECT -> {
                val own = call != null && pending != null
                var keyed: McpttService.ConnectKeying.Keyed? = null
                val answer = when {
                    own -> McpcReasonCode.ACCEPTED
                    call != null || svc.active != null -> McpcReasonCode.BUSY
                    // A PCK this client would not use (its media not protected).
                    !svc.protectedMedia -> if (message.pckIMessage != null) McpcReasonCode.NOT_ACCEPTED else McpcReasonCode.ACCEPTED
                    // Protected media (TS 24.380 §9.2.2.3.2): keyed as the Linux client, else refused with its reason.
                    else -> when (val k = svc.connectKeys(message)) {
                        is McpttService.ConnectKeying.Keyed -> { keyed = k; McpcReasonCode.ACCEPTED }
                        is McpttService.ConnectKeying.Refused -> { event("protected call offered by Connect refused: ${k.why}"); k.reasonCode }
                    }
                }
                val outcome = control.connect(message, answer)
                outcome.acknowledge?.let { send(it) }
                if (own) { val w = pending; pending = null; w?.complete(message) }
                else if (outcome.callStarted && answer == McpcReasonCode.ACCEPTED) offeredByConnect(message, keyed)
            }
            McpcType.DISCONNECT -> {
                val outcome = control.disconnect(message)
                outcome.acknowledge?.let { send(it) }
                val c = call
                val w = pending
                if (w != null) { pending = null; w.complete(null) }
                else if (c != null) {
                    call = null
                    // §17.2.2.2.1 "On call release by interaction with the media plane" (TS 24.380 §9.2.2): an ad hoc group call
                    // released by the server (G.15, G.18: the release request received), then §6.2.8.1.27.
                    if (c.type == CallType.ADHOC && c.adhocRelease == AdhocPriorityTransitions.Release.LEFT)
                        c.adhocRelease = AdhocPriorityTransitions.Release.BY_SERVER
                    // §11.1.6.2.2.5: an ambient listening call the INFO of §11.1.6.2.2.4 announced ends with its reason.
                    svc.release(c, c.terminating?.let { "released by the server (Disconnect): $it" } ?: "released by the server (Disconnect)")
                }
            }
        }
        publish()
    }

    /** TS 24.380 §9.2.2.3.2 1 b-d with TS 24.379 §10.1.1.2.2.2 by Connect (automatic commencement): the call takes the session's media. */
    private suspend fun offeredByConnect(connect: McpcMessage, keyed: McpttService.ConnectKeying.Keyed? = null) {
        val type = when (connect.sessionType) { McpcSessionType.PRIVATE -> CallType.PRIVATE; McpcSessionType.CHAT -> CallType.CHAT; else -> CallType.PREARRANGED }
        val noControl = connect.controlChannel == 0
        val c = Call(svc.ids.incrementAndGet(), type, false, connect.invitingUser, connect.groupIdentity?.takeIf { type != CallType.PRIVATE })
        c.floorControl = !noControl
        c.preEstablished = true
        c.dialog = dialog
        c.sessionUri = connect.sessionIdentity
        // TS 33.180 §7.3, §7.4: a protected call's speech under the PCK of the Connect or the group's GMK.
        if (keyed != null) {
            c.keys = keyed.pck to keyed.gmk
            if (keyed.keyGroup != null && keyed.keyGroup != c.groupId) c.securityGroup = keyed.keyGroup
        }
        call = c
        calls++
        svc._calls.value = svc._calls.value + c
        svc.event("call ${c.id}: ${type.sessionType} call from ${c.peer}${c.groupId?.let { " on $it" } ?: ""} over the pre-established session (Connect)")
        svc.listener?.incoming(c)
        try { startCall(c, connect, implicitOffered = false) }
        catch (e: CallError) { leave(c); event("call ${c.id}: ${e.message}") }
    }

    /** The call over the session is established: its media the session's (TS 24.380 §9.2.2.3.2 1 b-d, §4.1.2.2). */
    internal suspend fun startCall(c: Call, connect: McpcMessage, implicitOffered: Boolean, media: MediaSession? = null) {
        val (sessionPorts, sessionLocal) = media()
        val noControl = connect.controlChannel == 0 || !c.floorControl
        val callLocal = if (noControl) sessionLocal.copy(floorControl = hasControl, noFloorControl = hasControl, audioSsrc = McpttSdp.newFloorSsrc()) else sessionLocal
        val keyed = c.keys.first != null || c.keys.second != null
        val m = media ?: svc.newMedia(c, sessionPorts, if (keyed) callLocal.copy(protected = true) else callLocal)
            .also { it.protection = continued(if (keyed) svc.offeredProtection(c) else svc.clearSpeech(c)) }
        if (media == null && keyed) svc.event("call ${c.id}: speech under the " +
            (c.keys.first?.let { "PCK %08x".format(it.csbId) } ?: "GMK %08x".format(c.keys.second!!.csbId)))
        m.keepPorts = true
        m.externalFloor = true
        m.stunSink = ::audioStun
        c.media = m
        c.sessionUri = connect.sessionIdentity ?: c.sessionUri
        // TS 24.379 §17.2.2.2.1 (2xx 3)): an ad hoc call's group identity, when the REFER's 2xx did not give it.
        if (c.type == CallType.ADHOC && c.groupId == null) c.groupId = connect.groupIdentity
        // TS 24.380 §9.3.2.4.10 step 1 g: a first-to-answer call's Connect names the user who answered.
        if (c.firstToAnswer && connect.invitedUser != null) c.peer = connect.invitedUser
        val r = selectedRemote(remote!!).copy(floorControl = !noControl)
        c.floorPriority = r.floorPriority
        m.start(r, priority = c.floorPriority, implicit = implicitOffered && !noControl, indicator = { svc.indicatorOf(c, callLocal, r) })
        if (c.ambientRole == "listened-to") m.floor.grantExpected = true
        c.state = "established"
        svc.event("call ${c.id}: established over the pre-established session (${c.sessionUri})")
        svc.changed(c)
        publish()
        // TS 24.379 §10.1.3.2: a group call's conference event package subscription, to the MCPTT session identity the
        // Connect names (TS 24.380 §9.2.2.3.2 1 b).
        svc.conference.auto(c)
    }

    // The participating function's requests in the session's dialog.

    /**
     * TS 24.379 §8.3.1.2 (an UPDATE or re-INVITE modifying the session: 488 without an acceptable offer, else 200 with
     * the answer, the offered floor priority taken, TS 24.380 §14.3.3), §8.4.1.2 (its BYE), §10.1.1.2.2.2 and
     * §11.1.1.2.2.2 (a re-INVITE with MCPTT-Info offering a call: manual commencement, the user alerted, the answer the
     * session's media), §6.2.8.1.16 (a re-INVITE during this client's priority call over the session: its priority, the
     * answer the session's media, TS 24.380 §14.3.3).
     */
    internal suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        val d = dialog ?: return false
        if (request.callId != d.callId) return false
        when (request.method) {
            "BYE" -> {
                tx.respond(200)
                wanted = false
                ended("released by the participating function" + (request.headers["Reason"]?.let { ": $it" } ?: ""))
                return true
            }
            "UPDATE", "INVITE" -> {}
            else -> return false
        }
        val parts = runCatching { Multipart.parse(request.contentType, request.body) }.getOrDefault(emptyList())
        val info = parts.firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { runCatching { McpttInfo.parse(it.text) }.getOrNull() }
        val sdp = parts.firstOrNull { it.mediaType == "application/sdp" }?.text
        val offer = sdp?.let { runCatching { McpttSdp.remote(it) }.getOrNull() }
        // RFC 8445 §9 (TS 24.379 §8.3.1.2): an offer with new ICE credentials restarts ICE before the answer is built.
        if (offer != null) iceMedia(sdp)
        timer(request.headers["Session-Expires"], ourRequest = false)
        val timerHeaders = request.headers["Session-Expires"]?.let { listOf("Session-Expires" to it, "Require" to "timer") } ?: emptyList()
        val c = call
        if (request.method == "INVITE" && c != null && offer != null && c.firstToAnswer && c.outgoing && svc.protectedMedia &&
            c.keys.first == null && offer.keyMgmt != null) {
            // §11.1.1.2.2.1 (re-INVITE) 1) a) (§6.3.2.1.8.7 at the participating function; TS 37.579-2 6.2.22 steps 7 to
            // 10B): in this client's protected first-to-answer call, the PCK of the invitee that answered; the 200 (OK)
            // with the session's media (4) to 6)); a PCK refused: 488, and the call is left with the <release-reason>
            // (iv) D)). The Connect follows.
            val key = runCatching { svc.answerKey(c, offer.keyMgmt) }.getOrNull()
            if (key == null) {
                tx.respond(488, extra = listOf("Warning" to "399 ${svc.ua.sentBy} \"136 authentication of the MIKEY-SAKE I_MESSAGE failed\""))
                val waiting = pending
                svc.scope.launch { runCatching { leave(c, releaseReason = svc.MIKEY_RELEASE_REASON) }; waiting?.complete(null) }
                return true
            }
            // TS 33.180 annex E.1.3: the caller's streams under CS-ID 0, the initiator of the private call's.
            c.media?.let { it.protection = continued(svc.protection(key, localInitiator = true, gmk = null, call = c)) }
            val (type, body) = namedAnswer(answer(offer, (c.media?.local ?: local!!)), null, d)
            tx.respond(200, body = body, contentType = type,
                extra = listOf("Contact" to svc.client.sessionContact(McService.MCPTT)) + timerHeaders)
            event("call ${c.id}: first-to-answer key re-INVITE: speech under the PCK %08x".format(key.csbId))
            return true
        }
        if (request.method == "INVITE" && c != null && offer != null) {
            // §6.2.8.1.16.
            // §17.2.2.2.1 (re-INVITE 1) to 5)), §6.2.8.1.26: in this client's emergency or imminent peril ad hoc call, a
            // re-INVITE without the indications grants the priority asked for (the call keeps it); with them,
            // <adhoc-emergency-ind> "true" makes it an emergency call (2) b) with its NOTE), <imminentperil-ind> "true"
            // an imminent peril one; the answer is the session's media.
            svc.notePreSessionPriority(c, info)
            if (c.type == CallType.ADHOC && c.priority != "normal") event("call ${c.id}: ${c.priority} ad hoc call granted (§6.2.8.1.26)")
            // §11.1.1.2.1.3 5A) (as the Linux client, over the session too): a re-INVITE with <transfer-announced-ind>
            // "true" (§11.1.8.2.3 3) a)) in this client's private call has the 200 (OK) name the session's dialog.
            val (type, body) = namedAnswer(answer(offer, (c.media?.local ?: local!!)), info.takeIf { c.type == CallType.PRIVATE }, d)
            tx.respond(200, body = body, contentType = type,
                extra = listOf("Contact" to svc.client.sessionContact(McService.MCPTT)) + timerHeaders)
            return true
        }
        if (request.method == "INVITE" && info != null && offer != null) { offeredByReinvite(tx, info, offer, timerHeaders); return true }
        if (offer == null) {
            if (sdp != null) { tx.respond(488); return true }
            tx.respond(200, extra = timerHeaders) // a refresh without an offer
            return true
        }
        local = local!!.copy(floorPriority = offer.floorPriority)
        remote = offer
        control.ssrc = controlSsrc(offer)
        // The modification is recorded before the 200 goes: who sees the answer sees the session's new state.
        modified++
        publish()
        tx.respond(200, body = answer(offer).toByteArray(), contentType = "application/sdp",
            extra = listOf("Contact" to svc.client.sessionContact(McService.MCPTT)) + timerHeaders)
        event("modified by the participating function (${request.method}), floor priority ${offer.floorPriority}")
        return true
    }

    /**
     * TS 24.379 §10.1.1.2.2.2 with §10.1.1.2.1.2 ("re-INVITE" for "INVITE"), §11.1.1.2.2.2: a call offered in the
     * session's dialog, manual commencement (NOTE 1 of §6.3.2.2.6.3): busy, as BusyRefusal; else the user is alerted (180 for a
     * private call) and answers; the answer is the session's media, "mc_no_floor_ctrl" for an offer with it (TS 24.380
     * §14.3.7, as the Linux client's 9eaa3ac); the Connect that follows the 200 (OK) gives the call its session identity.
     */
    private suspend fun offeredByReinvite(tx: ServerTransaction, info: McpttInfo, offer: RemoteMedia, timerHeaders: List<Pair<String, String>>) {
        val type = CallType.of(info.sessionType) ?: CallType.PREARRANGED
        // §17.2.2.2.2 with §17.2.2.1.2 1), 2): an ad hoc invitation refused gets its warning text.
        val adhoc = type == CallType.ADHOC
        if (call != null || svc.active != null) { svc.refuseBusy(tx, info.sessionType); return }
        if (adhoc && AdhocRules.invalid(info, svc.config.userId)) {
            tx.respond(488, extra = listOf("Warning" to AdhocRules.invalidWarning(svc.ua.sentBy))); return
        }
        // A first-to-answer call is offered by an INVITE with Replaces, never so (its invitee's PCK goes in the answer).
        if (info.sessionType == CallType.FIRST_TO_ANSWER && (offer.keyMgmt != null || svc.protectedMedia)) { tx.respond(488); return }
        // A PCK this client would not use (its media not protected).
        if (offer.keyMgmt != null && !svc.protectedMedia) { tx.respond(488); return }
        val c = Call(svc.ids.incrementAndGet(), type, false, info.callingUserId, if (type == CallType.PRIVATE) null else info.callingGroupId)
        // §10.1.1.2.2.2, §11.1.1.2.2.2, §17.2.2.2.2 with the INVITE procedures they name (as the Linux client's
        // pre_session_call_offer): with protected media the call is keyed before it rings: a private call with the
        // caller's PCK of the offer's a=key-mgmt, authenticated as from the calling MCPTT ID (§11.1.1.2.1.2 step 4: else
        // 488 with warning 136); a group call with its group's GMK; an ad hoc call with the GMK of the preconfigured
        // group of <preconfigured-group-id> (§17.2.2.1.2 step 7: else 488 with its warning).
        if (svc.protectedMedia) when (val keying = svc.offerKeys(c, type, info, offer.copy(protected = true), firstToAnswer = false)) {
            is McpttService.OfferKeys.Refused -> {
                tx.respond(488, extra = listOfNotNull(keying.warning?.let { "Warning" to it })); event("call offered by re-INVITE refused: ${keying.why}"); return
            }
            is McpttService.OfferKeys.Keyed -> c.keys = keying.pck to keying.gmk
        }
        val keyed = c.keys.first != null || c.keys.second != null
        c.floorControl = offer.floorControl && !offer.noFloorControl
        c.preEstablished = true
        c.dialog = dialog
        c.broadcast = info.broadcast == true
        c.incoming = tx
        // §17.2.2.2.2 with §17.2.2.1.2 4), 5): an ad hoc call's <adhoc-emergency-ind> or <imminentperil-ind> (MEAG, MIAG).
        svc.notePriority(c, info, quiet = true)
        call = c
        calls++
        svc._calls.value = svc._calls.value + c
        c.state = "ringing"
        if (type == CallType.PRIVATE) tx.respond(180)
        // §17.2.2.2.2 with §17.2.2.1.2 9) a): an ad hoc call offered with Answer-Mode "Auto" to a client answering
        // automatically is answered at once (the automatic commencement procedures, §6.2.3.1.2); otherwise, and for the
        // other calls (§6.3.2.2.6.3 NOTE 1: Manual Answer implied), the user's answer.
        val automatic = adhoc && PrivateServiceRules.answerMode(tx.request.headers["Answer-Mode"]) == "Auto" && svc.config.answerMode != "manual"
        if (automatic) c.answered.complete(true) else svc.listener?.incoming(c)
        svc.changed(c)
        svc.event("call ${c.id}: ${info.sessionType} call from ${info.callingUserId} offered over the pre-established session (re-INVITE)" +
            if (automatic) ", answered automatically" else "")
        val decision = withTimeoutOrNull(svc.config.manualAnswerTimeout * 1000L) { c.answered.await() }
        if (decision != true) {
            tx.respond(480, extra = listOf("Warning" to "399 ${svc.ua.sentBy} \"110 user declined the call invitation\""))
            call = null
            svc.release(c, if (decision == false) "declined" else "not answered")
            publish()
            return
        }
        val keys = try { continued(if (keyed) svc.offeredProtection(c) else svc.clearSpeech(c)) } catch (e: CallError) {
            tx.respond(480)
            call = null
            svc.release(c, e.message ?: "no keys")
            publish()
            return
        }
        val (sessionPorts, sessionLocal) = media()
        val callLocal = (if (c.floorControl) sessionLocal else sessionLocal.copy(noFloorControl = true, audioSsrc = McpttSdp.newFloorSsrc()))
            .let { if (keyed) it.copy(protected = true) else it }
        val m = svc.newMedia(c, sessionPorts, callLocal)
        m.protection = keys
        if (keyed) svc.event("call ${c.id}: speech under the " +
            (c.keys.first?.let { "PCK %08x".format(it.csbId) } ?: "GMK %08x".format(c.keys.second!!.csbId)))
        m.keepPorts = true
        m.externalFloor = true
        m.stunSink = ::audioStun
        c.media = m
        val waiting = CompletableDeferred<McpcMessage?>()
        pending = waiting
        // §11.1.1.2.2.2 with §6.2.3.2.1 (manual commencement) and §6.2.3.1.1 7a): a call announcing a transfer
        // (<transfer-announced-ind>) has the 200 (OK) name the session's dialog, in which it was offered.
        val (answerType, answerBody) = namedAnswer(answer(offer, callLocal), info.takeIf { type == CallType.PRIVATE }, c.dialog!!)
        tx.respond(200, body = answerBody, contentType = answerType,
            extra = listOf("Contact" to svc.client.sessionContact(McService.MCPTT)) + timerHeaders)
        // §11.1.5.2.3: the 200 (OK) to a private call from the user this user asked to call back fulfils the request.
        if (type == CallType.PRIVATE && info.sessionType != CallType.AMBIENT) info.callingUserId?.let { svc.services.calledBy(it) }
        control.reinviteAnswered()
        publish()
        val connect = withTimeoutOrNull(CONNECT_TIMEOUT_MS) { waiting.await() }
        if (connect == null) { free(c); svc.release(c, "no Connect after the answer"); return }
        startCall(c, if (offer.noFloorControl) connect.copy(controlChannel = 0) else connect, implicitOffered = false, media = m)
    }

    /**
     * TS 24.379 §6.2.3.1.1 7a), §11.1.1.2.1.3 5A): the 200 (OK) to a request in the session's dialog [d] whose [info]
     * has <transfer-announced-ind> "true" is multipart, with the <replaces-header-value> naming that dialog: its Call-ID,
     * the from-tag of the request (the participating function's) and this client's tag (annex F.1.3 ad)); any other
     * answer is the SDP alone.
     */
    private fun namedAnswer(sdp: String, info: McpttInfo?, d: Dialog): Pair<String, ByteArray> {
        if (info?.service?.get("transfer-announced-ind") != "true") return "application/sdp" to sdp.toByteArray()
        val named = McpttInfo(service = mapOf("replaces-header-value" to PrivateServiceRules.replacesHeaderValue(d.callId, d.remoteTag, d.localTag)))
        event("the answer names the session's dialog for an announced transfer")
        return Multipart.encode(listOf(Part("application/sdp", sdp.toByteArray()), Part(McpttInfo.CONTENT_TYPE, named.encode().toByteArray())))
    }

    /**
     * RFC 3891 with TS 24.379 §6.3.2.2.5.3 step 1 and §6.3.2.2.6.3 step 1: an on-demand INVITE whose Replaces names
     * this session (the to-tag this client's, the from-tag the participating function's): once the call is accepted
     * the session is ended (BYE); the session the user wants is made again after the call.
     */
    internal suspend fun replacedBy(replaces: String): Boolean {
        val d = dialog ?: return false
        if (!names(replaces, d)) return false
        event("replaced by an on-demand call")
        runCatching { withTimeoutOrNull(5_000) { svc.ua.send(svc.ua.inDialog(d, "BYE"), d) } }
        val keep = wanted
        ended("replaced by a call (RFC 3891)")
        if (keep) { wanted = true; phase = "replaced"; publish() }
        return true
    }


    /** RFC 3891 §3: a Replaces header field value naming the session's dialog (to-tag ours, from-tag the function's). */
    private fun names(replaces: String, d: Dialog): Boolean {
        val callId = replaces.substringBefore(';').trim()
        val params = replaces.substringAfter(';', "").split(';').associate { it.substringBefore('=').trim().lowercase() to it.substringAfter('=', "").trim() }
        return callId == d.callId && params["to-tag"] == d.localTag && params["from-tag"] == d.remoteTag
    }

    /**
     * TS 24.379 §6.2.3.1.1 6) (manual commencement §6.2.3.2.1 by reference): the SDP answer to an INVITE whose Replaces
     * names this session carries the parameters used for the session. Its media (ports and local media) is handed to
     * the replacing call, which owns it from then on: the session's control channel reader stops and the session, ended
     * by [replacedBy] (step 9), no longer closes the ports. Null when Replaces names another dialog or a call is over
     * the session (its media is in use).
     */
    internal suspend fun handOver(replaces: String): Pair<MediaPorts, LocalMedia>? {
        val d = dialog ?: return null
        if (!names(replaces, d) || call != null) return null
        val p = ports ?: return null
        val l = local ?: return null
        reader?.cancelAndJoin(); reader = null
        // The ICE readers of the speech and RTCP sockets end before the call reads them: one still waiting in a receive
        // would take the call's first packet.
        iceJob?.cancelAndJoin()
        stopIce()
        ports = null
        publish()
        event("media handed to the call replacing it (audio ${p.audioPort}, floor ${p.floorPort})")
        return p to l.copy(implicitRequest = false, granted = false, floorPriority = null)
    }

    /** An on-demand call ended: a session it replaced (RFC 3891) is made again once no call is left. */
    internal fun afterCall() {
        if (phase == "replaced" && wanted && svc.active == null) svc.scope.launch { runCatching { reestablish() } }
    }

    /** After a replaced session's call: the session made again (TS 24.379 §8.2.1). */
    internal suspend fun reestablish() = mutex.withLock {
        if (!wanted || phase in setOf("establishing", "established")) return@withLock
        reestablished++
        runCatching { establishLocked() }.onFailure { event("not re-established: ${it.message}") }
    }


    // Lifecycle.

    internal fun flowLost() {
        if (phase != "established" && phase != "establishing") return
        refresher?.cancel(); refresher = null
        reader?.cancel(); reader = null
        pending?.complete(null); pending = null
        call = null
        control.stopped()
        phase = "suspended"; publish()
    }

    /**
     * MCPTT is authorised again on a new registration: the session the user wants is refreshed in its dialog with the
     * new Contact (RFC 3261 §12.2.1.1, TS 24.379 §8.3.1.1), its media and ports kept; refused, it is released and a new
     * one established (§8.2.1).
     */
    suspend fun resume() = mutex.withLock {
        if (!wanted || phase in setOf("establishing", "established", "releasing")) return@withLock
        if (phase == "suspended" && dialog != null && ports != null) {
            phase = "established"
            if (refresh()) {
                control.started(); startReader(); resumed++; publish()
                event("kept on the new registration")
                return@withLock
            }
            dialog?.let { d -> runCatching { withTimeoutOrNull(5_000) { svc.ua.send(svc.ua.inDialog(d, "BYE"), d) } } }
            dialog = null
        }
        reestablished++
        runCatching { establishLocked() }.onFailure { event("not re-established: ${it.message}") }
    }

    internal suspend fun logOff() { if (dialog != null) runCatching { release() } }

    companion object {
        const val CONNECT_TIMEOUT_MS = 15_000L
        const val SOCKET_TIMEOUT_MS = 500
        const val ENTRY_BOUNDARY = "mcx-entry"
        /**
         * TS 24.379 §17.2.2.2.1 7) b) i), ii), 8) b), c), 9) b): the two Accept-Contact header fields of an ad hoc group
         * call REFER's entries (the MCPTT feature tag and the ICSI, "require" and "explicit").
         */
        val ADHOC_ACCEPT_CONTACTS = listOf("Accept-Contact" to "*;+g.3gpp.mcptt;require;explicit",
            "Accept-Contact" to "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCPTT)}\";require;explicit")

        private fun escapeUriHeader(value: ByteArray) = org.openmcx.client.mcdata.McdataPreSession.escapeUriHeader(value)

        /** RFC 3261 §19.1.1: [target] with [headers] in the headers portion of its URI. */
        fun uriWithHeaders(target: String, headers: List<Pair<String, String>>): String =
            "$target?" + headers.joinToString("&") { (k, v) -> "${escapeUriHeader(k.toByteArray())}=${escapeUriHeader(v.toByteArray())}" }

        private fun newId() = java.util.UUID.randomUUID().toString().replace("-", "").take(16)

        fun targetDialog(d: Dialog) = "${d.callId};local-tag=${d.localTag};remote-tag=${d.remoteTag}"

        /**
         * TS 24.379 §8.2.1 step 1, §6.2.1 with RFC 8839 §5.1 and §5.4: the ICE attributes of the session's offer or
         * answer: credentials at the session level, and in each media section its host candidates (RFC 8445 §5.1.2.1:
         * 2^24 * 126 + 2^8 * 65535 + (256 - component)): speech RTP and RTCP, the floor control port.
         */
        fun withIce(sdp: String, ufrag: String, password: String, address: String, audio: Int, rtcp: Int, floor: Int?): String {
            fun candidate(foundation: Int, component: Int, port: Int) =
                "a=candidate:$foundation $component UDP ${(126L shl 24) or (65535L shl 8) or (256L - component)} $address $port typ host\r\n"
            val out = StringBuilder()
            var section: String? = null
            fun close() {
                when (section) {
                    "audio" -> out.append(candidate(1, 1, audio)).append(candidate(1, 2, rtcp))
                    "application" -> floor?.let { out.append(candidate(2, 1, it)) }
                }
            }
            for (line in sdp.split("\r\n").filter { it.isNotEmpty() }) {
                if (line.startsWith("m=")) {
                    if (section == null) out.append("a=ice-ufrag:$ufrag\r\na=ice-pwd:$password\r\n") else close()
                    val words = line.removePrefix("m=").split(' ')
                    section = if (words.getOrNull(1) == "0") "" else words[0]
                }
                out.append(line).append("\r\n")
            }
            close()
            return out.toString()
        }

        /** RFC 3261 §19.1.1: the entry "uri": the target, its header fields and the hname "body" (TS 37.579-1 table 5.5.2.12-2). */
        fun entryUri(target: String, headers: List<Pair<String, String>>, parts: List<Part>): String {
            val (_, body) = Multipart.encode(parts, ENTRY_BOUNDARY)
            val esc = org.openmcx.client.mcdata.McdataPreSession.Companion::escapeUriHeader
            val fields = headers.map { (k, v) -> "${esc(k.toByteArray())}=${esc(v.toByteArray())}" } +
                "Content-Type=${esc("multipart/mixed;boundary=$ENTRY_BOUNDARY".toByteArray())}" + "body=${esc(body)}"
            return "$target?" + fields.joinToString("&")
        }
    }
}

/** A Call's [Call.preEstablished] mark lives in McpttService.kt; the REFER's entry headers per call type are here. */
internal object PreSessionEntries {
    /**
     * TS 24.379 §10.1.2.2.2.1 step 3 a-b (a group call: the two Accept-Contact), §11.1.1.2.2.1 step 8 a-b (a private
     * call: Answer-Mode, or Priv-Answer-Mode for a forced or a service call; 8) b1) the Replaces of a transferred user's
     * call naming the target's dialog, [replaces]), §11.1.6.2.2.1 (ambient listening: Priv-Answer-Mode "Auto").
     */
    fun headers(type: CallType, privAnswerMode: String?, commencement: Commencement?, replaces: String? = null): List<Pair<String, String>> =
        if (type == CallType.PRIVATE) listOfNotNull(when {
            privAnswerMode != null -> "Priv-Answer-Mode" to privAnswerMode
            commencement == Commencement.MANUAL -> "Answer-Mode" to "Manual"
            commencement == Commencement.FORCED -> "Priv-Answer-Mode" to "Auto"
            commencement == Commencement.AUTOMATIC -> "Answer-Mode" to "Auto"
            else -> null
        }, replaces?.let { "Replaces" to it }) else listOf("Accept-Contact" to "*;+g.3gpp.mcptt;require;explicit",
            "Accept-Contact" to "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCPTT)}\";require;explicit")
}
