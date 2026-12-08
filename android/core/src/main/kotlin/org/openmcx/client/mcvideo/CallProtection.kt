//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.Mikey
import org.openmcx.client.security.SecureStream
import org.openmcx.client.security.SecurityMaterial
import org.openmcx.client.security.SrtpError
import org.openmcx.client.security.SrtpKeys

/**
 * The keys of one MCVideo call's packets (TS 24.281 4.7, TS 33.180 7 and 9.4): transmission control as
 * SRTCP under the user's CSK (CS-ID 8), and the audio and video as SRTP: a private call's under its PCK
 * (the initiator's streams on CS-ID 2, the receiver's on 3), a group call's under the group's GMK
 * ([Group]). One SRTP context per stream; a packet that fails to authenticate is dropped and creates no
 * context. Null keys leave those packets in the clear.
 *
 * TS 33.180 E.6.10: "The 'Expiry time' element shall define the time in UTC at which the associated key shall no
 * longer be used ... A value of 0 shall imply the key shall not expire." Each key ([csk], the media key [mediaKey],
 * the GMK of [Group]) is checked at every packet against [clock] (Unix seconds): past its Expiry time, or revoked
 * (E.6.9 Status bit 0), protect returns null (the packet is not sent) and unprotect returns null (dropped), never the
 * clear packet. A key without Key Parameters has no Expiry time. The call itself is left as it is.
 */
