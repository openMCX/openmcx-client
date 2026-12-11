//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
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
import org.openmcx.client.mcvideo.EmergencyLocation
import org.openmcx.client.msrp.MsrpMessage
import org.openmcx.client.msrp.PassiveEndpoint
import org.openmcx.client.msrp.SocketMsrpConnector
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.util.UUID
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

/**
 * The MCData pre-established session (TS 24.282 §18.3, §9.2.5; TS 24.582 §12) against a fake participating MCData
 * function that behaves as openmcs-server's src/mcdata/pre_established.cpp: it answers "passive" and keeps listening on
 * the session's MSRP URI, the client connecting anew for each communication.
 */
class PreEstablishedTest {
    private val alice = "sip:alice.mcdata@mcx.test"
    private val bob = "sip:bob.mcdata@mcx.test"
    private val group = "sip:operations@mcx.test"
    private val sessionUri = "sip:mcdata-session@mcx.test;mcdata-pre-session=ab12"
    private val adhocGroup = "sip:adhoc-1@mcx.test"
    private val focus = "sip:mcdata-session@mcx.test;session=77"
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val endpoint = PassiveEndpoint()

    @After fun close() = endpoint.close()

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

    /** What the client answered to one of the function's requests. */
    class Answer(val status: Int, val body: ByteArray, val contentType: String?, val headers: List<Pair<String, String>>) {
        val sdp get() = MsrpMedia.parse(String(body))
    }

    private inner class Tx(override val request: SipRequest) : MediaInvite {
        val answered = CompletableDeferred<Answer>()
        override val localTag = "lt"
        override suspend fun respond(status: Int, body: ByteArray, contentType: String?, extra: List<Pair<String, String>>) {
            answered.complete(Answer(status, body, contentType, extra))
        }
    }

    /** The participating function: the session's INVITE, its REFERs, its re-INVITEs and BYE. */
    private inner class Function : McdataMediaPeer {
        lateinit var media: McdataMediaService
        val invites = CopyOnWriteArrayList<Pair<List<Part>, List<Pair<String, String>>>>()
        val refers = CopyOnWriteArrayList<Triple<String, List<Part>, List<Pair<String, String>>>>()
        val reinvites = CopyOnWriteArrayList<Pair<List<Part>, List<Pair<String, String>>>>()
        val byes = CopyOnWriteArrayList<Dialog>()
        val answers = CopyOnWriteArrayList<Answer>()
        var inviteStatus = 200
        /** The function answers the session "a=setup:active" and connects to the client for each communication. */
        var active = false
        /**
         * Active: the function connects when it handles the REFER, before its "establish-success" re-INVITE (as
         * openmcs-server's pre_session_attach does), rather than after it.
         */
        var connectEarly = false
        /** Active, to an msrps session: the function connects as the TLS client of this context (RFC 4975 §14). */
        var tls: javax.net.ssl.SSLContext? = null
        var referStatus = 200
        var reinviteStatus = 200
        var sessionExpires: String? = null
        /** What the function does after a REFER that starts a communication: the re-INVITE state it sends, or none. */
        var outcome: String? = "establish-success"
        var grant = McdataInfo()
        private var adhocCommunication = false
        private val cseq = AtomicInteger(10)
        override var protection: McdataProtection? = null
        override val userId = alice
        override val clientId = "urn:uuid:1"
        override fun localAddress() = "127.0.0.1"
        override fun contact(feature: String) = "<sip:alice@127.0.0.1;transport=tls>;+g.3gpp.mcdata.$feature"
        override fun resourcePriority(level: String) = "mcdatap.$level"
        override suspend fun invite(parts: List<Part>, headers: List<Pair<String, String>>): Pair<SipResponse, Dialog?> {
            invites += parts to headers
            if (inviteStatus >= 300) return SipResponse(inviteStatus, "Forbidden", Headers().add("Warning", "399 mcdata \"226 function not allowed\"")) to null
            val secure = MsrpMedia.parse(parts.first { it.mediaType == "application/sdp" }.text).secure
            val answer = MsrpMedia("127.0.0.1", endpoint.uri.port, endpoint.uri.copy(secure = secure).text(), if (active) "active" else "passive",
                "sendrecv", secure = secure).encode()
            val headersOut = Headers().add("Contact", "<$sessionUri>;+g.3gpp.mcdata.sds").add("Content-Type", "application/sdp")
            sessionExpires?.let { headersOut.add("Session-Expires", it) }
            return SipResponse(200, "OK", headersOut, answer.toByteArray()) to dialog()
        }
        override suspend fun reinvite(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse {
            reinvites += parts to headers
            val answer = MsrpMedia("127.0.0.1", endpoint.uri.port, endpoint.uri.text(), "passive", "sendrecv").encode()
            return SipResponse(reinviteStatus, "OK", Headers().add("Content-Type", "application/sdp"), answer.toByteArray())
        }
        override suspend fun bye(dialog: Dialog, headers: List<Pair<String, String>>) { byes += dialog }
        override suspend fun info(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>) = SipResponse(200, "OK")
        override suspend fun refer(uri: String, parts: List<Part>, headers: List<Pair<String, String>>): SipResponse {
            refers += Triple(uri, parts, headers)
            if (referStatus >= 300) return SipResponse(referStatus, "Forbidden", Headers().add("Warning", "399 mcdata \"233 not authorised\""))
            val leave = headers.first { it.first == "Refer-To" }.second.contains("method=BYE")
            // TS 24.282 §24.3.2.2.1, §24.3.3.2.1: an ad hoc group communication's REFER, or its leave: the 2xx, no re-INVITE.
            val adhoc = parts.firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }?.let { McdataInfo.parse(it.text).requestType }?.startsWith("adhoc-") == true
            if (adhoc || (leave && adhocCommunication)) {
                adhocCommunication = adhoc
                val out = Headers().add("Refer-Sub", "false")
                if (leave) return SipResponse(200, "OK", out)
                out.add("Contact", "<$focus>;isfocus").add("Content-Type", McdataInfo.CONTENT_TYPE)
                return SipResponse(200, "OK", out, McdataInfo(callingGroupId = adhocGroup).encode().toByteArray())
            }
            val state = if (leave) "terminated" else outcome
            if (active && connectEarly && state == "establish-success") endpoint.connect(media.preSession.local!!.uri, ssl = tls)
            if (state != null) scope.launch {
                delay(30); send(state, if (state == "establish-success") grant else McdataInfo(), contact = if (state == "establish-success") "<$focus>;isfocus" else "<$sessionUri>")
                // TS 24.582 §6.1.1.2.1 2.b: the active function connects to the session's MSRP URI and binds.
                if (active && !connectEarly && state == "establish-success") endpoint.connect(media.preSession.local!!.uri, ssl = tls)
            }
            return SipResponse(200, "OK", Headers().add("Refer-Sub", "false"))
        }
        override fun event(text: String) { println(text) }

        /** A request in the session's dialog. */
        fun request(method: String, parts: List<Part>, headers: List<Pair<String, String>> = emptyList()): SipRequest {
            val h = Headers().add("From", "<sip:mcdata@mcx.test>;tag=rt").add("To", "<$alice>;tag=lt").add("Call-ID", "pre@x")
                .add("CSeq", "${cseq.incrementAndGet()} $method").add("P-Asserted-Service", Icsi.MCDATA_SDS)
            headers.forEach { (k, v) -> h.add(k, v) }
            if (parts.isEmpty()) return SipRequest(method, "sip:alice@127.0.0.1", h)
            val (type, body) = Multipart.encode(parts)
            h.add("Content-Type", type)
            return SipRequest(method, "sip:alice@127.0.0.1", h, body)
        }

        fun sessionSdp(direction: String = "sendrecv", keyMgmt: String? = null) =
            Part("application/sdp", MsrpMedia("127.0.0.1", endpoint.uri.port, endpoint.uri.text(), "passive", direction, keyMgmt = keyMgmt).encode().toByteArray())

        /** TS 24.282 §9.2.5.1.2/§9.2.5.1.3: a re-INVITE with <mcdata-communication-state> [state]. */
        suspend fun send(state: String?, info: McdataInfo = McdataInfo(), contact: String = "<$sessionUri>",
                         headers: List<Pair<String, String>> = emptyList(), sdp: Part = sessionSdp()): Answer {
            val tx = Tx(request("INVITE", listOf(sdp, Part(McdataInfo.CONTENT_TYPE, info.copy(communicationState = state).encode().toByteArray())),
                listOf("Contact" to contact) + headers))
            media.handle(tx)
            return withTimeout(5000) { tx.answered.await() }.also { answers += it }
        }

        suspend fun plain(method: String, parts: List<Part> = emptyList(), headers: List<Pair<String, String>> = emptyList()): Answer {
            val tx = Tx(request(method, parts, headers))
            assertTrue(media.handle(tx))
            return withTimeout(5000) { tx.answered.await() }
        }
    }

