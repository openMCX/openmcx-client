//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.body.McService
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.Icsi
import org.openmcx.client.client.McxClient
import org.openmcx.client.client.ServiceHandler
import org.openmcx.client.mcvideo.KmsRedirect
import org.openmcx.client.msrp.MsrpAcceptor
import org.openmcx.client.msrp.MsrpConnector
import org.openmcx.client.msrp.MsrpListening
import org.openmcx.client.msrp.SocketMsrpAcceptor
import org.openmcx.client.msrp.MsrpListener
import org.openmcx.client.msrp.MsrpMessage
import org.openmcx.client.msrp.MsrpSession
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.InviteAccept
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.net.Inet4Address
import java.net.InetAddress
import java.util.UUID
import java.util.concurrent.atomic.AtomicInteger

// MCData communications over the media plane (MSRP), both sides: standalone SDS (TS 24.282 §9.2.3, TS 24.582 §6.1.1),
// SDS sessions (TS 24.282 §9.2.4, TS 24.582 §6.1.2), FD (TS 24.282 §10.2.5, TS 24.582 §7), their emergency and
// imminent peril priority (TS 24.282 §6.2.8) and their release (TS 24.282 §13.2).
//
// Connection setup (RFC 6135 §4, RFC 4145 §4): the offer is "a=setup:actpass" (TS 24.282 §9.2.3.2.1 1g), so this client
// listens for it, on its own endpoint with the real port in the SDP ([MsrpAcceptor]). The MCData server answers
// "passive" and this client connects (TS 24.582 §6.1.1.2.1 2.a), or "active" and the server connects to it: this client
// is then the passive endpoint (2.b) and takes the server's first SEND naming this session as the binding. Offered a
// stream, it answers "active" (RFC 6135 §4.1: the answerer of "actpass"; port 9) and connects, or, to an offer that is
// "active", "passive" and listens (TS 24.582 §6.1.1.3.1 2.). msrps: this client is the TLS server of a connection it
// accepts. The listening endpoint of a communication is closed once its connection is bound, or with it.

