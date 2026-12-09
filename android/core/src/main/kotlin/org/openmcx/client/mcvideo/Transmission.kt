//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import org.openmcx.client.media.RtcpApp
import org.openmcx.client.media.RtcpAppError
import java.nio.ByteBuffer

class TransmissionCodecError(message: String) : Exception(message)

/**
 * MCVideo transmission control message types (TS 24.581 §9.2.2.1): the APP name (MCV0 from the
 * participant, MCV1 from the server, MCV2 from either) and the subtype's low four bits.
 */
enum class TxType(val appName: String, val subtype: Int) {
    REQUEST("MCV0", 0), RELEASE("MCV0", 2), QUEUE_POSITION_REQUEST("MCV0", 3), RECEIVE_MEDIA_REQUEST("MCV0", 4),
    REMOTE_REQUEST("MCV0", 7), REMOTE_CANCEL_REQUEST("MCV0", 8),
    GRANTED("MCV1", 0), REJECTED("MCV1", 1), TAKEN("MCV1", 2), ARBITRATION_RELEASE("MCV1", 3), REVOKED("MCV1", 4),
    QUEUE_POSITION_INFO("MCV1", 5), MEDIA_TRANSMISSION_NOTIFICATION("MCV1", 6), RECEIVE_MEDIA_RESPONSE("MCV1", 7),
    MEDIA_RECEPTION_NOTIFICATION("MCV1", 8), CANCEL_REQUEST_NOTIFY("MCV1", 10), REMOTE_RESPONSE("MCV1", 11),
    REMOTE_CANCEL_RESPONSE("MCV1", 12), RECEPTION_OVERRIDE_NOTIFICATION("MCV1", 13), END_NOTIFY("MCV1", 14), IDLE("MCV1", 15),
    END_REQUEST("MCV2", 0), END_RESPONSE("MCV2", 1), RECEPTION_END_REQUEST("MCV2", 2), RECEPTION_END_RESPONSE("MCV2", 3),
    ACK("MCV2", 4);

    val fromServer get() = appName != "MCV0"

    companion object {
        fun of(appName: String, subtype: Int) = entries.firstOrNull { it.appName == appName && it.subtype == subtype }
    }
}

/** Field IDs (TS 24.581 table 9.2.3.1-1; the TS 24.380 numbers where shared, Video SSRC 23). */
object TxField {
    const val PRIORITY = 0
    const val DURATION = 1
    const val REJECT_CAUSE = 2
    const val QUEUE_INFO = 3
    const val TRANSMITTING_USER_ID = 4
    const val PERMISSION_TO_REQUEST = 5
    const val USER_ID = 6
    const val QUEUE_SIZE = 7
    const val MESSAGE_SEQUENCE = 8
    const val QUEUED_USER_ID = 9
    const val SOURCE = 10
    const val MESSAGE_TYPE = 12
    const val INDICATOR = 13
    const val AUDIO_SSRC = 14
    const val RESULT = 15
    const val MESSAGE_NAME = 16
    const val OVERRIDING_ID = 17
    const val OVERRIDDEN_ID = 18
    const val RECEPTION_PRIORITY = 19
    const val GROUP_IDENTITY = 20
    const val FUNCTIONAL_ALIAS = 21
    const val RECEPTION_MODE = 22
    const val VIDEO_SSRC = 23
}

/**
 * The Transmission Indicator field's bits (TS 24.581 §9.2.3.11, table 9.2.3.11-2): A normal call, B broadcast group
 * call, C system call, D emergency call, E imminent peril call.
 */
object TxIndicator {
    const val NORMAL = 0x8000
    const val BROADCAST = 0x4000
    const val SYSTEM = 0x2000
    const val EMERGENCY = 0x1000
    const val IMMINENT_PERIL = 0x0800

