//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.selects.select
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.body.McService
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.Icsi
import org.openmcx.client.mcdata.McdataPreSession
import org.openmcx.client.mcptt.AdhocPriorityTransitions
import org.openmcx.client.mcptt.AdhocSecurity
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.McpttPreSession
import org.openmcx.client.mcptt.McpttSdp
import org.openmcx.client.mcptt.Meagc
import org.openmcx.client.mcptt.Miagc
import org.openmcx.client.mcptt.Step
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipMessage
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.SocketTimeoutException

// The MCVideo client's pre-established session (TS 24.281 §8): establishment (§8.2.1), modification (§8.3) and release
// (§8.4) by either side. Off unless provisioned (`mcvideo.pre_established`) and then made when the user asks for it; the
// calls that cannot use it, and all calls without it, are on demand as before. The calls over it: ambient viewing calls
// (§15.2.2) and ad hoc group calls and their rejoin (§22.2.2.2, §22.2.5.2) originated by REFER and left by REFER "BYE"
// (§6.2.5.2); an ad hoc call received by re-INVITE (§22.2.2.2.2); a call received by an INVITE with Replaces naming the
// session (RFC 3891), which ends the session until the call is over.
//
// Such a call is established by the 2xx to its REFER, whose Contact is the MCVideo session identity.
//
// The media: the session's audio, video and transmission control sockets are bound for its lifetime; a call over it uses
// them and leaves them open. TS 24.581 defines no call control messages over the session (§15.2.2.1 Editor's Note), so
// between calls nothing reads them. No ICE, as the Linux client: the server sends to the default addresses.
//
// Lifecycle as the MCPTT session (mcptt/McpttPreSession.kt): the refresh on the wall clock (Doze), the dialog kept across
// a lost flow and refreshed with the new Contact, or made anew, on the next MCVideo authorisation.

/** The MCVideo pre-established session as the status shows it. */
data class McvideoPreSessionStatus(
    /** establishing, established, releasing, suspended (flow lost), replaced (by a call's INVITE), released, failed. */
    val state: String,
    val uri: String? = null,
    val callId: String? = null,
    /** The call over the session, and how many there were. */
    val call: Int? = null,
    val calls: Int = 0,
    val refreshes: Int = 0,
    val modified: Int = 0,
    val resumed: Int = 0,
    val reestablished: Int = 0,
    val error: String? = null,
    val releaseReason: String? = null,
)

class McvideoPreSession internal constructor(private val svc: McvideoService) {
    private val _status = MutableStateFlow<McvideoPreSessionStatus?>(null)
    val status: StateFlow<McvideoPreSessionStatus?> = _status
    private val mutex = Mutex()
    @Volatile var wanted = false
        private set
    @Volatile private var phase = "idle"
    @Volatile private var dialog: Dialog? = null
    @Volatile private var uri: String? = null
    @Volatile private var ports: VideoPorts? = null
    @Volatile private var local: LocalVideoMedia? = null
    @Volatile internal var remote: RemoteVideoMedia? = null
        private set
    /** The call over the session. */
    @Volatile private var call: VideoCall? = null
    @Volatile private var calls = 0
    @Volatile private var refreshes = 0
    @Volatile private var modified = 0
    @Volatile private var resumed = 0
    @Volatile private var reestablished = 0
    @Volatile private var error: String? = null
    @Volatile private var releaseReason: String? = null
    @Volatile private var sessionExpires = 0
    private var refresher: Job? = null
    private val origin = McpttSdp.Origin()
    /** The packet keys of the last call over the session: the next one's transmission control streams go on from it. */
    @Volatile private var protection: CallProtection? = null

    /** §8.2.1 with §6.3.1.1: the public service identity identifying pre-established session set-up. */
    private val preUri get() = "${svc.config.psi};mcvideo-pre-established"
    private fun event(text: String) = svc.event("pre-established session: $text")

    private fun publish() {
        _status.value = McvideoPreSessionStatus(phase, uri, dialog?.callId, call?.id, calls, refreshes, modified, resumed, reestablished,
            error, releaseReason)
    }

    /** An established session without a call: calls may go over it. */
    val usable: Boolean get() = phase == "established" && call == null && remote != null && ports != null

    // Establishment (§8.2.1).