    private fun dialog() = Dialog("pre@x", "lt", "rt", NameAddr(alice), NameAddr("sip:mcdata@mcx.test"), sessionUri, emptyList(), 1)

    private fun services(function: Function, acceptor: org.openmcx.client.msrp.MsrpAcceptor = org.openmcx.client.msrp.SocketMsrpAcceptor()):
        Pair<McdataService, McdataMediaService> {
        val client = McxClient(scope, config(), noHttp, connector = { _, _ -> throw IllegalStateException("offline") })
        val sds = McdataService(client)
        val media = McdataMediaService(scope, function, sds, SocketMsrpConnector(), acceptor = acceptor)
        sds.media = media
        function.media = media
        return sds to media
    }

    private fun waitFor(what: String, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + 5000
        while (!condition()) { if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what"); Thread.sleep(20) }
    }

    private fun header(headers: List<Pair<String, String>>, name: String) = headers.firstOrNull { it.first == name }?.second
    private fun info(parts: List<Part>) = McdataInfo.parse(parts.first { it.mediaType == McdataInfo.CONTENT_TYPE }.text)

    /** The REFER's resource list entry: its target and the parts of its hname "body". */
    private fun entry(parts: List<Part>, headers: List<Pair<String, String>>): Pair<String, List<Part>> {
        val cid = header(headers, "Refer-To")!!.removePrefix("<cid:").removeSuffix(">")
        val list = parts.first { p -> p.headers.any { it.first == "Content-ID" && it.second == "<$cid>" } }
        assertEquals(ResourceLists.CONTENT_TYPE, list.mediaType)
        return McdataPreSession.parseEntryUri(ResourceLists.parse(list.text).single())
    }

    private suspend fun established(): Pair<Function, Pair<McdataService, McdataMediaService>> {
        val function = Function()
        val services = services(function)
        services.second.preSession.establish()
        return function to services
    }

    @Test fun theSessionInviteAndItsAnswer() = runBlocking {
        val (function, services) = established()
        val (parts, headers) = function.invites.single()
        // TS 24.282 §18.3.2.1 steps 3-10.
        assertEquals(true, info(parts).preEstablishedSession)
        assertTrue(headers.contains("P-Preferred-Service" to Icsi.MCDATA_SDS))
        assertTrue(headers.contains("Supported" to "timer"))
        assertEquals("${McdataPreSession.SESSION_EXPIRES}", header(headers, "Session-Expires"))
        assertTrue(header(headers, "Contact")!!.contains("+g.3gpp.mcdata.sds"))
        assertEquals(2, headers.count { it.first == "Accept-Contact" })
        val sdp = parts.first { it.mediaType == "application/sdp" }.text
        val offer = MsrpMedia.parse(sdp)
        assertEquals("actpass", offer.setup)
        assertEquals("sendrecv", offer.direction)
        assertEquals(listOf(McdataService.SIGNALLING, McdataService.PAYLOAD), offer.acceptTypes)
        // "actpass" (RFC 4145 §4): the phone listens on the port of the session's MSRP URI; its host candidates are TCP
        // active (port 9, RFC 6544 §4.5) and TCP passive on that port, the m= line's (RFC 8839 §5.1: the default one).
        assertNotEquals(9, offer.port)
        assertEquals(offer.port, offer.uri.port)
        assertTrue(sdp.contains(Regex("a=candidate:1 1 TCP \\d+ 127.0.0.1 9 typ host tcptype active")))
        assertTrue(sdp.contains(Regex("a=candidate:2 1 TCP \\d+ 127.0.0.1 ${offer.port} typ host tcptype passive")))
        assertTrue(sdp.contains("a=ice-ufrag:") && sdp.contains("a=ice-pwd:"))
        val status = services.second.preSession.status.value!!
        assertEquals("established", status.state)
        assertEquals(sessionUri, status.uri)
        assertEquals("passive", status.setup)
        assertTrue(services.second.preSession.usable)
    }

    @Test fun anActiveFunctionConnectsToTheSessionsListenerForEachCommunication() = runBlocking {
        val function = Function().apply { active = true }
        val (sds, media) = services(function)
        media.preSession.establish()
        assertEquals("active", media.preSession.status.value!!.setup)
        assertTrue(media.preSession.usable)
        val port = media.preSession.local!!.port
        val sent = sds.send(bob, "x".repeat(500), group = false)
        // The function's binding SEND answered 200, then the SDS on its connection.
        assertEquals(200, endpoint.next().status)
        val bodies = endpoint.next().let { Multipart.parse(it.contentType, it.body) }
        assertEquals(sent.messageId, SdsSignalling.decode(bodies[0].content).messageId)
        waitFor("terminated") { media.preSession.status.value!!.terminated == 1 }
        // The listener stays for the next communication.
        sds.send(group, "y".repeat(500), group = true)
        assertEquals(200, endpoint.next().status)
        assertEquals("SEND", endpoint.next().method)
        // Released, the session closes its listener.
        media.preSession.release()
        assertTrue(runCatching { java.net.Socket("127.0.0.1", port).close() }.isFailure)
    }

    @Test fun anMsrpsSessionAnsweredActiveTakesTheFunctionsTlsConnectionsMadeBeforeTheOutcome() = runBlocking {
        // RFC 4975 §14 with TS 24.582 §12.1, §6.1.1.2.1 2.b: this client asks for TLS: the session's offer is
        // TCP/TLS/MSRP, an msrps URI and the certificate's a=fingerprint, its listener a TLS server. The function answers
        // "active" and, for each communication, connects as the TLS client, here before its "establish-success"
        // re-INVITE (openmcs-server pre_session_attach): the connection waits on the listener and is taken for the
        // communication; the communication's data go on it.
        val function = Function().apply { active = true; connectEarly = true; tls = org.openmcx.client.http.TestTls.context }
        val (sds, media) = services(function, org.openmcx.client.msrp.SocketMsrpAcceptor(org.openmcx.client.http.TestTls.context))
        media.msrps = true
        media.fingerprint = "sha-256 AB:CD"
        media.preSession.establish()
        val offer = MsrpMedia.parse(function.invites.single().first.first { it.mediaType == "application/sdp" }.text)
        assertTrue(offer.secure)
        assertTrue(offer.uri.secure)
        assertEquals("sha-256 AB:CD", offer.fingerprint)
        assertEquals("actpass", offer.setup)
        assertTrue(media.preSession.listening!!.secure)
        assertEquals("active", media.preSession.status.value!!.setup)
        val sent = sds.send(bob, "x".repeat(500), group = false)
        assertEquals(200, endpoint.next().status)
        val bodies = endpoint.next().let { Multipart.parse(it.contentType, it.body) }
        assertEquals(sent.messageId, SdsSignalling.decode(bodies[0].content).messageId)
        assertTrue(endpoint.socket is javax.net.ssl.SSLSocket)
        waitFor("terminated") { media.preSession.status.value!!.terminated == 1 }
        // The next communication: a new TLS connection to the same listener.
        sds.send(group, "y".repeat(500), group = true)
        assertEquals(200, endpoint.next().status)
        assertEquals("SEND", endpoint.next().method)
        media.preSession.release()
        Unit
    }

    @Test fun aCommunicationOfferedOverAnActiveSessionTakesTheFunctionsConnection() = runBlocking {
        // TS 24.282 §9.2.5.2.1.2 with TS 24.582 §12.1: the function, answered the session "active", offers bob's SDS
        // session by the re-INVITE "establish-request" with its own media "a=setup:active" (the session's SDP) and
        // connects to the session's MSRP URI before it (openmcs-server media_deliver, pre_session_attach): this client
        // answers "passive" and takes that connection.
        val function = Function().apply { active = true }
        val (_, media) = services(function)
        media.preSession.establish()
        endpoint.connect(media.preSession.local!!.uri)
        val activeSdp = Part("application/sdp", MsrpMedia("127.0.0.1", 9, endpoint.uri.text(), "active", "sendrecv").encode().toByteArray())
        val answer = function.send("establish-request", McdataInfo(requestType = "one-to-one-sds-session", callingUserId = bob),
            contact = "<$focus>;isfocus", sdp = activeSdp)
        assertEquals(200, answer.status)
        assertEquals("passive", answer.sdp.setup)
        assertEquals(media.preSession.local!!.path, answer.sdp.path)
        val c = media.communications.value.single()
        waitFor("open") { c.open }
        assertEquals(200, endpoint.next().status)
        assertEquals("passive", c.msrpRole)
    }

    @Test fun aRefusedSessionIsReported() = runBlocking {
        val function = Function().apply { inviteStatus = 403 }
        val (_, media) = services(function)
        val error = runCatching { media.preSession.establish() }.exceptionOrNull() as SdsError
        assertEquals(403, error.status)
        assertEquals("failed", media.preSession.status.value!!.state)
        assertFalse(media.preSession.usable)
    }

    @Test fun standaloneSdsGoesByReferAndLeavesByReferBye() = runBlocking {
        val (function, services) = established()
        val (sds, media) = services
        val sent = sds.send(bob, "x".repeat(500), group = false)
        // TS 24.282 §9.2.5.2.1.1: no INVITE of its own, a REFER to the session's URI.
        assertEquals(1, function.invites.size)
        val (uri, parts, headers) = function.refers.first()
        assertEquals(sessionUri, uri)
        assertEquals("false", header(headers, "Refer-Sub"))
        assertEquals("norefersub", header(headers, "Supported"))
        assertEquals("multiple-refer", header(headers, "Require"))
        assertEquals("pre@x;local-tag=lt;remote-tag=rt", header(headers, "Target-Dialog"))
        assertEquals(Icsi.MCDATA_SDS, header(headers, "P-Preferred-Service"))
        assertTrue(header(headers, "Contact")!!.contains("+g.3gpp.mcdata.sds"))
        val (target, body) = entry(parts, headers)
        assertEquals(bob, target)
        val offer = MsrpMedia.parse(body.first { it.mediaType == "application/sdp" }.text)
        assertEquals("sendonly", offer.direction)
        assertEquals("actpass", offer.setup)
        assertEquals("one-to-one-sds", info(body).requestType)
        // No MCData-Info of the REFER's own for a normal priority communication.
        assertNull(parts.firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE })
        // The re-INVITE "establish-success" answered "active" with the session's MSRP URI; the client connects.
        val answer = function.answers.first()
        assertEquals(200, answer.status)
        assertEquals("active", answer.sdp.setup)
        assertEquals(offer.path, answer.sdp.path)
        assertEquals(0, endpoint.next().body.size) // the binding SEND (RFC 6135 §4)
        val bodies = endpoint.next().let { Multipart.parse(it.contentType, it.body) }
        assertEquals(sent.messageId, SdsSignalling.decode(bodies[0].content).messageId)
        // TS 24.282 §9.2.5.4.1.1: the REFER "BYE" to the communication's MCData session identity.
        waitFor("REFER BYE") { function.refers.size == 2 }
        val leave = function.refers[1].third
        assertEquals("<$focus;method=BYE>", header(leave, "Refer-To"))
        assertEquals("pre@x;local-tag=lt;remote-tag=rt", header(leave, "Target-Dialog"))
        assertTrue(function.byes.isEmpty())
        waitFor("terminated") { media.preSession.status.value!!.terminated == 1 }
        assertTrue(media.preSession.usable)
        assertEquals("pre-established", sds.outbox.value.single().plane)
        // The next communication connects anew to the same listener (TS 24.582 §12.1).
        sds.send(group, "y".repeat(500), group = true)
        waitFor("second connection") { endpoint.accepted == 2 }
        val (target2, body2) = entry(function.refers[2].second, function.refers[2].third)
        assertEquals(group, target2)
        assertEquals("group-sds", info(body2).requestType)
        assertEquals(group, info(body2).requestUri)
    }

