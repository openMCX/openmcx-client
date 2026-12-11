//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.sip

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeout
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import java.security.SecureRandom
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong

/** Who this UA is, and how it presents itself (RFC 3261, RFC 5626). */
data class UaIdentity(
    /** The IMS public user identity, `sip:alice@mcx.test`. */
    val publicUserId: String,
    val privateUserId: String,
    val password: String,
    val domain: String,
    /** `urn:uuid:…`, the +sip.instance of this UE (RFC 5626 §4.1). */
    val instanceId: String,
    val userAgent: String = "OpenMCS-Android/0.1",
)

/** An incoming request and the means to answer it once (RFC 3261 §17.2, reliable transport). */
class ServerTransaction internal constructor(
    private val ua: UserAgent,
    val request: SipRequest,
    /** The flow the request arrived on, where its responses go (TS 33.203 clause 7.1: a request the P-CSCF sends
     *  from port_pc to the UE's port_us is answered there); null: the UA's outbound flow. */
    internal val via: SipFlow? = null,
) {
    @Volatile var finalSent = false
        private set
    /** Completes when a CANCEL arrives for this INVITE. */
    val cancelled = CompletableDeferred<Unit>()
    /** The To tag this UA uses in its responses to this request. */
    val localTag: String = request.to.tag ?: ua.newTag()

    fun response(status: Int, reason: String = reasonPhrase(status), body: ByteArray = ByteArray(0),
                  contentType: String? = null, extra: List<Pair<String, String>> = emptyList()): SipResponse {
        val headers = Headers()
        request.headers.all("Via").forEach { headers.add("Via", it) }
        // A response that can establish a dialog carries the Record-Route set (RFC 3261 §12.1.1).
        if (status in 101..299) request.headers.all("Record-Route").forEach { headers.add("Record-Route", it) }
        headers.add("From", request.headers["From"]!!)
        val to = request.to
        headers.add("To", if (status == 100 || to.tag != null) request.headers["To"]!! else to.withTag(localTag).toString())
        headers.add("Call-ID", request.callId)
        headers.add("CSeq", request.headers["CSeq"]!!)
        extra.forEach { (k, v) -> headers.add(k, v) }
        if (contentType != null) headers.add("Content-Type", contentType)
        return SipResponse(status, reason, headers, body)
    }

    suspend fun respond(status: Int, reason: String = reasonPhrase(status), body: ByteArray = ByteArray(0),
                        contentType: String? = null, extra: List<Pair<String, String>> = emptyList()): SipResponse {
        val response = response(status, reason, body, contentType, extra)
        send(response)
        return response
    }

    suspend fun send(response: SipResponse) {
        if (!claim(response.isFinal)) return
        ua.sendResponse(this, response)
    }

    /** One final response only, whichever coroutine sends it (RFC 3261 §17.2.1); false when one went already. */
    @Synchronized private fun claim(final: Boolean): Boolean {
        if (finalSent) return false
        if (final) finalSent = true
        return true
    }
}

/** A dialog (RFC 3261 §12), from either side. */
class Dialog(
    val callId: String,
    val localTag: String,
    val remoteTag: String,
    val localUri: NameAddr,
    val remoteUri: NameAddr,
    @Volatile var remoteTarget: String,
    val routeSet: List<String>,
    localSeq: Long,
) {
    private val seq = AtomicLong(localSeq)
    @Volatile var remoteSeq: Long = -1
    val id: String get() = "$callId;$localTag;$remoteTag"
    fun nextSeq(): Long = seq.incrementAndGet()

    companion object {
        /** The UAC side, from a 2xx (or 1xx with a tag) to our INVITE (§12.1.2). */
        fun fromResponse(request: SipRequest, response: SipResponse): Dialog = Dialog(
            callId = request.callId,
            localTag = request.from.tag!!,
            remoteTag = response.to.tag ?: throw SipParseError("response without To tag"),
            localUri = request.from,
            remoteUri = response.to,
            remoteTarget = response.headers["Contact"]?.let { NameAddr.parse(it).uri } ?: request.uri,
            routeSet = response.headers.values("Record-Route").reversed(),
            localSeq = request.cseq.number,
        )

        /** The UAS side, from a request we answered with [localTag] (§12.1.1). */
        fun fromRequest(request: SipRequest, localTag: String): Dialog = Dialog(
            callId = request.callId,
            localTag = localTag,
            remoteTag = request.from.tag ?: throw SipParseError("request without From tag"),
            localUri = request.to.withTag(localTag),
            remoteUri = request.from,
            remoteTarget = request.headers["Contact"]?.let { NameAddr.parse(it).uri } ?: throw SipParseError("no Contact"),
            routeSet = request.headers.values("Record-Route"),
            localSeq = SecureRandom().nextInt(1 shl 16).toLong(),
        ).also { it.remoteSeq = request.cseq.number }
    }
}