    /**
     * §8.2.1: an initial INVITE to the PSI identifying pre-established session set-up with an SDP offer only: the
     * MCVideo feature tag and ICSI, Supported "timer" and Session-Expires, no implicit request. The 2xx: the session's
     * URI in its Contact.
     */
    suspend fun establish(): McvideoPreSessionStatus = mutex.withLock {
        if (!svc.config.preEstablished) throw CallError("MCVideo pre-established sessions are not provisioned")
        if (phase in setOf("establishing", "established", "releasing")) throw CallError("a pre-established session already exists")
        wanted = true
        establishLocked()
        _status.value!!
    }

    private suspend fun establishLocked() {
        error = null; releaseReason = null; call = null
        ports?.close(); ports = null
        val (bound, media) = svc.bindMedia(true)
        // A call's readers end within this when their call does, leaving the sockets to the next call.
        for (socket in listOf(bound.audio, bound.video, bound.control)) socket.soTimeout = SOCKET_TIMEOUT_MS
        ports = bound
        // TS 33.180 §7.4: with protected media the session's are, so that a call over it keeps its media profile.
        local = media.copy(protected = svc.protectedMedia)
        phase = "establishing"
        publish()
        try {
            val request = svc.ua.newRequest("INVITE", preUri, NameAddr(preUri))
            svc.commonHeaders(request, initialInvite = true)
            request.headers.add("Session-Expires", "1800").add("Min-SE", "90")
                .add("Accept", "application/sdp").add("Content-Type", "application/sdp")
            val invite = SipRequest(request.method, request.uri, request.headers, offer().toByteArray())
            val response = svc.ua.send(invite)
            if (!response.isSuccess) throw CallError("${response.status} ${response.reason}" +
                (response.headers["Warning"]?.let { " ($it)" } ?: ""), response.status)
            val sent = svc.ua.lastSent[invite.callId] ?: invite
            val d = Dialog.fromResponse(sent, response)
            svc.ua.ack(d, sent)
            val answer = sdpOf(response)?.let { runCatching { McvideoSdp.remote(it) }.getOrNull() }
            if (answer == null || !answer.transmissionControl || answer.protected != local!!.protected) {
                runCatching { withTimeoutOrNull(5_000) { svc.ua.send(svc.ua.inDialog(d, "BYE"), d) } }
                throw CallError("2xx without a usable SDP answer")
            }
            dialog = d
            uri = response.headers["Contact"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() } ?: d.remoteTarget
            remote = answer
            phase = "established"
            timer(response.headers["Session-Expires"], ourRequest = true)
            publish()
            event("$uri established")
        } catch (e: Exception) {
            error = e.message ?: "INVITE failed"; phase = "failed"
            ports?.close(); ports = null
            publish()
            event("failed: $error")
            throw if (e is kotlinx.coroutines.CancellationException) e else CallError("pre-established session: $error", (e as? CallError)?.status)
        }
    }

    private fun sdpOf(message: SipMessage) =
        Multipart.parse(message.contentType, message.body).firstOrNull { it.mediaType == "application/sdp" }?.text

    private fun offer(): String = McvideoSdp.offer(local!!, origin)

    // The session timer (RFC 4028), as the MCPTT session's.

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

    /** RFC 4028 §10 with §8.3: a re-INVITE in the session's dialog with its media (a new Contact after a new flow). */
    private suspend fun refresh(): Boolean {
        val d = dialog ?: return false
        val request = svc.ua.inDialog(d, "INVITE")
        request.headers.add("Contact", svc.client.sessionContact(McService.MCVIDEO)).add("Supported", "timer")
            .add("Session-Expires", "${if (sessionExpires > 0) sessionExpires else 1800};refresher=uac").add("Content-Type", "application/sdp")
        val reinvite = SipRequest("INVITE", request.uri, request.headers, offer().toByteArray())
        val response = runCatching { svc.ua.send(reinvite, d) }.getOrElse { event("refresh: ${it.message}"); return false }
        if (!response.isSuccess) {
            event("refresh: ${response.status} ${response.reason}")
            if (response.status == 481 || response.status == 408) ended("refresh ${response.status}")
            return false
        }
        svc.ua.ack(d, svc.ua.lastSent[reinvite.callId] ?: reinvite)
        sdpOf(response)?.let { runCatching { McvideoSdp.remote(it) }.getOrNull() }?.takeIf { it.transmissionControl }?.let { remote = it }
        refreshes++
        timer(response.headers["Session-Expires"], ourRequest = true)
        publish()
        return true
    }

    // Release (§8.4).

