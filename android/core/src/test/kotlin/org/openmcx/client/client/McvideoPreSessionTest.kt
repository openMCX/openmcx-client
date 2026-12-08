//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.McvideoLab.Companion.BOB
import org.openmcx.client.client.McvideoLab.Companion.CAROL
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.Meag
import org.openmcx.client.mcptt.Meagc
import org.openmcx.client.mcvideo.McvideoInfo
import org.openmcx.client.mcvideo.McvideoSdp
import org.openmcx.client.sip.SipRequest

/** The MCVideo pre-established session (TS 24.281 §8) and the calls over it, on the wire of a fake SIP core. */
class McvideoPreSessionTest {
    private val preUri = "sip:mcvideo@mcx.test;mcvideo-pre-established"
    private val sessionUri = "sip:session@127.0.0.1:5061;transport=tls"
    private val labs = mutableListOf<McvideoLab>()

    @After fun close() = labs.forEach { it.stop() }

    private fun lab(rights: Map<String, Boolean> = emptyMap(), provisioned: Boolean = true) =
        McvideoLab(rights, preEstablished = provisioned).also { labs += it }

    private suspend fun established(rights: Map<String, Boolean> = emptyMap()) = lab(rights).also { it.video.preSession.establish() }

    private fun invites(lab: McvideoLab) = lab.core.requests.filter { it.method == "INVITE" && it.uri == preUri }
    private fun sessionInvite(lab: McvideoLab): SipRequest = invites(lab).last()
    private fun sdp(text: String) = Part("application/sdp", text.toByteArray())

    /** §8.2.1: the INVITE to the PSI of the session set-up, an SDP offer only; the 2xx's Contact is the session's URI. */
    @Test
    fun establishedAndReleased() = runBlocking {
        val lab = established()
        val invite = sessionInvite(lab)
        assertEquals(preUri, invite.to.uri)
        assertEquals("application/sdp", invite.contentType)
        assertEquals("application/sdp", invite.headers["Accept"])
        assertEquals("1800", invite.headers["Session-Expires"])
        assertEquals(Icsi.MCVIDEO, invite.headers["P-Preferred-Service"])
        assertTrue(invite.headers.all("Accept-Contact").any { "+g.3gpp.mcvideo" in it })
        val offer = McvideoSdp.remote(String(invite.body))
        assertTrue(offer.transmissionControl)
        assertFalse(offer.implicitRequest)
        val status = lab.video.preSession.status.value!!
        assertEquals("established", status.state)
        assertEquals(sessionUri, status.uri)
        assertTrue(lab.video.preSession.usable)
        assertNull(lab.video.active)
        assertTrue(lab.core.requests.any { it.method == "ACK" && it.callId == invite.callId })
        // §8.4.1.
        lab.video.preSession.release()
        assertTrue(lab.core.requests.any { it.method == "BYE" && it.callId == invite.callId })
        assertEquals("released", lab.video.preSession.status.value!!.state)
        assertFalse(lab.video.preSession.usable)
    }

    /** Off unless provisioned: nothing is sent. */
    @Test
    fun notProvisioned() = runBlocking {
        val lab = lab(provisioned = false)
        val error = runCatching { lab.video.preSession.establish() }.exceptionOrNull()
        assertTrue(error is CallError)
        assertTrue(invites(lab).isEmpty())
        assertNull(lab.video.preSession.status.value)
    }

    @Test
    fun refused() = runBlocking {
        val lab = lab()
        lab.answer = { if (it.method == "INVITE") VideoAnswer(403, "100 function not allowed due to x") else VideoAnswer() }
        assertEquals(403, (runCatching { lab.video.preSession.establish() }.exceptionOrNull() as CallError).status)
        assertEquals("failed", lab.video.preSession.status.value!!.state)
    }