/** What the media plane needs from the SIP side of the client. */
interface McdataMediaPeer {
    val userId: String
    val clientId: String
    /** The local IPv4 address, for the SDP (the flow's). */
    fun localAddress(): String
    /** The Contact of an initial INVITE or its 2xx for [feature] "sds" or "fd" (TS 24.282 §9.2.3.2.3 steps 1-4). */
    fun contact(feature: String): String
    /** This client's Contact URI (for the Contact of a 200 (OK) with other feature tags, TS 24.282 §6.2.7.4 7)-8)). */
    fun contactUri(): String = NameAddr.parse(contact("sds")).uri
    /** TS 24.282 §6.2.8.1.2, §6.2.8.1.12, §6.2.8.3.3: the Resource-Priority of [level] ("emergency", "imminent_peril"). */
    fun resourcePriority(level: String): String?
    /** The functional alias in use while it is active (TS 24.282 §9.2.3.2.3 7)b)ii)B)). */
    fun aliasInUse(): String? = null
    /** An initial INVITE to the MCData PSI; ACKed and with its dialog when 2xx. */
    suspend fun invite(parts: List<Part>, headers: List<Pair<String, String>>): Pair<SipResponse, Dialog?>
    /** The same to [uri], the MCData session identity of an ad hoc group session rejoined (TS 24.282 §24.2.5.1.1). */
    suspend fun inviteTo(uri: String, parts: List<Part>, headers: List<Pair<String, String>>): Pair<SipResponse, Dialog?> = invite(parts, headers)
    /**
     * [inviteTo] ([invite] when [uri] is null), [sent] given the INVITE as it goes out, so that it can be cancelled while
     * it has no final response ([cancel]).
     */
    suspend fun inviteCancellable(uri: String?, parts: List<Part>, headers: List<Pair<String, String>>,
                                  sent: (SipRequest) -> Unit): Pair<SipResponse, Dialog?> =
        if (uri == null) invite(parts, headers) else inviteTo(uri, parts, headers)
    /** RFC 3261 §9.1: CANCEL [invite], an INVITE of [inviteCancellable] still without a final response. */
    suspend fun cancel(invite: SipRequest) {}
    suspend fun reinvite(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse
    suspend fun bye(dialog: Dialog, headers: List<Pair<String, String>> = emptyList())
    suspend fun info(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse
    fun event(text: String)
    val protection: McdataProtection? get() = null
    /**
     * TS 24.282 §6.6.3.2 (TS 33.180 §9.5.3): the MCData signalling bodies of an MSRP SEND sealed under the CSK, or
     * opened (throws when refused); unchanged while signalling is not protected.
     */
    fun sealMsrp(parts: List<Part>): List<Part> = parts
    fun openMsrp(parts: List<Part>): List<Part> = parts
    /** A MESSAGE for file distribution (FD NOTIFICATION, TS 24.282 §12.2.1.1); null when not available. */
    suspend fun fdMessage(parts: List<Part>): SipResponse? = null
    /** A REFER outside a dialog to [uri] (TS 24.282 §9.2.5.2.1.1, §9.2.5.4.1.1), always multipart when it has parts. */
    suspend fun refer(uri: String, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse =
        throw SdsError("REFER not available")
    /** The bodies of a REFER entry's hname "body", protected as the request's own (TS 24.282 §6.5.2.3.1). */
    fun sealEntry(parts: List<Part>): List<Part> = parts
    /**
     * TS 24.282 §11.1 (McdataTransmission): throws when the service configuration or the group document does not allow
     * the communication: "sds" a group SDS of [size] octets ([mediaPlane], [session]); "fd" a file of [size] octets.
     */
    suspend fun transmission(kind: String, target: String, group: Boolean, size: Long, mediaPlane: Boolean = true, session: Boolean = false) {}
    /** The MCData user profile the user's requests are authorised by ([McdataAuthorisation]); null: not read, the server decides. */
    val profile: McdataProfile? get() = null
    /** The rules of [group]'s document as the GMS has it now; null when it cannot be read. */
    suspend fun groupRules(group: String): McdataGroupRules? = null
    /** TS 24.282 §24.2.2.1.1 p1: whether the MCData service configuration allows ad hoc group communications; null: not read. */
    val adhocSupported: Boolean? get() = null
    /** The identities a group document may name this user by (TS 24.481 §7.2.2). */
    val identities: List<String> get() = listOf(userId)
}

/** [McdataMediaPeer] on the running [McxClient]. */
class ClientMediaPeer(private val client: McxClient) : McdataMediaPeer {
    private val mcdata = client.config.mcdata!!
    private val ua = client.ua
    override val userId get() = mcdata.userId
    override val clientId get() = client.config.clientId
    override fun localAddress(): String {
        val host = ua.flow?.connection?.localHost ?: throw SdsError("not connected")
        return runCatching { InetAddress.getByName(host) }.getOrNull()?.takeIf { it is Inet4Address }?.hostAddress ?: host
    }
    override fun contactUri() = ua.contactUri()
    override fun contact(feature: String) = "<${ua.contactUri()}>;+g.3gpp.mcdata.$feature;+g.3gpp.icsi-ref=\"" +
        Icsi.encoded(if (feature == "fd") Icsi.MCDATA_FD else Icsi.MCDATA_SDS) + "\""
    // TS 24.484 §10.4.2.1: the levels "emergency", "imminent" ("imminent_peril" in this service's words) and "normal".
    override fun resourcePriority(level: String) = client.serviceResourcePriorities["mcdata"]
        ?.get(if (level == "imminent_peril") "imminent" else level)?.takeIf { it.isNotBlank() }
    override fun aliasInUse() = client.aliasesOf(McService.MCDATA).value.let { a -> a.inUse?.takeIf { it in a.active } }
    override suspend fun invite(parts: List<Part>, headers: List<Pair<String, String>>) = inviteTo(mcdata.psi, parts, headers)
    override suspend fun inviteTo(uri: String, parts: List<Part>, headers: List<Pair<String, String>>): Pair<SipResponse, Dialog?> =
        inviteCancellable(uri, parts, headers) {}
    override suspend fun inviteCancellable(uri: String?, parts: List<Part>, headers: List<Pair<String, String>>,
                                           sent: (SipRequest) -> Unit): Pair<SipResponse, Dialog?> {
        val uri = uri ?: mcdata.psi
        val request = ua.newRequest("INVITE", uri, NameAddr(uri))
        headers.forEach { (k, v) -> request.headers.add(k, v) }
        if (headers.none { it.first.equals("Accept", ignoreCase = true) })
            request.headers.add("Accept", InviteAccept.of(McdataInfo.CONTENT_TYPE))
        val (type, body) = Multipart.encode(parts)
        request.headers.add("Content-Type", type)
        val invite = SipRequest(request.method, request.uri, request.headers, body)
        sent(invite)
        val response = ua.send(invite)
        if (!response.isSuccess) return response to null
        val sent = ua.lastSent[invite.callId] ?: invite
        val dialog = Dialog.fromResponse(sent, response)
        ua.ack(dialog, sent)
        return response to dialog
    }
    // The INVITE as last sent (after a challenge, RFC 3261 §22.2, its own branch): the one to cancel.
    override suspend fun cancel(invite: SipRequest) = ua.cancel(ua.lastSent[invite.callId] ?: invite)
    override suspend fun reinvite(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse {
        val request = ua.inDialog(dialog, "INVITE")
        headers.forEach { (k, v) -> request.headers.add(k, v) }
        val (type, body) = Multipart.encode(parts)
        request.headers.add("Content-Type", type)
        val reinvite = SipRequest(request.method, request.uri, request.headers, body)
        val response = ua.send(reinvite, dialog)
        if (response.isSuccess) ua.ack(dialog, ua.lastSent[reinvite.callId] ?: reinvite)
        return response
    }
    override suspend fun bye(dialog: Dialog, headers: List<Pair<String, String>>) {
        val bye = ua.inDialog(dialog, "BYE")
        headers.forEach { (k, v) -> bye.headers.add(k, v) }
        runCatching { withTimeoutOrNull(5_000) { ua.send(bye, dialog) } }
    }
    override suspend fun info(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse {
        val request = ua.inDialog(dialog, "INFO")
        val (type, body) = if (parts.size == 1) parts[0].contentType to parts[0].content else Multipart.encode(parts)
        request.headers.add("Content-Type", type)
        // TS 24.282 §13.2.4.2.2 with RFC 6086 §4.2.1: the INFO package of MCData communication release.
        request.headers.add("Info-Package", CommunicationRelease.PACKAGE).add("Content-Disposition", "Info-Package")
        headers.forEach { (k, v) -> request.headers.add(k, v) }
        return ua.send(SipRequest(request.method, request.uri, request.headers, body), dialog)
    }
    override fun event(text: String) = client.event("mcdata media: $text")
    override val protection get() = client.mcdataProtection
    override fun sealMsrp(parts: List<Part>) = client.protection.sealMsrp(parts)
    override fun openMsrp(parts: List<Part>) = client.protection.openMsrp(parts)
    override suspend fun fdMessage(parts: List<Part>) = ClientFdPeer(client).send(parts)
    override suspend fun refer(uri: String, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse {
        val request = ua.newRequest("REFER", uri, NameAddr(uri))
        headers.forEach { (k, v) -> request.headers.add(k, v) }
        if (parts.isEmpty()) return ua.send(request)
        // Multipart even for one part: the Refer-To's Content-ID names its part (RFC 2392).
        val (type, body) = Multipart.encode(parts)
        request.headers.add("Content-Type", type)
        return ua.send(SipRequest(request.method, request.uri, request.headers, body))
    }
    override fun sealEntry(parts: List<Part>) = client.protection.mcdataBodies(parts)
    override suspend fun transmission(kind: String, target: String, group: Boolean, size: Long, mediaPlane: Boolean, session: Boolean) {
        if (AdhocTarget.of(target) != null) return
        if (!group && !session) McdataTransmission.oneToOne(client) // §11.1 1), 9)
        if (AliasTarget.of(target) != null) return
        if (kind == "fd") McdataTransmission.fd(client, target, group, size)
        else if (group) McdataTransmission.groupSds(client, target, size, mediaPlane, session)
    }
    override val profile get() = client.mcdataProfile
    override val adhocSupported get() = client.mcdataAdhocSupported
    override suspend fun groupRules(group: String) =
        client.groupDocumentText(group)?.let { runCatching { McdataGroupRules.parse(it) }.getOrNull() }
    override val identities get() = McdataTransmission.identities(client)
}

/** An incoming INVITE and the means to answer it (a [ServerTransaction], or a test's). */
interface MediaInvite {
    val request: SipRequest
    val localTag: String
    /** Completes when the INVITE is cancelled (RFC 3261 §9.2). */
    val cancelled: kotlinx.coroutines.Deferred<Unit>? get() = null
    suspend fun respond(status: Int, body: ByteArray = ByteArray(0), contentType: String? = null, extra: List<Pair<String, String>> = emptyList())
}

/** One MCData communication over the media plane. */
class MediaCommunication(
    val id: Int,
    /** "sds" (standalone SDS), "session" (SDS session) or "fd". */
    val kind: String,
    val outgoing: Boolean,
    /** The other user (one-to-one), the originator (terminating) or null. */
    @Volatile var peer: String?,
    @Volatile var group: String?,
    /** Its conversation: this user's own, or, invited, the first message's of the session (TS 24.282 §6.2.2.1 2), 3)). */
    @Volatile var conversationId: UUID = UUID.randomUUID(),
    val startedAt: Long = System.currentTimeMillis(),
) {
    /** inviting, connecting, open, sent, delivered, offered, receiving, received, released, failed, refused. */
    @Volatile var state: String = "inviting"
        @Synchronized set
    /** [state] from [from] to [to]; false when it has moved on meanwhile (the connection's coroutine, a SEND and a BYE each move it). */
    @Synchronized internal fun advance(from: String, to: String): Boolean = (state == from).also { if (it) state = to }
    @Volatile var status: Int? = null
    @Volatile var warning: String? = null
    @Volatile var error: String? = null
    @Volatile var emergency = false
    @Volatile var imminentPeril = false
    /** An ad hoc group communication (TS 24.282 §24); its group is the one the server names (§24.2.2.1.1 step 4). */
    @Volatile var adhoc = false
    /** Its MCData session identity, once established (§24.2.5: what a rejoin names). */
    @Volatile var sessionIdentity: String? = null
    /** Functional aliases (§22): the alias the sender presented, and the alias this communication was sent to. */
    @Volatile var senderAlias: String? = null
    @Volatile var calledAlias: String? = null
    @Volatile var messageId: UUID? = null
    @Volatile var security: String? = null
    /** The release of TS 24.282 §13.2: the server's notice or request, and this client's answer. */
    @Volatile var release: String? = null
    /** Over the pre-established session (TS 24.282 §9.2.5): left by a REFER "BYE", not a BYE. */
    @Volatile var preEstablished = false
    /** The initial INVITE without a final response yet: CANCELled when the user releases the communication meanwhile. */
    @Volatile var pendingInvite: SipRequest? = null
    /** The priority states before the invitation was processed, restored when it is cancelled unanswered (TS 24.282 §6.2.8.4.1 2)). */
    @Volatile var priorityBefore: McdataPriority.States? = null
    /** The Resource-Priority the communication was granted with (TS 24.282 §9.2.5.3.1.1 0)b)). */
    @Volatile var resourcePriority: String? = null
    /**
     * An FD: the file name, size and SHA-256 and where it is kept. [fileSize] and [sha256] are the user's file, in the
     * clear; while a received file is only offered they are the file selector's, which for a protected file describe
     * its protected series (RFC 5547, TS 33.180 §8.5.4), as [transferredSize] and [transferredSha256] always do.
     */
    @Volatile var fileName: String? = null
    @Volatile var fileSize: Long? = null
    @Volatile var filePath: String? = null
    @Volatile var sha256: String? = null
    @Volatile var transferredSize: Long? = null
    @Volatile var transferredSha256: String? = null
    /** An FD: the application it is for (TS 24.282 §6.2.2.3 5)); neither: the user. */
    @Volatile var applicationId: Int? = null
    @Volatile var extendedApplicationId: ExtendedApplicationId? = null
    val forApplication get() = applicationId != null || extendedApplicationId != null
    val messages = java.util.concurrent.CopyOnWriteArrayList<String>()
    internal var dialog: Dialog? = null
    internal var msrp: MsrpSession? = null
    internal var key: org.openmcx.client.security.KeyMessage? = null
    /**
     * Without end-to-end protection by decision: an ad hoc group without a preconfigured group for its security, or a
     * functional alias until the server names the user it stands for: the only cases sent in the clear.
     */
    @Volatile internal var unprotected = false
    /**
     * TS 24.282 §24.1: the preconfigured group whose GMK protects an end-to-end protected ad hoc group communication
     * (what this client expects the 2xx to name, or what the invitation named); null otherwise.
     */
    @Volatile var securityGroup: String? = null
    /** The DPPK-ID (PCK-ID or GMK-ID) of what is sent and received in it; null in the clear. */
    val keyId: Long? get() = key?.csbId
    internal var offeredSdp: String? = null
    internal var localMedia: MsrpMedia? = null
    /** The MSRP endpoint this client is once the connection is bound (RFC 6135 §4): "active" or "passive"; null before. */
    val msrpRole: String? get() = localMedia?.setup?.takeIf { msrp?.isConnected == true || msrp?.closed?.isCompleted == true }
        ?.takeIf { it == "active" || it == "passive" }
    /** An invited session has the conversation of the first message received in it. */
    @Volatile internal var conversationKnown = false
    internal var file: FdMediaOffer? = null
    internal var decision: kotlinx.coroutines.CompletableDeferred<String>? = null
    val open get() = state == "open"
    val ended get() = state in setOf("released", "failed", "refused", "delivered", "received", "declined", "deferred")
}

/** The file of an FD over the media plane (TS 24.282 §10.2.5): its signalling and RFC 5547 description. */
class FdMediaOffer(val signalling: FdSignalling, val metadata: FileMetadata, val selector: String, val contents: ByteArray? = null)

interface MediaListener {
    fun changed(communication: MediaCommunication) {}
    /** A file arrived over the media plane (TS 24.582 §7.1.3.2). */
    fun file(communication: MediaCommunication, contents: ByteArray) {}
    /** The emergency alert of [originator] was cancelled with the communication's emergency (TS 24.282 §6.2.7.4, §6.2.8.4.2). */
    fun alertCancelled(communication: MediaCommunication, originator: String, by: String?) {}
}

/**
 * The media-plane procedures: [sendStandalone] (TS 24.282 §9.2.3.2.3), [openSession], [sessionSend] and [close]
 * (§9.2.4.2.3, TS 24.582 §6.1.2.4), [setPriority] (§6.2.8), and the terminating side in [handle] (§9.2.3.2.4,
 * §9.2.4.2.4). Received messages go to [sds] (the same inbox and notifications as the signalling plane, §9.2.1.2,
 * TS 24.582 §6.1.2.6); notifications for a message received in a session go in that session (TS 24.582 §6.1.2.5.1).
 */
class McdataMediaService(
    private val scope: CoroutineScope,
    private val peer: McdataMediaPeer,
    private val sds: McdataService,
    private val connector: MsrpConnector,
    private val clock: () -> Long = { System.currentTimeMillis() / 1000 },
    /** The listening endpoints of the offers and of "passive" answers (RFC 6135 §4). */
    private val acceptor: MsrpAcceptor = SocketMsrpAcceptor(),
    /** How long the passive endpoint waits for the peer's connection and binding SEND. */
    private val acceptTimeoutMs: Long = 15_000,
) : ServiceHandler {
    /** The listening endpoints of offers not answered yet, by the session-id of their MSRP URI. */
    private val listeners = java.util.concurrent.ConcurrentHashMap<String, MsrpListening>()
    private val ids = AtomicInteger()
    private val _communications = MutableStateFlow<List<MediaCommunication>>(emptyList())
    val communications: StateFlow<List<MediaCommunication>> = _communications
    var listener: MediaListener? = null
    /** TS 24.282 §10.2.5.2.4 step 7: how an FD offer is decided ("ask" waits for [answerFile], "accept", "decline"). */
    @Volatile var fileDecision: (MediaCommunication) -> String = { "accept" }
    /** Where received files are kept (TS 24.582 §7.1.3.2); null: not stored, only given to [MediaListener.file]. */
    @Volatile var fileDirectory: java.io.File? = null

    /**
     * RFC 4975 §14 (TS 24.282 §9.2.3.2.2 1)b)): this client's own offers (on demand and of the pre-established session)
     * ask for MSRP over TLS, "TCP/TLS/MSRP" with an msrps URI. Off: TCP/MSRP. An answer follows the offer either way.
     */
    @Volatile var msrps: Boolean = false

    /**
     * RFC 4975 §14.4 with RFC 8122 §5: the fingerprint of this client's certificate ("sha-256 AB:CD:..."), put in its
     * msrps media so that the peer can check the certificate this client presents (as TLS server or client); null: none.
     */
    @Volatile var fingerprint: String? = null

    /** Where received emergency alerts take the phone's position from (TS 24.282 §6.2.8.1.1 3)b)); null: none. */
    @Volatile var alertLocation: suspend () -> org.openmcx.client.mcvideo.EmergencyLocation? = { null }

    /** An emergency alert on a group cancelled with its emergency in a communication: the group, its originator and by whom. */
    @Volatile var onAlertCancelled: ((group: String, originator: String, by: String?) -> Unit)? = null

    /** The emergency and imminent peril states of TS 24.282 §6.2.8 (annex G.4). */
    val priority = McdataPriority()

    internal val internals = Internals()
    /** The pre-established session (TS 24.282 §18.3); communications go over it while it is usable. */
    val preSession = McdataPreSession(internals)

    /** The open SDS session (the last one opened or received). */
    val session: MediaCommunication? get() = _communications.value.lastOrNull { it.kind == "session" && it.open }

    /** The SDS session this client asked for and still being established (TS 24.282 §24.2.3.1.1 1), §6.2.8.1.17). */
    val establishing: MediaCommunication? get() =
        _communications.value.lastOrNull { it.kind == "session" && it.outgoing && it.state in setOf("inviting", "connecting") }

    private fun event(text: String) = peer.event(text)
    private fun changed(c: MediaCommunication) { listener?.changed(c) }
    private fun add(c: MediaCommunication) { _communications.update { (it + c).takeLast(50) }; listener?.changed(c) }
    fun communication(id: Int) = _communications.value.firstOrNull { it.id == id }
    fun clear() { _communications.update { all -> all.filter { !it.ended } } }

    private fun headers(feature: String, level: String? = null): List<Pair<String, String>> {
        val icsi = if (feature == "fd") Icsi.MCDATA_FD else Icsi.MCDATA_SDS
        return buildList {
            add("Accept-Contact" to "*;+g.3gpp.mcdata.$feature;require;explicit")
            add("Accept-Contact" to "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(icsi)}\";require;explicit")
            add("P-Preferred-Service" to icsi)
            add("Contact" to peer.contact(feature))
            add("Supported" to "timer")
            level?.let { l -> peer.resourcePriority(l)?.let { add("Resource-Priority" to it) } }
        }
    }

    /**
     * This client's media of an offer or answer. "active" does not listen (port 9). "actpass" and "passive" do (RFC 4145
     * §4): on [listening], or on a new endpoint kept until the answer comes ([connect]); "actpass" without an endpoint
     * (none could be opened) offers port 9 and can then only connect.
     */
    private fun localMedia(direction: String, setup: String = "actpass", acceptTypes: List<String> =
        listOf(McdataService.SIGNALLING, McdataService.PAYLOAD), secure: Boolean = msrps, listening: MsrpListening? = null): MsrpMedia {
        val address = peer.localAddress()
        val session = MsrpMessage.newIdent()
        val print = fingerprint.takeIf { secure }
        if (setup == "active") return MsrpMedia.local(address, session, setup, direction, acceptTypes, secure = secure).copy(fingerprint = print)
        val l = listening ?: listen(secure)?.also { l ->
            listeners[session] = l
            // An offer that never gets as far as its answer (refused before the INVITE) does not keep the port.
            scope.launch { kotlinx.coroutines.delay(LISTEN_LIMIT_MS); listeners.remove(session)?.close() }
        }
        if (l == null && setup == "passive") throw SdsError("no MSRP listening endpoint for a=setup:passive")
        return MsrpMedia.local(address, session, setup, direction, acceptTypes, port = l?.port ?: 9, secure = secure).copy(fingerprint = print)
    }

    /** A new listening endpoint (msrps when [secure]); null when it cannot be opened. */
    private fun listen(secure: Boolean): MsrpListening? =
        try { acceptor.listen(secure) } catch (e: Exception) { event("MSRP listening endpoint not opened: ${e.message}"); null }

    /** The listening endpoint of [c]'s offer, if it still has one, closed. */
    private fun dropListener(c: MediaCommunication) { c.localMedia?.let { listeners.remove(it.uri.session)?.close() } }

    /** The media of a re-offer in an established communication: the role it took ("passive" stays, else "active"). */
    private fun established(c: MediaCommunication): MsrpMedia =
        c.localMedia?.let { if (it.setup == "passive") it else it.copy(setup = "active") } ?: localMedia("sendrecv", "active")

    private fun sdpPart(media: MsrpMedia) = Part("application/sdp", media.encode(clock()).toByteArray())

    /**
     * TS 24.282 §9.2.3.2.1 step 2 and TS 33.180 §8.4: a one-to-one offer carries a new PCK (a=key-mgmt) when there is
     * no security context with the peer; a group communication uses the group's GMK. §24.2.2.1.1 with §24.1: an ad hoc
     * group communication uses the GMK of the preconfigured group this client expects for it
     * ([McdataProtection.adhocKeyGroup]; the INVITE then asks for <end-to-end-security>, and the 2xx must name that group),
     * in the clear when there is none. A functional alias: the user it stands for is not known until the 300 names them,
     * when the offer gets its PCK ([establish]).
     */
    private suspend fun protect(c: MediaCommunication, media: MsrpMedia, target: String, group: Boolean): MsrpMedia {
        val protection = peer.protection?.takeIf { it.protectsPayload } ?: return media
        if (c.adhoc) {
            val keyGroup = AdhocTarget.of(target)?.let(protection::adhocKeyGroup) ?: run { c.unprotected = true; return media }
            c.key = try { protection.adhocGmk(keyGroup) } catch (e: org.openmcx.client.security.KeyError) { throw SdsError("payload protection: ${e.message}") }
            c.securityGroup = keyGroup
            event("communication ${c.id}: ad hoc group protected under the GMK of $keyGroup")
            return media
        }
        if (AliasTarget.of(target) != null) { c.unprotected = true; return media }
        return try {
            if (group) { c.key = protection.gmkFor(target); media }
            else { val (key, message) = protection.pckFor(target); c.key = key; if (message != null) media.copy(keyMgmt = message) else media }
        } catch (e: org.openmcx.client.security.KeyError) { throw SdsError("payload protection: ${e.message}") }
    }

    /**
     * TS 24.282 §9.2.4.2.4 3)e) (NOTE) and TS 33.180 §8.3, §8.4: the key of an invited communication, which what this user
     * sends in it is protected with: the PCK of the offer ([offered]), or the one shared with the peer already; the
     * group's GMK.
     */
    private fun selectKey(c: MediaCommunication, offered: org.openmcx.client.security.KeyMessage? = null) {
        val protection = peer.protection?.takeIf { it.protectsPayload } ?: return
        if (c.adhoc) {
            // §24.2.2.1.2 step 6: the GMK of the preconfigured group the invitation named; in the clear without one.
            val keyGroup = c.securityGroup ?: run { c.unprotected = true; return }
            c.key = try { protection.gmkFor(keyGroup) } catch (e: org.openmcx.client.security.KeyError) {
                event("communication ${c.id}: no key of the ad hoc group's preconfigured group: ${e.message}"); null
            }
            return
        }
        val group = c.group
        c.key = if (group != null) try { protection.gmkFor(group) } catch (e: org.openmcx.client.security.KeyError) {
            event("communication ${c.id}: no key: ${e.message}"); null
        } else offered ?: c.peer?.let(protection::sharedPck)
    }

    /**
     * TS 24.282 §6.2.2.1 (DATA PAYLOAD) 2) with §6.6.3.2: the DATA PAYLOAD protected with the communication's key. While
     * payload protection is on, a communication without its key sends nothing: never in the clear.
     */
    private suspend fun payload(c: MediaCommunication, encoded: ByteArray): ByteArray {
        val protection = peer.protection
        if (c.key == null) selectKey(c) // a key that came since the invitation
        val key = c.key
        if (key == null && protection?.protectsPayload == true && !c.unprotected) {
            event("communication ${c.id}: SDS not sent: no key to protect it")
            throw SdsError("payload protection: no ${if (c.group != null) "group key" else "PCK"} for this communication, not sent in the clear")
        }
        val sealed = if (key != null && protection != null) protection.seal(encoded, key) else encoded
        return protection?.sign(sealed) ?: sealed
    }

    /**
     * A new originating communication: [target] an MCData ID, a group ([group]), an ad hoc group (`adhoc=...`,
     * TS 24.282 §24.2.2.1.1) or a functional alias (`fa=<alias>`, §22).
     */
    internal fun outgoing(kind: String, target: String, group: Boolean, conversationId: UUID = UUID.randomUUID()): MediaCommunication {
        val adhoc = AdhocTarget.of(target)
        return MediaCommunication(ids.incrementAndGet(), kind, true, target.takeIf { !group && adhoc == null },
            if (group) target else adhoc?.let { it.group ?: "ad hoc ${it.label}" }, conversationId).also { it.adhoc = adhoc != null }
    }

    private fun failure(response: SipResponse) = "${response.status} ${response.reason}" + (response.headers["Warning"]?.let { " ($it)" } ?: "")

    /**
     * TS 24.582 §6.1.1.2.1 steps 1-4, §6.1.1.3.1, §7.1.2.1 2): the MSRP connection the SDP exchange describes. [remote]
     * "passive" (or "actpass", answering an offer): this client connects and binds it (2.a). [remote] "active": the peer
     * connects (2.b), to [listening] or to the endpoint of [local]'s offer; this client waits for it and its binding SEND.
     * The endpoint is closed afterwards unless [keep] (the pre-established session's).
     */
    private suspend fun connect(c: MediaCommunication, local: MsrpMedia, remote: MsrpMedia, listening: MsrpListening? = null, keep: Boolean = false) {
        val l = listening ?: listeners.remove(local.uri.session)
        try {
            val passive = remote.setup == "active"
            if (passive && l == null) throw SdsError("the answer is a=setup:active but this client has no MSRP listening endpoint")
            if (!keep) l?.takeIf { !passive }?.close()
            val session = MsrpSession(scope, connector, local.uri, listener(c), trace = { event("communication ${c.id} $it") })
            c.msrp = session
            // "inviting" (originating); an answered one is "connecting" already, or released meanwhile.
            c.advance("inviting", "connecting"); changed(c)
            if (passive) {
                event("communication ${c.id}: a=setup:active: waiting for the connection from ${remote.uri.text()} on port ${l!!.port}")
                session.accept(l, remote.uri, acceptTimeoutMs)
            } else session.connect(remote.uri)
            c.localMedia = (c.localMedia ?: local).copy(setup = if (passive) "passive" else "active")
            c.security = session.security
            event("communication ${c.id}: MSRP connection bound, this client the ${if (passive) "passive" else "active"} endpoint")
            scope.launch {
                val cause = session.closed.await()
                if (c.state in setOf("open", "connecting", "receiving")) {
                    event("communication ${c.id}: MSRP connection ended${cause?.let { ": ${it.message}" } ?: ""}")
                }
            }
        } finally {
            if (!keep) l?.close()
        }
    }

    /** The messages of the session are handled one after the other, in the order they came (RFC 4975 §5.1, §5.4: one connection). */
    private fun listener(c: MediaCommunication): MsrpListener {
        val messages = Channel<Pair<String, ByteArray>>(Channel.UNLIMITED)
        scope.launch {
            for ((contentType, body) in messages)
                runCatching { received(c, contentType, body) }.onFailure { event("communication ${c.id}: ${it.message}") }
        }
        return SessionListener(c, messages)
    }

    private inner class SessionListener(private val c: MediaCommunication, private val messages: Channel<Pair<String, ByteArray>>) : MsrpListener {
        override fun message(contentType: String, body: ByteArray, messageId: String) { messages.trySend(contentType to body) }
        override fun closed(cause: Throwable?) { messages.close() }
        override fun report(messageId: String, status: Int, range: org.openmcx.client.msrp.ByteRange?) {
            event("communication ${c.id}: REPORT $status for $messageId")
        }
    }

    // Originating (TS 24.282 §9.2.3.2.3, §9.2.4.2.3).

    /** The last request, or alert of a request, that the MCData user profile does not authorise, as the user is told. */
    @Volatile var lastRefusal: String? = null
        private set

    private fun unauthorised(what: String, reason: String): String {
        val text = "not authorised by the MCData user profile: $what ($reason)"
        lastRefusal = text
        event(text)
        return text
    }

    /** Throws when [reason], why a request is unauthorised ([McdataAuthorisation]), is not null: the user is told and nothing is sent. */
    private fun require(what: String, reason: String?) { if (reason != null) throw SdsError(unauthorised(what, reason)) }

    /**
     * TS 24.282 §24.2.2.1.1 p1: without the service configuration's <allow-adhoc-group-data-comn-support> "true" the user is
     * told and no ad hoc group communication is started; a service configuration not read leaves it to the server.
     */
    private fun requireAdhoc(target: String) {
        if (AdhocTarget.of(target) == null || peer.adhocSupported != false) return
        val text = "ad hoc group communications are not supported by the MCData service configuration (allow-adhoc-group-data-comn-support)"
        lastRefusal = text
        event(text)
        throw SdsError(text)
    }

    /** TS 24.282 §6.2.8.1.8 (group) and §6.2.8.3.1.1 (one-to-one): only an authorised priority communication is asked for. */
    private fun authorisePriority(target: String, group: Boolean, emergency: Boolean, imminent: Boolean) {
        if (group && (emergency || imminent)) require(if (emergency) "emergency group communication" else "imminent peril group communication",
            McdataAuthorisation.groupCommunication(peer.profile, emergency, target))
        else if (emergency) require("emergency one-to-one communication", McdataAuthorisation.privateCommunication(peer.profile, target))
    }

    /**
     * The <alert-ind> of an emergency request, with an alert asked for when [alert]: TS 24.282 §6.2.8.1.1 3), 4): "true"
     * when the alert is authorised (§6.2.8.1.6), "false" when none is asked for, either only with MDEA 1 (an alert already
     * up is neither raised again nor cancelled); none when it is not authorised: the user is told and the communication
     * goes on without it. The same for a one-to-one communication (§6.2.8.3.2 3), 4), §6.2.8.3.1.3).
     */
    private suspend fun alertIndication(target: String, group: Boolean, alert: Boolean): Boolean? {
        if (group && priority.mdeaOf(target) != 1) return null
        if (!alert) return false
        val reason = (if (group) McdataAuthorisation.groupAlert(peer.profile, target, peer.groupRules(target), peer.identities)
            else McdataAuthorisation.privateAlert(peer.profile, target)) ?: return true
        unauthorised("emergency alert", reason)
        return null
    }

    /** TS 24.282 §6.2.8.1.1 3)b), §6.2.8.3.2 3)b) with §6.2.5.1: the location of an emergency alert ([alert] "true"). */
    private suspend fun alertLocationPart(c: MediaCommunication, alert: Boolean?): Part? {
        if (alert != true) return null
        val service = org.openmcx.client.location.LocationService.MCDATA
        return alertLocation()?.let { Part(service.mime, it.encode(service).toByteArray()) }
            ?: null.also { event("communication ${c.id}: no position for the emergency alert's location") }
    }

    private fun requestInfo(requestType: String, target: String, group: Boolean, emergency: Boolean = false, imminent: Boolean = false,
                            alert: Boolean? = if (emergency) false else null): McdataInfo {
        // TS 24.282 §6.2.8.3.2 3) (one-to-one), §6.2.8.1.1 3)a) / 4) (group): an emergency request carries <alert-ind>,
        // "false" without an alert; none when the alert asked for is not authorised ([alertIndication]).
        val base = McdataInfo(requestType = requestType, requestUri = if (group) target else null, clientId = peer.clientId,
            functionalAlias = peer.aliasInUse(), emergency = if (emergency) true else null, imminentPeril = if (imminent) true else null,
            alert = alert)
        // TS 24.282 §24.2.2.1.1 steps 5-7: an ad hoc group: its request type, criteria or group; §22: the alias called.
        AdhocTarget.of(target)?.let { return it.info(base.copy(requestType = AdhocRequest.mediaRequestType(requestType))) }
        if (AliasTarget.of(target) != null) return base.copy(callToFunctionalAlias = true)
        return base
    }

    /**
     * TS 24.282 §24.2.2.1.1 steps 5 e) ii) C), 6 e) ii) C) and 7 c) iii): "if end-to-end security needs to be established
     * for the MCData adhoc group" communication, <end-to-end-security> "true": when [protect] keyed it.
     */
    private fun secured(c: MediaCommunication, info: McdataInfo): McdataInfo =
        if (c.adhoc && c.securityGroup != null) info.copy(endToEndSecurity = true) else info

    private fun targetParts(c: MediaCommunication, target: String, group: Boolean, info: McdataInfo, media: MsrpMedia): MutableList<Part> {
        val parts = mutableListOf(sdpPart(media), Part(McdataInfo.CONTENT_TYPE, secured(c, info).encode().toByteArray()))
        val adhoc = AdhocTarget.of(target)
        if (adhoc != null) parts += adhoc.resourceLists()
        else if (!group) parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(listOf(AliasTarget.of(target) ?: target)).toByteArray())
        return parts
    }

    /**
     * The INVITE of a communication, its 2xx and the MSRP connection; the communication fails otherwise. [rekeyed]: the
     * offer again after a KMS Redirect Response changed the communication's key. [rejoin]: the MCData session identity to
     * send it to instead of the PSI.
     */
    private suspend fun establish(c: MediaCommunication, parts: List<Part>, headers: List<Pair<String, String>>, offer: MsrpMedia,
                                  rejoin: String? = null, rekeyed: (MsrpMedia) -> MsrpMedia = { it }) =
        // The offer's listening endpoint does not outlive the establishment, whatever its outcome.
        try { establishing(c, parts, headers, offer, rejoin, rekeyed) } finally { listeners.remove(offer.uri.session)?.close() }

    private suspend fun establishing(c: MediaCommunication, parts: List<Part>, headers: List<Pair<String, String>>, offer: MsrpMedia,
                                     rejoin: String?, rekeyed: (MsrpMedia) -> MsrpMedia) {
        var local = offer
        c.localMedia = local
        var parts = parts
        var (response, dialog) = try { invite(c, rejoin, parts, headers) } catch (e: Exception) { if (c.ended) throw releasedMeanwhile(c, null); fail(c, e.message ?: "INVITE failed"); throw SdsError(e.message ?: "INVITE failed") }
        if (c.ended) throw releasedMeanwhile(c, dialog)
        val alias = c.peer?.let(AliasTarget::of)
        if (dialog == null && response.status == 300 && alias != null) {
            // §22 with §9.2.2.2.1: the MCData ID the server selected for the alias is invited, naming the alias called.
            val selected = AliasTarget.selected(response) ?: run { fail(c, "300 without a selected user", "refused"); throw SdsError("300 without a selected user", 300) }
            event("communication ${c.id}: functional alias $alias: inviting $selected")
            c.peer = selected; c.calledAlias = alias
            // §9.2.2.2.1 (300) with §9.2.3.2.1 step 2: the new INVITE "with the clarifications given in this clause": a PCK
            // for the MCData ID the server selected, now that the user is known (TS 33.180 §8.3); never in the clear.
            val protection = peer.protection?.takeIf { it.protectsPayload }
            if (protection != null && c.unprotected) {
                val (key, message) = try { protection.pckFor(selected) } catch (e: org.openmcx.client.security.KeyError) {
                    fail(c, "payload protection: ${e.message}"); throw SdsError("payload protection: ${e.message}")
                }
                c.key = key; c.unprotected = false
                local = rekeyed(if (message != null) local.copy(keyMgmt = message) else local)
                c.localMedia = local
                event("communication ${c.id}: protected for $selected under the PCK %08x".format(key.csbId))
            }
            parts = AliasTarget.redirected(parts, selected, alias).map { if (it.mediaType == "application/sdp") sdpPart(local) else it }
            val again = try { invite(c, null, parts, headers) }
                catch (e: Exception) { if (c.ended) throw releasedMeanwhile(c, null); fail(c, e.message ?: "INVITE failed"); throw SdsError(e.message ?: "INVITE failed") }
            response = again.first; dialog = again.second
            if (c.ended) throw releasedMeanwhile(c, dialog)
        }
        redirected(c, response, local)?.let { (key, message) ->
            c.key = key
            local = rekeyed(local.copy(keyMgmt = message))
            c.localMedia = local
            val again = try { invite(c, null, parts.map { if (it.mediaType == "application/sdp") sdpPart(local) else it }, headers) }
                catch (e: Exception) { if (c.ended) throw releasedMeanwhile(c, null); fail(c, e.message ?: "INVITE failed"); throw SdsError(e.message ?: "INVITE failed") }
            response = again.first; dialog = again.second
            if (c.ended) throw releasedMeanwhile(c, dialog)
        }
        // A PCK the callee did not get is not shared with it (TS 24.282 §9.2.3.2.1 2)): the next request brings one again.
        if (dialog == null && local.keyMgmt != null) c.peer?.let { peer.protection?.forget(it) }
        // §24.2.2.1.1, on the 2xx, step 4: the ad hoc group the server created.
        if (dialog != null && c.adhoc) AdhocTarget.groupOf(response)?.let { c.group = it; event("communication ${c.id}: ad hoc group $it") }
        // Step 3: the security of the preconfigured group the 2xx names; what was prepared must agree with it.
        if (dialog != null && c.adhoc) adhocAnswered(c, AdhocTarget.preconfiguredOf(response))?.let { why ->
            peer.bye(dialog); fail(c, why); throw SdsError(why)
        }
        c.status = response.status
        c.warning = response.headers["Warning"]
        if (dialog == null) { fail(c, failure(response), "refused"); throw SdsError(failure(response), response.status) }
        c.dialog = dialog
        c.sessionIdentity = dialog.remoteTarget
        val sdp = Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == "application/sdp" }
        try {
            val remote = MsrpMedia.parse(sdp?.text ?: throw SdsError("2xx without SDP"))
            connect(c, local, remote)
        } catch (e: Exception) {
            peer.bye(dialog)
            fail(c, e.message ?: "media plane failed")
            throw (e as? SdsError) ?: SdsError(e.message ?: "media plane failed")
        }
    }

    /**
     * TS 24.282 §24.2.2.1.1, on the 2xx, step 3 ("if the <preconfigured-group-id> element received [...], shall use the
     * security related information from the group configuration associated with the received preconfigured group
     * identity"): the group kept for the ad hoc group ([McdataProtection.adhocLearned]); the payload or file is protected
     * before the INVITE, so a 2xx that names another group, or none for a protected one, or one for a clear one, ends the
     * communication with nothing sent ([McdataAdhocSecurity.agreed]). Null when they agree, else why not.
     */
    private suspend fun adhocAnswered(c: MediaCommunication, answered: String?): String? {
        peer.protection?.adhocLearned(c.group, answered)
        if (McdataAdhocSecurity.agreed(c.securityGroup, answered)) return null
        event("communication ${c.id}: ad hoc group security: expected ${c.securityGroup ?: "none"}, answered ${answered ?: "none"}")
        return if (answered == null) "the ad hoc group is not end-to-end protected: no <preconfigured-group-id>"
            else if (c.securityGroup == null) "the ad hoc group is end-to-end protected under $answered: nothing was prepared for it"
            else "the ad hoc group is end-to-end protected under another preconfigured group: $answered"
    }

    /** An initial INVITE of [c] (to [uri], else the PSI), kept as [MediaCommunication.pendingInvite] until its final response. */
    private suspend fun invite(c: MediaCommunication, uri: String?, parts: List<Part>, headers: List<Pair<String, String>>) =
        try { peer.inviteCancellable(uri, parts, headers) { c.pendingInvite = it } } finally { c.pendingInvite = null }

    /**
     * [c] was released by the user while its INVITE was pending (TS 24.282 §24.2.3.1.1 1), [close]): the INVITE was
     * CANCELled; a 2xx that crossed the CANCEL is ACKed (by the invite) and its dialog ended with a BYE (RFC 3261 §15).
     */
    private suspend fun releasedMeanwhile(c: MediaCommunication, dialog: Dialog?): SdsError {
        dialog?.let { runCatching { peer.bye(it) } }
        event("communication ${c.id}: released while being established")
        return SdsError("released while being established")
    }

    /**
     * TS 33.180 §5.2.8.2.5: the new PCK, and its I_MESSAGE, when [response] is a 488 with a KMS Redirect Response to the PCK
     * of a one-to-one offer (TS 24.282 §9.2.3.2.4 3)d), §9.2.4.2.4 3)d)) and an acceptable KMS is found; null otherwise.
     */
    private suspend fun redirected(c: MediaCommunication, response: SipResponse, offer: MsrpMedia): Pair<org.openmcx.client.security.KeyMessage, String>? {
        val protection = peer.protection ?: return null
        val target = c.peer ?: return null
        if (response.status != 488 || offer.keyMgmt == null) return null
        val krr = KmsRedirect.of(response.contentType, response.body) ?: return null
        return try {
            protection.redirectedPck(krr, peer.userId, target)
                .also { event("communication ${c.id}: KMS Redirect Response from ${krr.creator}: receiver KMSs ${krr.receiverList}: a new PCK") }
        } catch (e: org.openmcx.client.security.KeyError) {
            event("communication ${c.id}: KMS Redirect Response from ${krr.creator}: ${e.message}"); null
        }
    }

    private fun fail(c: MediaCommunication, why: String, state: String = "failed") {
        c.error = why; c.state = state
        c.msrp?.close()
        dropListener(c)
        event("communication ${c.id} ${c.kind}: $state: $why")
        changed(c)
    }

    /** [send] on the communication's MSRP session; a SEND refused or unanswered is [sendFailed]. */
    private suspend fun transmit(c: MediaCommunication, what: String, send: suspend (MsrpSession) -> Unit) {
        try { send(c.msrp ?: throw SdsError("no MSRP session")) }
        catch (e: kotlinx.coroutines.CancellationException) { throw e }
        catch (e: Exception) { throw sendFailed(c, what, e) }
    }

    /**
     * The media plane's "not sent successfully" (TS 24.582 §6.1.1.2.1, §6.1.2.5.1, §7.1.2.1: a SEND not answered 200): the
     * user is told, and a communication this client originated released by a BYE with the Reason of TS 24.282 §9.2.3.2.3,
     * §9.2.4.2.3, §10.2.5.2.3 1). In a session this client was invited to the session stays (as the Linux client).
     */
    private suspend fun sendFailed(c: MediaCommunication, what: String, e: Exception): SdsError {
        val why = "$what not sent: ${e.message}"
        if (c.outgoing && !c.ended) {
            fail(c, why)
            if (c.kind != "sds") priorityReleased(c)
            hangUp(c, listOf("Reason" to TRANSMISSION_FAILED))
        } else event("communication ${c.id}: $why")
        return SdsError(why)
    }

    /**
     * The SIP side of the end of a communication: a BYE in its dialog (TS 24.282 §6.2.8.1.17), or over the
     * pre-established session a REFER "BYE" (§9.2.5.4.1.1), the session staying.
     */
    private suspend fun hangUp(c: MediaCommunication, headers: List<Pair<String, String>> = emptyList()) {
        if (c.preEstablished) preSession.leave(c, headers.filter { it.first == "Reason" }) else c.dialog?.let { peer.bye(it, headers) }
    }

    /**
     * Whether a communication with [target] goes over the pre-established session: the REFER of TS 24.282 §9.2.5 names one
     * user or group by its URI, that of §24.2.2.2.1 an ad hoc group's participants ([AdhocTarget.overSession]); a
     * functional alias goes on demand.
     */
    private fun goesOverSession(target: String) = preSession.usable && AdhocTarget.of(target)?.overSession != false && AliasTarget.of(target) == null

    /**
     * TS 24.282 §9.2.5.2.1.1, §9.2.5.3.1.1: the communication within the pre-established session, its offer the
     * session's media (TS 24.582 §12.1) with the PCK of a one-to-one communication; then this client connects to the
     * session's MSRP URI (TS 24.582 §6.1.1.2.1). Returns the MCData-Info of the "establish-success".
     * An ad hoc group's (§24.2.2.2.1): [file] the FD SIGNALLING PAYLOAD of a file, [rejoin] the MCData session identity of the
     * session rejoined (§24.2.5.2.1). [offer]: the media, when protected already.
     */
    private suspend fun establishOverSession(c: MediaCommunication, target: String, group: Boolean, info: McdataInfo, direction: String,
                                             priority: Boolean = false, extraParts: List<Part> = emptyList(),
                                             extraHeaders: List<Pair<String, String>> = emptyList(),
                                             before: McdataPriority.States? = null, emergencyBefore: Boolean? = null,
                                             offer: MsrpMedia? = null, file: Part? = null, rejoin: String? = null): McdataInfo {
        val local = offer ?: protect(c, preSession.media("actpass", direction), target, group)
        c.localMedia = local
        val adhoc = AdhocTarget.of(target)
        val granted = try { if (adhoc != null) preSession.originateAdhoc(c, adhoc, secured(c, info), local, file, rejoin) else preSession.originate(c, target, info, local, extraParts, extraHeaders, priority) }
            catch (e: SdsError) {
                // A communication the user left meanwhile has had its release (§6.2.8.1.17, §6.2.8.1.18) already.
                if (c.ended) throw e
                if (priority && e.status != null) {
                    // TS 24.282 §9.2.5.3.1.1 1) -> §6.2.8.1.5 (group), §9.2.5.2.1.1 1) -> §6.2.8.3.5 (one-to-one).
                    this.priority.answered(e.status, null)
                } else if (priority) {
                    // §9.2.5.2.1.1 2)i): "establish-fail" (or no outcome): the states as they were before the request.
                    before?.let { this.priority.restore(it, request = true, emergencyBefore) }
                }
                fail(c, e.message ?: "refused", if (e.status != null) "refused" else "failed"); throw e
            }
        // §24.2.2.2.1 with §24.2.2.1.1 (2xx step 3): the 2xx names the ad hoc group's preconfigured group.
        if (adhoc != null) adhocAnswered(c, granted.preconfiguredGroup)?.let { why -> fail(c, why); preSession.leave(c); throw SdsError(why) }
        try {
            connect(c, local.copy(keyMgmt = null), preSession.remote ?: throw SdsError("no MSRP media for the session"), preSession.listening, keep = true)
        } catch (e: Exception) {
            fail(c, e.message ?: "media plane failed")
            preSession.leave(c)
            throw (e as? SdsError) ?: SdsError(e.message ?: "media plane failed")
        }
        return granted
    }

    /**
     * TS 24.282 §9.2.3.2.3 with TS 24.582 §6.1.1.2: a standalone SDS whose payload goes over the media plane: the INVITE
     * ("a=sendonly", "actpass", §9.2.3.2.1), the MSRP connection, one SEND with the SDS SIGNALLING PAYLOAD and DATA
     * PAYLOAD (§6.1.1.2.4), then on its 200 the BYE with Reason "SIP;cause=200;text=\"transmission succeeded\"".
     */
    suspend fun sendStandalone(to: String, text: String, group: Boolean, disposition: DispositionRequest? = null,
                               conversationId: UUID = UUID.randomUUID(), inReplyTo: UUID? = null, checked: Boolean = false,
                               payloadType: Int = PayloadType.TEXT, applicationId: Int? = null, extendedApplicationId: ExtendedApplicationId? = null): SentSds {
        val target = sds.adhocTarget(to)
        // TS 24.282 §9.2.3.2.3 with §11.1: the group document's rules (checked already when the SDS service chose the plane).
        requireAdhoc(target)
        if (!checked) peer.transmission("sds", target, group, text.toByteArray(Charsets.UTF_8).size.toLong(), mediaPlane = true)
        val c = outgoing("sds", target, group, conversationId)
        add(c)
        val info = requestInfo(if (group) "group-sds" else "one-to-one-sds", target, group)
        // TS 24.282 §24.2.2.2.1 for an ad hoc group.
        event("communication ${c.id}: standalone SDS of ${text.length} characters to $target over the media plane")
        // TS 24.282 §9.2.5.2.1.1 and §9.2.5.3.1.1: within the pre-established session when there is one to use.
        if (goesOverSession(target)) establishOverSession(c, target, group, info, "sendonly")
        else { val local = protect(c, localMedia("sendonly"), target, group); establish(c, targetParts(c, target, group, info, local), headers("sds"), local) }
        // TS 24.282 §6.2.2.1 5), 7), TS 24.582 §6.1.1.2.2 1.e, 1.f: as on the signalling plane.
        val signalling = SdsSignalling(clock(), conversationId, UUID.randomUUID(), inReplyTo, applicationId, disposition, extendedApplicationId)
        c.messageId = signalling.messageId
        val bodies = try {
            peer.sealMsrp(listOf(Part(McdataService.SIGNALLING, signalling.encode()),
                Part(McdataService.PAYLOAD, payload(c, DataPayload(listOf(Payload(payloadType, text.toByteArray(Charsets.UTF_8)))).encode()))))
        } catch (e: Exception) { throw sendFailed(c, "SDS", e) }
        transmit(c, "SDS") { it.sendParts(bodies) }
        c.state = "delivered"; changed(c)
        c.msrp?.close()
        hangUp(c, listOf("Reason" to "SIP;cause=200;text=\"transmission succeeded\""))
        event("communication ${c.id}: SDS ${signalling.messageId} sent, session released")
        return SentSds(signalling.messageId, conversationId, target, group, text, disposition, c.status ?: 200, dppkId = c.key?.csbId, inReplyTo = inReplyTo,
            plane = if (c.preEstablished) "pre-established" else "media", keyGroup = c.securityGroup.takeIf { c.adhoc }).also { sds.recordSent(it) }
    }

    /**
     * TS 24.282 §9.2.4.2.3: an SDS session, one-to-one or group, "a=sendrecv"; [priority] "emergency" (§6.2.8.3.2
     * one-to-one, §6.2.8.1.1 group, either with an emergency alert when [alert]) or "imminent" (§6.2.8.1.9, group only).
     */
    suspend fun openSession(target: String, group: Boolean, priority: String = "normal", alert: Boolean = false): MediaCommunication =
        openSession(sds.adhocTarget(target), group, priority, alert, null)

    /** The ad hoc group session last taken part in, its own or one invited to ([rejoinAdhoc]). */
    @Volatile var lastAdhoc: MediaCommunication? = null
        private set

    /**
     * TS 24.282 §24.2.5.1.1: rejoin the ad hoc group session left: the INVITE of §24.2.2.1.1 to its MCData session identity,
     * naming its ad hoc group; §24.2.5.2.1: one that went over the pre-established session by a REFER within it.
     */
    suspend fun rejoinAdhoc(): MediaCommunication {
        val last = lastAdhoc ?: throw SdsError("no ad hoc group session to rejoin")
        val group = last.group?.takeIf { ':' in it.substringBefore(' ') } ?: throw SdsError("the ad hoc group of the session is not known")
        if (!last.ended) throw SdsError("still in the ad hoc group session")
        return openSession(AdhocTarget.PREFIX + AdhocTarget(group = group).spec(), false, "normal", false, last)
    }

    private suspend fun openSession(target: String, group: Boolean, priority: String, alert: Boolean, rejoin: MediaCommunication?): MediaCommunication {
        val emergency = priority == "emergency"; val imminent = priority == "imminent"
        val adhoc = AdhocTarget.of(target) != null
        if (priority != "normal" && adhoc) throw SdsError("ad hoc group emergency and imminent peril communications are not implemented")
        if (imminent && !group) throw SdsError("imminent peril applies to group communications")
        requireAdhoc(target)
        if (alert && !emergency) throw SdsError("an emergency alert goes with an emergency communication")
        // TS 24.282 §9.2.4.2.3 8)a), a1) with §11.1: the group document allows SDS sessions on the group.
        if (group) peer.transmission("sds", target, true, 0, mediaPlane = true, session = true)
        authorisePriority(target, group, emergency, imminent)
        val alertInd = if (emergency) alertIndication(target, group, alert) else null
        val c = outgoing("session", target, group)
        c.emergency = emergency; c.imminentPeril = imminent
        add(c)
        val info = requestInfo(if (group) "group-sds-session" else "one-to-one-sds-session", target, group, emergency, imminent,
            alert = alertInd)
        event("communication ${c.id}: SDS session with $target${if (priority != "normal") " ($priority)" else ""}")
        // TS 24.282 §6.2.8.1.2, §6.2.8.1.12, §6.2.8.3.3: the request's own priority, or on a group in an in-progress
        // state that state's (§9.2.4.2.3 8)e)-f), §9.2.5.3.1.1 3B), 3D)).
        val level = this.priority.level(group, adhoc, target, emergency, imminent)
        // TS 24.282 §6.2.8.1.1 3)b): the location of an emergency alert goes with the request.
        val location = alertLocationPart(c, alertInd)
        val before = this.priority.states
        val emergencyBefore = this.priority.emergencyState
        // TS 24.282 §6.2.8.3.2, §6.2.8.1.1, §6.2.8.1.9: the states the request moves.
        this.priority.requested(group, target, emergency, imminent, alertInd == true)
        if (if (rejoin != null) rejoin.preEstablished && preSession.usable else goesOverSession(target)) {
            // TS 24.282 §9.2.5.2.1.1 1a), §9.2.5.3.1.1 3A)-3D): within the pre-established session, a priority one too;
            // the Resource-Priority for a group (§6.2.8.1.2, §6.2.8.1.12), the alert's location in the REFER's body.
            val rp = if (group) level?.let { l -> peer.resourcePriority(l)?.let { listOf("Resource-Priority" to it) } } ?: emptyList() else emptyList()
            val granted = establishOverSession(c, target, group, info, "sendrecv", priority = emergency || imminent,
                extraParts = listOfNotNull(location), extraHeaders = rp, before = before,
                emergencyBefore = emergencyBefore, rejoin = rejoin?.sessionIdentity)
            granted(c, group, granted)
        } else {
            val local = protect(c, localMedia("sendrecv"), target, group)
            val parts = targetParts(c, target, group, info, local)
            location?.let { parts += it }
            try { establish(c, parts, headers("sds", level), local, rejoin?.sessionIdentity) }
            catch (e: SdsError) { if ((emergency || imminent) && c.state != "released") this.priority.answered(e.status ?: 500, null); throw e }
            // TS 24.282 §6.2.8.3.4, §6.2.8.1.4: the 2xx grants the request (an imminent peril one waits for the SIP INFO
            // of §6.2.8.1.13 when warned 149).
            if (emergency || imminent) settle(c, group, this.priority.answered(c.status ?: 200, c.warning))
        }
        // A plain session on a group in an in-progress state takes part at that state's level (§6.2.8.1.2, §6.2.8.1.12).
        if (group && !emergency && !imminent && level != null) settle(c, true, this.priority.states)
        if (c.adhoc) lastAdhoc = c
        c.advance("connecting", "open"); changed(c)
        return c
    }

    /** The communication's flags from the priority states (the group's in-progress states, or MDEPC for one-to-one). */
    private fun settle(c: MediaCommunication, group: Boolean, s: McdataPriority.States) {
        if (group) { c.emergency = s.mdeg == 2 && (s.group == null || s.group == c.group); c.imminentPeril = s.mdig == 2 && !c.emergency }
        else c.emergency = s.mdepc == 3
        event("communication ${c.id}: priority ${s.names()}")
    }

    /**
     * The grant in the re-INVITE "establish-success" (TS 24.282 §9.2.5.3.1.1 0)a) -> §6.2.8.1.16 for a group, §9.2.5.2.1.1
     * 3)a) for a one-to-one one; [McdataPriority.preGranted]); a communication without priority leaves the states.
     */
    private fun granted(c: MediaCommunication, group: Boolean, info: McdataInfo) {
        if (!c.emergency && !c.imminentPeril) return
        val s = priority.preGranted(group, info.emergency, info.imminentPeril, info.alert)
        settle(c, group, s)
        event("communication ${c.id}: granted over the pre-established session: emergency ${c.emergency}, imminent peril ${c.imminentPeril}")
    }

    /**
     * TS 24.582 §6.1.2.4: an SDS message in the open session; any participant may send, so the Sender IE names this user.
     * [ids]: another conversation than the session's, the message replied to, the application (TS 24.282 §6.2.2.1 3)-7)).
     */
    suspend fun sessionSend(text: String, disposition: DispositionRequest? = null, c: MediaCommunication? = session,
                            ids: MessageIds = MessageIds()): SentSds {
        val s = c?.takeIf { it.open } ?: throw SdsError("no SDS session is open")
        val signalling = SdsSignalling(clock(), ids.conversationId ?: s.conversationId, UUID.randomUUID(), ids.inReplyTo, ids.applicationId,
            disposition, ids.extendedApplicationId, sender = peer.userId)
        val bodies = peer.sealMsrp(listOf(Part(McdataService.SIGNALLING, signalling.encode()),
            Part(McdataService.PAYLOAD, payload(s, DataPayload(listOf(Payload.text(text))).encode()))))
        transmit(s, "SDS") { it.sendParts(bodies) }
        s.messages += "out: $text"
        changed(s)
        event("communication ${s.id}: session SDS ${signalling.messageId} sent")
        val target = s.group ?: s.peer ?: ""
        return SentSds(signalling.messageId, signalling.conversationId, target, s.group != null, text, disposition, 200, dppkId = s.key?.csbId,
            inReplyTo = ids.inReplyTo,
            plane = if (s.preEstablished) "pre-established-session" else "session", keyGroup = s.securityGroup.takeIf { s.adhoc }).also { sds.recordSent(it) }
    }

    /** TS 24.582 §6.1.2.5.3: an SDS NOTIFICATION in the session, a SEND of the signalling body alone. */
    private suspend fun sendNotification(c: MediaCommunication, notification: SdsNotification): Boolean {
        if (!c.open) return false
        val body = peer.sealMsrp(listOf(Part(McdataService.SIGNALLING, notification.encode())))[0].content
        transmit(c, "notification") { it.send(McdataService.SIGNALLING, body) }
        return true
    }

    /**
     * TS 24.282 §6.2.8.1.17: release the communication with a BYE; [reason] e.g. for an ad hoc release. By default the
     * open SDS session, else the one being established ([establishing]): with its INVITE pending, "if the session is in
     * the process of being established, shall send a SIP CANCEL request" (§24.2.3.1.1 1), RFC 3261 §9.1), as the Linux
     * client; over the pre-established session the REFER "BYE" (§9.2.5.4.1.1), also before the "establish-success".
     */
    suspend fun close(c: MediaCommunication? = session ?: establishing, reason: String? = null) {
        val s = c ?: throw SdsError("no media plane communication is open")
        val pending = s.pendingInvite.takeIf { !s.preEstablished && s.dialog == null }
        s.state = "released"; changed(s)
        s.msrp?.close()
        dropListener(s)
        priorityReleased(s)
        if (pending != null) {
            peer.cancel(pending)
            event("communication ${s.id}: released while being established: CANCEL")
            return
        }
        hangUp(s, listOfNotNull(reason?.let { r -> "Reason" to r }))
        event("communication ${s.id}: released")
    }

    /**
     * A re-INVITE in the session changes its priority: TS 24.282 §6.2.8.3.2 / §6.2.8.4.3 (one-to-one emergency and its
     * cancel), §6.2.8.1.1 / §6.2.8.1.3 (group emergency), §6.2.8.1.9 / §6.2.8.1.11 (group imminent peril). The offer is
     * the media as established (this client the active endpoint, RFC 4145). [alert]: an upgrade to an emergency with an
     * emergency alert (§6.2.7.1 3)a), §6.2.8.4.4); [cancelAlert]: the alert cancelled together with the emergency, this
     * user's (§6.2.8.1.3, §6.2.8.3.6) or the other user's who originated it (§6.2.8.1.14, §6.2.8.3.8).
     */
    suspend fun setPriority(emergency: Boolean, enable: Boolean, c: MediaCommunication? = session, cancelAlert: Boolean = false,
                            alert: Boolean = false): MediaCommunication {
        val s = c?.takeIf { it.open } ?: throw SdsError("no SDS session is open")
        val group = s.group != null
        if (s.adhoc) throw SdsError("ad hoc group emergency and imminent peril communications are not implemented")
        if (!emergency && !group) throw SdsError("imminent peril applies to group communications")
        // TS 24.282 §6.2.7.1, §6.2.8.4.4: an upgrade is authorised as a new request; §6.2.7.3 1) -> §6.2.8.1.10 and §6.2.8.4.3
        // 1) -> §6.2.8.3.1.2: the cancellations (a group emergency's, §6.2.8.1.7, is left to the server).
        val target = s.group ?: s.peer ?: ""
        if (enable) authorisePriority(target, group, emergency, !emergency)
        else if (!emergency) require("imminent peril cancellation", McdataAuthorisation.imminentPerilCancel(peer.profile))
        else if (!group) require("emergency one-to-one communication cancellation", McdataAuthorisation.privateCancel(peer.profile))
        if (!group && enable == s.emergency)
            throw SdsError(if (enable) "the session is already an emergency communication" else "the session is not an emergency communication")
        val alertInd = if (emergency && enable) alertIndication(target, group, alert) else null
        val location = alertLocationPart(s, alertInd)
        // §6.2.8.1.3, §6.2.8.3.6 3), §6.2.8.1.14 3), §6.2.8.3.8 3): an alert whose cancellation is not authorised (§6.2.8.1.6,
        // §6.2.8.3.1.3) is not cancelled; the user is told.
        val refused = if (cancelAlert && emergency && !enable) McdataAuthorisation.alertCancel(peer.profile) else null
        if (refused != null) unauthorised("emergency alert cancellation", refused)
        // §6.2.8.1.1 / §6.2.8.1.3 / §6.2.7.2 3) / §6.2.8.1.9 / §6.2.8.1.11: the group's states checked and moved; §6.2.8.4.4 ->
        // §6.2.8.3.2, §6.2.8.4.3 -> §6.2.8.3.6, §6.2.8.3.8.
        val change = if (group) priority.groupChange(emergency, enable, cancelAlert, alertInd, refused == null, target)
            else priority.privateChange(enable, cancelAlert, alertInd, refused == null)
        val info = McdataInfo(requestType = if (group) "group-sds-session" else "one-to-one-sds-session", requestUri = s.group,
            clientId = peer.clientId, emergency = if (emergency) enable else null, imminentPeril = if (!emergency) enable else null,
            alert = change.alert, originatedBy = change.originatedBy)
        // §6.2.8.4.3 5), §6.2.8.4.4 4) (NOTE): within the pre-established session the offer is the session's media as negotiated.
        val local = if (s.preEstablished) preSession.media("actpass") else established(s)
        // §6.2.8.1.2, §6.2.8.1.12: the priority asked for, a group cancellation the normal one; §6.2.8.3.3: a one-to-one
        // communication carries the emergency one while its condition is requested or granted (as the Linux client).
        val level = if (!group) "emergency" else if (!enable) "normal" else if (emergency) "emergency" else "imminent_peril"
        val headers = buildList {
            add("Contact" to peer.contact("sds"))
            peer.resourcePriority(level)?.let { add("Resource-Priority" to it) }
        }
        val response = try {
            peer.reinvite(s.dialog ?: throw SdsError("no dialog"), 
                listOfNotNull(sdpPart(local), Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray()), location), headers)
        } catch (e: Exception) {
            priority.changeAnswered(change, 500, null, null)
            throw (e as? SdsError) ?: SdsError("priority change: ${e.message}")
        }
        s.status = response.status; s.warning = response.headers["Warning"]
        val body = Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }
            ?.let { runCatching { McdataInfo.parse(it.text) }.getOrNull() }
        val states = priority.changeAnswered(change, response.status, s.warning, body)
        if (!response.isSuccess) { changed(s); throw SdsError("priority change: ${failure(response)}", response.status) }
        if (group) settle(s, true, states) else s.emergency = enable
        // The cancelled group alert leaves the alerts shown (one warned 149 waits for the SIP INFO).
        if (s.group != null && !enable && change.alert == false && (change.originatedBy != null || states.mdea == 1))
            onAlertCancelled?.invoke(s.group!!, change.originatedBy ?: peer.userId, peer.userId)
        changed(s)
        event("communication ${s.id}: ${if (emergency) "emergency" else "imminent peril"} ${if (enable) "on" else "off"}")
        return s
    }

    // Terminating (TS 24.282 §9.2.3.2.4, §9.2.4.2.4, §10.2.5.2.4).

    override suspend fun handle(tx: ServerTransaction): Boolean = handle(object : MediaInvite {
        override val request get() = tx.request
        override val localTag get() = tx.localTag
        override val cancelled get() = tx.cancelled
        override suspend fun respond(status: Int, body: ByteArray, contentType: String?, extra: List<Pair<String, String>>) {
            tx.respond(status, body = body, contentType = contentType, extra = extra)
        }
    })

    private fun ours(request: SipRequest) = _communications.value.lastOrNull { it.dialog?.callId == request.callId }

    suspend fun handle(tx: MediaInvite): Boolean {
        val request = tx.request
        // TS 24.282 §9.2.5, §18.3.3.1.2, §18.3.4.1.2: the requests in the pre-established session's dialog.
        if (preSession.handle(tx)) return true
        val existing = ours(request)
        when (request.method) {
            "BYE" -> {
                val c = existing ?: return false
                tx.respond(200)
                c.release = c.release ?: request.headers["Reason"]
                released(c, "released by the server")
                return true
            }
            "INFO" -> {
                val c = existing ?: return false
                // TS 24.282 §6.2.8.1.13, §6.2.8.3.7: the package that corrects the priority of the communication.
                if (request.headers["Info-Package"]?.trim()?.lowercase() in INFO_PACKAGES) { priorityInfo(c, tx); return true }
                info(c, tx); return true
            }
            "INVITE" -> {}
            else -> return false
        }
        if (existing != null) { reinvited(existing, tx); return true }
        if (request.to.tag != null) return false
        val service = request.headers["P-Asserted-Service"]?.trim()
        val fd = service == Icsi.MCDATA_FD
        if (service != Icsi.MCDATA_SDS && !fd) return false
        val parts = runCatching { Multipart.parse(request.contentType, request.body) }.getOrElse { tx.respond(400); return true }
        val sdp = parts.firstOrNull { it.mediaType == "application/sdp" }?.text
        val info = parts.firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }?.let { runCatching { McdataInfo.parse(it.text) }.getOrNull() }
        if (sdp == null || info == null) { tx.respond(488); return true }
        // IP connectivity has its own media (TS 24.282 §20.2.2), not MSRP: not this service's.
        val offer = try { MsrpMedia.parse(sdp) } catch (e: McdataCodecError) { tx.respond(488); event("offer refused: ${e.message}"); return true }
        if (info.callingUserId.isNullOrEmpty()) { tx.respond(403); return true }
        // TS 24.282 §24.4.2.1.1 step 10: an ad hoc group request type covers a standalone SDS and a session, which the
        // offer tells apart ("a=sendrecv" for a session).
        val adhoc = info.requestType?.startsWith("adhoc-") == true
        val session = info.requestType?.endsWith("-sds-session") == true && (!adhoc || offer.direction == "sendrecv")
        val kind = if (fd) "fd" else if (session) "session" else "sds"
        val c = MediaCommunication(ids.incrementAndGet(), kind, false, info.callingUserId, info.callingGroupId)
        c.adhoc = adhoc
        if (adhoc) adhocInvited(c, info)
        c.senderAlias = info.functionalAlias
        c.calledAlias = info.calledFunctionalAlias
        c.emergency = info.emergency == true
        c.imminentPeril = info.imminentPeril == true
        c.offeredSdp = sdp
        // TS 24.282 §9.2.4.2.4 steps 4A, 4B and §10.2.5.2.4 5A)-5C): the in-progress states the invitation carries,
        // restored if it is cancelled before it is answered (§6.2.8.4.1 2)).
        c.priorityBefore = priority.states
        priorityReceived(c, info)
        // TS 24.282 §9.2.3.2.4 step 3: the PCK of a one-to-one communication; 488 with warning 136 when it fails.
        var pck: org.openmcx.client.security.KeyMessage? = null
        offer.keyMgmt?.let { key ->
            if (info.callingGroupId != null) { tx.respond(488); return true }
            try {
                pck = (peer.protection ?: throw org.openmcx.client.security.KeyError("MCData key management client unavailable"))
                    .acceptPck(key, info.callingUserId)
            } catch (e: Exception) {
                peer.protection?.failures?.incrementAndGet()
                event("PCK from ${info.callingUserId} refused: ${e.message}")
                tx.respond(488, extra = listOf("Warning" to McdataProtection.WARNING_136)); return true
            }
        }
        selectKey(c, pck)
        if (fd) { if (!fileOffer(c, tx, parts, offer)) return true } else add(c)
        answer(c, tx, offer)
        return true
    }

    /**
     * TS 24.282 §9.2.5.2.1.2 and §9.2.5.3.1.2: a communication offered over the pre-established session by the
     * participating function's re-INVITE "establish-request": 2) the procedures of §9.2.3.2.4 (standalone) or §9.2.4.2.4
     * (session), the answer the session's media as an answer (TS 24.282 §18.3.1.2: "active", this client connects to the
     * session's MSRP URI, TS 24.582 §12.1). Null when it was refused (answered already).
     */
    private suspend fun offeredOverSession(tx: MediaInvite, parts: List<Part>, info: McdataInfo, sdp: String, pre: McdataPreSession): MediaCommunication? {
        val offer = try { MsrpMedia.parse(sdp) } catch (e: McdataCodecError) { tx.respond(488); return null }
        if (info.callingUserId.isNullOrEmpty()) { tx.respond(403); return null }
        val kind = if (info.requestType?.endsWith("-sds-session") == true) "session" else "sds"
        val c = MediaCommunication(ids.incrementAndGet(), kind, false, info.callingUserId, info.callingGroupId)
        c.emergency = info.emergency == true
        c.imminentPeril = info.imminentPeril == true
        c.offeredSdp = sdp
        c.preEstablished = true
        c.adhoc = info.requestType?.startsWith("adhoc-") == true
        if (c.adhoc) adhocInvited(c, info)
        priorityReceived(c, info)
        var pck: org.openmcx.client.security.KeyMessage? = null
        offer.keyMgmt?.let { key ->
            try {
                pck = (peer.protection ?: throw org.openmcx.client.security.KeyError("MCData key management client unavailable"))
                    .acceptPck(key, info.callingUserId)
            } catch (e: Exception) {
                peer.protection?.failures?.incrementAndGet()
                event("PCK from ${info.callingUserId} refused: ${e.message}")
                tx.respond(488, extra = listOf("Warning" to McdataProtection.WARNING_136)); return null
            }
        }
        selectKey(c, pck)
        add(c)
        answer(c, tx, offer, pre)
        return c
    }

    /**
     * TS 24.282 §24.2.2.1.2 step 6: "if the <preconfigured-group-id> element received [...], shall use the security related
     * information from the group configuration associated with the received preconfigured group identity": the GMK of
     * that group (TS 33.180 §8.4), fetched when not held, and the group kept for the ad hoc group; without the element the
     * ad hoc group is in the clear.
     */
    private suspend fun adhocInvited(c: MediaCommunication, info: McdataInfo) {
        val protection = peer.protection ?: return
        c.securityGroup = protection.adhocLearned(info.callingGroupId, info.preconfiguredGroup)
        val keyGroup = c.securityGroup ?: return
        if (protection.protectsPayload) runCatching { protection.adhocGmk(keyGroup) }
            .onFailure { event("communication ${c.id}: no GMK of $keyGroup for the ad hoc group ${info.callingGroupId}: ${it.message}") }
    }

    /**
     * The priority an invitation brings: a group in an in-progress state (TS 24.282 §9.2.4.2.4 steps 4A, 4B), the other
     * party's emergency in a one-to-one communication (§6.2.8.4.2, §10.2.5.2.4 5C)b): MDEPP 2).
     */
    private fun priorityReceived(c: MediaCommunication, info: McdataInfo) {
        if (c.group != null) { if (info.emergency != null || info.imminentPeril != null) priority.groupReceived(info, peer.userId) }
        else if (info.emergency == true) priority.privateReceived(true, info.alert, info.callingUserId)
    }

    /**
     * TS 24.282 §6.2.8.4.2 (one-to-one) and §6.2.7.4 / §9.2.4.2.4 4A), 4B) (group): the participating function's
     * re-INVITE in the communication's dialog (or within the pre-established session) changes its priority. Returns the
     * Contact of the 200 (OK): for a group §6.2.7.4 7)-8), the g.3gpp.mcdata media feature tag and the MCData ICSI.
     */
    private fun priorityFromServer(c: MediaCommunication, info: McdataInfo): String {
        if (c.group != null) {
            val s = priority.groupReceived(info.copy(callingGroupId = info.callingGroupId ?: c.group), peer.userId)
            info.emergency?.let { c.emergency = it && s.mdeg == 2 }
            info.imminentPeril?.let { c.imminentPeril = it }
            if (info.emergency == true) c.imminentPeril = false
        } else {
            // §6.2.8.4.2 1), 2): <emergency-ind> "true" or "false"; without one the priority stays as it is.
            info.emergency?.let { priority.privateReceived(it, info.alert, info.callingUserId, info.originatedBy, peer.userId); c.emergency = it }
        }
        // §6.2.7.4 3)b)ii), §6.2.8.4.2 2)a)ii), iii): the user told that the alert is cancelled, and whose it is.
        val originator = info.originatedBy ?: info.callingUserId
        if (info.emergency == false && originator != null && (info.alert == false || info.originatedBy != null)) {
            event("communication ${c.id}: emergency alert of $originator cancelled" + (info.callingUserId?.let { " by $it" } ?: ""))
            c.group?.let { onAlertCancelled?.invoke(it, originator, info.callingUserId) }
            listener?.alertCancelled(c, originator, info.callingUserId)
        }
        event("communication ${c.id}: priority from the server: emergency ${c.emergency}, imminent peril ${c.imminentPeril}, ${priority.states.names()}")
        changed(c)
        return if (c.group != null) "<${peer.contactUri()}>;+g.3gpp.mcdata;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCDATA)}\"" else peer.contact("sds")
    }

    /** TS 24.282 §6.2.8.1.13: the SIP INFO with the g.3gpp.mcdata-info package: 1) 200 (OK); 2)-4) the states corrected. */
    private suspend fun priorityInfo(c: MediaCommunication, tx: MediaInvite) {
        val parts = runCatching { Multipart.parse(tx.request.contentType, tx.request.body) }.getOrDefault(emptyList())
        val info = parts.firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }?.let { runCatching { McdataInfo.parse(it.text) }.getOrNull() }
        tx.respond(200)
        if (info == null) return
        val s = priority.info(info, c.group != null)
        if (c.group != null) settle(c, true, s)
        changed(c)
        event("communication ${c.id}: priority corrected by SIP INFO: ${s.names()}")
    }

