//
// OpenMCX Licence Information : AGPL-3.0-or-later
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
import org.openmcx.client.body.Affiliation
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
import org.openmcx.client.mcptt.AhMea
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.CallType
import org.openmcx.client.mcptt.LocalMedia
import org.openmcx.client.mcptt.ForwardingEntry
import org.openmcx.client.mcptt.ForwardingLists
import org.openmcx.client.mcptt.McpttInfo
import org.openmcx.client.mcptt.Mea
import org.openmcx.client.mcptt.Mig
import org.openmcx.client.mcptt.McpttSdp
import org.openmcx.client.mcptt.McpttService
import org.openmcx.client.mcptt.Commencement
import org.openmcx.client.mcptt.PrivateServiceRules
import org.openmcx.client.alert.EmergencyAlerts
import org.openmcx.client.location.LocationService
import java.time.Instant
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.SipRequest
import java.util.concurrent.CopyOnWriteArrayList

/**
 * The MCPTT call services of phase 3 on the wire of a fake SIP core (TS 24.379 V19.7.0): ambient listening (§11.1.6),
 * call-back (§11.1.5), remotely initiated private and group calls (§11.1.7, §10.1.5), transfer (§11.1.8), forwarding
 * (§11.1.9), and the emergency and imminent peril notification without an alert (§12.1.1.3).
 */
class PrivateServicesTest {
    private val alice = "sip:alice.mcptt@mcx.test"
    private val bob = "sip:bob.mcptt@mcx.test"
    private val carol = "sip:client-c.mcptt@mcx.test"
    private val group = "sip:operations@mcx.test"
    private val psi = "sip:mcptt@mcx.test"