    /** §8.3: a re-INVITE modifies it, 488 to media it cannot use; §8.4: the server's BYE ends it. */
    @Test
    fun modifiedAndReleasedByTheServer() = runBlocking {
        val lab = established()
        val id = sessionInvite(lab).callId
        val answer = lab.inDialog("INVITE", id, listOf(sdp(McvideoSdp.offer(lab.media()))))
        assertEquals(200, answer.status)
        // The session's own ports.
        val offered = McvideoSdp.remote(String(sessionInvite(lab).body))
        val given = McvideoSdp.remote(String(answer.body))
        assertEquals(offered.videoPort, given.videoPort)
        assertEquals(offered.controlSsrc, given.controlSsrc)
        assertEquals(1, lab.video.preSession.status.value!!.modified)
        assertEquals(488, lab.inDialog("INVITE", id, listOf(sdp(McvideoSdp.offer(lab.media().copy(controlPort = null))))).status)
        assertEquals(200, lab.inDialog("UPDATE", id, emptyList()).status)
        assertEquals(200, lab.inDialog("BYE", id, emptyList()).status)
        lab.waitFor("released") { lab.video.preSession.status.value!!.state == "released" }
        assertFalse(lab.video.preSession.wanted)
    }

    // Calls over the session.

    private val identity = "sip:mcvideo@mcx.test;call=42"
    private val ambientRights = mapOf("allow-request-remote-initiated-ambient-viewing" to true, "allow-request-locally-initiated-ambient-viewing" to true)
    private val release = "*;+g.3gpp.mcvideo.ambient-viewing-call-release"

    private fun McvideoLab.answerRefer(status: Int = 200, info: McvideoInfo? = null, caps: Boolean = false) {
        answer = { r -> if (r.method != "REFER") VideoAnswer() else VideoAnswer(status, info = info,
            headers = listOf("Contact" to "<$identity>") + if (caps) listOf("Feature-Caps" to release) else emptyList()) }
    }
    private fun refers(lab: McvideoLab) = lab.core.requests.filter { it.method == "REFER" }
    private fun unescape(text: String) = java.net.URLDecoder.decode(text.replace("+", "%2B"), "UTF-8")
    private fun status(lab: McvideoLab) = lab.video.preSession.status.value!!

    private fun checkRefer(lab: McvideoLab, refer: SipRequest, multiple: Boolean = true) {
        val invite = sessionInvite(lab)
        assertEquals(sessionUri, refer.uri)
        assertEquals(preUri, refer.to.uri)
        assertTrue(refer.callId != invite.callId)
        assertEquals("false", refer.headers["Refer-Sub"])
        assertTrue("norefersub" in refer.headers["Supported"]!!)
        assertEquals(if (multiple) "multiple-refer" else null, refer.headers["Require"])
        assertEquals(Icsi.MCVIDEO, refer.headers["P-Preferred-Service"])
        assertEquals("${invite.callId};local-tag=${invite.from.tag};remote-tag=core", refer.headers["Target-Dialog"])
    }

    /** §15.2.2.1: the REFER of an ambient viewing call; §15.2.2.3: released by REFER "BYE", the session kept for the next. */
    @Test
    fun ambientViewingOverTheSession() = runBlocking {
        val lab = established(ambientRights)
        lab.answerRefer(caps = true)
        for ((n, local) in listOf(false, true).withIndex()) {
            val call = lab.video.ambient(BOB, local)
            assertTrue(call.preEstablished)
            assertEquals("established", call.state)
            assertEquals(identity, call.sessionUri)
            assertTrue(call.mayRelease)
            assertFalse(lab.video.preSession.usable)
            val refer = refers(lab).last()
            checkRefer(lab, refer)
            assertTrue(refer.headers["Refer-To"]!!.startsWith("<cid:"))
            val list = Multipart.parse(refer.contentType, refer.body).single { it.mediaType == ResourceLists.CONTENT_TYPE }
            val entry = ResourceLists.parse(list.text).single()
            assertEquals(BOB, entry.substringBefore('?'))
            val fields = unescape(entry)
            assertTrue("Priv-Answer-Mode=Auto" in fields)
            assertTrue("ambient-viewing" in fields && (if (local) "local-init" else "remote-init") in fields)
            // §6.4: the implicit request, this client's or for the viewed-to user.
            assertTrue("mc_implicit_request" in fields && (if (local) "a=sendonly" else "a=recvonly") in fields)
            // §15.2.2.3: kept for the next call.
            lab.video.hangup(call)
            val bye = refers(lab).last()
            checkRefer(lab, bye, multiple = false)
            assertEquals("<$identity;method=BYE>", bye.headers["Refer-To"])
            assertEquals("released", call.state)
            assertTrue(lab.video.preSession.usable)
            assertEquals(n + 1, status(lab).calls)
        }
        assertEquals(1, lab.core.requests.count { it.method == "INVITE" })
        assertFalse(lab.core.requests.any { it.method == "BYE" })
    }

