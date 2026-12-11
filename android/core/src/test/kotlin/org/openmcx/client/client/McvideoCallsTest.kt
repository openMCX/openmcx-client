//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.client.McvideoLab.Companion.ALICE
import org.openmcx.client.client.McvideoLab.Companion.BOB
import org.openmcx.client.client.McvideoLab.Companion.CAROL
import org.openmcx.client.client.McvideoLab.Companion.A
import org.openmcx.client.mcvideo.CallProtection
import org.openmcx.client.mcvideo.McvideoAuthorisation
import org.openmcx.client.security.GroupKeys
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.Mikey
import org.openmcx.client.mcvideo.McvideoInfo
import org.openmcx.client.mcvideo.McvideoSdp
import org.openmcx.client.mcvideo.McvideoService
import org.openmcx.client.mcvideo.VideoCall
import org.openmcx.client.mcvideo.VideoCallListener
import java.util.concurrent.CopyOnWriteArrayList

/** MCVideo calls at the client, on the wire of a fake SIP core: refusals, commencement, ambient viewing (TS 24.281 §9, §10, §15, §22). */
class McvideoCallsTest {
    private var lab: McvideoLab? = null
    private fun lab(rights: Map<String, Boolean> = emptyMap()) = McvideoLab(rights).also { lab = it }
    @After fun stop() { lab?.stop() }

    private fun info(sessionType: String) = McvideoInfo(sessionType = sessionType, requestUri = ALICE, callingUserId = CAROL,
        callingGroupId = A.takeIf { sessionType in setOf("prearranged", "adhoc") },
        ambientViewingType = "remote-init".takeIf { sessionType == McvideoService.AMBIENT })

    /**
     * §9.2.1.2.1.2 2), §10.2.2.2.2 2), §15.2.1.2 2) and §22.2.2.1.2 2): a client busy in another call refuses an invitation
     * with 486 and the warning text of its kind of call (§4.4.2: 124 for a private call, 103 for a group call).
     */
    @Test fun busyRefusals() = runBlocking {
        val lab = lab()
        lab.video.privateCall(BOB)
        for ((type, warning) in mapOf("private" to "124 maximum number of private calls reached",
            McvideoService.PUSH to "124 maximum number of private calls reached", McvideoService.PULL to "124 maximum number of private calls reached",
            McvideoService.AMBIENT to "124 maximum number of private calls reached",
            "prearranged" to "103 maximum simultaneous MCVideo group calls reached",
            "adhoc" to "103 maximum simultaneous MCVideo group calls reached")) {
            lab.invite("busy-${type.replace(' ', '-')}", info(type))
            val refusal = lab.core.answer()
            assertEquals(type, 486, refusal.status)
            assertTrue("$type: ${refusal.headers["Warning"]}", refusal.headers["Warning"]?.endsWith("\"$warning\"") == true)
        }
    }

    /** The same with <allow-failure-restriction> "true" in the MCVideo user profile: 480, without a warning text. */
    @Test fun busyRefusalRestricted() = runBlocking {
        val lab = lab(mapOf("allow-failure-restriction" to true))
        lab.video.privateCall(BOB)
        for (type in listOf("private", McvideoService.AMBIENT, "prearranged", "adhoc")) {
            lab.invite("restricted-$type", info(type))
            val refusal = lab.core.answer()
            assertEquals(type, 480, refusal.status)
            assertNull(type, refusal.headers["Warning"])
        }
    }

    /** §10.2.2.2.2 8) c): Priv-Answer-Mode "Manual" rings, whatever the user's answer mode; an ambient viewing call never does. */
    @Test fun privAnswerModeManualRings() {
        val lab = lab()
        lab.video.answerMode = "automatic"
        lab.invite("manual1", info("private"), listOf("Priv-Answer-Mode" to "Manual"))
        assertEquals(180, lab.core.answer().status)
        lab.waitFor("ringing") { lab.video.reject() }
        assertEquals(480, lab.core.answer().status)
        lab.waitFor("released") { lab.video.active == null }
        lab.invite("manual2", info(McvideoService.AMBIENT), listOf("Priv-Answer-Mode" to "Manual"))
        assertEquals(200, lab.core.answer().status)
    }

