//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.idms.Tokens
import org.openmcx.client.media.AmrWb
import org.openmcx.client.media.AudioDevices
import org.openmcx.client.media.AudioSink
import org.openmcx.client.media.AudioSource
import org.openmcx.client.media.SpeechCodecFactory
import org.openmcx.client.media.SpeechDecoder
import org.openmcx.client.media.SpeechEncoder
import org.openmcx.client.mcptt.AdhocPriorityStates
import org.openmcx.client.mcptt.CallType
import org.openmcx.client.mcptt.Meag
import org.openmcx.client.mcptt.Meagc
import org.openmcx.client.mcptt.Miag
import org.openmcx.client.mcptt.Miagc
import org.openmcx.client.mcptt.GroupPriorityStates
import org.openmcx.client.mcptt.Mea
import org.openmcx.client.mcptt.Meg
import org.openmcx.client.mcptt.Megc
import org.openmcx.client.mcptt.Mig
import org.openmcx.client.mcptt.Migc
import org.openmcx.client.mcptt.Mepc
import org.openmcx.client.mcptt.Mepp
import org.openmcx.client.mcptt.Mpea
import org.openmcx.client.mcptt.PrivatePriorityStates
import org.openmcx.client.mcptt.LocalMedia
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.GroupCallRules
import org.openmcx.client.mcptt.McpttInfo
import org.openmcx.client.mcptt.McpttSdp
import org.openmcx.client.mcptt.McpttService
import org.openmcx.client.mcptt.Regroup
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.util.concurrent.CopyOnWriteArrayList

/**
 * The MCPTT call types of phase 2 on the wire of a fake SIP core: first-to-answer calls (TS 24.379 §11.1.1.2.1.1,
 * §11.1.1.2.1.2; the TS 37.579-2 6.2.21 INVITE), chat and broadcast group calls (§10.1.2.2.1.1, §6.2.8.2), ad hoc calls by
 * criteria and their modification (§17.2.2.1.1, §17.2.6.1.1), the floor priority offered (TS 24.380 §14.3.3) and the
 * regroup requests and notices (§16.2.1).
 */
class McpttCallTypesTest {
    private val alice = "sip:alice.mcptt@mcx.test"
    private val bob = "sip:bob.mcptt@mcx.test"
    private val carol = "sip:client-c.mcptt@mcx.test"
    private val group = "sip:operations@mcx.test"
    private val psi = "sip:mcptt@mcx.test"

    private fun config(floorPriority: String = "", security: String = "") = ClientConfig.parse("""{ $security
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "mcptt": {"user_id": "$alice", "psi": "$psi", "groups": [], "answer_mode": "automatic",
                  "session_expires": 1800, "manual_answer_timeout": 20, "subscribe_configuration": false,
                  "subscribe_group_documents": false $floorPriority},
        "media": {"port_range": [21000, 21400], "amr_wb_mode": 2}}""")