    /** §15.2.2.4: the server's INFO with <release-reason> releases the call, not the session. */
    @Test
    fun ambientReleasedByInfo() = runBlocking {
        val lab = established(ambientRights)
        lab.answerRefer()
        val call = lab.video.ambient(BOB)
        assertTrue(runCatching { lab.video.hangup(call) }.exceptionOrNull() is CallError) // no release capability
        assertEquals(200, lab.inDialog("INFO", sessionInvite(lab).callId, McvideoInfo(releaseReason = "administrator-action")))
        lab.waitFor("released") { call.state == "released" && lab.video.preSession.usable }
        assertEquals("administrator-action", call.releaseReason)
        assertEquals("established", status(lab).state)
    }

    /** A refused REFER ends the call and frees the session. */
    @Test
    fun referRefused() = runBlocking {
        val lab = established(ambientRights)
        lab.answerRefer(status = 403)
        assertEquals(403, (runCatching { lab.video.ambient(BOB) }.exceptionOrNull() as CallError).status)
        assertNull(lab.video.active)
        assertTrue(lab.video.preSession.usable)
    }

    /** Calls the session does not carry, and all calls without it, are on demand. */
    @Test
    fun otherCallsOnDemand() = runBlocking {
        val lab = established()
        val call = lab.video.privateCall(BOB)
        assertFalse(call.preEstablished)
        assertTrue(refers(lab).isEmpty())
        lab.video.hangup(call)
        val without = lab(ambientRights, provisioned = false)
        assertFalse(without.video.ambient(BOB).preEstablished)
        assertTrue(refers(without).isEmpty())
    }

    /** §22.2.2.2.1: the REFER of an ad hoc group call to users, left (§22.2.4.2.1) and rejoined (§22.2.5.2.1); released for all (§22.2.3.2.1). */
    @Test
    fun adhocOverTheSession() = runBlocking {
        val lab = established()
        lab.answerRefer(info = McvideoInfo(callingGroupId = "sip:adhoc1@mcx.test"))
        val call = lab.video.adhocCall(listOf(BOB, CAROL))
        assertEquals("sip:adhoc1@mcx.test", call.groupId)
        val refer = refers(lab).single()
        checkRefer(lab, refer)
        val parts = Multipart.parse(refer.contentType, refer.body)
        assertEquals(listOf(ResourceLists.CONTENT_TYPE, McvideoInfo.CONTENT_TYPE), parts.map { it.mediaType })
        val entries = ResourceLists.parse(parts[0].text)
        assertEquals(listOf(BOB, CAROL), entries.map { it.substringBefore('?') })
        assertTrue(entries.all { unescape(it).split("Accept-Contact=").size == 3 })
        val info = McvideoInfo.parse(parts[1].text)
        assertEquals("adhoc", info.sessionType)
        assertEquals("urn:uuid:1", info.clientId)
        // §9.2.3.1: the conference subscription at the MCVideo session identity.
        lab.waitFor("subscribed") { lab.core.requests.any { it.method == "SUBSCRIBE" && it.uri == identity } }
        lab.video.hangup(call)
        val left = refers(lab).last()
        assertEquals("<$identity;method=BYE>", left.headers["Refer-To"])
        assertNull(left.headers["Reason"])
        val again = lab.video.rejoin()
        assertTrue(again.preEstablished)
        val rejoin = refers(lab).last()
        checkRefer(lab, rejoin)
        val to = unescape(rejoin.headers["Refer-To"]!!)
        assertTrue(to, to.startsWith("<$identity?") && "Content-Type=${McvideoInfo.CONTENT_TYPE}" in to && "<session-type" in to)
        assertEquals(0, rejoin.body.size)
        lab.video.hangup(again, releaseForAll = true)
        assertEquals("SIP;cause=200;text=\"User requested release\"", refers(lab).last().headers["Reason"])
        assertNull(lab.video.rejoinable)
        assertEquals("established", status(lab).state)
    }

