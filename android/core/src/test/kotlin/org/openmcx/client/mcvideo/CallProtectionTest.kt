//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.KeyProperties

class CallProtectionTest {
    private val pck = KeyMessage(ByteArray(16) { it.toByte() }, ByteArray(16) { (16 + it).toByte() }, 0x10000001, 0)
    private val csk = KeyMessage(ByteArray(16) { (32 + it).toByte() }, ByteArray(16) { (48 + it).toByte() }, 0x20000001, 0)
    private val rtp = byteArrayOf(0x80.toByte(), 0x60, 0, 1, 0, 0, 1, 0x40, 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4, 5, 6, 7, 8)

    @Test fun privateCallStreamsPairUp() {
        val caller = CallProtection.privateCall(csk, pck, localInitiator = true)
        val called = CallProtection.privateCall(csk, pck, localInitiator = false)
        val sent = caller.protectRtp(rtp)!!
        assertFalse(sent.contentEquals(rtp))
        assertArrayEquals(rtp, called.unprotectRtp(sent))
        // The caller cannot open its own stream: the two directions have different CS-IDs.
        assertNull(CallProtection.privateCall(csk, pck, localInitiator = true).unprotectRtp(caller.protectRtp(rtp.copyOf().also { it[3] = 2 })!!))
        assertEquals(0, called.failures)
        assertNull(called.unprotectRtp(rtp)) // clear media is refused under protection
        assertEquals(1, called.failures)
    }

    @Test fun controlUnderTheCsk() {
        val rtcp = byteArrayOf(0x80.toByte(), 0xcc.toByte(), 0, 4, 0x12, 0x34, 0x56, 0x78, 'M'.code.toByte(), 'C'.code.toByte(), 'V'.code.toByte(), '0'.code.toByte(), 1, 2, 3, 4, 5, 6, 7, 8)
        val phone = CallProtection(csk, null, null)
        val server = CallProtection(csk, null, null)
        val wire = phone.protectControl(rtcp)!!
        assertFalse(String(wire, Charsets.ISO_8859_1).contains("MCV0"))
        assertArrayEquals(rtcp, server.unprotectControl(wire))
        assertTrue(phone.protectsControl && !phone.protectsMedia)
        assertArrayEquals(rtp, phone.protectRtp(rtp)) // media in the clear when only control is protected
    }

    /**
     * TS 33.180 clause 9.2.1.4 with RFC 3711 section 3.4: a call's floor control re-keyed to a new CSK goes on with its
     * SRTCP indexes and replay list in both directions; packets under the old CSK are no longer accepted; a stream that
     * starts under the new CSK starts at index 0; the same CSK-ID again changes nothing; a call without protected floor
     * control is not re-keyed.
     */
    @Test fun controlReKeyedToANewCskKeepsItsIndexes() {
        val next = KeyMessage(ByteArray(16) { (64 + it).toByte() }, ByteArray(16) { (80 + it).toByte() }, 0x20000002, 0)
        val phone = CallProtection(csk, null, null, mcvideo = false)
        val server = CallProtection(csk, null, null, mcvideo = false)
        val fromServer = rtcp.copyOf().also { it[4] = 0x22 }
        repeat(3) { assertArrayEquals(rtcp, server.unprotectControl(phone.protectControl(rtcp)!!)) }
        assertArrayEquals(fromServer, phone.unprotectControl(server.protectControl(fromServer)!!))
        val oldKey = phone.protectControl(rtcp)!! // in flight when the key changes
        assertTrue(phone.rekeyControl(next)); assertTrue(server.rekeyControl(next))
        assertEquals(0x20000002L, phone.csk?.csbId)
        val wire = phone.protectControl(rtcp)!!
        // E ‖ SRTCP index before the 4-octet MKI: index 4 (0 to 3 under the old CSK, the one in flight included).
        assertEquals(4, wire[wire.size - 5].toInt())
        assertArrayEquals(byteArrayOf(0x20, 0, 0, 2), wire.copyOfRange(wire.size - 4, wire.size))
        assertArrayEquals(rtcp, server.unprotectControl(wire))
        assertArrayEquals(fromServer, phone.unprotectControl(server.protectControl(fromServer)!!))
        assertNull(server.unprotectControl(oldKey)) // the old MKI: dropped
        assertNull(server.unprotectControl(wire)) // a replay under the new key
        // A new SSRC under the new CSK starts at index 0.
        val other = phone.protectControl(rtcp.copyOf().also { it[4] = 0x33 })!!
        assertEquals(0, other[other.size - 5].toInt())
        assertFalse(phone.rekeyControl(next)) // the same CSK-ID: nothing to re-key
        assertFalse(CallProtection(null, null, null).rekeyControl(next)) // floor control in the clear
        assertNull(CallProtection(null, null, null).csk)
    }

