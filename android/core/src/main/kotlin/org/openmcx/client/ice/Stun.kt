//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.ice

import java.security.MessageDigest
import java.util.zip.CRC32
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

// The STUN messages of ICE connectivity checks (RFC 8489, which obsoletes RFC 5389, with the ICE attributes of RFC 8445
// §16.1): Binding requests, success and error responses and indications; short-term credentials (MESSAGE-INTEGRITY,
// HMAC-SHA1 keyed with the ICE password, RFC 8445 §7.2.2) and FINGERPRINT. As the OpenMCX server's src/media/stun.cpp,
// which the Linux client's ICE agent uses. The decoder also reads an IPv6 XOR-MAPPED-ADDRESS and NONCE and REALM (the
// RFC 5769 vectors), and [Stun.longTermKey] gives the key of long-term credentials (RFC 8489 §9.2.2, MD5); ICE uses
// neither. MESSAGE-INTEGRITY-SHA256 (RFC 8489 §14.6) is not written: RFC 8445 §7.2.2 keeps MESSAGE-INTEGRITY for checks.
//
// Specifications: RFC 8489, RFC 5389, RFC 8445, RFC 7983, RFC 5769 (test vectors).

/** RFC 8489 §5: the message classes of the Binding method. */
enum class StunClass(val code: Int) { REQUEST(0x0001), INDICATION(0x0011), SUCCESS(0x0101), ERROR(0x0111) }

/** A transport address: an IPv4 or IPv6 address (4 or 16 octets) and a port. */
data class StunAddress(val ip: ByteArray, val port: Int) {
    override fun equals(other: Any?): Boolean = other is StunAddress && other.port == port && other.ip.contentEquals(ip)
    override fun hashCode(): Int = ip.contentHashCode() * 31 + port
    val host: String get() = java.net.InetAddress.getByAddress(ip).hostAddress!!
    override fun toString(): String = "$host:$port"

    companion object {
        /** A numeric IPv4 address and port; null when the host is not one. */
        fun ipv4(host: String, port: Int): StunAddress? {
            val parts = host.split('.')
            if (parts.size != 4) return null
            val bytes = ByteArray(4)
            for ((i, p) in parts.withIndex()) {
                val v = p.toIntOrNull() ?: return null
                if (v !in 0..255 || p.isEmpty() || p.length > 3) return null
                bytes[i] = v.toByte()
            }
            return if (port in 0..65535) StunAddress(bytes, port) else null
        }
    }
}

/** A decoded message: the fields ICE uses, and where its integrity attribute lies for [Stun.checkIntegrity]. */
class StunMessage(
    val type: StunClass,
    val transaction: ByteArray,
    val username: String? = null,
    val priority: Long? = null,
    val useCandidate: Boolean = false,
    val iceControlling: Long? = null,
    val iceControlled: Long? = null,
    val xorMapped: StunAddress? = null,
    /** class * 100 + number */
    val errorCode: Int? = null,
    val realm: String? = null,
    val nonce: String? = null,
    /** Comprehension-required attributes (0x0000 to 0x7fff) this decoder does not know (RFC 8489 §6.3.1). */
    val unknownRequired: List<Int> = emptyList(),
    val hasIntegrity: Boolean = false,
    val hasFingerprint: Boolean = false,
    /** The octet where the MESSAGE-INTEGRITY attribute starts. */
    val integrityOffset: Int = 0,
)

object Stun {
    const val USERNAME = 0x0006
    const val MESSAGE_INTEGRITY = 0x0008
    const val ERROR_CODE = 0x0009
    const val UNKNOWN_ATTRIBUTES = 0x000a
    const val REALM = 0x0014
    const val NONCE = 0x0015
    const val XOR_MAPPED_ADDRESS = 0x0020
    const val PRIORITY = 0x0024
    const val USE_CANDIDATE = 0x0025
    const val SOFTWARE = 0x8022
    const val FINGERPRINT = 0x8028
    const val ICE_CONTROLLED = 0x8029
    const val ICE_CONTROLLING = 0x802a