    @Test fun establishFailEndsTheCommunicationNotTheSession() = runBlocking {
        val (function, services) = established()
        function.outcome = "establish-fail"
        val media = services.second
        val error = runCatching { media.openSession(bob, group = false) }.exceptionOrNull()
        assertTrue(error is SdsError)
        assertEquals("failed", media.communications.value.single().state)
        assertTrue(media.preSession.usable)
        assertEquals("establish-fail", media.preSession.status.value!!.lastState)
    }

    @Test fun aCommunicationLeftWhileBeingEstablishedFreesTheSession() = runBlocking {
        // TS 24.282 §9.2.5.4.1.1 with §6.2.8.1.17: the REFER accepted, the "establish-success" held; the user leaves it.
        val (function, services) = established()
        function.outcome = null
        val media = services.second
        val open = scope.async { runCatching { media.openSession(group, group = true, priority = "emergency") } }
        waitFor("REFER") { function.refers.size == 1 }
        assertEquals("mcdatap.emergency", header(function.refers[0].third, "Resource-Priority"))
        media.close()
        // The REFER "BYE" naming the session (no MCData session identity known yet); its "terminated" frees the session.
        waitFor("REFER BYE") { function.refers.size == 2 }
        assertEquals("<$sessionUri;method=BYE>", header(function.refers[1].third, "Refer-To"))
        waitFor("session free") { media.preSession.usable }
        assertTrue(withTimeout(5000) { open.await() }.exceptionOrNull() is SdsError)
        assertEquals("released", media.communications.value.single().state)
        // MDEG 4 back to MDEG 1 (§6.2.8.1.17 1)b)): the next plain group session has no emergency Resource-Priority.
        function.outcome = "establish-success"
        media.openSession(group, group = true)
        assertNull(header(function.refers[2].third, "Resource-Priority"))
        assertFalse(info(entry(function.refers[2].second, function.refers[2].third).second).emergency == true)
    }