    /** §22.2.2.2.1: the criteria: the Refer-To names the mcvideo-info; the SDP only with an implicit request. */
    @Test
    fun adhocByCriteria() = runBlocking {
        val lab = established()
        lab.answerRefer()
        lab.video.adhocCall(criteria = "nearby", implicit = true)
        val refer = refers(lab).single()
        val parts = Multipart.parse(refer.contentType, refer.body)
        assertEquals(listOf("application/sdp", McvideoInfo.CONTENT_TYPE), parts.map { it.mediaType })
        assertTrue("mc_implicit_request" in parts[0].text)
        assertEquals("nearby", McvideoInfo.parse(parts[1].text).participantCriteria)
        assertEquals(2, refer.headers.all("Accept-Contact").size)
        assertEquals(refer.headers["Refer-To"], parts[1].headers.first { it.first.equals("Content-ID", true) }.second.replace("<", "<cid:"))
    }

    /** §22.2.2.2.1, §6.2.8.1.24: the server's re-INVITE grants the priority of an emergency ad hoc call, not the REFER's 2xx. */
    @Test
    fun emergencyAdhocGrantedByReinvite() = runBlocking {
        val lab = established(mapOf("allow-emergency-adhoc-group-call" to true))
        lab.answerRefer()
        val call = lab.video.adhocCall(listOf(BOB), priority = "emergency")
        assertEquals("mcpttp.15", refers(lab).single().headers["Resource-Priority"])
        assertEquals(Meagc.REQUESTED, call.adhocStates.meagc)
        assertEquals(Meag.CONFIRM_PENDING, call.adhocStates.meag)
        val answer = lab.inDialog("INVITE", sessionInvite(lab).callId, listOf(sdp(McvideoSdp.offer(lab.media()))))
        assertEquals(200, answer.status)
        assertEquals(McvideoSdp.remote(String(sessionInvite(lab).body)).controlPort, McvideoSdp.remote(String(answer.body)).controlPort)
        assertEquals(Meagc.GRANTED, call.adhocStates.meagc)
        assertEquals(Meag.IN_PROGRESS, call.adhocStates.meag)
        assertEquals("emergency", call.priority)
        assertEquals("established", call.state)
    }

    /** §6.2.8.1.21: a refused one is capable again. */
    @Test
    fun emergencyAdhocRefused() = runBlocking {
        val lab = established(mapOf("allow-emergency-adhoc-group-call" to true))
        lab.answerRefer(status = 403)
        runCatching { lab.video.adhocCall(listOf(BOB), priority = "emergency") }
        assertEquals(Meagc.CAPABLE, lab.video.history.last().adhocStates.meagc)
        assertTrue(lab.video.preSession.usable)
    }

    private fun adhocOffer(lab: McvideoLab) = listOf(sdp(McvideoSdp.offer(lab.media())), Part(McvideoInfo.CONTENT_TYPE,
        McvideoInfo(sessionType = "adhoc", callingUserId = BOB, callingGroupId = "sip:adhoc2@mcx.test").encode().toByteArray()))

