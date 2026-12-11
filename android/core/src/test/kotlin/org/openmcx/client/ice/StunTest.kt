//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.ice

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The STUN messages of ICE connectivity checks ([Stun]): the four RFC 5769 test vectors decoded, their MESSAGE-INTEGRITY
 * and FINGERPRINT checked and reproduced; a built check round trip; damaged messages refused.
 */
class StunTest {
    private fun hex(text: String): ByteArray = text.split(Regex("\\s+")).filter { it.isNotEmpty() }.map { it.toInt(16).toByte() }.toByteArray()

    private val password = "VOkJxbRl1RmTxUk/WvJxBt"

    /** RFC 5769 §2.1: the sample request (username "evtj:h6vY", software "STUN test client"). */
    private val sampleRequest = hex("""
        00 01 00 58 21 12 a4 42 b7 e7 a7 01 bc 34 d6 86 fa 87 df ae
        80 22 00 10 53 54 55 4e 20 74 65 73 74 20 63 6c 69 65 6e 74
        00 24 00 04 6e 00 01 ff 80 29 00 08 93 2f f9 b1 51 26 3b 36
        00 06 00 09 65 76 74 6a 3a 68 36 76 59 20 20 20
        00 08 00 14 9a ea a7 0c bf d8 cb 56 78 1e f2 b5 b2 d3 f2 49 c1 b5 71 a2
        80 28 00 04 e5 7a 3b cf""")

    /** RFC 5769 §2.2: the sample IPv4 response (mapped address 192.0.2.1 port 32853). */
    private val sampleIpv4Response = hex("""
        01 01 00 3c 21 12 a4 42 b7 e7 a7 01 bc 34 d6 86 fa 87 df ae
        80 22 00 0b 74 65 73 74 20 76 65 63 74 6f 72 20
        00 20 00 08 00 01 a1 47 e1 12 a6 43
        00 08 00 14 2b 91 f5 99 fd 9e 90 c3 8c 74 89 f9 2a f9 ba 53 f0 6b e7 d7
        80 28 00 04 c0 7d 4c 96""")

    /** RFC 5769 §2.3: the sample IPv6 response (2001:db8:1234:5678:11:2233:4455:6677 port 32853). */
    private val sampleIpv6Response = hex("""
        01 01 00 48 21 12 a4 42 b7 e7 a7 01 bc 34 d6 86 fa 87 df ae
        80 22 00 0b 74 65 73 74 20 76 65 63 74 6f 72 20
        00 20 00 14 00 02 a1 47 01 13 a9 fa a5 d3 f1 79 bc 25 f4 b5 be d2 b9 d9
        00 08 00 14 a3 82 95 4e 4b e6 7b f1 17 84 c9 7c 82 92 c2 75 bf e3 ed 41
        80 28 00 04 c8 fb 0b 4c""")

    /** RFC 5769 §2.4: the sample request with long-term authentication (no FINGERPRINT). */
    private val sampleLongTermRequest = hex("""
        00 01 00 60 21 12 a4 42 78 ad 34 33 c6 ad 72 c0 29 da 41 2e
        00 06 00 12 e3 83 9e e3 83 88 e3 83 aa e3 83 83 e3 82 af e3 82 b9 00 00
        00 15 00 1c 66 2f 2f 34 39 39 6b 39 35 34 64 36 4f 4c 33 34 6f 4c 39 46 53 54 76 79 36 34 73 41
        00 14 00 0b 65 78 61 6d 70 6c 65 2e 6f 72 67 00
        00 08 00 14 f6 70 24 65 6d d6 4a 3e 02 b8 e0 71 2e 85 c9 a2 8c a8 96 66""")

    @Test fun rfc5769SampleRequest() {
        val m = Stun.decode(sampleRequest)
        assertNotNull("decoded, its FINGERPRINT matching", m); m!!
        assertEquals(StunClass.REQUEST, m.type)
        assertTrue(m.hasFingerprint && m.hasIntegrity)
        assertEquals("evtj:h6vY", m.username)
        assertEquals(0x6e0001ffL, m.priority)
        assertEquals(0x932ff9b151263b36uL.toLong(), m.iceControlled)
        assertNull(m.iceControlling)
        assertFalse(m.useCandidate)
        assertTrue(m.unknownRequired.isEmpty())
        assertTrue(Stun.checkIntegrity(sampleRequest, m, password))
        assertFalse(Stun.checkIntegrity(sampleRequest, m, "wrong"))
        // MESSAGE-INTEGRITY and FINGERPRINT reproduced from what precedes them.
        val rebuilt = Stun.appendFingerprint(Stun.appendIntegrity(sampleRequest.copyOf(76), Stun.shortTermKey(password)))
        assertArrayEquals(sampleRequest, rebuilt)
        assertTrue(Stun.isStun(sampleRequest))
    }