    @Test fun aRefusedReferIsTheCommunicationsRefusal() = runBlocking {
        val (function, services) = established()
        function.referStatus = 403
        val media = services.second
        val error = runCatching { media.openSession(bob, group = false, priority = "emergency") }.exceptionOrNull() as SdsError
        assertEquals(403, error.status)
        assertEquals("refused", media.communications.value.single().state)
        assertTrue(media.preSession.usable)
    }

    @Test fun groupEmergencySessionWithAnAlertOverTheSession() = runBlocking {
        val (function, services) = established()
        val media = services.second
        media.alertLocation = { EmergencyLocation(48.85, 2.35) }
        function.grant = McdataInfo(emergency = true)
        val c = media.openSession(group, group = true, priority = "emergency", alert = true)
        val (_, parts, headers) = function.refers.single()
        // TS 24.282 §9.2.5.3.1.1 3A)-3D): the indications in the entry's MCData-Info and in the REFER's own; the
        // Resource-Priority; the alert's location in the REFER's body (§6.2.8.1.1 3)b)).
        val own = info(parts)
        assertEquals(true, own.emergency)
        assertEquals(true, own.alert)
        assertEquals(true, info(entry(parts, headers).second).emergency)
        assertEquals("mcdatap.emergency", header(headers, "Resource-Priority"))
        assertNotNull(parts.firstOrNull { it.mediaType == "application/vnd.3gpp.mcdata-location-info+xml" })
        assertTrue(c.open && c.emergency && c.preEstablished)
        // §6.2.8.1.3 within the session (§9.2.5.2.1.3): the cancel by re-INVITE in the session's dialog, its media as negotiated.
        endpoint.next()
        media.setPriority(emergency = true, enable = false, c)
        val (reParts, _) = function.reinvites.single()
        assertEquals("actpass", MsrpMedia.parse(reParts.first { it.mediaType == "application/sdp" }.text).setup)
        assertEquals(false, info(reParts).emergency)
        assertFalse(c.emergency)
        media.close(c)
        waitFor("terminated") { media.preSession.usable }
    }

