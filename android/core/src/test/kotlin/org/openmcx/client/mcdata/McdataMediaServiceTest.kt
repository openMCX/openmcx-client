//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.ClientConfig
import org.openmcx.client.client.Icsi
import org.openmcx.client.client.McxClient
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.msrp.ByteRange
import org.openmcx.client.msrp.MsrpMessage
import org.openmcx.client.msrp.MsrpUri
import org.openmcx.client.msrp.PassiveEndpoint
import org.openmcx.client.msrp.SocketMsrpConnector
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.util.UUID
import java.util.concurrent.CopyOnWriteArrayList

/**
 * The MCData media plane procedures (TS 24.282 §9.2.3, §9.2.4, §6.2.8; TS 24.582 §6.1) against a fake MCData server:
 * its SIP side records the requests and answers them, its media side is a passive MSRP endpoint on loopback.
 */
class McdataMediaServiceTest {
    private val alice = "sip:alice.mcdata@mcx.test"
    private val bob = "sip:bob.mcdata@mcx.test"
    private val group = "sip:operations@mcx.test"
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val endpoints = CopyOnWriteArrayList<PassiveEndpoint>()

    @After fun close() { endpoints.forEach { it.close() } }

    private fun config() = ClientConfig.parse("""{
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "mcdata": {"user_id": "$alice", "psi": "sip:mcdata@mcx.test", "groups": ["$group"], "max_payload_size_sds_cplane_bytes": 100},
        "media": {"port_range": [20000, 20400], "amr_wb_mode": 2}}""")