    /** The CMS: only the MCPTT service configuration, ad hoc group calls allowed or not (TS 24.379 §17.2.2.1.1 p1). */
    private fun cms(adhoc: Boolean) = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) =
            if (method == "GET" && url.endsWith("org.3gpp.mcptt.service-config/global/service-config.xml"))
                HttpResponse(200, mapOf("Content-Type" to listOf("application/vnd.3gpp.mcptt-service-config+xml")),
                    ("<?xml version=\"1.0\"?><service-configuration-info xmlns=\"urn:3gpp:mcptt:mcpttServiceConfig:1.0\">" +
                        "<service-configuration-params><on-network><signalling-protection><confidentiality-protection>false</confidentiality-protection>" +
                        "<integrity-protection>false</integrity-protection></signalling-protection><anyExt><adhoc-group-call><allow-adhoc-group-call-support>$adhoc" +
                        "</allow-adhoc-group-call-support></adhoc-group-call></anyExt></on-network></service-configuration-params>" +
                        "</service-configuration-info>").toByteArray())
            else if ("byGroupID" in url && groupDocument != null) HttpResponse(200, emptyMap(), groupDocument!!.toByteArray())
            else HttpResponse(404, emptyMap(), ByteArray(0))
    }
    /** The GMS's group document, for the tests that read one. */
    @Volatile private var groupDocument: String? = null
    private val silence = object : AudioDevices {
        override fun source(duplex: Boolean) = object : AudioSource { override fun read(frame: ShortArray): Boolean { Thread.sleep(20); frame.fill(0); return true }; override fun close() {} }
        override fun sink() = object : AudioSink { override fun write(frame: ShortArray) {}; override fun close() {} }
    }
    private val codecs = object : SpeechCodecFactory {
        override fun encoder(mode: Int) = object : SpeechEncoder {
            override fun encode(pcm: ShortArray) = AmrWb.Frame(2, true, ByteArray((AmrWb.frameBits(2) + 7) / 8))
            override fun close() {}
        }
        override fun decoder() = object : SpeechDecoder { override fun decode(frame: AmrWb.Frame?) = ShortArray(AmrWb.FRAME_SAMPLES); override fun close() {} }
    }

    private fun tokens() = Tokens(accessToken = "AT", idToken = "ID", expiresAt = System.currentTimeMillis() / 1000 + 3600,
        mcpttId = alice, mcdataId = null, mcvideoId = null, sipUri = null, clientId = null, refreshToken = "RT", nonce = "n")

    private fun waitFor(what: String, seconds: Int = 10, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + seconds * 1000L
        while (!condition()) {
            if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what")
            Thread.sleep(50)
        }
    }

    /** The server's SDP: an answer to the client's offer in [request], or an offer ([floor] false: no floor control). */
    private fun serverSdp(request: SipRequest? = null, floor: Boolean = true, priority: Int? = null, audioPort: Int = 4002): String {
        val server = LocalMedia("127.0.0.1", audioPort, 5002, 777, floorControl = floor)
        if (request == null) return McpttSdp.offer(server)
        val offer = McpttSdp.remote(part(request, "application/sdp")!!)
        return McpttSdp.answer(if (priority != null) offer.copy(floorPriority = priority) else offer, server)
    }

    private class Lab(val client: McxClient, val service: McpttService, val core: FakeSipCore)

    private fun start(floorPriority: String = "", adhoc: Boolean = true, onAnswer: (SipResponse) -> Unit = {}, security: String = "",
                      statusFor: (SipRequest) -> Int? = { null }, headersFor: (SipRequest) -> List<Pair<String, String>> = { emptyList() },
                      answer: (SipRequest) -> Pair<String, ByteArray>? = { null }): Lab {
        val cores = CopyOnWriteArrayList<FakeSipCore>()
        val client = McxClient(CoroutineScope(SupervisorJob() + Dispatchers.Default), config(floorPriority, security), cms(adhoc),
            connector = { _, _ -> FakeSipCore(bodyFor = answer, onAnswer = onAnswer, statusFor = statusFor, headersFor = { r ->
                // The MCPTT session identity in the 200 (OK)'s Contact (§17.2.5.1.1).
                (if (r.method == "INVITE" && r.to.tag == null) listOf("Contact" to "<sip:mcptt@127.0.0.1:5061;transport=tls;isfocus>") else emptyList()) +
                    headersFor(r) }).also { cores += it } })
        client.tokens = tokens()
        client.serviceProtection = mapOf("mcptt" to (false to false))
        val service = McpttService(client, codecs, silence)
        client.handlers += service
        client.start()
        // With [security], the test has no KMS: MCPTT's key management fails (TS 33.180 clause 5.1.1 step C-2, MCPTT
        // refused, the registration kept) and its key client holds no identity keys, so every PCK fails to authenticate.
        if (security.isEmpty()) waitFor("ready") { client.status.value.phase == "ready" }
        else waitFor("registered, MCPTT keys refused") { client.status.value.registered && client.status.value.mcptt.refused != null }
        return Lab(client, service, cores.last())
    }

    /** A 200 (OK) to an INVITE: the SDP answer and the mcptt-info [info]. */
    private fun ok(request: SipRequest, info: McpttInfo, priority: Int? = null): Pair<String, ByteArray>? {
        if (request.method != "INVITE") return null
        return Multipart.encode(listOf(Part("application/sdp", serverSdp(request, priority = priority).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
    }

    private fun parts(request: SipRequest) = Multipart.parse(request.contentType, request.body)
    private fun info(request: SipRequest) = McpttInfo.parse(parts(request).first { it.mediaType == McpttInfo.CONTENT_TYPE }.text)
    private fun part(request: SipRequest, type: String) = parts(request).firstOrNull { it.mediaType == type }?.text

    private var cseq = 1

    /** A request from the core to the client: an initial INVITE (no [toTag]) or one in the dialog of [callId]. */
    private fun fromCore(core: FakeSipCore, method: String, callId: String, body: Pair<String, ByteArray>?,
                         extra: List<Pair<String, String>> = emptyList(), toTag: String? = null, branch: String = "z9hG4bKc${cseq}") {
        val headers = Headers().add("Via", "SIP/2.0/TLS 127.0.0.1:5061;branch=$branch").add("Max-Forwards", "70")
            .add("From", "<$psi>;tag=srv").add("To", "<sip:alice@mcx.test>" + (toTag?.let { ";tag=$it" } ?: ""))
            .add("Call-ID", callId).add("CSeq", "${cseq++} $method").add("Contact", "<sip:mcptt@127.0.0.1:5061;transport=tls;isfocus>")
            .add("P-Asserted-Identity", "<$psi>")
        extra.forEach { (n, v) -> headers.add(n, v) }
        if (body != null) headers.add("Content-Type", body.first)
        core.send(SipRequest(method, core.contact(), headers, body?.second ?: ByteArray(0)))
    }

    /**
     * TS 37.579-2 6.2.21 (TS 24.379 §11.1.1.2.1.2): the first-to-answer INVITE of the suite, without floor control and with
     * Priv-Answer-Mode Manual, rang with 180 (it had been answered 400: the session type was not known); the user's
     * answer gives 200 with the SDP answer; the BYE with <release-reason> "not selected for call" releases it with that
     * reason (SIP BYE step 1).
     */
    @Test
    fun firstToAnswerInviteRingsAndIsAnswered() {
        val lab = start()
        val info = McpttInfo(sessionType = "first-to-answer", requestUri = alice, callingUserId = bob)
        val body = Multipart.encode(listOf(Part("application/sdp", serverSdp(floor = false).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        fromCore(lab.core, "INVITE", "fta1", body, listOf("Priv-Answer-Mode" to "Manual", "Session-Expires" to "90",
            "Supported" to "timer", "Require" to "timer"))
        val ringing = lab.core.answer()
        assertEquals(180, ringing.status)
        waitFor("ringing") { lab.service.calls.value.firstOrNull()?.state == "ringing" }
        val call = lab.service.calls.value.single()
        assertEquals(CallType.PRIVATE, call.type)
        assertTrue(call.firstToAnswer)
        assertEquals(bob, call.peer)
        assertFalse("no floor control was offered", call.floorControl)
        assertTrue(lab.service.answer())
        val ok = lab.core.answer()
        assertEquals(200, ok.status)
        val answer = McpttSdp.remote(String(ok.body))
        assertFalse(answer.floorControl)
        waitFor("established") { call.state == "established" }
        val bye = McpttInfo(releaseReason = "not selected for call")
        fromCore(lab.core, "BYE", "fta1", McpttInfo.CONTENT_TYPE to bye.encode().toByteArray(), toTag = ok.to.tag)
        assertEquals(200, lab.core.answer().status)
        waitFor("released") { call.state == "released" }
        assertEquals("not selected for call", call.releaseReason)
        lab.client.stop()
    }

    /**
     * §11.1.2 with RFC 3264 §6.1: a call without floor control is answered with the media ready to receive, but its speech
     * goes out only once the 200 (OK) carrying the answer has been sent: none arrives while the 200 is being written.
     */
    @Test
    fun answerWithoutFloorControlSpeaksOnlyOnceTheAnswerIsSent() {
        val rtp = java.net.DatagramSocket(0, java.net.InetAddress.getByName("127.0.0.1")).apply { soTimeout = 2000 }
        val early = java.util.concurrent.atomic.AtomicInteger(-1)
        val lab = start(onAnswer = { response ->
            if (response.status != 200 || !response.headers["CSeq"]!!.endsWith("INVITE")) return@start
            Thread.sleep(400) // the 200 is still being written: speech now would precede the answer
            rtp.soTimeout = 1
            early.set(try { rtp.receive(java.net.DatagramPacket(ByteArray(1500), 1500)); 1 } catch (e: java.net.SocketTimeoutException) { 0 })
            rtp.soTimeout = 2000
        })
        try {
            val info = McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob)
            val body = Multipart.encode(listOf(Part("application/sdp", serverSdp(floor = false, audioPort = rtp.localPort).toByteArray()),
                Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
            fromCore(lab.core, "INVITE", "nf1", body, listOf("Answer-Mode" to "Auto", "Session-Expires" to "90",
                "Supported" to "timer", "Require" to "timer"))
            val ok = generateSequence { lab.core.answer() }.first { it.status >= 200 }
            assertEquals(200, ok.status)
            assertEquals("no speech before the 200 (OK) was sent", 0, early.get())
            rtp.receive(java.net.DatagramPacket(ByteArray(1500), 1500)) // and speech once it was
        } finally {
            rtp.close()
            lab.client.stop()
        }
    }

    /** §11.1.1.2.1.2 step 8 c): a first-to-answer invitee busy on another call answers 486; CANCEL gives 487 (SIP CANCEL 4). */
    @Test
    fun firstToAnswerCancelledBeforeTheAnswer() {
        val lab = start()
        val info = McpttInfo(sessionType = "first-to-answer", requestUri = alice, callingUserId = bob)
        val body = Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        fromCore(lab.core, "INVITE", "fta2", body, listOf("Priv-Answer-Mode" to "Manual"), branch = "z9hG4bKfta2")
        assertEquals(180, lab.core.answer().status)
        waitFor("ringing") { lab.service.calls.value.firstOrNull()?.state == "ringing" }
        val call = lab.service.calls.value.single()
        assertTrue("with floor control", call.floorControl)
        // A second first-to-answer call while ringing: busy.
        fromCore(lab.core, "INVITE", "fta3", body, listOf("Priv-Answer-Mode" to "Manual"), branch = "z9hG4bKfta3")
        assertEquals(486, lab.core.answer().status)
        cseq--
        fromCore(lab.core, "CANCEL", "fta2", null, branch = "z9hG4bKfta2")
        val answers = listOf(lab.core.answer().status, lab.core.answer().status).sorted()
        assertEquals(listOf(200, 487), answers)
        waitFor("released") { call.state == "released" }
        lab.client.stop()
    }

    /**
     * §11.1.1.2.1.1 steps 10 a) and 15 a): the first-to-answer INVITE names two or more targets and the session type
     * "first-to-answer", with no Answer-Mode and no <forwarding-sequence-number> (14B is for private calls); the
     * 200 (OK)'s <mcptt-called-party-id> becomes the peer (200 step 4).
     */
    @Test
    fun firstToAnswerOriginated() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "first-to-answer", calledPartyId = carol)) })
        val call = lab.service.firstToAnswerCall(listOf(bob, carol))
        val invite = lab.core.requests.last { it.method == "INVITE" }
        val sent = info(invite)
        assertEquals("first-to-answer", sent.sessionType)
        assertNull(sent.forwardingSequenceNumber)
        assertNull(invite.headers["Answer-Mode"])
        assertNull(invite.headers["Priv-Answer-Mode"])
        assertEquals(listOf(bob, carol), ResourceLists.parse(part(invite, ResourceLists.CONTENT_TYPE)!!))
        assertEquals(carol, call.peer)
        assertTrue(call.firstToAnswer)
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * §11.1.1.2.1.1 (200 (OK)) step 2 with TS 33.180 §7.2.4.2, as the Linux client's answer_private_key: a protected
     * first-to-answer call offers RTP/SAVP with no key; the 200 (OK)'s a=key-mgmt carries the PCK of the invitee that
     * answered (its IDRi one of the invitees, authenticated), and the speech is under it. One that does not authenticate
     * ends the call: the BYE carries the <release-reason> (2) d)).
     */
    @Test
    fun protectedFirstToAnswerTakesTheAnswersPck() = runBlocking {
        val pck = org.openmcx.client.security.KeyMessage(ByteArray(16) { 3 }, ByteArray(16) { 4 }, 0x10000051, org.openmcx.client.security.Mikey.nowNtp())
        val good = java.util.Base64.getEncoder().encodeToString(byteArrayOf(7, 7))
        var answerKey = good
        val lab = start(answer = { r ->
            if (r.method != "INVITE") null else Multipart.encode(listOf(
                Part("application/sdp", McpttSdp.answer(McpttSdp.remote(part(r, "application/sdp")!!),
                    LocalMedia("127.0.0.1", 4002, 5002, 777, protected = true), keyMgmt = answerKey).toByteArray()),
                Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "first-to-answer", calledPartyId = carol).encode().toByteArray())))
        })
        val security = ClientConfig.parse("""{"name": "a", "domain": "mcx.test", "client_id": "urn:uuid:1",
                "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s", "proxy": "p", "proxy_port": 5061, "transport": "TLS"},
                "idms": {"issuer": "https://idms", "client_id": "c", "redirect_uri": "http://127.0.0.1/cb"}, "cms": "https://cms", "gms": "https://gms",
                "media": {"port_range": [22000, 22400], "amr_wb_mode": 2},
                "security": {"kms_uri": "https://kms", "key_parameter_profile": {}}}""").security!!.copy(protectMedia = true, protectFloor = false)
        ClientConfig::class.java.getDeclaredField("security").apply { isAccessible = true }.set(lab.client.config, security)
        lab.service.pckSender = { carol }
        lab.service.pckAcceptor = { sender, encoded -> if (encoded == good && sender == carol) pck else throw IllegalStateException("not authentic") }
        val call = lab.service.firstToAnswerCall(listOf(bob, carol))
        val offer = McpttSdp.remote(part(lab.core.requests.last { it.method == "INVITE" }, "application/sdp")!!)
        assertTrue(offer.protected)
        assertNull(offer.keyMgmt)
        assertEquals("established", call.state)
        assertEquals(pck to null, call.keys)
        assertEquals(carol, call.peer)
        val invitee = org.openmcx.client.mcvideo.CallProtection.privateCall(null, pck, localInitiator = false, mcvideo = false)
        val rtp = byteArrayOf(0x80.toByte(), 0x60, 0, 1, 0, 0, 1, 0x40, 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4)
        assertTrue(rtp.contentEquals(call.media!!.protection!!.unprotectRtp(invitee.protectRtp(rtp)!!)))
        lab.service.hangup(call)
        answerKey = java.util.Base64.getEncoder().encodeToString(byteArrayOf(1))
        val failure = runCatching { lab.service.firstToAnswerCall(listOf(bob, carol)) }.exceptionOrNull()
        assertTrue("$failure", failure?.message?.contains("PCK refused") == true)
        val bye = lab.core.requests.last { it.method == "BYE" }
        assertTrue(String(bye.body).contains("authentication of the MIKEY-SAKE I_MESSAGE failed"))
        lab.client.stop()
    }

    /**
     * §11.1.1.2.1.1 with protected media (TS 33.180 §7.2.4.2): the first-to-answer offer is RTP/SAVP without key
     * material; a 200 (OK) whose answer brings no PCK that authenticates (200 step 2) d)) has the call released by a BYE
     * whose MCPTT-Info gives the <release-reason> "authentication of the MIKEY-SAKE I_MESSAGE failed" (ii) A)).
     */
    @Test
    fun protectedFirstToAnswerWithoutAValidPckIsReleased() = runBlocking {
        val lab = start(security = """"security": {"kms_uri": "https://kms:8443", "key_parameter_profile": {}, "protect_media": true},""",
            answer = { r -> ok(r, McpttInfo(sessionType = "first-to-answer", calledPartyId = carol)) })
        val failed = runCatching { lab.service.firstToAnswerCall(listOf(bob, carol)) }.exceptionOrNull()
        assertTrue("$failed", failed is CallError && failed.message!!.contains("PCK refused"))
        val invite = lab.core.requests.last { it.method == "INVITE" }
        val offer = McpttSdp.remote(part(invite, "application/sdp")!!)
        assertTrue("SRTP offered", offer.protected)
        assertNull("no key material in the request", offer.keyMgmt)
        waitFor("the BYE") { lab.core.requests.any { it.method == "BYE" } }
        val bye = lab.core.requests.last { it.method == "BYE" }
        assertEquals(GroupCallRules.PCK_FAILED, McpttInfo.parse(String(bye.body)).releaseReason)
        assertTrue(lab.service.calls.value.isEmpty())
        lab.client.stop()
    }

    @Test(expected = IllegalArgumentException::class)
    fun firstToAnswerNeedsTwoTargets() = runBlocking { start().service.firstToAnswerCall(listOf(bob)); Unit }

    /** §10.1.2.2.1.1 step 13: a chat group call's INVITE: session type "chat", the group in <mcptt-request-uri>. */
    @Test
    fun chatCallJoin() = runBlocking {
        val chat = "sip:operations-chat@mcx.test"
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "chat", callingGroupId = chat)) })
        val call = lab.service.chatCall(chat)
        val sent = info(lab.core.requests.last { it.method == "INVITE" })
        assertEquals("chat", sent.sessionType)
        assertEquals(chat, sent.requestUri)
        assertEquals("urn:uuid:1", sent.clientId)
        assertEquals(CallType.CHAT, call.type)
        assertEquals("established", call.state)
        // Leave (BYE, §10.1.2.2.3.1), then join again: a new INVITE.
        lab.service.hangup(call)
        assertTrue(lab.core.requests.any { it.method == "BYE" })
        val again = lab.service.chatCall(chat)
        assertEquals(2, lab.core.requests.count { it.method == "INVITE" && info(it).sessionType == "chat" })
        lab.service.hangup(again)
        lab.client.stop()
    }

    /** §6.2.8.2 step 1: a broadcast group call's INVITE has <broadcast-ind> true; its floor messages carry bit B. */
    @Test
    fun broadcastCall() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group, broadcast = true)) })
        val call = lab.service.broadcastCall(group)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertTrue(String(invite.body), "<broadcast-ind>true</broadcast-ind>" in String(invite.body))
        assertEquals(true, info(invite).broadcast)
        assertTrue(call.broadcast)
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * TS 24.380 §14.3.3: a group call offers the configured floor priority in "mc_priority"; the Floor Request's priority
     * is the one the server answered (here lowered to 5).
     */
    @Test
    fun floorPriorityOfferedAndNegotiated() = runBlocking {
        val lab = start(floorPriority = ", \"floor_priority\": 90",
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group), priority = 5) })
        val call = lab.service.groupCall(group)
        val offer = McpttSdp.remote(part(lab.core.requests.last { it.method == "INVITE" }, "application/sdp")!!)
        assertEquals(90, offer.floorPriority)
        assertEquals(5, call.floorPriority)
        lab.service.hangup(call)
        // A private call offers none.
        lab.client.stop()
    }

    /**
     * §17.2.2.1.1 step 12: an ad hoc call by criteria carries <call-participants-criterias> and no resource list;
     * §17.2.6.1.1: a modification of its list is a re-INVITE with the mcptt-info as established and the entries with
     * "method" INVITE or BYE; of its criteria, the new criteria and no list.
     */
    @Test
    fun adhocByCriteriaAndModified() = runBlocking {
        val adhoc = "sip:adhoc-1@mcx.test"
        // A <preconfigured-group-id> in the 2xx keys nothing when the media are clear (§17.2.2.1.1 2xx step 3).
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "adhoc", callingGroupId = adhoc, preconfiguredGroupId = "sip:adhoc-security@mcx.test")) })
        val call = lab.service.adhocCall(emptyList(), criteria = "affiliated:$group")
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals("affiliated:$group", info(invite).participantCriteria)
        assertNull(part(invite, ResourceLists.CONTENT_TYPE))
        assertEquals(adhoc, call.groupId)
        // A client without protected media asks for no end-to-end security (§17.2.2.1.1 step 10 c) iii)) and offers RTP/AVP.
        assertNull(info(invite).endToEndSecurity)
        assertTrue(part(invite, "application/sdp")!!.contains("RTP/AVP"))
        assertNull(call.securityGroup)
        lab.service.modifyAdhoc(invite = listOf(carol), remove = listOf(bob))
        val reinvite = lab.core.requests.last { it.method == "INVITE" }
        assertTrue(reinvite.to.tag != null)
        assertEquals(adhoc, info(reinvite).callingGroupId)
        assertEquals(listOf("$carol;method=INVITE", "$bob;method=BYE"), ResourceLists.parse(part(reinvite, ResourceLists.CONTENT_TYPE)!!))
        lab.service.modifyAdhoc(criteria = "affiliated:sip:other@mcx.test")
        val third = lab.core.requests.last { it.method == "INVITE" }
        assertEquals("affiliated:sip:other@mcx.test", info(third).participantCriteria)
        assertNull(part(third, ResourceLists.CONTENT_TYPE))
        assertEquals("affiliated:sip:other@mcx.test", call.criteria)
        // Leave without releasing, then rejoin by the session identity (§17.2.4.1.1, §17.2.5.1.1).
        lab.service.hangup(call, releaseAll = false)
        assertNull(lab.core.requests.last { it.method == "BYE" }.headers["Reason"])
        val again = lab.service.rejoinAdhoc()
        val rejoin = lab.core.requests.last { it.method == "INVITE" }
        assertTrue(rejoin.uri, rejoin.uri.startsWith("sip:mcptt@127.0.0.1"))
        assertEquals("adhoc", info(rejoin).sessionType)
        lab.service.hangup(again)
        lab.client.stop()
    }

    /**
     * TS 24.379 §16.2.1.1: the regroup request is a MESSAGE to the PSI with the client ID and the regroup document;
     * §16.2.1.3: the server's notice is stored, a call on the regroup names the user's constituent group in
     * <associated-group-id> (§10.1.1.2.1.1 step 14 d)); §16.2.1.4 the removal forgets it.
     */
    @Test
    fun regroupRequestNoticeAndCall() = runBlocking {
        val regroup = "sip:operations-regroup-1@mcx.test"
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = regroup)) })
        val result = lab.service.regroups.request("create", regroup, "sip:operations-preconf@mcx.test", groups = listOf(group, "sip:south@mcx.test"))
        assertEquals(200, result.status)
        val message = lab.core.requests.last { it.method == "MESSAGE" }
        assertEquals(psi, message.uri)
        assertEquals("urn:uuid:1", info(message).clientId)
        val sent = Regroup.parse(part(message, Regroup.CONTENT_TYPE)!!)
        assertEquals(listOf(group, "sip:south@mcx.test"), sent.groups)
        val notice = Regroup("create", regroup, "sip:operations-preconf@mcx.test", groups = listOf(group, "sip:south@mcx.test"))
        lab.core.message(Regroup.CONTENT_TYPE, notice.encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("notified") { regroup in lab.service.regroups.state.value.regroups }
        // TS 33.180 §7.3.11: its calls are keyed with the preconfigured group's GMK; the constituent groups with theirs.
        assertEquals("sip:operations-preconf@mcx.test", lab.service.regroups.keyGroupOf(regroup))
        assertEquals(group, lab.service.regroups.keyGroupOf(group))
        val call = lab.service.groupCall(regroup)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals(regroup, info(invite).requestUri)
        assertEquals(group, info(invite).associatedGroupId)
        assertEquals(group, call.associatedGroup)
        lab.service.hangup(call)
        lab.core.message(Regroup.CONTENT_TYPE, Regroup("remove", regroup, null).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("forgotten") { regroup !in lab.service.regroups.state.value.regroups }
        assertEquals(regroup, lab.service.regroups.keyGroupOf(regroup))
        lab.client.stop()
    }

    /**
     * TS 24.379 §16.2.1.2 1): a regroup this client knows to be in the in-progress emergency state (here: its call is an
     * emergency call) is not removed: the user is told, no MESSAGE is sent. Once the call is over, it is removed.
     */
    @Test
    fun regroupRemovalRefusedInEmergency() = runBlocking {
        val regroup = "sip:operations-regroup-2@mcx.test"
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = regroup)) })
        lab.core.message(Regroup.CONTENT_TYPE, Regroup("create", regroup, "sip:operations-preconf@mcx.test", groups = listOf(group)).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("notified") { regroup in lab.service.regroups.state.value.regroups }
        val call = lab.service.groupCall(regroup)
        // Another member's emergency: the server's re-INVITE puts the call into it (§6.2.8.1).
        val invite = lab.core.requests.last { it.method == "INVITE" }
        val body = Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = regroup, callingUserId = bob, emergency = true).encode().toByteArray())))
        fromCore(lab.core, "INVITE", invite.callId, body, toTag = invite.from.tag, branch = "z9hG4bKrg2")
        assertEquals(200, lab.core.answer().status)
        waitFor("emergency") { call.priority == "emergency" }
        val messages = lab.core.requests.count { it.method == "MESSAGE" }
        val refused = runCatching { lab.service.regroups.request("remove", regroup) }.exceptionOrNull()
        assertTrue(refused?.message.orEmpty(), refused?.message.orEmpty().contains("in-progress emergency state"))
        assertEquals(messages, lab.core.requests.count { it.method == "MESSAGE" })
        lab.service.hangup(call)
        waitFor("released") { lab.service.calls.value.none { it.state != "released" } }
        assertEquals(200, lab.service.regroups.request("remove", regroup).status)
        lab.client.stop()
    }

    /**
     * TS 24.380 §13.3.3 2. A): a group whose document names the temporary group it is in (<on-network-regrouped>, TS 24.481
     * §7.2.4.2): its calls are keyed with the temporary group's GMK once held, and no longer when that is torn down.
     */
    @Test
    fun aRegroupedGroupUsesTheTemporaryGroupsKey() = runBlocking {
        val temporary = "sip:temporary-1@mcx.test"
        val lab = start()
        groupDocument = "<group xmlns=\"urn:oma:xml:poc:list-service\"><list-service uri=\"$group\"><on-network-regrouped " +
            "temporary-MCPTT-group-ID=\"$temporary\"/></list-service></group>"
        lab.client.refreshGroupDocument(group)
        assertEquals("the temporary group's GMK is not held", group, lab.service.callKeyGroupOf(group))
        lab.client.mcpttGroupKeys!!.add(temporary, org.openmcx.client.security.KeyMessage(ByteArray(16), ByteArray(16), 0x12345678L,
            org.openmcx.client.security.Mikey.nowNtp() - 10))
        assertEquals(temporary, lab.service.callKeyGroupOf(group))
        lab.core.message(Regroup.CONTENT_TYPE, Regroup("remove", temporary, null).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("torn down") { lab.service.callKeyGroupOf(group) == group }
        lab.client.stop()
    }

    /** A regroup notice that does not come from this user's participating function is refused. */
    @Test
    fun regroupNoticeFromAnotherSourceIsRefused() {
        val lab = start()
        lab.core.message(Regroup.CONTENT_TYPE, Regroup("create", "sip:x@mcx.test", "sip:p@mcx.test", groups = listOf(group)).encode(),
            from = "sip:intruder@mcx.test")
        assertEquals(403, lab.core.answer().status)
        assertTrue(lab.service.regroups.state.value.regroups.isEmpty())
        lab.client.stop()
    }

    @Test
    fun privateCallOffersNoFloorPriority() = runBlocking {
        val lab = start(floorPriority = ", \"floor_priority\": 90",
            answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        val call = lab.service.privateCall(bob)
        assertNull(McpttSdp.remote(part(lab.core.requests.last { it.method == "INVITE" }, "application/sdp")!!).floorPriority)
        assertNotNull(call.dialog)
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * TS 24.379 §10.1.1.2.1.6 3) b) ii) B): a re-INVITE with <emergency-ind> and <alert-ind> "false" and <originated-by>
     * cancels that user's alert along with the call's emergency state (the server sends the joined members no MESSAGE
     * then, §12.1.3.2 2) d)): this user's own alert, or another member's. A re-INVITE without <alert-ind> cancels none.
     */
    @Test
    fun alertCancelledInCallReinvite() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val cancelled = CopyOnWriteArrayList<Triple<String, String, String?>>()
        lab.service.onAlertCancelledInCall = { g, originator, by -> cancelled += Triple(g, originator, by) }
        val call = lab.service.groupCall(group)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        fun reinvite(info: McpttInfo, branch: String) {
            val body = Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
            fromCore(lab.core, "INVITE", invite.callId, body, toTag = invite.from.tag, branch = branch)
            assertEquals(200, lab.core.answer().status)
        }
        reinvite(McpttInfo(callingGroupId = group, callingUserId = bob, emergency = false, alert = false, originatedBy = alice), "z9hG4bKac1")
        waitFor("own alert cancelled") { cancelled.size == 1 }
        assertEquals(Triple(group, alice, bob), cancelled.single())
        reinvite(McpttInfo(callingGroupId = group, callingUserId = bob, emergency = false, alert = false, originatedBy = carol), "z9hG4bKac2")
        waitFor("carol's alert cancelled") { cancelled.size == 2 }
        assertEquals(Triple(group, carol, bob), cancelled.last())
        reinvite(McpttInfo(callingGroupId = group, callingUserId = bob, emergency = false), "z9hG4bKac3")
        Thread.sleep(300)
        assertEquals(2, cancelled.size)
        assertEquals("normal", call.priority)
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * TS 24.379 §6.2.8.1.3 third case, §10.1.1.2.1.4 2): the emergency cancellation of a group call with the user's own
     * alert up carries <alert-ind> "false" with <emergency-ind> "false"; the 2xx ends the alert ("MEA 1"). Without an
     * alert up ("MEA 1" already) only the emergency is cancelled.
     */
    @Test
    fun emergencyCancelledWithTheOwnAlert() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val call = lab.service.groupCall(group)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        // The server makes the call an emergency call.
        val body = Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = bob, emergency = true).encode().toByteArray())))
        fromCore(lab.core, "INVITE", invite.callId, body, toTag = invite.from.tag, branch = "z9hG4bKec1")
        assertEquals(200, lab.core.answer().status)
        waitFor("emergency") { call.priority == "emergency" }
        var alertUp = true
        val cancelled = CopyOnWriteArrayList<String>()
        lab.service.ownAlertUp = { alertUp && it == group }
        lab.service.onOwnAlertCancelled = { cancelled += it; alertUp = false }
        assertTrue(runCatching { lab.service.setPriority(emergency = false, enabled = false, withAlert = true) }.isFailure)
        lab.service.setPriority(emergency = true, enabled = false, withAlert = true)
        fun sentInfo() = McpttInfo.parse(Multipart.parse(lab.core.requests.last { it.method == "INVITE" }.contentType,
            lab.core.requests.last { it.method == "INVITE" }.body).first { it.mediaType == McpttInfo.CONTENT_TYPE }.text)
        assertEquals(false, sentInfo().emergency)
        assertEquals(false, sentInfo().alert)
        assertEquals(listOf(group), cancelled)
        assertEquals("normal", call.priority)
        // §6.2.8.1.3 / §6.2.8.1.14 "MEG 3", then §10.1.1.2.1.4 (2xx) 2): "MEG 1: no-emergency".
        assertEquals(Meg.NO_EMERGENCY, lab.service.groupStore.of(group).meg)
        lab.service.hangup(call)
        lab.client.stop()
    }

    private val priorities = mapOf("mcptt" to mapOf("emergency" to "mcpttp.15", "imminent" to "mcpttp.14", "normal" to "mcpttp.4"))

    private fun reinviteFromCore(lab: Lab, invite: SipRequest, info: McpttInfo, branch: String, method: String = "INVITE") {
        val body = if (method == "INVITE") Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray()))) else McpttInfo.CONTENT_TYPE to info.encode().toByteArray()
        fromCore(lab.core, method, invite.callId, body, toTag = invite.from.tag, branch = branch,
            extra = if (method == "INFO") listOf("Info-Package" to "g.3gpp.mcptt-info") else emptyList())
        assertEquals(200, lab.core.answer().status)
    }

    /**
     * TS 24.379 annex G with §6.2.8.1.1 2), 5), §6.2.8.1.4 1) and §6.2.8.1.17 3): an emergency group call's INVITE moves
     * the group to "MEGC 2", "MEG 4"; its 2xx to "MEGC 3", "MEG 2"; its release back to "MEGC 1" with the group left in
     * "MEG 2: in-progress". The MCPTT emergency state is set (G.1).
     */
    @Test
    fun emergencyGroupCallStates() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        lab.client.serviceResourcePriorities = priorities
        val call = lab.service.groupCall(group, "emergency")
        assertEquals(true, info(lab.core.requests.last { it.method == "INVITE" }).emergency)
        val granted = lab.service.groupStore.of(group)
        assertEquals(Meg.IN_PROGRESS, granted.meg)
        assertEquals(Megc.GRANTED, granted.megc)
        assertTrue(lab.service.groupStore.emergencyState.value)
        lab.service.hangup(call)
        waitFor("released") { lab.service.calls.value.none { it.state != "released" } }
        assertEquals(GroupPriorityStates(meg = Meg.IN_PROGRESS), lab.service.groupStore.of(group))
        lab.client.stop()
    }

    /** §6.2.8.1.5 1) a), b): a refused emergency group call: "MEGC 1", "MEG 4" back to "MEG 1". */
    @Test
    fun refusedEmergencyGroupCallStates() = runBlocking {
        val lab = start(statusFor = { r -> if (r.method == "INVITE" && r.to.tag == null) 403 else null })
        lab.client.serviceResourcePriorities = priorities
        assertTrue(runCatching { lab.service.groupCall(group, "emergency") }.isFailure)
        assertEquals(GroupPriorityStates(), lab.service.groupStore.of(group))
        assertTrue(lab.service.groupStore.shown.value.isEmpty())
        lab.client.stop()
    }

    /**
     * §6.2.8.1.9, §6.2.8.1.4 2) and §6.2.8.1.13 3): an imminent peril upgrade whose 2xx has warning 149 stays requested
     * ("MIGC 2", "MIG 4"); the INFO then says the group is in its emergency state: "MIG 1", "MIGC 1", "MEG 2".
     */
    @Test
    fun imminentPerilUpgradeSettledByInfo() = runBlocking {
        val lab = start(headersFor = { r -> if (r.method == "INVITE" && r.to.tag != null) listOf("Warning" to "399 mcptt.test \"149 SIP INFO request pending\"") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        lab.client.serviceResourcePriorities = priorities
        val call = lab.service.groupCall(group)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        lab.service.setPriority(emergency = false, enabled = true)
        assertEquals(true, info(lab.core.requests.last { it.method == "INVITE" }).imminentPeril)
        val pending = lab.service.groupStore.of(group)
        assertEquals(Migc.REQUESTED, pending.migc)
        assertEquals(Mig.CONFIRM_PENDING, pending.mig)
        reinviteFromCore(lab, invite, McpttInfo(callingGroupId = group, callingUserId = bob, emergency = true, imminentPeril = false), "z9hG4bKip1", "INFO")
        waitFor("emergency") { call.priority == "emergency" }
        assertEquals(GroupPriorityStates(meg = Meg.IN_PROGRESS), lab.service.groupStore.of(group))
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * TS 24.379 §6.3.3.3 (the acknowledged group call, what its originator receives): step 1) a) ii), the 200 (OK) with
     * "the warning text set to "111 group call proceeded without all required group members"" is kept with the call;
     * the SIP INFO request (g.3gpp.mcptt-info) that follows the ACK, with a <non-acknowledged-user> per invited member
     * that has not answered (annex F.1.3 n)), is answered 200 (OK) and its MCPTT IDs kept; the group's priority states
     * are untouched. An INFO without the info package changes nothing; a 2xx without the warning shows nothing.
     */
    @Test
    fun acknowledgedGroupCallOutcome() = runBlocking {
        val carol = "sip:carol@mcx.test"
        val lab = start(headersFor = { r -> if (r.method == "INVITE" && r.to.tag == null)
                listOf("Warning" to "399 mcx.test \"111 group call proceeded without all required group members\"") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val call = lab.service.groupCall(group)
        assertEquals("proceeded-without-required", call.acknowledgement)
        assertTrue(call.nonAcknowledgedUsers.isEmpty())
        assertEquals("established", call.state)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        val notice = McpttInfo(requestUri = "sip:alice@mcx.test", callingGroupId = group, nonAcknowledgedUsers = listOf(bob, carol))
        val encoded = notice.encode()
        assertEquals(2, Regex("<non-acknowledged-user[^>]*><mcpttURI>").findAll(encoded).count())
        assertEquals(listOf(bob, carol), McpttInfo.parse(encoded).nonAcknowledgedUsers)
        // Without the info package: answered as any other INFO, the list not taken.
        fromCore(lab.core, "INFO", invite.callId, McpttInfo.CONTENT_TYPE to encoded.toByteArray(), toTag = invite.from.tag, branch = "z9hG4bKna0")
        assertEquals(200, lab.core.answer().status)
        assertTrue(call.nonAcknowledgedUsers.isEmpty())
        reinviteFromCore(lab, invite, notice, "z9hG4bKna1", "INFO")
        waitFor("the list") { call.nonAcknowledgedUsers == listOf(bob, carol) }
        assertEquals("proceeded-without-required", call.acknowledgement)
        assertEquals(GroupPriorityStates(), lab.service.groupStore.of(group))
        assertEquals("established", call.state)
        lab.service.hangup(call)
        lab.client.stop()

        // Every required member acknowledged: no warning, nothing kept.
        val plain = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val other = plain.service.groupCall(group)
        assertNull(other.acknowledgement)
        plain.service.hangup(other)
        plain.client.stop()
        // The warn-code is the first word of the quoted warn-text of a warning-value (clause 4.4).
        assertEquals("proceeded-without-required", org.openmcx.client.mcptt.AcknowledgedCall.outcome(listOf("399 a \"149 SIP INFO request pending\"", "399 a \"111 group call proceeded\"")))
        assertNull(org.openmcx.client.mcptt.AcknowledgedCall.outcome(listOf("399 a \"1110 other\"", "399 a \"text 111\"")))
    }

    /**
     * §6.2.8.1.3 third case 2) b), §10.1.1.2.1.4 (2xx) 4) and §6.2.8.1.13 4): the user's own alert ("MEA 3", in the
     * store the app shares with the EmergencyAlerts) cancelled with the call's emergency is "MEA 4"; a 2xx with warning
     * 149 leaves it so, and the INFO's <alert-ind> "false" ends it ("MEA 1"). The app is not told before (no
     * onOwnAlertCancelled).
     */
    @Test
    fun alertCancelWithTheCallSettledByInfo() = runBlocking {
        val lab = start(headersFor = { r -> if (r.method == "INVITE" && r.to.tag != null) listOf("Warning" to "399 mcptt.test \"149 SIP INFO request pending\"") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val told = CopyOnWriteArrayList<String>()
        lab.service.onOwnAlertCancelled = { told += it }
        val call = lab.service.groupCall(group)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        reinviteFromCore(lab, invite, McpttInfo(callingGroupId = group, callingUserId = bob, emergency = true), "z9hG4bKai1")
        waitFor("emergency") { call.priority == "emergency" }
        lab.service.groupStore.update(group) { it.copy(mea = Mea.INITIATED) }
        lab.service.setPriority(emergency = true, enabled = false, withAlert = true)
        assertEquals(false, info(lab.core.requests.last { it.method == "INVITE" }).alert)
        assertEquals(Mea.CANCEL_PENDING, lab.service.groupStore.of(group).mea)
        assertTrue(told.isEmpty())
        reinviteFromCore(lab, invite, McpttInfo(callingGroupId = group, callingUserId = alice, alert = false), "z9hG4bKai2", "INFO")
        waitFor("MEA 1") { lab.service.groupStore.of(group).mea == Mea.NO_ALERT }
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * TS 24.379 §6.3.3.3: a group call answered 200 (OK) with warning 111 went ahead without all required members; the
     * SIP INFO request (Info-Package g.3gpp.mcptt-info) with the <non-acknowledged-user> list after the ACK is answered
     * 200 (OK) and kept with the call, as the in-dialog SIP MESSAGE notice of steps 1) b), c); the group's priority
     * states are untouched. A call answered without the warning shows nothing; a 480 with warning 112 is "abandoned".
     */
    @Test
    fun acknowledgedGroupCall() = runBlocking {
        var warning: String? = "399 mcx.test \"111 group call proceeded without all required group members\""
        val lab = start(headersFor = { r -> if (r.method == "INVITE" && r.to.tag == null && warning != null) listOf("Warning" to warning!!) else emptyList() },
            statusFor = { r -> if (r.method == "INVITE" && r.to.tag == null && warning?.contains("\"112 ") == true) 480 else null },
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val call = lab.service.groupCall(group)
        assertEquals("proceeded-without-required", call.acknowledgement)
        assertTrue(call.nonAcknowledgedUsers.isEmpty())
        val invite = lab.core.requests.last { it.method == "INVITE" }
        reinviteFromCore(lab, invite, McpttInfo(requestUri = alice, callingGroupId = group, nonAcknowledgedUsers = listOf(bob, carol)), "z9hG4bKak1", "INFO")
        waitFor("list") { call.nonAcknowledgedUsers.isNotEmpty() }
        assertEquals(listOf(bob, carol), call.nonAcknowledgedUsers)
        assertEquals(GroupPriorityStates(), lab.service.groupStore.of(group))
        fromCore(lab.core, "MESSAGE", invite.callId, "text/plain" to "group call proceeded without all required group members".toByteArray(),
            toTag = invite.from.tag, branch = "z9hG4bKak2")
        assertEquals(200, lab.core.answer().status)
        waitFor("notice") { call.acknowledgementNotices == 1 }
        lab.service.hangup(call)
        waitFor("released") { lab.service.calls.value.none { it.state != "released" } }
        warning = null
        val plain = lab.service.groupCall(group)
        assertNull(plain.acknowledgement)
        lab.service.hangup(plain)
        waitFor("released") { lab.service.calls.value.none { it.state != "released" } }
        warning = "399 mcx.test \"112 group call abandoned due to required group members not part of the group session\""
        assertTrue(runCatching { lab.service.groupCall(group) }.isFailure)
        waitFor("abandoned") { lab.service.history.any { it.acknowledgement == "abandoned" } }
        lab.client.stop()
    }

    /**
     * TS 24.379 §6.2.8.3.2 with its alert: <emergency-ind> and <alert-ind> "true" and the alert's location (3) b));
     * "MEPC 2", "MEPP 4", "MPEA 2" and the MCPTT emergency state set as it goes; the 2xx (§6.2.8.3.4) "MEPC 3", "MEPP 2",
     * "MPEA 3". The cancel with the alert (§6.2.8.3.6 third case) sends <alert-ind> "false", "MPEA 4", the state
     * cleared; its 2xx (§11.1.1.2.1.4) "MEPP 1", "MEPC 1", "MPEA 1".
     */
    @Test
    fun emergencyPrivateCallWithAlertStates() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        lab.client.serviceResourcePriorities = priorities
        lab.service.emergencyLocation = { "<?xml version=\"1.0\"?><location-info/>" }
        val call = lab.service.privateCall(bob, emergency = true, alert = true)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals(true, info(invite).emergency)
        assertEquals(true, info(invite).alert)
        assertNotNull(part(invite, org.openmcx.client.location.LocationService.MCPTT.mime))
        assertEquals(PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS, Mpea.INITIATED), call.privateStates)
        assertTrue(lab.service.groupStore.emergencyState.value)
        lab.service.setPriority(emergency = true, enabled = false, withAlert = true)
        val cancel = lab.core.requests.last { it.method == "INVITE" }
        assertEquals(false, info(cancel).emergency)
        assertEquals(false, info(cancel).alert)
        assertEquals(PrivatePriorityStates(), call.privateStates)
        assertFalse(lab.service.groupStore.emergencyState.value)
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * §11.1.1.2.1.4 (4xx to 6xx) 3): a refused cancel without an MCPTT-Info body leaves the call in "MEPP 2"; §11.1.1.2.1.3
     * 2) b), c): the peer's re-INVITE with <emergency-ind> "false" then "MEPP 1", "MEPC 1"; §6.2.8.1.18 on release.
     */
    @Test
    fun emergencyPrivateCallCancelRefusedThenIndicated() = runBlocking {
        var refuse = false
        val lab = start(statusFor = { r -> if (refuse && r.method == "INVITE" && r.to.tag != null) 403 else null },
            answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        lab.client.serviceResourcePriorities = priorities
        val call = lab.service.privateCall(bob, emergency = true)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertNull(part(invite, org.openmcx.client.location.LocationService.MCPTT.mime))
        assertEquals(PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS), call.privateStates)
        refuse = true
        assertTrue(runCatching { lab.service.setPriority(emergency = true, enabled = false) }.isFailure)
        refuse = false
        assertEquals(PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS), call.privateStates)
        reinviteFromCore(lab, invite, McpttInfo(callingUserId = bob, emergency = false), "z9hG4bKpc1")
        waitFor("MEPP 1") { call.privateStates == PrivatePriorityStates() }
        lab.service.hangup(call)
        lab.client.stop()
    }

    /** §10.1.1.2.1.4 (4xx to 6xx) 1): a refused emergency cancel puts the group back in "MEG 2: in-progress". */
    @Test
    fun refusedEmergencyCancel() = runBlocking {
        var refuse = false
        val lab = start(statusFor = { r -> if (refuse && r.method == "INVITE" && r.to.tag != null) 403 else null },
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val call = lab.service.groupCall(group)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        reinviteFromCore(lab, invite, McpttInfo(callingGroupId = group, callingUserId = bob, emergency = true), "z9hG4bKrc1")
        waitFor("emergency") { call.priority == "emergency" }
        assertEquals(Meg.IN_PROGRESS, lab.service.groupStore.of(group).meg)
        refuse = true
        assertTrue(runCatching { lab.service.setPriority(emergency = true, enabled = false) }.isFailure)
        assertEquals(Meg.IN_PROGRESS, lab.service.groupStore.of(group).meg)
        assertEquals("emergency", call.priority)
        refuse = false
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * §10.1.1.2.1.6 1) d), 4) b): the emergency and imminent peril indications of a group call's re-INVITE set the
     * group's states (onGroupPriority, to the MCPTT EmergencyAlerts); a private call's do not.
     */
    @Test
    fun groupCallIndicationsReachTheGroupState() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val seen = CopyOnWriteArrayList<List<Any?>>()
        lab.service.onGroupPriority = { g, user, emergency, imminent -> seen += listOf(g, user, emergency, imminent) }
        val call = lab.service.groupCall(group)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        val body = Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = bob, imminentPeril = true).encode().toByteArray())))
        fromCore(lab.core, "INVITE", invite.callId, body, toTag = invite.from.tag, branch = "z9hG4bKgp1")
        assertEquals(200, lab.core.answer().status)
        waitFor("indication") { seen.isNotEmpty() }
        assertEquals(listOf(group, bob, null, true), seen.single())
        assertEquals("imminent", call.priority)
        lab.service.hangup(call)
        lab.client.stop()
    }

    /** §17.2.2.1.2 4) b): an ad hoc group call invited with <adhoc-emergency-ind> "true" is an emergency call (MEAG). */
    @Test
    fun adhocEmergencyIndicationOfAnIncomingCall() {
        val lab = start()
        val adhoc = "sip:adhoc-9@mcx.test"
        val info = McpttInfo(sessionType = "adhoc", callingGroupId = adhoc, callingUserId = bob, requestUri = alice).encode()
            .replace("</mcptt-Params>", "<anyExt><adhoc-emergency-ind>true</adhoc-emergency-ind></anyExt></mcptt-Params>")
        assertEquals(true, McpttInfo.parse(info).adhocEmergency)
        val body = Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.toByteArray())))
        fromCore(lab.core, "INVITE", "ahe1", body, listOf("Answer-Mode" to "Auto"))
        waitFor("answered") { lab.core.answers.any { it.status == 200 } || lab.service.calls.value.isNotEmpty() }
        waitFor("the call") { lab.service.calls.value.any { it.groupId == adhoc } }
        val call = lab.service.calls.value.single { it.groupId == adhoc }
        assertEquals("emergency", call.priority)
        // §17.2.2.1.2 4) b), c): "MEAG 2: in-progress" ("on behalf of another user", G.15), "MIAGC 1", "MIAG 1".
        assertEquals(AdhocPriorityStates(meag = Meag.IN_PROGRESS), call.adhocStates)
        // §17.2.3.1.2 with §6.2.8.1.27 and G.15: the server's release ends the ad hoc group's emergency ("MEAG 1").
        waitFor("established") { call.state == "established" }
        fromCore(lab.core, "BYE", "ahe1", null, toTag = lab.core.answers.last { it.status == 200 }.to.tag)
        waitFor("released") { call.state == "released" }
        assertEquals(AdhocPriorityStates(), call.adhocStates)
        lab.client.stop()
    }

    /** The user profile of the priority ad hoc rights (§6.2.8.1.24): <allow-emergency-adhoc-group-call>, <allow-imminent-peril-adhoc-group-call>. */
    private fun adhocPriorityProfile(allowed: Boolean) = org.openmcx.client.documents.UserProfile.parse(
        "<mcptt-user-profile xmlns=\"urn:3gpp:mcptt:user-profile:1.0\" xmlns:cp=\"urn:ietf:params:xml:ns:common-policy\" " +
            "XUI-URI=\"$alice\" user-profile-index=\"1\"><Common index=\"1\"/><cp:ruleset><cp:rule id=\"r\"><cp:actions>" +
            "<allow-emergency-adhoc-group-call>$allowed</allow-emergency-adhoc-group-call><allow-imminent-peril-adhoc-group-call>$allowed" +
            "</allow-imminent-peril-adhoc-group-call></cp:actions></cp:rule></cp:ruleset></mcptt-user-profile>")

    /**
     * TS 24.379 annex G.15, G.16 with §6.2.8.1.21, §6.2.8.1.22 and §6.2.8.1.27 (on demand, §17.2.2.1.1 15), 2xx 6),
     * §17.2.3.1.1): the emergency ad hoc call's INVITE carries <adhoc-emergency-ind> and the emergency Resource-Priority,
     * sets the MCPTT emergency state, "MEAGC 2" and "MEAG 4"; its 2xx "MEAGC 3", "MEAG 2"; the originator's release for
     * all "MEAG 3" as the BYE goes, then "MEAG 1", "MEAGC 1" and the MCPTT emergency state cleared (G.1: "MCPTT emergency
     * adhoc group call cancelled by initiator"). A priority re-INVITE is refused here: §17.2 has none for an ad hoc call.
     */
    @Test
    fun emergencyAdhocCallStates() = runBlocking {
        val adhoc = "sip:adhoc-2@mcx.test"
        // The call's states as each request reaches the core.
        val seen = CopyOnWriteArrayList<Pair<String, AdhocPriorityStates>>()
        var started: Lab? = null
        val lab = start(answer = { r -> started?.service?.calls?.value?.firstOrNull()?.let { seen += r.method to it.adhocStates }
            ok(r, McpttInfo(sessionType = "adhoc", callingGroupId = adhoc)) })
        started = lab
        lab.client.serviceResourcePriorities = priorities
        val call = lab.service.adhocCall(listOf(bob, carol), priority = "emergency")
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals(true, info(invite).adhocEmergency)
        assertNull(info(invite).emergency)
        assertEquals("mcpttp.15", invite.headers["Resource-Priority"])
        assertEquals(AdhocPriorityStates(meag = Meag.CONFIRM_PENDING, meagc = Meagc.REQUESTED), seen.first { it.first == "INVITE" }.second)
        assertEquals(AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED), call.adhocStates)
        assertTrue(lab.service.groupStore.emergencyState.value)
        val refused = runCatching { lab.service.setPriority(emergency = true, enabled = false, call = call) }.exceptionOrNull()
        assertTrue("$refused", refused is CallError)
        assertEquals(1, lab.core.requests.count { it.method == "INVITE" })
        lab.service.hangup(call)
        assertEquals("SIP;cause=200;text=\"User requested release\"", lab.core.requests.last { it.method == "BYE" }.headers["Reason"])
        assertEquals(AdhocPriorityStates(meag = Meag.CANCEL_PENDING, meagc = Meagc.GRANTED), seen.first { it.first == "BYE" }.second)
        assertEquals(AdhocPriorityStates(), call.adhocStates)
        assertFalse(lab.service.groupStore.emergencyState.value)
        lab.client.stop()
    }

    /**
     * §6.2.8.1.25 and §6.2.8.1.23 (§17.2.2.1.1 4xx 2)): a refused imminent peril ad hoc call goes back to "MIAGC 1", "MIAG
     * 1"; one left after its grant (§17.2.4.1.1, §6.2.8.1.27 4)) too. §17.2.2.1.1 15): in the MCPTT emergency state, with
     * the right, a normal ad hoc call is an emergency one; without the right it stays normal.
     */
    @Test
    fun imminentPerilAdhocCallStatesAndTheEmergencyState() = runBlocking {
        val adhoc = "sip:adhoc-3@mcx.test"
        var refuse = true
        val lab = start(statusFor = { r -> if (r.method == "INVITE" && r.to.tag == null && refuse) 403 else null },
            answer = { r -> ok(r, McpttInfo(sessionType = "adhoc", callingGroupId = adhoc)) })
        lab.client.serviceResourcePriorities = priorities
        assertTrue(runCatching { lab.service.adhocCall(listOf(bob), priority = "imminent") }.isFailure)
        assertEquals(true, info(lab.core.requests.last { it.method == "INVITE" }).imminentPeril)
        val failed = lab.service.history.last()
        assertEquals(AdhocPriorityStates(), failed.adhocStates)
        refuse = false
        val call = lab.service.adhocCall(listOf(bob), priority = "imminent")
        assertEquals(AdhocPriorityStates(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED), call.adhocStates)
        assertFalse(lab.service.groupStore.emergencyState.value)
        lab.service.hangup(call, releaseAll = false)
        assertEquals(AdhocPriorityStates(), call.adhocStates)
        // The MCPTT emergency state set (by an alert, say): the next ad hoc call is an emergency one, with the right.
        lab.service.groupStore.applyEmergencyState(true)
        lab.client.profile = adhocPriorityProfile(false)
        val plain = lab.service.adhocCall(listOf(bob))
        assertNull(info(lab.core.requests.last { it.method == "INVITE" }).adhocEmergency)
        lab.service.hangup(plain, releaseAll = false)
        lab.client.profile = adhocPriorityProfile(true)
        val emergency = lab.service.adhocCall(listOf(bob))
        assertEquals(true, info(lab.core.requests.last { it.method == "INVITE" }).adhocEmergency)
        assertEquals("emergency", emergency.priority)
        assertEquals(Meagc.GRANTED, emergency.adhocStates.meagc)
        // Left, not released: the MCPTT emergency state stays (G.1 clears it with the initiator's cancellation only).
        lab.service.hangup(emergency, releaseAll = false)
        assertTrue(lab.service.groupStore.emergencyState.value)
        lab.client.stop()
    }

    /**
     * §17.2.2.1.1 p1 (§17.2.5.1.1): without <allow-adhoc-group-call-support> "true" no ad hoc call is placed, nothing
     * sent. §17.2.2.1.2 1) c), 2): an ad hoc invitation naming no ad hoc group is refused 488 with warning 150.
     */
    @Test
    fun adhocAdmission() = runBlocking {
        val lab = start(adhoc = false)
        val refused = runCatching { lab.service.adhocCall(listOf(bob)) }.exceptionOrNull()
        assertTrue("$refused", refused is CallError && "not allowed" in refused.message!!)
        assertTrue(lab.core.requests.none { it.method == "INVITE" })
        val body = Multipart.encode(listOf(Part("application/sdp", serverSdp().toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "adhoc", callingUserId = bob, requestUri = alice).encode().toByteArray())))
        fromCore(lab.core, "INVITE", "adm1", body)
        val answer = lab.core.answer()
        assertEquals(488, answer.status)
        assertTrue(answer.headers["Warning"]!!.contains("150"))
        lab.client.stop()
    }

    private fun conferenceInfo(version: Int, state: String, vararg users: Pair<String, String>) =
        """<?xml version="1.0"?><conference-info xmlns="urn:ietf:params:xml:ns:conference-info" entity="$group" state="$state" version="$version">""" +
            "<users>" + users.joinToString("") { (id, status) ->
                """<user entity="$id"><endpoint entity="$id"><status>$status</status></endpoint></user>""" } + "</users></conference-info>"

    private fun conferenceSubscribes(lab: Lab) = lab.core.requests.filter { it.method == "SUBSCRIBE" && it.headers["Event"] == "conference" }

    /**
     * TS 24.379 §10.1.3.2: once a group call is set up the client subscribes to the conference event package: steps 2) to
     * 8) of the SUBSCRIBE; its notifications give the participants (RFC 4575: a full document, a partial one as the next
     * version, a gap answered by a refresh for the full state); the subscription is ended at the user's request and a
     * fetch (step 6) is a SUBSCRIBE with Expires 0 in a dialog of its own.
     */
    @Test
    fun conferenceSubscriptionOfAGroupCall() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val call = lab.service.groupCall(group)
        waitFor("the conference SUBSCRIBE answered") { call.conferenceSubscribed }
        val subscribe = conferenceSubscribes(lab).single()
        assertTrue(subscribe.uri, subscribe.uri.startsWith("sip:mcptt@127.0.0.1:5061"))
        assertNull(subscribe.to.tag)
        assertEquals("4294967295", subscribe.headers["Expires"])
        assertEquals("application/conference-info+xml", subscribe.headers["Accept"])
        assertEquals("urn:urn-7:3gpp-service.ims.icsi.mcptt", subscribe.headers["P-Preferred-Service"])
        assertTrue(subscribe.headers.all("Accept-Contact").any { "g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcptt\"" in it && "require" in it && "explicit" in it })
        assertEquals(McpttInfo.CONTENT_TYPE, subscribe.contentType!!.substringBefore(';'))
        assertEquals(group, McpttInfo.parse(String(subscribe.body)).requestUri)
        lab.core.notify(subscribe, "conference", "active;expires=3600", "application/conference-info+xml",
            conferenceInfo(1, "full", alice to "connected", bob to "connected"))
        waitFor("the participants of the full state") { call.participants.keys == setOf(alice, bob) }
        lab.core.notify(subscribe, "conference", "active;expires=3600", "application/conference-info+xml",
            conferenceInfo(2, "partial", bob to "disconnected", carol to "connected"))
        waitFor("the partial state applied") { call.participants.keys == setOf(alice, carol) }
        assertEquals(2L, call.conferenceVersion)
        // A version skipped: not applied, the full state asked for again in the subscription's dialog (RFC 4575 §4.6).
        lab.core.notify(subscribe, "conference", "active;expires=3600", "application/conference-info+xml",
            conferenceInfo(4, "partial", bob to "connected"))
        waitFor("the refresh after a gap") { conferenceSubscribes(lab).size == 2 }
        val refresh = conferenceSubscribes(lab).last()
        assertEquals(subscribe.callId, refresh.callId)
        assertEquals("core", refresh.to.tag)
        assertEquals("4294967295", refresh.headers["Expires"])
        assertEquals(setOf(alice, carol), call.participants.keys)
        // A fetch of the current state only (step 6): a new dialog, Expires 0; its NOTIFY is answered.
        assertEquals(200, lab.service.subscribeConference(fetch = true))
        val fetch = conferenceSubscribes(lab).last()
        assertTrue(fetch.callId != subscribe.callId)
        assertNull(fetch.to.tag)
        assertEquals("0", fetch.headers["Expires"])
        val notifications = call.conferenceNotifications
        lab.core.notify(fetch, "conference", "terminated;reason=timeout", "application/conference-info+xml",
            conferenceInfo(4, "full", alice to "connected", bob to "connected", carol to "connected"))
        waitFor("the fetch's NOTIFY") { call.conferenceNotifications == notifications + 1 }
        assertTrue(call.conferenceSubscribed)
        // "When needed the MCPTT client shall terminate the subscription": Expires 0 in its dialog, the mcptt-info again.
        assertEquals(200, lab.service.unsubscribeConference())
        val end = conferenceSubscribes(lab).last()
        assertEquals(subscribe.callId, end.callId)
        assertEquals("0", end.headers["Expires"])
        assertEquals(group, McpttInfo.parse(String(end.body)).requestUri)
        assertFalse(call.conferenceSubscribed)
        assertTrue(runCatching { lab.service.unsubscribeConference() }.exceptionOrNull() is CallError)
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * §10.1.3.2 p1: no subscription in a group call initiated as a broadcast group call, nor in a private call; with
     * `mcptt.conference_auto_subscribe` false only at the user's request, and the subscription ends with the call.
     */
    @Test
    fun conferenceSubscriptionNotInBroadcastOrPrivateCalls() = runBlocking {
        val lab = start(floorPriority = ", \"conference_auto_subscribe\": false", answer = { r ->
            if (r.method != "INVITE") null else when (info(r).sessionType) {
                "private" -> ok(r, McpttInfo(sessionType = "private"))
                else -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group, broadcast = info(r).broadcast))
            } })
        assertFalse(lab.client.config.mcptt!!.conferenceAutoSubscribe)
        val broadcast = lab.service.broadcastCall(group)
        val refused = runCatching { lab.service.subscribeConference() }.exceptionOrNull()
        assertTrue("$refused", refused is CallError)
        lab.service.hangup(broadcast)
        val private = lab.service.privateCall(bob)
        assertTrue(runCatching { lab.service.subscribeConference() }.exceptionOrNull() is CallError)
        lab.service.hangup(private)
        val call = lab.service.groupCall(group)
        Thread.sleep(300)
        assertTrue(conferenceSubscribes(lab).isEmpty())
        assertEquals(200, lab.service.subscribeConference())
        assertTrue(call.conferenceSubscribed)
        assertEquals(1, conferenceSubscribes(lab).size)
        lab.service.hangup(call)
        waitFor("the subscription ended with the call") { conferenceSubscribes(lab).size == 2 }
        assertEquals("0", conferenceSubscribes(lab).last().headers["Expires"])
        lab.client.stop()
    }

    /** The default: `mcptt.conference_auto_subscribe` true; a broadcast group call is still not subscribed to. */
    @Test
    fun conferenceAutoSubscribeDefault() = runBlocking {
        val lab = start(answer = { r -> if (r.method != "INVITE") null
            else ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group, broadcast = info(r).broadcast)) })
        assertTrue(lab.client.config.mcptt!!.conferenceAutoSubscribe)
        val broadcast = lab.service.broadcastCall(group)
        Thread.sleep(300)
        assertTrue(conferenceSubscribes(lab).isEmpty())
        lab.service.hangup(broadcast)
        lab.client.stop()
    }

    /**
     * §17.2.2.1.1 step 10 b) NOTE 1, d) iv): the ad hoc group call that follows an ad hoc group emergency alert names the
     * alert's ad hoc group in <mcptt-request-uri> with <adhoc-grp-emg-alert-grp-ind> "true", and carries neither a
     * resource list nor criteria (NOTE 6); step 15: with the MCPTT emergency state the alert set (§12.1A.1.1, G.20) it
     * is an emergency ad hoc group call (§6.2.8.1.21), when the profile authorises it.
     */
    @Test
    fun adhocCallFollowingAnAdhocEmergencyAlert() = runBlocking {
        val alertGroup = "sip:adhoc-alert-7@mcx.test"
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "adhoc", callingGroupId = alertGroup)) })
        lab.client.serviceResourcePriorities = priorities
        lab.client.profile = adhocPriorityProfile(true)
        // The alert's 2xx: "AH-MEA 3", the MCPTT emergency state set.
        lab.service.groupStore.applyEmergencyState(true)
        val call = lab.service.adhocCall(emptyList(), alertGroup = alertGroup)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        val sent = info(invite)
        assertEquals("adhoc", sent.sessionType)
        assertEquals(alertGroup, sent.requestUri)
        assertEquals(true, sent.adhocEmergencyAlertGroup)
        assertTrue(String(invite.body), "<adhoc-grp-emg-alert-grp-ind>true</adhoc-grp-emg-alert-grp-ind>" in String(invite.body))
        assertNull(sent.participantCriteria)
        assertNull(part(invite, ResourceLists.CONTENT_TYPE))
        assertNull(sent.adhocAlert)
        assertEquals(true, sent.adhocEmergency)
        assertEquals("mcpttp.15", invite.headers["Resource-Priority"])
        assertEquals("emergency", call.priority)
        assertEquals(alertGroup, call.groupId)
        assertEquals(AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED), call.adhocStates)
        lab.service.hangup(call, releaseAll = false)
        // Without the emergency state (the alert cancelled) and without a priority asked for: a normal call of that group.
        lab.service.groupStore.applyEmergencyState(false)
        val normal = lab.service.adhocCall(emptyList(), alertGroup = alertGroup)
        val second = info(lab.core.requests.last { it.method == "INVITE" && it.to.tag == null })
        assertEquals(true, second.adhocEmergencyAlertGroup)
        assertNull(second.adhocEmergency)
        assertEquals("normal", normal.priority)
        lab.service.hangup(normal, releaseAll = false)
        lab.client.stop()
    }
}