    /**
     * TS 24.282 §9.2.3.2.2, §9.2.4.2.2, §10.2.5.2.2: the answer, "TCP/TLS/MSRP" when the offer is (1)b)), a=setup by
     * RFC 6135 (1)g)): "active" (port 9: this endpoint does not accept) to "actpass" or "passive", "passive" with this
     * client's listening endpoint to "active" (TS 24.582 §6.1.1.3.1 2.); "a=sendrecv" for a session else "a=recvonly";
     * then the connection to or from the offered stream; the 200 (OK) has "timer" in Require and the service's feature
     * tag and ICSI in Contact (§9.2.3.2.4 steps 5, 7, 8).
     */
    private suspend fun answer(c: MediaCommunication, tx: MediaInvite, offer: MsrpMedia, pre: McdataPreSession? = null) {
        val file = c.file
        val direction = if (c.kind == "session") "sendrecv" else "recvonly"
        val setup = if (offer.setup == "active") "passive" else "active"
        val listening = if (setup == "passive") pre?.listening ?: (if (pre == null) listen(offer.secure) else null) else null
        if (setup == "passive" && listening == null) {
            tx.respond(488); fail(c, "offer with a=setup:active refused: no MSRP listening endpoint", "refused"); return
        }
        val keep = pre != null
        var local = try {
            pre?.media(setup, direction) ?: localMedia(direction, setup = setup,
                acceptTypes = if (file != null) listOf(McdataService.SIGNALLING) else listOf(McdataService.SIGNALLING, McdataService.PAYLOAD),
                secure = offer.secure, listening = listening)
        } catch (e: Exception) { if (!keep) listening?.close(); throw e }
        if (file != null) local = local.copy(fileSelector = offer.fileSelector, fileTransferId = offer.fileTransferId)
        c.localMedia = local
        val request = tx.request
        c.dialog = pre?.dialog ?: Dialog.fromRequest(request, tx.localTag)
        // TS 24.282 §24.2.5: an ad hoc group session this user may rejoin once it left it.
        if (c.adhoc && c.kind == "session" && pre == null) { c.sessionIdentity = c.dialog?.remoteTarget; lastAdhoc = c }
        val expires = request.headers["Session-Expires"]?.substringBefore(';')?.trim()
        if (!keep) listening?.let { l -> scope.launch { kotlinx.coroutines.delay(LISTEN_LIMIT_MS); l.close() } }
        tx.respond(200, local.encode(clock()).toByteArray(), "application/sdp", listOfNotNull(
            "Contact" to peer.contact(if (file != null) "fd" else "sds"), "Require" to "timer", "Supported" to "timer",
            // Within the pre-established session the session's own timer goes on as the request has it (RFC 4028 §9).
            if (pre != null) request.headers["Session-Expires"]?.let { "Session-Expires" to it } else expires?.let { "Session-Expires" to "$it;refresher=uas" }))
        c.state = "connecting"; changed(c)
        event("communication ${c.id}: ${c.kind} from ${c.peer}${c.group?.let { " on $it" } ?: ""} answered")
        scope.launch {
            try {
                connect(c, local, offer, listening, keep)
                // The message or file may have come, or the communication ended, before this coroutine goes on.
                if (c.advance("connecting", if (c.kind == "session") "open" else "receiving")) changed(c)
                else if (c.state == "released" || c.state == "failed") c.msrp?.close()
            } catch (e: Exception) {
                fail(c, "MSRP connection: ${e.message}")
                hangUp(c)
            }
        }
    }