    /**
     * §9.2.1.2.1.2 7) b), 8) a) and §22.2.2.1.2 10) b): with the service setting manual, a group or ad hoc group call with
     * Answer-Mode "Auto" is answered automatically (this client allows it), one with "Manual" rings; a private call with
     * "Auto" rings by the setting (§10.2.2.2.2).
     */
    @Test fun groupAnswerModeDecides() {
        val lab = lab()
        lab.video.answerMode = "manual"
        for ((n, type) in listOf("prearranged", "adhoc").withIndex()) {
            lab.invite("auto$n", info(type), listOf("Answer-Mode" to "Auto"))
            assertEquals(type, 200, lab.core.answer().status)
            lab.waitFor("established") { lab.video.active?.state == "established" }
            runBlocking { lab.video.hangup() }
            lab.waitFor("released") { lab.video.active == null }
        }
        lab.core.answers.clear()
        lab.invite("manual-group", info("prearranged"), listOf("Answer-Mode" to "Manual"))
        assertEquals(180, lab.core.answer().status)
        lab.waitFor("ringing") { lab.video.reject() }
        assertEquals(480, lab.core.answer().status)
        lab.waitFor("released") { lab.video.active == null }
        lab.invite("auto-private", info("private"), listOf("Answer-Mode" to "Auto"))
        assertEquals(180, lab.core.answer().status)
        lab.stop()
    }

    private fun refused(action: String, lab: McvideoLab, block: suspend () -> Unit) = runBlocking {
        val error = runCatching { block() }.exceptionOrNull()
        assertEquals(action, (error as? McvideoAuthorisation.NotAuthorised)?.action ?: "$error")
        assertTrue(lab.sent("INVITE").isEmpty())
    }

    /** §15.2.1.1: an ambient viewing call is placed only with the MCVideo user profile's right for its type. */
    @Test fun ambientViewingNeedsTheRight() {
        val lab = lab(mapOf("allow-request-remote-initiated-ambient-viewing" to false))
        refused("allow-request-remote-initiated-ambient-viewing", lab) { lab.video.ambient(BOB) }
        refused("allow-request-locally-initiated-ambient-viewing", lab) { lab.video.ambient(BOB, local = true) }
        lab.stop()
        val local = lab(mapOf("allow-request-locally-initiated-ambient-viewing" to true))
        refused("allow-request-remote-initiated-ambient-viewing", local) { local.video.ambient(BOB) }
        runBlocking { assertEquals("established", local.video.ambient(BOB, local = true).state) }
        assertEquals("local-init", local.info(local.sent("INVITE").single())!!.ambientViewingType)
    }

    /**
     * §15.2.1.1 (200 (OK)) 3), §15.2.1.3 (200 (OK)) 2): the viewed-to user of an ambient viewing call is shown neither its
     * establishment nor its release, even of a call that user asked for, which stays the user's to release.
     */
    @Test fun localInitiatedAmbientViewingIsHidden() = runBlocking {
        val lab = lab(mapOf("allow-request-locally-initiated-ambient-viewing" to true))
        lab.answer = { VideoAnswer(headers = if (it.method == "INVITE") listOf("Feature-Caps" to "*;+${McvideoService.AMBIENT_RELEASE}") else emptyList()) }
        val call = lab.video.ambient(BOB, local = true)
        assertTrue(call.hidden)
        assertFalse(call.concealed)
        assertTrue(call.mayRelease)
        assertEquals("the user's call", call, lab.video.active)
        // The user knows of it: a call of the user's own does not end it.
        assertTrue(runCatching { lab.video.privateCall(BOB) }.exceptionOrNull()?.message!!.contains("already"))
        lab.video.hangup()
        assertEquals("released", call.state)
        assertEquals(1, lab.sent("BYE").size)
    }