    /** §22.2.2.2.2: an ad hoc call offered by re-INVITE; busy in another; §8.4: the server's BYE ends both. */
    @Test
    fun adhocOfferedByReinvite() = runBlocking {
        val lab = established()
        val id = sessionInvite(lab).callId
        val other = lab.video.privateCall(BOB)
        assertEquals(486, lab.inDialog("INVITE", id, adhocOffer(lab)).status)
        lab.video.hangup(other)
        val answer = lab.inDialog("INVITE", id, adhocOffer(lab))
        assertEquals(200, answer.status)
        assertEquals(McvideoSdp.remote(String(sessionInvite(lab).body)).controlSsrc, McvideoSdp.remote(String(answer.body)).controlSsrc)
        val call = lab.video.active!!
        assertTrue(call.preEstablished && call.isAdhoc && !call.outgoing)
        assertEquals("sip:adhoc2@mcx.test", call.groupId)
        assertEquals("established", call.state)
        assertEquals(200, lab.inDialog("BYE", id, emptyList(), reason = "SIP;cause=200;text=\"over\"").status)
        lab.waitFor("released") { call.state == "released" && status(lab).state == "released" }
    }

    /** The user answers where manual commencement is set: declined, the session stays. */
    @Test
    fun adhocOfferedByReinviteDeclined() = runBlocking {
        val lab = established()
        lab.video.answerMode = "manual"
        Thread { lab.waitFor("ringing") { lab.video.active?.state == "ringing" }; lab.video.reject() }.start()
        assertEquals(480, lab.inDialog("INVITE", sessionInvite(lab).callId, adhocOffer(lab)).status)
        lab.waitFor("free") { lab.video.preSession.usable }
    }

    /** RFC 3891, §6.2.3.1.1 6), 9): an INVITE replacing the session: its media, the session's BYE, and the session again after. */
    @Test
    fun replacedByACall() = runBlocking {
        val lab = established()
        val session = sessionInvite(lab)
        val ports = McvideoSdp.remote(String(session.body))
        lab.core.answers.clear()
        lab.invite("other", McvideoInfo(sessionType = "ambient-viewing", callingUserId = BOB, ambientViewingType = "remote-init"),
            listOf("Priv-Answer-Mode" to "Auto", "Replaces" to "${session.callId};to-tag=${session.from.tag};from-tag=core"), direction = "recvonly")
        var answer = lab.core.answer()
        while (answer.status < 200) answer = lab.core.answer()
        assertEquals(200, answer.status)
        val given = McvideoSdp.remote(String(answer.body))
        assertEquals(listOf(ports.audioPort, ports.videoPort, ports.controlPort), listOf(given.audioPort, given.videoPort, given.controlPort))
        assertEquals("sendonly", given.direction)
        lab.waitFor("session BYE") { lab.core.requests.any { it.method == "BYE" && it.callId == session.callId } }
        lab.waitFor("replaced") { status(lab).state == "replaced" }
        val call = lab.video.active!!
        assertFalse(call.preEstablished)
        assertEquals(200, lab.inDialog("BYE", "other", emptyList()).status)
        lab.waitFor("made again") { status(lab).state == "established" && lab.video.preSession.usable }
        assertEquals(2, invites(lab).size)
        assertEquals(1, status(lab).reestablished)
    }

    /** A Replaces naming another dialog leaves the session alone. */
    @Test
    fun replacesOfAnotherDialog() = runBlocking {
        val lab = established()
        lab.core.answers.clear()
        lab.invite("other", McvideoInfo(sessionType = "private", callingUserId = BOB), listOf("Replaces" to "nobody;to-tag=a;from-tag=b"))
        lab.waitFor("answered") { lab.video.active?.state == "established" }
        assertTrue(lab.video.preSession.usable)
    }
}