    /** RFC 3711 section 3.4: the next call over a pre-established session has the same SSRCs: its SRTCP indexes go on, under a new CSK too. */
    @Test fun controlGoesOnInTheNextCallOfASession() {
        val next = KeyMessage(ByteArray(16) { (64 + it).toByte() }, ByteArray(16) { (80 + it).toByte() }, 0x20000002, 0)
        val first = CallProtection(csk, null, null)
        repeat(3) { first.protectControl(rtcp) }
        val second = CallProtection(csk, null, null).also { it.continueControl(first) }
        val wire = second.protectControl(rtcp)!!
        assertEquals(3, wire[wire.size - 5].toInt())
        val third = CallProtection(next, null, null).also { it.continueControl(second) }
        val rekeyed = third.protectControl(rtcp)!!
        assertEquals(4, rekeyed[rekeyed.size - 5].toInt())
        assertArrayEquals(byteArrayOf(0x20, 0, 0, 2), rekeyed.copyOfRange(rekeyed.size - 4, rekeyed.size))
        CallProtection(null, null, null).continueControl(first) // in the clear: nothing
    }

    /** The call before and the one that goes on from it share the streams: their packets, in any order, across a CSK renewed in either, take each index once. */
    @Test fun aLastPacketOfTheCallBeforeTakesItsOwnIndex() {
        val next = KeyMessage(ByteArray(16) { (64 + it).toByte() }, ByteArray(16) { (80 + it).toByte() }, 0x20000002, 0)
        val first = CallProtection(csk, null, null)
        val second = CallProtection(csk, null, null)
        first.protectControl(rtcp)
        second.continueControl(first)
        assertTrue(second.rekeyControl(next))
        assertFalse(first.rekeyControl(next))
        // A stream that begins in the call before, after the next one began.
        val late = rtcp.copyOf().also { it[4] = 0x44 }
        val wires = listOf(first.protectControl(rtcp)!!, second.protectControl(rtcp)!!, first.protectControl(rtcp)!!,
            first.protectControl(late)!!, second.protectControl(late)!!)
        assertEquals(listOf(1, 2, 3, 0, 1), wires.map { it[it.size - 5].toInt() })
        assertTrue(wires.all { it.copyOfRange(it.size - 4, it.size).contentEquals(byteArrayOf(0x20, 0, 0, 2)) })
    }

    /** However many SSRCs a session's calls receive, a stream sent keeps its index, and received ones their replay lists. */
    @Test fun manyReceivedStreamsLeaveTheSentOnesAlone() {
        val phone = CallProtection(csk, null, null)
        val server = CallProtection(csk, null, null)
        fun ssrc(n: Int) = rtcp.copyOf().also { it[4] = 0x50; it[7] = n.toByte() }
        for (n in 0 until 100) assertTrue(phone.unprotectControl(server.protectControl(ssrc(n))!!) != null)
        assertEquals(listOf(0, 1, 2), List(3) { phone.protectControl(rtcp)!!.let { w -> w[w.size - 5].toInt() } })
        val wire = server.protectControl(ssrc(99))!!
        assertTrue(phone.unprotectControl(wire) != null)
        assertNull(phone.unprotectControl(wire))
    }

    @Test fun protectedSdp() {
        val local = LocalVideoMedia("10.0.0.2", 20000, 20004, 20002, 111, 222, 333, protected = true, keyMgmt = "AAEC")
        val offer = McvideoSdp.offer(local)
        assertTrue(offer.contains("t=0 0\r\na=key-mgmt:mikey AAEC\r\nm=audio 20000 RTP/SAVP 96\r\n"))
        assertTrue(offer.contains("m=video 20004 RTP/SAVP 97\r\n"))
        val remote = McvideoSdp.remote(offer)
        assertTrue(remote.protected)
        assertEquals("AAEC", remote.keyMgmt)
        val clear = McvideoSdp.remote(McvideoSdp.offer(local.copy(protected = false, keyMgmt = null)))
        assertFalse(clear.protected); assertNull(clear.keyMgmt)
    }

    // TS 33.180 E.6.10 at every packet, by an injected clock: usable 1 s before the Expiry time, not from it on.
    private val expiry = 2_000_000_000L
    private fun dated(key: KeyMessage, type: Int, expiry: Long = this.expiry, status: Long = 1) =
        KeyMessage(key.key, key.random, key.csbId, key.ntpSeconds, KeyProperties(type, status, 0, expiry))
    private val rtcp = byteArrayOf(0x80.toByte(), 0xcc.toByte(), 0, 4, 0x12, 0x34, 0x56, 0x78) +
        "MCV0".toByteArray(Charsets.ISO_8859_1) + byteArrayOf(1, 2, 3, 4, 5, 6, 7, 8)

    @Test fun pckNotUsedPastItsExpiryTime() {
        var now = expiry - 1
        val key = dated(pck, 1)
        val caller = CallProtection.privateCall(null, key, localInitiator = true) { now }
        val called = CallProtection.privateCall(null, key, localInitiator = false) { now }
        val wire = caller.protectRtp(rtp)!!
        assertArrayEquals(rtp, called.unprotectRtp(wire))
        val next = caller.protectRtp(rtp.copyOf().also { it[3] = 2 })!!
        now = expiry
        assertNull(caller.protectRtp(rtp.copyOf().also { it[3] = 3 })) // not sent, never in the clear
        assertNull(called.unprotectRtp(next)) // dropped
        assertEquals(0, called.failures)
        // Expiry time 0, or no Key Parameters: the PCK never expires; a revoked one is not used.
        now = 4_000_000_000L
        assertTrue(CallProtection.privateCall(null, dated(pck, 1, expiry = 0), true) { now }.protectRtp(rtp) != null)
        assertTrue(CallProtection.privateCall(null, pck, true) { now }.protectRtp(rtp) != null)
        val revoked = dated(pck, 1, expiry = 0, status = 0)
        assertNull(CallProtection.privateCall(null, revoked, true) { now }.protectRtp(rtp))
    }