class SipTimeout(message: String) : Exception(message)

/** A message passing a body filter, with the request it answers when it is a response (TS 33.180 clause 9.3). */
class SipTransmission(val message: SipMessage, val request: SipRequest?) {
    val isResponse: Boolean get() = message is SipResponse
    /** The request's method, or for a response the method of its CSeq. */
    val method: String get() = (message as? SipRequest)?.method ?: message.cseq.method
}

/** Takes the body parts of a message and returns them protected (outgoing) or opened (incoming); throws when the
 *  message may not be sent (outgoing) or its protection fails (incoming: the message starts "139 " for an integrity
 *  failure, "140 " for content that cannot be decrypted; any other failure is refused without a warning). */
typealias SipBodyFilter = (SipTransmission, List<Part>) -> List<Part>

/**
 * The SIP user agent over one outbound flow: client and server transactions (reliable
 * transport, so no retransmission timers), request construction, digest authentication
 * and dialogs.
 */
class UserAgent(
    private val scope: CoroutineScope,
    val identity: UaIdentity,
    /** RFC 3261 §17.1.1.2 Timer B and §17.1.2.2 Timer F: 64*T1, T1 500 ms (§17.1.1.1, appendix A). */
    private val transactionTimeoutMs: Long = 32_000,
) {
    private val random = SecureRandom()
    private val clients = ConcurrentHashMap<String, ClientTx>()
    private val servers = ConcurrentHashMap<String, ServerTransaction>()
    private val digest = DigestAuth(identity.privateUserId, identity.password)
    private val challenges = mutableMapOf<String, DigestChallenge>()
    /** Held from making a request's credentials to its write ([transact]), so nonce counts reach the wire in order. */
    private val credentialsLock = Mutex()

    @Volatile var flow: SipFlow? = null
    /** Handles new incoming requests. The handler must answer the transaction. */
    var onRequest: suspend (ServerTransaction) -> Unit = { it.respond(501, "Not Implemented") }
    /** Receives ACKs for our 2xx answers, keyed by dialog. */
    var onAck: suspend (SipRequest) -> Unit = {}
    /** Checked before every request goes out (each transaction and ACK); throws when the request may not be sent. */
    var outboundGate: (SipRequest) -> Unit = {}
    /** Adds header fields to every request of a transaction and every ACK before its Via is set (e.g. the security
     *  agreement's, RFC 3329 section 2.3.1); CANCEL and the transaction layer's ACK of a non-2xx do not pass here. */
    var outboundHeaders: (SipRequest) -> Unit = {}
    /**
     * TS 33.180 clause 9.3 (application signalling security): every message this UA sends passes its body parts
     * through [outgoingBodies] just before it goes on the flow (after the transaction and Via are set, so a request
     * sent again after a challenge is protected again from its clear body; its credentials come after, [transact]),
     * and every message received
     * passes through [incomingBodies] before anything else sees it. A failing incoming request is refused with 403 and
     * Warning 139 or 140 (TS 24.379 clauses 6.6.3.4.2 and 6.6.2.4.2); a failing response is delivered with
     * [SipMessage.protectionError] set.
     */
    @Volatile var outgoingBodies: SipBodyFilter? = null
    @Volatile var incomingBodies: SipBodyFilter? = null

    private class ClientTx(val request: SipRequest, val provisional: suspend (SipResponse) -> Unit, val flow: SipFlow? = null) {
        val final = CompletableDeferred<SipResponse>()
    }

    fun newTag(): String = hex(6)
    fun newCallId(): String = "${hex(12)}@$sentBy"
    fun newBranch(): String = "z9hG4bK" + hex(10)
    private fun hex(bytes: Int) = ByteArray(bytes).also(random::nextBytes).joinToString("") { "%02x".format(it) }

    /**
     * The host this UA names in Via and Contact: a random `.invalid` name (RFC 5626 §5).
     * Requests reach us over the flow, never by this name; the SIP core aliases the
     * Contact to the flow only when the Contact differs from the flow's source address.
     */
    val sentBy: String = "${hex(5)}.invalid"

    /**
     * The sent-by of a request's Via instead of [sentBy]: with IMS AKA the UE's address and protected server port for
     * every request but REGISTER (TS 24.229 clause 5.1.2A.1.1 b)), and for REGISTER over TCP the connection's own
     * (clauses 5.1.1.2.2 c) and 5.1.1.4.2 c): the protected server port in Via only for UDP); null: [sentBy].
     */
    var viaSentBy: (SipRequest, SipFlow) -> String? = { _, _ -> null }

    /** The host and port of our Contact instead of [sentBy]: with IMS AKA the UE's address and protected server port
     *  (TS 24.229 clause 5.1.1.4.2 b)); null: [sentBy]. */
    @Volatile var contactHost: String? = null

    /** Our Contact URI, with `ob` (RFC 5626 §5.4). */
    fun contactUri(): String {
        val c = flow?.connection ?: throw IllegalStateException("no flow")
        val user = SipUri.parse(identity.publicUserId).user
        return "sip:$user@${contactHost ?: sentBy};transport=${c.transport.lowercase()};ob"
    }

    /** A new out-of-dialog request, routed through the outbound proxy. */
    fun newRequest(method: String, uri: String, to: NameAddr, from: NameAddr = NameAddr(identity.publicUserId),
                   callId: String = newCallId(), cseq: Long = 1): SipRequest {
        val headers = Headers()
            .add("Max-Forwards", "70")
            .add("From", (if (from.tag == null) from.withTag(newTag()) else from).toString())
            .add("To", to.toString())
            .add("Call-ID", callId)
            .add("CSeq", "$cseq $method")
            .add("User-Agent", identity.userAgent)
        return SipRequest(method, uri, headers)
    }

    /** A request inside [dialog] (§12.2.1.1). */
    fun inDialog(dialog: Dialog, method: String, cseq: Long = if (method == "ACK" || method == "CANCEL") 0 else dialog.nextSeq()): SipRequest {
        val headers = Headers()
        dialog.routeSet.forEach { headers.add("Route", it) }
        headers.add("Max-Forwards", "70")
            .add("From", dialog.localUri.withTag(dialog.localTag).toString())
            .add("To", dialog.remoteUri.withTag(dialog.remoteTag).toString())
            .add("Call-ID", dialog.callId)
            .add("CSeq", "$cseq $method")
            .add("User-Agent", identity.userAgent)
        return SipRequest(method, dialog.remoteTarget, headers)
    }

    /**
     * Send [request] in a client transaction and return its final response. A 401 or 407
     * is answered once with credentials (RFC 3261 §22.2), in a new transaction: the first of its challenges that
     * this UA can answer, in the server's order (RFC 7616 §3.7; TS 33.203 clause N.2.1.1: SHA-256 before MD5). With
     * [authenticate] false it is returned as it is (an IMS AKA REGISTER, whose answer goes over new security
     * associations).
     *
     * TS 33.203 clauses N.2.1.1 (SM12) and N.2.2.2: the 2xx to a REGISTER sent with a digest response of qop "auth"
     * has to carry the home network's response digest (Authentication-Info, RFC 7616 §3.5). "If the comparison fails
     * the UE shall abort the communication": the caller then gets a 403 made here in place of the 2xx, and the
     * challenge is forgotten.
     */
    suspend fun send(request: SipRequest, dialog: Dialog? = null, authenticate: Boolean = true,
                     over: SipFlow? = null, provisional: suspend (SipResponse) -> Unit = {}): SipResponse {
        var credentials: DigestCredentials? = null
        val credentialed: ((DigestCredentials?) -> Unit)? = if (authenticate) { made -> credentials = made } else null
        var response = transact(request, provisional, over, credentialed)
        if (authenticate && (response.status == 401 || response.status == 407)) {
            val header = if (response.status == 401) "WWW-Authenticate" else "Proxy-Authenticate"
            val challenge = response.headers.all(header).mapNotNull { runCatching { DigestChallenge.parse(it) }.getOrNull() }
                .firstOrNull { it.supported } ?: return response
            synchronized(challenges) { challenges[header] = challenge }
            val retry = SipRequest(request.method, request.uri, request.headers.copy(), request.body)
            val cseq = request.cseq
            retry.headers.set("CSeq", "${dialog?.nextSeq() ?: (cseq.number + 1)} ${cseq.method}")
            response = transact(retry, provisional, credentialed = credentialed)
            lastSent[request.callId] = retry
        } else {
            lastSent[request.callId] = request
        }
        val made = credentials
        if (request.method == "REGISTER" && response.isSuccess && made != null &&
            !made.networkAuthenticated(response.headers["Authentication-Info"])) {
            synchronized(challenges) { challenges.remove("WWW-Authenticate") }
            return SipResponse(403, "Network authentication failed", response.headers.copy())
        }
        return response
    }

    /** The client and server transactions still running on [flow] (an IMS AKA set ends once it has none). */
    fun pendingOn(flow: SipFlow): Int =
        clients.values.count { it.flow === flow } + servers.values.count { !it.finalSent && it.via === flow }

    /** The request last sent for a Call-ID after authentication, so its CSeq can be followed. */
    val lastSent = ConcurrentHashMap<String, SipRequest>()

    /**
     * The credentials for the challenges kept, on [request]; returns those of its Authorization (the registrar's
     * challenge), whose answer the 2xx to a REGISTER has to confirm.
     */
    private fun applyCredentials(request: SipRequest): DigestCredentials? {
        if (request.method == "ACK" || request.method == "CANCEL") return null
        var registrar: DigestCredentials? = null
        for ((header, challenge) in synchronized(challenges) { challenges.toMap() }) {
            val target = if (header == "WWW-Authenticate") "Authorization" else "Proxy-Authorization"
            val made = digest.credentials(challenge, request.method, request.uri)
            request.headers.set(target, made.header)
            if (target == "Authorization") registrar = made
        }
        return registrar
    }

    /**
     * [over]: the flow to send on instead of the UA's (an IMS AKA REGISTER over a new set, TS 24.229 clause 5.1.1.5.1).
     * [credentialed]: the request is sent with the credentials of the challenges kept ([applyCredentials]), given to
     * it. They are made just before the request goes out, under [credentialsLock] with the write: RFC 7616 §3.4 the
     * nonce count is "the count of the number of requests ... sent with the nonce value", and a proxy that checks it
     * (Kamailio's nonce_count) refuses a count lower than one already received as stale. Made earlier, before the body
     * protection ([outgoingBodies], whose signing takes longer for some requests than others), concurrent requests
     * could reach the wire out of count order.
     */
    private suspend fun transact(request: SipRequest, provisional: suspend (SipResponse) -> Unit, over: SipFlow? = null,
                                 credentialed: ((DigestCredentials?) -> Unit)? = null): SipResponse {
        outboundGate(request)
        outboundHeaders(request)
        val flow = over ?: flow ?: throw IllegalStateException("no flow")
        val branch = newBranch()
        val c = flow.connection
        request.headers.remove("Via")
        request.headers.prepend("Via", "SIP/2.0/${c.transport} ${viaSentBy(request, flow) ?: sentBy};branch=$branch;rport")
        if (request.method == "ACK") { flow.send(protect(request, null)); return SipResponse(200, "OK") }
        val tx = ClientTx(request, provisional, flow)
        val key = "$branch|${request.cseq.method}"
        val wire = protect(request, null)
        clients[key] = tx
        try {
            if (credentialed == null) flow.send(wire)
            else credentialsLock.withLock {
                val made = applyCredentials(request)
                if (wire !== request) for (name in listOf("Authorization", "Proxy-Authorization"))
                    request.headers[name]?.let { wire.headers.set(name, it) }
                credentialed(made)
                flow.send(wire)
            }
            return withTimeout(transactionTimeoutMs) { tx.final.await() }
        } catch (e: kotlinx.coroutines.TimeoutCancellationException) {
            throw SipTimeout("${request.method} ${request.uri}: no final response")
        } finally {
            clients.remove(key)
        }
    }

    /** CANCEL a pending INVITE (§9.1): same branch, Route and Request-URI. */
    suspend fun cancel(invite: SipRequest) {
        val flow = flow ?: return
        val headers = Headers()
        headers.add("Via", invite.headers.values("Via").first())
        invite.headers.all("Route").forEach { headers.add("Route", it) }
        headers.add("Max-Forwards", "70").add("From", invite.headers["From"]!!).add("To", invite.headers["To"]!!)
            .add("Call-ID", invite.callId).add("CSeq", "${invite.cseq.number} CANCEL")
        val cancel = SipRequest("CANCEL", invite.uri, headers)
        val key = "${invite.topVia.branch}|CANCEL"
        val tx = ClientTx(cancel, {})
        clients[key] = tx
        try {
            flow.send(cancel)
            withTimeout(transactionTimeoutMs) { tx.final.await() }
        } catch (_: Exception) {
        } finally {
            clients.remove(key)
        }
    }

    /** ACK a 2xx to INVITE (§13.2.2.4): end to end, in the dialog, with the INVITE's CSeq number. */
    suspend fun ack(dialog: Dialog, invite: SipRequest, body: ByteArray = ByteArray(0), contentType: String? = null) {
        val ack = inDialog(dialog, "ACK", cseq = (lastSent[invite.callId] ?: invite).cseq.number)
        if (contentType != null) ack.headers.add("Content-Type", contentType)
        transact(SipRequest("ACK", ack.uri, ack.headers, body), {})
    }

    internal suspend fun sendResponse(tx: ServerTransaction, response: SipResponse) {
        (tx.via ?: flow ?: throw IllegalStateException("no flow")).send(protect(response, tx.request))
        if (response.isFinal) servers.remove("${tx.request.topVia.branch}|${tx.request.method}")
    }

    /** The message with its body parts through [outgoingBodies]; unchanged when the filter leaves them. */
    private fun protect(message: SipMessage, request: SipRequest?): SipMessage {
        val filter = outgoingBodies ?: return message
        val type = message.contentType ?: return message
        if (message.body.isEmpty()) return message
        // A body that cannot be read (a multipart without its boundary) is not sent at all rather than sent unchecked.
        val parts = Multipart.parse(type, message.body)
        val filtered = filter(SipTransmission(message, request), parts)
        if (filtered == parts) return message
        val single = filtered.size == 1 && !type.trim().lowercase().startsWith("multipart/")
        return rebuilt(message, if (single) filtered.single().contentType to filtered.single().content else Multipart.encode(filtered))
    }

    /** The received message with its body parts through [incomingBodies]; a failure sets [SipMessage.protectionError]. */
    private fun open(message: SipMessage, request: SipRequest?): SipMessage {
        val filter = incomingBodies ?: return message
        val type = message.contentType ?: return message
        if (message.body.isEmpty()) return message
        return try {
            val parts = Multipart.parse(type, message.body)
            val filtered = filter(SipTransmission(message, request), parts)
            if (filtered == parts) message
            else rebuilt(message, if (filtered.size == 1) filtered.single().contentType to filtered.single().content
                                  else Multipart.encode(filtered, "mcx-opened"))
        } catch (e: Exception) {
            message.also { it.protectionError = e.message ?: e.toString() }
        }
    }

    private fun rebuilt(message: SipMessage, body: Pair<String, ByteArray>): SipMessage {
        val headers = message.headers.copy().set("Content-Type", body.first)
        return when (message) {
            is SipRequest -> SipRequest(message.method, message.uri, headers, body.second)
            is SipResponse -> SipResponse(message.status, message.reason, headers, body.second)
        }
    }

    /** Dispatch a message received on the flow, or on [from], a flow the UE accepted (IMS AKA port_us). */
    suspend fun receive(received: SipMessage, from: SipFlow? = null) {
        val message = when (received) {
            is SipResponse -> open(received, clients["${received.topVia.branch}|${received.cseq.method}"]?.request)
            is SipRequest -> open(received, null)
        }
        when (message) {
            is SipResponse -> {
                val key = "${message.topVia.branch}|${message.cseq.method}"
                val tx = clients[key] ?: return
                if (message.isFinal) {
                    // Over a reliable transport the transaction layer ACKs a non-2xx final to INVITE (§17.1.1.3).
                    if (message.status >= 300 && tx.request.method == "INVITE") hopAck(tx.request, message)
                    tx.final.complete(message)
                } else scope.launch { tx.provisional(message) }
            }
            is SipRequest -> receiveRequest(message, from)
        }
    }

    private suspend fun hopAck(invite: SipRequest, response: SipResponse) {
        val headers = Headers()
        headers.add("Via", invite.headers.values("Via").first())
        invite.headers.all("Route").forEach { headers.add("Route", it) }
        headers.add("Max-Forwards", "70").add("From", invite.headers["From"]!!).add("To", response.headers["To"]!!)
            .add("Call-ID", invite.callId).add("CSeq", "${invite.cseq.number} ACK")
        flow?.send(SipRequest("ACK", invite.uri, headers))
    }

    private suspend fun receiveRequest(request: SipRequest, from: SipFlow?) {
        val branch = request.topVia.branch ?: ""
        when (request.method) {
            "ACK" -> { scope.launch { onAck(request) }; return }
            "CANCEL" -> {
                val invite = servers["$branch|INVITE"]
                val tx = ServerTransaction(this, request, from)
                if (invite == null) { tx.respond(481); return }
                tx.respond(200)
                // RFC 3261 §9.2: the 487 goes before the INVITE's handler learns of the CANCEL, which would otherwise
                // race it with a final response of its own (a ringing MCPTT call's 480).
                if (!invite.finalSent) {
                    invite.respond(487)
                    invite.cancelled.complete(Unit)
                }
                return
            }
        }
        val key = "$branch|${request.method}"
        if (servers.containsKey(key)) return // a retransmission; the transport is reliable, so drop it
        val tx = ServerTransaction(this, request, from)
        servers[key] = tx
        // TS 24.379 clauses 6.6.3.4.2 and 6.6.2.4.2: content that fails the integrity check or cannot be decrypted is
        // refused with 403 and Warning 139 or 140, before any other procedure; other protection failures (MCData
        // signalling that cannot be opened, TS 24.282 clause 6.6.3.2) with 403 alone, as the Linux client.
        request.protectionError?.let { error ->
            val warning = when {
                error.startsWith("139 ") -> "399 mcx \"139 integrity protection check failed\""
                error.startsWith("140 ") -> "399 mcx \"140 unable to decrypt XML content\""
                else -> null
            }
            tx.respond(403, extra = listOfNotNull(warning?.let { "Warning" to it }))
            return
        }
        scope.launch {
            try {
                onRequest(tx)
                if (!tx.finalSent && request.method != "INVITE") tx.respond(500)
            } catch (e: Exception) {
                if (!tx.finalSent) runCatching { tx.respond(500, "Server Internal Error") }
            }
        }
    }
}