    @Test fun anImminentPerilRequestRaisedToAnEmergencyByTheGrant() = runBlocking {
        val (function, services) = established()
        function.grant = McdataInfo(emergency = true, imminentPeril = false)
        val c = services.second.openSession(group, group = true, priority = "imminent")
        // TS 24.282 §6.2.8.1.16 2)b).
        assertTrue(c.emergency)
        assertFalse(c.imminentPeril)
        val (_, parts, headers) = function.refers.single()
        assertEquals(true, info(parts).imminentPeril)
        assertEquals("mcdatap.imminent", header(headers, "Resource-Priority"))
    }

    @Test fun aOneToOneEmergencyCarriesNoResourcePriority() = runBlocking {
        val (function, services) = established()
        val c = services.second.openSession(bob, group = false, priority = "emergency")
        val (_, parts, headers) = function.refers.single()
        assertEquals(true, info(parts).emergency) // §9.2.5.2.1.1 1a)a)
        assertNull(header(headers, "Resource-Priority"))
        assertTrue(c.emergency)
    }

    /** TS 24.282 §9.2.5.2.1.1 1a)b) (§6.2.8.3.2 3)), 3)a)iii), 2)i): a one-to-one emergency with an alert over the session (D21). */
    @Test fun aOneToOneAlertOverTheSession() = runBlocking {
        val (function, services) = established()
        val media = services.second
        media.alertLocation = { EmergencyLocation(48.85, 2.35) }
        function.outcome = "establish-fail"
        assertTrue(runCatching { media.openSession(bob, group = false, priority = "emergency", alert = true) }.isFailure)
        assertEquals(McdataPriority.States(), media.priority.states)
        assertFalse(media.priority.emergencyState)
        function.outcome = "establish-success"
        media.openSession(bob, group = false, priority = "emergency", alert = true)
        val (_, parts, _) = function.refers.last()
        assertEquals(true, info(parts).alert)
        assertNotNull(parts.firstOrNull { it.mediaType == "application/vnd.3gpp.mcdata-location-info+xml" })
        assertEquals(3, media.priority.states.mdpea)
    }