    @Test fun rfc5769SampleIpv4Response() {
        val m = Stun.decode(sampleIpv4Response)!!
        assertEquals(StunClass.SUCCESS, m.type)
        assertEquals(StunAddress.ipv4("192.0.2.1", 32853), m.xorMapped)
        assertTrue(Stun.checkIntegrity(sampleIpv4Response, m, password))
        assertArrayEquals(sampleIpv4Response,
            Stun.appendFingerprint(Stun.appendIntegrity(sampleIpv4Response.copyOf(48), Stun.shortTermKey(password))))
        // The XOR-MAPPED-ADDRESS as the builder writes it.
        val built = StunBuilder(StunClass.SUCCESS, m.transaction).xorMapped(StunAddress.ipv4("192.0.2.1", 32853)!!).finish(password)
        assertArrayEquals(sampleIpv4Response.copyOfRange(36, 48), built.copyOfRange(20, 32))
    }

    @Test fun rfc5769SampleIpv6Response() {
        val m = Stun.decode(sampleIpv6Response)!!
        assertEquals(StunClass.SUCCESS, m.type)
        val expected = java.net.InetAddress.getByName("2001:db8:1234:5678:11:2233:4455:6677").address
        assertEquals(StunAddress(expected, 32853), m.xorMapped)
        assertTrue(Stun.checkIntegrity(sampleIpv6Response, m, password))
        assertArrayEquals(sampleIpv6Response,
            Stun.appendFingerprint(Stun.appendIntegrity(sampleIpv6Response.copyOf(60), Stun.shortTermKey(password))))
        val built = StunBuilder(StunClass.SUCCESS, m.transaction).xorMapped(StunAddress(expected, 32853)).bytes()
        assertArrayEquals(sampleIpv6Response.copyOfRange(36, 60), built.copyOfRange(20, 44))
    }

    @Test fun rfc5769SampleRequestWithLongTermAuthentication() {
        val m = Stun.decode(sampleLongTermRequest)!!
        assertEquals("マトリックス", m.username)
        assertEquals("f//499k954d6OL34oL9FSTvy64sA", m.nonce)
        assertEquals("example.org", m.realm)
        assertFalse(m.hasFingerprint)
        // RFC 8489 §9.2.2: the key MD5(username:realm:password), the password after SASLprep ("TheMatrIX").
        val key = Stun.longTermKey(m.username!!, m.realm!!, "TheMatrIX")
        assertTrue(Stun.checkIntegrity(sampleLongTermRequest, m, key))
        assertArrayEquals(sampleLongTermRequest, Stun.appendIntegrity(sampleLongTermRequest.copyOf(92), key))
    }

    /** RFC 8445 §7.2.4: a check as the agent builds it reads back with every attribute; an error response too. */
    @Test fun aCheckRoundTrip() {
        val id = ByteArray(12) { (it + 1).toByte() }
        val bytes = StunBuilder(StunClass.REQUEST, id).username("peer:mine").priority(1845501695).iceControlling(0x0102030405060708)
            .useCandidate().finish("secret-password-of-24ch")
        val m = Stun.decode(bytes)!!
        assertArrayEquals(id, m.transaction)
        assertEquals("peer:mine", m.username)
        assertEquals(1845501695L, m.priority)
        assertTrue(m.useCandidate && m.hasFingerprint)
        assertEquals(0x0102030405060708L, m.iceControlling)
        assertTrue(Stun.checkIntegrity(bytes, m, "secret-password-of-24ch"))
        val error = Stun.decode(StunBuilder(StunClass.ERROR, id).error(487, "Role Conflict").finish("k"))!!
        assertEquals(StunClass.ERROR, error.type)
        assertEquals(487, error.errorCode)
        // A tie-breaker with the high bit set reads back unchanged (an unsigned 64-bit value).
        assertEquals(-2L, Stun.decode(StunBuilder(StunClass.REQUEST, id).iceControlled(-2L).finish(null as String?))!!.iceControlled)
    }

    /** RFC 8489 §6.3, §14.7: a damaged octet breaks the FINGERPRINT; a wrong length, cookie or method is no Binding message. */
    @Test fun damagedMessagesAreRefused() {
        assertNull(Stun.decode(sampleRequest.copyOf().also { it[30] = (it[30].toInt() xor 1).toByte() }))
        assertNull(Stun.decode(sampleRequest.copyOf(sampleRequest.size - 1)))
        assertNull(Stun.decode(sampleRequest.copyOf().also { it[1] = 0x03 })) // Allocate (RFC 8656)
        assertNull(Stun.decode(sampleRequest.copyOf().also { it[4] = 0 }))
        assertFalse(Stun.isStun(byteArrayOf(0x80.toByte(), 0x60) + ByteArray(30))) // RTP (RFC 7983)
        val unknown = byteArrayOf(0x00, 0x01, 0x00, 0x08, 0x21, 0x12, 0xa4.toByte(), 0x42) + ByteArray(12) + byteArrayOf(0x00, 0x33, 0x00, 0x04, 1, 2, 3, 4)
        assertEquals(listOf(0x0033), Stun.decode(unknown)!!.unknownRequired)
    }
}