    /** RFC 8489 §5: the magic cookie. */
    const val MAGIC_COOKIE = 0x2112a442
    private const val HEADER = 20
    private const val INTEGRITY_LENGTH = 20
    /** RFC 8489 §14.7: the CRC-32 is XORed with 0x5354554e. */
    private const val FINGERPRINT_XOR = 0x5354554eL
    /** RFC 8489 §14.8: the reason phrase is at most 128 characters. */
    private const val REASON_MAXIMUM = 128

    private fun read16(b: ByteArray, at: Int) = (b[at].toInt() and 0xff shl 8) or (b[at + 1].toInt() and 0xff)
    private fun read32(b: ByteArray, at: Int): Long = (read16(b, at).toLong() shl 16) or read16(b, at + 2).toLong()
    private fun read64(b: ByteArray, at: Int): Long = (read32(b, at) shl 32) or read32(b, at + 4)

    /**
     * RFC 7983 §7 with RFC 8489 §5: whether a datagram is a STUN message (first octet 0 to 3, the magic cookie), to tell
     * connectivity checks from RTP, RTCP and floor control on the same socket.
     */
    fun isStun(packet: ByteArray, length: Int = packet.size): Boolean =
        length >= HEADER && (packet[0].toInt() and 0xff) <= 3 && read32(packet, 4) == MAGIC_COOKIE.toLong()

    /** RFC 8489 §14.7 (ISO/IEC 13239): the CRC-32 XORed with 0x5354554e. */
    private fun fingerprint(bytes: ByteArray, length: Int): Long =
        CRC32().apply { update(bytes, 0, length) }.value xor FINGERPRINT_XOR

    // An empty key is padded with zeros to the block size (RFC 2104 §2), as one zero octet is; SecretKeySpec refuses none.
    private fun hmacSha1(bytes: ByteArray, key: ByteArray): ByteArray =
        Mac.getInstance("HmacSHA1").apply { init(SecretKeySpec(if (key.isEmpty()) ByteArray(1) else key, "HmacSHA1")) }.doFinal(bytes)

    /** RFC 8445 §7.2.2: the short-term key, the ICE password as octets (no SASLprep: ice-char only). */
    fun shortTermKey(password: String): ByteArray = password.toByteArray(Charsets.UTF_8)

    /** RFC 8489 §9.2.2 (MD5): the long-term key, MD5(username ":" realm ":" password) of the SASLprep'd values. */
    fun longTermKey(username: String, realm: String, password: String): ByteArray =
        MessageDigest.getInstance("MD5").digest("$username:$realm:$password".toByteArray(Charsets.UTF_8))