    /** §15.2.1.2 8), 9): the viewed-to user of a remotely initiated call knows nothing of it; Alert-Info <file:///dev/null> hides any. */
    @Test fun incomingAmbientViewingHidden() = runBlocking {
        val lab = lab()
        val told = CopyOnWriteArrayList<VideoCall>()
        lab.video.listener = object : VideoCallListener { override fun incoming(call: VideoCall) { told += call } }
        lab.invite("ambient1", info(McvideoService.AMBIENT), listOf("Priv-Answer-Mode" to "Auto"))
        // §15.2.1.2 step 7: the viewed-to user's answer sends only, to a "sendrecv" offer too (RFC 3264 §6.1).
        val viewedTo = lab.core.answer()
        assertEquals(200, viewedTo.status)
        assertEquals("sendonly", sdpDirection(viewedTo))
        lab.waitFor("established") { lab.video.active?.state == "established" }
        val call = lab.video.active!!
        assertTrue(call.hidden && call.concealed && told.isEmpty())
        // A call of the user's own ends it.
        val own = lab.video.privateCall(BOB)
        assertEquals("released", call.state)
        lab.video.hangup(own)
        val viewing = info(McvideoService.AMBIENT).copy(ambientViewingType = "local-init")
        lab.invite("ambient2", viewing, listOf("Priv-Answer-Mode" to "Auto"))
        val viewingAnswer = lab.core.answer()
        assertEquals(200, viewingAnswer.status)
        assertEquals("recvonly", sdpDirection(viewingAnswer))
        lab.waitFor("established") { lab.video.active?.state == "established" }
        assertEquals("shown to the viewing user", listOf("viewing"), told.map { it.ambientRole })
        lab.video.logOff()
        lab.invite("ambient3", viewing, listOf("Priv-Answer-Mode" to "Auto", "Alert-Info" to "<file:///dev/null>"))
        assertEquals(200, lab.core.answer().status)
        lab.waitFor("established") { lab.video.active?.state == "established" }
        assertTrue(lab.video.active!!.hidden)
        assertFalse(lab.video.active!!.concealed)
        assertEquals(1, told.size)
    }

    private fun sdpDirection(response: org.openmcx.client.sip.SipResponse): String {
        val sdp = org.openmcx.client.body.Multipart.parse(response.contentType, response.body).first { it.mediaType == "application/sdp" }.text
        return McvideoSdp.remote(sdp).direction
    }

    /**
     * TS 33.180 §5.7.1, §5.7.2 with TS 24.581 §13.3.3 (as the Linux client's mcvideo/service.cpp): a new GMK of the group
     * during a protected MCVideo group call re-keys it: the call holds both GMKs and sends under the newest active one;
     * a GMK of another group leaves it as it is.
     */
    @Test fun aNewGmkDuringAGroupCallRekeysIt() = runBlocking {
        val lab = lab()
        val security = ClientConfig.parse("""{"name": "a", "domain": "mcx.test", "client_id": "urn:uuid:1",
                "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s", "proxy": "p", "proxy_port": 5061, "transport": "TLS"},
                "idms": {"issuer": "https://idms", "client_id": "c", "redirect_uri": "http://127.0.0.1/cb"}, "cms": "https://cms", "gms": "https://gms",
                "media": {"port_range": [22000, 22400], "amr_wb_mode": 2},
                "security": {"kms_uri": "https://kms", "key_parameter_profile": {}}}""").security!!.copy(protectMedia = true, protectFloor = false)
        ClientConfig::class.java.getDeclaredField("security").apply { isAccessible = true }.set(lab.client.config, security)
        val keys = McvideoService::class.java.getDeclaredField("groupKeys").apply { isAccessible = true }.get(lab.video) as GroupKeys
        val first = KeyMessage(ByteArray(16) { 1 }, ByteArray(16) { 2 }, 0x00000031, Mikey.nowNtp() - 100)
        keys.add(A, first)
        val call = lab.video.groupCall(A)
        val protection = call.media!!.protection as CallProtection.Group
        assertEquals(first.csbId, protection.gmkId)
        val other = KeyMessage(ByteArray(16) { 5 }, ByteArray(16) { 6 }, 0x00000033, Mikey.nowNtp())
        lab.video.rekeyCalls("sip:video-b@mcx.test", other)
        assertEquals(listOf(first.csbId), protection.gmkIds)
        val second = KeyMessage(ByteArray(16) { 3 }, ByteArray(16) { 4 }, 0x00000032, Mikey.nowNtp())
        keys.add(A, second)
        lab.video.rekeyCalls(A, second)
        assertEquals(listOf(first.csbId, second.csbId), protection.gmkIds)
        assertEquals(second.csbId, protection.gmkId)
        assertTrue(call.media!!.protection === protection)
    }
}