    @Test fun cskNotUsedPastItsExpiryTime() {
        var now = expiry - 1
        val key = dated(csk, 2)
        val phone = CallProtection(key, null, null, clock = { now })
        val server = CallProtection(key, null, null, clock = { now })
        val wire = phone.protectControl(rtcp)!!
        assertArrayEquals(rtcp, server.unprotectControl(wire))
        val next = phone.protectControl(rtcp)!!
        now = expiry
        assertNull(phone.protectControl(rtcp))
        assertNull(server.unprotectControl(next))
        assertArrayEquals(rtp, phone.protectRtp(rtp)) // media without a media key stays as configured (clear)
    }

    @Test fun gmkNotUsedPastItsExpiryTime() {
        var now = expiry - 1
        val clear = KeyMessage(ByteArray(16) { (64 + it).toByte() }, ByteArray(16) { (80 + it).toByte() }, 0x01234567,
            0)
        val gmk = dated(clear, 0)
        val alice = "sip:alice.mcvideo@mcx.test"
        val sender = CallProtection.Group(null, gmk, alice, { now }) { emptyList() }
        val receiver = CallProtection.Group(null, gmk, "sip:bob.mcvideo@mcx.test", { now }) { listOf(alice) }
        assertArrayEquals(rtp, receiver.unprotectRtp(sender.protectRtp(rtp)!!))
        val next = sender.protectRtp(rtp.copyOf().also { it[3] = 2 })!!
        now = expiry
        assertNull(sender.protectRtp(rtp.copyOf().also { it[3] = 3 }))
        assertNull(receiver.unprotectRtp(next))
        assertEquals(0, receiver.failures)
    }

    @Test fun groupMediaByTheSendersGukId() {
        val gmk = KeyMessage(ByteArray(16) { (64 + it).toByte() }, ByteArray(16) { (80 + it).toByte() }, 0x01234567, 0)
        val alice = "sip:alice.mcvideo@mcx.test"; val bob = "sip:bob.mcvideo@mcx.test"
        val sender = CallProtection.Group(csk, gmk, alice) { emptyList() }
        val receiver = CallProtection.Group(csk, gmk, bob) { listOf("sip:carol.mcvideo@mcx.test", alice) }
        val stranger = CallProtection.Group(csk, gmk, bob) { listOf("sip:carol.mcvideo@mcx.test") }
        val wire = sender.protectRtp(rtp)!!
        assertEquals(rtp.size + 16 + 8 + 4, wire.size) // tag, MKI (GMK-ID ‖ GUK-ID), ROC
        assertNull(stranger.unprotectRtp(wire)) // a sender it cannot name
        assertArrayEquals(rtp, receiver.unprotectRtp(wire))
        assertNull(receiver.unprotectRtp(wire)) // replay
    }

    /** MCPTT keys (CS-IDs 0/1, 4, 6) pair up, and never open MCVideo's (2/3, 5, 8) under the same key. */
    @Test fun mcpttKeysAreTheirOwn() {
        val caller = CallProtection.privateCall(csk, pck, localInitiator = true, mcvideo = false)
        val called = CallProtection.privateCall(csk, pck, localInitiator = false, mcvideo = false)
        val sent = caller.protectRtp(rtp)!!
        assertArrayEquals(rtp, called.unprotectRtp(sent))
        assertNull(CallProtection.privateCall(csk, pck, localInitiator = false).unprotectRtp(sent))
        val rtcp = byteArrayOf(0x80.toByte(), 0xcc.toByte(), 0, 4, 0x12, 0x34, 0x56, 0x78, 'M'.code.toByte(), 'C'.code.toByte(), 'P'.code.toByte(), 'T'.code.toByte(), 1, 2, 3, 4, 5, 6, 7, 8)
        val floor = CallProtection(csk, null, null, mcvideo = false).protectControl(rtcp)!!
        assertArrayEquals(rtcp, CallProtection(csk, null, null, mcvideo = false).unprotectControl(floor))
        assertNull(CallProtection(csk, null, null).unprotectControl(floor))
        val gmk = KeyMessage(ByteArray(16) { (64 + it).toByte() }, ByteArray(16) { (80 + it).toByte() }, 0x30000001, 0)
        val alice = "sip:alice@mcx.test"
        val sender = CallProtection.Group(null, gmk, alice, mcvideo = false) { emptyList() }
        val receiver = CallProtection.Group(null, gmk, "sip:bob@mcx.test", mcvideo = false) { listOf(alice) }
        assertArrayEquals(rtp, receiver.unprotectRtp(sender.protectRtp(rtp)!!))
    }
}