    @Test fun aCommunicationOfferedOverTheSessionAndReleasedByTheServer() = runBlocking {
        val (function, services) = established()
        val (sds, media) = services
        // TS 24.282 §9.2.5.2.1.2: the re-INVITE "establish-request" of an SDS session from bob.
        val answer = function.send("establish-request", McdataInfo(requestType = "one-to-one-sds-session", callingUserId = bob),
            contact = "<$focus>;isfocus")
        assertEquals(200, answer.status)
        assertEquals("active", answer.sdp.setup)
        assertEquals("sendrecv", answer.sdp.direction)
        assertEquals(media.preSession.local!!.path, answer.sdp.path)
        val c = media.communications.value.single()
        assertTrue(c.preEstablished)
        waitFor("open") { c.open }
        assertEquals(0, endpoint.next().body.size)
        assertEquals(focus, media.preSession.status.value!!.communicationUri)
        // A second offer while the session is in use: 486 (§9.2.5.2.1.2 1)).
        assertEquals(486, function.send("establish-request", McdataInfo(requestType = "one-to-one-sds", callingUserId = bob)).status)
        // A message in the session.
        val signalling = SdsSignalling(1, c.conversationId, UUID.randomUUID(), sender = bob)
        val (type, body) = Multipart.encode(listOf(Part(McdataService.SIGNALLING, signalling.encode()),
            Part(McdataService.PAYLOAD, DataPayload(listOf(Payload.text("hello"))).encode())))
        endpoint.send(MsrpMessage("t1", method = "SEND", toPath = listOf(endpoint.clientUri!!), fromPath = listOf(endpoint.uri),
            messageId = "m1", byteRange = org.openmcx.client.msrp.ByteRange(1, body.size.toLong(), body.size.toLong()), contentType = type, body = body))
        waitFor("received") { sds.inbox.value.isNotEmpty() }
        assertEquals("hello", sds.inbox.value.single().text)
        // TS 24.282 §9.2.5.4.1.2: "terminate-request": the 200 (OK), the communication released, the session kept.
        assertEquals(200, function.send("terminate-request").status)
        assertEquals("released", c.state)
        assertTrue(media.preSession.usable)
        // A modification (§18.3.4.1.2): 200 with the session's media.
        assertEquals("active", function.send(null).sdp.setup)
        assertEquals(200, function.plain("UPDATE").status)
    }

    @Test fun theServersByeEndsTheSessionAndCommunicationsGoOnDemand() = runBlocking {
        val (function, services) = established()
        val (sds, media) = services
        function.outcome = null // the REFER accepted, no outcome yet
        scope.launch { runCatching { media.openSession(group, group = true) } }
        waitFor("REFER") { function.refers.isNotEmpty() }
        assertEquals(200, function.plain("BYE", headers = listOf("Reason" to "SIP;cause=200")).status)
        val status = media.preSession.status.value!!
        assertEquals("released", status.state)
        assertFalse(media.preSession.wanted)
        waitFor("communication ended") { media.communications.value.single().ended }
        // The next SDS: on demand, its own INVITE.
        runCatching { sds.send(bob, "z".repeat(500), group = false) }
        assertEquals(2, function.invites.size)
        assertEquals("one-to-one-sds", info(function.invites[1].first).requestType)
    }

    @Test fun theUsersReleaseIsABye() = runBlocking {
        val (function, services) = established()
        services.second.preSession.release()
        assertEquals(1, function.byes.size)
        assertEquals("released", services.second.preSession.status.value!!.state)
        assertTrue(runCatching { services.second.preSession.release() }.isFailure)
    }

    @Test fun afterAFlowLossTheSessionIsRefreshedOrMadeAnew() = runBlocking {
        val (function, services) = established()
        val pre = services.second.preSession
        services.second.flowLost()
        assertEquals("suspended", pre.status.value!!.state)
        assertFalse(pre.usable)
        // The new registration: a target refresh in the dialog (re-INVITE with the new Contact).
        pre.resume()
        assertEquals("established", pre.status.value!!.state)
        assertEquals(1, pre.status.value!!.resumed)
        assertTrue(header(function.reinvites.single().second, "Contact")!!.contains("+g.3gpp.mcdata.sds"))
        // The function lost the dialog meanwhile: 481, then a BYE and a new session.
        services.second.flowLost()
        function.reinviteStatus = 481
        pre.resume()
        assertEquals("established", pre.status.value!!.state)
        assertEquals(1, pre.status.value!!.reestablished)
        assertEquals(2, function.invites.size)
    }

    @Test fun theSessionIsRefreshedWhenThisClientIsTheRefresher() = runBlocking {
        val function = Function().apply { sessionExpires = "2;refresher=uac" }
        val (_, media) = services(function)
        media.preSession.establish()
        waitFor("refresh") { function.reinvites.isNotEmpty() }
        assertTrue(header(function.reinvites.first().second, "Session-Expires")!!.startsWith("2"))
        waitFor("refreshes") { media.preSession.status.value!!.refreshes >= 1 }
    }

    @Test fun theEntryUriRoundTrips() {
        val parts = listOf(Part("application/sdp", "v=0\r\nm=message 9 TCP/MSRP *\r\na=path:msrp://1.2.3.4:9/x;tcp\r\n".toByteArray()),
            Part(McdataInfo.CONTENT_TYPE, McdataInfo(requestType = "group-sds", requestUri = group).encode().toByteArray()))
        val uri = McdataPreSession.entryUri(group, parts)
        assertTrue(uri.startsWith("$group?Content-Type=multipart/mixed%3Bboundary%3Dmcdata-entry&body="))
        assertFalse(uri.substringAfter('?').contains(Regex("[ <>\"\r\n]")))
        val (target, back) = McdataPreSession.parseEntryUri(uri)
        assertEquals(group, target)
        assertEquals("group-sds", info(back).requestType)
        assertTrue(back.first().text.contains("a=path:msrp://1.2.3.4:9/x;tcp"))
    }