    /**
     * RFC 8489 §5, §6.3 and §14: decodes a datagram; null when it is not a well-formed STUN Binding message or its
     * FINGERPRINT (when present) does not match (§14.7). Attributes after MESSAGE-INTEGRITY are ignored, but FINGERPRINT.
     */
    fun decode(d: ByteArray, size: Int = d.size): StunMessage? {
        if (size < HEADER || (d[0].toInt() and 0xc0) != 0 || read32(d, 4) != MAGIC_COOKIE.toLong()) return null
        val length = read16(d, 2)
        if (length % 4 != 0 || HEADER + length != size) return null
        val type = StunClass.entries.firstOrNull { it.code == read16(d, 0) } ?: return null // another method than Binding
        val transaction = d.copyOfRange(8, 20)
        var username: String? = null; var priority: Long? = null; var useCandidate = false
        var controlling: Long? = null; var controlled: Long? = null; var mapped: StunAddress? = null
        var error: Int? = null; var realm: String? = null; var nonce: String? = null
        val unknown = mutableListOf<Int>()
        var hasIntegrity = false; var hasFingerprint = false; var integrityOffset = 0
        var at = HEADER
        while (at < size) {
            if (at + 4 > size) return null
            val attribute = read16(d, at)
            val len = read16(d, at + 2)
            val value = at + 4
            if (value + len > size) return null
            val next = value + (len + 3) / 4 * 4
            if (hasIntegrity && attribute != FINGERPRINT) { at = next; continue }
            when (attribute) {
                USERNAME -> username = String(d, value, len, Charsets.UTF_8)
                REALM -> realm = String(d, value, len, Charsets.UTF_8)
                NONCE -> nonce = String(d, value, len, Charsets.UTF_8)
                MESSAGE_INTEGRITY -> { if (len != INTEGRITY_LENGTH) return null; hasIntegrity = true; integrityOffset = at }
                ERROR_CODE -> { if (len < 4) return null; error = (d[value + 2].toInt() and 0x07) * 100 + (d[value + 3].toInt() and 0xff) }
                XOR_MAPPED_ADDRESS -> {
                    if (len < 8) return null
                    val port = read16(d, value + 2) xor (MAGIC_COOKIE ushr 16)
                    val family = d[value + 1].toInt()
                    // RFC 8489 §14.2: the address XORed with the cookie (IPv4), with the cookie and the transaction (IPv6).
                    val mask = byteArrayOf(0x21, 0x12, 0xa4.toByte(), 0x42) + transaction
                    if (family == 0x01 && len == 8) mapped = StunAddress(ByteArray(4) { (d[value + 4 + it].toInt() xor mask[it].toInt()).toByte() }, port)
                    else if (family == 0x02 && len == 20) mapped = StunAddress(ByteArray(16) { (d[value + 4 + it].toInt() xor mask[it].toInt()).toByte() }, port)
                }
                PRIORITY -> { if (len != 4) return null; priority = read32(d, value) }
                USE_CANDIDATE -> useCandidate = true
                ICE_CONTROLLING -> { if (len != 8) return null; controlling = read64(d, value) }
                ICE_CONTROLLED -> { if (len != 8) return null; controlled = read64(d, value) }
                FINGERPRINT -> {
                    // §14.7: the last attribute; the CRC over everything before it, the length covering it.
                    if (len != 4 || value + len != size) return null
                    if (fingerprint(d, at) != read32(d, value)) return null
                    hasFingerprint = true
                }
                UNKNOWN_ATTRIBUTES, SOFTWARE -> {}
                else -> if (attribute < 0x8000) unknown += attribute
            }
            at = next
        }
        return StunMessage(type, transaction, username, priority, useCandidate, controlling, controlled, mapped, error, realm,
            nonce, unknown, hasIntegrity, hasFingerprint, integrityOffset)
    }

    /**
     * RFC 8489 §14.5: whether the MESSAGE-INTEGRITY of a decoded datagram is the HMAC-SHA1 under [key] (the ICE password
     * for short-term credentials, [shortTermKey]); false when it has none. The length field is adjusted to end with it.
     */
    fun checkIntegrity(datagram: ByteArray, message: StunMessage, key: ByteArray): Boolean {
        if (!message.hasIntegrity) return false
        val covered = datagram.copyOf(message.integrityOffset)
        setLength(covered, message.integrityOffset + 4 + INTEGRITY_LENGTH - HEADER)
        val expected = hmacSha1(covered, key)
        val received = datagram.copyOfRange(message.integrityOffset + 4, message.integrityOffset + 4 + INTEGRITY_LENGTH)
        return MessageDigest.isEqual(expected, received)
    }

    fun checkIntegrity(datagram: ByteArray, message: StunMessage, password: String): Boolean =
        checkIntegrity(datagram, message, shortTermKey(password))

    private fun setLength(b: ByteArray, length: Int) { b[2] = (length ushr 8).toByte(); b[3] = length.toByte() }

    /** RFC 8489 §14.5: appends MESSAGE-INTEGRITY to an encoded message (exposed for the RFC 5769 vectors). */
    fun appendIntegrity(message: ByteArray, key: ByteArray): ByteArray {
        setLength(message, message.size + 4 + INTEGRITY_LENGTH - HEADER)
        val mac = hmacSha1(message, key)
        return message + byteArrayOf(0x00, 0x08, 0x00, INTEGRITY_LENGTH.toByte()) + mac
    }

