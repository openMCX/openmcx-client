//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.body.McService
import org.openmcx.client.body.Multipart
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.McpttSdp
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipMessage
import org.openmcx.client.sip.SipRequest

// The MCVideo client's pre-established session (TS 24.281 §8): establishment (§8.2.1), modification (§8.3) and release
// (§8.4) by either side. Off unless provisioned (`mcvideo.pre_established`) and then made when the user asks for it; the
// calls that cannot use it, and all calls without it, are on demand as before.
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

    // The participating function's requests in the session's dialog.

    /** §8.3 (its UPDATE or re-INVITE: 488 without acceptable media, else 200 with the session's) and §8.4 (its BYE). */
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
                ended(info?.releaseReason ?: request.headers["Reason"] ?: "released by the server")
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
        if (offer == null) { tx.respond(200, extra = headers); return true } // a refresh without an offer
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
    }
}