    /** TS 24.282 §6.2.8.4.2 and §9.2.4.2.4 steps 4A, 4B: the server's re-INVITE changes the session's priority. */
    private suspend fun reinvited(c: MediaCommunication, tx: MediaInvite) {
        val parts = runCatching { Multipart.parse(tx.request.contentType, tx.request.body) }.getOrDefault(emptyList())
        val info = parts.firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }?.let { runCatching { McdataInfo.parse(it.text) }.getOrNull() }
        val contact = if (info != null) priorityFromServer(c, info) else peer.contact("sds")
        // §6.2.7.4 9), §6.2.8.4.2 4): an SDP answer with the media as established.
        val local = established(c)
        tx.respond(200, local.encode(clock()).toByteArray(), "application/sdp", listOf("Contact" to contact))
    }

    /**
     * TS 24.282 §6.2.8.1.17, §6.2.8.1.18: the priority states on the release of a communication (granted, or still being
     * established), once no other communication of the media plane is open ([McdataPriority.released]).
     */
    private fun priorityReleased(c: MediaCommunication) {
        if (_communications.value.any { it !== c && !it.ended && it.kind != "sds" }) return
        val s = priority.released()
        event("communication ${c.id}: released, priority ${s.names()}")
    }

    private fun released(c: MediaCommunication, why: String) {
        if (c.ended) return
        priorityReleased(c)
        c.state = if (c.kind == "fd" && !c.outgoing && c.filePath != null) "received" else "released"
        c.msrp?.close()
        dropListener(c)
        event("communication ${c.id}: $why")
        changed(c)
    }

    /** TS 24.582 §6.1.1.3.2, §6.1.2.6: the MCData bodies of a received SEND, as a message of the signalling plane. */
    private suspend fun received(c: MediaCommunication, contentType: String, body: ByteArray) {
        if (contentType.substringBefore(';').trim() == FILE) return fileReceived(c, body)
        val received = if (contentType.startsWith("multipart/")) Multipart.parse(contentType, body) else listOf(Part(contentType, body))
        // TS 24.282 §6.6.3.2: signalling from the server under the CSK is opened first; a refused SEND is dropped.
        val parts = try { peer.openMsrp(received) } catch (e: Exception) { event("communication ${c.id}: signalling refused: ${e.message}"); return }
        val signalling = parts.firstOrNull { it.mediaType == McdataService.SIGNALLING } ?: run { event("communication ${c.id}: SEND without signalling"); return }
        when (MessageType.of(signalling.content)) {
            MessageType.SDS_NOTIFICATION -> {
                val notification = SdsNotification.decode(signalling.content)
                sds.notification(McdataInfo(callingUserId = notification.sender ?: c.peer, callingGroupId = c.group), notification)
            }
            MessageType.SDS_SIGNALLING_PAYLOAD -> {
                val decoded = SdsSignalling.decode(signalling.content)
                // TS 24.282 §6.2.2.1 2): what this user sends in a session it was invited to goes on in its conversation.
                if (!c.outgoing && !c.conversationKnown) { c.conversationId = decoded.conversationId; c.conversationKnown = true }
                // Any participant of a session may send: the Sender IE names them.
                val info = McdataInfo(callingUserId = decoded.sender ?: c.peer, callingGroupId = c.group,
                    functionalAlias = c.senderAlias, calledFunctionalAlias = c.calledAlias)
                val payload = parts.firstOrNull { it.mediaType == McdataService.PAYLOAD }?.content ?: ByteArray(0)
                // §24.2.2.1.2 step 6: on a protected ad hoc group the GMK of its preconfigured group, and nothing in the clear.
                val keyGroup = c.securityGroup?.takeIf { c.adhoc }
                val opened = sds.openPayload(emptyList(), info, payload, keyGroup)
                if (opened.data == null) { event("communication ${c.id}: payload refused"); return }
                val data = DataPayload.decode(opened.data)
                // TS 24.282 §9.2.1.2 7)b), 8)b): a message for an application is not shown.
                if (decoded.applicationId == null && decoded.extendedApplicationId == null) c.messages += "in ${info.callingUserId}: " + data.payloads.filter { it.type == PayloadType.TEXT }.joinToString("\n") { it.text }
                changed(c)
                sds.received(info, decoded, data, opened.dppkId, opened.authenticated, plane = if (c.kind == "session") "session" else "media",
                    inBand = if (c.kind == "session") { n -> sendNotification(c, n) } else null, keyGroup = keyGroup)
            }
            else -> event("communication ${c.id}: ignored message type ${MessageType.of(signalling.content)}")
        }
    }

    // FD over the media plane (TS 24.282 §10.2.5): FdMedia.kt.

    /** TS 24.282 §10.2.5.2.3: send [contents] as the file [name] over the media plane. */
    suspend fun sendFile(target: String, group: Boolean, name: String, contents: ByteArray, type: String = "application/octet-stream",
                         mandatory: Boolean = false, completion: Boolean = false, priority: String = "normal",
                         ids: MessageIds = MessageIds()): MediaCommunication =
        FdMedia.send(this, target, group, name, contents, type, mandatory, completion, priority, ids)

    /** TS 24.282 §10.2.5.2.4 7)b)-d): the user's decision ("accept", "decline", "defer") on the offered file [id] (the latest). */
    fun answerFile(decision: String, id: Int? = null): Boolean {
        require(decision in setOf("accept", "decline", "defer")) { "accept, decline or defer" }
        val c = _communications.value.lastOrNull { it.decision != null && (id == null || it.id == id) } ?: return false
        return c.decision?.complete(decision) ?: false
    }

    /** TS 24.282 §10.2.5.2.4 steps 5-7: the file offered; false when the INVITE was answered (refused, declined). */
    private suspend fun fileOffer(c: MediaCommunication, tx: MediaInvite, parts: List<Part>, offer: MsrpMedia): Boolean =
        FdMedia.offer(this, c, tx, parts, offer)

    private suspend fun fileReceived(c: MediaCommunication, body: ByteArray) = FdMedia.received(this, c, body)

    private suspend fun info(c: MediaCommunication, tx: MediaInvite) = Release.received(this, c, tx)

    /** TS 24.282 §13.2.4 to §13.2.6: a communication release request of this user ([Release.send]). */
    suspend fun release(action: String, reason: String? = null, query: Boolean = false, c: MediaCommunication? = null): Int =
        Release.send(this, c ?: _communications.value.lastOrNull { !it.ended && it.dialog != null } ?: throw SdsError("no communication is open"),
            action, reason, query)

    /** What the FD, release and pre-established session procedures of this service reach. */
    inner class Internals {
        val peer get() = this@McdataMediaService.peer
        val clock get() = this@McdataMediaService.clock
        fun event(text: String) = this@McdataMediaService.event(text)
        fun changed(c: MediaCommunication) = this@McdataMediaService.changed(c)
        fun add(c: MediaCommunication) = this@McdataMediaService.add(c)
        suspend fun transmit(c: MediaCommunication, what: String, send: suspend (MsrpSession) -> Unit) = this@McdataMediaService.transmit(c, what, send)
        fun authorisePriority(target: String, group: Boolean, emergency: Boolean, imminent: Boolean) =
            this@McdataMediaService.authorisePriority(target, group, emergency, imminent)
        fun requireAdhoc(target: String) = this@McdataMediaService.requireAdhoc(target)
        fun nextId() = ids.incrementAndGet()
        fun released(c: MediaCommunication, why: String) = this@McdataMediaService.released(c, why)
        fun fail(c: MediaCommunication, why: String, state: String = "failed") = this@McdataMediaService.fail(c, why, state)
        suspend fun protect(c: MediaCommunication, media: MsrpMedia, target: String, group: Boolean) = this@McdataMediaService.protect(c, media, target, group)
        fun localMedia(direction: String, setup: String = "actpass", acceptTypes: List<String>) = this@McdataMediaService.localMedia(direction, setup, acceptTypes)
        fun listen(secure: Boolean = false) = this@McdataMediaService.listen(secure)
        val msrps get() = this@McdataMediaService.msrps
        val fingerprint get() = this@McdataMediaService.fingerprint
        fun headers(feature: String, level: String? = null) = this@McdataMediaService.headers(feature, level)
        fun requestInfo(requestType: String, target: String, group: Boolean, emergency: Boolean = false, imminent: Boolean = false, alert: Boolean? = null) =
            this@McdataMediaService.requestInfo(requestType, target, group, emergency, imminent, alert)
        suspend fun alertIndication(target: String, group: Boolean) = this@McdataMediaService.alertIndication(target, group, false)
        fun targetParts(c: MediaCommunication, target: String, group: Boolean, info: McdataInfo, media: MsrpMedia) = this@McdataMediaService.targetParts(c, target, group, info, media)
        suspend fun establish(c: MediaCommunication, parts: List<Part>, headers: List<Pair<String, String>>, local: MsrpMedia,
                              rekeyed: (MsrpMedia) -> MsrpMedia = { it }) = this@McdataMediaService.establish(c, parts, headers, local, null, rekeyed)
        fun goesOverSession(target: String) = this@McdataMediaService.goesOverSession(target)
        suspend fun establishOverSession(c: MediaCommunication, target: String, group: Boolean, info: McdataInfo, offer: MsrpMedia, file: Part) =
            this@McdataMediaService.establishOverSession(c, target, group, info, offer.direction, offer = offer, file = file)
        suspend fun hangUp(c: MediaCommunication) = this@McdataMediaService.hangUp(c)
        suspend fun offeredOverSession(tx: MediaInvite, parts: List<Part>, info: McdataInfo, sdp: String, pre: McdataPreSession) =
            this@McdataMediaService.offeredOverSession(tx, parts, info, sdp, pre)
        fun priorityFromServer(c: MediaCommunication, info: McdataInfo) = this@McdataMediaService.priorityFromServer(c, info)
        fun priorityReleased(c: MediaCommunication) = this@McdataMediaService.priorityReleased(c)
        val listener get() = this@McdataMediaService.listener
        val fileDecision get() = this@McdataMediaService.fileDecision
        val scope get() = this@McdataMediaService.scope
        val sds get() = this@McdataMediaService.sds
    }

    override suspend fun flowLost() {
        preSession.flowLost()
        _communications.value.filter { !it.ended }.forEach { it.msrp?.close(); it.state = "failed"; it.error = "flow lost"; changed(it) }
    }

    override suspend fun logOff() {
        _communications.value.filter { !it.ended && !it.preEstablished }.forEach { runCatching { close(it) } }
        preSession.logOff()
        listeners.keys.toList().forEach { listeners.remove(it)?.close() }
    }

    companion object {
        /** The info package (RFC 6086) of a priority correction: TS 24.282 §6.2.8.1.13 names it one way, §6.2.8.3.7 the other. */
        val INFO_PACKAGES = setOf("g.3gpp.mcdata-info", "g.3gpp.mcdatainfo")
        /** TS 24.282 §9.2.3.2.3, §9.2.4.2.3, §10.2.5.2.3: the Reason (RFC 3326) of the BYE after a message or file not sent. */
        const val TRANSMISSION_FAILED = "SIP;cause=480;text=\"transmission failed\""
        /** TS 24.582 §7.1.2.1: the content type of a file in an MSRP SEND. */
        const val FILE = "application/vnd.3gpp.mcdata-file"
        /** The longest an offer's or answer's listening endpoint waits for its connection (a file offer waits for the user). */
        const val LISTEN_LIMIT_MS = 10 * 60_000L
    }
}
