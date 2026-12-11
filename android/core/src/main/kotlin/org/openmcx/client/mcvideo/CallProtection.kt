//
// OpenMCS Licence Information : AGPL-3.0-or-later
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
     *
     * Re-keying ([addGroupKey]): a new GMK of the group received during the call (TS 33.180 §5.7.2, the GMS's GKTP
     * NOTIFY, TS 24.481 §6.3.13.3.3) is held with the earlier ones. TS 33.180 §5.7.1: "the MC client shall use the
     * active GMK with the most recent Activation Time (as defined in Clause E.6.4) when encrypting group media"; E.6.4:
     * the Activation time is when the key "is to be made active for transmission" (0: the I_MESSAGE's timestamp). So
     * this client sends under the GMK whose Activation time is the latest one reached, checked at every packet: a key
     * ahead of its time waits for it. Received media is opened under the GMK its MKI names (§7.4.2: "To identify the
     * security context from the media stream, a SRTP Master Key Identifier (MKI) is required"), any GMK of the group
     * held and in use (E.6.9, E.6.10): packets of a sender still under the old key, or already under the new one, are
     * read alike. Each GMK has its own streams (one SRTP master key each, RFC 3711 §3.2.1). Floor control, under the
     * CSK, is not touched.
     */
    class Group(
        csk: KeyMessage?,
        private val gmk: KeyMessage,
        private val own: String,
        clock: () -> Long = unixNow,
        mcvideo: Boolean = true,
        private val senders: () -> Collection<String>,
    ) :
        CallProtection(csk, null, null, gmk, clock, mcvideo) {
        private val now = clock

        /** One GMK's SRTP state (TS 33.180 §7.4.2): its streams and the per-sender materials derived from it. */
        private inner class Epoch(@Volatile var key: KeyMessage) {
            val sentMaterial = SrtpKeys.groupCall(key, key.csbId, SrtpKeys.gukId(key.key, key.csbId, own), mcvideo = mcvideo)
            val sent = HashMap<Long, SecureStream>()
            val received = HashMap<Long, SecureStream>()
            val gukOf = HashMap<String, Long>()
            val materials = HashMap<Long, SecurityMaterial>()
            /** TS 33.180 E.6.4: the Activation time, Unix seconds; 0 is the I_MESSAGE's timestamp. */
            val activation get() = key.properties?.activation?.takeIf { it != 0L } ?: (key.ntpSeconds - Mikey.NTP_EPOCH)
        }

        /** The GMKs held for the call, by GMK-ID; the first is [gmk]. */
        private val epochs = LinkedHashMap<Long, Epoch>().apply { put(gmk.csbId, Epoch(gmk)) }
        override val protectsMedia get() = true

        /** The GMK-ID media is sent under now. */
        val gmkId get() = sending().key.csbId

        /** The GMK-IDs held for the call. */
        val gmkIds: List<Long> get() = synchronized(epochs) { epochs.keys.toList() }

        /**
         * The GMK to send under (TS 33.180 §5.7.1): of those in use, the one with the most recent Activation time
         * reached; the call's first GMK while none is.
         */
        private fun sending(): Epoch = synchronized(epochs) {
            val at = now()
            epochs.values.filter { it.activation <= at && inUse(it.key) }.maxByOrNull { it.activation } ?: epochs.getValue(gmk.csbId)
        }

        /**
         * A GMK of the call's group received during the call (TS 33.180 §5.7.2): held with the others, used to send from
         * its Activation time and to receive at once. A re-delivery of a GMK-ID held only updates its key parameters
         * (a revocation or a new Expiry time); one with other key material is refused (SrtpError). Expired or revoked
         * GMKs are dropped, the newest kept up to [EPOCHS]. True when the GMK is new to the call.
         */
        fun addGroupKey(key: KeyMessage): Boolean = synchronized(epochs) {
            val held = epochs[key.csbId]
            if (held != null) {
                if (!held.key.key.contentEquals(key.key) || !held.key.random.contentEquals(key.random)) throw SrtpError("GMK ID collision")
                held.key = key
                return false
            }
            if (key.purpose != 0) throw SrtpError("not a GMK-ID (purpose tag ${key.purpose})")
            val epoch = Epoch(key)
            epochs.values.removeAll { it.key !== gmk && !inUse(it.key) }
            epochs[key.csbId] = epoch
            while (epochs.size > EPOCHS) {
                val oldest = epochs.values.filter { it !== epoch && it !== sending() }.minByOrNull { it.activation } ?: break
                epochs.remove(oldest.key.csbId)
            }
            true
        }

        override fun protectRtp(packet: ByteArray): ByteArray? {
            val epoch = sending()
            if (!inUse(epoch.key)) return null
            val ssrc = u32(packet, 8)
            return use(epoch.sent, ssrc, { SecureStream(epoch.sentMaterial, ssrc) }) { it.protectRtp(packet) }
        }

        override fun unprotectRtp(packet: ByteArray): ByteArray? {
            if (packet.size < 12 + 16 + 12) { failures++; return null }
            val mki = packet.size - 12
            val epoch = synchronized(epochs) { epochs[u32(packet, mki)] }
            if (epoch == null) { if (!inUse(gmk)) return null; failures++; return null }
            val key = epoch.key
            if (!inUse(key)) return null
            val guk = u32(packet, mki + 4)
            val known = synchronized(epoch.gukOf) { senders().any { s -> epoch.gukOf.getOrPut(s) { SrtpKeys.gukId(key.key, key.csbId, s) } == guk } }
            if (!known) { failures++; return null }
            val material = synchronized(epoch.materials) { epoch.materials.getOrPut(guk) { SrtpKeys.groupCall(key, key.csbId, guk, mcvideo = mcvideo) } }
            val ssrc = u32(packet, 8)
            // One context per sender and SSRC.
            return use(epoch.received, ssrc xor (guk shl 32), { SecureStream(material, ssrc) }) { it.unprotectRtp(packet) }
        }
    }

    companion object {
        /**
         * A STUN message (RFC 7983 §7: first byte 0-3; RFC 8489 §5: the magic cookie): an ICE connectivity check the
         * server sends to the session's ports (TS 24.379 §4.9, RFC 8445), which this client does not answer. Not SRTP or
         * SRTCP, so not a packet failing authentication (TS 24.380 §13.3.3): dropped before the protection sees it.
         */
        fun isStun(packet: ByteArray, length: Int = packet.size): Boolean =
            length >= 20 && (packet[0].toInt() and 0xff) < 4 && packet[4] == 0x21.toByte() && packet[5] == 0x12.toByte() &&
                packet[6] == 0xa4.toByte() && packet[7] == 0x42.toByte()

        private const val RECEIVED_STREAMS = 64
        /** The GMKs one group call holds at most (several overlap during a key change, TS 33.180 §5.7.1). */
        private const val EPOCHS = 8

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
