//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class McpttSdpTest {
    private val local = LocalMedia("10.0.0.2", 20000, 20002, 111)

    @Test fun withFloorControl() {
        val offer = McpttSdp.offer(local)
        assertTrue(offer.contains("m=application 20002 udp MCPTT\r\na=fmtp:MCPTT mc_floor_ssrc=111\r\n"))
        assertFalse(offer.contains("a=ssrc"))
        val remote = McpttSdp.remote(offer)
        assertTrue(remote.floorControl); assertEquals(111L, remote.floorSsrc)
    }

    /** TS 24.379 §11.1.2.2: no media-floor control section, and the SSRC the speech is sent with. */
    @Test fun withoutFloorControl() {
        val offer = McpttSdp.offer(local.copy(floorControl = false, audioSsrc = 222))
        assertFalse(offer.contains("m=application"))
        assertTrue(offer.contains("a=ssrc:222 cname:mcptt\r\n"))
        val remote = McpttSdp.remote(offer)
        assertFalse(remote.floorControl)
        // The answer to an offer without floor control has none either.
        val answer = McpttSdp.answer(remote, local.copy(floorControl = false, audioSsrc = 333))
        assertFalse(answer.contains("m=application"))
        assertTrue(answer.contains("a=ssrc:333 cname:mcptt"))
        assertFalse(McpttSdp.remote(answer).floorControl)
    }

    /** The server's answer to a call without floor control: audio only. */
    @Test fun serverAnswerWithoutFloor() {
        val sdp = "v=0\r\no=- 5 1 IN IP4 172.20.0.5\r\ns=MCPTT\r\nc=IN IP4 172.20.0.5\r\nt=0 0\r\n" +
            "m=audio 3000 RTP/AVP 96\r\ni=speech\r\na=rtpmap:96 AMR-WB/16000/1\r\na=fmtp:96 octet-align=0;mode-change-capability=2\r\n" +
            "a=ptime:20\r\na=maxptime:240\r\na=sendrecv\r\na=rtcp:3001\r\na=ssrc:4242 cname:mcptt\r\n"
        val r = McpttSdp.remote(sdp)
        assertFalse(r.floorControl); assertEquals(3000, r.audioPort); assertEquals(0, r.floorPort)
    }

    /** TS 26.179 §4.1.3: max-red 0, ptime 20 and maxptime 240 offered, no mode-set; a peer's mode-set limits the mode sent. */
    @Test fun amrWbPerTs26179() {
        val offer = McpttSdp.offer(local)
        assertTrue(offer.contains("mode-change-capability=2;max-red=0\r\n"))
        assertTrue(offer.contains("a=ptime:20\r\na=maxptime:240\r\n"))
        assertFalse(offer.contains("mode-set"))
        val remote = McpttSdp.remote(offer.replace("max-red=0", "max-red=0;mode-set=0,1,2"))
        assertEquals(listOf(0, 1, 2), remote.modeSet)
        assertEquals(2, org.openmcx.client.media.AmrWb.sendMode(2, remote.modeSet))
        assertEquals(2, org.openmcx.client.media.AmrWb.sendMode(8, remote.modeSet))
        assertEquals(4, org.openmcx.client.media.AmrWb.sendMode(1, listOf(4, 6)))
        assertEquals(2, org.openmcx.client.media.AmrWb.sendMode(2, emptyList()))
        org.junit.Assert.assertThrows(SdpNegotiationError::class.java) { McpttSdp.remote(offer.replace("max-red=0", "mode-set=9")) }
    }

    /** TS 24.380 §14.2.2: `mc_queueing` offered when we queue, answered only when both sides support it. */
    @Test fun queueing() {
        val offer = McpttSdp.offer(local.copy(queueing = true))
        assertTrue(offer.contains("a=fmtp:MCPTT mc_floor_ssrc=111;mc_queueing\r\n"))
        val remote = McpttSdp.remote(offer)
        assertTrue(remote.queueing)
        assertTrue(McpttSdp.answer(remote, local.copy(queueing = true)).contains(";mc_queueing"))
        assertFalse("not answered when we do not queue", McpttSdp.answer(remote, local).contains("mc_queueing"))
        assertFalse("not answered when not offered", McpttSdp.answer(McpttSdp.remote(McpttSdp.offer(local)), local.copy(queueing = true)).contains("mc_queueing"))
        assertFalse(McpttSdp.offer(local).contains("mc_queueing"))
    }

    /** TS 33.180 7.4 / RFC 4567: a protected private call's offer is RTP/SAVP with the PCK in a=key-mgmt. */
    @Test fun protectedOfferCarriesTheKey() {
        val sdp = McpttSdp.offer(local.copy(protected = true, keyMgmt = "AQID"))
        assertTrue(sdp.contains("m=audio 20000 RTP/SAVP 96"))
        assertTrue(sdp.contains("a=key-mgmt:mikey AQID"))
        val remote = McpttSdp.remote(sdp)
        assertTrue(remote.protected)
        assertEquals("AQID", remote.keyMgmt)
        // An answer is RTP/SAVP without a key (the PCK comes from the caller).
        val answer = McpttSdp.answer(remote, local.copy(protected = true))
        assertTrue(answer.contains("RTP/SAVP") && !answer.contains("key-mgmt"))
        // Clear media stays RTP/AVP without key-mgmt.
        assertFalse(McpttSdp.remote(McpttSdp.offer(local)).protected)
    }

    /** RFC 7714 §8.4: no SSRC is given out twice. */
    @Test fun ssrcsAreNotReissued() {
        val seen = HashSet<Long>()
        repeat(2000) { assertTrue(seen.add(McpttSdp.newFloorSsrc())) }
    }

    /**
     * TS 24.380 §14.2.5 and §14.2.4: the implicit floor request, with "mc_granted" only next to it, and the speech
     * SSRC announced; the answer's parameters read (§14.3.4 to §14.3.6); an answer never carries them.
     */
    @Test fun implicitRequestAndGranted() {
        val offer = McpttSdp.offer(local.copy(implicitRequest = true, granted = true, audioSsrc = 4242))
        assertTrue(offer, offer.contains("a=fmtp:MCPTT mc_floor_ssrc=111;mc_implicit_request;mc_granted\r\n"))
        assertTrue(offer.contains("a=ssrc:4242 cname:mcptt"))
        assertFalse("mc_granted only with an implicit request", McpttSdp.offer(local.copy(granted = true)).contains("mc_granted"))
        assertFalse(McpttSdp.offer(local).contains("mc_implicit_request"))
        assertFalse(McpttSdp.offer(local).contains("a=ssrc"))
        val answer = McpttSdp.remote(offer.replace("mc_floor_ssrc=111;mc_implicit_request;mc_granted",
            "mc_floor_ssrc=222;mc_implicit_request;mc_granted;mc_ssrc=4243"))
        assertTrue(answer.implicitRequest && answer.granted)
        assertEquals(4243L, answer.grantedSsrc)
        val plain = McpttSdp.remote(McpttSdp.offer(local))
        assertFalse(plain.implicitRequest || plain.granted)
        assertEquals(null, plain.grantedSsrc)
        val ours = McpttSdp.answer(answer, local)
        assertFalse(ours.contains("mc_implicit_request") || ours.contains("mc_granted") || ours.contains("mc_ssrc"))
    }

    /** RFC 3264 §8: the same session ID in the call's SDP, its version one higher in each subsequent offer or answer. */
    @Test fun subsequentSdpIncrementsTheVersion() {
        val origin = McpttSdp.Origin()
        val first = McpttSdp.offer(local, origin).lines().first { it.startsWith("o=") }
        val remote = McpttSdp.remote(McpttSdp.offer(local))
        val second = McpttSdp.answer(remote, local, origin).lines().first { it.startsWith("o=") }
        val (id1, v1) = first.split(' ').let { it[1] to it[2].toLong() }
        val (id2, v2) = second.split(' ').let { it[1] to it[2].toLong() }
        assertEquals(id1, id2)
        assertEquals(v1 + 1, v2)
    }

    /**
     * RFC 3264 §6.1 (TS 24.379 §11.1.1.2.1.3 step 5): the answer mirrors a hold's "sendonly" as "recvonly", "recvonly" as
     * "sendonly" and keeps "inactive"; a "sendrecv" offer gets the client's own direction (an ambient listening call's).
     */
    @Test fun answerMirrorsTheOfferedDirection() {
        val server = LocalMedia("10.0.0.1", 4000, 4002, 777)
        fun answered(offered: String, own: LocalMedia = local) =
            McpttSdp.remote(McpttSdp.answer(McpttSdp.remote(McpttSdp.offer(server.copy(direction = offered))), own)).direction
        assertEquals("recvonly", answered("sendonly"))
        assertEquals("sendonly", answered("recvonly"))
        assertEquals("inactive", answered("inactive"))
        assertEquals("sendrecv", answered("sendrecv"))
        assertEquals("recvonly", answered("sendrecv", local.copy(direction = "recvonly")))
    }

    /** TS 24.380 §14.3.8: "mc_floor_ssrc" in the answer only when it was in the offer; §14.3.3 "mc_priority" returned. */
    @Test fun anOfferWithoutFloorSsrc() {
        val remote = McpttSdp.remote(McpttSdp.offer(local.copy(floorPriority = 3)).replace("mc_floor_ssrc=111;", ""))
        assertTrue(remote.floorControl)
        val answer = McpttSdp.answer(remote, local)
        assertTrue(answer, answer.contains("m=application 20002 udp MCPTT\r\na=fmtp:MCPTT mc_priority=3\r\n"))
        // No parameter at all: no fmtp line (§14.3.1).
        val bare = McpttSdp.remote(McpttSdp.offer(local).replace("a=fmtp:MCPTT mc_floor_ssrc=111\r\n", ""))
        assertTrue(McpttSdp.answer(bare, local).endsWith("m=application 20002 udp MCPTT\r\n"))
        // One that is no SSRC is still refused.
        org.junit.Assert.assertThrows(SdpNegotiationError::class.java) { McpttSdp.remote(McpttSdp.offer(local).replace("=111", "=x")) }
    }

    /** RFC 3264 §6: the answer has an m= line for each of the offer's, in its order; the ones not taken have port 0. */
    @Test fun theAnswerHasTheOffersMediaLines() {
        val sdp = McpttSdp.offer(local)
        val audio = sdp.substring(sdp.indexOf("m=audio"), sdp.indexOf("m=application"))
        val floor = sdp.substring(sdp.indexOf("m=application"))
        val reordered = sdp.substringBefore("m=audio") + "m=video 9 RTP/AVP 97\r\n" + floor + audio
        val lines = McpttSdp.answer(McpttSdp.remote(reordered), local).lines().filter { it.startsWith("m=") }
        assertEquals(listOf("m=video 0 RTP/AVP 97", "m=application 20002 udp MCPTT", "m=audio 20000 RTP/AVP 96"), lines)
        // Floor control not wanted here: its section is refused, not left out.
        assertTrue(McpttSdp.answer(McpttSdp.remote(sdp), local.copy(floorControl = false)).contains("m=application 0 udp MCPTT\r\n"))
    }
}