    /**
     * §6.2.4.3.2 step 2b and §6.2.5.3.3 step 1b: the indicator a Transmission Request or Receive Media Request of a
     * broadcast group call, emergency call or imminent peril call carries ("indicating the relevant call types"), from the
     * call's [priority] (`normal`, `emergency` or `imminent`) and [broadcast]; 0 (no field) for any other call.
     */
    fun of(priority: String, broadcast: Boolean = false): Int =
        (if (broadcast) BROADCAST else 0) or when (priority) { "emergency" -> EMERGENCY; "imminent" -> IMMINENT_PERIL; else -> 0 }
}

/** One transmission control message (TS 24.581 §9.2): an RTCP APP packet. */
data class TransmissionMessage(
    val type: TxType,
    val ssrc: Long,
    val ackRequired: Boolean = false,
    val fields: List<Pair<Int, ByteArray>> = emptyList(),
) {
    fun field(id: Int): ByteArray? = fields.firstOrNull { it.first == id }?.second
    private fun u16(id: Int): Int? = field(id)?.takeIf { it.size >= 2 }?.let { ((it[0].toInt() and 0xff) shl 8) or (it[1].toInt() and 0xff) }
    private fun ssrcField(id: Int): Long? = field(id)?.takeIf { it.size >= 4 }?.let { ByteBuffer.wrap(it, 0, 4).int.toLong() and 0xffffffffL }

    val durationSeconds: Int? get() = u16(TxField.DURATION)
    val rejectCause: Int? get() = u16(TxField.REJECT_CAUSE)
    val rejectText: String? get() = field(TxField.REJECT_CAUSE)?.takeIf { it.size > 2 }?.let { String(it, 2, it.size - 2) }
    val sequence: Int? get() = u16(TxField.MESSAGE_SEQUENCE)
    val audioSsrc: Long? get() = ssrcField(TxField.AUDIO_SSRC)
    val videoSsrc: Long? get() = ssrcField(TxField.VIDEO_SSRC)
    val transmittingUser: String? get() = field(TxField.TRANSMITTING_USER_ID)?.let { String(it, Charsets.UTF_8) }
    val userId: String? get() = field(TxField.USER_ID)?.let { String(it, Charsets.UTF_8) }
    /** The Result field (§9.2.3.17): true when a remote transmission is done, or a Receive Media Request granted. */
    val result: Boolean? get() = field(TxField.RESULT)?.firstOrNull()?.let { it.toInt() == 1 }
    /** The Permission to Request the Transmission field: true for '1' (§9.2.3.7). */
    val permissionToRequest: Boolean? get() = u16(TxField.PERMISSION_TO_REQUEST)?.let { it == 1 }
    /** The Transmission Indicator field's bits (§9.2.3.11). */
    val indicator: Int? get() = u16(TxField.INDICATOR)
    /** The Queue Position Info field's position (§9.2.3.4: the queue position, then the queue priority). */
    val queuePosition: Int? get() = field(TxField.QUEUE_INFO)?.firstOrNull()?.let { it.toInt() and 0xff }
    /** The Functional Alias of the transmitting user (§9.2.3.21). */
    val functionalAlias: String? get() = field(TxField.FUNCTIONAL_ALIAS)?.let { String(it, Charsets.UTF_8) }
    /** The Reception Mode field: true for '0', the receiver may receive at once (automatic reception, §9.2.3.22). */
    val automaticReception: Boolean? get() = u16(TxField.RECEPTION_MODE)?.let { it == 0 }

    fun encode(): ByteArray {
        if (ackRequired && type == TxType.ACK) throw TransmissionCodecError("an ack cannot ask for an ack")
        return RtcpApp((if (ackRequired) 0x10 else 0) or type.subtype, ssrc, type.appName, fields).encode()
    }

    override fun toString(): String = "${type.name}${if (ackRequired) " (ack)" else ""} ssrc=%08x %s".format(ssrc,
        fields.joinToString(" ") { (id, v) -> "$id=" + v.joinToString("") { "%02x".format(it) } })

    override fun equals(other: Any?) = other is TransmissionMessage && type == other.type && ssrc == other.ssrc &&
        ackRequired == other.ackRequired && fields.size == other.fields.size &&
        fields.zip(other.fields).all { (a, b) -> a.first == b.first && a.second.contentEquals(b.second) }
    override fun hashCode() = type.hashCode() * 31 + ssrc.hashCode()

    companion object {
        /** The APP names of transmission control (§9.1.2). */
        private val NAMES = setOf("MCV0", "MCV1", "MCV2")

        /**
         * A received message. §9.1.4: one with an unknown subtype is refused (step 1, the whole message ignored); a
         * syntactically incorrect field is left out and the rest of the message used (step 3).
         */
        fun decode(data: ByteArray, length: Int = data.size): TransmissionMessage {
            val app = try { RtcpApp.decode(data, length) } catch (e: RtcpAppError) { throw TransmissionCodecError(e.message ?: "bad packet") }
            if (app.name !in NAMES) throw TransmissionCodecError("APP name ${app.name} is not MCVideo transmission control")
            val type = TxType.of(app.name, app.subtype and 0x0f) ?: throw TransmissionCodecError("unknown or void subtype ${app.subtype and 0x0f} of ${app.name}")
            val ack = app.subtype and 0x10 != 0
            if (ack && type == TxType.ACK) throw TransmissionCodecError("an ack cannot ask for an ack")
            return TransmissionMessage(type, app.ssrc, ack, app.fields.filter { (id, value) -> validField(id, value) })
        }

        /** Whether a field's value is coded as §9.2.3 says; unspecified fields are carried as they are (§9.1.4 step 2). */
        private fun validField(id: Int, value: ByteArray): Boolean = when (id) {
            // §9.2.3.2, §9.2.3.19: the priority and eight spare bits set to zero.
            TxField.PRIORITY, TxField.RECEPTION_PRIORITY -> value.size == 2 && value[1].toInt() == 0
            TxField.DURATION, TxField.QUEUE_INFO, TxField.QUEUE_SIZE, TxField.MESSAGE_SEQUENCE, TxField.SOURCE, TxField.INDICATOR -> value.size == 2
            // §9.2.3.7, §9.2.3.22: two octets, '0' or '1'.
            TxField.PERMISSION_TO_REQUEST, TxField.RECEPTION_MODE -> value.size == 2 && value[0].toInt() == 0 && value[1].toInt() in 0..1
            TxField.REJECT_CAUSE -> value.size >= 2
            // §9.2.3.17: '0' or '1', and spare bits.
            TxField.RESULT -> value.size == 2 && value[0].toInt() in 0..1 && value[1].toInt() == 0
            TxField.TRANSMITTING_USER_ID, TxField.USER_ID, TxField.QUEUED_USER_ID, TxField.OVERRIDING_ID, TxField.OVERRIDDEN_ID,
            TxField.GROUP_IDENTITY, TxField.FUNCTIONAL_ALIAS -> value.isNotEmpty()
            TxField.AUDIO_SSRC, TxField.VIDEO_SSRC -> value.size == 6 && value[4].toInt() == 0 && value[5].toInt() == 0
            // §9.2.3.10: "000", the five bits of the subtype with the first one zero, and spare bits.
            TxField.MESSAGE_TYPE -> value.size == 2 && value[0].toInt() in 0..0x0f && value[1].toInt() == 0
            // §9.2.3.18: the name (MCV0 to MCV2) and 16 spare bits.
            TxField.MESSAGE_NAME -> value.size == 6 && String(value, 0, 4, Charsets.ISO_8859_1) in NAMES && value[4].toInt() == 0 && value[5].toInt() == 0
            else -> true
        }

        fun u16(value: Int) = byteArrayOf((value shr 8).toByte(), value.toByte())

        /** An SSRC field: four octets of SSRC and two spare (§9.2.3.15, §9.2.3.24). */
        fun ssrcValue(ssrc: Long) = byteArrayOf((ssrc shr 24).toByte(), (ssrc shr 16).toByte(), (ssrc shr 8).toByte(), ssrc.toByte(), 0, 0)

        /**
         * Transmission Request (§9.2.4), optionally with a priority (§6.2.4.3.2 step 2a) and the Transmission Indicator
         * [indicator] of a broadcast, emergency or imminent peril call (step 2b, [TxIndicator]; 0 leaves it out).
         */
        fun request(ssrc: Long, priority: Int? = null, indicator: Int = 0) =
            TransmissionMessage(TxType.REQUEST, ssrc, fields = listOfNotNull(priority?.let { TxField.PRIORITY to byteArrayOf(it.toByte(), 0) },
                indicatorField(indicator)))

        private fun indicatorField(indicator: Int) = indicator.takeIf { it != 0 }?.let { TxField.INDICATOR to u16(it) }

        fun release(ssrc: Long) = TransmissionMessage(TxType.RELEASE, ssrc)

        /** Transmission end request (§9.2.20): the participant ends its transmission or withdraws its request (§6.2.4.5.3). */
        fun endRequest(ssrc: Long) = TransmissionMessage(TxType.END_REQUEST, ssrc)

        /** Remote Transmission (cancel) request (§9.2.22, §9.2.24) naming [user]; the Remote ID has no field and is left out. */
        fun remote(ssrc: Long, user: String, start: Boolean) = TransmissionMessage(
            if (start) TxType.REMOTE_REQUEST else TxType.REMOTE_CANCEL_REQUEST, ssrc, fields = listOf(TxField.USER_ID to user.toByteArray()))

        /**
         * Receive Media Request (§9.2.14): accept a notified transmission; with a Reception Priority field (§9.2.3.19,
         * the priority then a spare octet, as the Transmission Priority) when [receptionPriority] is given (§6.2.5.3.3 step
         * 1a), and with the Transmission Indicator [indicator] of a broadcast, emergency or imminent peril call (step 1b).
         */
        fun receiveMedia(ssrc: Long, receptionPriority: Int? = null, indicator: Int = 0) = TransmissionMessage(TxType.RECEIVE_MEDIA_REQUEST, ssrc,
            fields = listOfNotNull(receptionPriority?.let { TxField.RECEPTION_PRIORITY to byteArrayOf(it.toByte(), 0) }, indicatorField(indicator)))

        /**
         * Media reception end request or response (§9.2.26, §9.2.27) naming the stream received: the User ID of the
         * Transmitting User, its Audio SSRC and its Video SSRC (§6.2.5.5.3 step 1b), each left out when unknown.
         */
        fun receptionEnd(type: TxType, ssrc: Long, user: String?, audioSsrc: Long?, videoSsrc: Long?): TransmissionMessage {
            require(type == TxType.RECEPTION_END_REQUEST || type == TxType.RECEPTION_END_RESPONSE) { "not a media reception end message" }
            return naming(type, ssrc, user, audioSsrc, videoSsrc)
        }

        /** Transmission end response (§9.2.21) naming the user whose transmission ends and its SSRCs, each left out when unknown. */
        fun endResponse(ssrc: Long, user: String?, audioSsrc: Long?, videoSsrc: Long?) = naming(TxType.END_RESPONSE, ssrc, user, audioSsrc, videoSsrc)

        private fun naming(type: TxType, ssrc: Long, user: String?, audioSsrc: Long?, videoSsrc: Long?) = TransmissionMessage(type, ssrc, fields = listOfNotNull(
            user?.takeIf { it.isNotEmpty() }?.let { TxField.TRANSMITTING_USER_ID to it.toByteArray() },
            audioSsrc?.let { TxField.AUDIO_SSRC to ssrcValue(it) },
            videoSsrc?.let { TxField.VIDEO_SSRC to ssrcValue(it) }))

        /** Transmission control ack (§9.2.31) for [type]: from the participant (Source '0'), with the name and type acknowledged. */
        fun ack(ssrc: Long, type: TxType) = TransmissionMessage(TxType.ACK, ssrc, fields = listOf(TxField.SOURCE to u16(0),
            TxField.MESSAGE_NAME to type.appName.toByteArray() + byteArrayOf(0, 0), TxField.MESSAGE_TYPE to byteArrayOf(type.subtype.toByte(), 0)))
    }
}