    /** §8.4.1: BYE in the session's dialog; a call over it ends with it. */
    suspend fun release(): McvideoPreSessionStatus = mutex.withLock {
        wanted = false
        val d = dialog ?: throw CallError("no pre-established session to release")
        phase = "releasing"; publish()
        call?.let { svc.release(it, "released with the pre-established session") }
        runCatching { withTimeoutOrNull(5_000) { svc.ua.send(svc.ua.inDialog(d, "BYE"), d) } }
        ended("released by the user")
        _status.value!!
    }

    /** The session is over: its call with it, then its sockets. */
    private suspend fun ended(why: String) {
        refresher?.cancel(); refresher = null
        dialog = null
        phase = "released"; releaseReason = why
        call?.let { svc.release(it, why) }
        call = null
        ports?.close(); ports = null
        publish()
        event("released: $why")
    }

    // Calls over the session (§15.2.2, §22.2.2.2, §22.2.5.2).

    /** [c] takes the session, until [free]. */
    internal suspend fun begin(c: VideoCall) = mutex.withLock {
        if (!usable) throw CallError("the pre-established session is in use")
        // Transmission control messages left over from the last call.
        withContext(Dispatchers.IO) { ports?.control?.let(::drain) }
        call = c; calls++
        c.preEstablished = true
        publish()
    }

    private fun drain(socket: DatagramSocket) {
        try {
            socket.soTimeout = 1
            while (true) socket.receive(DatagramPacket(ByteArray(1500), 1500))
        } catch (e: SocketTimeoutException) {
        } finally { runCatching { socket.soTimeout = SOCKET_TIMEOUT_MS } }
    }

    /** The session's sockets and media for a call; the RTP SSRCs the call's own (RFC 7714 §8.4: not used twice under a GMK). */
    internal fun media(): Pair<VideoPorts, LocalVideoMedia> = (ports ?: throw CallError("no pre-established session")) to
        (local ?: throw CallError("no pre-established session")).copy(audioSsrc = McvideoSdp.newSsrc(), videoSsrc = McvideoSdp.newSsrc())

    /** A call over the session starts [media]: its transmission control under the CSK goes on from the last call's. */
    internal fun mediaStarts(media: VideoMediaSession) {
        val keys = media.protection?.takeIf { it.protectsControl } ?: return
        protection?.let { keys.continueControl(it) }
        protection = keys
        svc.client.videoCsk?.let { cskChanged(it) } // one that changed since [media]'s keys were made
    }

    /** The CSK changed (TS 24.281 §7.2.5): the next call over the session goes on under it. */
    internal fun cskChanged(csk: KeyMessage) {
        try { protection?.rekeyControl(csk, goesOn = call != null) } catch (e: Exception) { event("control not re-keyed: ${e.message}") }
    }

    /** The REFER outside a dialog to the session's URI (§15.2.2.1 1) to 3), 6), 9), §6.2.5.2); To the URI of the session's INVITE. */
    private fun newRefer(referTo: String): SipRequest {
        val d = dialog ?: throw CallError("no pre-established session")
        val request = svc.ua.newRequest("REFER", uri ?: throw CallError("no pre-established session"), NameAddr(preUri))
        request.headers.add("Refer-To", referTo).add("Refer-Sub", "false").add("Supported", "norefersub")
            .add("Target-Dialog", McpttPreSession.targetDialog(d)).add("P-Preferred-Service", Icsi.MCVIDEO)
            .add("Contact", svc.client.sessionContact(McService.MCVIDEO))
        return request
    }