    private fun config(floorPriority: String = "", groups: List<String> = emptyList()) = ClientConfig.parse("""{
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "mcptt": {"user_id": "$alice", "psi": "$psi", "groups": [${groups.joinToString { "\"$it\"" }}], "answer_mode": "automatic",
                  "session_expires": 1800, "manual_answer_timeout": 20, "subscribe_configuration": false,
                  "subscribe_group_documents": false $floorPriority},
        "media": {"port_range": [21000, 21400], "amr_wb_mode": 2}}""")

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
        while (!condition()) {
            if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what")
            Thread.sleep(50)
        }
    }

    /** The server's SDP: an answer to the client's offer in [request], or an offer ([floor] false: no floor control). */
    private fun serverSdp(request: SipRequest? = null, floor: Boolean = true, priority: Int? = null): String {
        val server = LocalMedia("127.0.0.1", 4002, 5002, 777, floorControl = floor)
        if (request == null) return McpttSdp.offer(server)
        val offer = McpttSdp.remote(part(request, "application/sdp")!!)
        return McpttSdp.answer(if (priority != null) offer.copy(floorPriority = priority) else offer, server)
    }

    private class Lab(val client: McxClient, val service: McpttService, val core: FakeSipCore)

    private fun start(floorPriority: String = "", status: (SipRequest) -> Int? = { null },
                      headers: (SipRequest) -> List<Pair<String, String>> = { emptyList() },
                      answer: (SipRequest) -> Pair<String, ByteArray>? = { null }, hold: (SipRequest) -> Boolean = { false },
                      http: HttpClient = noHttp, groups: List<String> = emptyList(),
                      afterOk: (SipRequest, FakeSipCore) -> Unit = { _, _ -> }): Lab {
        val cores = CopyOnWriteArrayList<FakeSipCore>()
        val client = McxClient(CoroutineScope(SupervisorJob() + Dispatchers.Default), config(floorPriority, groups), http,
            connector = { _, _ -> FakeSipCore(statusFor = status, holdFor = hold, bodyFor = answer, afterOk = afterOk, headersFor = { r -> headers(r) +
                // The MCPTT session identity in the 200 (OK)'s Contact (§17.2.5.1.1).
                (if (r.method == "INVITE" && r.to.tag == null) listOf("Contact" to "<sip:mcptt@127.0.0.1:5061;transport=tls;isfocus>") else emptyList()) }).also { cores += it } })
        client.tokens = tokens()
        client.serviceProtection = mapOf("mcptt" to (false to false))
        val service = McpttService(client, codecs, silence)
        client.handlers += service
        client.start()
        waitFor("ready") { client.status.value.phase == "ready" }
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


    private fun messages(lab: Lab) = lab.core.requests.filter { it.method == "MESSAGE" }

    /** A service MESSAGE from the server (the PSI), as it passes requests and responses on: the info only. */
    private fun fromServer(lab: Lab, info: McpttInfo) {
        lab.core.message(McpttInfo.CONTENT_TYPE, info.copy(requestUri = alice).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
    }

    /** An incoming private (or ambient listening) INVITE from the server, with the server's offer. */
    private fun invite(lab: Lab, callId: String, info: McpttInfo, headers: List<Pair<String, String>>, direction: String = "sendrecv") {
        val offer = McpttSdp.offer(LocalMedia("127.0.0.1", 4002, 5002, 777, direction = direction))
        val body = Multipart.encode(listOf(Part("application/sdp", offer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
        fromCore(lab.core, "INVITE", callId, body, headers + listOf("Session-Expires" to "90", "Supported" to "timer"))
    }

    /**
     * §11.1.6.2.1.1: a remotely initiated ambient listening call: session type "ambient-listening" (step 7),
     * <ambient-listening-type> remote-init (step 8), the one user listed (step 9), Priv-Answer-Mode Auto (step 14), the
     * speech recvonly (§6.2.1 item 2c) and the implicit request to grant the floor to the invited user (§6.4); the
     * 200 (OK)'s Feature-Caps gives the release capability (annex D.3), and the call is released by BYE.
     */
    @Test
    fun ambientListeningRemoteInit() = runBlocking {
        val lab = start(headers = { r -> if (r.method == "INVITE") listOf("Feature-Caps" to "*;+${PrivateServiceRules.AMBIENT_RELEASE}") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "ambient-listening", requestUri = bob, ambientListeningType = "remote-init")) })
        val call = lab.service.ambientCall(bob)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        val sent = info(invite)
        assertEquals("ambient-listening", sent.sessionType)
        assertEquals("remote-init", sent.ambientListeningType)
        assertTrue(String(invite.body), "<ambient-listening-type>remote-init</ambient-listening-type>" in String(invite.body))
        assertNull("no forwarding sequence number", sent.forwardingSequenceNumber)
        assertEquals("Auto", invite.headers["Priv-Answer-Mode"])
        assertNull(invite.headers["Answer-Mode"])
        assertEquals(listOf(bob), ResourceLists.parse(part(invite, ResourceLists.CONTENT_TYPE)!!))
        val offer = McpttSdp.remote(part(invite, "application/sdp")!!)
        assertEquals("recvonly", offer.direction)
        assertTrue("an implicit request to grant the floor to bob", offer.implicitRequest)
        assertEquals("listening", call.ambientRole)
        assertFalse(call.hidden)
        assertTrue(call.mayRelease)
        assertEquals(call, lab.service.active)
        lab.service.hangup(call)
        assertTrue(lab.core.requests.any { it.method == "BYE" })
        lab.client.stop()
    }

    /** §11.1.6.2.1.1 with local-init: the listened-to user's offer is sendonly and its own implicit floor request. */
    @Test
    fun ambientListeningLocalInitWithoutReleaseCapability() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "ambient-listening", requestUri = bob, ambientListeningType = "local-init")) })
        val call = lab.service.ambientCall(bob, local = true)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals("local-init", info(invite).ambientListeningType)
        val offer = McpttSdp.remote(part(invite, "application/sdp")!!)
        assertEquals("sendonly", offer.direction)
        assertTrue(offer.implicitRequest)
        assertEquals("listened-to", call.ambientRole)
        // §11.1.6.2.1.1 (200 (OK)) 3): no indication of the establishment, even of a call the user asked for; it stays
        // the user's call (§11.1.6.2.1.3).
        assertTrue("not shown", call.hidden)
        assertFalse(call.concealed)
        assertEquals(call, lab.service.active)
        // §11.1.6.2.1.3 step 1: no Feature-Caps in the 200 (OK): this client may not release the call.
        assertFalse(call.mayRelease)
        assertEquals("not released", true, runCatching { lab.service.hangup(call) }.isFailure)
        lab.client.stop()
    }

    /**
     * §11.1.6.2.1.1 with local-init and the release capability (annex D.3): the call is hidden from the user that
     * initiated it (200 (OK) step 3)) and from the listeners of the app (no ringing, no incoming call); the user may
     * still release it (§11.1.6.2.1.3 step 1), and the release is not shown either (step 2)).
     */
    @Test
    fun ambientListeningLocalInitHiddenAndReleasable() = runBlocking {
        val lab = start(headers = { r -> if (r.method == "INVITE") listOf("Feature-Caps" to "*;+${PrivateServiceRules.AMBIENT_RELEASE}") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "ambient-listening", requestUri = bob, ambientListeningType = "local-init")) })
        val call = lab.service.ambientCall(bob, local = true)
        assertEquals("established", call.state)
        assertTrue(call.hidden)
        assertFalse(call.concealed)
        assertTrue(call.mayRelease)
        assertEquals("the user's call", call, lab.service.active)
        lab.service.hangup()
        assertTrue(lab.core.requests.any { it.method == "BYE" })
        assertEquals("released", call.state)
        assertTrue("still hidden once released", call.hidden)
        lab.client.stop()
    }

    /**
     * §11.1.6.2.1.2: the listened-to user of a remotely initiated ambient listening call: answered at once with 200, the
     * speech sendonly; the user is not told (no incoming call, no active call), and the floor granted without a request
     * is taken (§6.4). A call of the user's own ends the hidden call (TS 23.379 §10.14.3.3).
     */
    @Test
    fun ambientListenedToIsHidden() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = carol)) })
        val told = CopyOnWriteArrayList<String>()
        lab.service.listener = object : org.openmcx.client.mcptt.CallListener { override fun incoming(call: org.openmcx.client.mcptt.Call) { told += "incoming" } }
        invite(lab, "al1", McpttInfo(sessionType = "ambient-listening", requestUri = alice, callingUserId = bob, ambientListeningType = "remote-init"),
            listOf("Priv-Answer-Mode" to "Auto", "Alert-Info" to "<file:///dev/null>"), direction = "recvonly")
        val ok = lab.core.answer()
        assertEquals(200, ok.status)
        assertEquals("sendonly", McpttSdp.remote(String(ok.body)).direction)
        waitFor("established") { lab.service.calls.value.firstOrNull()?.state == "established" }
        val call = lab.service.calls.value.single()
        assertTrue(call.hidden)
        assertTrue(call.concealed)
        assertNull("not the user's call", lab.service.active)
        assertTrue("no indication", told.isEmpty())
        assertTrue(call.media!!.floor.grantExpected)
        // The user calls client-c: the hidden call goes.
        val own = lab.service.privateCall(carol)
        assertEquals("released", call.state)
        assertEquals("call-request-initiated-by-listened-to-client", call.releaseReason)
        lab.service.hangup(own)
        lab.client.stop()
    }

    /** §11.1.6.2.1.2: an ambient listening INVITE without Priv-Answer-Mode Auto is refused with 400, one with a group with 488. */
    @Test
    fun ambientListeningRefusals() {
        assertEquals(400, PrivateServiceRules.ambientRefusal(McpttInfo(callingUserId = bob, ambientListeningType = "remote-init"), alice, "Manual"))
        assertEquals(488, PrivateServiceRules.ambientRefusal(McpttInfo(callingUserId = bob, callingGroupId = group, ambientListeningType = "remote-init"), alice, "Auto"))
        assertEquals(488, PrivateServiceRules.ambientRefusal(McpttInfo(callingUserId = bob, ambientListeningType = "other"), alice, "Auto"))
        assertEquals(488, PrivateServiceRules.ambientRefusal(McpttInfo(callingUserId = bob, ambientListeningType = "local-init", emergency = true), alice, "Auto"))
        assertEquals(488, PrivateServiceRules.ambientRefusal(McpttInfo(ambientListeningType = "local-init"), alice, "Auto"))
        assertNull(PrivateServiceRules.ambientRefusal(McpttInfo(callingUserId = bob, requestUri = alice, ambientListeningType = "local-init"), alice, "Auto;require"))
        val lab = start()
        invite(lab, "al2", McpttInfo(sessionType = "ambient-listening", requestUri = alice, callingUserId = bob, ambientListeningType = "remote-init"),
            listOf("Answer-Mode" to "Auto"))
        assertEquals(400, lab.core.answer().status)
        lab.client.stop()
    }

    /**
     * §11.1.5.2.1: the call-back request: <request-type>, <urgency-ind>, <time-of-request> (annex F.1.3, no zone), the
     * client ID, the target in a resource list, to the PSI; the target's response confirms it ("PCCB-I3"); its call
     * fulfils it once answered, a declined one does not (§11.1.5.2.3: the entry is deleted when the 200 (OK) is sent).
     * The cancel request, and its response.
     */
    @Test
    fun callBackRequested() = runBlocking {
        val lab = start()
        lab.service.services.requestCallBack(bob, "high")
        val message = messages(lab).last()
        assertEquals(psi, message.uri)
        val sent = info(message)
        assertEquals(PrivateServiceRules.CALL_BACK, sent.requestType)
        assertEquals("high", sent.service["urgency-ind"])
        assertTrue(sent.service["time-of-request"]!!, Regex("""\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d""").matches(sent.service["time-of-request"]!!))
        assertEquals("urn:uuid:1", sent.clientId)
        assertEquals(listOf(bob), ResourceLists.parse(part(message, ResourceLists.CONTENT_TYPE)!!))
        assertEquals("PCCB-I2: confirm-pending", lab.service.services.state.value.callBacksSent[bob])
        fromServer(lab, McpttInfo(callingUserId = bob, service = mapOf("response-type" to "private-call-call-back-response")))
        waitFor("confirmed") { lab.service.services.state.value.callBacksSent[bob] == "PCCB-I3: confirmed" }
        // bob calls back, alice declines: the request stays in force until a call from bob is answered (the 200 (OK)).
        invite(lab, "cb0", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob), listOf("Answer-Mode" to "Manual"))
        assertEquals(180, lab.core.answer().status)
        waitFor("ringing") { lab.service.calls.value.any { it.state == "ringing" } }
        assertEquals("PCCB-I3: confirmed", lab.service.services.state.value.callBacksSent[bob])
        assertTrue(lab.service.reject())
        assertEquals(480, lab.core.answer().status)
        waitFor("released") { lab.service.calls.value.none { it.state == "ringing" } }
        assertEquals("PCCB-I3: confirmed", lab.service.services.state.value.callBacksSent[bob])
        // bob calls back again, answered.
        invite(lab, "cb1", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob), listOf("Answer-Mode" to "Auto"))
        assertEquals(200, lab.core.answer().status)
        waitFor("fulfilled") { bob !in lab.service.services.state.value.callBacksSent }
        lab.service.hangup()
        // A second request, cancelled.
        lab.service.services.requestCallBack(carol)
        lab.service.services.cancelCallBack(carol)
        assertEquals(PrivateServiceRules.CALL_BACK_CANCEL, info(messages(lab).last()).requestType)
        fromServer(lab, McpttInfo(callingUserId = carol, service = mapOf("response-type" to "private-call-call-back-cancel-response")))
        waitFor("cancelled") { carol !in lab.service.services.state.value.callBacksSent }
        lab.client.stop()
    }

    /**
     * §11.1.5.2.2: a call-back request received is stored and confirmed by a response to the requester; its fulfilment
     * is a private call with manual commencement (§11.1.5.2.3), after which it is gone; a cancel removes a request.
     */
    @Test
    fun callBackReceivedAndFulfilled() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        fromServer(lab, McpttInfo(callingUserId = bob, requestType = PrivateServiceRules.CALL_BACK,
            service = mapOf("urgency-ind" to "low", "time-of-request" to "2026-11-25T10:00:00")))
        waitFor("stored") { bob in lab.service.services.state.value.callBacksReceived }
        assertEquals("low", lab.service.services.state.value.callBacksReceived[bob]!!.urgency)
        waitFor("confirmed") { messages(lab).any { info(it).service["response-type"] == "private-call-call-back-response" } }
        val response = messages(lab).last()
        assertEquals(listOf(bob), ResourceLists.parse(part(response, ResourceLists.CONTENT_TYPE)!!))
        val call = lab.service.services.fulfilCallBack(bob)
        assertEquals("Manual", lab.core.requests.last { it.method == "INVITE" }.headers["Answer-Mode"])
        assertTrue(lab.service.services.state.value.callBacksReceived.isEmpty())
        lab.service.hangup(call)
        fromServer(lab, McpttInfo(callingUserId = carol, requestType = PrivateServiceRules.CALL_BACK))
        waitFor("stored") { carol in lab.service.services.state.value.callBacksReceived }
        fromServer(lab, McpttInfo(callingUserId = carol, requestType = PrivateServiceRules.CALL_BACK_CANCEL))
        waitFor("removed") { carol !in lab.service.services.state.value.callBacksReceived }
        waitFor("cancel confirmed") { messages(lab).any { info(it).service["response-type"] == "private-call-call-back-cancel-response" } }
        lab.client.stop()
    }

    /** §11.1.7.2.1: the remotely initiated private call request names the target, the mode, the notification and the priority. */
    @Test
    fun remoteCallRequested() = runBlocking {
        val lab = start()
        lab.service.services.remotePrivateCall(bob, carol, Commencement.FORCED, notify = false, priority = "mcpttp.5")
        val sent = info(messages(lab).last())
        assertEquals(PrivateServiceRules.REMOTE_PRIVATE, sent.requestType)
        assertEquals(carol, sent.calledPartyId)
        assertEquals("force-auto-mode", sent.service["ric-commencement-mode"])
        assertEquals("false", sent.service["notify-remote-user"])
        assertEquals("mcpttp.5", sent.service["ric-app-level-priority"])
        lab.service.services.remoteGroupCall(bob, group)
        val groupRequest = info(messages(lab).last())
        assertEquals(PrivateServiceRules.REMOTE_GROUP, groupRequest.requestType)
        assertEquals(group, groupRequest.requestUri)
        assertEquals(listOf(bob), ResourceLists.parse(part(messages(lab).last(), ResourceLists.CONTENT_TYPE)!!))
        // The outcome the remote client reports.
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol,
            service = mapOf("response-type" to "remotely-initiated-private-call-response", "remotely-initiated-call-outcome" to "success")))
        waitFor("outcome") { lab.service.services.state.value.outcomes.any { it.outcome == "success" && it.target == carol } }
        lab.client.stop()
    }

    /**
     * §11.1.7.2.2: the remote client places the call: Answer-Mode by <ric-commencement-mode> (3) c)), Resource-Priority
     * from <ric-app-level-priority> (3) b)), <remotely-initiated-call-request-ind> (§11.1.1.2.1.1 14A) D)); then reports
     * the outcome to the requester (step 2), <mcptt-called-party-id> the target.
     */
    @Test
    fun remoteCallPlaced() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = carol)) })
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol, requestType = PrivateServiceRules.REMOTE_PRIVATE,
            service = mapOf("notify-remote-user" to "false", "ric-commencement-mode" to "manual-mode", "ric-app-level-priority" to "mcpttp.5")))
        waitFor("reported") { messages(lab).any { info(it).service["response-type"] == "remotely-initiated-private-call-response" } }
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals("Manual", invite.headers["Answer-Mode"])
        assertEquals("mcpttp.5", invite.headers["Resource-Priority"])
        assertEquals(true, info(invite).remotelyInitiatedCallRequest)
        assertEquals(listOf(carol), ResourceLists.parse(part(invite, ResourceLists.CONTENT_TYPE)!!))
        val report = messages(lab).last()
        assertEquals("success", info(report).service["remotely-initiated-call-outcome"])
        assertEquals(carol, info(report).calledPartyId)
        assertEquals(listOf(bob), ResourceLists.parse(part(report, ResourceLists.CONTENT_TYPE)!!))
        assertEquals(false, lab.service.services.state.value.handled.last().notify)
        lab.service.hangup()
        lab.client.stop()
    }

    /**
     * A core that keeps alice's affiliation to [group]: the NOTIFY of her affiliation status (§9.2.1.3) after her
     * SUBSCRIBE, and after each PUBLISH (§9.2.1.2) one saying she is affiliated while [affiliating] says so.
     */
    private fun affiliationCore(affiliating: () -> Boolean): (SipRequest, FakeSipCore) -> Unit = { r, core ->
        val presence = r.headers["Event"]?.substringBefore(';')?.trim() == "presence"
        if (presence && (r.method == "SUBSCRIBE" && r.headers["Expires"] != "0" || r.method == "PUBLISH")) {
            val subscribe = core.requests.first { it.method == "SUBSCRIBE" && it.headers["Event"]?.startsWith("presence") == true }
            val status = if (r.method == "PUBLISH" && affiliating()) "<mcpttPI10:affiliation group=\"$group\" status=\"affiliated\"/>" else ""
            core.notify(subscribe, "presence", "active;expires=3600", Affiliation.CONTENT_TYPE, """<?xml version="1.0"?><presence
                xmlns="${Affiliation.PIDF}" xmlns:mcpttPI10="urn:3gpp:ns:mcpttPresInfo:1.0" entity="$alice"><tuple id="urn:uuid:1"><status>$status</status></tuple></presence>""")
        }
    }

    /** The first group call INVITE refused 403 with warning 120 (§10.1.1.2.1.1 p5), the later ones answered. */
    private fun refuseFirstGroupInvite(): Pair<(SipRequest) -> Int?, (SipRequest) -> List<Pair<String, String>>> {
        val refused = java.util.concurrent.atomic.AtomicBoolean(false)
        fun initial(r: SipRequest) = r.method == "INVITE" && r.to.tag == null
        return { r: SipRequest -> if (initial(r) && refused.compareAndSet(false, true)) 403 else null } to
            { r: SipRequest -> if (initial(r) && !refused.get()) listOf("Warning" to "399 mcptt-server \"120 user is not affiliated to this group\"") else emptyList() }
    }

    /**
     * §10.1.5.2.2 with §10.1.1.2.1.1 14) g) and p5: the group call of a remotely initiated group call request carries
     * <remotely-initiated-call-request-ind>; refused 403 "120", the client affiliates again (a PUBLISH, whatever it
     * believed) and, the NOTIFY saying it is affiliated, initiates the call again (4)); the outcome is a success.
     */
    @Test
    fun remoteGroupCallAffiliatesAgainAfter403() = runBlocking {
        val (status, headers) = refuseFirstGroupInvite()
        val lab = start(groups = listOf(group), status = status, headers = headers, afterOk = affiliationCore { true },
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        waitFor("affiliated") { lab.client.status.value.mcptt.affiliations[group] == "affiliated" }
        val publishes = lab.core.requests.count { it.method == "PUBLISH" }
        fromServer(lab, McpttInfo(callingUserId = bob, callingGroupId = group, requestType = PrivateServiceRules.REMOTE_GROUP))
        waitFor("reported", 20) { messages(lab).any { info(it).service["response-type"] == "remotely-initiated-group-call-response" } }
        val invites = lab.core.requests.filter { it.method == "INVITE" && it.to.tag == null }
        assertEquals(2, invites.size)
        assertTrue(invites.all { info(it).remotelyInitiatedCallRequest == true })
        assertEquals(publishes + 1, lab.core.requests.count { it.method == "PUBLISH" })
        assertEquals("success", info(messages(lab).last()).service["remotely-initiated-call-outcome"])
        lab.service.hangup()
        lab.client.stop()
    }

    /**
     * §11.1.7.2.2 3) a) ii), 4) a) ii): with <notify-remote-user> "false" the call is placed "without any indication [...]
     * that the origination of the [...] call is in progress": hidden while it is set up, shown once established. With
     * "true" it is shown at once.
     */
    @Test
    fun remoteCallPlacedSilently() = runBlocking {
        val toCarol = { r: SipRequest -> r.method == "INVITE" && carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "") }
        val lab = start(hold = toCarol, answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = carol)) })
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol, requestType = PrivateServiceRules.REMOTE_PRIVATE,
            service = mapOf("notify-remote-user" to "false")))
        waitFor("the INVITE") { lab.core.requests.any(toCarol) }
        val call = lab.service.calls.value.single()
        assertTrue("hidden while set up", call.hidden)
        lab.core.releaseHeld()
        waitFor("established") { call.state == "established" }
        assertFalse("shown once established", call.hidden)
        lab.service.hangup()
        waitFor("released") { lab.service.calls.value.isEmpty() || lab.service.calls.value.all { it.state == "released" } }
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol, requestType = PrivateServiceRules.REMOTE_PRIVATE,
            service = mapOf("notify-remote-user" to "true")))
        waitFor("the second INVITE") { lab.core.requests.count(toCarol) == 2 }
        waitFor("the second call") { lab.service.calls.value.any { it !== call && it.state != "released" } }
        val second = lab.service.calls.value.last()
        assertFalse("shown at once", second.hidden)
        lab.core.releaseHeld()
        waitFor("second established") { second.state == "established" }
        lab.service.hangup()
        lab.client.stop()
    }

    /** §10.1.1.2.1.1 p5 3) B): not affiliated after the new PUBLISH, the call is not initiated again; the outcome fails. */
    @Test
    fun remoteGroupCallFailsWhenStillNotAffiliated() = runBlocking {
        val (status, headers) = refuseFirstGroupInvite()
        var affiliating = true
        val lab = start(groups = listOf(group), status = status, headers = headers, afterOk = affiliationCore { affiliating },
            answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        waitFor("affiliated") { lab.client.status.value.mcptt.affiliations[group] == "affiliated" }
        affiliating = false
        fromServer(lab, McpttInfo(callingUserId = bob, callingGroupId = group, requestType = PrivateServiceRules.REMOTE_GROUP))
        waitFor("reported", 30) { messages(lab).any { info(it).service["response-type"] == "remotely-initiated-group-call-response" } }
        assertEquals(1, lab.core.requests.count { it.method == "INVITE" && it.to.tag == null })
        assertEquals("fail", info(messages(lab).last()).service["remotely-initiated-call-outcome"])
        lab.client.stop()
    }

    /** §10.1.5.2.2: a group call request for a group this client is not affiliated to fails, and the report names the group. */
    @Test
    fun remoteGroupCallNotAffiliated() = runBlocking {
        val lab = start()
        fromServer(lab, McpttInfo(callingUserId = bob, callingGroupId = group, requestType = PrivateServiceRules.REMOTE_GROUP))
        waitFor("reported") { messages(lab).any { info(it).service["response-type"] == "remotely-initiated-group-call-response" } }
        val report = info(messages(lab).last())
        assertEquals("fail", report.service["remotely-initiated-call-outcome"])
        assertEquals(group, report.requestUri)
        assertTrue(lab.core.requests.none { it.method == "INVITE" })
        lab.client.stop()
    }

    /**
     * §11.1.8.2.1: the transfer request goes to the other party of the established private call, the target in
     * <mcptt-called-party-id>; a success report ends the call with the transferred user.
     */
    @Test
    fun transferRequested() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        val call = lab.service.privateCall(bob)
        lab.service.services.transfer(carol)
        val message = messages(lab).last()
        assertEquals(PrivateServiceRules.TRANSFER, info(message).requestType)
        assertEquals(carol, info(message).calledPartyId)
        assertEquals(listOf(bob), ResourceLists.parse(part(message, ResourceLists.CONTENT_TYPE)!!))
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol,
            service = mapOf("response-type" to "transfer-private-call-response", "transfer-call-outcome" to "success")))
        waitFor("call ended") { call.state == "released" }
        assertTrue(lab.core.requests.any { it.method == "BYE" })
        lab.client.stop()
    }

    /**
     * §11.1.8.2.2: the transferred user keeps its call with the requester and calls the target with
     * <call-transfer-ind> "true" and the Priv-Answer-Mode of the call transferred (§11.1.1.2.1.1 14A) a)), then reports.
     */
    @Test
    fun transferPlaced() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = carol)) })
        invite(lab, "tr1", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob), listOf("Answer-Mode" to "Auto"))
        assertEquals(200, lab.core.answer().status)
        waitFor("established") { lab.service.active?.state == "established" }
        val held = lab.service.active!!
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol, requestType = PrivateServiceRules.TRANSFER))
        waitFor("reported") { messages(lab).any { info(it).service["response-type"] == "transfer-private-call-response" } }
        val invite = lab.core.requests.last { it.method == "INVITE" && it.to.tag == null }
        assertEquals("true", info(invite).service["call-transfer-ind"])
        assertEquals("Auto", invite.headers["Priv-Answer-Mode"])
        assertNull(info(invite).forwardingSequenceNumber)
        assertEquals("success", info(messages(lab).last()).service["transfer-call-outcome"])
        assertEquals("the call with bob goes on", "established", held.state)
        assertEquals(carol, lab.service.active!!.peer)
        assertEquals("transfer", lab.service.active!!.service)
        lab.client.stop()
    }

    /**
     * §11.1.9.2.1: forwarding a ringing private call: the request to the caller with "manual-input", the MCPTT ID the
     * call was addressed to and the target (2) d) i)); the call is then declined with 480 and warning 175 (NOTE 1).
     */
    @Test
    fun forwardRinging() = runBlocking {
        val lab = start()
        invite(lab, "fw1", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob), listOf("Answer-Mode" to "Manual"))
        assertEquals(180, lab.core.answer().status)
        waitFor("ringing") { lab.service.calls.value.firstOrNull()?.state == "ringing" }
        lab.service.services.forward(carol)
        val sent = info(messages(lab).last())
        assertEquals(PrivateServiceRules.FORWARD, sent.requestType)
        assertEquals("manual-input", sent.service["forwarding-reason"])
        assertEquals(alice, sent.service["forwarded-by-mcptt-id"])
        assertEquals(carol, sent.service["forwarding-target-orig-id"])
        // 2) d) i) B): a target that is an MCPTT ID: <call-to-functional-alias-ind> "false", not left out.
        assertEquals(false, sent.callToFunctionalAlias)
        assertTrue(String(messages(lab).last().body), "<call-to-functional-alias-ind>false</call-to-functional-alias-ind>" in String(messages(lab).last().body))
        assertEquals(listOf(bob), ResourceLists.parse(part(messages(lab).last(), ResourceLists.CONTENT_TYPE)!!))
        val declined = lab.core.answer()
        assertEquals(480, declined.status)
        assertTrue(declined.headers["Warning"]!!, "175" in declined.headers["Warning"]!!)
        lab.client.stop()
    }

    /**
     * §11.1.9.2.2 with §6.3.2.6: the server forwards this user's call to client-c (480, warning 175) and asks for a call to
     * bob: <call-forwarding-ind> "true", the forwarded call's <forwarding-sequence-number> plus one (14C) a1)) and its
     * answer mode in Priv-Answer-Mode (14C) a)); the outcome goes to the forwarding user.
     */
    @Test
    fun forwardedByTheServer() = runBlocking {
        // The call to client-c: its resource list names carol (the forwarded call's lists name her as well).
        val toCarol = { r: SipRequest -> r.method == "INVITE" && carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "") }
        val lab = start(status = { r -> if (toCarol(r)) 480 else null },
            headers = { r -> if (toCarol(r)) listOf("Warning" to "399 mcx \"175 call is forwarded\"") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        assertTrue(runCatching { lab.service.privateCall(carol, Commencement.MANUAL) }.isFailure)
        fromServer(lab, McpttInfo(callingUserId = carol, requestType = PrivateServiceRules.FORWARD, service = mapOf(
            "forwarding-reason" to "immediate", "forwarded-by-mcptt-id" to carol, "forwarding-target-id" to bob, "forwarding-target-orig-id" to bob)))
        waitFor("reported") { messages(lab).any { info(it).service["response-type"] == "forward-private-call-response" } }
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals("true", info(invite).service["call-forwarding-ind"])
        assertEquals(1, info(invite).forwardingSequenceNumber)
        assertEquals("Manual", invite.headers["Priv-Answer-Mode"])
        // 14C) b), e) ii) C), D): the immediate list has carol's entry; the other list is written empty.
        assertEquals(ForwardingLists(immediate = listOf(ForwardingEntry(carol, linkedMapOf("forwarding-sequence-number" to "1",
            "forwarded-by-mcptt-id" to carol, "forwarding-target-orig-id" to bob, "forwarding-target-id" to bob)))), info(invite).forwardingLists)
        assertTrue("<forwarding-other-list/>" in String(invite.body) || "<forwarding-other-list></forwarding-other-list>" in String(invite.body))
        // 14C) d): the 200 to the forwarded call ends the cache.
        waitFor("cache cleared") { lab.service.forwardingLists == ForwardingLists() }
        val report = messages(lab).last()
        assertEquals("success", info(report).service["forwarding-call-outcome"])
        assertEquals(listOf(carol), ResourceLists.parse(part(report, ResourceLists.CONTENT_TYPE)!!))
        lab.service.hangup()
        lab.client.stop()
    }

    /**
     * §11.1.9.2.2: the server's forwarding request may arrive before the 480 of the call it forwards (ms apart). The
     * call to bob still takes the forwarded call's answer mode (Manual) and sequence number: the forwarded call is
     * looked up after it has ended, not while it is still current.
     */
    @Test
    fun forwardingRequestBeforeThe480() = runBlocking {
        val toCarol = { r: SipRequest -> r.method == "INVITE" && carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "") }
        val lab = start(status = { r -> if (toCarol(r)) 480 else null }, hold = toCarol,
            headers = { r -> if (toCarol(r)) listOf("Warning" to "399 mcx \"175 call is forwarded\"") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        val first = async(Dispatchers.Default) { runCatching { lab.service.privateCall(carol, Commencement.MANUAL) } }
        waitFor("the INVITE to client-c") { lab.core.requests.any(toCarol) }
        fromServer(lab, McpttInfo(callingUserId = carol, requestType = PrivateServiceRules.FORWARD, service = mapOf(
            "forwarding-reason" to "no-answer", "forwarded-by-mcptt-id" to carol, "forwarding-target-id" to bob, "forwarding-target-orig-id" to bob)))
        Thread.sleep(300)
        assertFalse("no call to bob before the 480", lab.core.requests.any { it.method == "INVITE" && bob in String(it.body) })
        lab.core.releaseHeld()
        assertTrue(first.await().isFailure)
        waitFor("reported") { messages(lab).any { info(it).service["response-type"] == "forward-private-call-response" } }
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertTrue(bob in String(invite.body))
        assertEquals("Manual", invite.headers["Priv-Answer-Mode"])
        assertEquals(1, info(invite).forwardingSequenceNumber)
        // 14C) c): a "no-answer" forwarding goes to the other list, with its <forwarding-reason>.
        val lists = info(invite).forwardingLists!!
        assertTrue(lists.immediate.isEmpty())
        assertEquals("no-answer", lists.other.single().fields["forwarding-reason"])
        assertEquals(carol, lists.other.single().user)
        lab.service.hangup()
        lab.client.stop()
    }

    /** A service MESSAGE that does not come from the participating function is refused (403), and nothing is done. */
    @Test
    fun serviceRequestFromElsewhereRefused() {
        val lab = start()
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingUserId = bob, requestType = PrivateServiceRules.CALL_BACK).encode(),
            from = "sip:intruder@mcx.test")
        assertEquals(403, lab.core.answer().status)
        assertTrue(lab.service.services.state.value.callBacksReceived.isEmpty())
        lab.client.stop()
    }

    /**
     * §12.1.1.3 steps 5 to 8: the notification of an imminent peril group call (no <alert-ind>) is answered 200, not 488,
     * and sets the group's imminent peril state; its cancellation clears it; steps 3, 4 the same for an emergency.
     */
    @Test
    fun imminentPerilNotificationAnswered() {
        val lab = start()
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers += alerts
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = bob, imminentPeril = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("in progress") { alerts.groupStates.value[group]?.imminentPeril == true }
        assertEquals(bob, alerts.groupStates.value[group]!!.by)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = bob, emergency = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("emergency") { alerts.groupStates.value[group]?.emergency == true }
        // §6.2.8.1.13 3) a) i): the emergency state takes over from the imminent peril state.
        assertEquals(false, alerts.groupStates.value[group]!!.imminentPeril)
        // A call's indications set the group's state as well (§10.1.1.2.1.6).
        alerts.callIndication("sip:south@mcx.test", carol, null, true)
        assertEquals(true, alerts.groupStates.value["sip:south@mcx.test"]?.imminentPeril)
        alerts.callIndication("sip:south@mcx.test", carol, false, false)
        assertNull(alerts.groupStates.value["sip:south@mcx.test"])
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = bob, imminentPeril = false, emergency = false).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("cancelled") { group !in alerts.groupStates.value }
        lab.client.stop()
    }

    /**
     * TS 24.379 §10.1.1.2.1.6 3) b) ii) B): an alert cancelled in a call re-INVITE (McpttService.onAlertCancelledInCall)
     * ends this user's own alert and its emergency state, the user told who cancelled it; another user's alert leaves
     * the list.
     */
    @Test
    fun alertCancelledInCall() {
        val lab = start()
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        val told = CopyOnWriteArrayList<String?>()
        alerts.listener = object : org.openmcx.client.alert.AlertListener {
            override fun alert(alert: org.openmcx.client.alert.EmergencyAlert, active: Boolean) {}
            override fun ownCancelled(service: LocationService, group: String, by: String?) { told += by }
            override fun area(notice: org.openmcx.client.alert.AreaNotice) {}
        }
        lab.client.handlers.add(0, alerts)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = alice, alert = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = carol, alert = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("both alerts") { alerts.alerting.value == setOf(group) && alerts.alerts.value.values.any { it.user == carol } }
        alerts.cancelledInCall(group, alice, bob)
        assertTrue(alerts.alerting.value.isEmpty())
        assertEquals(listOf<String?>(bob), told.toList())
        alerts.cancelledInCall(group, carol, bob)
        assertTrue(alerts.alerts.value.values.none { it.user == carol })
        lab.client.stop()
    }

    /**
     * TS 24.379 §12.1.1.6 1)a)ii): the emergency state that keeps an emergency alert area notice from raising the alert is
     * the one this client's alert set. The server's report of an own alert this client did not raise (kept by the server
     * across a restart of the app) is shown, but the notice still raises the alert; once raised, a second notice does not.
     */
    @Test
    fun alertAreaRaisesDespiteAnOwnAlertOnlyReported() {
        val lab = start()
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        alerts.defaultGroup = { group }
        alerts.position = { org.openmcx.client.mcvideo.EmergencyLocation(48.05, 2.05) }
        lab.client.handlers.add(0, alerts)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = alice, alert = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("reported") { alerts.alerting.value == setOf(group) }
        assertFalse(alerts.inEmergencyState())
        val notice = "<?xml version=\"1.0\"?><mcpttinfo xmlns=\"urn:3gpp:ns:mcpttInfo:1.0\"><mcptt-Params>" +
            "<mcptt-request-uri type=\"Normal\"><mcpttURI>$alice</mcpttURI></mcptt-request-uri>" +
            "<anyExt><emergency-alert-area-ind>true</emergency-alert-area-ind></anyExt></mcptt-Params></mcpttinfo>"
        lab.core.message(McpttInfo.CONTENT_TYPE, notice, from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("the alert") { messages(lab).isNotEmpty() }
        assertEquals(true, info(messages(lab).single()).alert)
        waitFor("emergency state") { alerts.inEmergencyState() }
        lab.core.message(McpttInfo.CONTENT_TYPE, notice, from = psi)
        assertEquals(200, lab.core.answer().status)
        Thread.sleep(300)
        assertEquals(1, messages(lab).size)
        assertEquals(listOf(group, null), alerts.notices.filter { it.alertArea && it.entered }.map { it.alerted })
        lab.client.stop()
    }

    /** Annex F.1.2: the service elements written in schema order and read back; the time of request has no zone. */
    @Test
    fun serviceElementsRoundTrip() {
        val info = McpttInfo(requestType = PrivateServiceRules.FORWARD, forwardingSequenceNumber = 2, ambientListeningType = "local-init",
            remotelyInitiatedCallRequest = true, service = mapOf("forwarding-target-orig-id" to bob, "forwarding-reason" to "manual-input",
                "forwarded-by-mcptt-id" to carol))
        val xml = info.encode()
        assertTrue(xml, xml.indexOf("forwarding-reason") < xml.indexOf("forwarded-by-mcptt-id"))
        assertTrue(xml, xml.indexOf("forwarding-target-orig-id") < xml.indexOf("forwarding-sequence-number"))
        assertTrue(xml, "<remotely-initiated-call-request-ind type=\"Normal\"><mcpttBoolean>true</mcpttBoolean>" in xml)
        val back = McpttInfo.parse(xml)
        assertEquals(info.service, back.service)
        assertEquals(2, back.forwardingSequenceNumber)
        assertEquals("local-init", back.ambientListeningType)
        assertEquals(true, back.remotelyInitiatedCallRequest)
        assertEquals(PrivateServiceRules.FORWARD, PrivateServiceRules.typeOf(back))
        assertEquals("2026-11-25T09:08:07", PrivateServiceRules.timeOfRequest(Instant.parse("2026-11-25T09:08:07.5Z")))
        assertEquals(Commencement.FORCED, PrivateServiceRules.commencement("force-auto-mode"))
        assertEquals(Commencement.AUTOMATIC, PrivateServiceRules.commencement(null))
        assertTrue(PrivateServiceRules.forwarded(480, "399 mcx \"175 call is forwarded\""))
        assertFalse(PrivateServiceRules.forwarded(480, "399 mcx \"110 user declined\""))
    }

    /** A GMS answering one group document: [group] with <preconfigured-group-use-only> [useOnly]; counts the GETs. */
    private class GroupGms(val group: String, val useOnly: Boolean) : HttpClient {
        val gets = java.util.concurrent.atomic.AtomicInteger()
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?): HttpResponse {
            if (method != "GET" || "byGroupID" !in url) return HttpResponse(404, emptyMap(), ByteArray(0))
            gets.incrementAndGet()
            val doc = """<?xml version="1.0"?><group xmlns="urn:oma:xml:poc:list-service"><list-service uri="$group">""" +
                """<list><entry uri="sip:alice.mcptt@mcx.test"/></list><preconfigured-group-use-only>${useOnly && java.net.URLDecoder.decode(url, "UTF-8").contains(group)}</preconfigured-group-use-only>""" +
                """<supported-services><service enabler="urn:urn-7:3gpp-service.ims.icsi.mcptt"/></supported-services></list-service></group>"""
            return HttpResponse(200, mapOf("Content-Type" to listOf("application/vnd.oma.poc.groups+xml")), doc.toByteArray())
        }
    }

    /**
     * TS 24.379 §10.1.1.2.1.1 (first paragraph) 1), 2): a call on a group whose document says
     * <preconfigured-group-use-only> "true" is refused here and nothing is sent, also for a group the client was not
     * provisioned with (affiliated later, TS 37.579-2 6.1.1.22): its document is read when the call is asked for.
     */
    @Test
    fun preconfiguredUseOnlyGroupReadOnDemandAndNotCalled() = runBlocking {
        val preconf = "sip:operations-preconf@mcx.test"
        val gms = GroupGms(preconf, useOnly = true)
        val lab = start(http = gms)
        assertTrue(preconf !in lab.client.groupDocuments)
        val refused = runCatching { lab.service.groupCall(preconf) }.exceptionOrNull()
        assertTrue("$refused", refused is CallError && "not allowed" in refused.message!!)
        assertEquals(1, gms.gets.get())
        assertEquals(true, lab.client.groupDocuments[preconf]?.preconfiguredUseOnly)
        assertTrue("no INVITE", lab.core.requests.none { it.method == "INVITE" })
        // Asked again: the document is known, not read again, and still nothing is sent.
        assertTrue(runCatching { lab.service.groupCall(preconf) }.isFailure)
        assertEquals(1, gms.gets.get())
        assertTrue(lab.core.requests.none { it.method == "INVITE" })
        lab.client.stop()
    }

    /** The same document read on demand without <preconfigured-group-use-only> "true": the call goes out. */
    @Test
    fun groupDocumentReadOnDemandAllowsTheCall() = runBlocking {
        val gms = GroupGms(group, useOnly = false)
        val lab = start(http = gms, answer = { r -> ok(r, McpttInfo(sessionType = "prearranged", callingGroupId = group)) })
        val call = lab.service.groupCall(group)
        assertEquals(1, gms.gets.get())
        assertTrue(lab.core.requests.any { it.method == "INVITE" })
        lab.service.hangup(call)
        lab.client.stop()
    }

    private val adhocProfile = { activate: Boolean, cancel: Boolean ->
        org.openmcx.client.documents.UserProfile.parse("<mcptt-user-profile xmlns=\"urn:3gpp:mcptt:user-profile:1.0\" " +
            "xmlns:cp=\"urn:ietf:params:xml:ns:common-policy\" XUI-URI=\"$alice\" user-profile-index=\"1\"><Common index=\"1\"/>" +
            "<cp:ruleset><cp:rule id=\"r\"><cp:actions><allow-activate-adhoc-group-emergency-alert>$activate" +
            "</allow-activate-adhoc-group-emergency-alert><allow-cancel-adhoc-group-emergency-alert>$cancel" +
            "</allow-cancel-adhoc-group-emergency-alert></cp:actions></cp:rule></cp:ruleset></mcptt-user-profile>")
    }

    /**
     * TS 24.379 §12.1A.1.1 with §6.2.8.1.19: an unauthorised ad hoc group emergency alert is not sent (2) "shall skip");
     * an authorised one carries <adhoc-alert-ind> "true", the criteria and the location as a <Report> (5) -> §6.2.9.1
     * 2) a)); without a position it is not sent. §12.1A.1.2: the cancellation is one mcptt-info body, sent as itself
     * (§6.5), and an unauthorised cancellation is not sent.
     */
    @Test
    fun adhocAlertAuthorisationLocationAndCancellation() = runBlocking {
        val adhocGroup = "sip:adhoc-alert-1@mcx.test"
        val lab = start(answer = { r -> if (r.method == "MESSAGE" && "adhoc-alert-ind>true" in String(r.body))
            McpttInfo.CONTENT_TYPE to McpttInfo(callingGroupId = adhocGroup).encode().toByteArray() else null })
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers += alerts
        val here = org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0)
        lab.client.profile = adhocProfile(false, false)
        assertTrue(runCatching { alerts.sendAdhoc("organization=mcx.test", here) }.exceptionOrNull()!!.message!!.contains("not allowed"))
        assertTrue("nothing sent", messages(lab).isEmpty())
        lab.client.profile = adhocProfile(true, true)
        assertTrue(runCatching { alerts.sendAdhoc("organization=mcx.test", null) }.exceptionOrNull()!!.message!!.contains("location"))
        assertTrue("nothing sent", messages(lab).isEmpty())
        alerts.sendAdhoc("organization=mcx.test", here)
        val alert = messages(lab).single()
        assertTrue(alert.contentType!!.startsWith("multipart/mixed"))
        assertEquals(true, info(alert).adhocAlert)
        assertEquals("organization=mcx.test", info(alert).participantCriteria)
        assertTrue(part(alert, "application/vnd.3gpp.mcptt-location-info+xml")!!.contains("Report"))
        assertEquals(adhocGroup, alerts.adhoc.value?.group)
        // Annex G.20 with §12.1A.1.1 6), 7) and its 2xx: "AH-MEA 3", the MCPTT emergency state set (G.1).
        assertEquals(AhMea.INITIATED, alerts.adhocAlertState.value)
        assertTrue(alerts.inEmergencyState())
        // An unauthorised cancellation stays here; then the authorised one goes, one body and not multipart.
        lab.client.profile = adhocProfile(true, false)
        assertTrue(runCatching { alerts.cancelAdhoc() }.isFailure)
        assertEquals(1, messages(lab).size)
        assertEquals(AhMea.INITIATED, alerts.adhocAlertState.value)
        lab.client.profile = adhocProfile(true, true)
        alerts.cancelAdhoc()
        val cancel = messages(lab).last()
        assertEquals(McpttInfo.CONTENT_TYPE, cancel.contentType)
        val cancelled = McpttInfo.parse(String(cancel.body))
        assertEquals(false, cancelled.adhocAlert)
        assertEquals(adhocGroup, cancelled.requestUri)
        // §12.1A.1.2 7): "AH-MEA 4" until the receipt, the alert still up and the MCPTT emergency state cleared (G.20);
        // a second cancellation is not sent meanwhile.
        assertEquals(AhMea.CANCEL_PENDING, alerts.adhocAlertState.value)
        assertEquals(adhocGroup, alerts.adhoc.value?.group)
        assertFalse(alerts.inEmergencyState())
        assertTrue(runCatching { alerts.cancelAdhoc() }.isFailure)
        assertEquals(2, messages(lab).size)
        // A receipt for another client of the user is not this client's; this client's ends the alert ("AH-MEA 1").
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = adhocGroup, requestUri = alice, clientId = "urn:uuid:other",
            adhocAlert = false, adhocAlertReceived = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        assertEquals(AhMea.CANCEL_PENDING, alerts.adhocAlertState.value)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = adhocGroup, requestUri = alice, clientId = "urn:uuid:1",
            adhocAlert = false, adhocAlertReceived = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("AH-MEA 1") { alerts.adhocAlertState.value == AhMea.NO_ALERT }
        assertNull(alerts.adhoc.value)
        assertFalse(alerts.inEmergencyState())
        lab.client.stop()
    }

    /**
     * §12.1A.1.1: a refused ad hoc alert "AH-MEA 1", the MCPTT emergency state left set (NOTE 5); §12.1A.1.2: a refused
     * cancellation without <adhoc-alert-ind> in the answer restores "AH-MEA 3" (2)), the state set again (G.20).
     */
    @Test
    fun adhocAlertStatesOnRefusals() = runBlocking {
        val adhocGroup = "sip:adhoc-alert-3@mcx.test"
        var refuse = true
        val lab = start(status = { r -> if (r.method == "MESSAGE" && refuse) 403 else null },
            answer = { r -> if (r.method == "MESSAGE" && "adhoc-alert-ind>true" in String(r.body))
                McpttInfo.CONTENT_TYPE to McpttInfo(callingGroupId = adhocGroup).encode().toByteArray() else null })
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers += alerts
        lab.client.profile = adhocProfile(true, true)
        val here = org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0)
        assertTrue(runCatching { alerts.sendAdhoc("organization=mcx.test", here) }.isFailure)
        assertEquals(AhMea.NO_ALERT, alerts.adhocAlertState.value)
        assertTrue(alerts.inEmergencyState())
        refuse = false
        alerts.sendAdhoc("organization=mcx.test", here)
        assertEquals(AhMea.INITIATED, alerts.adhocAlertState.value)
        refuse = true
        assertTrue(runCatching { alerts.cancelAdhoc() }.isFailure)
        assertEquals(AhMea.INITIATED, alerts.adhocAlertState.value)
        assertTrue(alerts.inEmergencyState())
        assertEquals(adhocGroup, alerts.adhoc.value?.group)
        lab.client.stop()
    }

    /**
     * TS 24.379 §12.1A.1.2 4) e) and §12.1A.1.3: an authorised user cancels the ad hoc alert carol originated
     * (<originated-by> carol, her ad hoc group from the notification); the cancellation notice withdraws it. A notice
     * cancelling this user's own ad hoc alert (<originated-by> alice, by bob) ends it: "AH-MEA 1" (2) b)).
     */
    @Test
    fun adhocAlertCancelledForAnotherUser() = runBlocking {
        val ownGroup = "sip:adhoc-alert-1@mcx.test"
        val carolGroup = "sip:adhoc-alert-2@mcx.test"
        val lab = start(answer = { r -> if (r.method == "MESSAGE" && "adhoc-alert-ind>true" in String(r.body))
            McpttInfo.CONTENT_TYPE to McpttInfo(callingGroupId = ownGroup).encode().toByteArray() else null })
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers.add(0, alerts)
        lab.client.profile = adhocProfile(true, true)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = carolGroup, callingUserId = carol, adhocAlert = true,
            participantCriteria = "organization=mcx.test").encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("carol's ad hoc alert") { alerts.alerts.value.values.any { it.adhoc && it.user == carol } }
        alerts.cancelAdhoc(carol)
        val cancel = McpttInfo.parse(String(messages(lab).last().body))
        assertEquals(false, cancel.adhocAlert)
        assertEquals(carol, cancel.originatedBy)
        assertEquals(carolGroup, cancel.requestUri)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = carolGroup, callingUserId = alice, adhocAlert = false,
            originatedBy = carol).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("withdrawn") { alerts.alerts.value.values.none { it.user == carol } }
        // This user's own ad hoc alert, cancelled by bob.
        alerts.sendAdhoc("organization=mcx.test", org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0))
        assertEquals(ownGroup, alerts.adhoc.value?.group)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = ownGroup, callingUserId = bob, adhocAlert = false,
            originatedBy = alice).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("own ad hoc alert ended") { alerts.adhoc.value == null }
        assertEquals(AhMea.NO_ALERT, alerts.adhocAlertState.value) // §12.1A.1.3 2) b)
        // Not allowed: nothing sent.
        lab.client.profile = adhocProfile(true, false)
        val sent = messages(lab).size
        assertTrue(runCatching { alerts.cancelAdhoc(carol, carolGroup) }.exceptionOrNull()!!.message!!.contains("not allowed"))
        assertEquals(sent, messages(lab).size)
        lab.client.stop()
    }

    /**
     * TS 24.379 §12.1.1.1 4) a) i): the user profile's <EmergencyAlert> sets the alert's group: "DedicatedGroup" always,
     * "UseCurrentlySelectedGroup" when no group is selected. p1 1), 2): no alert on a preconfigured-use-only group (nothing
     * sent). §6.2.9.1 2) c): the alert carries the report the location configuration asks for.
     */
    @Test
    fun alertTargetRefusalAndConfiguredReport() = runBlocking {
        val preconf = "sip:operations-preconf@mcx.test"
        val lab = start(http = GroupGms(preconf, useOnly = true))
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers += alerts
        val dedicated = "sip:emergency-desk@mcx.test"
        fun profile(info: String) = org.openmcx.client.documents.UserProfile.parse("<mcptt-user-profile xmlns=\"urn:3gpp:mcptt:user-profile:1.0\" " +
            "XUI-URI=\"$alice\" user-profile-index=\"1\"><Common index=\"1\"><MCPTT-group-call><EmergencyAlert><entry entry-info=\"$info\">" +
            "<uri-entry>$dedicated</uri-entry></entry></EmergencyAlert></MCPTT-group-call></Common></mcptt-user-profile>")
        assertNull(alerts.alertTarget(group))
        lab.client.profile = profile("DedicatedGroup")
        assertEquals(dedicated, alerts.alertTarget(group))
        lab.client.profile = profile("UseCurrentlySelectedGroup")
        assertNull(alerts.alertTarget(group))
        assertEquals(dedicated, alerts.alertTarget(null))
        val here = org.openmcx.client.mcvideo.EmergencyLocation(48.0, 2.0)
        assertTrue(runCatching { alerts.send(preconf, true, here) }.exceptionOrNull()!!.message!!.contains("not allowed"))
        assertTrue("nothing sent", messages(lab).isEmpty())
        val configured = "<?xml version=\"1.0\"?><location-info xmlns=\"urn:3gpp:ns:mcpttLocationInfo:1.0\"><Report ReportType=\"Emergency\">" +
            "<CurrentLocation/></Report></location-info>"
        alerts.emergencyReport = { configured }
        alerts.send(group, true, here)
        assertEquals(configured, part(messages(lab).single(), "application/vnd.3gpp.mcptt-location-info+xml"))
        lab.client.stop()
    }

    /**
     * §11.1.1.2.1.1 (480 "175") 1) to 4): after the 480 and no forwarding request within the wait, the forwarding private
     * call response "fail" goes to the user called (resource list), <response-type> "forward-private-call-response". A
     * forwarding request in time ends the wait; its call to a functional alias carries <called-functional-alias-URI> set
     * to the <forwarding-target-orig-id> (14C) e) ii) F)).
     */
    @Test
    fun forwardedWithoutAndWithARequest() = runBlocking {
        val toCarol = { r: SipRequest -> r.method == "INVITE" && carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "") }
        val lab = start(status = { r -> if (toCarol(r)) 480 else null },
            headers = { r -> if (toCarol(r)) listOf("Warning" to "399 mcx \"175 call is forwarded\"") else emptyList() },
            answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        lab.service.services.forwardingWaitMs = 300
        fun fails() = messages(lab).filter { info(it).service["forwarding-call-outcome"] == "fail" }
        assertTrue(runCatching { lab.service.privateCall(carol, Commencement.AUTOMATIC) }.isFailure)
        waitFor("the fail response") { fails().isNotEmpty() }
        val fail = fails().single()
        assertEquals("forward-private-call-response", info(fail).service["response-type"])
        assertEquals(listOf(carol), ResourceLists.parse(part(fail, ResourceLists.CONTENT_TYPE)!!))
        // Again, with the forwarding request in time: to the functional alias "dispatch".
        val dispatch = "sip:dispatch@mcx.test"
        assertTrue(runCatching { lab.service.privateCall(carol, Commencement.AUTOMATIC) }.isFailure)
        fromServer(lab, McpttInfo(callingUserId = carol, requestType = PrivateServiceRules.FORWARD, service = mapOf(
            "forwarding-reason" to "immediate", "forwarded-by-mcptt-id" to carol, "forwarding-target-id" to bob,
            "forwarding-target-orig-id" to dispatch, "forwarding-target-is-functional-alias" to "true")))
        waitFor("reported") { messages(lab).any { info(it).service["forwarding-call-outcome"] == "success" } }
        Thread.sleep(600)
        assertEquals(1, fails().size)
        val invite = lab.core.requests.last { it.method == "INVITE" }
        assertEquals(dispatch, info(invite).calledFunctionalAlias)
        lab.service.hangup()
        lab.client.stop()
    }

    // The remote change of a user's selected group (§10.1.4).

    private val other = "sip:logistics@mcx.test"

    private fun profile(remoteSelection: List<String>) = org.openmcx.client.documents.UserProfile(mcpttId = alice, clientId = null,
        groups = listOf(group, other), actions = emptySet(), privateCallTargets = emptyList(), remoteSelectionTargets = remoteSelection)

    /**
     * A core that affiliates alice to the groups of each PUBLISH that are among [grantable] (§9.2.1.2), and notifies
     * her affiliation status (§9.2.1.3) on her latest presence subscription after each SUBSCRIBE and PUBLISH.
     */
    private fun selectionCore(grantable: Set<String>): (SipRequest, FakeSipCore) -> Unit {
        val affiliated = java.util.concurrent.ConcurrentHashMap.newKeySet<String>()
        return { r, core ->
            val presence = r.headers["Event"]?.substringBefore(';')?.trim() == "presence"
            if (presence && (r.method == "SUBSCRIBE" && r.headers["Expires"] != "0" || r.method == "PUBLISH")) {
                if (r.method == "PUBLISH") { affiliated.clear(); affiliated += grantable.filter { it in String(r.body) } }
                val subscribe = core.requests.last { it.method == "SUBSCRIBE" && it.headers["Event"]?.startsWith("presence") == true && it.headers["Expires"] != "0" }
                val status = affiliated.joinToString("") { "<mcpttPI10:affiliation group=\"$it\" status=\"affiliated\"/>" }
                core.notify(subscribe, "presence", "active;expires=3600", Affiliation.CONTENT_TYPE, """<?xml version="1.0"?><presence
                    xmlns="${Affiliation.PIDF}" xmlns:mcpttPI10="urn:3gpp:ns:mcpttPresInfo:1.0" entity="$alice"><tuple id="urn:uuid:1"><status>$status</status></tuple></presence>""")
            }
        }
    }

    private fun selectionResponses(lab: Lab) = messages(lab).filter { info(it).service["response-type"] == PrivateServiceRules.GROUP_SELECTION_RESPONSE }

    /**
     * §10.1.4.2.1: the request goes to the PSI with the MCPTT ICSI (2) a), b)), <mcptt-request-uri> the group and
     * <request-type> "group-selection-change-request" (2) d)) and the targeted user in the resource list (2) e)); the
     * target's response gives the outcome (1)), told to the user (2)).
     */
    @Test
    fun groupSelectionRequested() = runBlocking {
        val lab = start()
        lab.client.profile = profile(listOf(bob))
        val result = lab.service.services.changeSelectedGroup(bob, group)
        assertEquals(200, result.status)
        val request = messages(lab).single()
        assertEquals(psi, request.uri)
        assertEquals("urn:urn-7:3gpp-service.ims.icsi.mcptt", request.headers["P-Preferred-Service"])
        assertTrue(request.headers.all("Accept-Contact").any { "g.3gpp.icsi-ref" in it && "require" in it && "explicit" in it })
        val sent = info(request)
        assertEquals(PrivateServiceRules.GROUP_SELECTION, sent.requestType)
        assertEquals(group, sent.requestUri)
        assertEquals(listOf(bob), ResourceLists.parse(part(request, ResourceLists.CONTENT_TYPE)!!))
        val outcomes = CopyOnWriteArrayList<org.openmcx.client.mcptt.ServiceRecord>()
        lab.service.services.listener = { outcomes += it }
        fromServer(lab, McpttInfo(callingUserId = bob, callingGroupId = group, service = mapOf(
            "response-type" to PrivateServiceRules.GROUP_SELECTION_RESPONSE, "selected-group-change-outcome" to "success")))
        waitFor("the outcome") { lab.service.services.state.value.outcomes.isNotEmpty() }
        val outcome = lab.service.services.state.value.outcomes.last()
        assertEquals(PrivateServiceRules.GROUP_SELECTION_RESPONSE, outcome.type)
        assertEquals(bob, outcome.peer)
        assertEquals(group, outcome.target)
        assertEquals("success", outcome.outcome)
        waitFor("told") { outcomes.any { it.outcome == "success" } }
        lab.client.stop()
    }

    /**
     * §10.1.4.2.1 step 1: a user missing from <RemoteGroupSelectionURIList> (or no list) is not authorised, step 1A: a
     * group with <preconfigured-group-use-only> "true" is not allowed; nothing is sent. A 4xx to the MESSAGE is the
     * failure of the request.
     */
    @Test
    fun groupSelectionRefused() = runBlocking {
        val lab = start(status = { r -> if (r.method == "MESSAGE") 403 else null }, http = GroupGms(other, useOnly = true),
            headers = { r -> if (r.method == "MESSAGE") listOf("Warning" to "399 mcx \"155 user not authorised to change user's selected group\"") else emptyList() })
        lab.client.profile = profile(emptyList())
        assertTrue(runCatching { lab.service.services.changeSelectedGroup(bob, group) }.exceptionOrNull() is CallError)
        lab.client.profile = profile(listOf(carol))
        assertTrue(runCatching { lab.service.services.changeSelectedGroup(bob, group) }.exceptionOrNull() is CallError)
        lab.client.profile = profile(listOf(bob))
        assertTrue(runCatching { lab.service.services.changeSelectedGroup(bob, other) }.exceptionOrNull() is CallError)
        assertTrue(messages(lab).isEmpty())
        val refused = runCatching { lab.service.services.changeSelectedGroup(bob, group) }.exceptionOrNull()
        assertEquals(403, (refused as CallError).status)
        assertTrue(refused.message!!.contains("155"))
        lab.client.stop()
    }

    /**
     * §10.1.4.2.2 without <affiliation-required>: 2) the group in <mcptt-calling-group-id> becomes the selected one at
     * once (no PUBLISH); 3) the response to the requester (its MCPTT ID in the resource list) with the group in
     * <mcptt-request-uri> and the outcome "success"; 4) the user is told.
     */
    @Test
    fun groupSelectionChanged() = runBlocking {
        val lab = start(groups = listOf(group), afterOk = selectionCore(setOf(group)))
        waitFor("affiliated") { lab.client.status.value.mcptt.affiliations[group] == "affiliated" }
        lab.service.services.select(other)
        val publishes = lab.core.requests.count { it.method == "PUBLISH" }
        val told = CopyOnWriteArrayList<org.openmcx.client.mcptt.ServiceRecord>()
        lab.service.services.listener = { told += it }
        fromServer(lab, McpttInfo(callingUserId = bob, callingGroupId = group, requestType = PrivateServiceRules.GROUP_SELECTION))
        waitFor("the response") { selectionResponses(lab).isNotEmpty() }
        val response = selectionResponses(lab).single()
        assertEquals(psi, response.uri)
        assertEquals("urn:urn-7:3gpp-service.ims.icsi.mcptt", response.headers["P-Preferred-Service"])
        assertEquals(group, info(response).requestUri)
        assertEquals("success", info(response).service["selected-group-change-outcome"])
        assertEquals(listOf(bob), ResourceLists.parse(part(response, ResourceLists.CONTENT_TYPE)!!))
        assertEquals(group, lab.service.services.state.value.selectedGroup)
        assertEquals(publishes, lab.core.requests.count { it.method == "PUBLISH" })
        assertEquals("success", told.single().outcome)
        assertEquals(PrivateServiceRules.GROUP_SELECTION, told.single().type)
        lab.client.stop()
    }

    /**
     * §10.1.4.2.2 1) with <affiliation-required> "true": a) the PUBLISH names the group, c) the NOTIFY says the user is
     * affiliated, 2) the group is selected and 3) the response says "success". b) With no affiliation status
     * subscription in force (the server ended it), the client subscribes first.
     */
    @Test
    fun groupSelectionAffiliatesFirst() = runBlocking {
        val lab = start(groups = listOf(group), afterOk = selectionCore(setOf(group, other)))
        waitFor("affiliated") { lab.client.status.value.mcptt.affiliations[group] == "affiliated" }
        val subscribe = lab.core.requests.first { it.method == "SUBSCRIBE" && it.headers["Event"]?.startsWith("presence") == true }
        lab.core.notify(subscribe, "presence", "terminated;reason=noresource", null, null)
        Thread.sleep(300)
        val subscribes = lab.core.requests.count { it.method == "SUBSCRIBE" && it.headers["Event"]?.startsWith("presence") == true }
        fromServer(lab, McpttInfo(callingUserId = bob, callingGroupId = other, requestType = PrivateServiceRules.GROUP_SELECTION,
            service = mapOf("affiliation-required" to "true")))
        waitFor("the response", 20) { selectionResponses(lab).isNotEmpty() }
        assertEquals(subscribes + 1, lab.core.requests.count { it.method == "SUBSCRIBE" && it.headers["Event"]?.startsWith("presence") == true })
        val subscribed = lab.core.requests.indexOfLast { it.method == "SUBSCRIBE" && it.headers["Event"]?.startsWith("presence") == true }
        val published = lab.core.requests.indexOfLast { it.method == "PUBLISH" }
        assertTrue("subscribed before the PUBLISH", subscribed < published)
        assertTrue(other in String(lab.core.requests[published].body))
        assertEquals("affiliated", lab.client.status.value.mcptt.affiliations[other])
        assertEquals("success", info(selectionResponses(lab).single()).service["selected-group-change-outcome"])
        assertEquals(other, lab.service.services.state.value.selectedGroup)
        lab.client.stop()
    }

    /**
     * §10.1.4.2.2 3) e) ii) C) I): the affiliation asked for fails (no NOTIFY says the user is affiliated): the selected
     * group stays, the response says "fail", and the group is not asked for again in later PUBLISHes.
     */
    @Test
    fun groupSelectionFailsWithoutAffiliation() = runBlocking {
        val lab = start(groups = listOf(group), afterOk = selectionCore(setOf(group)))
        waitFor("affiliated") { lab.client.status.value.mcptt.affiliations[group] == "affiliated" }
        fromServer(lab, McpttInfo(callingUserId = bob, callingGroupId = other, requestType = PrivateServiceRules.GROUP_SELECTION,
            service = mapOf("affiliation-required" to "true")))
        waitFor("the response", 30) { selectionResponses(lab).isNotEmpty() }
        assertEquals("fail", info(selectionResponses(lab).single()).service["selected-group-change-outcome"])
        assertEquals(other, info(selectionResponses(lab).single()).requestUri)
        assertEquals(group, lab.service.services.state.value.selectedGroup)
        assertFalse(other in lab.client.wantedGroups(org.openmcx.client.body.McService.MCPTT))
        lab.client.stop()
    }

    /**
     * TS 24.379 annex G.5 with §12.1.1.1 and §12.1.1.2: the alert's MESSAGE sets the MCPTT emergency state and "MEA 2"
     * (not up yet), its 2xx "MEA 3"; a refused cancellation (4xx without <alert-ind>, §12.1.1.2 2)) leaves "MEA 3" and
     * the emergency state set; an accepted one "MEA 1" (the 2xx, as before; the receipt confirms it), the state clear.
     */
    @Test
    fun alertStatesFollowTheAnswers() = runBlocking {
        var refuse = false
        val lab = start(status = { r -> if (refuse && r.method == "MESSAGE") 403 else null })
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers.add(0, alerts)
        val where = org.openmcx.client.mcvideo.EmergencyLocation(48.05, 2.05)
        alerts.send(group, true, where)
        assertEquals(Mea.INITIATED, alerts.groupStore.of(group).mea)
        assertEquals(setOf(group), alerts.alerting.value)
        assertTrue(alerts.inEmergencyState())
        refuse = true
        assertTrue(runCatching { alerts.send(group, false, null) }.isFailure)
        assertEquals(Mea.INITIATED, alerts.groupStore.of(group).mea)
        assertTrue(alerts.inEmergencyState())
        refuse = false
        alerts.send(group, false, null)
        assertEquals(Mea.NO_ALERT, alerts.groupStore.of(group).mea)
        assertTrue(alerts.alerting.value.isEmpty())
        assertFalse(alerts.inEmergencyState())
        lab.client.stop()
    }

    /**
     * §12.1.1.1 (4xx to 6xx): a refused alert is "MEA 1: no-alert", but NOTE 3 leaves the MCPTT emergency state set (the
     * user is best placed to judge it), so an emergency alert area notice raises no alert after it (§12.1.1.6 1)a)ii)).
     */
    @Test
    fun refusedAlertLeavesTheEmergencyState() = runBlocking {
        val lab = start(status = { r -> if (r.method == "MESSAGE") 403 else null })
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers.add(0, alerts)
        assertTrue(runCatching { alerts.send(group, true, org.openmcx.client.mcvideo.EmergencyLocation(48.05, 2.05)) }.isFailure)
        assertEquals(Mea.NO_ALERT, alerts.groupStore.of(group).mea)
        assertTrue(alerts.alerting.value.isEmpty())
        assertTrue(alerts.inEmergencyState())
        lab.client.stop()
    }

    /**
     * TS 24.379 §10.1.6.2.1: the in-progress imminent peril state of a group with no call ongoing cancelled by MESSAGE:
     * 1) without <allow-cancel-imminent-peril> nothing is sent; 2), 3) the MCPTT ICSI, 5) the group, <imminentperil-ind>
     * "false" and the client ID, 6) to the PSI, 7) "MIG 3"; a 4xx "MIG 2: in-progress", the 2xx "MIG 1".
     */
    @Test
    fun imminentStateCancelledOutOfCall() = runBlocking {
        var refuse = true
        val lab = start(status = { r -> if (refuse && r.method == "MESSAGE") 403 else null })
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers.add(0, alerts)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = bob, imminentPeril = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("in progress") { alerts.groupStates.value[group]?.imminentPeril == true }
        lab.client.profile = org.openmcx.client.documents.UserProfile(mcpttId = alice, clientId = null, groups = listOf(group),
            actions = setOf("allow-activate-emergency-alert"), privateCallTargets = emptyList())
        val unauthorised = runCatching { alerts.cancelGroupImminent(group) }.exceptionOrNull()
        assertTrue("$unauthorised", unauthorised is org.openmcx.client.alert.AlertError && "not authorised" in unauthorised.message!!)
        assertTrue(messages(lab).isEmpty())
        lab.client.profile = null
        assertTrue(runCatching { alerts.cancelGroupImminent(group) }.isFailure)
        assertEquals(Mig.IN_PROGRESS, alerts.groupStore.of(group).mig)
        val request = messages(lab).single()
        assertEquals(psi, request.uri)
        assertEquals("urn:urn-7:3gpp-service.ims.icsi.mcptt", request.headers["P-Preferred-Service"])
        assertTrue(request.headers.all("Accept-Contact").any { "g.3gpp.icsi-ref" in it && "require" in it && "explicit" in it })
        val sent = info(request)
        assertEquals(group, sent.requestUri)
        assertEquals(false, sent.imminentPeril)
        assertEquals("urn:uuid:1", sent.clientId)
        refuse = false
        alerts.cancelGroupImminent(group)
        assertEquals(Mig.NO_IMMINENT_PERIL, alerts.groupStore.of(group).mig)
        assertNull(alerts.groupStates.value[group])
        lab.client.stop()
    }

    // The in-progress emergency group state cancelled with no call ongoing (§12.1.1.5).

    /** An affiliated client with its own alert up on [group] ("MEA 3", as the server reports it) and bob's emergency on it. */
    private fun emergencyLab(): Pair<Lab, EmergencyAlerts> {
        val lab = start(groups = listOf(group), afterOk = affiliationCore { true })
        waitFor("affiliated") { lab.client.status.value.mcptt.affiliations[group] == "affiliated" }
        val alerts = EmergencyAlerts(lab.client, LocationService.MCPTT, psi, alice)
        lab.client.handlers.add(0, alerts)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = alice, alert = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(callingGroupId = group, callingUserId = bob, emergency = true).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
        waitFor("alert and emergency") { alerts.alerting.value == setOf(group) && alerts.groupStates.value[group]?.emergency == true }
        return lab to alerts
    }

    /** The controlling function's receipt (§12.1.3.3 2) g) to k)): to this user, naming the client of the request. */
    private fun stateCancelReceipt(lab: Lab, alert: Boolean?, clientId: String = "urn:uuid:1") {
        lab.core.message(McpttInfo.CONTENT_TYPE, McpttInfo(requestUri = alice, emergency = false, emergencyReceived = true, alert = alert,
            clientId = clientId).encode(), from = psi)
        assertEquals(200, lab.core.answer().status)
    }

    /**
     * §12.1.1.5 with the own alert: 2), 3) the MCPTT ICSI, 5) <mcptt-request-uri> the group and <emergency-ind>
     * "false", 6) <alert-ind> "false", 7) to the PSI, one body; 8) "MEA 4". The receipt (<emergency-ind-rcvd> "true",
     * this client's ID, in <anyExt>) with <emergency-ind> "false" sets "MEG 1" (1)), and with <alert-ind> "false"
     * "MEA 1" (3)).
     */
    @Test
    fun emergencyStateCancelledOutOfCall() = runBlocking {
        val (lab, alerts) = emergencyLab()
        alerts.cancelGroupEmergency(group, withAlert = true)
        val request = messages(lab).single()
        assertEquals(psi, request.uri)
        assertEquals(McpttInfo.CONTENT_TYPE, request.contentType?.substringBefore(';')?.trim())
        assertEquals("urn:urn-7:3gpp-service.ims.icsi.mcptt", request.headers["P-Preferred-Service"])
        assertTrue(request.headers.all("Accept-Contact").any { "g.3gpp.icsi-ref" in it && "require" in it && "explicit" in it })
        val sent = info(request)
        assertEquals(group, sent.requestUri)
        assertEquals(false, sent.emergency)
        assertEquals(false, sent.alert)
        assertEquals("urn:uuid:1", sent.clientId)
        assertEquals(setOf(group), alerts.alertCancelPending())
        assertEquals(setOf(group), alerts.alerting.value)
        val receipt = McpttInfo(requestUri = alice, emergency = false, emergencyReceived = true, alert = false, clientId = "urn:uuid:1")
        assertTrue(Regex("<anyExt>.*<emergency-ind-rcvd[^>]*><mcpttBoolean>true</mcpttBoolean>", RegexOption.DOT_MATCHES_ALL).containsMatchIn(receipt.encode()))
        assertEquals(true, McpttInfo.parse(receipt.encode()).emergencyReceived)
        stateCancelReceipt(lab, alert = false)
        waitFor("MEA 1") { alerts.alerting.value.isEmpty() }
        assertNull(alerts.groupStates.value[group])
        assertTrue(alerts.alertCancelPending().isEmpty())
        lab.client.stop()
    }

    /**
     * §12.1.1.5 2): the receipt says <alert-ind> "true" (the user may not cancel the alert, NOTE 2): "MEA 3", the alert
     * stays; the group's emergency state is cancelled all the same (1)).
     */
    @Test
    fun emergencyStateCancelKeepsRefusedAlert() = runBlocking {
        val (lab, alerts) = emergencyLab()
        alerts.cancelGroupEmergency(group, withAlert = true)
        stateCancelReceipt(lab, alert = true)
        waitFor("MEG 1") { alerts.groupStates.value[group] == null }
        assertTrue(alerts.alertCancelPending().isEmpty())
        assertEquals(setOf(group), alerts.alerting.value)
        lab.client.stop()
    }

    /**
     * §12.1.1.5 1): a user not affiliated to the group is not authorised (§6.2.8.1.7, as the Linux client): nothing is
     * sent. 6): without an own alert up ("MEA 1") or the right to cancel it (§6.2.8.1.6), the emergency state alone is
     * cancelled (no <alert-ind>). A receipt naming another client of the user changes nothing here; a 4xx leaves the
     * state as it was.
     */
    @Test
    fun emergencyStateCancelWithoutAlert() = runBlocking {
        val (lab, alerts) = emergencyLab()
        val refused = runCatching { alerts.cancelGroupEmergency("sip:south@mcx.test") }.exceptionOrNull()
        assertTrue("$refused", refused is org.openmcx.client.alert.AlertError && "not authorised" in refused.message!!)
        assertTrue(messages(lab).isEmpty())
        lab.client.profile = org.openmcx.client.documents.UserProfile(mcpttId = alice, clientId = null, groups = listOf(group),
            actions = setOf("allow-activate-emergency-alert"), privateCallTargets = emptyList())
        alerts.cancelGroupEmergency(group, withAlert = true)
        val sent = info(messages(lab).single())
        assertEquals(false, sent.emergency)
        assertNull("no <alert-ind> without the right to cancel the alert", sent.alert)
        assertTrue(alerts.alertCancelPending().isEmpty())
        stateCancelReceipt(lab, alert = null, clientId = "urn:uuid:other")
        Thread.sleep(300)
        assertEquals(true, alerts.groupStates.value[group]?.emergency)
        stateCancelReceipt(lab, alert = null)
        waitFor("MEG 1") { alerts.groupStates.value[group] == null }
        assertEquals(setOf(group), alerts.alerting.value)
        lab.client.stop()
    }

    // The announced transfer (§11.1.8.2.3, §11.1.8.2.2, §11.1.1.2.1.3 5A)).

    /** Annex F.1.3 ad) and RFC 3891 §6.1: the <replaces-header-value> forms and the Replaces header field made of them. */
    @Test
    fun replacesHeaderValueForms() {
        assertEquals("c1@x;f1;t1", PrivateServiceRules.replacesHeaderValue("c1@x", "f1", "t1"))
        assertEquals("c1@x;to-tag=t1;from-tag=f1", PrivateServiceRules.replacesHeader("c1@x;f1;t1"))
        assertEquals("c1@x;to-tag=t1;from-tag=f1", PrivateServiceRules.replacesHeader("c1@x;from-tag=f1;to-tag=t1"))
        assertNull(PrivateServiceRules.replacesHeader("c1@x;f1"))
        assertNull(PrivateServiceRules.replacesHeader("c1@x;to-tag=t1"))
    }

    /** The final answer of the client to the core's request [method] with [callId] (provisional ones skipped). */
    private fun finalAnswer(lab: Lab, callId: String, method: String = "INVITE"): org.openmcx.client.sip.SipResponse {
        while (true) {
            val r = lab.core.answer()
            if (r.callId == callId && r.status >= 200 && r.headers["CSeq"]!!.endsWith(method)) return r
        }
    }

    private fun answerInfo(response: org.openmcx.client.sip.SipResponse) =
        Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { McpttInfo.parse(it.text) }

    /**
     * Target side: §6.2.3.1.1 7a) an INVITE with <transfer-announced-ind> is answered with <replaces-header-value>
     * naming its dialog (Call-ID, the caller's from-tag, this client's to-tag), and §11.1.1.2.1.3 5A) a re-INVITE with
     * <transfer-announced-ind> "true" the same; an INVITE without it carries none.
     */
    @Test
    fun announcedTransferTargetNamesDialog() = runBlocking {
        val lab = start()
        invite(lab, "at1", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob,
            service = mapOf("transfer-announced-ind" to "true")), listOf("Answer-Mode" to "Auto"))
        val ok = finalAnswer(lab, "at1")
        assertEquals(200, ok.status)
        val toTag = ok.to.tag!!
        assertEquals("at1;srv;$toTag", answerInfo(ok)?.service?.get("replaces-header-value"))
        assertNotNull("the SDP answer", Multipart.parse(ok.contentType, ok.body).firstOrNull { it.mediaType == "application/sdp" })
        waitFor("established") { lab.service.active?.state == "established" }
        val offer = McpttSdp.offer(LocalMedia("127.0.0.1", 4002, 5002, 777))
        fromCore(lab.core, "INVITE", "at1", Multipart.encode(listOf(Part("application/sdp", offer.toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(sessionType = "private", callingUserId = bob, service = mapOf("transfer-announced-ind" to "true")).encode().toByteArray()))),
            toTag = toTag)
        val reOk = finalAnswer(lab, "at1")
        assertEquals(200, reOk.status)
        assertEquals("at1;srv;$toTag", answerInfo(reOk)?.service?.get("replaces-header-value"))
        lab.service.hangup()
        invite(lab, "at2", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob), listOf("Answer-Mode" to "Auto"))
        val plain = finalAnswer(lab, "at2")
        assertNull(answerInfo(plain)?.service?.get("replaces-header-value"))
        lab.service.hangup()
        lab.client.stop()
    }

    /**
     * Target side, RFC 3891 §3 (§11.1.8.2.2): the transferred user's call whose Replaces names this user's established
     * call is accepted at once (no ringing, even with manual commencement asked) and the replaced call ends (BYE).
     */
    @Test
    fun announcedTransferReplacesTheCall() = runBlocking {
        val lab = start()
        invite(lab, "rp1", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob), listOf("Answer-Mode" to "Auto"))
        val toTag = finalAnswer(lab, "rp1").to.tag!!
        waitFor("established") { lab.service.active?.state == "established" }
        val replaced = lab.service.active!!
        invite(lab, "rp2", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = carol, service = mapOf("call-transfer-ind" to "true")),
            listOf("Answer-Mode" to "Manual", "Replaces" to "rp1;to-tag=$toTag;from-tag=srv"))
        assertEquals(200, finalAnswer(lab, "rp2").status)
        waitFor("replaced call ended") { replaced.state == "released" }
        assertTrue(lab.core.requests.any { it.method == "BYE" && it.callId == "rp1" })
        assertEquals(carol, lab.service.active?.peer)
        lab.service.hangup()
        lab.client.stop()
    }

    /**
     * Transferred side, §11.1.8.2.2 3) with §11.1.1.2.1.1 14) b1): a transfer request with <replaces-header-value>
     * ("Call-ID;from-tag;to-tag") has the call to the target carry the Replaces header field (RFC 3891, the to-tag the
     * target's); the outcome is reported.
     */
    @Test
    fun announcedTransferPlacedWithReplaces() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = carol)) })
        invite(lab, "tr9", McpttInfo(sessionType = "private", requestUri = alice, callingUserId = bob), listOf("Answer-Mode" to "Auto"))
        assertEquals(200, finalAnswer(lab, "tr9").status)
        waitFor("established") { lab.service.active?.state == "established" }
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol, requestType = PrivateServiceRules.TRANSFER,
            service = mapOf("replaces-header-value" to "dlg9@srv;ctag;ttag")))
        waitFor("reported") { messages(lab).any { info(it).service["response-type"] == "transfer-private-call-response" } }
        val invite = lab.core.requests.last { it.method == "INVITE" && it.to.tag == null }
        assertEquals("dlg9@srv;to-tag=ttag;from-tag=ctag", invite.headers["Replaces"])
        assertEquals("true", info(invite).service["call-transfer-ind"])
        assertEquals("success", info(messages(lab).last()).service["transfer-call-outcome"])
        lab.service.hangup()
        lab.client.stop()
    }

    /**
     * Requesting side, §11.1.8.2.3: 1) the call with bob is put on hold (a re-INVITE offering "sendonly", RFC 5359
     * §2.1); 2) a) carol is called with <transfer-announced-ind>, b) her 200 (OK)'s <replaces-header-value> goes in the
     * transfer request (§11.1.8.2.1 3) d) ii) C)) to bob; on its success both calls end (§11.1.8.2.1 2), 2) a)).
     */
    @Test
    fun announcedTransferRequested() = runBlocking {
        val toCarol = { r: SipRequest -> r.method == "INVITE" && r.to.tag == null && carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "") }
        val lab = start(answer = { r -> if (toCarol(r)) ok(r, McpttInfo(sessionType = "private", requestUri = carol,
                service = mapOf("replaces-header-value" to "cdlg;atag;ctag"))) else ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        val call = lab.service.privateCall(bob)
        val announcing = lab.service.services.announceTransfer(carol)
        val hold = lab.core.requests.first { it.method == "INVITE" && it.to.tag != null && it.callId == call.dialog!!.callId }
        assertEquals("sendonly", McpttSdp.remote(part(hold, "application/sdp")!!).direction)
        assertTrue(call.held)
        val toTarget = lab.core.requests.single(toCarol)
        assertEquals("true", info(toTarget).service["transfer-announced-ind"])
        assertEquals("cdlg;atag;ctag", announcing.transferReplaces)
        assertEquals("announcing", lab.service.services.state.value.announced?.state)
        lab.service.services.completeTransfer()
        val request = messages(lab).last()
        assertEquals(PrivateServiceRules.TRANSFER, info(request).requestType)
        assertEquals(carol, info(request).calledPartyId)
        assertEquals(false, info(request).callToFunctionalAlias)
        assertEquals("cdlg;atag;ctag", info(request).service["replaces-header-value"])
        assertEquals(listOf(bob), ResourceLists.parse(part(request, ResourceLists.CONTENT_TYPE)!!))
        fromServer(lab, McpttInfo(callingUserId = bob, calledPartyId = carol,
            service = mapOf("response-type" to "transfer-private-call-response", "transfer-call-outcome" to "success")))
        waitFor("both calls ended") { call.state == "released" && announcing.state == "released" }
        assertNull(lab.service.services.state.value.announced)
        lab.client.stop()
    }

    /** §11.1.8.2.3 2) e): the announced transfer abandoned: the call with the target ends, the held call is resumed. */
    @Test
    fun announcedTransferCancelled() = runBlocking {
        val lab = start(answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) })
        val call = lab.service.privateCall(bob)
        val announcing = lab.service.services.announceTransfer(carol)
        lab.service.services.cancelTransfer()
        waitFor("target call ended") { announcing.state == "released" }
        assertFalse(call.held)
        val resume = lab.core.requests.last { it.method == "INVITE" && it.callId == call.dialog!!.callId }
        assertEquals("sendrecv", McpttSdp.remote(part(resume, "application/sdp")!!).direction)
        assertTrue(messages(lab).isEmpty())
        lab.service.hangup(call)
        lab.client.stop()
    }

    /**
     * Requesting side, §11.1.8.2.3 3): an announced transfer to a user this client already has a call with. During the
     * announced transfer of bob to carol (bob held, the call with carol established), the user transfers carol to bob
     * instead: 1) the call with carol is put on hold; 3) a), b) the call with bob is re-INVITEd with
     * <transfer-announced-ind> "true" and its media as established ("sendonly": still held); c) the
     * <replaces-header-value> of its 200 (OK) goes in the transfer request to carol; on its success both calls end.
     */
    @Test
    fun announcedTransferToATargetAlreadyInACall() = runBlocking {
        val announcing = { r: SipRequest -> r.method == "INVITE" && r.to.tag != null &&
            runCatching { info(r).service["transfer-announced-ind"] }.getOrNull() == "true" }
        val toCarol = { r: SipRequest -> r.method == "INVITE" && r.to.tag == null && carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "") }
        val lab = start(answer = { r -> when {
            announcing(r) -> ok(r, McpttInfo(service = mapOf("replaces-header-value" to "bdlg;atag;btag")))
            toCarol(r) -> ok(r, McpttInfo(sessionType = "private", requestUri = carol))
            else -> ok(r, McpttInfo(sessionType = "private", requestUri = bob)) } })
        val withBob = lab.service.privateCall(bob)
        val withCarol = lab.service.services.announceTransfer(carol)
        assertTrue(withBob.held)
        assertFalse(lab.service.services.state.value.announced!!.existing)
        val target = lab.service.services.announceTransfer(bob)
        assertTrue(target === withBob)
        assertTrue(withCarol.held)
        val hold = lab.core.requests.last { it.method == "INVITE" && it.callId == withCarol.dialog!!.callId }
        assertEquals("sendonly", McpttSdp.remote(part(hold, "application/sdp")!!).direction)
        val reinvite = lab.core.requests.single(announcing)
        assertEquals(withBob.dialog!!.callId, reinvite.callId)
        assertEquals("sendonly", McpttSdp.remote(part(reinvite, "application/sdp")!!).direction)
        assertEquals("private", info(reinvite).sessionType)
        val announced = lab.service.services.state.value.announced!!
        assertEquals(carol, announced.transferred)
        assertEquals(bob, announced.target)
        assertEquals("bdlg;atag;btag", announced.replaces)
        assertTrue(announced.existing)
        assertEquals("announcing", announced.state)
        lab.service.services.completeTransfer()
        val request = messages(lab).last()
        assertEquals(PrivateServiceRules.TRANSFER, info(request).requestType)
        assertEquals(bob, info(request).calledPartyId)
        assertEquals("bdlg;atag;btag", info(request).service["replaces-header-value"])
        assertEquals(listOf(carol), ResourceLists.parse(part(request, ResourceLists.CONTENT_TYPE)!!))
        fromServer(lab, McpttInfo(callingUserId = carol, calledPartyId = bob,
            service = mapOf("response-type" to "transfer-private-call-response", "transfer-call-outcome" to "success")))
        waitFor("both calls ended") { withBob.state == "released" && withCarol.state == "released" }
        assertNull(lab.service.services.state.value.announced)
        lab.client.stop()
    }

    /**
     * §11.1.8.2.3 3) d): the re-INVITE to the target already in a call answered without <replaces-header-value> (here
     * the OpenMCX server's 488, which answers in-call re-INVITEs itself): the failure is indicated and the rest skipped;
     * the call put on hold in 1) is resumed, and the announced transfer in progress before stays as it was.
     */
    @Test
    fun announcedTransferToATargetAlreadyInACallWithoutTheDialog() = runBlocking {
        val announcing = { r: SipRequest -> r.method == "INVITE" && r.to.tag != null &&
            runCatching { info(r).service["transfer-announced-ind"] }.getOrNull() == "true" }
        val toCarol = { r: SipRequest -> r.method == "INVITE" && r.to.tag == null && carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "") }
        val lab = start(status = { r -> if (announcing(r)) 488 else null },
            answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = if (toCarol(r)) carol else bob)) })
        val withBob = lab.service.privateCall(bob)
        val withCarol = lab.service.services.announceTransfer(carol)
        val failed = runCatching { lab.service.services.announceTransfer(bob) }.exceptionOrNull()
        assertTrue(failed is CallError)
        assertTrue(lab.core.requests.any(announcing))
        assertFalse(withCarol.held)
        val resume = lab.core.requests.last { it.method == "INVITE" && it.callId == withCarol.dialog!!.callId }
        assertEquals("sendrecv", McpttSdp.remote(part(resume, "application/sdp")!!).direction)
        val announced = lab.service.services.state.value.announced!!
        assertEquals(bob, announced.transferred)
        assertEquals(carol, announced.target)
        assertFalse(announced.existing)
        assertTrue(messages(lab).isEmpty())
        lab.service.services.cancelTransfer()
        waitFor("target call ended") { withCarol.state == "released" }
        assertFalse(withBob.held)
        lab.service.hangup(withBob)
        lab.client.stop()
    }

    /** RFC 3261 §14.1 for the hold of §11.1.8.2.3 1): a 491 (crossing re-INVITEs) is retried after 2.1 to 4 s (this client owns the Call-ID). */
    @Test
    fun holdRetriedAfter491() = runBlocking {
        val refused = java.util.concurrent.atomic.AtomicInteger()
        val lab = start(status = { r -> if (r.method == "INVITE" && r.to.tag != null && refused.getAndIncrement() == 0) 491 else null },
            answer = { r -> ok(r, McpttInfo(sessionType = "private", requestUri = if (carol in (part(r, ResourceLists.CONTENT_TYPE) ?: "")) carol else bob)) })
        val call = lab.service.privateCall(bob)
        val started = System.currentTimeMillis()
        lab.service.services.announceTransfer(carol)
        assertTrue(call.held)
        val holds = lab.core.requests.filter { it.method == "INVITE" && it.callId == call.dialog!!.callId && it.to.tag != null }
        assertEquals(2, holds.size)
        assertTrue(System.currentTimeMillis() - started >= 2_100)
        lab.service.services.cancelTransfer()
        lab.service.hangup(call)
        lab.client.stop()
    }
}