    /** RFC 8489 §14.7: appends FINGERPRINT. */
    fun appendFingerprint(message: ByteArray): ByteArray {
        setLength(message, message.size + 8 - HEADER)
        val crc = fingerprint(message, message.size)
        return message + byteArrayOf(0x80.toByte(), 0x28, 0x00, 0x04) + u32(crc)
    }

    internal fun u16(v: Int) = byteArrayOf((v ushr 8).toByte(), v.toByte())
    internal fun u32(v: Long) = byteArrayOf((v ushr 24).toByte(), (v ushr 16).toByte(), (v ushr 8).toByte(), v.toByte())
    internal fun u64(v: Long) = u32(v ushr 32) + u32(v and 0xffffffffL)
}

/** Builds a message attribute by attribute; [finish] appends MESSAGE-INTEGRITY (when a key is given) and FINGERPRINT. */
class StunBuilder(type: StunClass, transaction: ByteArray) {
    private val out = java.io.ByteArrayOutputStream().apply {
        write(Stun.u16(type.code)); write(Stun.u16(0)); write(Stun.u32(Stun.MAGIC_COOKIE.toLong())); write(transaction)
    }
    private val transactionId = transaction.copyOf()

    private fun add(type: Int, value: ByteArray): StunBuilder {
        out.write(Stun.u16(type)); out.write(Stun.u16(value.size)); out.write(value)
        repeat((4 - value.size % 4) % 4) { out.write(0) } // RFC 8489 §14: padded to 32 bits
        return this
    }

    fun username(value: String) = add(Stun.USERNAME, value.toByteArray(Charsets.UTF_8))
    fun priority(value: Long) = add(Stun.PRIORITY, Stun.u32(value))
    fun useCandidate() = add(Stun.USE_CANDIDATE, ByteArray(0))
    fun iceControlling(tieBreaker: Long) = add(Stun.ICE_CONTROLLING, Stun.u64(tieBreaker))
    fun iceControlled(tieBreaker: Long) = add(Stun.ICE_CONTROLLED, Stun.u64(tieBreaker))
    fun software(value: String) = add(Stun.SOFTWARE, value.toByteArray(Charsets.UTF_8))

    /** RFC 8489 §14.2: the family, the port XORed with the cookie's high 16 bits, the address with the cookie (and the transaction, IPv6). */
    fun xorMapped(address: StunAddress): StunBuilder {
        val mask = Stun.u32(Stun.MAGIC_COOKIE.toLong()) + transactionId
        val ip = ByteArray(address.ip.size) { (address.ip[it].toInt() xor mask[it].toInt()).toByte() }
        return add(Stun.XOR_MAPPED_ADDRESS, byteArrayOf(0, if (address.ip.size == 4) 1 else 2) +
            Stun.u16(address.port xor (Stun.MAGIC_COOKIE ushr 16)) + ip)
    }

    /** RFC 8489 §14.8: the class (hundreds) and number, then the reason phrase. */
    fun error(code: Int, reason: String) =
        add(Stun.ERROR_CODE, byteArrayOf(0, 0, (code / 100).toByte(), (code % 100).toByte()) + reason.take(128).toByteArray())

    fun unknownAttributes(types: List<Int>) = add(Stun.UNKNOWN_ATTRIBUTES, types.fold(ByteArray(0)) { a, t -> a + Stun.u16(t) })

    fun bytes(): ByteArray = out.toByteArray().also { val l = it.size - 20; it[2] = (l ushr 8).toByte(); it[3] = l.toByte() }

    fun finish(key: ByteArray?): ByteArray {
        var b = bytes()
        if (key != null) b = Stun.appendIntegrity(b, key)
        return Stun.appendFingerprint(b)
    }

    fun finish(password: String?): ByteArray = finish(password?.let(Stun::shortTermKey))
}