open class CallProtection(
    csk: KeyMessage?,
    private val sentMedia: SecurityMaterial?,
    private val receivedMedia: SecurityMaterial?,
    private val mediaKey: KeyMessage? = null,
    private val clock: () -> Long = unixNow,
    /** MCVideo (TS 33.180 CS-IDs 2/3, 5, 8) or MCPTT (CS-IDs 0/1, 4, 6), the service whose keys these are. */
    protected val mcvideo: Boolean = true,
) {
    /**
     * Floor or transmission control under a CSK: its SRTCP material and streams, by SSRC. The calls over one
     * pre-established session share one ([continueControl]), so every use is under the one lock.
     */
    private class Control(@Volatile var csk: KeyMessage, private val mcvideo: Boolean) {
        private var material = SrtpKeys.floorControl(csk, mcvideo = mcvideo)
        /** Every stream sent is kept: one made again would start at index 0 under the same key. */
        private val sent = HashMap<Long, SecureStream>()
        /** The streams received, the one unused for longest dropped beyond [RECEIVED_STREAMS]. */
        private val received = object : LinkedHashMap<Long, SecureStream>(16, 0.75f, true) {
            override fun removeEldestEntry(eldest: MutableMap.MutableEntry<Long, SecureStream>) = size > RECEIVED_STREAMS
        }

        @Synchronized fun protect(packet: ByteArray, ssrc: Long): ByteArray =
            sent.getOrPut(ssrc) { SecureStream(material, ssrc) }.protectRtcp(packet)

        /** A packet that fails to authenticate creates no stream. */
        @Synchronized fun unprotect(packet: ByteArray, ssrc: Long): ByteArray {
            val stream = received[ssrc] ?: SecureStream(material, ssrc)
            return stream.unprotectRtcp(packet).also { received[ssrc] = stream }
        }

        /** False when [next] is the CSK in use. With [goesOn] false the streams received end with the old key. */
        @Synchronized fun rekey(next: KeyMessage, goesOn: Boolean): Boolean {
            if (csk.csbId == next.csbId) {
                if (!csk.key.contentEquals(next.key) || !csk.random.contentEquals(next.random)) throw SrtpError("CSK ID collision")
                csk = next
                return false
            }
            // Derived first: a failure leaves the call's key and streams as they were.
            val derived = SrtpKeys.floorControl(next, mcvideo = mcvideo)
            if (!goesOn) received.clear()
            for (stream in sent.values + received.values) stream.rekey(derived)
            material = derived
            csk = next
            return true
        }
    }

    @Volatile private var control: Control? = csk?.let { Control(it, mcvideo) }
    /** The CSK of floor or transmission control, replaced by [rekeyControl]. */
    val csk: KeyMessage? get() = control?.csk
    private val sent = HashMap<Long, SecureStream>()
    private val received = HashMap<Long, SecureStream>()
    @Volatile var failures = 0
        protected set

    init {
        // The first cipher of a process can take most of a second to set up on a phone: do it now, at call setup,
        // rather than on the first packets (which would pile up and be lost meanwhile).
        warmUp()
    }

    open val protectsMedia get() = sentMedia != null
    val protectsControl get() = control != null

    /** Whether [key] may be used now (TS 33.180 E.6.9, E.6.10): not revoked and before a non-zero Expiry time. */
    protected fun inUse(key: KeyMessage?): Boolean {
        val p = key?.properties ?: return true
        return p.status and 1L != 0L && (p.expiry == 0L || clock() < p.expiry)
    }

    protected fun u32(p: ByteArray, at: Int) = if (p.size < at + 4) -1L else
        ((p[at].toLong() and 0xff) shl 24) or ((p[at + 1].toLong() and 0xff) shl 16) or ((p[at + 2].toLong() and 0xff) shl 8) or (p[at + 3].toLong() and 0xff)

    /** Run [action] on the stream [key] of [map], made by [create] if new and kept only if the packet passes. */
    protected fun <T> use(map: HashMap<Long, SecureStream>, key: Long, create: () -> SecureStream, action: (SecureStream) -> T): T? = synchronized(map) {
        val known = map[key]
        val stream = known ?: create()
        try {
            action(stream).also { if (known == null && map.size < 64) map[key] = stream }
        } catch (e: SrtpError) {
            failures++; null
        }
    }

    /** [action] on the stream of the SSRC at [at] in [packet], under [material]. */
    private fun <T> on(map: HashMap<Long, SecureStream>, material: SecurityMaterial, packet: ByteArray, at: Int, action: (SecureStream) -> T): T? {
        val ssrc = u32(packet, at)
        return use(map, ssrc, { SecureStream(material, ssrc) }, action)
    }

    open fun protectRtp(packet: ByteArray): ByteArray? = sentMedia?.let {
        if (!inUse(mediaKey)) null else on(sent, it, packet, 8) { s -> s.protectRtp(packet) }
    } ?: packet.takeIf { sentMedia == null }

    open fun unprotectRtp(packet: ByteArray): ByteArray? = receivedMedia?.let {
        if (!inUse(mediaKey)) null else on(received, it, packet, 8) { s -> s.unprotectRtp(packet) }
    } ?: packet.takeIf { receivedMedia == null }

    /** [action] under the control key; the packet itself without one, null when the key or the packet is refused. */
    private fun controlled(packet: ByteArray, action: Control.(ByteArray, Long) -> ByteArray): ByteArray? {
        val held = control ?: return packet
        if (!inUse(held.csk)) return null
        return try { held.action(packet, u32(packet, 4)) } catch (e: SrtpError) { failures++; null }
    }

    fun protectControl(packet: ByteArray): ByteArray? = controlled(packet) { p, ssrc -> protect(p, ssrc) }

    fun unprotectControl(packet: ByteArray): ByteArray? = controlled(packet) { p, ssrc -> unprotect(p, ssrc) }

    /**
     * TS 24.379 and TS 24.281 clause 7.2.5 with TS 33.180 clause 9.4.6: the user's CSK changed (a key download, clause
     * 9.2.1.4, or the client's own upload in a service authorisation, TS 24.379 clause 7.2.2 step 3) while this call
     * goes on: its floor or transmission control goes on under [next] (TS 33.180 clause 9.2.1.4: "use the new CSK for
     * uplink signaling"), as the server re-keys its side. RFC 3711 section 3.4: each stream of the call, in either
     * direction, keeps its SRTCP index and replay list under the new master key ([SecureStream.rekey]); a stream that
     * starts later starts at index 0 under it. Only one floor key is held: packets in flight under the old MKI are
     * dropped (as the Linux client's ProtectedCall::set_floor). A re-delivery of the same CSK-ID only updates its
     * properties. Nothing changes for a call without protected floor control. False when nothing was re-keyed.
     *
     * [goesOn] false: for a pre-established session no call is over. The server may then start its streams anew under
     * the new CSK (those of no call end with the old key: libmcx ProtectedCall::set_floor), so the replay lists go; a
     * packet under the old key cannot be replayed under the new one. This client's own indexes still go on.
     */
    fun rekeyControl(next: KeyMessage, goesOn: Boolean = true): Boolean = control?.rekey(next, goesOn) ?: false

    /**
     * This call's floor or transmission control goes on from [previous]'s, on the same media (the pre-established
     * session it is over): the SSRCs are the same, so under the CSK each stream keeps its SRTCP index and replay list
     * (RFC 3711 section 3.4; RFC 7714 section 8.4: no index is used twice under a key). From here on the two share one
     * state, re-keyed to this call's CSK if that is another: a last packet of the call before takes an index of its own.
     * Called before the first packet of this call.
     */
    fun continueControl(previous: CallProtection) {
        val held = previous.control ?: return
        val own = control ?: return
        if (held === own) return
        held.rekey(own.csk, goesOn = false)
        control = held
    }

    /**
     * A group call under the group's GMK (TS 33.180 7.3, E.3.2), [gmk] carrying the GMK-ID: each sender's
     * streams keyed by its GUK-ID on CS-ID 5, MKI GMK-ID ‖ GUK-ID and the ROC in every packet. A received
     * packet's sender is the one of [senders] (the transmitter first) whose GUK-ID its MKI carries.
     */
    class Group(
        csk: KeyMessage?,
        private val gmk: KeyMessage,
        own: String,
        clock: () -> Long = unixNow,
        mcvideo: Boolean = true,
        private val senders: () -> Collection<String>,
    ) :
        CallProtection(csk, null, null, gmk, clock, mcvideo) {
        private val sentMaterial = SrtpKeys.groupCall(gmk, gmk.csbId, SrtpKeys.gukId(gmk.key, gmk.csbId, own), mcvideo = mcvideo)
        private val sent = HashMap<Long, SecureStream>()
        private val received = HashMap<Long, SecureStream>()
        private val gukOf = HashMap<String, Long>()
        private val materials = HashMap<Long, SecurityMaterial>()
        override val protectsMedia get() = true
        val gmkId get() = gmk.csbId

        override fun protectRtp(packet: ByteArray): ByteArray? {
            if (!inUse(gmk)) return null
            val ssrc = u32(packet, 8)
            return use(sent, ssrc, { SecureStream(sentMaterial, ssrc) }) { it.protectRtp(packet) }
        }

        override fun unprotectRtp(packet: ByteArray): ByteArray? {
            if (!inUse(gmk)) return null
            if (packet.size < 12 + 16 + 12) { failures++; return null }
            val mki = packet.size - 12
            if (u32(packet, mki) != gmk.csbId) { failures++; return null }
            val guk = u32(packet, mki + 4)
            val known = synchronized(gukOf) { senders().any { s -> gukOf.getOrPut(s) { SrtpKeys.gukId(gmk.key, gmk.csbId, s) } == guk } }
            if (!known) { failures++; return null }
            val material = synchronized(materials) { materials.getOrPut(guk) { SrtpKeys.groupCall(gmk, gmk.csbId, guk, mcvideo = mcvideo) } }
            val ssrc = u32(packet, 8)
            // One context per sender and SSRC.
            return use(received, ssrc xor (guk shl 32), { SecureStream(material, ssrc) }) { it.unprotectRtp(packet) }
        }
    }

    companion object {
        private const val RECEIVED_STREAMS = 64

        /** The clock of the key times: Unix seconds. */
        val unixNow: () -> Long = { Mikey.nowNtp() - Mikey.NTP_EPOCH }

        @Volatile private var warm = false

        /** Load and exercise AES-GCM and the key derivation once per process. */
        fun warmUp() {
            if (warm) return
            val material = SecurityMaterial(ByteArray(16), ByteArray(12), byteArrayOf(0, 0, 0, 1), media = true)
            val packet = byteArrayOf(0x80.toByte(), 0x60, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 2, 3, 4)
            SecureStream(material, 1).unprotectRtp(SecureStream(material, 1).protectRtp(packet))
            warm = true
        }

        /** A private (one-to-one) call under [pck], whose initiator we are or not. */
        fun privateCall(csk: KeyMessage?, pck: KeyMessage, localInitiator: Boolean, mcvideo: Boolean = true,
                        clock: () -> Long = unixNow) =
            CallProtection(
                csk,
                SrtpKeys.privateCall(pck, fromInitiator = localInitiator, mcvideo = mcvideo),
                SrtpKeys.privateCall(pck, fromInitiator = !localInitiator, mcvideo = mcvideo),
                pck,
                clock,
                mcvideo,
            )
    }
}