    private val noHttp = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) =
            HttpResponse(404, emptyMap(), ByteArray(0))
    }

    /** The MCData server: answers INVITEs 2xx with a passive MSRP stream of its own ([status] otherwise). */
    private inner class FakeServer(var status: Int = 200, var answerSetup: String = "passive") : McdataMediaPeer {
        /** Answering "active", the server connects to the client's offer (RFC 6135 §4), unless false. */
        var activeConnects = true
        /** Connecting (answered "active") to an msrps offer: as the TLS client of this context (RFC 4975 §14). */
        var connectTls: javax.net.ssl.SSLContext? = null
        val invites = CopyOnWriteArrayList<Pair<List<Part>, List<Pair<String, String>>>>()
        val reinvites = CopyOnWriteArrayList<List<Part>>()
        val byes = CopyOnWriteArrayList<List<Pair<String, String>>>()
        var endpoint: PassiveEndpoint? = null
        /** The MSRP status of a SEND the server's media side refuses. */
        var refuse: (MsrpMessage) -> Int? = { null }
        override var protection: McdataProtection? = null
        override var userId = alice
        override var profile: McdataProfile? = null
        override var adhocSupported: Boolean? = null
        /** The responses to the first INVITEs, before [status]. */
        val refusals = java.util.ArrayDeque<SipResponse>()
        override val clientId = "urn:uuid:1"
        override fun localAddress() = "127.0.0.1"
        override fun contact(feature: String) = "<sip:alice@127.0.0.1;transport=tls>;+g.3gpp.mcdata.$feature"
        override fun resourcePriority(level: String) = "mcpttp.$level"
        override suspend fun invite(parts: List<Part>, headers: List<Pair<String, String>>): Pair<SipResponse, Dialog?> {
            invites += parts to headers
            refusals.poll()?.let { return it to null }
            if (status >= 300) return SipResponse(status, "Refused", Headers().add("Warning", "399 mcdata \"198 no users\"")) to null
            val e = PassiveEndpoint(refuse).also { endpoints += it; endpoint = it }
            val answer = MsrpMedia("127.0.0.1", e.uri.port, e.uri.text(), answerSetup, "recvonly").encode()
            if (answerSetup == "active" && activeConnects) e.connect(sdp(parts).uri, ssl = connectTls)
            val (type, body) = Multipart.encode(listOf(Part("application/sdp", answer.toByteArray())))
            return SipResponse(200, "OK", Headers().add("Content-Type", type), body) to dialog()
        }
        /** While set, an INVITE stays without a final response until CANCELled (then 487), or until [hold] completes. */
        var hold: kotlinx.coroutines.CompletableDeferred<Boolean>? = null
        val cancels = CopyOnWriteArrayList<SipRequest>()
        override suspend fun inviteCancellable(uri: String?, parts: List<Part>, headers: List<Pair<String, String>>,
                                               sent: (SipRequest) -> Unit): Pair<SipResponse, Dialog?> {
            val held = hold ?: return super.inviteCancellable(uri, parts, headers, sent)
            sent(SipRequest("INVITE", "sip:mcdata@mcx.test", Headers().add("Call-ID", "held@x").add("CSeq", "1 INVITE")))
            invites += parts to headers
            // true: the 2xx crossed the CANCEL
            if (!held.await()) return SipResponse(487, "Request Terminated") to null
            hold = null
            return invite(emptyList(), emptyList()).also { invites.removeAt(invites.size - 1) }
        }
        override suspend fun cancel(invite: SipRequest) { cancels += invite; hold?.complete(crossed) }
        var crossed = false
        val reinviteHeaders = CopyOnWriteArrayList<List<Pair<String, String>>>()
        override suspend fun reinvite(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse {
            reinvites += parts; reinviteHeaders += headers; return SipResponse(status, "OK")
        }
        override suspend fun bye(dialog: Dialog, headers: List<Pair<String, String>>) { byes += headers }
        val infos = CopyOnWriteArrayList<Pair<List<Part>, List<Pair<String, String>>>>()
        val fdMessages = CopyOnWriteArrayList<List<Part>>()
        override suspend fun info(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse {
            infos += parts to headers; return SipResponse(200, "OK")
        }
        override suspend fun fdMessage(parts: List<Part>): SipResponse { fdMessages += parts; return SipResponse(200, "OK") }
        override fun event(text: String) { println(text) }
    }

    private fun dialog() = Dialog("c1@x", "lt", "rt", NameAddr(alice), NameAddr("sip:mcdata@mcx.test"), "sip:mcdata@mcx.test", emptyList(), 1)

    private var lastClient: McxClient? = null

    private fun services(server: FakeServer, acceptTimeoutMs: Long = 5000,
                         acceptor: org.openmcx.client.msrp.MsrpAcceptor = org.openmcx.client.msrp.SocketMsrpAcceptor()): Pair<McdataService, McdataMediaService> {
        val client = McxClient(scope, config(), noHttp, connector = { _, _ -> throw IllegalStateException("offline") }).also { lastClient = it }
        val sds = McdataService(client)
        val media = McdataMediaService(scope, server, sds, SocketMsrpConnector(), acceptor = acceptor, acceptTimeoutMs = acceptTimeoutMs)
        sds.media = media
        return sds to media
    }

    private fun waitFor(what: String, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + 5000
        while (!condition()) { if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what"); Thread.sleep(20) }
    }

    private fun sdp(parts: List<Part>) = MsrpMedia.parse(parts.first { it.mediaType == "application/sdp" }.text)
    private fun info(parts: List<Part>) = McdataInfo.parse(parts.first { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
    private fun msrpParts(m: MsrpMessage) = Multipart.parse(m.contentType, m.body)

    @Test fun aSessionReleasedWhileBeingEstablishedIsCancelled() = runBlocking {
        // TS 24.282 §24.2.3.1.1 1): "if the session is in the process of being established, shall send a SIP CANCEL
        // request" and skip the rest: no BYE; the communication released, not failed.
        val server = FakeServer().apply { hold = kotlinx.coroutines.CompletableDeferred() }
        val (_, media) = services(server)
        val open = scope.async { runCatching { media.openSession(AdhocTarget.PREFIX + "$bob,sip:carol.mcdata@mcx.test", group = false) } }
        waitFor("INVITE pending") { media.establishing?.pendingInvite != null }
        assertNull(media.session)
        media.close()
        assertEquals("held@x", server.cancels.single().callId)
        assertTrue(kotlinx.coroutines.withTimeout(5000) { open.await() }.exceptionOrNull() is SdsError)
        assertTrue(server.byes.isEmpty())
        assertEquals("released", media.communications.value.single().state)
        assertNull(media.establishing)
    }

    @Test fun aTwoHundredThatCrossedTheCancelIsEndedWithABye() = runBlocking {
        // RFC 3261 §9.1, §15: the 2xx to an INVITE already CANCELled: its dialog ended with a BYE.
        val server = FakeServer().apply { hold = kotlinx.coroutines.CompletableDeferred(); crossed = true }
        val (_, media) = services(server)
        val open = scope.async { runCatching { media.openSession(bob, group = false) } }
        waitFor("INVITE pending") { media.establishing?.pendingInvite != null }
        media.close()
        assertTrue(kotlinx.coroutines.withTimeout(5000) { open.await() }.exceptionOrNull() is SdsError)
        assertEquals(1, server.cancels.size)
        assertEquals(1, server.byes.size)
        assertEquals("released", media.communications.value.single().state)
    }

    @Test fun standaloneSdsAboveTheSignallingLimitGoesOverTheMediaPlane() = runBlocking {
        val server = FakeServer()
        val (sds, _) = services(server)
        val text = "x".repeat(3000)
        val sent = sds.send(bob, text, group = false, disposition = DispositionRequest.DELIVERY)
        // TS 24.282 §9.2.3.2.1: "m=message", TCP/MSRP, *, a=sendonly, a=path, the two accept-types, a=setup:actpass.
        val (parts, headers) = server.invites.single()
        val offer = sdp(parts)
        assertEquals("actpass", offer.setup)
        // RFC 4145 §4: "actpass" accepts a connection, so the port is that of a listening endpoint, not 9.
        assertNotEquals(9, offer.port)
        assertEquals(offer.port, offer.uri.port)
        assertEquals("sendonly", offer.direction)
        assertEquals(listOf(McdataService.SIGNALLING, McdataService.PAYLOAD), offer.acceptTypes)
        assertFalse(offer.secure)
        assertEquals("one-to-one-sds", info(parts).requestType)
        assertEquals(listOf(bob), ResourceLists.parse(parts.first { it.mediaType == ResourceLists.CONTENT_TYPE }.text))
        assertTrue(headers.contains("P-Preferred-Service" to Icsi.MCDATA_SDS))
        assertTrue(headers.any { it.first == "Accept-Contact" && it.second.contains("+g.3gpp.mcdata.sds;require") })
        // TS 24.582 §6.1.1.2.1: the binding SEND, then one message with the signalling and data payloads in chunks.
        val e = server.endpoint!!
        assertEquals(0, e.next().body.size)
        val chunks = generateSequence { e.received.poll(2, java.util.concurrent.TimeUnit.SECONDS) }.takeWhile { true }.take(2).toList()
        assertEquals(ByteRange(1, 2048, null).start, chunks[0].byteRange!!.start)
        val whole = MsrpMessage("t", method = "SEND", toPath = chunks[0].toPath, fromPath = chunks[0].fromPath,
            contentType = chunks[0].contentType, body = chunks.map { it.body }.reduce { a, b -> a + b })
        val bodies = msrpParts(whole)
        assertEquals(listOf(McdataService.SIGNALLING, McdataService.PAYLOAD), bodies.map { it.mediaType })
        val signalling = SdsSignalling.decode(bodies[0].content)
        assertEquals(sent.messageId, signalling.messageId)
        assertEquals(DispositionRequest.DELIVERY, signalling.disposition)
        assertEquals(text, DataPayload.decode(bodies[1].content).payloads.single().text)
        // TS 24.282 §9.2.3.2.3: released once delivered, with the Reason of a successful transmission.
        waitFor("BYE") { server.byes.isNotEmpty() }
        assertEquals(listOf("Reason" to "SIP;cause=200;text=\"transmission succeeded\""), server.byes.single())
        assertEquals("media", sds.outbox.value.single().plane)
    }

    @Test fun groupStandaloneSdsNamesTheGroupWithoutResourceLists() = runBlocking {
        val server = FakeServer()
        val (sds, _) = services(server)
        sds.send(group, "y".repeat(500), group = true)
        val parts = server.invites.single().first
        assertEquals("group-sds", info(parts).requestType)
        assertEquals(group, info(parts).requestUri)
        assertEquals("urn:uuid:1", info(parts).clientId)
        assertNull(parts.firstOrNull { it.mediaType == ResourceLists.CONTENT_TYPE })
    }

    @Test fun refusedInviteFailsTheSds() = runBlocking {
        val server = FakeServer(status = 403)
        val (sds, media) = services(server)
        val error = runCatching { sds.send(group, "y".repeat(500), group = true) }.exceptionOrNull() as? SdsError
        assertEquals(403, error?.status)
        assertEquals("refused", media.communications.value.single().state)
    }

    @Test fun anActiveAnswerMakesThisClientThePassiveEndpoint() = runBlocking {
        // TS 24.582 §6.1.1.2.1 2.b: answered a=setup:active, the server connects to the offer's MSRP URI and binds the
        // connection; this client answers its SEND 200, then sends the SDS on that connection and releases.
        val server = FakeServer(answerSetup = "active")
        val (sds, media) = services(server)
        val sent = sds.send(bob, "y".repeat(500), group = false)
        val e = server.endpoint!!
        val offer = sdp(server.invites.single().first)
        val ok = e.next()
        assertEquals(200, ok.status)
        assertEquals(listOf(e.uri), ok.toPath)
        val send = e.next()
        assertEquals("SEND", send.method)
        assertEquals(listOf(e.uri), send.toPath)
        assertEquals(offer.uri.session, send.fromPath.single().session)
        assertEquals(sent.messageId, SdsSignalling.decode(msrpParts(send).first { it.mediaType == McdataService.SIGNALLING }.content).messageId)
        waitFor("BYE") { server.byes.isNotEmpty() }
        assertEquals(listOf("Reason" to "SIP;cause=200;text=\"transmission succeeded\""), server.byes.single())
        assertEquals("delivered", media.communications.value.single().state)
        // The listening endpoint is closed once the connection is bound.
        assertTrue(runCatching { java.net.Socket("127.0.0.1", offer.port).close() }.isFailure)
    }

    @Test fun anMsrpsOfferAnsweredActiveTakesTheServersTlsConnection() = runBlocking {
        // RFC 4975 §14 with TS 24.582 §6.1.1.2.1 2.b: this client asks for TLS (msrps): its offer is TCP/TLS/MSRP with an
        // msrps URI and its certificate's a=fingerprint (RFC 4975 §14.4); answered "active", the server connects as the
        // TLS client to the client's listening endpoint, and the SDS goes on that TLS connection.
        val server = FakeServer(answerSetup = "active").apply { connectTls = org.openmcx.client.http.TestTls.context }
        val (sds, media) = services(server, acceptor = org.openmcx.client.msrp.SocketMsrpAcceptor(org.openmcx.client.http.TestTls.context))
        media.msrps = true
        media.fingerprint = "sha-256 AB:CD"
        val sent = sds.send(bob, "y".repeat(500), group = false)
        val offer = sdp(server.invites.single().first)
        assertTrue(offer.secure)
        assertTrue(offer.uri.secure)
        assertEquals("sha-256 AB:CD", offer.fingerprint)
        val e = server.endpoint!!
        assertEquals(200, e.next().status)
        val send = e.next()
        assertEquals(sent.messageId, SdsSignalling.decode(msrpParts(send).first { it.mediaType == McdataService.SIGNALLING }.content).messageId)
        assertTrue(e.socket is javax.net.ssl.SSLSocket)
        waitFor("delivered") { media.communications.value.single().state == "delivered" }
        val c = media.communications.value.single()
        assertEquals("passive", c.msrpRole)
        assertNotNull(c.security)
    }

    @Test fun withoutMsrpsTheOfferIsPlainAndCarriesNoFingerprint() = runBlocking {
        val server = FakeServer()
        val (sds, media) = services(server)
        media.fingerprint = "sha-256 AB:CD"
        sds.send(bob, "y".repeat(500), group = false)
        val offer = sdp(server.invites.single().first)
        assertFalse(offer.secure)
        assertNull(offer.fingerprint)
    }

    @Test fun anActiveAnswerWithoutTheServersConnectionFails() = runBlocking {
        val server = FakeServer(answerSetup = "active").apply { activeConnects = false }
        val (sds, media) = services(server, acceptTimeoutMs = 500)
        assertTrue(runCatching { sds.send(bob, "y".repeat(500), group = false) }.exceptionOrNull() is SdsError)
        val c = media.communications.value.single()
        assertEquals("failed", c.state)
        assertTrue(c.error!!, c.error!!.contains("no MSRP connection"))
        assertEquals(1, server.byes.size)
        assertTrue(runCatching { java.net.Socket("127.0.0.1", sdp(server.invites.single().first).port).close() }.isFailure)
    }

    @Test fun aRefusedOffersListeningEndpointIsClosed() = runBlocking {
        val server = FakeServer(status = 403)
        val (sds, _) = services(server)
        runCatching { sds.send(group, "y".repeat(500), group = true) }
        val port = sdp(server.invites.single().first).port
        assertNotEquals(9, port)
        assertTrue(runCatching { java.net.Socket("127.0.0.1", port).close() }.isFailure)
    }

    @Test fun aFileAnsweredActiveIsSentOnTheServersConnection() = runBlocking {
        // TS 24.582 §7.1.2.1 2)b): the file over the connection the server opened.
        val server = FakeServer(answerSetup = "active")
        val (_, media) = services(server)
        val contents = ByteArray(3000) { (it * 3).toByte() }
        val c = media.sendFile(bob, group = false, name = "a.bin", contents = contents, type = "application/octet-stream", mandatory = true)
        val e = server.endpoint!!
        assertEquals(200, e.next().status)
        val chunks = (1..2).map { e.next() }
        assertTrue(chunks.all { it.contentType == McdataMediaService.FILE })
        assertEquals(contents.toList(), chunks.map { it.body }.reduce { a, b -> a + b }.toList())
        assertEquals("delivered", c.state)
    }

    @Test fun anActiveAnswerOpensASessionThatSendsAndReceives() = runBlocking {
        // TS 24.582 §6.1.2.2.1 2.b: an SDS session answered a=setup:active.
        val server = FakeServer(answerSetup = "active")
        val (sds, media) = services(server)
        val c = media.openSession(group, group = true, priority = "emergency", alert = false)
        assertTrue(c.open)
        val e = server.endpoint!!
        assertEquals(200, e.next().status)
        media.sessionSend("hello")
        assertEquals("SEND", e.next().method)
        val signalling = SdsSignalling(1, c.conversationId, UUID.randomUUID(), sender = bob)
        sdsSend(e, signalling, "back")
        waitFor("received") { sds.inbox.value.isNotEmpty() }
        // A re-offer in the session keeps the role taken (RFC 4145 §4: the connection exists).
        media.setPriority(emergency = true, enable = false)
        assertEquals("passive", sdp(server.reinvites.single()).setup)
        media.close(c)
    }

    @Test fun groupSessionWithEmergencyThenCancelAndClose() = runBlocking {
        val server = FakeServer()
        val (sds, media) = services(server)
        val c = media.openSession(group, group = true, priority = "emergency", alert = false)
        val (parts, headers) = server.invites.single()
        // TS 24.282 §9.2.4.2.1: "a=sendrecv"; §6.2.8.1.1: <emergency-ind> true; §6.2.8.1.2: the emergency priority.
        assertEquals("sendrecv", sdp(parts).direction)
        assertEquals("group-sds-session", info(parts).requestType)
        assertEquals(true, info(parts).emergency)
        assertTrue(headers.contains("Resource-Priority" to "mcpttp.emergency"))
        assertTrue(c.open && c.emergency)
        val e = server.endpoint!!
        e.next()
        media.sessionSend("hello", DispositionRequest.READ)
        val signalling = SdsSignalling.decode(msrpParts(e.next())[0].content)
        // TS 24.582 §6.1.2.4: any participant may send, so the Sender IE names this user.
        assertEquals(alice, signalling.sender)
        assertEquals(c.conversationId, signalling.conversationId)
        assertEquals("session", sds.outbox.value.single().plane)
        // TS 24.282 §6.2.8.1.3: the emergency state cancelled by re-INVITE, with the media as established.
        media.setPriority(emergency = true, enable = false)
        val reinvite = server.reinvites.single()
        assertEquals(false, info(reinvite).emergency)
        assertEquals("active", sdp(reinvite).setup)
        assertFalse(c.emergency)
        media.close()
        assertEquals("released", c.state)
        assertEquals(1, server.byes.size)
    }

    @Test fun imminentPerilNeedsAGroup() = runBlocking {
        val (_, media) = services(FakeServer())
        assertTrue(runCatching { media.openSession(bob, group = false, priority = "imminent") }.exceptionOrNull() is SdsError)
    }

    /** An incoming INVITE the way the MCData server sends it (TS 24.282 §9.2.3.4.3, §9.2.4.4.3). */
    private fun invite(e: PassiveEndpoint, requestType: String, from: String = bob, groupId: String? = null, service: String = Icsi.MCDATA_SDS,
                       extraParts: List<Part> = emptyList(), setup: String = "passive", sdpExtra: (MsrpMedia) -> MsrpMedia = { it }): SipRequest {
        val offer = sdpExtra(MsrpMedia("127.0.0.1", e.uri.port, e.uri.text(), setup, "recvonly"))
        val info = McdataInfo(requestType = requestType, requestUri = alice, callingUserId = from, callingGroupId = groupId)
        val (type, body) = Multipart.encode(listOf(Part("application/sdp", offer.encode().toByteArray()),
            Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray())) + extraParts)
        val headers = Headers().add("Via", "SIP/2.0/TLS 10.0.0.1:5061;branch=z9hG4bKin${UUID.randomUUID()}")
            .add("From", "<sip:mcdata@mcx.test>;tag=srv").add("To", "<$alice>").add("Call-ID", "in-${UUID.randomUUID()}")
            .add("CSeq", "1 INVITE").add("Contact", "<sip:mcdata@10.0.0.1:5061;transport=tls>;isfocus")
            .add("P-Asserted-Service", service).add("Session-Expires", "1800").add("Content-Type", type)
        return SipRequest("INVITE", "sip:alice@127.0.0.1", headers, body)
    }

    private class Answer(override val request: SipRequest) : MediaInvite {
        override val localTag = "ours"
        val responses = CopyOnWriteArrayList<Triple<Int, String?, List<Pair<String, String>>>>()
        override suspend fun respond(status: Int, body: ByteArray, contentType: String?, extra: List<Pair<String, String>>) {
            responses += Triple(status, if (body.isEmpty()) null else String(body), extra)
        }
    }

    private fun bye(request: SipRequest) = SipRequest("BYE", "sip:alice@127.0.0.1", Headers()
        .add("Via", "SIP/2.0/TLS 10.0.0.1:5061;branch=z9hG4bKbye").add("From", "<sip:mcdata@mcx.test>;tag=srv")
        .add("To", "<$alice>;tag=ours").add("Call-ID", request.callId).add("CSeq", "2 BYE"))

    private fun sdsSend(e: PassiveEndpoint, signalling: SdsSignalling, text: String) {
        val (type, body) = Multipart.encode(listOf(Part(McdataService.SIGNALLING, signalling.encode()),
            Part(McdataService.PAYLOAD, DataPayload(listOf(Payload.text(text))).encode())))
        e.send(MsrpMessage(MsrpMessage.newIdent(), method = "SEND", toPath = listOf(e.clientUri!!), fromPath = listOf(e.uri),
            messageId = MsrpMessage.newIdent(), byteRange = ByteRange(1, body.size.toLong(), body.size.toLong()), contentType = type, body = body))
    }

    @Test fun incomingStandaloneSdsIsAnsweredActiveAndDelivered() = runBlocking {
        val server = FakeServer()
        val (sds, media) = services(server)
        val e = PassiveEndpoint().also { endpoints += it }
        val request = invite(e, "one-to-one-sds")
        val tx = Answer(request)
        assertTrue(media.handle(tx))
        val (status, body, extra) = tx.responses.single()
        assertEquals(200, status)
        // TS 24.282 §9.2.3.2.2: the answer is "active", "a=recvonly"; §9.2.3.2.4: "timer" in Require.
        val answer = MsrpMedia.parse(body!!)
        assertEquals("active", answer.setup)
        assertEquals("recvonly", answer.direction)
        assertEquals(9, answer.port)
        assertTrue(extra.contains("Require" to "timer"))
        assertTrue(extra.any { it.first == "Contact" && it.second.contains("+g.3gpp.mcdata.sds") })
        assertEquals(0, e.next().body.size) // the binding SEND
        val signalling = SdsSignalling(1, UUID.randomUUID(), UUID.randomUUID(), disposition = DispositionRequest.DELIVERY)
        sdsSend(e, signalling, "z".repeat(2000))
        waitFor("delivered") { sds.inbox.value.isNotEmpty() }
        val received = sds.inbox.value.single()
        assertEquals(bob, received.sender)
        assertEquals("media", received.plane)
        assertEquals(signalling.messageId, received.messageId)
        // The server releases the leg once delivered.
        assertTrue(media.handle(Answer(bye(request))))
        assertEquals("released", media.communications.value.single().state)
    }

    @Test fun incomingGroupSessionNotifiesInBand() = runBlocking {
        val (sds, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        val tx = Answer(invite(e, "group-sds-session", groupId = group))
        media.handle(tx)
        assertEquals("sendrecv", MsrpMedia.parse(tx.responses.single().second!!).direction)
        e.next()
        waitFor("open") { media.session != null }
        val carol = "sip:carol.mcdata@mcx.test"
        val signalling = SdsSignalling(1, UUID.randomUUID(), UUID.randomUUID(), disposition = DispositionRequest.DELIVERY, sender = carol)
        sdsSend(e, signalling, "hello group")
        e.next() // the 200 to that SEND is ours; next is the in-band notification
        // TS 24.582 §6.1.2.5: the DELIVERED notification goes in the session, a SEND of the signalling body alone.
        val notice = e.next()
        assertEquals(McdataService.SIGNALLING, notice.contentType)
        val decoded = SdsNotification.decode(notice.body)
        assertEquals(DispositionNotification.DELIVERED, decoded.type)
        assertEquals(signalling.messageId, decoded.messageId)
        val received = sds.inbox.value.single()
        assertEquals(carol, received.sender)
        assertEquals(group, received.group)
        assertEquals("session", received.plane)
    }

    @Test fun incomingOffersThisClientCannotTakeAreRefused() = runBlocking {
        val (_, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        // Not MCData SDS or FD: another handler's.
        assertFalse(media.handle(Answer(invite(e, "one-to-one-sds", service = Icsi.MCPTT))))
    }

    @Test fun anActiveOfferIsAnsweredPassiveAndTheServerConnects() = runBlocking {
        // TS 24.582 §6.1.1.3.1 2.: offered a=setup:active, this client answers "passive" (RFC 6135 §4, RFC 4145 §4) with
        // its listening endpoint, takes the server's connection and binding, and receives the SDS on it.
        val server = FakeServer()
        val (sds, media) = services(server)
        val e = PassiveEndpoint().also { endpoints += it }
        val tx = Answer(invite(e, "one-to-one-sds", setup = "active"))
        assertTrue(media.handle(tx))
        val (status, body, _) = tx.responses.single()
        assertEquals(200, status)
        val answer = MsrpMedia.parse(body!!)
        assertEquals("passive", answer.setup)
        assertNotEquals(9, answer.port)
        assertEquals(answer.port, answer.uri.port)
        e.connect(answer.uri)
        assertEquals(200, e.next().status) // the binding, answered
        val signalling = SdsSignalling(1, UUID.randomUUID(), UUID.randomUUID())
        sdsSend(e, signalling, "over the server's connection")
        waitFor("delivered") { sds.inbox.value.isNotEmpty() }
        assertEquals(signalling.messageId, sds.inbox.value.single().messageId)
        assertTrue(runCatching { java.net.Socket("127.0.0.1", answer.port).close() }.isFailure)
    }

    @Test fun aSecureOfferIsAnsweredSecure() = runBlocking {
        // TS 24.282 §9.2.3.2.2 1)b): "TCP/TLS/MSRP" for TLS according to the received offer.
        val (_, media) = services(FakeServer())
        media.fingerprint = "sha-256 01:02"
        val e = PassiveEndpoint().also { endpoints += it }
        val tx = Answer(invite(e, "one-to-one-sds") { it.copy(secure = true, path = MsrpUri("127.0.0.1", e.uri.port, "srv", secure = true).text()) })
        media.handle(tx)
        val answer = MsrpMedia.parse(tx.responses.single().second!!)
        assertTrue(answer.secure)
        assertTrue(answer.uri.secure)
        assertEquals("active", answer.setup)
        // RFC 4975 §14.4: the certificate this client presents, for the server to check.
        assertEquals("sha-256 01:02", answer.fingerprint)
    }

    @Test fun theFingerprintAttribute() {
        // RFC 8122 §5: SHA-256 of the DER certificate, upper-case hex octets separated by colons.
        val print = MsrpMedia.fingerprint(byteArrayOf(1, 2, 3))
        assertEquals("sha-256 03:90:58:C6:F2:C0:CB:49:2C:53:3B:0A:4D:14:EF:77:CC:0F:78:AB:CC:CE:D5:28:7D:84:A1:A2:01:1C:FB:81", print)
        val media = MsrpMedia.local("10.0.0.1", "s1", "actpass", "sendrecv", port = 4000, secure = true).copy(fingerprint = print)
        val encoded = media.encode(1)
        assertTrue(encoded.contains("m=message 4000 TCP/TLS/MSRP *\r\n"))
        assertTrue(encoded.contains("a=fingerprint:$print\r\n"))
        assertEquals(print, MsrpMedia.parse(encoded).fingerprint)
        // the session-level attribute applies to the media without its own
        val sessionLevel = encoded.replace("a=fingerprint:$print\r\n", "").replace("m=message", "a=fingerprint:sha-256 0A:0B\r\nm=message")
        assertEquals("sha-256 0A:0B", MsrpMedia.parse(sessionLevel).fingerprint)
    }

    @Test fun theServersReinviteChangesTheSessionPriority() = runBlocking {
        val (_, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        val request = invite(e, "one-to-one-sds-session")
        media.handle(Answer(request))
        waitFor("open") { media.session != null }
        val info = McdataInfo(requestType = "one-to-one-sds-session", callingUserId = bob, emergency = true)
        val (type, body) = Multipart.encode(listOf(Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val reinvite = SipRequest("INVITE", "sip:alice@127.0.0.1", Headers().add("Via", "SIP/2.0/TLS 10.0.0.1;branch=z9hG4bKre")
            .add("From", "<sip:mcdata@mcx.test>;tag=srv").add("To", "<$alice>;tag=ours").add("Call-ID", request.callId)
            .add("CSeq", "2 INVITE").add("Content-Type", type), body)
        val tx = Answer(reinvite)
        assertTrue(media.handle(tx))
        assertEquals(200, tx.responses.single().first)
        assertTrue(media.session!!.emergency)
        assertNotNull(MsrpMedia.parse(tx.responses.single().second!!))
    }

    // FD over the media plane (TS 24.282 §10.2.5, TS 24.582 §7).

    @Test fun fileOverTheMediaPlaneIsOfferedWithRfc5547AttributesAndSent() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val contents = ByteArray(5000) { (it * 7).toByte() }
        val c = media.sendFile(bob, group = false, name = "photo.jpg", contents = contents, type = "image/jpeg", mandatory = true)
        val (parts, headers) = server.invites.single()
        val offer = sdp(parts)
        // TS 24.282 §10.2.5.2.1: the signalling type only, the file selector with size and hash, sendonly.
        assertEquals(listOf(McdataService.SIGNALLING), offer.acceptTypes)
        assertEquals("sendonly", offer.direction)
        val metadata = FileMetadata.parse("file-selector:" + offer.fileSelector)
        assertEquals(5000L, metadata.size)
        assertEquals(FdService.sha256Bytes(contents), metadata.sha256)
        assertNotNull(offer.fileTransferId)
        assertTrue(offer.fileDate!!.startsWith("creation:\""))
        assertEquals("photo.jpg", offer.fileDescription)
        assertEquals("one-to-one-fd", info(parts).requestType)
        assertTrue(headers.contains("P-Preferred-Service" to Icsi.MCDATA_FD))
        // TS 24.282 §6.2.2.3: the FD SIGNALLING PAYLOAD has no Payload IE.
        val signalling = FdSignalling.decode(parts.first { it.mediaType == McdataService.SIGNALLING }.content, mediaPlane = true)
        assertEquals("", signalling.fileUrl)
        assertTrue(signalling.mandatoryDownload)
        assertTrue(runCatching { FdSignalling.decode(parts.first { it.mediaType == McdataService.SIGNALLING }.content) }.isFailure)
        val e = server.endpoint!!
        e.next()
        val chunks = (1..3).map { e.next() }
        assertTrue(chunks.all { it.contentType == McdataMediaService.FILE })
        assertEquals(contents.toList(), chunks.map { it.body }.reduce { a, b -> a + b }.toList())
        assertEquals("delivered", c.state)
        assertEquals(5000L, c.fileSize); assertEquals(5000L, c.transferredSize)
        waitFor("BYE") { server.byes.size == 1 }
    }

    private fun fdInvite(e: PassiveEndpoint, contents: ByteArray, mandatory: Boolean, completion: Boolean = false, applicationId: Int? = null): SipRequest {
        val signalling = FdSignalling(1, UUID.randomUUID(), UUID.randomUUID(), "", completionRequested = completion, mandatoryDownload = mandatory,
            applicationId = applicationId)
        val selector = FileMetadata("report.pdf", "application/pdf", contents.size.toLong(), FdService.sha256Bytes(contents)).encode()
            .removePrefix("file-selector:")
        return invite(e, "one-to-one-fd", service = Icsi.MCDATA_FD,
            extraParts = listOf(Part(McdataService.SIGNALLING, signalling.encode(mediaPlane = true)))) {
            it.copy(acceptTypes = listOf(McdataService.SIGNALLING), fileSelector = selector, fileTransferId = "t1")
        }
    }

    @Test fun mandatoryFileIsReceivedCheckedAndCompletionNotified() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val dir = java.nio.file.Files.createTempDirectory("fd").toFile()
        media.fileDirectory = dir
        val contents = ByteArray(4000) { it.toByte() }
        val e = PassiveEndpoint().also { endpoints += it }
        val tx = Answer(fdInvite(e, contents, mandatory = true, completion = true))
        media.handle(tx)
        val answer = MsrpMedia.parse(tx.responses.single().second!!)
        // TS 24.282 §10.2.5.2.2: the answer names the signalling type and repeats the file selector.
        assertEquals(listOf(McdataService.SIGNALLING), answer.acceptTypes)
        assertNotNull(answer.fileSelector)
        assertEquals("t1", answer.fileTransferId)
        assertTrue(tx.responses.single().third.any { it.first == "Contact" && it.second.contains("+g.3gpp.mcdata.fd") })
        e.next()
        e.send(MsrpMessage("f1", method = "SEND", toPath = listOf(e.clientUri!!), fromPath = listOf(e.uri), messageId = "file",
            byteRange = ByteRange(1, 4000, 4000), contentType = McdataMediaService.FILE, body = contents))
        waitFor("received") { media.communications.value.single().state == "received" }
        assertEquals(contents.toList(), java.io.File(dir, "report.pdf").readBytes().toList())
        // The user's file is reported, as is the series transferred (the same here, in the clear).
        val got = media.communications.value.single()
        assertEquals(4000L, got.fileSize); assertEquals(FdService.sha256Bytes(contents), got.sha256)
        assertEquals(4000L, got.transferredSize); assertEquals(got.sha256, got.transferredSha256)
        // TS 24.282 §12.2.1.1: the completion notification goes on the signalling plane.
        waitFor("COMPLETED") { server.fdMessages.isNotEmpty() }
        val notice = FdNotification.decode(server.fdMessages.single().first { it.mediaType == McdataService.SIGNALLING }.content)
        assertEquals(FdNotificationType.COMPLETED, notice.type)
        assertEquals(alice, notice.sender)
    }

    @Test fun nonMandatoryFileIsDeclinedOrDeferredByTheUser() = runBlocking {
        val (_, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        media.fileDecision = { "decline" }
        val declined = Answer(fdInvite(e, ByteArray(10), mandatory = false))
        media.handle(declined)
        assertEquals(480, declined.responses.single().first)
        assertTrue(declined.responses.single().third.contains("Warning" to FdMedia.DECLINED))
        media.fileDecision = { "ask" }
        val asked = Answer(fdInvite(e, ByteArray(10), mandatory = false))
        val job = kotlinx.coroutines.GlobalScope.launch { media.handle(asked) }
        waitFor("ringing") { asked.responses.isNotEmpty() }
        assertEquals(180, asked.responses.single().first)
        assertTrue(media.answerFile("defer"))
        job.join()
        assertEquals(480, asked.responses.last().first)
        assertTrue(asked.responses.last().third.contains("Warning" to FdMedia.DEFERRED))
        assertEquals("deferred", media.communications.value.last().state)
    }

    @Test fun corruptFileIsNotKept() = runBlocking {
        val (_, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        media.handle(Answer(fdInvite(e, ByteArray(100) { 1 }, mandatory = true)))
        e.next()
        e.send(MsrpMessage("f1", method = "SEND", toPath = listOf(e.clientUri!!), fromPath = listOf(e.uri), messageId = "file",
            byteRange = ByteRange(1, 100, 100), contentType = McdataMediaService.FILE, body = ByteArray(100) { 2 }))
        waitFor("corrupt") { media.communications.value.single().state == "corrupt" }
    }

    @Test fun aFileReceivedBeforeTheBindingIsAnsweredStaysReceived() = runBlocking {
        val (_, media) = services(FakeServer())
        val contents = ByteArray(100) { 1 }
        lateinit var e: PassiveEndpoint
        // The server's file comes before its 200 to the binding SEND: the client's connect() goes on after the file is in.
        e = PassiveEndpoint { _ ->
            if (media.communications.value.single().state == "connecting") {
                e.send(MsrpMessage("f1", method = "SEND", toPath = listOf(e.clientUri!!), fromPath = listOf(e.uri), messageId = "file",
                    byteRange = ByteRange(1, 100, 100), contentType = McdataMediaService.FILE, body = contents))
                runCatching { waitFor("received") { media.communications.value.single().state == "received" } }
            }
            null
        }.also { endpoints += it }
        media.handle(Answer(fdInvite(e, contents, mandatory = true)))
        waitFor("received") { media.communications.value.single().state == "received" }
        Thread.sleep(300) // the 200 to the binding, and what the client does on it
        assertEquals("received", media.communications.value.single().state)
    }

    @Test fun messagesOfASessionAreHandledInTheOrderTheyCame() = runBlocking {
        val (sds, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        media.handle(Answer(invite(e, "group-sds-session", groupId = group)))
        waitFor("open") { media.session != null }
        sds.accept = { m -> if (m.text == "first") kotlinx.coroutines.delay(300); true }
        for (text in listOf("first", "second", "third")) sdsSend(e, SdsSignalling(1, UUID.randomUUID(), UUID.randomUUID(), sender = bob), text)
        waitFor("three messages") { sds.inbox.value.size == 3 }
        assertEquals(listOf("first", "second", "third"), sds.inbox.value.map { it.text })
    }

    @Test fun communicationsOfferedTogetherAreAllKept() = runBlocking {
        val (_, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        repeat(20) {
            media.clear()
            val before = media.communications.value.size
            val jobs = (1..16).map { scope.launch { media.handle(Answer(invite(e, "one-to-one-sds-session"))) } }
            jobs.forEach { it.join() }
            assertEquals(16, media.communications.value.size - before)
            media.flowLost()
        }
    }

    // Communication release (TS 24.282 §13.2).

    @Test fun communicationReleaseCodec() {
        for (m in listOf(CommunicationRelease(ReleaseType.INTENT_TO_RELEASE, remainingDataQuery = true),
                         CommunicationRelease(ReleaseType.EXTENSION_RESPONSE, extensionAccepted = false),
                         CommunicationRelease(ReleaseType.AUTH_USER_RELEASE_REQUEST)))
            assertEquals(m, CommunicationRelease.decode(m.encode()))
        // Table 15.1.10.1-1: message type, the type octet, then the half-octet IEs.
        assertEquals(listOf(0x0a, 1, 0xb1), CommunicationRelease(ReleaseType.INTENT_TO_RELEASE, true).encode().map { it.toInt() and 0xff })
    }

    private fun releaseInfo(request: SipRequest, message: CommunicationRelease, reason: String? = null): SipRequest {
        val headers = Headers().add("Via", "SIP/2.0/TLS 10.0.0.1;branch=z9hG4bKinfo${UUID.randomUUID()}")
            .add("From", "<sip:mcdata@mcx.test>;tag=srv").add("To", "<$alice>;tag=ours").add("Call-ID", request.callId)
            .add("CSeq", "3 INFO").add("Info-Package", CommunicationRelease.PACKAGE).add("Content-Type", McdataService.SIGNALLING)
        reason?.let { headers.add("Reason", "SIP;cause=200;text=\"$it\"") }
        return SipRequest("INFO", "sip:alice@127.0.0.1", headers, message.encode())
    }

    @Test fun releaseIntentWithQueryIsAnsweredWithTheRemainingData() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val e = PassiveEndpoint().also { endpoints += it }
        val request = invite(e, "one-to-one-sds-session")
        media.handle(Answer(request))
        waitFor("open") { media.session != null }
        val tx = Answer(releaseInfo(request, CommunicationRelease(ReleaseType.INTENT_TO_RELEASE, remainingDataQuery = true), "data limit"))
        assertTrue(media.handle(tx))
        assertEquals(200, tx.responses.single().first)
        assertEquals("release pending: data limit", media.session!!.release)
        // TS 24.282 §13.2.4.2.1 step 2c: the remaining amount in an INFO of its own, a TEXT payload.
        val (parts, _) = server.infos.single()
        assertEquals("0", DataPayload.decode(parts.single { it.mediaType == McdataService.PAYLOAD }.content).payloads.single().text)
        // An authorised user's release request is the server's to make, not to receive: 403.
        val refused = Answer(releaseInfo(request, CommunicationRelease(ReleaseType.AUTH_USER_RELEASE_REQUEST)))
        media.handle(refused)
        assertEquals(403, refused.responses.single().first)
    }

    @Test fun releaseRequestsOfThisUser() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        media.openSession(group, group = true)
        assertEquals(200, media.release("intent", reason = "done", query = true))
        val (parts, headers) = server.infos.single()
        // TS 24.282 §13.2.6.2.2.1: mcdata-info with the client ID, then the COMMUNICATION RELEASE; the Reason.
        assertEquals("urn:uuid:1", info(parts).clientId)
        assertEquals(CommunicationRelease(ReleaseType.INTENT_TO_RELEASE, true),
            CommunicationRelease.decode(parts.single { it.mediaType == McdataService.SIGNALLING }.content))
        assertTrue(headers.contains("Reason" to "SIP;cause=200;text=\"done\""))
        media.release("extend")
        assertEquals(CommunicationRelease(ReleaseType.EXTENSION_REQUEST),
            CommunicationRelease.decode(server.infos.last().first.single().content))
    }

    // TS 24.282 §6.2.8: the priority states (McdataPriority) on the media plane.

    private fun rp(headers: List<Pair<String, String>>) = headers.firstOrNull { it.first == "Resource-Priority" }?.second

    @Test fun aPlainGroupSessionAfterAGrantedEmergencyCarriesTheEmergencyPriority() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        media.openSession(group, group = true, priority = "emergency")
        // §6.2.8.1.1 3)a) / 4): <alert-ind> "false" without an alert.
        assertEquals(false, info(server.invites[0].first).alert)
        assertEquals(2, media.priority.states.mdeg)
        media.close()
        // §9.2.4.2.3 8)e) with §6.2.8.1.2 1): MDEG 2 "in-progress": the next plain session on the group has its priority.
        val c = media.openSession(group, group = true)
        assertEquals("mcpttp.emergency", rp(server.invites[1].second))
        assertNull(info(server.invites[1].first).emergency)
        assertTrue(c.emergency)
        // §6.2.8.1.3 with §6.2.8.1.2: the cancel re-INVITE carries the normal priority; with MDEA 1 no <alert-ind>.
        media.setPriority(emergency = true, enable = false, c = c)
        assertEquals("mcpttp.normal", rp(server.reinviteHeaders.single()))
        assertNull(info(server.reinvites.single()).alert)
        assertEquals(1, media.priority.states.mdeg)
        media.close(c)
        media.openSession(group, group = true)
        assertNull(rp(server.invites[2].second))
    }

    @Test fun aRefusedPriorityRequestResetsTheStates() = runBlocking {
        val server = FakeServer(status = 403)
        val (_, media) = services(server)
        assertTrue(runCatching { media.openSession(group, group = true, priority = "emergency") }.exceptionOrNull() is SdsError)
        // §6.2.8.1.5: MDEGC 1, MDEG 4 -> 1.
        assertEquals(McdataPriority.States(group = group), media.priority.states)
        server.status = 200
        media.openSession(group, group = true)
        assertNull(rp(server.invites[1].second))
    }

    @Test fun anImminentPerilSessionAndAOneToOneEmergencyCancel() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val c = media.openSession(group, group = true, priority = "imminent")
        assertEquals("mcpttp.imminent", rp(server.invites[0].second))
        assertTrue(c.imminentPeril)
        media.close(c)
        media.openSession(group, group = true)
        // §9.2.4.2.3 8)f) with §6.2.8.1.12: MDIG 2.
        assertEquals("mcpttp.imminent", rp(server.invites[1].second))
        media.close()
        // §6.2.8.4.3 -> §6.2.8.3.6: a one-to-one cancel keeps the emergency priority (§6.2.8.3.3, as the Linux client).
        val p = media.openSession(bob, group = false, priority = "emergency")
        assertEquals(3, media.priority.states.mdepc)
        media.setPriority(emergency = true, enable = false, c = p)
        assertEquals("mcpttp.emergency", rp(server.reinviteHeaders.single()))
        assertFalse(p.emergency)
        assertEquals(1, media.priority.states.mdepc)
    }

    @Test fun theImminentPerilLevelIsTheServiceConfigurationsImminentValue() {
        val (_, _) = services(FakeServer())
        val client = lastClient!!
        client.serviceResourcePriorities = mapOf("mcdata" to mapOf("emergency" to "mcpttp.15", "imminent" to "mcpttp.10", "normal" to "mcpttp.0"))
        val peer = ClientMediaPeer(client)
        // TS 24.484 §10.4.2.1: <imminent-peril-resource-priority>, read under the level "imminent".
        assertEquals("mcpttp.10", peer.resourcePriority("imminent_peril"))
        assertEquals("mcpttp.10", peer.resourcePriority("imminent"))
        assertEquals("mcpttp.0", peer.resourcePriority("normal"))
    }

    // TS 24.282 §6.2.8.1.8, §6.2.8.1.6, §6.2.8.3.1: the MCData user profile's rights.

    private val selectedGroup = McdataProfile.Target("UseCurrentlySelectedGroup", null)
    private val anyone = McdataProfile.Target("LocallyDetermined", null)
    /** A profile with the [rights], and every target left to the user. */
    private fun profile(vararg rights: String) = McdataProfile(alice, rights.toSet(), mapOf(McdataProfile.EMERGENCY_GROUP to selectedGroup,
        McdataProfile.IMMINENT_GROUP to selectedGroup, McdataProfile.GROUP_ALERT to selectedGroup,
        McdataProfile.EMERGENCY_PRIVATE to anyone, McdataProfile.PRIVATE_ALERT to anyone))

    @Test fun aPriorityCommunicationTheProfileDoesNotAllowIsNotSent() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        server.profile = profile()
        for (priority in listOf("emergency", "imminent")) {
            assertTrue(runCatching { media.openSession(group, group = true, priority = priority) }.exceptionOrNull() is SdsError)
            assertTrue(runCatching { media.sendFile(group, group = true, name = "a", contents = ByteArray(4), priority = priority) }.exceptionOrNull() is SdsError)
        }
        assertTrue(runCatching { media.openSession(bob, group = false, priority = "emergency") }.exceptionOrNull() is SdsError)
        assertTrue(server.invites.isEmpty() && media.communications.value.isEmpty())
        assertEquals(McdataPriority.States(), media.priority.states)
        assertTrue(media.lastRefusal!!, "allow-emergency-private-call" in media.lastRefusal!!)
        // The upgrade of an open session, and the cancellations.
        val c = media.openSession(group, group = true)
        assertTrue(runCatching { media.setPriority(emergency = true, enable = true, c = c) }.exceptionOrNull() is SdsError)
        server.profile = profile("allow-imminent-peril-call")
        media.setPriority(emergency = false, enable = true, c = c)
        assertTrue(runCatching { media.setPriority(emergency = false, enable = false, c = c) }.exceptionOrNull() is SdsError)
        assertEquals(1, server.reinvites.size)
        assertEquals(2, media.priority.states.mdig)
    }

    @Test fun anAlertTheProfileDoesNotAllowIsLeftOutOfTheEmergencyRequest() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        media.alertLocation = { org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0) }
        server.profile = profile("allow-emergency-group-call")
        media.openSession(group, group = true, priority = "emergency", alert = true)
        // TS 24.282 §6.2.8.1.1 3), 4): neither "true" nor "false", no location; the emergency goes on.
        assertEquals(true, info(server.invites.single().first).emergency)
        assertNull(info(server.invites.single().first).alert)
        assertTrue(server.invites.single().first.none { "location" in it.mediaType })
        assertEquals(1, media.priority.states.mdea)
        assertTrue("allow-activate-emergency-alert" in media.lastRefusal!!)
    }

    @Test fun oneToOneDataTheProfileDoesNotAllowIsNotSent() = runBlocking {
        val server = FakeServer()
        val (sds, _) = services(server)
        lastClient!!.mcdataProfile = profile()
        // TS 24.282 §11.1 1): <allow-transmit-data>.
        assertTrue("allow-transmit-data" in runCatching { sds.send(bob, "x".repeat(300), group = false) }.exceptionOrNull()!!.message!!)
        assertTrue("allow-transmit-data" in runCatching { McdataTransmission.fd(lastClient!!, bob, false, 10) }.exceptionOrNull()!!.message!!)
        assertTrue(server.invites.isEmpty())
        lastClient!!.mcdataProfile = profile("allow-transmit-data")
        sds.send(bob, "x".repeat(300), group = false)
        assertEquals(1, server.invites.size)
    }

    @Test fun anMcdataAlertTheProfileDoesNotAllowIsNotSent() = runBlocking {
        services(FakeServer())
        val client = lastClient!!
        val alerts = org.openmcx.client.alert.EmergencyAlerts(client, org.openmcx.client.location.LocationService.MCDATA, "sip:mcdata@mcx.test", alice)
        val where = org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0)
        client.mcdataProfile = profile()
        suspend fun refusal(on: Boolean, of: String? = null) =
            (runCatching { alerts.send(group, on, where, of) }.exceptionOrNull() as? org.openmcx.client.alert.AlertError)?.status
        // TS 24.282 §16.2.1.1 p2, §16.2.1.2: told, nothing sent, MDEA 1.
        assertEquals(403, refusal(true)); assertEquals(403, refusal(false)); assertEquals(403, refusal(false, bob))
        assertFalse(alerts.inEmergencyState())
        client.mcdataProfile = profile("allow-activate-emergency-alert", "allow-cancel-emergency-alert")
        // Authorised: the request is made (this client is offline, so it fails otherwise); another user's alert needs its own right.
        assertFalse(refusal(true) == 403); assertFalse(refusal(false) == 403); assertEquals(403, refusal(false, bob))
    }

    /** TS 24.282 §16.2.1.1 p3 (D31): the group of an MCData alert. */
    @Test fun theGroupOfAnAlert() = runBlocking {
        val server = FakeServer()
        val (sds, _) = services(server)
        val client = lastClient!!
        val alerts = org.openmcx.client.alert.EmergencyAlerts(client, org.openmcx.client.location.LocationService.MCDATA, "sip:mcdata@mcx.test", alice)
        assertNull(alerts.alertTarget(null))
        sds.send(group, "y".repeat(500), group = true)
        assertEquals(group, alerts.alertTarget(null))
        // An entry without <uri-entry> names none.
        client.mcdataProfile = profile()
        assertEquals(group, alerts.alertTarget(null))
        client.mcdataProfile = McdataProfile(targets = mapOf(McdataProfile.GROUP_ALERT to McdataProfile.Target("DedicatedGroup", "sip:a@mcx.test")))
        assertEquals("sip:a@mcx.test", alerts.alertTarget(null))
        assertEquals("sip:b@mcx.test", alerts.alertTarget("sip:b@mcx.test"))
    }

    /** TS 24.282 §24.2.2.1.1 p1 (D26): no ad hoc group communication the service configuration does not allow. */
    @Test fun anAdhocCommunicationNeedsTheServiceConfiguration() = runBlocking {
        fun document(ext: String) = "<service-configuration-info xmlns=\"urn:3gpp:ns:mcdataServiceConfig:1.0\"><service-configuration-params domain=\"mcx.test\">" +
            "<on-network><anyExt>$ext</anyExt></on-network></service-configuration-params></service-configuration-info>"
        fun support(value: String) = org.openmcx.client.documents.ServiceConfig.mcdataAdhocSupport(document(
            "<adhoc-group-data-comn><allow-adhoc-group-data-comn-support>$value</allow-adhoc-group-data-comn-support></adhoc-group-data-comn>"))
        assertTrue(support("true")); assertFalse(support("false"))
        assertFalse(org.openmcx.client.documents.ServiceConfig.mcdataAdhocSupport(document("")))
        val server = FakeServer()
        val (_, media) = services(server)
        server.adhocSupported = false
        val target = "adhoc=$bob"
        assertTrue(runCatching { media.openSession(target, group = false) }.exceptionOrNull() is SdsError)
        assertTrue(runCatching { media.sendStandalone(target, "x", group = false) }.exceptionOrNull() is SdsError)
        assertTrue(runCatching { media.sendFile(target, group = false, name = "a", contents = ByteArray(4)) }.exceptionOrNull() is SdsError)
        assertTrue(server.invites.isEmpty() && media.communications.value.isEmpty())
        server.adhocSupported = null
        media.openSession(target, group = false)
        assertEquals(1, server.invites.size)
    }

    private val locationType = "application/vnd.3gpp.mcdata-location-info+xml"

    /** TS 24.282 §6.2.7.1 3)a), 7) (D17), §6.2.8.1.3 (D16): an alert with the upgrade of a group session, and cancelled with it. */
    @Test fun aGroupSessionUpgradedWithAnAlertAndCancelledWithIt() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        media.alertLocation = { org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0) }
        val gone = CopyOnWriteArrayList<String>()
        media.onAlertCancelled = { g, of, _ -> gone += "$g $of" }
        val c = media.openSession(group, group = true)
        media.setPriority(emergency = true, enable = true, c = c, alert = true)
        assertEquals(true, info(server.reinvites[0]).alert)
        assertTrue(server.reinvites[0].any { it.mediaType == locationType })
        assertEquals(3, media.priority.states.mdea)
        // §6.2.8.1.1 4): with the alert up, a new emergency says nothing about it.
        media.setPriority(emergency = true, enable = false, c = c)
        assertNull(info(server.reinvites[1]).alert)
        media.setPriority(emergency = true, enable = true, c = c)
        assertNull(info(server.reinvites[2]).alert)
        assertEquals(3, media.priority.states.mdea)
        // The user may not cancel the alert: told; the emergency alone is cancelled.
        server.profile = profile("allow-emergency-group-call")
        media.setPriority(emergency = true, enable = false, c = c, cancelAlert = true)
        assertNull(info(server.reinvites[3]).alert)
        assertTrue("allow-cancel-emergency-alert" in media.lastRefusal!!)
        server.profile = null
        media.setPriority(emergency = true, enable = true, c = c)
        media.setPriority(emergency = true, enable = false, c = c, cancelAlert = true)
        assertEquals(false, info(server.reinvites[5]).alert)
        assertEquals(1, media.priority.states.mdea)
        assertEquals(listOf("$group $alice"), gone.toList())
    }

    /** TS 24.282 §6.2.8.3.2 3), §6.2.8.4.4, §6.2.8.3.6, §6.2.8.3.7 (D21, D22): a one-to-one emergency with an alert. */
    @Test fun aOneToOneEmergencyWithAnAlert() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        media.alertLocation = { org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0) }
        val c = media.openSession(bob, group = false, priority = "emergency", alert = true)
        assertEquals(true, info(server.invites.single().first).alert)
        assertTrue(server.invites.single().first.any { it.mediaType == locationType })
        assertEquals(3, media.priority.states.mdpea)
        media.setPriority(emergency = true, enable = false, c = c, cancelAlert = true)
        assertEquals(false, info(server.reinvites[0]).alert)
        assertEquals(1, media.priority.states.mdpea)
        media.setPriority(emergency = true, enable = true, c = c, alert = true)
        assertEquals(true, info(server.reinvites[1]).alert)
        assertTrue(server.reinvites[1].any { it.mediaType == locationType })
        // §6.2.8.3.7: the package is g.3gpp.mcdatainfo there.
        media.priority.privateChange(false, cancelAlert = true)
        val (type, body) = Multipart.encode(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(alert = true).encode().toByteArray())))
        val tx = Answer(SipRequest("INFO", "sip:alice@127.0.0.1", Headers().add("Via", "SIP/2.0/TLS 10.0.0.1;branch=z9hG4bKinfo")
            .add("From", "<sip:mcdata@mcx.test>;tag=rt").add("To", "<$alice>;tag=lt").add("Call-ID", "c1@x").add("CSeq", "3 INFO")
            .add("Info-Package", "g.3gpp.mcdatainfo").add("Content-Type", type), body))
        assertEquals(4, media.priority.states.mdpea)
        assertTrue(media.handle(tx))
        assertEquals(200, tx.responses.single().first)
        assertEquals(3, media.priority.states.mdpea)
        // An alert the profile does not allow: no <alert-ind>, the emergency goes on.
        media.close(c)
        server.profile = profile("allow-emergency-private-call")
        media.openSession(bob, group = false, priority = "emergency", alert = true)
        assertEquals(true, info(server.invites[1].first).emergency); assertNull(info(server.invites[1].first).alert)
    }

    /** TS 24.282 §6.2.8.4.2 2)a)iii) (D23): the user told whose alert was cancelled. */
    @Test fun theUserIsToldWhoseAlertWasCancelled() = runBlocking {
        val (_, media) = services(FakeServer())
        val told = CopyOnWriteArrayList<String>()
        media.listener = object : MediaListener {
            override fun alertCancelled(communication: MediaCommunication, originator: String, by: String?) { told += "$originator by $by" }
        }
        val request = invite(PassiveEndpoint().also { endpoints += it }, "one-to-one-sds-session")
        media.handle(Answer(request))
        waitFor("open") { media.session != null }
        val base = McdataInfo(requestType = "one-to-one-sds-session", callingUserId = bob)
        media.handle(Answer(groupReinvite(request, base.copy(emergency = true))))
        media.handle(Answer(groupReinvite(request, base.copy(emergency = false))))
        assertTrue(told.isEmpty())
        media.handle(Answer(groupReinvite(request, base.copy(emergency = false, alert = false, originatedBy = alice))))
        assertEquals(listOf("$alice by $bob"), told.toList())
    }

    private fun groupReinvite(request: SipRequest, info: McdataInfo): SipRequest {
        val (type, body) = Multipart.encode(listOf(Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray())))
        return SipRequest("INVITE", "sip:alice@127.0.0.1", Headers().add("Via", "SIP/2.0/TLS 10.0.0.1;branch=z9hG4bKre${UUID.randomUUID()}")
            .add("From", "<sip:mcdata@mcx.test>;tag=srv").add("To", "<$alice>;tag=ours").add("Call-ID", request.callId)
            .add("CSeq", "2 INVITE").add("Content-Type", type), body)
    }

    @Test fun theServersGroupReinviteSetsTheInProgressStateAndAnswersWithTheMcdataIcsi() = runBlocking {
        val (_, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        val request = invite(e, "group-sds-session", groupId = group)
        media.handle(Answer(request))
        waitFor("open") { media.session != null }
        val tx = Answer(groupReinvite(request, McdataInfo(requestType = "group-sds-session", callingUserId = bob, callingGroupId = group,
            emergency = true, alert = true)))
        assertTrue(media.handle(tx))
        val (status, _, extra) = tx.responses.single()
        assertEquals(200, status)
        // TS 24.282 §6.2.7.4 7)-8): the g.3gpp.mcdata media feature tag and the MCData ICSI.
        val contact = extra.single { it.first == "Contact" }.second
        assertTrue(contact, contact.endsWith(";+g.3gpp.mcdata;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCDATA)}\""))
        assertEquals(2, media.priority.states.mdeg)
        assertEquals(bob, media.priority.states.groupAlertOriginator)
        assertTrue(media.session!!.emergency)
    }

    @Test fun theSipInfoOfAPriorityGroupCommunicationCorrectsTheStates() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val c = media.openSession(group, group = true, priority = "imminent")
        // TS 24.282 §6.2.8.1.13 3): the imminent peril request carried at the emergency level.
        val (type, body) = Multipart.encode(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(emergency = true, imminentPeril = false).encode().toByteArray())))
        val infoRequest = SipRequest("INFO", "sip:alice@127.0.0.1", Headers().add("Via", "SIP/2.0/TLS 10.0.0.1;branch=z9hG4bKinfo")
            .add("From", "<sip:mcdata@mcx.test>;tag=rt").add("To", "<$alice>;tag=lt").add("Call-ID", "c1@x").add("CSeq", "3 INFO")
            .add("Info-Package", "g.3gpp.mcdata-info").add("Content-Type", type), body)
        val tx = Answer(infoRequest)
        assertTrue(media.handle(tx))
        assertEquals(200, tx.responses.single().first)
        assertEquals(2, media.priority.states.mdeg); assertEquals(1, media.priority.states.mdig)
        assertTrue(c.emergency); assertFalse(c.imminentPeril)
    }

    @Test fun theSignallingPlaneLimitIsTheServiceConfigurations() = runBlocking {
        val server = FakeServer()
        val (sds, _) = services(server)
        // TS 24.282 §9.2.1.1 2)b) with TS 24.484 §10.4.2.1 2b): <max-payload-size-sds-cplane-bytes> 0 forces the media plane.
        lastClient!!.mcdataTxLimits = McdataTxLimits(maxPayloadSizeSdsCplane = 0)
        sds.send(bob, "abcdEFGH", group = false)
        assertEquals("one-to-one-sds", info(server.invites.single().first).requestType)
        // TS 24.282 §11.1 3): above <max-data-size-sds-bytes> a one-to-one SDS is not sent at all.
        lastClient!!.mcdataTxLimits = McdataTxLimits(maxDataSizeSds = 20)
        assertTrue(runCatching { sds.send(bob, "This SDS is longer than twenty octets.!", group = false) }.exceptionOrNull() is SdsError)
        assertEquals(1, server.invites.size)
    }

    @Test fun aOneToOneFileAboveTheServiceLimitIsNotOffered() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        // The ClientMediaPeer's check on the client (TS 24.282 §11.1 4)): McdataTransmission.fd.
        lastClient!!.mcdataTxLimits = McdataTxLimits(maxDataSizeFd = 100)
        assertTrue(runCatching { McdataTransmission.fd(lastClient!!, bob, false, 18000) }.exceptionOrNull() is SdsError)
        McdataTransmission.fd(lastClient!!, bob, false, 58)
        assertTrue(server.invites.isEmpty() && media.communications.value.isEmpty())
    }

    // TS 24.282 §6.2.2.1 (DATA PAYLOAD) 2), TS 33.180 §8.3, §8.4: the called party's SDS in a protected session.

    /** The DATA PAYLOAD of the next session SDS received at [e]. */
    private fun sentPayload(e: PassiveEndpoint): ByteArray {
        var m = e.next()
        while (m.contentType?.startsWith("multipart/") != true) m = e.next()
        return msrpParts(m).first { it.mediaType == McdataService.PAYLOAD }.content
    }

    @Test fun theCalledPartysOneToOneSessionSdsIsProtectedWithThePck() = runBlocking {
        val keys = ProtectionFixture()
        val server = FakeServer().also { it.protection = keys.alice }
        val (_, media) = services(server)
        val (pck, message) = keys.bob.pckFor(keys.aliceId)
        // §9.2.4.2.4 3)e): the PCK of the offer's a=key-mgmt; then (RFC 4567 absent) the context already shared.
        for (keyMgmt in listOf(message, null)) {
            val e = PassiveEndpoint().also { endpoints += it }
            val tx = Answer(invite(e, "one-to-one-sds-session", from = keys.bobId, sdpExtra = { it.copy(keyMgmt = keyMgmt) }))
            media.handle(tx)
            assertEquals(200, tx.responses.single().first)
            waitFor("open") { media.session != null }
            val sent = media.sessionSend("secret")
            assertEquals(pck.csbId, sent.dppkId)
            val payload = sentPayload(e)
            assertEquals("secret", DataPayload.decode(keys.bob.open(payload, keys.aliceId, null)).payloads.single().text)
            media.close()
        }
    }

    @Test fun theCalledPartysGroupSessionSdsIsProtectedWithTheGmk() = runBlocking {
        val keys = ProtectionFixture().also { it.addGmk(group) }
        val (_, media) = services(FakeServer().also { it.protection = keys.alice })
        val e = PassiveEndpoint().also { endpoints += it }
        media.handle(Answer(invite(e, "group-sds-session", from = keys.bobId, groupId = group)))
        waitFor("open") { media.session != null }
        media.sessionSend("secret")
        assertEquals("secret", DataPayload.decode(keys.bob.open(sentPayload(e), keys.aliceId, group)).payloads.single().text)
    }

    @Test fun aSessionSdsWithoutItsKeyIsNotSentInTheClear() = runBlocking {
        val keys = ProtectionFixture()
        val (sds, media) = services(FakeServer().also { it.protection = keys.alice })
        for (groupId in listOf(null, group)) {
            val e = PassiveEndpoint().also { endpoints += it }
            media.handle(Answer(invite(e, if (groupId == null) "one-to-one-sds-session" else "group-sds-session", from = keys.bobId, groupId = groupId)))
            waitFor("open") { media.session != null }
            e.next() // the binding SEND
            assertTrue(runCatching { media.sessionSend("secret") }.exceptionOrNull() is SdsError)
            assertNull(e.received.poll(200, java.util.concurrent.TimeUnit.MILLISECONDS))
            assertTrue(sds.outbox.value.isEmpty())
            media.close()
        }
    }

    /** TS 24.282 §6.2.8.4.2: a re-INVITE without <emergency-ind> changes nothing; "false" ends the emergency. */
    @Test fun aOneToOneReinviteWithoutEmergencyIndKeepsTheEmergency() = runBlocking {
        val (_, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        val request = invite(e, "one-to-one-sds-session")
        media.handle(Answer(request))
        waitFor("open") { media.session != null }
        val base = McdataInfo(requestType = "one-to-one-sds-session", callingUserId = bob)
        suspend fun reinvite(info: McdataInfo) { assertTrue(media.handle(Answer(groupReinvite(request, info)))) }
        reinvite(base.copy(emergency = true, alert = true))
        val emergency = media.priority.states
        assertEquals(2, emergency.mdepp)
        assertEquals(bob, emergency.privateAlertOriginator)
        reinvite(base)
        assertTrue(media.session!!.emergency)
        assertEquals(emergency, media.priority.states)
        reinvite(base.copy(emergency = false))
        assertFalse(media.session!!.emergency)
        assertEquals(1, media.priority.states.mdepp)
    }

    private fun listen(sds: McdataService): List<String> = CopyOnWriteArrayList<String>().also { got ->
        sds.listener = object : SdsListener {
            override fun received(message: ReceivedSds) { got += "user ${message.text}" }
            override fun forApplication(message: ReceivedSds) { got += "application ${message.text}" }
        }
    }

    /** TS 24.282 §9.2.1.2 6)-8): an SDS for a known application goes to it, for an unknown one it is discarded; the user sees neither. */
    @Test fun anSdsForAnApplicationGoesToItOrIsDiscarded() = runBlocking {
        val (sds, media) = services(FakeServer())
        val got = listen(sds)
        sds.applications.ids = setOf(7); sds.applications.extended = setOf("urn:app:map")
        val e = PassiveEndpoint().also { endpoints += it }
        media.handle(Answer(invite(e, "one-to-one-sds-session")))
        waitFor("open") { media.session != null }
        e.next()
        fun signalling(app: Int?, ext: String?) = SdsSignalling(1, UUID.randomUUID(), UUID.randomUUID(), applicationId = app,
            disposition = DispositionRequest.DELIVERY, extendedApplicationId = ext?.let(ExtendedApplicationId::of))
        for ((app, ext) in listOf(8 to null, null to "urn:app:other", 7 to "urn:app:other"))
            sds.received(McdataInfo(callingUserId = bob), signalling(app, ext), DataPayload(listOf(Payload.text("unknown"))))
        assertTrue(sds.inbox.value.isEmpty())
        for ((app, ext) in listOf(7 to null, null to "urn:app:map")) {
            val known = signalling(app, ext)
            sdsSend(e, known, "data $app")
            e.next()
            // §6.2.3.1 9): the notification carries the identifiers back.
            val notice = SdsNotification.decode(e.next().body)
            assertEquals(known.messageId, notice.messageId)
            assertEquals(app, notice.applicationId)
            assertEquals(known.extendedApplicationId, notice.extendedApplicationId)
        }
        sdsSend(e, signalling(null, null), "hello")
        waitFor("delivered") { got.size == 3 }
        assertEquals(listOf("application data 7", "application data null", "user hello"), got)
        assertEquals(listOf("in $bob: hello"), media.session!!.messages.toList())
    }

    /** TS 24.282 §10.2.1.2.2 5), 6) with §10.2.5.2.4 1)c): a media plane file for an unknown application is refused, not offered to the user. */
    @Test fun aMediaPlaneFileForAnUnknownApplicationIsRefused() = runBlocking {
        val server = FakeServer()
        val (sds, media) = services(server)
        val e = PassiveEndpoint().also { endpoints += it }
        fun offer() = Answer(fdInvite(e, ByteArray(10) { 1 }, mandatory = true, completion = true, applicationId = 7))
        val refused = offer()
        media.handle(refused)
        assertEquals(480, refused.responses.single().first)
        assertTrue(media.communications.value.isEmpty())
        sds.applications.ids = setOf(7)
        val taken = offer()
        media.handle(taken)
        assertEquals(200, taken.responses.single().first)
        assertTrue(media.communications.value.single().forApplication)
        e.next()
        e.send(MsrpMessage("f1", method = "SEND", toPath = listOf(e.clientUri!!), fromPath = listOf(e.uri), messageId = "file",
            byteRange = ByteRange(1, 10, 10), contentType = McdataMediaService.FILE, body = ByteArray(10) { 1 }))
        // §6.2.3.2 6)d): the completion names the application.
        waitFor("COMPLETED") { server.fdMessages.isNotEmpty() }
        assertEquals(7, FdNotification.decode(server.fdMessages.single().first { it.mediaType == McdataService.SIGNALLING }.content).applicationId)
    }

    /** TS 24.282 §6.2.2.3 3), 5), 7): the conversation, the message replied to and the application of a media plane file. */
    @Test fun aMediaPlaneFileCarriesItsConversationReplyAndApplication() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val ids = MessageIds(UUID.randomUUID(), UUID.randomUUID(), 7, ExtendedApplicationId.of("urn:app:map"))
        val c = media.sendFile(bob, group = false, name = "a.bin", contents = ByteArray(10), ids = ids)
        val s = FdSignalling.decode(server.invites.single().first.first { it.mediaType == McdataService.SIGNALLING }.content, mediaPlane = true)
        assertEquals(ids, MessageIds(s.conversationId, s.inReplyTo, s.applicationId, s.extendedApplicationId))
        assertEquals(ids.conversationId, c.conversationId)
    }

    /** TS 24.282 §9.2.1.2 3), 4): a new conversation, a new message in it, a reply associated with a message of the thread. */
    @Test fun receivedMessagesFormConversationThreads() = runBlocking {
        val (sds, _) = services(FakeServer())
        val conversation = UUID.randomUUID()
        val (first, second, third, stray) = List(4) { UUID.randomUUID() }
        suspend fun receive(id: UUID, reply: UUID?) {
            sds.received(McdataInfo(callingUserId = bob), SdsSignalling(1, conversation, id, inReplyTo = reply), DataPayload(listOf(Payload.text("x"))))
        }
        receive(first, null); receive(second, null); receive(third, first); receive(stray, UUID.randomUUID())
        assertEquals(listOf(true, false, false, false), sds.inbox.value.map { it.thread!!.newConversation })
        assertTrue(sds.inbox.value.all { it.thread!!.first == first })
        assertEquals(listOf(false, false, true, false), sds.inbox.value.map { it.thread!!.inReplyToKnown })
        assertEquals(listOf(first, second, third, stray), sds.threads.all()[conversation]!!.map { it.messageId })
    }

    @Test fun threadsAreBounded() {
        val threads = McdataThreads()
        val ids = List(65) { UUID.randomUUID() }
        ids.forEach { threads.add(it, UUID.randomUUID()) }
        assertEquals(ids.drop(1).toSet(), threads.all().keys)
        repeat(60) { threads.add(ids.last(), UUID.randomUUID()) }
        assertEquals(50, threads.all()[ids.last()]!!.size)
    }

    /** TS 24.282 §6.2.2.1 2), 3): the called party's SDS goes on in the conversation of the first message of the session. */
    @Test fun theCalledPartysSessionSdsStaysInTheConversation() = runBlocking {
        val (sds, media) = services(FakeServer())
        val e = PassiveEndpoint().also { endpoints += it }
        media.handle(Answer(invite(e, "one-to-one-sds-session")))
        waitFor("open") { media.session != null }
        e.next()
        val signalling = SdsSignalling(1, UUID.randomUUID(), UUID.randomUUID())
        sdsSend(e, signalling, "hello")
        waitFor("received") { sds.inbox.value.size == 1 }
        sdsSend(e, SdsSignalling(1, UUID.randomUUID(), UUID.randomUUID()), "another")
        waitFor("received") { sds.inbox.value.size == 2 }
        val sent = media.sessionSend("answer")
        assertEquals(signalling.conversationId, sent.conversationId)
        assertEquals(listOf(signalling.messageId, sent.messageId), sds.threads.all()[signalling.conversationId]!!.map { it.messageId })
    }

    private fun sentSignalling(e: PassiveEndpoint): List<Part> {
        var m = e.next()
        while (m.contentType?.startsWith("multipart/") != true) m = e.next()
        return msrpParts(m)
    }

    /** TS 24.582 §6.1.2.4 with TS 24.282 §6.2.2.1 3)-7): a session SDS in reply to a message, for an application. */
    @Test fun aSessionSdsMayReplyAndNameAnApplication() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val c = media.openSession(bob, group = false)
        val ids = MessageIds(inReplyTo = UUID.randomUUID(), applicationId = 7, extendedApplicationId = ExtendedApplicationId.of("map"))
        val sent = media.sessionSend("hello", ids = ids)
        val s = SdsSignalling.decode(sentSignalling(server.endpoint!!)[0].content)
        assertEquals(ids.copy(conversationId = c.conversationId), MessageIds(s.conversationId, s.inReplyTo, s.applicationId, s.extendedApplicationId))
        assertEquals(ids.inReplyTo, sent.inReplyTo)
    }

    /** TS 24.282 §9.2.1.1 2)b): over the media plane the SDS keeps its content type, reply and application; an ad hoc group's too. */
    @Test fun anSdsSentOverTheMediaPlaneKeepsWhatItCarries() = runBlocking {
        val reply = UUID.randomUUID(); val conversation = UUID.randomUUID(); val map = ExtendedApplicationId.of("map")
        for (target in listOf(bob, AdhocTarget.PREFIX + bob)) {
            val server = FakeServer()
            val (sds, _) = services(server)
            // The service configuration's limit, not the provisioning's (100), for an ad hoc group too.
            lastClient!!.mcdataTxLimits = McdataTxLimits(maxPayloadSizeSdsCplane = 10)
            sds.send(target, "https://mcx.test/a", false, conversationId = conversation, inReplyTo = reply, payloadType = PayloadType.HYPERLINKS,
                applicationId = 7, extendedApplicationId = map)
            val (signalling, payload) = sentSignalling(server.endpoint!!)
            val s = SdsSignalling.decode(signalling.content)
            assertEquals(MessageIds(conversation, reply, 7, map), MessageIds(s.conversationId, s.inReplyTo, s.applicationId, s.extendedApplicationId))
            assertEquals(PayloadType.HYPERLINKS, DataPayload.decode(payload.content).payloads.single().type)
        }
    }

    private val transmissionFailed = listOf("Reason" to "SIP;cause=480;text=\"transmission failed\"")

    /** TS 24.282 §9.2.3.2.3, §9.2.4.2.3, §10.2.5.2.3, "not sent successfully": the originator's BYE with the Reason, the user told. */
    @Test fun aRefusedSendReleasesTheCommunicationOfItsOriginator() = runBlocking {
        val sends = listOf<suspend (McdataMediaService) -> Unit>(
            { it.sendStandalone(bob, "hello", group = false) },
            { it.openSession(group, group = true, priority = "emergency"); it.sessionSend("hello") },
            { it.sendFile(group, group = true, name = "a.bin", contents = ByteArray(10), priority = "emergency") })
        for (send in sends) {
            val server = FakeServer().also { it.refuse = { m -> if (m.body.isEmpty()) null else 413 } }
            val (sds, media) = services(server)
            val error = runCatching { send(media) }.exceptionOrNull()
            assertTrue("$error", error is SdsError && error.message!!.contains("413"))
            assertEquals(transmissionFailed, server.byes.single())
            assertEquals("failed", media.communications.value.single().state)
            assertTrue(sds.outbox.value.isEmpty())
            // §6.2.8.1.17: released, the emergency communication is over.
            assertEquals(1, media.priority.states.mdegc)
        }
    }

    /** In a session this client was invited to, a refused SEND is only reported: the session stays. */
    @Test fun aRefusedSendLeavesTheSessionThisClientWasInvitedTo() = runBlocking {
        val server = FakeServer()
        val (_, media) = services(server)
        val e = PassiveEndpoint { m -> if (m.body.isEmpty()) null else 413 }.also { endpoints += it }
        media.handle(Answer(invite(e, "one-to-one-sds-session")))
        waitFor("open") { media.session != null }
        assertTrue(runCatching { media.sessionSend("hello") }.exceptionOrNull() is SdsError)
        assertTrue(media.session!!.open)
        assertTrue(server.byes.isEmpty())
    }

    private fun krr(keys: ProtectionFixture, receivers: String, initiator: String = keys.aliceId) = SipResponse(488, "Not Acceptable Here",
        Headers().add("Content-Type", "application/vnd.3gpp.kmsredirectresponse+xml"),
        ("<KmsRedirectResponse xmlns=\"urn:3gpp:ns:mcsecKMSKRR:1.0\" Version=\"1.0.0\"><KRRCreatorUri>sip:mcdata@mcx.test</KRRCreatorUri>" +
            "<InitiatorUri>$initiator</InitiatorUri><InitiatorKmsUri>${keys.kmsUri}</InitiatorKmsUri><ReceiverUri>${keys.bobId}</ReceiverUri>" +
            "<ReceiverKmsUri>other.kms</ReceiverKmsUri><InitiatorKmsList><ANY/></InitiatorKmsList>" +
            "<ReceiverKmsList>$receivers</ReceiverKmsList></KmsRedirectResponse>").toByteArray())

    /** TS 33.180 §5.2.8.2.5 (TS 24.282 §9.2.4.2.4 3)d)): a KMS Redirect Response to the PCK: a new I_MESSAGE under the KMSs selected, once. */
    @Test fun aKmsRedirectResponseIsFollowedByANewPck() = runBlocking {
        val keys = ProtectionFixture()
        val server = FakeServer().also { it.protection = keys.alice; it.userId = keys.aliceId }
        val (_, media) = services(server)
        val home = "<KmsUri>${keys.kmsUri}</KmsUri>"
        server.refusals += krr(keys, "<KmsUri>foreign.kms</KmsUri>$home")
        media.openSession(keys.bobId, group = false)
        media.sessionSend("secret")
        val offers = server.invites.map { sdp(it.first).keyMgmt!! }
        assertEquals(2, offers.size)
        assertFalse(offers[0] == offers[1])
        // The second PCK is the one the session is protected with.
        keys.bob.acceptPck(offers[1], keys.aliceId)
        assertEquals("secret", DataPayload.decode(keys.bob.open(sentPayload(server.endpoint!!), keys.aliceId, null)).payloads.single().text)
        media.close()
        // A protected file is sealed again, its selector with it.
        keys.alice.forget(keys.bobId)
        server.refusals += krr(keys, "<ANY/>")
        val contents = ByteArray(500) { it.toByte() }
        media.sendFile(keys.bobId, group = false, name = "a.bin", contents = contents)
        val offer = sdp(server.invites.last().first)
        val e = server.endpoint!!
        e.next()
        val file = e.next().body
        assertEquals(FdService.sha256Bytes(file), FileMetadata.parse("file-selector:${offer.fileSelector}").sha256)
        keys.bob.acceptPck(offer.keyMgmt!!, keys.aliceId)
        assertEquals(contents.toList(), keys.bob.openFile(file, keys.aliceId, null).toList())
    }

    /** §5.2.8.2.5 1.d, 2.d: no acceptable KMS, another's MIKEY message, or a second redirect: the communication fails. */
    @Test fun aKmsRedirectResponseWithoutAnAcceptableKmsFailsTheCommunication() = runBlocking {
        val keys = ProtectionFixture()
        val home = "<KmsUri>${keys.kmsUri}</KmsUri>"
        val unknown = krr(keys, "<KmsUri>foreign.kms</KmsUri>")
        for ((refusals, invites) in listOf(listOf(unknown) to 1, listOf(krr(keys, home, initiator = bob)) to 1, listOf(krr(keys, home), krr(keys, home)) to 2)) {
            val server = FakeServer().also { it.protection = keys.alice; it.userId = keys.aliceId; it.refusals += refusals }
            val (_, media) = services(server)
            assertEquals(488, (runCatching { media.openSession(keys.bobId, group = false) }.exceptionOrNull() as SdsError).status)
            assertEquals(invites, server.invites.size)
            assertEquals("refused", media.communications.value.single().state)
            // The callee never got the PCK: it is not shared.
            assertNull(keys.alice.sharedPck(keys.bobId))
        }
    }
}