    /** TS 24.282 §6.2.2.1 (DATA PAYLOAD) 2), TS 33.180 §8.3, §8.4: never in the clear while payload protection is on. */
    @Test fun theCalledPartysSessionSdsOverTheSessionIsProtected() = runBlocking {
        val keys = ProtectionFixture().also { it.addGmk(group) }
        val (function, services) = established()
        val media = services.second
        function.protection = keys.alice
        val (_, message) = keys.bob.pckFor(keys.aliceId)
        val groupOffer = McdataInfo(requestType = "group-sds-session", callingUserId = keys.bobId, callingGroupId = group)
        val oneToOne = McdataInfo(requestType = "one-to-one-sds-session", callingUserId = keys.bobId)
        for ((offer, keyMgmt) in listOf(oneToOne to message, oneToOne to null, groupOffer to null)) {
            function.send("establish-request", offer, contact = "<$focus>;isfocus", sdp = function.sessionSdp(keyMgmt = keyMgmt))
            waitFor("open") { media.session != null }
            media.sessionSend("secret")
            var m = endpoint.next()
            while (m.contentType?.startsWith("multipart/") != true) m = endpoint.next()
            val payload = Multipart.parse(m.contentType, m.body).first { it.mediaType == McdataService.PAYLOAD }.content
            assertEquals("secret", DataPayload.decode(keys.bob.open(payload, keys.aliceId, offer.callingGroupId)).payloads.single().text)
            function.send("terminate-request")
        }
        // Without a key the SDS is not sent.
        keys.alice.forget(keys.bobId)
        function.send("establish-request", oneToOne, contact = "<$focus>;isfocus")
        waitFor("open") { media.session != null }
        assertTrue(runCatching { media.sessionSend("secret") }.exceptionOrNull() is SdsError)
    }

    /** §24.2.2.2.1 8), 12), §24.2.4.2.1, §24.2.3.2.1, §24.2.5.2.1 (D28): an ad hoc group session within the session. */
    @Test fun anAdhocSessionLeftRejoinedAndReleased() = runBlocking {
        val (function, services) = established()
        val media = services.second
        val carol = "sip:carol.mcdata@mcx.test"
        val c = media.openSession("adhoc=$bob,$carol", group = false)
        assertEquals(1, function.invites.size)
        val (uri, parts, headers) = function.refers[0]
        assertEquals(sessionUri, uri)
        assertEquals("false", header(headers, "Refer-Sub"))
        assertEquals("norefersub", header(headers, "Supported"))
        assertEquals("multiple-refer", header(headers, "Require"))
        assertEquals("pre@x;local-tag=lt;remote-tag=rt", header(headers, "Target-Dialog"))
        assertEquals(Icsi.MCDATA_SDS, header(headers, "P-Preferred-Service"))
        val contact = header(headers, "Contact")!!
        assertTrue(contact, contact.contains(";+g.3gpp.mcdata.sds;+g.3gpp.mcdata;") && contact.contains("mcdata.sds,urn"))
        assertTrue(headers.none { it.first == "Accept-Contact" })
        // The SDP first, the list, the MCData-Info: bodies of the REFER itself.
        assertEquals(listOf("application/sdp", ResourceLists.CONTENT_TYPE, McdataInfo.CONTENT_TYPE), parts.map { it.mediaType })
        assertEquals("<" + header(headers, "Refer-To")!!.removePrefix("<cid:"), parts[1].headers.single { it.first == "Content-ID" }.second)
        val entries = ResourceLists.parse(parts[1].text)
        assertEquals(listOf(bob, carol), entries.map { it.substringBefore('?') })
        val fields = entries[0].substringAfter('?').split('&').map { String(McdataPreSession.unescapeUriHeader(it)) }
        assertEquals("Accept-Contact=*;+g.3gpp.mcdata.sds;require;explicit", fields[0])
        assertTrue(fields[1], fields[1].startsWith("Accept-Contact=*;+g.3gpp.icsi-ref=") && "mcdata.sds" in fields[1])
        val sdp = MsrpMedia.parse(parts[0].text)
        assertEquals("actpass" to "sendrecv", sdp.setup to sdp.direction)
        assertEquals("adhoc-group-sds-session", info(parts).requestType)
        assertEquals("urn:uuid:1", info(parts).clientId)
        // Its 2xx establishes it: the ad hoc group and the session identity.
        assertTrue(c.open && c.preEstablished)
        assertEquals(adhocGroup, c.group)
        assertEquals(focus, c.sessionIdentity)
        assertFalse(media.preSession.usable)
        media.sessionSend("hello")
        // §24.2.4.2.1: left by the REFER "BYE", whose 2xx frees the session.
        media.close(c)
        val leave = function.refers[1].third
        assertEquals("<$focus;method=BYE>", header(leave, "Refer-To"))
        assertNull(header(leave, "Reason"))
        assertTrue(header(leave, "Contact")!!.contains("+g.3gpp.mcdata;"))
        assertTrue(media.preSession.usable)
        // §24.2.5.2.1: rejoined.
        val again = media.rejoinAdhoc()
        val (_, body, rejoin) = function.refers[2]
        val referTo = header(rejoin, "Refer-To")!!.removeSurrounding("<", ">")
        assertEquals(focus, referTo.substringBefore('?'))
        assertEquals(2, Regex("[?&]Accept-Contact=").findAll(referTo).count())
        val embedded = McdataPreSession.parseEntryUri(referTo).second.single()
        assertEquals(McdataInfo.CONTENT_TYPE, embedded.mediaType)
        assertEquals("adhoc-group-sds-session", McdataInfo.parse(embedded.text).requestType)
        assertEquals(listOf("application/sdp", McdataInfo.CONTENT_TYPE), body.map { it.mediaType })
        assertEquals(adhocGroup, info(body).requestUri)
        assertTrue(again.open)
        // §24.2.3.2.1 8A): released for all.
        media.close(again, "SIP;cause=200;text=\"User requested release\"")
        assertEquals("SIP;cause=200;text=\"User requested release\"", header(function.refers[3].third, "Reason"))
        assertTrue(function.byes.isEmpty())
        assertEquals(1, function.invites.size)
    }

