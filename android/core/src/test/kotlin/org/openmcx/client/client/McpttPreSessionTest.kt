//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.runBlocking
import org.junit.After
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
import org.openmcx.client.mcdata.McdataPreSession
import org.openmcx.client.media.AmrWb
import org.openmcx.client.media.AudioDevices
import org.openmcx.client.media.AudioSink
import org.openmcx.client.media.AudioSource
import org.openmcx.client.media.SpeechCodecFactory
import org.openmcx.client.media.SpeechDecoder
import org.openmcx.client.media.SpeechEncoder
import org.openmcx.client.mcptt.AdhocPriorityStates
import org.openmcx.client.mcptt.CallType
import org.openmcx.client.mcptt.LocalMedia
import org.openmcx.client.mcptt.FloorField
import org.openmcx.client.mcptt.FloorMessage
import org.openmcx.client.mcptt.FloorType
import org.openmcx.client.mcptt.McpcMessage
import org.openmcx.client.mcptt.McpcReasonCode
import org.openmcx.client.mcptt.McpcSessionType
import org.openmcx.client.mcptt.McpcType
import org.openmcx.client.mcptt.PrivateServiceRules
import org.openmcx.client.mcptt.McpttInfo
import org.openmcx.client.mcptt.McpttPreSession
import org.openmcx.client.mcptt.McpttSdp
import org.openmcx.client.mcptt.McpttService
import org.openmcx.client.mcptt.Meag
import org.openmcx.client.mcptt.Meagc
import org.openmcx.client.mcptt.Miag
import org.openmcx.client.mcptt.Miagc
import org.openmcx.client.mcptt.PreSessionControl
import org.openmcx.client.mcptt.PreSessionControlState
import org.openmcx.client.body.McService
import org.openmcx.client.mcptt.Call
import org.openmcx.client.mcvideo.CallProtection
import org.openmcx.client.security.GroupKeys
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.Mikey
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.SipRequest
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.util.concurrent.CopyOnWriteArrayList

/**
 * The MCPTT pre-established session (TS 24.379 §8, §10.1.1.2.2, §11.1.1.2.2; TS 24.380 §8.3, §9.2.2) on the wire of a
 * fake SIP core, the participating function's media plane control channel a loopback socket of the test.
 */
class McpttPreSessionTest {
    private val alice = "sip:alice.mcptt@mcx.test"
    private val bob = "sip:bob.mcptt@mcx.test"
    private val carol = "sip:client-c.mcptt@mcx.test"
    private val group = "sip:operations@mcx.test"
    private val psi = "sip:mcptt@mcx.test"
    private val sessionUri = "sip:mcptt-session@mcx.test;mcptt-pre-session=x1"
    private val callIdentity = "sip:mcptt@mcx.test;call=42"
    private val serverFloor = DatagramSocket(InetSocketAddress(InetAddress.getLoopbackAddress(), 0)).apply { soTimeout = 5000 }
    private val serverAudio = DatagramSocket(InetSocketAddress(InetAddress.getLoopbackAddress(), 0))
    private val labs = CopyOnWriteArrayList<McxClient>()

    @After fun close() { labs.forEach { it.stop() }; serverFloor.close(); serverAudio.close() }

    private fun config(security: String = "") = ClientConfig.parse("""{ $security
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "mcptt": {"user_id": "$alice", "psi": "$psi", "groups": [], "answer_mode": "automatic",
                  "session_expires": 1800, "manual_answer_timeout": 20, "subscribe_configuration": false,
                  "subscribe_group_documents": false},
        "media": {"port_range": [22000, 22400], "amr_wb_mode": 2}}""")