    /**
     * The REFER that originates [c], Require "multiple-refer"; its final response.
     *
     * An ambient viewing call (§15.2.2.1): the Refer-To names the resource list (7)), whose entry is the target with
     * Priv-Answer-Mode "Auto" (8) b)) and the hname "body" with the mcvideo-info (8) a)) and the SDP of the session, the
     * I_MESSAGE of end-to-end security in it (8) c)) and the implicit request of §6.4 (8) d), e)).
     *
     * An ad hoc group call (§22.2.2.2.1): the mcvideo-info and, with an implicit request only, the SDP are bodies of the
     * REFER; the Refer-To names the resource list, each entry with the two Accept-Contact, or with the criteria the
     * mcvideo-info, the Accept-Contacts on the REFER; a rejoin's (§22.2.5.2.1) is the MCVideo session identity with the
     * Accept-Contacts and the mcvideo-info in its URI.
     */
    internal suspend fun refer(c: VideoCall, info: McvideoInfo, offered: LocalVideoMedia, resourcePriority: String?): SipResponse {
        val contentId = "${newId()}@mcx"
        val named = listOf("Content-ID" to "<$contentId>")
        val sdp = Part("application/sdp", McvideoSdp.offer(offered, c.origin).toByteArray())
        val rejoin = c.rejoinUri
        val parts = mutableListOf<Part>()
        var referTo = "<cid:$contentId>"
        if (!c.isAdhoc) {
            val entryInfo = McvideoInfo(sessionType = McvideoService.AMBIENT, ambientViewingType = c.ambientType)
            val entryBody = svc.client.protection.mcvideoBodies(listOf(sdp, Part(McvideoInfo.CONTENT_TYPE, entryInfo.encode().toByteArray())))
            val entry = McpttPreSession.entryUri(c.peer ?: throw CallError("no one to call"), listOf("Priv-Answer-Mode" to "Auto"), entryBody)
            parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(listOf(entry)).toByteArray(), named)
        } else {
            if (offered.implicitRequest) parts += sdp
            val xml = info.encode().toByteArray()
            when {
                rejoin != null -> {
                    val sealed = svc.client.protection.mcvideoBodies(listOf(Part(McvideoInfo.CONTENT_TYPE, xml))).single()
                    referTo = "<" + McpttPreSession.uriWithHeaders(rejoin, ACCEPT_CONTACTS + ("Content-Type" to sealed.contentType)) +
                        "&body=${McdataPreSession.escapeUriHeader(sealed.content)}>"
                }
                c.adhocCriteria != null && c.adhocTargets.isEmpty() -> parts += Part(McvideoInfo.CONTENT_TYPE, xml, named)
                else -> {
                    parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(c.adhocTargets.map {
                        McpttPreSession.uriWithHeaders(it, ACCEPT_CONTACTS) }).toByteArray(), named)
                    parts += Part(McvideoInfo.CONTENT_TYPE, xml)
                }
            }
        }
        val request = newRefer(referTo)
        request.headers.add("Require", "multiple-refer")
        if (c.isAdhoc && rejoin == null && c.adhocTargets.isEmpty()) ACCEPT_CONTACTS.forEach { (k, v) -> request.headers.add(k, v) }
        if (c.isAdhoc) resourcePriority?.let { request.headers.add("Resource-Priority", it) }
        val body = if (parts.isEmpty()) ByteArray(0) else Multipart.encode(parts).let { (type, bytes) -> request.headers.add("Content-Type", type); bytes }
        event("call ${c.id}: REFER")
        return svc.ua.send(SipRequest("REFER", request.uri, request.headers, body))
    }

    /**
     * §6.2.5.2 (§15.2.2.3, §22.2.4.2.1): the call is left and the session kept: REFER, the Refer-To the MCVideo session
     * identity with method "BYE"; [reason]: an ad hoc call's release for everyone (§22.2.3.2.1).
     */
    internal suspend fun leave(c: VideoCall, reason: String? = null) {
        val request = runCatching { newRefer("<${c.sessionUri ?: uri};method=BYE>") }.getOrNull() ?: return
        reason?.let { request.headers.add("Reason", it) }
        val response = runCatching { withTimeoutOrNull(5_000) { svc.ua.send(request) } }.getOrNull()
        event("call ${c.id}: REFER BYE: ${response?.status}")
    }

    /** The call left the session: it is free for another. */
    internal fun free(c: VideoCall) {
        if (call !== c) return
        call = null
        publish()
    }

    /**
     * §22.2.2.2.2 with §22.2.2.1.2: an invitation to an ad hoc group call by re-INVITE in the session: refused when busy
     * (2)) or, protected, without the GMK of the <preconfigured-group-id> (8)); answered as this user answers (10), 11)),
     * with the session's media.
     */
    private suspend fun offered(tx: ServerTransaction, info: McvideoInfo, offer: RemoteVideoMedia, headers: List<Pair<String, String>>) {
        suspend fun refuse(status: Int, why: String, warning: String? = null) {
            tx.respond(status, extra = listOfNotNull(warning?.let { "Warning" to "399 ${svc.ua.sentBy} \"$it\"" }))
            event("ad hoc call of ${info.callingUserId} refused: $why")
        }
        if (svc.active != null || !usable) {
            val (status, warning) = McvideoService.busyRefusal(McvideoService.ADHOC, svc.profile?.allows("allow-failure-restriction") == true)
            return refuse(status, "busy", warning)
        }
        val c = VideoCall(svc.ids.incrementAndGet(), false, info.callingUserId, true, info.callingGroupId ?: info.requestUri, McvideoService.ADHOC)
        c.callingAlias = info.functionalAlias
        val keying = AdhocSecurity.keying(offer.protected, info.preconfiguredGroupId)
        val gmk = when {
            offer.protected != local?.protected -> return refuse(488, "not the session's media protection")
            keying is AdhocSecurity.Keying.Refused -> return refuse(488, keying.reason)
            keying is AdhocSecurity.Keying.Group -> {
                c.securityGroup = keying.group
                runCatching { svc.adhocGroupKey(keying.group) }.getOrNull() ?: return refuse(488, "no GMK of ${keying.group}")
            }
            else -> null
        }
        val keys = try { svc.protection(null, localInitiator = false, gmk = gmk, call = c) } catch (e: CallError) { return refuse(480, e.message ?: "no keys") }
        try { begin(c) } catch (e: CallError) { return refuse(486, "busy", "103 maximum simultaneous MCVideo group calls reached") }
        svc.notePriority(c, info)
        c.incoming = tx
        svc._calls.value = svc._calls.value + c
        event("call ${c.id}: ad hoc group video call on ${c.groupId} from ${c.peer} by re-INVITE")
        svc.listener?.incoming(c)
        val mode = McvideoService.answerModeToken(tx.request.headers["Answer-Mode"])
        if (mode == "manual" || svc.answerMode == "manual") {
            tx.respond(180)
            c.state = "ringing"
            svc.changed(c)
            val decision = withTimeoutOrNull(McvideoService.MANUAL_ANSWER_MS) {
                select<Boolean?> { c.answered.onAwait { it }; tx.cancelled.onAwait { null } }
            }
            if (decision != true) {
                if (!tx.finalSent) tx.respond(480, extra = listOfNotNull(("Warning" to "399 ${svc.ua.sentBy} \"110 user declined the call invitation\"").takeIf { decision == false }))
                return svc.release(c, if (decision == false) "declined" else if (tx.cancelled.isCompleted) "cancelled" else "not answered")
            }
        }
        // The session ended while the user was asked: so did the call.
        if (c.state == "released" || ports == null) { if (!tx.finalSent) tx.respond(480); return }
        val (bound, media) = media()
        val session = svc.newMedia(c, bound, media)
        session.keepPorts = true
        session.protection = keys
        c.media = session
        c.negotiatedPriority = TransmissionPriority.negotiated(true, null, offer.priority)
        c.negotiatedReceptionPriority = TransmissionPriority.negotiated(true, null, offer.receptionPriority)
        remote = offer
        svc.startMedia(c, session, offer, offer.videoPayloadType)
        c.state = "established"
        svc.changed(c)
        tx.respond(200, body = McvideoSdp.answer(offer, media, origin).toByteArray(), contentType = "application/sdp", extra = headers)
        event("call ${c.id}: answered")
    }

    // Replacement (RFC 3891).

    /** RFC 3891 §3: [replaces] names the session's dialog (the to-tag ours, the from-tag the participating function's). */
    private fun names(replaces: String, d: Dialog): Boolean {
        val params = replaces.substringAfter(';', "").split(';').associate { it.substringBefore('=').trim().lowercase() to it.substringAfter('=', "").trim() }
        return replaces.substringBefore(';').trim() == d.callId && params["to-tag"] == d.localTag && params["from-tag"] == d.remoteTag
    }

    /**
     * §6.2.3.1.1 6): an INVITE whose Replaces names the session is answered with the session's media: its sockets and
     * local media go to that call, which closes them. Null when it names another dialog or a call is over the session.
     */
    internal fun handOver(replaces: String): Pair<VideoPorts, LocalVideoMedia>? {
        val d = dialog ?: return null
        if (!names(replaces, d) || !usable) return null
        val (p, l) = media()
        ports = null
        publish()
        return p to l
    }

    /** §6.2.3.1.1 9): the call is accepted, the session it replaces released; made again after the call, if still wanted. */
    internal suspend fun replacedBy(replaces: String) {
        val d = dialog ?: return
        if (!names(replaces, d)) return
        refresher?.cancel(); refresher = null
        dialog = null
        phase = "replaced"; releaseReason = "replaced by a call"
        publish()
        event("replaced by a call")
        runCatching { withTimeoutOrNull(5_000) { svc.ua.send(svc.ua.inDialog(d, "BYE"), d) } }
        afterCall()
    }

    /** A call ended: a session it replaced is made again once there is none. */
    internal fun afterCall() {
        if (phase == "replaced" && wanted && svc.active == null) svc.scope.launch {
            mutex.withLock {
                if (phase != "replaced" || !wanted || svc.active != null) return@withLock
                reestablished++
                runCatching { establishLocked() }.onFailure { event("not re-established: ${it.message}") }
            }
        }
    }

    // The participating function's requests in the session's dialog.

    /**
     * §8.3 (its UPDATE or re-INVITE: 488 without acceptable media, else 200 with the session's) and §8.4 (its BYE); in a
     * call over the session, its re-INVITE granting this client's priority ad hoc call (§22.2.2.2.1, §6.2.8.1.24) and its
     * INFO releasing the call (§15.2.2.4); without one, a re-INVITE to an ad hoc group call (§22.2.2.2.2).
     */
    internal suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        val d = dialog ?: return false
        if (request.callId != d.callId) return false
        val parts = runCatching { Multipart.parse(request.contentType, request.body) }.getOrDefault(emptyList())
        val info = parts.firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }?.let { runCatching { McvideoInfo.parse(it.text) }.getOrNull() }
        when (request.method) {
            "BYE" -> {
                tx.respond(200)
                wanted = false
                call?.ending = AdhocPriorityTransitions.Release.BY_SERVER
                ended(info?.releaseReason ?: request.headers["Reason"] ?: "released by the server")
                return true
            }
            "INFO" -> {
                tx.respond(200)
                val c = call ?: return true
                if (info?.releaseReason != null) {
                    c.ending = AdhocPriorityTransitions.Release.BY_SERVER
                    svc.release(c, info.releaseReason)
                } else info?.let { svc.notePriority(c, it) }
                return true
            }
            "UPDATE", "INVITE" -> {}
            else -> return false
        }
        val sdp = parts.firstOrNull { it.mediaType == "application/sdp" }?.text
        val offer = sdp?.let { runCatching { McvideoSdp.remote(it) }.getOrNull() }?.takeIf { it.transmissionControl }
        if (sdp != null && offer == null) { tx.respond(488); return true }
        timer(request.headers["Session-Expires"], ourRequest = false)
        val headers = svc.sessionTimerHeaders(request)
        val c = call
        if (request.method == "INVITE" && c != null) {
            // §6.2.8.1.24: "MVEAGC 2" or "MVIAGC 2" after this client's REFER; then the indications as any re-INVITE's.
            if (c.adhocStates.meagc == Meagc.REQUESTED || c.adhocStates.miagc == Miagc.REQUESTED)
                svc.moveAdhoc(c, "granted in the pre-established session (§6.2.8.1.24)") {
                    Step(AdhocPriorityTransitions.preGranted(it, info?.adhocEmergency, info?.imminentPeril)) }
            info?.let { svc.notePriority(c, it); svc.noteAlert(c, it) }
        }
        if (offer == null) { tx.respond(200, extra = headers); return true } // a refresh without an offer
        if (c != null) {
            val media = (c.media?.local ?: local!!).copy(keyMgmt = null, granted = false)
            tx.respond(200, body = McvideoSdp.answer(offer, media, origin).toByteArray(), contentType = "application/sdp", extra = headers)
            return true
        }
        if (request.method == "INVITE" && info?.sessionType == McvideoService.ADHOC) { offered(tx, info, offer, headers); return true }
        remote = offer
        // Recorded before the 200 goes: who sees the answer sees the session's new state.
        modified++
        publish()
        tx.respond(200, body = McvideoSdp.answer(offer, local!!, origin).toByteArray(), contentType = "application/sdp", extra = headers)
        event("modified by the participating function (${request.method})")
        return true
    }

    // Lifecycle.

    internal fun flowLost() {
        if (phase != "established" && phase != "establishing") return
        refresher?.cancel(); refresher = null
        phase = "suspended"; publish()
    }

    /** MCVideo is authorised again on a new registration: the session is refreshed in its dialog, or made anew (§8.2.1). */
    suspend fun resume() = mutex.withLock {
        if (!wanted || phase in setOf("establishing", "established", "releasing")) return@withLock
        if (phase == "suspended" && dialog != null && ports != null) {
            phase = "established"
            if (refresh()) {
                resumed++; publish()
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
        const val SOCKET_TIMEOUT_MS = 500
        /** The two Accept-Contact header fields of an ad hoc group call's invitations (§22.2.2.2.1). */
        val ACCEPT_CONTACTS = listOf("Accept-Contact" to "*;+g.3gpp.mcvideo;require;explicit",
            "Accept-Contact" to "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCVIDEO)}\";require;explicit")

        private fun newId() = java.util.UUID.randomUUID().toString().replace("-", "").take(16)
    }
}