    /** §24.2.2.2.1 9): by criteria, the Refer-To names the MCData-Info; 10): the group of an ad hoc alert, the list's entry. */
    @Test fun adhocByCriteriaAndOnAnAlertsGroup() = runBlocking {
        val (function, services) = established()
        val (sds, media) = services
        media.sendStandalone("adhoc=criteria=medics", "hello", group = false)
        val (_, parts, headers) = function.refers[0]
        assertEquals(2, headers.count { it.first == "Accept-Contact" })
        assertEquals(listOf("application/sdp", McdataInfo.CONTENT_TYPE), parts.map { it.mediaType })
        assertEquals("<" + header(headers, "Refer-To")!!.removePrefix("<cid:"), parts[1].headers.single { it.first == "Content-ID" }.second)
        assertEquals("medics", info(parts).participantCriteria)
        assertEquals("sendonly", MsrpMedia.parse(parts[0].text).direction)
        waitFor("left") { function.refers.size == 2 && media.preSession.usable }
        sds.adhocAlertGroup = { "sip:adhoc-a@mcx.test" }
        media.close(media.openSession("adhoc=alert", group = false))
        val alert = function.refers[2].second
        assertEquals(listOf("sip:adhoc-a@mcx.test"), ResourceLists.parse(alert[1].text).map { it.substringBefore('?') })
        assertEquals(true, info(alert).adhocAlertGroup)
        // A refused one leaves the session free.
        function.referStatus = 403
        assertEquals(403, (runCatching { media.openSession("adhoc=$bob", group = false) }.exceptionOrNull() as SdsError).status)
        assertTrue(media.preSession.usable)
    }

    /** §24.2.2.2.1 12), 13): a file to an ad hoc group: the FD ICSI, the file's SDP and the FD SIGNALLING PAYLOAD. */
    @Test fun anAdhocFileWithinTheSession() = runBlocking {
        val (function, services) = established()
        val media = services.second
        val c = media.sendFile("adhoc=$bob", group = false, name = "a.txt", contents = "file".toByteArray())
        val (_, parts, headers) = function.refers[0]
        assertEquals(Icsi.MCDATA_FD, header(headers, "P-Preferred-Service"))
        assertTrue(header(headers, "Contact")!!.contains("+g.3gpp.mcdata.fd"))
        assertEquals(listOf("application/sdp", ResourceLists.CONTENT_TYPE, McdataInfo.CONTENT_TYPE, McdataService.SIGNALLING), parts.map { it.mediaType })
        val sdp = MsrpMedia.parse(parts[0].text)
        assertEquals(listOf(McdataService.SIGNALLING), sdp.acceptTypes)
        assertTrue(sdp.fileSelector!!.contains("a.txt"))
        assertEquals("sendonly", sdp.direction)
        assertEquals("adhoc-group-fd-session", info(parts).requestType)
        assertEquals("delivered", c.state)
        waitFor("left") { function.refers.size == 2 }
        assertEquals(Icsi.MCDATA_FD, header(function.refers[1].third, "P-Preferred-Service"))
        assertTrue(function.byes.isEmpty())
        assertTrue(media.preSession.usable)
    }

    /** §18.3.4.1.2 1) (D36): a modification whose media or MSRP URI this client cannot use: 488, by re-INVITE or UPDATE. */
    @Test fun anUnacceptableModificationIsRefused() = runBlocking {
        val (function, services) = established()
        val good = function.sessionSdp()
        fun changed(change: (String) -> String) = Part("application/sdp", change(good.text).toByteArray())
        val types = Regex("a=accept-types:[^\r]*")
        assertTrue(good.text, types.containsMatchIn(good.text))
        val bad = listOf(changed { it.replace(types, "a=accept-types:text/plain") }, changed { it.replace("m=message", "m=audio") },
            changed { it.replace(Regex("a=path:[^\r]*"), "a=path:sip:x@y") }, changed { it.replace(Regex("m=message \\d+"), "m=message 0") })
        for (sdp in bad) for (method in listOf("INVITE", "UPDATE"))
            assertEquals("$method ${sdp.text}", 488, function.plain(method, listOf(sdp)).status)
        for (sdp in listOf(good, changed { it.replace(types, "a=accept-types:*") })) for (method in listOf("INVITE", "UPDATE"))
            assertEquals(200, function.plain(method, listOf(sdp)).status)
        assertEquals(200, function.plain("UPDATE").status)
        assertTrue(services.second.preSession.usable)
    }

    /** A known ad hoc group and a functional alias are not named in a REFER: these communications go on demand. */
    @Test fun adhocGroupAndAliasTargetsGoOnDemand() = runBlocking {
        val (function, services) = established()
        val media = services.second
        val targets = listOf("adhoc=group=$adhocGroup", "fa=sip:dispatcher.fa@mcx.test")
        for (target in targets) runCatching { media.sendStandalone(target, "hello", group = false) }
        for (target in targets) runCatching { media.openSession(target, group = false) }
        assertTrue(function.refers.isEmpty())
        // The session's own INVITE, then one for each communication.
        assertEquals(5, function.invites.size)
        assertEquals("adhoc-group-sds-session", info(function.invites[1].first).requestType)
        assertEquals(true, info(function.invites[2].first).callToFunctionalAlias)
        assertTrue(media.preSession.usable)
    }
}
