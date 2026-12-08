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
import org.openmcx.client.body.Part
import org.openmcx.client.mcptt.CallError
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
}