    private val noHttp = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) =
            HttpResponse(404, emptyMap(), ByteArray(0))
    }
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
        while (!condition()) { if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what"); Thread.sleep(30) }
    }

    private val serverMedia get() = LocalMedia("127.0.0.1", serverAudio.localPort, serverFloor.localPort, 777)

    private class Lab(val client: McxClient, val service: McpttService, val core: FakeSipCore)

    /** The core answers the session's INVITE with the session's SDP answer and URI, every REFER 200 (or [referStatus]). */
    private fun start(referStatus: Int? = null, holdFor: (SipRequest) -> Boolean = { false }, referBody: (SipRequest) -> Pair<String, ByteArray>? = { null },
                      answerSdp: (offer: String, answer: String) -> String = { _, answer -> answer }, security: String = ""): Lab {
        val cores = CopyOnWriteArrayList<FakeSipCore>()
        val client = McxClient(CoroutineScope(SupervisorJob() + Dispatchers.Default), config(security), noHttp,
            connector = { _, _ -> FakeSipCore(holdFor = holdFor,
                statusFor = { r -> if (r.method == "REFER" && r.headers["Refer-To"]?.contains("cid:") == true) referStatus else null },
                headersFor = { r -> if (r.method == "INVITE" && r.uri.endsWith(";mcptt-pre-established")) listOf("Contact" to "<$sessionUri>") else emptyList() },
                bodyFor = { r -> if (r.method == "INVITE" && r.body.isNotEmpty())
                    "application/sdp" to answerSdp(String(r.body), McpttSdp.answer(McpttSdp.remote(String(r.body)), serverMedia)).toByteArray()
                    else if (r.method == "REFER") referBody(r) else null }).also { cores += it } })
        labs += client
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

    private fun established(): Lab = start().also { runBlocking { it.service.preSession.establish() } }

    private fun preInvite(lab: Lab) = lab.core.requests.first { it.method == "INVITE" && it.uri.endsWith(";mcptt-pre-established") }
    private fun clientFloorPort(lab: Lab) = McpttSdp.remote(String(preInvite(lab).body)).floorPort

    /** The participating function's media plane control message to the client's control port. */
    private fun sendControl(lab: Lab, message: McpcMessage) {
        val data = message.encode()
        serverFloor.send(DatagramPacket(data, data.size, InetSocketAddress("127.0.0.1", clientFloorPort(lab))))
    }

    /** The next MCPC message from the client on the session's control channel (floor control skipped). */
    private fun receiveControl(): McpcMessage {
        val buffer = ByteArray(1500)
        while (true) {
            val packet = DatagramPacket(buffer, buffer.size)
            serverFloor.receive(packet)
            if (McpcMessage.isMcpc(buffer, packet.length)) return McpcMessage.decode(buffer.copyOf(packet.length))!!
        }
    }

    private fun connect(type: Int, identity: String = callIdentity, group: String? = null, from: String? = null, controlChannel: Int = 2) =
        McpcMessage(McpcType.CONNECT, 777, ackRequired = true, sessionType = type, sessionIdentity = identity, groupIdentity = group,
            mediaStream = 1, controlChannel = controlChannel, invitingUser = from, answerState = 0)

    private var cseq = 100

    /** A request of the participating function in the session's dialog. */
    private fun inSession(lab: Lab, method: String, parts: List<Part>, extra: List<Pair<String, String>> = emptyList()) {
        val invite = preInvite(lab)
        val headers = Headers().add("Via", "SIP/2.0/TLS 127.0.0.1:5061;branch=z9hG4bKpre${cseq}").add("Max-Forwards", "70")
            .add("From", "<$psi;mcptt-pre-established>;tag=core").add("To", invite.headers["From"]!!)
            .add("Call-ID", invite.callId).add("CSeq", "${cseq++} $method").add("Contact", "<$sessionUri>")
        extra.forEach { (n, v) -> headers.add(n, v) }
        val body = if (parts.isEmpty()) ByteArray(0) else Multipart.encode(parts).let { (t, b) -> headers.add("Content-Type", t); b }
        lab.core.send(SipRequest(method, lab.core.contact(), headers, body))
    }

    @Test fun theSessionInviteOffersTheMediaWithHostCandidates() = runBlocking {
        val lab = established()
        val invite = preInvite(lab)
        // TS 24.379 §8.2.1: the PSI identifying pre-established session set-up; an SDP offer only (TS 37.579-1 table 5.3.3.4-1).
        assertEquals("$psi;mcptt-pre-established", invite.uri)
        assertEquals("application/sdp", invite.headers["Accept"])
        assertEquals("application/sdp", invite.contentType)
        assertTrue(invite.headers.all("Accept-Contact").any { it.contains("+g.3gpp.mcptt") })
        assertEquals("1800", invite.headers["Session-Expires"])
        val sdp = String(invite.body)
        val offer = McpttSdp.remote(sdp)
        assertTrue(offer.floorControl)
        // RFC 8839: the credentials and the host candidates of speech RTP, RTCP and the floor control port (RFC 8445
        // §5.1.1.3: one foundation, the same type and base address), the agent's (RFC 8445 §5.1.2.1 priorities).
        assertTrue(sdp.contains("a=ice-ufrag:") && sdp.contains("a=ice-pwd:"))
        assertTrue(sdp, sdp.contains(Regex("a=candidate:([0-9a-f]{8}) 1 UDP 2130706431 127.0.0.1 ${offer.audioPort} typ host")))
        assertTrue(sdp, sdp.contains(Regex("a=candidate:([0-9a-f]{8}) 2 UDP 2130706430 127.0.0.1 ${offer.audioPort + 1} typ host")))
        assertTrue(sdp, sdp.contains(Regex("a=candidate:([0-9a-f]{8}) 1 UDP 2130706431 127.0.0.1 ${offer.floorPort} typ host")))
        val ice = org.openmcx.client.ice.IceSdp.parse(sdp)!!
        assertEquals(1, (ice.audio + ice.control).map { it.foundation }.toSet().size)
        // The answer of this core has no ICE attributes: the agent stays gathered (no checks), as the Linux client's.
        assertEquals("gathered", lab.service.preSession.status.value!!.ice)
        val status = lab.service.preSession.status.value!!
        assertEquals("established", status.state)
        assertEquals(sessionUri, status.uri)
        assertEquals("not-in-use", status.control)
        assertTrue(lab.service.preSession.usable)
    }

    @Test fun aGroupCallGoesByReferAndIsConfirmedByConnect() = runBlocking {
        val lab = established()
        val call = async(Dispatchers.Default) { lab.service.groupCall(group) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val refer = lab.core.requests.first { it.method == "REFER" }
        // TS 24.379 §10.1.1.2.2.1: to the session's URI; Refer-To a cid URL; RFC 4488, RFC 4538, RFC 5368.
        assertEquals(sessionUri, refer.uri)
        assertEquals("<$psi;mcptt-pre-established>", refer.headers["To"])
        assertEquals("false", refer.headers["Refer-Sub"])
        assertTrue(refer.headers.all("Supported").contains("norefersub"))
        assertEquals("multiple-refer", refer.headers["Require"])
        assertTrue(refer.headers["Target-Dialog"]!!.startsWith(preInvite(lab).callId + ";local-tag="))
        val cid = refer.headers["Refer-To"]!!.removePrefix("<cid:").removeSuffix(">")
        val list = Multipart.parse(refer.contentType, refer.body).single()
        assertTrue(list.headers.contains("Content-ID" to "<$cid>"))
        val entry = ResourceLists.parse(list.text).single()
        assertTrue("the entry's two Accept-Contact", entry.contains("Accept-Contact=") && entry.substringAfter("Accept-Contact=").contains("Accept-Contact="))
        val (target, body) = McdataPreSession.parseEntryUri(entry)
        assertEquals(group, target)
        assertEquals("prearranged", McpttInfo.parse(body.first { it.mediaType == McpttInfo.CONTENT_TYPE }.text).sessionType)
        val offer = McpttSdp.remote(body.first { it.mediaType == "application/sdp" }.text)
        assertEquals(clientFloorPort(lab), offer.floorPort) // the session's media
        // TS 24.380 §9.2.2.4.2: the Connect of this client's call, acknowledged; the call is established.
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = group))
        val ack = receiveControl()
        assertEquals(McpcType.ACKNOWLEDGE, ack.type)
        assertEquals(McpcReasonCode.ACCEPTED, ack.reasonCode)
        assertEquals(777L, ack.ssrc)
        val c = call.await()
        assertEquals("established", c.state)
        assertTrue(c.preEstablished)
        assertEquals(callIdentity, c.sessionUri)
        assertEquals("in-use", lab.service.preSession.status.value!!.control)
        // TS 24.379 §6.2.4.2: the user leaves by REFER "BYE"; the session stays.
        lab.service.hangup(c)
        val leave = lab.core.requests.last { it.method == "REFER" }
        assertEquals("<$callIdentity;method=BYE>", leave.headers["Refer-To"])
        assertTrue(lab.core.requests.none { it.method == "BYE" })
        assertEquals("released", c.state)
        assertTrue(lab.service.preSession.usable)
        // The next call uses the same session: the session's ports, not new ones.
        val second = async(Dispatchers.Default) { lab.service.privateCall(bob) }
        waitFor("second REFER") { lab.core.requests.count { it.method == "REFER" } == 3 }
        val privateEntry = ResourceLists.parse(Multipart.parse(lab.core.requests.last { it.method == "REFER" }.contentType,
            lab.core.requests.last { it.method == "REFER" }.body).single().text).single()
        assertTrue("a private call's Answer-Mode", privateEntry.contains("Answer-Mode=Auto"))
        sendControl(lab, connect(McpcSessionType.PRIVATE))
        receiveControl()
        assertEquals(CallType.PRIVATE, second.await().type)
    }

    /**
     * TS 24.379 §11.1.6.2.2.4: the participating function's INFO (g.3gpp.mcptt-info package) with a <release-reason> in
     * the session's dialog, during this user's ambient listening call over the session: 200 (OK), the listening user is
     * told the call is being terminated; §11.1.6.2.2.5: the Disconnect that follows ends it with that reason.
     */
    @Test fun anAmbientCallEndedByTheFunctionsInfo() = runBlocking {
        val lab = established()
        val call = async(Dispatchers.Default) { lab.service.ambientCall(bob) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        sendControl(lab, connect(McpcSessionType.PRIVATE, from = bob))
        receiveControl()
        val c = call.await()
        assertEquals("listening", c.ambientRole)
        inSession(lab, "INFO", listOf(Part(McpttInfo.CONTENT_TYPE, McpttInfo(releaseReason = "authorized-user-request").encode().toByteArray())),
            listOf("Info-Package" to "g.3gpp.mcptt-info", "Content-Disposition" to "Info-Package"))
        assertEquals(200, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        waitFor("terminating") { c.terminating == "authorized-user-request" }
        assertEquals("established", c.state)
        sendControl(lab, McpcMessage(McpcType.DISCONNECT, 778, ackRequired = true, sessionIdentity = callIdentity))
        receiveControl()
        waitFor("released") { c.state == "released" }
        assertTrue(c.releaseReason!!.contains("authorized-user-request"))
        assertTrue(lab.service.preSession.usable)
    }

    @Test fun aRefusedReferFailsTheCallAndKeepsTheSession() = runBlocking {
        val lab = start(referStatus = 403).also { runBlocking { it.service.preSession.establish() } }
        assertTrue(runCatching { lab.service.groupCall(group) }.isFailure)
        assertTrue(lab.service.preSession.usable)
        assertTrue(lab.service.calls.value.isEmpty())
    }

    @Test fun aDisconnectInPlaceOfTheConnectFailsTheCall() = runBlocking {
        val lab = established()
        val call = async(Dispatchers.Default) { runCatching { lab.service.groupCall(group) } }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        sendControl(lab, McpcMessage(McpcType.DISCONNECT, 777, ackRequired = true, sessionIdentity = sessionUri, reasonCause = 0))
        assertEquals(McpcType.ACKNOWLEDGE, receiveControl().type)
        assertTrue(call.await().isFailure)
        waitFor("free") { lab.service.preSession.usable }
    }

    @Test fun aCallOfferedByConnectAndEndedByDisconnect() = runBlocking {
        val lab = established()
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = group, from = bob))
        assertEquals(McpcReasonCode.ACCEPTED, receiveControl().reasonCode)
        waitFor("call") { lab.service.calls.value.firstOrNull()?.state == "established" }
        val c = lab.service.calls.value.single()
        assertFalse(c.outgoing)
        assertEquals(group, c.groupId)
        assertEquals(bob, c.peer)
        assertTrue(c.preEstablished)
        // A second Connect while the session is in use is the call's own: acknowledged, no second call.
        sendControl(lab, McpcMessage(McpcType.DISCONNECT, 777, ackRequired = true, sessionIdentity = callIdentity))
        assertEquals(McpcType.ACKNOWLEDGE, receiveControl().type)
        waitFor("released") { c.state == "released" }
        assertTrue(lab.service.preSession.usable)
    }

    private val protectedMedia = """"security": {"kms_uri": "https://kms:8443", "key_parameter_profile": {}, "protect_media": true},"""

    /**
     * End-to-end security over the session (TS 33.180 §7.2, §7.5): the session's speech is offered RTP/SAVP; a private
     * call offered by Connect needs the caller's PCK I_MESSAGE (TS 24.380 §8.3.3.10), else the Acknowledge says
     * 'MIKEY-SAKKE authentication failed' (table 8.3.3.6-1) and no call starts; a private call offered by re-INVITE
     * whose offer has no PCK that authenticates is refused 488 with warning 136 (TS 24.379 §11.1.1.2.1.2 step 4).
     */
    @Test fun protectedCallsOfferedOverTheSessionNeedTheirPck() = runBlocking {
        val lab = start(security = protectedMedia).also { runBlocking { it.service.preSession.establish() } }
        assertTrue("the session's speech is SRTP", McpttSdp.remote(String(preInvite(lab).body)).protected)
        sendControl(lab, connect(McpcSessionType.PRIVATE, from = bob))
        assertEquals(McpcReasonCode.MIKEY_AUTHENTICATION_FAILED, receiveControl().reasonCode)
        Thread.sleep(200)
        assertTrue(lab.service.calls.value.isEmpty())
        assertTrue(lab.service.preSession.usable)
        val info = McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice)
        val offer = McpttSdp.offer(serverMedia.copy(protected = true, keyMgmt = "AAAA"))
        inSession(lab, "INVITE", listOf(Part("application/sdp", offer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val refused = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(488, refused.status)
        assertTrue(refused.headers["Warning"]!!.contains("136"))
        assertTrue(lab.service.calls.value.isEmpty())
    }

    /**
     * TS 24.379 §11.1.1.2.2.1 with protected media: a first-to-answer call over the session is a REFER without key
     * material; the participating function's re-INVITE in the session carries the answering invitee's I_MESSAGE
     * (re-INVITE step 1) a)); one that does not authenticate (iv)) is answered 488 with warning 136, and the
     * Disconnect that follows ends the call, the session kept.
     */
    @Test fun aProtectedFirstToAnswerCallOverTheSessionRefusesAPckThatFails() = runBlocking {
        val lab = start(security = protectedMedia).also { runBlocking { it.service.preSession.establish() } }
        val call = async(Dispatchers.Default) { runCatching { lab.service.firstToAnswerCall(listOf(bob, carol)) } }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        assertTrue("not an on-demand INVITE", lab.core.requests.none { it.method == "INVITE" && !it.uri.endsWith(";mcptt-pre-established") })
        val (_, body) = lastEntry(lab, first = true)
        assertNull("no key material in the request (TS 33.180 §7.2.4.2)", McpttSdp.remote(body.first { it.mediaType == "application/sdp" }.text).keyMgmt)
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia.copy(protected = true, keyMgmt = "AAAA")).toByteArray())))
        val refused = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(488, refused.status)
        assertTrue(refused.headers["Warning"]!!.contains("136"))
        sendControl(lab, McpcMessage(McpcType.DISCONNECT, 777, ackRequired = true, sessionIdentity = sessionUri, reasonCause = 0))
        assertEquals(McpcType.ACKNOWLEDGE, receiveControl().type)
        assertTrue(call.await().isFailure)
        waitFor("free") { lab.service.preSession.usable }
    }

    /**
     * TS 24.379 §10.1.3.2 over the pre-established session: a group call offered by Connect is subscribed to at the
     * MCPTT session identity the Connect names (TS 24.380 §8.3.3.2), with the group in <mcptt-request-uri>; the
     * notifications give the participants and the functional alias each has bound to the group (2)).
     */
    @Test fun aGroupCallOverTheSessionIsSubscribedToWithTheParticipantsAliases() = runBlocking {
        val lab = established()
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = group, from = bob))
        assertEquals(McpcReasonCode.ACCEPTED, receiveControl().reasonCode)
        waitFor("call") { lab.service.calls.value.firstOrNull()?.state == "established" }
        val c = lab.service.calls.value.single()
        fun conference(r: SipRequest) = r.method == "SUBSCRIBE" && r.headers["Event"] == "conference"
        waitFor("SUBSCRIBE") { lab.core.requests.any(::conference) }
        val subscribe = lab.core.requests.first(::conference)
        assertEquals(callIdentity, subscribe.uri)
        assertEquals("conference", subscribe.headers["Event"])
        assertEquals(group, McpttInfo.parse(String(subscribe.body)).requestUri)
        waitFor("subscribed") { c.conferenceSubscribed }
        lab.core.notify(subscribe, "conference", "active;expires=3600", "application/conference-info+xml",
            "<conference-info xmlns=\"urn:ietf:params:xml:ns:conference-info\" xmlns:mcpttConfInfo=\"urn:3gpp:ns:mcpttConfInfo:1.0\" " +
                "entity=\"$group\" version=\"1\" state=\"full\"><users>" +
                "<user entity=\"$bob\"><endpoint entity=\"$bob\"><status>connected</status>" +
                "<mcpttConfInfo:functional-alias>sip:dispatcher@mcx.test</mcpttConfInfo:functional-alias></endpoint></user>" +
                "<user entity=\"$alice\"><endpoint entity=\"$alice\"><status>connected</status></endpoint></user></users></conference-info>")
        waitFor("participants") { c.participants.keys == setOf(alice, bob) }
        assertEquals(mapOf(bob to "sip:dispatcher@mcx.test"), c.participantAliases)
        sendControl(lab, McpcMessage(McpcType.DISCONNECT, 777, ackRequired = true, sessionIdentity = callIdentity))
        receiveControl()
        waitFor("released") { c.state == "released" }
    }

    @Test fun aPrivateCallOfferedByReInviteIsAnsweredWithinTheSession() = runBlocking {
        val lab = established()
        val info = McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice)
        // TS 24.380 §14.2.6, §14.3.7: an offer with "mc_no_floor_ctrl".
        val offer = McpttSdp.offer(serverMedia).replace("mc_floor_ssrc=777", "mc_floor_ssrc=777;mc_no_floor_ctrl")
        inSession(lab, "INVITE", listOf(Part("application/sdp", offer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        assertEquals(180, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        waitFor("ringing") { lab.service.calls.value.firstOrNull()?.state == "ringing" }
        assertTrue(lab.service.answer())
        val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, ok.status)
        val answer = String(ok.body)
        assertTrue(answer.contains("mc_no_floor_ctrl"))
        assertFalse(answer.contains("mc_floor_ssrc"))
        assertTrue(answer.contains("m=application ${clientFloorPort(lab)} "))
        // The Connect that follows gives the call its session identity (TS 24.380 §9.2.2.4.2).
        sendControl(lab, connect(McpcSessionType.PRIVATE, from = bob, controlChannel = 0))
        receiveControl()
        val c = lab.service.calls.value.single()
        waitFor("established") { c.state == "established" }
        assertEquals(callIdentity, c.sessionUri)
        assertFalse(c.floorControl)
    }

    /**
     * TS 24.379 §17.2.2.2.2 with §17.2.2.1.2 9) a): an ad hoc call offered by re-INVITE with Answer-Mode "Auto" to a
     * client answering automatically is answered 200 at once; 1) c), 2): one naming no ad hoc group is refused 488 with
     * warning 150.
     */
    @Test fun anAdhocCallOfferedByReInvite() = runBlocking {
        val lab = established()
        val adhoc = "sip:adhoc-7@mcx.test"
        val offer = McpttSdp.offer(serverMedia)
        inSession(lab, "INVITE", listOf(Part("application/sdp", offer.toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "adhoc", callingUserId = bob, requestUri = alice).encode().toByteArray())))
        val refused = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(488, refused.status)
        assertTrue(refused.headers["Warning"]!!.contains("150"))
        inSession(lab, "INVITE", listOf(Part("application/sdp", offer.toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "adhoc", callingGroupId = adhoc, requestUri = alice).encode().toByteArray())),
            listOf("Answer-Mode" to "Auto"))
        val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, ok.status)
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = adhoc, from = bob))
        receiveControl()
        val c = lab.service.calls.value.single()
        waitFor("established") { c.state == "established" }
        assertEquals(adhoc, c.groupId)
    }

    private val adhocGroup = "sip:adhoc-9@mcx.test"

    /** The REFER's 2xx naming the ad hoc group (TS 24.379 §17.2.2.2.1 2xx 3)) and [preconfigured] (2xx 2)). */
    private fun adhocAnswer(preconfigured: String? = null): (SipRequest) -> Pair<String, ByteArray>? = { r ->
        if (r.headers["Refer-To"]?.contains("method=BYE") == true) null
        else McpttInfo.CONTENT_TYPE to McpttInfo(callingGroupId = adhocGroup, preconfiguredGroupId = preconfigured).encode().toByteArray()
    }

    private fun adhocLab(rights: List<String> = emptyList()): Lab =
        start(referBody = adhocAnswer()).also { lab ->
            lab.client.mcpttAdhocSupported = true
            lab.client.serviceResourcePriorities = mapOf("mcptt" to mapOf("emergency" to "mcpttp.15", "imminent" to "mcpttp.14"))
            lab.client.profile = org.openmcx.client.documents.UserProfile.parse(
                "<mcptt-user-profile xmlns=\"urn:3gpp:mcptt:user-profile:1.0\" XUI-URI=\"$alice\"><ruleset xmlns=\"urn:ietf:params:xml:ns:common-policy\">" +
                    "<rule id=\"r\"><actions>" + rights.joinToString("") { "<$it xmlns=\"urn:3gpp:mcptt:user-profile:1.0\">true</$it>" } +
                    "</actions></rule></ruleset></mcptt-user-profile>")
            runBlocking { lab.service.preSession.establish() }
        }

    private fun lastRefer(lab: Lab) = lab.core.requests.last { it.method == "REFER" }

    /**
     * TS 24.379 §17.2.2.2.1: an ad hoc group call over the session: the REFER to the session's identity, Refer-To a cid
     * URL naming the resource list (7) a), c)), one entry per user with the two Accept-Contact and no hname "body" (7)
     * b)), the MCPTT-Info a body of the REFER (12): <session-type> "adhoc", the client ID), no SDP without an implicit
     * floor request (14)), the Contact with the MCPTT feature tags (17)); its 2xx names the ad hoc group (2xx 3)), the
     * Connect establishes the call. §17.2.3.2.1: the originator's release for all: the REFER "BYE" with its Reason.
     */
    @Test fun anAdhocCallGoesByReferWithItsOwnBodies() = runBlocking {
        val lab = adhocLab()
        val call = async(Dispatchers.Default) { lab.service.adhocCall(listOf(bob, "sip:carol.mcptt@mcx.test")) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val refer = lastRefer(lab)
        assertEquals(sessionUri, refer.uri)
        assertEquals("false", refer.headers["Refer-Sub"])
        assertEquals("multiple-refer", refer.headers["Require"])
        assertTrue(refer.headers["Target-Dialog"]!!.startsWith(preInvite(lab).callId + ";local-tag="))
        assertTrue(refer.headers["Contact"]!!.contains("+g.3gpp.mcptt"))
        assertNull(refer.headers["Resource-Priority"])
        val cid = refer.headers["Refer-To"]!!.removePrefix("<cid:").removeSuffix(">")
        val parts = Multipart.parse(refer.contentType, refer.body)
        assertTrue("no SDP offer without an implicit floor request", parts.none { it.mediaType == "application/sdp" })
        val list = parts.single { it.mediaType == ResourceLists.CONTENT_TYPE }
        assertTrue(list.headers.contains("Content-ID" to "<$cid>"))
        val entries = ResourceLists.parse(list.text)
        assertEquals(listOf(bob, "sip:carol.mcptt@mcx.test"), entries.map { it.substringBefore('?') })
        entries.forEach { e ->
            assertEquals(2, Regex("Accept-Contact=").findAll(e).count())
            assertFalse(e.contains("body="))
        }
        val info = McpttInfo.parse(parts.single { it.mediaType == McpttInfo.CONTENT_TYPE }.text)
        assertEquals("adhoc", info.sessionType)
        assertEquals("urn:uuid:1", info.clientId)
        assertNull(info.adhocEmergency)
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = adhocGroup))
        assertEquals(McpcReasonCode.ACCEPTED, receiveControl().reasonCode)
        val c = call.await()
        assertEquals("established", c.state)
        assertTrue(c.preEstablished)
        assertEquals(adhocGroup, c.groupId)
        assertEquals(callIdentity, c.sessionUri)
        lab.service.hangup(c)
        val leave = lastRefer(lab)
        assertEquals("<$callIdentity;method=BYE>", leave.headers["Refer-To"])
        assertEquals("SIP;cause=200;text=\"User requested release\"", leave.headers["Reason"])
        assertTrue(lab.service.preSession.usable)
    }

    /**
     * TS 24.379 §17.2.5.2.1: the rejoin over the session: Refer-To the MCPTT session identity with the two Accept-Contact,
     * Content-Type "application/vnd.3gpp.mcptt-info+xml" and the hname "body" the MCPTT-Info (<session-type> "adhoc")
     * in its headers portion; no body. A call left in the emergency state is rejoined as an emergency call (§17.2.2.2.1
     * 10), §6.2.8.1.21): <adhoc-emergency-ind> "true" and the emergency Resource-Priority.
     */
    @Test fun anEmergencyAdhocCallLeftIsRejoinedOverTheSession() = runBlocking {
        val lab = adhocLab(rights = listOf("allow-emergency-adhoc-group-call"))
        val call = async(Dispatchers.Default) { lab.service.adhocCall(listOf(bob), priority = "emergency") }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = adhocGroup))
        receiveControl()
        val c = call.await()
        assertEquals("emergency", c.priority)
        // §6.2.8.1.21: "MEAGC 2", "MEAG 4" with the REFER; its 2xx and the Connect grant nothing (§17.2.2.2.1 has no
        // §6.2.8.1.22): the participating function's re-INVITE does (§6.2.8.1.26 1) a)).
        assertEquals(AdhocPriorityStates(meag = Meag.CONFIRM_PENDING, meagc = Meagc.REQUESTED), c.adhocStates)
        assertTrue(lab.service.groupStore.emergencyState.value)
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(adhocEmergency = true).encode().toByteArray())), listOf("Resource-Priority" to "mcpttp.15"))
        assertEquals(200, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        waitFor("MEAGC 3") { c.adhocStates == AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED) }
        lab.service.hangup(c, releaseAll = false)
        assertNull(lastRefer(lab).headers["Reason"]) // left, not released for all (§17.2.4.2.1)
        // §17.2.4.2.1 -> §6.2.8.1.27 3): "MEAG 1", "MEAGC 1"; a leave is no cancellation (G.1): the emergency state stays.
        assertEquals(AdhocPriorityStates(), c.adhocStates)
        assertTrue(lab.service.groupStore.emergencyState.value)
        val rejoin = async(Dispatchers.Default) { lab.service.rejoinAdhoc() }
        waitFor("rejoin REFER") { lab.core.requests.count { it.method == "REFER" } == 3 }
        val refer = lastRefer(lab)
        val referTo = refer.headers["Refer-To"]!!.removeSurrounding("<", ">")
        assertEquals(callIdentity, referTo.substringBefore('?'))
        assertEquals(2, Regex("Accept-Contact=").findAll(referTo).count())
        val fields = referTo.substringAfter('?').split('&').associate { it.substringBefore('=') to it.substringAfter('=') }
        val unescape = { v: String -> String(McdataPreSession.unescapeUriHeader(v)) }
        assertEquals(McpttInfo.CONTENT_TYPE, unescape(fields.getValue("Content-Type")))
        val info = McpttInfo.parse(unescape(fields.getValue("body")))
        assertEquals("adhoc", info.sessionType)
        assertEquals(true, info.adhocEmergency)
        assertEquals("mcpttp.15", refer.headers["Resource-Priority"])
        assertTrue(refer.body.isEmpty())
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = adhocGroup))
        receiveControl()
        val again = rejoin.await()
        assertEquals("established", again.state)
        assertEquals("emergency", again.priority)
        assertEquals(AdhocPriorityStates(meag = Meag.CONFIRM_PENDING, meagc = Meagc.REQUESTED), again.adhocStates)
        // The server's release over the media plane (Disconnect, TS 24.380 §9.2.2) with the request pending: §6.2.8.1.27 1).
        sendControl(lab, McpcMessage(McpcType.DISCONNECT, 778, ackRequired = true, sessionIdentity = callIdentity))
        receiveControl()
        waitFor("released") { again.state == "released" }
        assertEquals(AdhocPriorityStates(), again.adhocStates)
    }

    /**
     * TS 24.379 §17.2.2.2.1 8): an imminent peril ad hoc call by criteria (§6.2.8.1.25): Refer-To a cid URL naming the
     * MCPTT-Info body (a), d)) with the criteria (f)) and <imminentperil-ind> "true", the two Accept-Contact on the
     * REFER (b), c)), the imminent peril Resource-Priority. The re-INVITE in the session (§17.2.2.2.1, §6.2.8.1.26):
     * 200 with the session's media; 2) b): <imminentperil-ind> "false" with <adhoc-emergency-ind> "true" makes it an
     * emergency call (the NOTE).
     */
    @Test fun anImminentPerilAdhocCallByCriteriaAndTheFunctionsReInvite() = runBlocking {
        val lab = adhocLab(rights = listOf("allow-imminent-peril-adhoc-group-call"))
        val call = async(Dispatchers.Default) { lab.service.adhocCall(emptyList(), "district-7", priority = "imminent") }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val refer = lastRefer(lab)
        val cid = refer.headers["Refer-To"]!!.removePrefix("<cid:").removeSuffix(">")
        assertEquals(2, refer.headers.all("Accept-Contact").size)
        assertEquals("mcpttp.14", refer.headers["Resource-Priority"])
        val parts = Multipart.parse(refer.contentType, refer.body)
        assertTrue(parts.none { it.mediaType == ResourceLists.CONTENT_TYPE })
        val infoPart = parts.single { it.mediaType == McpttInfo.CONTENT_TYPE }
        assertTrue(infoPart.headers.contains("Content-ID" to "<$cid>"))
        val info = McpttInfo.parse(infoPart.text)
        assertEquals("district-7", info.participantCriteria)
        assertEquals(true, info.imminentPeril)
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = adhocGroup))
        receiveControl()
        val c = call.await()
        assertEquals("imminent", c.priority)
        assertEquals(AdhocPriorityStates(miag = Miag.CONFIRM_PENDING, miagc = Miagc.REQUESTED), c.adhocStates) // §6.2.8.1.25 1) b), c)
        // The participating function's re-INVITE: an SDP offer only grants the priority asked for.
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia).toByteArray())), listOf("Resource-Priority" to "mcpttp.14"))
        val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, ok.status)
        assertTrue(String(ok.body).contains("m=application ${clientFloorPort(lab)} "))
        assertEquals("imminent", c.priority)
        assertEquals(AdhocPriorityStates(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED), c.adhocStates) // §6.2.8.1.26 2) a)
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(imminentPeril = false, adhocEmergency = true).encode().toByteArray())))
        assertEquals(200, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        waitFor("emergency") { c.priority == "emergency" }
        // The emergency of the ad hoc group indicated (§17.2.2.1.2 4) b), c)): "MEAG 2", "MIAGC 1", "MIAG 1".
        assertEquals(AdhocPriorityStates(meag = Meag.IN_PROGRESS), c.adhocStates)
    }

    /** TS 24.379 §6.2.8.1.24: an emergency or imminent peril ad hoc call the user profile does not allow sends nothing. */
    @Test fun anUnauthorisedPriorityAdhocCallIsNotPlaced() = runBlocking {
        val lab = adhocLab(rights = listOf("allow-imminent-peril-adhoc-group-call"))
        val refused = runCatching { lab.service.adhocCall(listOf(bob), priority = "emergency") }.exceptionOrNull()
        assertTrue(refused?.message.orEmpty(), refused?.message?.contains("emergency ad hoc") == true)
        assertTrue(lab.core.requests.none { it.method == "REFER" })
        assertTrue(lab.service.preSession.usable)
    }

    /** An on-demand INVITE of the controlling function, outside the session's dialog, with [replaces] (RFC 3891). */
    private fun onDemand(lab: Lab, replaces: String?, info: McpttInfo, floorControl: Boolean = false, change: (String) -> String = { it }) {
        val offer = change(McpttSdp.offer(serverMedia.copy(floorControl = floorControl))) // as the suite's: no m=application
        val (type, body) = Multipart.encode(listOf(Part("application/sdp", offer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val headers = Headers().add("Via", "SIP/2.0/TLS 127.0.0.1:5061;branch=z9hG4bKod${cseq}").add("Max-Forwards", "70")
            .add("From", "<$psi>;tag=srv").add("To", "<sip:alice@mcx.test>").add("Call-ID", "on-demand-${cseq}")
            .add("CSeq", "${cseq++} INVITE").add("Contact", "<$callIdentity>;isfocus").add("P-Asserted-Identity", "<$psi>")
            .add("Session-Expires", "90").add("Supported", "timer").add("Content-Type", type)
        replaces?.let { headers.add("Replaces", it) }
        lab.core.send(SipRequest("INVITE", lab.core.contact(), headers, body))
    }

    private fun okAfterRinging(lab: Lab): org.openmcx.client.sip.SipResponse {
        assertEquals(180, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        waitFor("ringing") { lab.service.calls.value.firstOrNull()?.state == "ringing" }
        assertTrue(lab.service.answer())
        return lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.also { assertEquals(200, it.status) }
    }

    /**
     * TS 37.579-2 6.2.23 with TS 24.379 §6.2.3.1.1 6), 9) (by §6.2.3.2.1): a first-to-answer INVITE whose Replaces names
     * the pre-established session is answered with the session's media parameters (its address and speech port, not
     * new ones), and the session is then released by BYE in its dialog.
     */
    @Test fun anInviteReplacingTheSessionIsAnsweredWithTheSessionsMedia() = runBlocking {
        val lab = established()
        val d = lab.service.preSession.dialog!!
        val session = McpttSdp.remote(String(preInvite(lab).body))
        onDemand(lab, "${d.callId};to-tag=${d.localTag};from-tag=${d.remoteTag}",
            McpttInfo(sessionType = "first-to-answer", callingUserId = bob, requestUri = alice))
        val answer = McpttSdp.remote(String(okAfterRinging(lab).body))
        assertEquals(session.address, answer.address)
        assertEquals(session.audioPort, answer.audioPort)
        waitFor("BYE") { lab.core.requests.any { it.method == "BYE" && it.callId == d.callId } }
        // The session ends once the BYE's 200 (OK) is in (McpttPreSession.replacedBy), a moment after the core saw the BYE.
        waitFor("replaced") { lab.service.preSession.status.value?.state == "replaced" }
        val c = lab.service.calls.value.single()
        assertEquals("established", c.state)
        assertFalse(c.floorControl)
    }

    /**
     * §6.2.3.1.1 6) with TS 24.380 §6.2.4: the call that replaced the session takes over its floor port, read with the
     * session's short timeout; a floor channel quiet for longer (another user talking) still delivers the Floor Granted
     * to this client's later request.
     */
    @Test fun theReplacingCallKeepsReadingTheSessionsFloorPort() = runBlocking {
        val lab = established()
        val d = lab.service.preSession.dialog!!
        onDemand(lab, "${d.callId};to-tag=${d.localTag};from-tag=${d.remoteTag}",
            McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice), floorControl = true)
        // A private call in automatic commencement: answered at once.
        assertEquals(200, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        val c = lab.service.calls.value.single()
        assertTrue(c.floorControl)
        Thread.sleep(3 * McpttPreSession.SOCKET_TIMEOUT_MS.toLong())
        lab.service.pttPress(c)
        val buffer = ByteArray(1500)
        var request: FloorMessage? = null
        while (request == null) {
            val packet = DatagramPacket(buffer, buffer.size)
            serverFloor.receive(packet)
            if (McpcMessage.isMcpc(buffer, packet.length)) continue
            request = FloorMessage.decode(buffer, packet.length).takeIf { it.type == FloorType.REQUEST }
        }
        val granted = FloorMessage(FloorType.GRANTED, 777, true, listOf(FloorField.DURATION to FloorMessage.u16(30),
            FloorField.SSRC to byteArrayOf(0, 0, 0, 9, 0, 0))).encode()
        serverFloor.send(DatagramPacket(granted, granted.size, InetSocketAddress("127.0.0.1", clientFloorPort(lab))))
        waitFor("granted") { lab.service.calls.value.single().floorEvents.any { it.startsWith("granted") } }
    }

    /** §6.2.3.1.1 7): a Replaces naming another dialog leaves the session alone; the call gets media of its own. */
    @Test fun anInviteReplacingAnotherDialogGetsItsOwnMedia() = runBlocking {
        val lab = established()
        val d = lab.service.preSession.dialog!!
        val session = McpttSdp.remote(String(preInvite(lab).body))
        onDemand(lab, "${d.callId};to-tag=other;from-tag=${d.remoteTag}",
            McpttInfo(sessionType = "first-to-answer", callingUserId = bob, requestUri = alice))
        val answer = McpttSdp.remote(String(okAfterRinging(lab).body))
        assertTrue(answer.audioPort != session.audioPort)
        assertFalse(lab.core.requests.any { it.method == "BYE" })
        assertEquals("established", lab.service.preSession.status.value!!.state)
    }

    // The announced private call transfer (TS 24.379 §11.1.8.2.3, §11.1.8.2.2, §11.1.1.2.1.3 5A)) and the session.

    private fun infoOf(parts: List<Part>) = parts.firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { McpttInfo.parse(it.text) }
    private fun answerInfo(r: org.openmcx.client.sip.SipResponse) = infoOf(Multipart.parse(r.contentType, r.body))

    /** The entry of the last REFER with a resource list (its first of several with [first]): its header fields (unescaped) and its hname "body". */
    private fun lastEntry(lab: Lab, first: Boolean = false): Pair<Map<String, String>, List<Part>> {
        val refer = lab.core.requests.last { it.method == "REFER" && it.headers["Refer-To"]?.startsWith("<cid:") == true }
        val entry = ResourceLists.parse(Multipart.parse(refer.contentType, refer.body).single().text).let { if (first) it.first() else it.single() }
        val fields = entry.substringAfter('?').split('&').associate { it.substringBefore('=') to
            String(McdataPreSession.unescapeUriHeader(it.substringAfter('=')), Charsets.UTF_8) }
        return fields to McdataPreSession.parseEntryUri(entry).second
    }

    /** A private call from bob offered on demand (the session free) and answered automatically. */
    private fun onDemandCallFromBob(lab: Lab) {
        onDemand(lab, null, McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice), floorControl = true)
        while (true) { val r = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!; if (r.status >= 200) { assertEquals(200, r.status); break } }
        waitFor("established") { lab.service.calls.value.singleOrNull()?.state == "established" }
    }

    /**
     * Requesting side, the call with the transferred user over the session: §11.1.8.2.3 1) the hold (RFC 5359 §2.1) is
     * a re-INVITE in the session's dialog with the call's MCPTT-Info, as the Linux client's; 2) a) the call to the
     * target goes on demand (the session is the held call's) with <transfer-announced-ind>; d) its 200 (OK) names no
     * dialog: the call with the target ends before the transfer request; on its success the held call is left by REFER
     * "BYE" and the session stays.
     */
    @Test fun anAnnouncedTransferOfACallOverTheSession() = runBlocking {
        val lab = established()
        val d = lab.service.preSession.dialog!!
        val placing = async(Dispatchers.Default) { lab.service.privateCall(bob) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        sendControl(lab, connect(McpcSessionType.PRIVATE))
        receiveControl()
        val call = placing.await()
        assertTrue(call.preEstablished)
        val announcing = lab.service.services.announceTransfer(carol)
        assertTrue(call.held)
        val hold = lab.core.requests.last { it.method == "INVITE" && it.callId == d.callId && it.to.tag != null }
        val holdParts = Multipart.parse(hold.contentType, hold.body)
        assertEquals("sendonly", McpttSdp.remote(holdParts.first { it.mediaType == "application/sdp" }.text).direction)
        assertEquals("private", infoOf(holdParts)?.sessionType)
        assertFalse(announcing.preEstablished)
        val toCarol = lab.core.requests.last { it.method == "INVITE" && it.to.tag == null && it.callId != d.callId }
        assertEquals("true", infoOf(Multipart.parse(toCarol.contentType, toCarol.body))?.service?.get("transfer-announced-ind"))
        assertNull(announcing.transferReplaces)
        lab.service.services.completeTransfer()
        assertTrue(lab.core.requests.any { it.method == "BYE" && it.callId == toCarol.callId })
        val request = lab.core.requests.last { it.method == "MESSAGE" }
        val requested = infoOf(Multipart.parse(request.contentType, request.body))!!
        assertEquals(carol, requested.calledPartyId)
        assertNull(requested.service["replaces-header-value"])
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(requestUri = alice, callingUserId = bob, calledPartyId = carol,
            service = mapOf("response-type" to "transfer-private-call-response", "transfer-call-outcome" to "success")).encode(), from = psi)
        waitFor("left") { call.state == "released" }
        assertTrue(lab.core.requests.any { it.method == "REFER" && it.headers["Refer-To"]?.endsWith(";method=BYE>") == true })
        assertTrue(lab.core.requests.none { it.method == "BYE" && it.callId == d.callId })
        waitFor("usable") { lab.service.preSession.usable }
    }

    /**
     * Requesting side, the held call on demand and the session free: §11.1.8.2.3 2) a) the call to the target goes over
     * the session (REFER), <transfer-announced-ind> in the entry's MCPTT-Info, as the Linux client; b) a
     * <replaces-header-value> in the REFER's 2xx is the target's dialog. 2) e) cancelled: the call with the target is
     * left (REFER "BYE"), the held call resumed.
     */
    @Test fun anAnnouncingCallGoesOverTheSession() = runBlocking {
        val lab = start(referBody = { r -> if (r.headers["Refer-To"]?.startsWith("<cid:") == true) McpttInfo.CONTENT_TYPE to
            McpttInfo(service = mapOf("replaces-header-value" to "cdlg;ctag2;ttag2")).encode().toByteArray() else null })
            .also { runBlocking { it.service.preSession.establish() } }
        onDemandCallFromBob(lab)
        val withBob = lab.service.calls.value.single()
        assertFalse(withBob.preEstablished)
        val placing = async(Dispatchers.Default) { lab.service.services.announceTransfer(carol) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val (fields, body) = lastEntry(lab)
        assertEquals("true", infoOf(body)?.service?.get("transfer-announced-ind"))
        assertEquals("Auto", fields["Answer-Mode"])
        sendControl(lab, connect(McpcSessionType.PRIVATE))
        receiveControl()
        val announcing = placing.await()
        assertTrue(announcing.preEstablished)
        assertTrue(withBob.held)
        assertEquals("cdlg;ctag2;ttag2", announcing.transferReplaces)
        assertEquals("cdlg;ctag2;ttag2", lab.service.services.state.value.announced?.replaces)
        lab.service.services.cancelTransfer()
        waitFor("left") { announcing.state == "released" }
        assertFalse(withBob.held)
        waitFor("usable") { lab.service.preSession.usable }
        lab.service.hangup(withBob)
    }

    /**
     * Transferred side: §11.1.8.2.2 5) with §11.1.1.2.2.1 8) b1), D) I): the call to the target, placed while the call
     * with the requester (on demand) goes on, goes over the free session; its entry carries the Replaces made of the
     * <replaces-header-value> (RFC 3891, the to-tag the target's) and the MCPTT-Info <call-transfer-ind>; the outcome is
     * reported.
     */
    @Test fun aTransferredUsersCallWithReplacesGoesOverTheSession() = runBlocking {
        val lab = established()
        onDemandCallFromBob(lab)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(requestUri = alice, callingUserId = bob, calledPartyId = carol,
            requestType = "transfer-private-call-request", service = mapOf("replaces-header-value" to "dlg9@srv;ctag;ttag")).encode(), from = psi)
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val (fields, body) = lastEntry(lab)
        assertEquals("dlg9@srv;to-tag=ttag;from-tag=ctag", fields["Replaces"])
        assertEquals("Auto", fields["Priv-Answer-Mode"])
        assertEquals("true", infoOf(body)?.service?.get("call-transfer-ind"))
        sendControl(lab, connect(McpcSessionType.PRIVATE))
        receiveControl()
        waitFor("reported") { lab.core.requests.any { it.method == "MESSAGE" &&
            infoOf(Multipart.parse(it.contentType, it.body))?.service?.get("transfer-call-outcome") == "success" } }
    }

    /**
     * Transferred side: §11.1.8.2.2 p2: the REFER's 2xx, the final success response of §11.1.1.2.2.1, is the success of
     * the transfer, even when no Connect follows: the server forwarded the call to the target (its forwarding request
     * and the Disconnect in place of the Connect; suite P.15.2 on the Android bench, client-c's forwarding on).
     */
    @Test fun aTransferredCallForwardedOverTheSessionIsASuccess() = runBlocking {
        val lab = established()
        onDemandCallFromBob(lab)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(requestUri = alice, callingUserId = bob, calledPartyId = carol,
            requestType = "transfer-private-call-request").encode(), from = psi)
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        sendControl(lab, McpcMessage(McpcType.DISCONNECT, 777, ackRequired = true, sessionIdentity = sessionUri, reasonCause = 0))
        receiveControl()
        waitFor("reported") { lab.core.requests.any { it.method == "MESSAGE" &&
            infoOf(Multipart.parse(it.contentType, it.body))?.service?.get("transfer-call-outcome") != null } }
        val outcome = lab.core.requests.last { it.method == "MESSAGE" &&
            infoOf(Multipart.parse(it.contentType, it.body))?.service?.get("transfer-call-outcome") != null }
        assertEquals("success", infoOf(Multipart.parse(outcome.contentType, outcome.body))?.service?.get("transfer-call-outcome"))
    }

    @Test fun aForwardingRequestNamingTheCalledUserIsTheSuccessOfThePendingRequest() {
        // §11.1.8.2.2 with §11.1.1.3.2 4) and §6.3.2.6 1) c) i) D): <forwarded-by-mcptt-id> the user called for it.
        assertEquals(carol, PrivateServiceRules.forwardedFollowUp(carol, carol))
        assertNull(PrivateServiceRules.forwardedFollowUp(carol, bob))
        assertNull(PrivateServiceRules.forwardedFollowUp(null, carol))
        assertNull(PrivateServiceRules.forwardedFollowUp(carol, null))
    }

    /**
     * Target side over the session: §11.1.1.2.2.2 with §6.2.3.1.1 7a) the call announcing a transfer offered by
     * re-INVITE in the session's dialog is answered with the <replaces-header-value> naming that dialog (Call-ID, the
     * function's from-tag, this client's tag), and §11.1.1.2.1.3 5A) so is a re-INVITE with <transfer-announced-ind>
     * during the call, as the Linux client; RFC 3891: the transferred user's call whose Replaces names it takes the
     * call's place without alerting, the call over the session is left by REFER "BYE" and the session stays.
     */
    @Test fun theTargetOverTheSessionNamesItsDialog() = runBlocking {
        val lab = established()
        val d = lab.service.preSession.dialog!!
        val named = "${d.callId};core;${d.localTag}"
        val announced = McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice, service = mapOf("transfer-announced-ind" to "true"))
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia).toByteArray()), Part(McpttInfo.CONTENT_TYPE, announced.encode().toByteArray())))
        val ok = okAfterRinging(lab)
        assertEquals(named, answerInfo(ok)?.service?.get("replaces-header-value"))
        assertNotNull(Multipart.parse(ok.contentType, ok.body).firstOrNull { it.mediaType == "application/sdp" })
        sendControl(lab, connect(McpcSessionType.PRIVATE, from = bob))
        receiveControl()
        val c = lab.service.calls.value.single()
        waitFor("established") { c.state == "established" }
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "private", callingUserId = bob, service = mapOf("transfer-announced-ind" to "true")).encode().toByteArray())))
        val reOk = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, reOk.status)
        assertEquals(named, answerInfo(reOk)?.service?.get("replaces-header-value"))
        onDemand(lab, "${d.callId};to-tag=${d.localTag};from-tag=core", McpttInfo(sessionType = "private", callingUserId = carol,
            requestUri = alice, service = mapOf("call-transfer-ind" to "true")))
        val replacing = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, replacing.status)
        waitFor("left") { c.state == "released" }
        assertTrue(lab.core.requests.any { it.method == "REFER" && it.headers["Refer-To"]?.endsWith(";method=BYE>") == true })
        assertTrue(lab.core.requests.none { it.method == "BYE" && it.callId == d.callId })
        assertEquals("established", lab.service.preSession.status.value!!.state)
        assertEquals(carol, lab.service.calls.value.single { it.state == "established" }.peer)
    }

    @Test fun aModificationByTheFunctionTakesTheOfferedFloorPriority() = runBlocking {
        val lab = established()
        inSession(lab, "UPDATE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia.copy(floorPriority = 7)).toByteArray())))
        val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, ok.status)
        assertEquals(7, McpttSdp.remote(String(ok.body)).floorPriority) // TS 24.380 §14.3.3
        assertEquals(1, lab.service.preSession.status.value!!.modified)
    }

    // Coverage 90: the call release in the floor participant, calls without floor control, SDP without mc_floor_ssrc.

    /** The next floor control message from the client (MCPC skipped), null when none comes within [ms]. */
    private fun receiveFloor(ms: Int): FloorMessage? {
        val buffer = ByteArray(1500)
        val end = System.currentTimeMillis() + ms
        while (true) {
            serverFloor.soTimeout = (end - System.currentTimeMillis()).toInt().takeIf { it > 0 } ?: return null
            val packet = DatagramPacket(buffer, buffer.size)
            try { serverFloor.receive(packet) } catch (e: java.net.SocketTimeoutException) { return null }
            finally { serverFloor.soTimeout = 5000 }
            if (!McpcMessage.isMcpc(buffer, packet.length)) return FloorMessage.decode(buffer.copyOf(packet.length))
        }
    }

    private fun sendFloor(lab: Lab, message: FloorMessage) {
        val data = message.encode()
        serverFloor.send(DatagramPacket(data, data.size, InetSocketAddress("127.0.0.1", clientFloorPort(lab))))
    }

    private fun groupCallOverTheSession(lab: Lab): org.openmcx.client.mcptt.Call = runBlocking {
        val call = async(Dispatchers.Default) { lab.service.groupCall(group) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = group))
        receiveControl()
        call.await()
    }

    /**
     * TS 24.380 §6.2.4.7.2 1., 3.: the user hangs up while talking and the REFER "BYE" is not answered: the one Floor
     * Release of the end of the speech goes, and no other floor control message (T100 stopped, what is received ignored).
     */
    @Test fun hangingUpWhileTalkingSendsOneFloorRelease() = runBlocking {
        val lab = start(holdFor = { it.method == "REFER" && it.headers["Refer-To"]?.endsWith(";method=BYE>") == true })
        lab.service.preSession.establish()
        val c = groupCallOverTheSession(lab)
        lab.service.pttPress(c)
        while (receiveFloor(3000)!!.type != FloorType.REQUEST) Unit
        sendFloor(lab, FloorMessage(FloorType.GRANTED, 777, false, listOf(FloorField.DURATION to FloorMessage.u16(30),
            FloorField.SSRC to byteArrayOf(0, 0, 0, 9, 0, 0))))
        waitFor("granted") { c.floorEvents.any { it.startsWith("granted") } }
        val hangup = async(Dispatchers.Default) { lab.service.hangup(c) }
        waitFor("REFER BYE") { lab.core.requests.any { it.method == "REFER" && it.headers["Refer-To"]?.endsWith(";method=BYE>") == true } }
        sendFloor(lab, FloorMessage(FloorType.IDLE, 777, true, listOf(FloorField.SEQUENCE to FloorMessage.u16(1))))
        val sent = generateSequence { receiveFloor(2500) }.map { it.type }.toList()
        assertEquals(listOf(FloorType.RELEASE), sent)
        lab.core.releaseHeld()
        hangup.await()
        assertEquals("released", c.state)
    }

    private fun oneSpeechPacket(audioPort: Int) {
        val rtp = org.openmcx.client.media.RtpPacket(McpttSdp.PAYLOAD_TYPE, 0, 0L, 6,
            AmrWb.pack(listOf(AmrWb.Frame(2, true, ByteArray((AmrWb.frameBits(2) + 7) / 8))), false)).encode()
        serverAudio.send(DatagramPacket(rtp, rtp.size, InetSocketAddress("127.0.0.1", audioPort)))
    }

    /**
     * The session's ICE reader of the speech socket (RFC 8445 checks and keep-alives arrive there) runs until the call's
     * media start; a speech packet it reads as they start is the call's: the first packet of a talk burst is rendered.
     */
    @Test fun theFirstSpeechOfACallOverTheSessionIsTheCalls() = runBlocking {
        val lab = established()
        val c = groupCallOverTheSession(lab)
        val audioPort = McpttSdp.remote(String(preInvite(lab).body)).audioPort
        waitFor("floor control") { c.media!!.floor.state.value == org.openmcx.client.mcptt.FloorState.NO_PERMISSION }
        oneSpeechPacket(audioPort)
        waitFor("the packet rendered") { c.media!!.bursts.any { it.payloadHashes.isNotEmpty() } }
    }

    /**
     * §6.2.3.1.1 6) with RFC 8445: the call replacing the session gets its speech socket only once the session's ICE
     * readers have ended; one still waiting in a receive would take the call's first packet.
     */
    @Test fun theCallReplacingTheSessionGetsItsFirstSpeech() = runBlocking {
        val lab = established()
        waitFor("the ICE readers") { lab.service.preSession.iceReading }
        val d = lab.service.preSession.dialog!!
        val audioPort = McpttSdp.remote(String(preInvite(lab).body)).audioPort
        onDemand(lab, "${d.callId};to-tag=${d.localTag};from-tag=${d.remoteTag}",
            McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice))
        assertEquals(200, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        assertFalse(lab.service.preSession.iceReading)
        val c = lab.service.calls.value.single()
        oneSpeechPacket(audioPort)
        waitFor("the packet rendered") { c.media!!.bursts.any { it.payloadHashes.isNotEmpty() } }
    }

    /**
     * TS 24.380 §6.2.4.6.6 1., §6.2.4.3.4: the rendering of received speech is reported once per talk burst and again in
     * each floor participant state it goes on in: here after the Floor Release, another's speech going on.
     */
    @Test fun theRenderingOfReceivedSpeechIsReported() = runBlocking {
        val lab = established()
        val c = groupCallOverTheSession(lab)
        val audioPort = McpttSdp.remote(String(preInvite(lab).body)).audioPort
        var seq = 0
        fun speech(ssrc: Long) = repeat(5) {
            val rtp = org.openmcx.client.media.RtpPacket(McpttSdp.PAYLOAD_TYPE, seq, seq * 320L, ssrc,
                AmrWb.pack(listOf(AmrWb.Frame(2, true, ByteArray((AmrWb.frameBits(2) + 7) / 8))), false)).encode()
            seq++
            serverAudio.send(DatagramPacket(rtp, rtp.size, InetSocketAddress("127.0.0.1", audioPort)))
        }
        fun rendering() = c.floorEvents.filter { it.startsWith("rendering") }
        waitFor("floor control") { c.media!!.floor.state.value == org.openmcx.client.mcptt.FloorState.NO_PERMISSION }
        speech(6)
        waitFor("rendered") { rendering() == listOf("rendering NO_PERMISSION") }
        lab.service.pttPress(c)
        sendFloor(lab, FloorMessage(FloorType.GRANTED, 777, false, listOf(FloorField.DURATION to FloorMessage.u16(30),
            FloorField.SSRC to byteArrayOf(0, 0, 0, 9, 0, 0))))
        waitFor("granted") { c.floorEvents.any { it.startsWith("granted") } }
        lab.service.pttRelease(c)
        speech(6)
        waitFor("rendered in pending Release") { rendering() == listOf("rendering NO_PERMISSION", "rendering PENDING_RELEASE") }
        assertEquals("stop talking", c.lastFloorEvent)
    }

    /**
     * TS 24.379 §11.1.2.2 p2 2), TS 24.380 §14.2.6 p1: a private call without floor control over the session: the SDP of
     * the REFER keeps the session's media-floor control section, its fmtp "mc_no_floor_ctrl" alone, and its candidate.
     */
    @Test fun aCallWithoutFloorControlKeepsTheSessionsControlSection() = runBlocking {
        val lab = established()
        val call = async(Dispatchers.Default) { lab.service.privateCall(bob, floorControl = false) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val sdp = lastEntry(lab).second.first { it.mediaType == "application/sdp" }.text
        assertTrue(sdp, sdp.contains("m=application ${clientFloorPort(lab)} udp MCPTT\r\na=fmtp:MCPTT mc_no_floor_ctrl\r\n"))
        assertTrue(sdp, sdp.contains(Regex("a=candidate:[0-9a-f]{8} 1 UDP \\d+ 127.0.0.1 ${clientFloorPort(lab)} typ host")))
        sendControl(lab, connect(McpcSessionType.PRIVATE, controlChannel = 0))
        receiveControl()
        val c = call.await()
        assertFalse(c.floorControl)
        assertTrue(c.media!!.duplex)
    }

    /** TS 24.380 §14.2.6, §14.3.8: an offer with "mc_no_floor_ctrl" and no "mc_floor_ssrc" in the session's dialog is valid. */
    @Test fun aReInviteWithNoFloorControlAlone() = runBlocking {
        val lab = established()
        val info = McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice)
        val offer = McpttSdp.offer(serverMedia).replace("mc_floor_ssrc=777", "mc_no_floor_ctrl")
        inSession(lab, "INVITE", listOf(Part("application/sdp", offer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val answer = String(okAfterRinging(lab).body)
        assertTrue(answer, answer.contains("a=fmtp:MCPTT mc_no_floor_ctrl\r\n"))
    }

    /** RFC 3264 §6: an offer with "m=application 0" (no floor control) is answered with that line, port 0 too. */
    @Test fun aReInviteWithTheControlSectionRemoved() = runBlocking {
        val lab = established()
        val info = McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice)
        val offer = McpttSdp.offer(serverMedia.copy(floorControl = false)) + "m=application 0 udp MCPTT\r\n"
        inSession(lab, "INVITE", listOf(Part("application/sdp", offer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val answer = String(okAfterRinging(lab).body)
        assertTrue(answer, answer.contains("m=application 0 udp MCPTT\r\n"))
        assertFalse(answer.substringAfter("m=application").contains("a=candidate"))
        assertFalse(lab.service.calls.value.single().floorControl)
    }

    /** TS 24.380 §14.2.6, §14.3.7: an on-demand INVITE with "mc_no_floor_ctrl" is a private call without floor control. */
    @Test fun anOnDemandInviteWithNoFloorControl() = runBlocking {
        val lab = start()
        onDemand(lab, null, McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice), floorControl = true,
            change = { it.replace("mc_floor_ssrc=777", "mc_no_floor_ctrl") })
        val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, ok.status)
        val answer = String(ok.body)
        assertTrue(answer, answer.contains(Regex("m=application [1-9]\\d* udp MCPTT\r\na=fmtp:MCPTT mc_no_floor_ctrl\r\n")))
        assertTrue("our speech SSRC is announced", answer.contains("a=ssrc:"))
        waitFor("established") { lab.service.calls.value.singleOrNull()?.state == "established" }
        val c = lab.service.calls.value.single()
        assertFalse(c.floorControl)
        assertTrue(c.media!!.duplex)
    }

    /** TS 24.380 §9.2.2.3.2: a Connect on the session while the user is in an on-demand call is acknowledged 'Busy'. */
    @Test fun aConnectDuringAnOnDemandCallIsBusy() = runBlocking {
        val lab = established()
        onDemandCallFromBob(lab)
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = group, from = carol))
        assertEquals(McpcReasonCode.BUSY, receiveControl().reasonCode)
        assertEquals(bob, lab.service.calls.value.single().peer)
        assertTrue(lab.service.preSession.usable)
    }

    /** TS 24.380 §14.3.1, §14.3.4 to §14.3.6: the answer of a session made with an implicit request repeats none of it. */
    @Test fun theAnswerToAnUpdateHasNoImplicitRequest() = runBlocking {
        val lab = start()
        lab.service.preSession.establish(implicitFloor = true)
        assertTrue(McpttSdp.remote(String(preInvite(lab).body)).implicitRequest)
        inSession(lab, "UPDATE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia.copy(floorPriority = 3)).toByteArray())))
        val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, ok.status)
        val answer = String(ok.body)
        assertFalse(answer, answer.contains("mc_implicit_request") || answer.contains("mc_granted") || answer.contains("mc_ssrc"))
        assertTrue(answer, answer.contains("mc_priority=3"))
    }

    /**
     * The participating function's controlled ICE agent on loopback sockets (speech RTP, RTCP, control): its answer
     * carries its credentials and host candidates; its checks run from its answer on.
     */
    private inner class ServerIce : AutoCloseable {
        val audio = DatagramSocket(InetSocketAddress(InetAddress.getLoopbackAddress(), 0)).apply { soTimeout = 20 }
        val rtcp = DatagramSocket(InetSocketAddress(InetAddress.getLoopbackAddress(), 0)).apply { soTimeout = 20 }
        val floor = DatagramSocket(InetSocketAddress(InetAddress.getLoopbackAddress(), 0)).apply { soTimeout = 20 }
        @Volatile var agent: org.openmcx.client.ice.IceAgent = newAgent()
        val received = CopyOnWriteArrayList<ByteArray>()
        @Volatile var running = true
        private val threads = listOf(Triple(audio, org.openmcx.client.ice.IceStream.AUDIO, 1), Triple(rtcp, org.openmcx.client.ice.IceStream.AUDIO, 2),
            Triple(floor, org.openmcx.client.ice.IceStream.CONTROL, 1)).map { (socket, stream, component) ->
            Thread {
                val buffer = ByteArray(1500)
                while (running) {
                    val p = DatagramPacket(buffer, buffer.size)
                    try { socket.receive(p) } catch (e: java.net.SocketTimeoutException) { agent.tick(); continue } catch (e: Exception) { return@Thread }
                    val data = buffer.copyOf(p.length)
                    if (org.openmcx.client.ice.Stun.isStun(data)) agent.receive(stream, component, data, org.openmcx.client.ice.StunAddress(p.address.address, p.port))
                    else received += data
                    agent.tick()
                }
            }.apply { isDaemon = true; start() }
        }

        fun newAgent() = org.openmcx.client.ice.IceAgent(false, org.openmcx.client.ice.IceLocalSockets("127.0.0.1", audio.localPort, rtcp.localPort, floor.localPort), sender = { stream, component, packet, to ->
            val socket = if (stream == org.openmcx.client.ice.IceStream.CONTROL) floor else if (component == 2) rtcp else audio
            socket.send(DatagramPacket(packet, packet.size, InetSocketAddress(InetAddress.getByAddress(to.ip), to.port)))
        })

        /** TS 24.379 §8.2.2 step 9 e: the answer with this agent's attributes; the checks start on the offer's. */
        fun answer(offer: String, answer: String): String {
            agent.start(org.openmcx.client.ice.IceSdp.parse(offer)!!)
            val media = LocalMedia("127.0.0.1", audio.localPort, floor.localPort, 777)
            val sdp = McpttSdp.answer(McpttSdp.remote(offer), media)
            return org.openmcx.client.ice.IceSdp.write(sdp, agent.local)
        }

        override fun close() { running = false; audio.close(); rtcp.close(); floor.close() }
    }

    /**
     * TS 24.379 §8.2.1 with RFC 8445 (as the Linux client's pre_session_agent): the client, controlling, runs the checks
     * from the answer on and answers the participating function's; both agents complete; the status reports it.
     */
    @Test fun iceCompletesWithTheParticipatingFunctionsAgent() = runBlocking {
        ServerIce().use { server ->
            val lab = start(answerSdp = server::answer)
            lab.service.preSession.establish()
            waitFor("client ICE completed") { lab.service.preSession.status.value!!.ice == "completed" }
            waitFor("server ICE completed") { server.agent.state == org.openmcx.client.ice.IceState.COMPLETED }
            val offer = McpttSdp.remote(String(preInvite(lab).body))
            // The participating function's selected pairs are the client's host candidates (no NAT).
            assertEquals(org.openmcx.client.ice.StunAddress.ipv4("127.0.0.1", offer.audioPort), server.agent.selected(org.openmcx.client.ice.IceStream.AUDIO, 1))
            assertEquals(org.openmcx.client.ice.StunAddress.ipv4("127.0.0.1", offer.audioPort + 1), server.agent.selected(org.openmcx.client.ice.IceStream.AUDIO, 2))
            assertEquals(org.openmcx.client.ice.StunAddress.ipv4("127.0.0.1", offer.floorPort), server.agent.selected(org.openmcx.client.ice.IceStream.CONTROL, 1))
            assertTrue(server.agent.requestsAnswered > 0)
            val status = lab.service.preSession.status.value!!
            assertEquals("127.0.0.1:${server.audio.localPort}", status.iceSelected)
            assertFalse(status.iceNeedsUpdatedOffer)
            assertTrue(lab.service.preSession.usable)
            // A group call over the session: the Connect on the control channel, acknowledged to the selected pair.
            val call = async(Dispatchers.Default) { lab.service.groupCall(group) }
            waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
            val connect = connect(McpcSessionType.PREARRANGED, group = group).encode()
            server.floor.send(DatagramPacket(connect, connect.size, InetSocketAddress("127.0.0.1", offer.floorPort)))
            waitFor("Acknowledge on the selected pair") { server.received.any { McpcMessage.isMcpc(it, it.size) } }
            assertEquals("established", call.await().state)
        }
    }

    /**
     * RFC 8445 §9 with TS 24.379 §8.3.1.2: the participating function's offer with new ICE credentials restarts ICE:
     * the answer carries this client's new credentials, and the checks complete again.
     */
    @Test fun anOfferWithNewIceCredentialsRestartsIce() = runBlocking {
        ServerIce().use { server ->
            val lab = start(answerSdp = server::answer)
            lab.service.preSession.establish()
            waitFor("ICE completed") { lab.service.preSession.status.value!!.ice == "completed" }
            val firstUfrag = org.openmcx.client.ice.IceSdp.parse(String(preInvite(lab).body))!!.ufrag
            server.agent = server.newAgent()
            val offer = org.openmcx.client.ice.IceSdp.write(McpttSdp.offer(LocalMedia("127.0.0.1", server.audio.localPort, server.floor.localPort, 777)), server.agent.local)
            // The participating function is the offerer: it should be controlling, but stays controlled here; the
            // client keeps its role (RFC 8445 §7.3.1.1 repairs a conflict, none arises).
            inSession(lab, "UPDATE", listOf(Part("application/sdp", offer.toByteArray())))
            val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
            assertEquals(200, ok.status)
            val answered = org.openmcx.client.ice.IceSdp.parse(String(ok.body))!!
            assertTrue(answered.ufrag != firstUfrag)
            server.agent.start(answered)
            waitFor("restarted ICE completed") { server.agent.state == org.openmcx.client.ice.IceState.COMPLETED && lab.service.preSession.status.value!!.ice == "completed" }
            assertEquals(1, lab.service.preSession.status.value!!.iceRestarts)
        }
    }

    @Test fun theUsersModificationAndRelease() = runBlocking {
        val lab = established()
        lab.service.preSession.modify(implicitFloor = true)
        val reinvite = lab.core.requests.last { it.method == "INVITE" }
        assertNotNull(reinvite.to.tag)
        assertTrue(McpttSdp.remote(String(reinvite.body)).implicitRequest)
        assertTrue(lab.service.preSession.status.value!!.implicit)
        lab.service.preSession.release()
        assertEquals(1, lab.core.requests.count { it.method == "BYE" })
        assertEquals("released", lab.service.preSession.status.value!!.state)
        assertFalse(lab.service.preSession.usable)
    }

    @Test fun theFunctionsByeEndsTheSession() = runBlocking {
        val lab = established()
        inSession(lab, "BYE", emptyList())
        assertEquals(200, lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!.status)
        waitFor("released") { lab.service.preSession.status.value!!.state == "released" }
        assertFalse(lab.service.preSession.wanted)
    }

    // Protected floor and session control (TS 24.380 §13.3.3) over the session.

    private val csk = KeyMessage(ByteArray(16) { (32 + it).toByte() }, ByteArray(16) { (48 + it).toByte() }, 0x20000001, 0)
    private val nextCsk = KeyMessage(ByteArray(16) { (64 + it).toByte() }, ByteArray(16) { (80 + it).toByte() }, 0x20000002, 0)
    private val preconfigured = "sip:preconfigured@mcx.test"

    @Suppress("UNCHECKED_CAST")
    private fun useCsk(lab: Lab, key: KeyMessage) {
        (McxClient::class.java.getDeclaredField("csks").apply { isAccessible = true }.get(lab.client) as MutableMap<McService, KeyMessage>)[McService.MCPTT] = key
        lab.service.cskChanged(McService.MCPTT, key)
    }

    /** `protect_floor` (and, with [media], `protect_media`) on in the running client, with [csk] (the KMS left out). */
    private fun protect(lab: Lab, media: Boolean = false) {
        val security = ClientConfig.parse("""{"name": "a", "domain": "mcx.test", "client_id": "urn:uuid:1",
                "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s", "proxy": "p", "proxy_port": 5061, "transport": "TLS"},
                "idms": {"issuer": "https://idms", "client_id": "c", "redirect_uri": "http://127.0.0.1/cb"}, "cms": "https://cms", "gms": "https://gms",
                "media": {"port_range": [22000, 22400], "amr_wb_mode": 2},
                "security": {"kms_uri": "https://kms", "key_parameter_profile": {}}}""").security!!.copy(protectMedia = media, protectFloor = true)
        ClientConfig::class.java.getDeclaredField("security").apply { isAccessible = true }.set(lab.client.config, security)
        useCsk(lab, csk)
    }

    /** The participating function's side: its SRTCP contexts under the CSK outlive the calls; every packet received is kept. */
    private inner class Function(val lab: Lab) {
        val keys = CallProtection(csk, null, null, mcvideo = false)
        /** SSRC, SRTCP index and MKI of each packet of the client: RFC 7714 §9.1: the IV, under its key. */
        val ivs = mutableListOf<Triple<Long, Long, Long>>()
        val ssrc get() = McpttSdp.remote(String(lab.core.requests.last { it.method == "INVITE" && it.uri.endsWith(";mcptt-pre-established") }.body)).floorSsrc!!

        private fun u32(b: ByteArray, at: Int) = java.nio.ByteBuffer.wrap(b).getInt(at).toLong() and 0xffffffffL
        fun sendRaw(data: ByteArray) {
            val port = McpttSdp.remote(String(lab.core.requests.last { it.method == "INVITE" && it.uri.endsWith(";mcptt-pre-established") }.body)).floorPort
            serverFloor.send(DatagramPacket(data, data.size, InetSocketAddress("127.0.0.1", port)))
        }
        fun send(clear: ByteArray) = sendRaw(keys.protectControl(clear)!!)
        fun connect(group: String) = send(this@McpttPreSessionTest.connect(McpcSessionType.PREARRANGED, group = group).copy(ssrc = ssrc).encode())
        fun receive(): ByteArray {
            val buffer = ByteArray(1500)
            val packet = DatagramPacket(buffer, buffer.size)
            serverFloor.receive(packet)
            val raw = buffer.copyOf(packet.length)
            val iv = Triple(u32(raw, 4), u32(raw, raw.size - 8) and 0x7fffffffL, u32(raw, raw.size - 4))
            assertTrue("an IV used twice: $iv after $ivs", iv !in ivs)
            ivs += iv
            return keys.unprotectControl(raw) ?: throw AssertionError("not accepted: clear, replayed or under another key: $iv after $ivs")
        }
        fun acknowledge() = assertEquals(McpcReasonCode.ACCEPTED, McpcMessage.decode(receive())!!.reasonCode)

        /** A call [place]d over the session by the client, in which it asks for the floor. */
        suspend fun call(group: String, during: suspend (Call) -> Unit = {}, place: suspend () -> Call) {
            val before = lab.core.requests.count { it.method == "REFER" }
            val placed = CoroutineScope(Dispatchers.Default).async { place() }
            waitFor("REFER") { lab.core.requests.count { it.method == "REFER" } > before }
            connect(group)
            acknowledge()
            val c = placed.await()
            assertTrue(c.preEstablished)
            talk(c, during)
            lab.service.hangup(c)
            waitFor("free") { lab.service.preSession.usable }
            drain()
        }

        /** The floor asked for, granted and released in [c]: both directions of its floor control. */
        suspend fun talk(c: Call, during: suspend (Call) -> Unit = {}) {
            // The floor participant leaves 'start-stop' just after the media start (MediaSession.start).
            waitFor("established") { c.state == "established" && c.media?.isStarted == true &&
                c.media!!.floor.state.value != org.openmcx.client.mcptt.FloorState.START_STOP }
            lab.service.pttPress(c)
            request()
            val before = c.floorEvents.size
            send(FloorMessage(FloorType.GRANTED, ssrc, false, listOf(FloorField.DURATION to FloorMessage.u16(30), FloorField.SSRC to byteArrayOf(0, 0, 0, 9, 0, 0))).encode())
            waitFor("granted") { c.floorEvents.drop(before).any { it.startsWith("granted") } }
            during(c)
        }
        private fun request() { while (FloorMessage.decode(receive()).type != FloorType.REQUEST) Unit }

        /** Everything the client sent so far, each packet checked. */
        fun drainAll() = drain()

        /** What else the client sent (a Floor Release), each packet checked. */
        private fun drain() {
            serverFloor.soTimeout = 300
            try { while (true) receive() } catch (e: java.net.SocketTimeoutException) { } finally { serverFloor.soTimeout = 5000 }
        }
    }

    /**
     * RFC 3711 §3.4, RFC 7714 §8.4, §9.1: the calls over one session have the session's floor control SSRCs, so their
     * SRTCP indexes go on from one call to the next: no IV is used twice under the CSK, and the function, whose
     * contexts and replay lists outlive the calls, accepts every packet. The same across a CSK renewed during a call,
     * between calls, and for a new session with new SSRCs.
     */
    @Test fun theFloorControlOfCallsOverOneSessionGoesOn() = runBlocking {
        val lab = start()
        protect(lab)
        lab.service.preSession.establish()
        val function = Function(lab)
        repeat(2) { function.call(group) { lab.service.groupCall(group) } }
        val last = function.ivs.last().second
        // Renewed during the call.
        function.call(group, during = { useCsk(lab, nextCsk); function.keys.rekeyControl(nextCsk) }) { lab.service.groupCall(group) }
        function.call(group) { lab.service.groupCall(group) }
        assertEquals(nextCsk.csbId, function.ivs.last().third)
        assertTrue(function.ivs.last().second > last)
        // Renewed between the calls.
        val third = KeyMessage(ByteArray(16) { 7 }, ByteArray(16) { 8 }, 0x20000003, 0)
        val highest = function.ivs.maxOf { it.second }
        useCsk(lab, third); function.keys.rekeyControl(third)
        function.call(group) { lab.service.groupCall(group) }
        val renewed = function.ivs.filter { it.third == third.csbId }
        assertTrue("$renewed", renewed.isNotEmpty() && renewed.all { it.second > highest })
        // A new session: this function allocates the same SSRC for the client again.
        val old = function.ssrc
        lab.service.preSession.release()
        lab.service.preSession.establish()
        assertTrue(function.ssrc != old)
        function.call(group) { lab.service.groupCall(group) }
    }

    /** The CSK renewed while no call is over the session, at a function that starts its own streams anew under it. */
    @Test fun aFunctionMayStartAnewUnderACskRenewedBetweenCalls() = runBlocking {
        val lab = start()
        protect(lab)
        lab.service.preSession.establish()
        val function = Function(lab)
        function.call(group) { lab.service.groupCall(group) }
        useCsk(lab, nextCsk)
        val anew = Function(lab).also { it.keys.rekeyControl(nextCsk) } // no context yet: from index 0
        anew.call(group) { lab.service.groupCall(group) }
        assertTrue(anew.ivs.all { it.third == nextCsk.csbId })
    }

    /**
     * TS 24.379 §17.2.2.2.1: protected ad hoc calls over the session: the Connect and its Acknowledge go under the CSK
     * before the REFER's 2xx keys the speech with the GMK; the floor control then goes on.
     */
    @Test fun protectedAdhocCallsOverOneSessionGoOn() = runBlocking {
        val lab = start(referBody = adhocAnswer(preconfigured))
        lab.client.mcpttAdhocSupported = true
        protect(lab, media = true)
        (McpttService::class.java.getDeclaredField("groupKeys").apply { isAccessible = true }.get(lab.service) as GroupKeys)
            .add(preconfigured, KeyMessage(ByteArray(16) { 1 }, ByteArray(16) { 2 }, 0x00000007, Mikey.nowNtp() - 10))
        lab.service.preSession.establish()
        val function = Function(lab)
        repeat(2) { function.call(adhocGroup, during = { assertTrue(it.media!!.protection!!.protectsMedia) }) { lab.service.adhocCall(listOf(bob)) } }
    }

    /**
     * TS 24.380 §13.3.3: a call offered by Connect, or by re-INVITE, when floor control is protected: the session's
     * control messages and the call's floor control are under the CSK, and what comes in the clear is dropped.
     */
    @Test fun aCallOfferedOverTheSessionIsProtected() = runBlocking {
        val lab = start()
        protect(lab)
        lab.service.preSession.establish()
        val function = Function(lab)
        val offer = connect(McpcSessionType.PREARRANGED, group = group, from = bob).copy(ssrc = function.ssrc).encode()
        function.sendRaw(offer)
        Thread.sleep(300)
        assertTrue("a Connect in the clear", lab.service.calls.value.isEmpty())
        repeat(2) {
            function.send(offer)
            function.acknowledge()
            waitFor("call") { lab.service.calls.value.singleOrNull()?.state == "established" }
            val c = lab.service.calls.value.single()
            function.talk(c)
            val disconnect = McpcMessage(McpcType.DISCONNECT, function.ssrc, ackRequired = true, sessionIdentity = callIdentity).encode()
            function.sendRaw(disconnect)
            Thread.sleep(300)
            assertEquals("a Disconnect in the clear", "established", c.state)
            function.send(disconnect)
            function.acknowledge()
            waitFor("released") { lab.service.preSession.usable && lab.service.calls.value.isEmpty() }
        }
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice).encode().toByteArray())))
        okAfterRinging(lab)
        function.send(connect(McpcSessionType.PRIVATE, from = bob).copy(ssrc = function.ssrc).encode())
        function.acknowledge()
        waitFor("call") { lab.service.calls.value.singleOrNull()?.state == "established" }
        function.talk(lab.service.calls.value.single())
    }

    @Test fun mcpcMessagesRoundTrip() {
        val c = McpcMessage(McpcType.CONNECT, 0x01020304, ackRequired = true, sessionType = McpcSessionType.CHAT, sessionIdentity = callIdentity,
            groupIdentity = group, mediaStream = 1, controlChannel = 2, warningText = "w", answerState = 1, invitingUser = bob,
            invitedUser = alice, pckIMessage = byteArrayOf(1, 2, 3))
        val back = McpcMessage.decode(c.encode())!!
        assertEquals(c, back)
        assertTrue(McpcMessage.isMcpc(c.encode()))
        val ack = McpcMessage.acknowledge(5, McpcReasonCode.BUSY)
        assertEquals(McpcReasonCode.BUSY, McpcMessage.decode(ack.encode())!!.reasonCode)
        assertTrue(runCatching { McpcMessage(McpcType.ACKNOWLEDGE, 5, ackRequired = true, reasonCode = 0).encode() }.isFailure)
        // §8.3.3.9 step 1: an unknown subtype is ignored.
        val unknown = org.openmcx.client.media.RtcpApp(5, 1, "MCPC", listOf(1 to byteArrayOf(0, 1))).encode()
        assertNull(McpcMessage.decode(unknown))
    }

    @Test fun theClientsStateMachine() {
        val m = PreSessionControl(9)
        val connect = connect(McpcSessionType.PREARRANGED)
        assertNull(m.connect(connect).acknowledge) // start-stop: discarded
        m.started()
        val busy = m.connect(connect, McpcReasonCode.BUSY)
        assertEquals(McpcReasonCode.BUSY, busy.acknowledge!!.reasonCode)
        assertFalse(busy.callStarted)
        assertEquals(PreSessionControlState.NOT_IN_USE, m.state)
        assertTrue(m.connect(connect).callStarted)
        assertEquals(PreSessionControlState.IN_USE, m.state)
        assertTrue(m.disconnect(McpcMessage(McpcType.DISCONNECT, 777, true, sessionIdentity = callIdentity)).callEnded)
        assertEquals(PreSessionControlState.NOT_IN_USE, m.state)
    }

    @Test fun theIceAttributesGoInEachMediaSection() {
        val sdp = McpttSdp.offer(LocalMedia("10.0.0.1", 30000, 30002, 5))
        val out = McpttPreSession.withIce(sdp, "uf", "pw0123456789012345678901", "10.0.0.1", 30000, 30001, 30002)
        val audio = out.substringAfter("m=audio").substringBefore("m=application")
        val application = out.substringAfter("m=application")
        assertTrue(audio.contains("30000 typ host") && audio.contains("30001 typ host"))
        assertTrue(application.contains("30002 typ host"))
        assertTrue(out.indexOf("a=ice-ufrag:uf") < out.indexOf("m=audio"))
    }

    /**
     * TS 24.379 §17.2.2.2.1 9): the ad hoc group call following an ad hoc group emergency alert goes over the session (as
     * the Linux client): a) the Refer-To a cid URL naming the resource list, b) its single <entry> in a <list> the alert's
     * ad hoc group, with the two Accept-Contact in the headers portion of its URI, c) the Content-ID; d) the MCPTT-Info
     * <adhoc-grp-emg-alert-grp-ind> "true"; NOTE 5: no list of users and no criteria (and the group not in
     * <mcptt-request-uri>, step 7 d) being for the other calls). In the emergency state the alert set it is an emergency
     * ad hoc group call (10), §6.2.8.1.21).
     */
    @Test fun adhocCallFollowingAnAlertOverTheSession() = runBlocking {
        val lab = adhocLab(rights = listOf("allow-emergency-adhoc-group-call"))
        lab.service.groupStore.applyEmergencyState(true)
        val call = async(Dispatchers.Default) { lab.service.adhocCall(emptyList(), alertGroup = adhocGroup) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val refer = lastRefer(lab)
        assertEquals(sessionUri, refer.uri)
        assertEquals("multiple-refer", refer.headers["Require"])
        assertEquals("mcpttp.15", refer.headers["Resource-Priority"])
        val cid = refer.headers["Refer-To"]!!.removePrefix("<cid:").removeSuffix(">")
        val parts = Multipart.parse(refer.contentType, refer.body)
        val list = parts.single { it.mediaType == ResourceLists.CONTENT_TYPE }
        assertTrue(list.headers.contains("Content-ID" to "<$cid>"))
        assertTrue(list.text, Regex("<list>\\s*<entry [^>]*/>\\s*</list>").containsMatchIn(list.text))
        val entry = ResourceLists.parse(list.text).single()
        assertEquals(adhocGroup, entry.substringBefore('?'))
        assertEquals(2, Regex("Accept-Contact=").findAll(entry).count())
        val info = McpttInfo.parse(parts.single { it.mediaType == McpttInfo.CONTENT_TYPE }.text)
        assertEquals("adhoc", info.sessionType)
        assertEquals(true, info.adhocEmergencyAlertGroup)
        assertEquals(true, info.adhocEmergency)
        assertNull(info.requestUri)
        assertNull(info.participantCriteria)
        assertTrue(lab.core.requests.none { it.method == "INVITE" && !it.uri.endsWith(";mcptt-pre-established") })
        sendControl(lab, connect(McpcSessionType.PREARRANGED, group = adhocGroup))
        assertEquals(McpcReasonCode.ACCEPTED, receiveControl().reasonCode)
        val c = call.await()
        assertEquals("established", c.state)
        assertTrue(c.preEstablished)
        assertEquals(adhocGroup, c.groupId)
        assertEquals("emergency", c.priority)
        lab.service.hangup(c)
        assertEquals("<$callIdentity;method=BYE>", lastRefer(lab).headers["Refer-To"])
        assertTrue(lab.service.preSession.usable)
    }

    /**
     * TS 24.380 §9.2.2.3.2 2. with §13.3.3 1. B), D) (13.3.2 6.): on a protected lab a Connect on the session while no
     * call is over it (the user in an on-demand call) is read under the session's own CSK protection and acknowledged
     * 'Busy' under it; one in the clear is dropped, not acknowledged.
     */
    @Test fun aProtectedConnectOnAnIdleSessionIsBusy() = runBlocking {
        val lab = start()
        protect(lab)
        lab.service.preSession.establish()
        val function = Function(lab)
        onDemandCallFromBob(lab)
        val offer = connect(McpcSessionType.PREARRANGED, group = group, from = carol).copy(ssrc = function.ssrc).encode()
        function.sendRaw(offer)
        function.send(offer)
        val ack = generateSequence { function.receive() }.first { McpcMessage.isMcpc(it, it.size) }
        assertEquals(McpcReasonCode.BUSY, McpcMessage.decode(ack)!!.reasonCode)
        assertEquals(bob, lab.service.calls.value.single().peer)
        assertTrue(lab.service.preSession.usable)
    }

    private fun ackOf(function: Function) =
        McpcMessage.decode(generateSequence { function.receive() }.first { McpcMessage.isMcpc(it, it.size) })!!.reasonCode

    @Suppress("UNCHECKED_CAST")
    private fun groupKeysOf(lab: Lab) =
        McpttService::class.java.getDeclaredField("groupKeys").apply { isAccessible = true }.get(lab.service) as GroupKeys

    /**
     * TS 24.380 §9.2.2.3.2 with TS 33.180 §7.3 (as the Linux client): with protected media, the session is offered RTP/SAVP
     * (TS 24.379 §8.2.1, §6.2.1), and a group call offered by Connect is accepted and keyed with the group's GMK: its
     * speech under the GMK, its floor control under the CSK; a group whose GMK is not held is 'Not Accepted'.
     */
    @Test fun aProtectedGroupCallOfferedByConnectIsKeyedWithTheGmk() = runBlocking {
        val lab = start()
        protect(lab, media = true)
        val gmk = KeyMessage(ByteArray(16) { 1 }, ByteArray(16) { 2 }, 0x00000021, Mikey.nowNtp() - 100)
        groupKeysOf(lab).add(group, gmk)
        lab.service.preSession.establish()
        assertTrue(String(preInvite(lab).body).contains("RTP/SAVP"))
        val function = Function(lab)
        function.send(connect(McpcSessionType.PREARRANGED, group = "sip:unkeyed@mcx.test", from = bob).copy(ssrc = function.ssrc).encode())
        assertEquals(McpcReasonCode.NOT_ACCEPTED, ackOf(function))
        assertTrue(lab.service.calls.value.isEmpty())
        function.send(connect(McpcSessionType.PREARRANGED, group = group, from = bob).copy(ssrc = function.ssrc).encode())
        assertEquals(McpcReasonCode.ACCEPTED, ackOf(function))
        waitFor("call") { lab.service.calls.value.singleOrNull()?.state == "established" }
        val c = lab.service.calls.value.single()
        assertTrue(c.preEstablished)
        val protection = c.media!!.protection as CallProtection.Group
        assertEquals(gmk.csbId, protection.gmkId)
        assertTrue(protection.protectsControl)
        assertTrue(c.media!!.local.protected)
        function.talk(c)
        // The server's ICE connectivity checks (STUN, RFC 8489) on the session's ports are no packets failing authentication.
        val stun = byteArrayOf(0, 1, 0, 0, 0x21, 0x12, 0xa4.toByte(), 0x42) + ByteArray(12) { it.toByte() }
        function.sendRaw(stun)
        val audio = McpttSdp.remote(String(preInvite(lab).body)).audioPort
        serverAudio.send(DatagramPacket(stun, stun.size, InetSocketAddress("127.0.0.1", audio)))
        Thread.sleep(300)
        assertEquals(0, protection.failures)
        function.send(McpcMessage(McpcType.DISCONNECT, function.ssrc, ackRequired = true, sessionIdentity = callIdentity).encode())
        waitFor("released") { lab.service.preSession.usable && lab.service.calls.value.isEmpty() }
    }

    /**
     * TS 24.380 §9.2.2.3.2 with §8.3.3.10 and TS 24.379 §11.1.1.2.1.2 step 4 (as the Linux client): a protected private
     * call offered by Connect is keyed with the caller's PCK of its PCK I_MESSAGE field, authenticated as from the
     * inviting user; one without it, or that fails authentication, is acknowledged 'MIKEY-SAKKE authentication failed'.
     */
    @Test fun aProtectedPrivateCallOfferedByConnectIsKeyedWithItsPck() = runBlocking {
        val lab = start()
        protect(lab, media = true)
        val pck = KeyMessage(ByteArray(16) { 3 }, ByteArray(16) { 4 }, 0x10000021, Mikey.nowNtp())
        val iMessage = byteArrayOf(1, 2, 3, 4, 5)
        val opened = CopyOnWriteArrayList<Pair<String, String>>()
        lab.service.pckAcceptor = { caller, encoded ->
            opened += caller to encoded
            if (encoded != java.util.Base64.getEncoder().encodeToString(iMessage)) throw IllegalStateException("not authentic")
            pck
        }
        lab.service.preSession.establish()
        val function = Function(lab)
        function.send(connect(McpcSessionType.PRIVATE, from = bob).copy(ssrc = function.ssrc).encode())
        assertEquals(McpcReasonCode.MIKEY_AUTHENTICATION_FAILED, ackOf(function))
        function.send(connect(McpcSessionType.PRIVATE, from = bob).copy(ssrc = function.ssrc, pckIMessage = byteArrayOf(9)).encode())
        assertEquals(McpcReasonCode.MIKEY_AUTHENTICATION_FAILED, ackOf(function))
        assertTrue(lab.service.calls.value.isEmpty())
        function.send(connect(McpcSessionType.PRIVATE, from = bob).copy(ssrc = function.ssrc, pckIMessage = iMessage).encode())
        assertEquals(McpcReasonCode.ACCEPTED, ackOf(function))
        assertEquals(bob, opened.last().first)
        waitFor("call") { lab.service.calls.value.singleOrNull()?.state == "established" }
        val c = lab.service.calls.value.single()
        assertEquals(pck to null, c.keys)
        val protection = c.media!!.protection!!
        assertTrue(protection !is CallProtection.Group && protection.protectsMedia && protection.protectsControl)
        // The caller (the PCK's initiator) sends on CS-ID 0, which this client opens.
        val rtp = byteArrayOf(0x80.toByte(), 0x60, 0, 1, 0, 0, 1, 0x40, 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4)
        val caller = CallProtection.privateCall(null, pck, localInitiator = true, mcvideo = false)
        assertTrue(rtp.contentEquals(protection.unprotectRtp(caller.protectRtp(rtp)!!)))
        function.talk(c)
    }

    /** The target and bodies of the first entry of the last REFER the client sent. */
    private fun referEntry(lab: Lab): Pair<String, List<org.openmcx.client.body.Part>> {
        val refer = lab.core.requests.last { it.method == "REFER" }
        return McdataPreSession.parseEntryUri(ResourceLists.parse(Multipart.parse(refer.contentType, refer.body).single().text).first())
    }

    private val goodPck = KeyMessage(ByteArray(16) { 3 }, ByteArray(16) { 4 }, 0x10000031, Mikey.nowNtp())
    private val goodIMessage = java.util.Base64.getEncoder().encodeToString(byteArrayOf(7, 7, 7))

    /** A lab with protected media whose PCKs are stubbed: [goodIMessage] opens as [goodPck] from whoever is named. */
    private fun protectedLab(): Lab {
        val lab = start()
        protect(lab, media = true)
        lab.service.pckAcceptor = { _, encoded -> if (encoded == goodIMessage) goodPck else throw IllegalStateException("not authentic") }
        lab.service.pckMaker = { _ -> goodPck to goodIMessage }
        return lab
    }

    /**
     * TS 24.379 §11.1.1.2.2.2 and §10.1.1.2.2.2 with the INVITE procedures they name (as the Linux client's
     * pre_session_call_offer): with protected media a call offered by re-INVITE in the session's dialog (manual
     * commencement) is keyed before it rings: a private call with the caller's PCK of the offer's a=key-mgmt (one that
     * does not authenticate: 488 with warning 136), a group call with its group's GMK; the answer is RTP/SAVP.
     */
    @Test fun aProtectedCallOfferedByReInviteIsKeyed() = runBlocking {
        val lab = protectedLab()
        val gmk = KeyMessage(ByteArray(16) { 1 }, ByteArray(16) { 2 }, 0x00000041, Mikey.nowNtp() - 100)
        groupKeysOf(lab).add(group, gmk)
        lab.service.preSession.establish()
        val function = Function(lab)
        val privateInfo = Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "private", callingUserId = bob, requestUri = alice).encode().toByteArray())
        val bad = McpttSdp.offer(serverMedia.copy(protected = true, keyMgmt = java.util.Base64.getEncoder().encodeToString(byteArrayOf(9))))
        inSession(lab, "INVITE", listOf(Part("application/sdp", bad.toByteArray()), privateInfo))
        val refused = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(488, refused.status)
        assertTrue(refused.headers["Warning"]!!.contains("136"))
        assertTrue(lab.service.calls.value.isEmpty())
        val good = McpttSdp.offer(serverMedia.copy(protected = true, keyMgmt = goodIMessage))
        inSession(lab, "INVITE", listOf(Part("application/sdp", good.toByteArray()), privateInfo))
        val ok = okAfterRinging(lab)
        assertTrue(String(ok.body).contains("RTP/SAVP"))
        function.send(connect(McpcSessionType.PRIVATE, from = bob).copy(ssrc = function.ssrc).encode())
        function.acknowledge()
        waitFor("call") { lab.service.calls.value.singleOrNull()?.state == "established" }
        val c = lab.service.calls.value.single()
        assertEquals(goodPck to null, c.keys)
        assertTrue(c.media!!.protection!!.protectsMedia)
        function.talk(c)
        lab.service.hangup(c)
        waitFor("free") { lab.service.preSession.usable }
        // A group call offered so: under the group's GMK.
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia.copy(protected = true)).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "prearranged", callingUserId = bob, callingGroupId = group).encode().toByteArray())))
        waitFor("ringing") { lab.service.calls.value.firstOrNull()?.state == "ringing" }
        assertTrue(lab.service.answer())
        waitFor("200") { lab.core.answers.any { it.status == 200 && String(it.body).contains("RTP/SAVP") } }
        function.drainAll()
        function.send(connect(McpcSessionType.PREARRANGED, group = group, from = bob).copy(ssrc = function.ssrc).encode())
        function.acknowledge()
        waitFor("group call") { lab.service.calls.value.singleOrNull()?.state == "established" }
        assertEquals(gmk.csbId, (lab.service.calls.value.single().media!!.protection as CallProtection.Group).gmkId)
    }

    /**
     * TS 24.379 §10.1.1.2.2.1 and §11.1.1.2.2.1 (as the Linux client): with protected media this client's calls go
     * over the session too: a group call keyed here with its GMK, a private call with its PCK in the entry's SDP offer
     * (step 8 c) i): RTP/SAVP with a=key-mgmt).
     */
    @Test fun protectedCallsGoOverTheSession() = runBlocking {
        val lab = protectedLab()
        val gmk = KeyMessage(ByteArray(16) { 1 }, ByteArray(16) { 2 }, 0x00000042, Mikey.nowNtp() - 100)
        groupKeysOf(lab).add(group, gmk)
        lab.service.preSession.establish()
        val function = Function(lab)
        val groupCall = async(Dispatchers.Default) { lab.service.groupCall(group) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        assertTrue(lab.core.requests.none { it.method == "INVITE" && !it.uri.endsWith(";mcptt-pre-established") })
        function.connect(group)
        function.acknowledge()
        val g = groupCall.await()
        assertTrue(g.preEstablished)
        assertEquals(gmk.csbId, (g.media!!.protection as CallProtection.Group).gmkId)
        function.talk(g)
        lab.service.hangup(g)
        waitFor("free") { lab.service.preSession.usable }
        function.drainAll()
        val privateCall = async(Dispatchers.Default) { lab.service.privateCall(bob) }
        waitFor("second REFER") { lab.core.requests.count { it.method == "REFER" } == 3 }
        val (target, body) = referEntry(lab)
        assertEquals(bob, target)
        val offer = McpttSdp.remote(body.first { it.mediaType == "application/sdp" }.text)
        assertTrue(offer.protected)
        assertEquals(goodIMessage, offer.keyMgmt)
        function.send(connect(McpcSessionType.PRIVATE).copy(ssrc = function.ssrc).encode())
        function.acknowledge()
        val p = privateCall.await()
        assertTrue(p.preEstablished && p.media!!.protection!!.protectsMedia)
        function.talk(p)
    }

    /**
     * TS 24.379 §11.1.1.2.2.1 (re-INVITE step 1) a), as the Linux client (TS 37.579-2 6.2.22 steps 7 to 10B): this
     * client's protected first-to-answer call over the session offers no key; the participating function's re-INVITE
     * carries the PCK of the invitee that answered (its IDRi one of the invitees), answered 200 with the session's
     * media, and the Connect follows; the speech is under that PCK. A PCK that does not authenticate: 488 with warning
     * 136, and the call is left by REFER "BYE" whose BYE carries the <release-reason> (iv) D)).
     */
    @Test fun aProtectedFirstToAnswerCallIsKeyedByTheReInvite() = runBlocking {
        val lab = protectedLab()
        val carol = "sip:carol.mcptt@mcx.test"
        lab.service.pckAcceptor = { sender, encoded -> if (encoded == goodIMessage && sender == bob) goodPck else throw IllegalStateException("not authentic") }
        lab.service.preSession.establish()
        val function = Function(lab)
        val fta = async(Dispatchers.Default) { lab.service.firstToAnswerCall(listOf(bob, carol)) }
        waitFor("REFER") { lab.core.requests.any { it.method == "REFER" } }
        val bodies = referEntry(lab).second
        assertTrue(bodies.none { it.mediaType == "application/sdp" && it.text.contains("key-mgmt") })
        lab.service.pckSender = { encoded -> if (encoded == goodIMessage) bob else carol }
        val badIMessage = java.util.Base64.getEncoder().encodeToString(byteArrayOf(5))
        // The PCK of the invitee that answered, in the participating function's re-INVITE.
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia.copy(protected = true, keyMgmt = goodIMessage)).toByteArray())))
        val ok = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(200, ok.status)
        assertTrue(String(ok.body).contains("RTP/SAVP") && !String(ok.body).contains("key-mgmt"))
        function.send(connect(McpcSessionType.PRIVATE).copy(ssrc = function.ssrc, invitedUser = bob).encode())
        function.acknowledge()
        val c = fta.await()
        assertEquals(goodPck to null, c.keys)
        assertEquals(bob, c.peer)
        // TS 33.180 annex E.1.3: the caller initiates the private call: the invitee's speech (CS-ID 1) is opened, this
        // client's under CS-ID 0.
        val invitee = CallProtection.privateCall(null, goodPck, localInitiator = false, mcvideo = false)
        val rtp = byteArrayOf(0x80.toByte(), 0x60, 0, 1, 0, 0, 1, 0x40, 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4)
        assertTrue(rtp.contentEquals(c.media!!.protection!!.unprotectRtp(invitee.protectRtp(rtp)!!)))
        function.talk(c)
        lab.service.hangup(c)
        waitFor("free") { lab.service.preSession.usable }
        function.drainAll()
        // A PCK that does not authenticate: 488 (warning 136); the call is left with the <release-reason>.
        val second = async(Dispatchers.Default) { runCatching { lab.service.firstToAnswerCall(listOf(bob, carol)) } }
        waitFor("second REFER") { lab.core.requests.count { it.method == "REFER" } == 3 }
        inSession(lab, "INVITE", listOf(Part("application/sdp", McpttSdp.offer(serverMedia.copy(protected = true, keyMgmt = badIMessage)).toByteArray())))
        val refused = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!
        assertEquals(488, refused.status)
        assertTrue(refused.headers["Warning"]!!.contains("136"))
        val failure = second.await().exceptionOrNull()
        assertTrue("$failure", failure?.message?.contains("PCK refused") == true)
        val leave = lab.core.requests.last { it.method == "REFER" }.headers["Refer-To"]!!
        assertTrue(leave, leave.contains(";method=BYE?") && leave.contains("body="))
        assertTrue(java.net.URLDecoder.decode(leave.substringAfter("body=").removeSuffix(">"), "UTF-8")
            .contains("authentication of the MIKEY-SAKE I_MESSAGE failed"))
        waitFor("free again") { lab.service.preSession.usable }
    }

    /**
     * TS 33.180 §5.7.1, §5.7.2 (TS 24.380 §13.3.3 1. A)): a new GMK of the group notified during a protected group call
     * re-keys it (as the Linux client's group_key_notify): the call holds both GMKs and sends under the one with the
     * most recent Activation time reached; a GMK of another group leaves it as it is; floor control stays under the CSK.
     */
    @Test fun aNewGmkDuringAGroupCallRekeysIt() = runBlocking {
        val lab = start()
        protect(lab, media = true)
        val keys = McpttService::class.java.getDeclaredField("groupKeys").apply { isAccessible = true }.get(lab.service) as GroupKeys
        val first = KeyMessage(ByteArray(16) { 1 }, ByteArray(16) { 2 }, 0x00000011, Mikey.nowNtp() - 100)
        keys.add(group, first)
        onDemand(lab, null, McpttInfo(sessionType = "prearranged", callingGroupId = group, callingUserId = bob, requestUri = alice),
            floorControl = true) { it.replace("RTP/AVP", "RTP/SAVP") }
        while (true) { val r = lab.core.answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)!!; if (r.status >= 200) { assertEquals(200, r.status); break } }
        waitFor("established") { lab.service.calls.value.singleOrNull()?.state == "established" }
        val c = lab.service.calls.value.single()
        val protection = c.media!!.protection as CallProtection.Group
        assertEquals(first.csbId, protection.gmkId)
        assertTrue(protection.protectsControl)
        // Another group's GMK: not this call's.
        val other = KeyMessage(ByteArray(16) { 5 }, ByteArray(16) { 6 }, 0x00000013, Mikey.nowNtp())
        keys.add("sip:other@mcx.test", other)
        lab.service.rekeyCalls("sip:other@mcx.test", other)
        assertEquals(listOf(first.csbId), protection.gmkIds)
        // The group's new GMK, active now (Activation time 0: the I_MESSAGE's timestamp).
        val second = KeyMessage(ByteArray(16) { 3 }, ByteArray(16) { 4 }, 0x00000012, Mikey.nowNtp())
        keys.add(group, second)
        lab.service.rekeyCalls(group, second)
        assertEquals(listOf(first.csbId, second.csbId), protection.gmkIds)
        assertEquals(second.csbId, protection.gmkId)
        assertTrue(c.media!!.protection === protection)
        assertEquals("established", c.state)
    }
}
