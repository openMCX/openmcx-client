//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.openmcx.client.media.AmrWb
import org.openmcx.client.sdp.MediaDescription
import org.openmcx.client.sdp.SessionDescription
import java.security.SecureRandom

class SdpNegotiationError(message: String) : Exception(message)

/**
 * Our media endpoint: the address and ports we receive on, and our floor SSRC. Without [floorControl] (a private call
 * without floor control, TS 24.379 §11.1.2) there is no floor stream, and the SDP announces [audioSsrc], the SSRC
 * our speech is sent with, which the server checks.
 */
data class LocalMedia(val address: String, val audioPort: Int, val floorPort: Int, val floorSsrc: Long,
                      val floorControl: Boolean = true, val audioSsrc: Long = 0,
                      /** We support queued floor requests (`mc_queueing`, TS 24.380 §14.2.2). */
                      val queueing: Boolean = false,
                      /** SRTP media (RTP/SAVP, TS 33.180 7.4/7.5, RFC 3711) and, for a private call, the PCK's
                       *  MIKEY-SAKKE I_MESSAGE in a=key-mgmt (RFC 4567; TS 24.379 §6.2.1 step 4 b)). */
                      val protected: Boolean = false, val keyMgmt: String? = null,
                      /**
                       * The offer is an implicit floor request ("mc_implicit_request", TS 24.380 §14.2.5): only in the
                       * initial INVITE's offer (§14.5); with it the speech SSRC [audioSsrc] is announced in a=ssrc, so
                       * that the answer can return it in "mc_ssrc" (§14.3.6).
                       */
                      val implicitRequest: Boolean = false,
                      /** "mc_granted" (§14.2.4): we accept the floor granted in the SIP 200 (OK); only with [implicitRequest]. */
                      val granted: Boolean = false,
                      /** The "mc_priority" of an offer (TS 24.380 §14.3.3): the highest floor priority asked for; null: none. */
                      val floorPriority: Int? = null,
                      /**
                       * The speech direction (RFC 3264 §5.1): `sendrecv`, or for an ambient listening call (TS 24.379
                       * §6.2.1 item 2c) `recvonly` for the listening user and `sendonly` for the listened-to user.
                       */
                      val direction: String = "sendrecv")

/** What the other side (the MCPTT server) negotiated. */
data class RemoteMedia(
    val address: String,
    val audioPort: Int,
    val floorPort: Int,
    val payloadType: Int,
    val octetAligned: Boolean,
    /** The floor control server's `mc_floor_ssrc`: our floor messages carry it. */
    val floorSsrc: Long,
    val floorPriority: Int?,
    /** False for an offer or answer without `m=application` (§11.1.2): no floor, both parties speak at once. */
    val floorControl: Boolean = true,
    /** The peer's AMR-WB `mode-set` (RFC 4867 §8.1); empty: every mode. */
    val modeSet: List<Int> = emptyList(),
    /** The peer's `mc_queueing` (TS 24.380 §14.2.2): queued floor requests. */
    val queueing: Boolean = false,
    /** RTP/SAVP audio, and the base64 MIKEY message of `a=key-mgmt:mikey` (RFC 4567), if any. */
    val protected: Boolean = false,
    val keyMgmt: String? = null,
    /** The answer's "mc_implicit_request" (§14.3.5: the implicit floor request accepted), "mc_granted" (§14.3.4). */
    val implicitRequest: Boolean = false,
    val granted: Boolean = false,
    /** The answer's "mc_ssrc" (§14.3.6): the RTP SSRC to send with once granted; null without one. */
    val grantedSsrc: Long? = null,
    /** The speech direction attribute (RFC 3264 §5.1); `sendrecv` without one. */
    val direction: String = "sendrecv",
    /** "mc_no_floor_ctrl" (TS 24.380 §14.2.6): a call over a pre-established session without floor control. */
    val noFloorControl: Boolean = false,
)

/**
 * SDP for an MCPTT on-demand session (TS 24.379 §6.2.1, §6.2.2; TS 24.380 §14): one
 * AMR-WB audio stream and one floor control stream, `m=application <port> udp MCPTT`.
 * The initial INVITE's offer may be an implicit floor request (`mc_implicit_request`, with `mc_granted` when configured);
 * queueing (`mc_queueing`) is offered when the service configuration has a floor request queue, since the server
 * rejects an offer of queueing it does not support.
 */
object McpttSdp {
    const val PAYLOAD_TYPE = 96
    private val random = SecureRandom()

    // RFC 7714 §8.4: "each originating endpoint MUST maintain a history of outbound SSRC identifiers that it has
    // issued within the lifetime of the current master key, and when a new SSRC requests an SSRC identifier it MUST
    // NOT be given an identifier that has been previously issued". The CSK protects floor control in every call of its
    // lifetime and a GMK every group call; the history spans the process, so it covers each key's lifetime.
    private val issued = HashSet<Long>()

    /** A random non-zero SSRC (RFC 3550 §8.1) never issued before by this client (RFC 7714 §8.4). */
    @Synchronized
    fun newFloorSsrc(): Long {
        while (true) {
            val ssrc = (random.nextInt().toLong() and 0xffffffffL).let { if (it == 0L) 1L else it }
            if (issued.add(ssrc)) return ssrc
        }
    }

    private fun sessionId() = (random.nextInt() and 0x7fffffff).toLong()

    /**
     * The o= line of one call's SDP (RFC 4566 §5.2, RFC 3264 §8): the same session ID for the whole session, and a
     * version one higher in each new offer or answer, so that a subsequent answer is told apart from the one before.
     */
    class Origin {
        val sessionId = McpttSdp.sessionId()
        @Volatile var version = 0L
            private set
        @Synchronized fun next(address: String): String = "- $sessionId ${++version} IN IP4 $address"
    }

    private fun audio(local: LocalMedia, pt: Int, octetAligned: Boolean) = MediaDescription(
        "audio", local.audioPort, if (local.protected) "RTP/SAVP" else "RTP/AVP", listOf(pt.toString()), info = "speech",
        attributes = listOf(
            "rtpmap" to "$pt AMR-WB/16000/1",
            // TS 26.179 §4.1.3: mode-change-capability 2, max-red 0, ptime 20 and maxptime 240 offered, no mode-set.
            "fmtp" to "$pt octet-align=${if (octetAligned) 1 else 0};mode-change-capability=2;max-red=0",
            "ptime" to "20",
            "maxptime" to "240",
            "rtcp" to (local.audioPort + 1).toString(),
            local.direction to null,
        ) + (if (local.audioSsrc != 0L) listOf("ssrc" to "${local.audioSsrc} cname:mcptt") else emptyList()),
    )

    /**
     * The media-floor control entity (TS 24.380 §14): [implicit] and [granted] only in an offer (an answer carries
     * neither, §14.3.6: they are the server's).
     */
    private fun floor(local: LocalMedia, priority: Int?, queueing: Boolean, implicit: Boolean = false, granted: Boolean = false) = MediaDescription(
        "application", local.floorPort, "udp", listOf("MCPTT"),
        attributes = listOf("fmtp" to "MCPTT mc_floor_ssrc=${local.floorSsrc}" + (priority?.let { ";mc_priority=$it" } ?: "") +
            (if (queueing) ";mc_queueing" else "") + (if (implicit) ";mc_implicit_request" else "") +
            if (implicit && granted) ";mc_granted" else ""),
    )

    fun offer(local: LocalMedia, origin: Origin = Origin()): String = SessionDescription(
        origin = origin.next(local.address),
        connection = "IN IP4 ${local.address}",
        media = listOfNotNull(audio(local, PAYLOAD_TYPE, false),
            if (local.floorControl) floor(local, local.floorPriority, local.queueing, local.implicitRequest, local.granted) else null),
        attributes = listOfNotNull(local.keyMgmt?.let { "key-mgmt" to "mikey $it" }),
    ).encode()

    /**
     * The speech direction of an answer to [offered] (RFC 3264 §6.1): a "sendonly" offer (a hold, RFC 5359 §2.1) is
     * answered "recvonly", a "recvonly" one "sendonly", an "inactive" one "inactive"; otherwise [local]'s own direction.
     */
    fun answerDirection(offered: String, local: String): String = when (offered) {
        "sendonly" -> "recvonly"
        "recvonly" -> "sendonly"
        "inactive" -> "inactive"
        else -> local
    }

    /**
     * Answer [offer]: its payload type and octet alignment, its floor priority echoed, queueing when both support it
     * (§14.2.2), the speech direction mirrored ([answerDirection]; TS 24.379 §11.1.1.2.1.3 step 5 for a re-INVITE).
     */
    fun answer(offer: RemoteMedia, local: LocalMedia, origin: Origin = Origin(), keyMgmt: String? = null): String = SessionDescription(
        origin = origin.next(local.address),
        connection = "IN IP4 ${local.address}",
        media = listOfNotNull(audio(local.copy(direction = answerDirection(offer.direction, local.direction)), offer.payloadType, offer.octetAligned),
            // TS 24.380 §14.2.6, §14.3.7: an offer with "mc_no_floor_ctrl" (a call over a pre-established session
            // without floor control) is answered with it and none of the floor control attributes.
            if (offer.floorControl && local.floorControl && offer.noFloorControl) MediaDescription("application", local.floorPort, "udp",
                listOf("MCPTT"), attributes = listOf("fmtp" to "MCPTT mc_no_floor_ctrl"))
            else if (offer.floorControl && local.floorControl) floor(local, offer.floorPriority, offer.queueing && local.queueing) else null),
        // TS 24.379 §11.1.1.2.1.2 step 5: a first-to-answer invitee's answer carries the PCK it made.
        attributes = listOfNotNull(keyMgmt?.let { "key-mgmt" to "mikey $it" }),
    ).encode()

    /** The remote side of [sdp] (an offer or an answer). */
    fun remote(sdp: String): RemoteMedia {
        val session = SessionDescription.parse(sdp)
        val audio = session.media.firstOrNull { it.media == "audio" && it.port != 0 } ?: throw SdpNegotiationError("no audio stream")
        // No floor control stream: a private call without floor control (§11.1.2).
        val floor = session.media.firstOrNull { it.media == "application" && "MCPTT" in it.formats && it.port != 0 }
        val pt = audio.formats.firstOrNull { audio.rtpmap[it.toIntOrNull()]?.startsWith("AMR-WB/16000", true) == true }?.toInt()
            ?: throw SdpNegotiationError("no AMR-WB payload type")
        val fmtp = params(audio.fmtp(pt.toString()) ?: "")
        val floorParams = params(floor?.fmtp("MCPTT") ?: "")
        val ssrc = if (floor == null) 0L else floorParams["mc_floor_ssrc"]?.toLongOrNull() ?: throw SdpNegotiationError("no mc_floor_ssrc")
        val address = session.address(audio) ?: throw SdpNegotiationError("no connection address")
        val modeSet = try { AmrWb.modeSet(fmtp["mode-set"]) } catch (e: IllegalArgumentException) { throw SdpNegotiationError(e.message ?: "mode-set") }
        return RemoteMedia(address, audio.port, floor?.port ?: 0, pt, fmtp["octet-align"] == "1", ssrc, floorParams["mc_priority"]?.toIntOrNull(),
            floorControl = floor != null, modeSet = modeSet, queueing = floor != null && "mc_queueing" in floorParams,
            protected = audio.proto == "RTP/SAVP",
            implicitRequest = floor != null && "mc_implicit_request" in floorParams,
            granted = floor != null && "mc_granted" in floorParams,
            grantedSsrc = floorParams["mc_ssrc"]?.toLongOrNull(),
            noFloorControl = floor != null && "mc_no_floor_ctrl" in floorParams,
            direction = audio.direction,
            keyMgmt = (session.attributes.firstOrNull { it.first == "key-mgmt" }?.second ?: audio.attribute("key-mgmt"))
                ?.trim()?.takeIf { it.startsWith("mikey ") }?.removePrefix("mikey ")?.trim())
    }

    private fun params(text: String): Map<String, String?> = text.split(';').map { it.trim() }.filter { it.isNotEmpty() }
        .associate { p -> p.substringBefore('=').trim() to p.substringAfter('=', "").trim().ifEmpty { null } }

    /** A floor-priority check like the server's: an answer must echo an offered mc_priority. */
    fun checkAnswer(offered: Int?, answered: Int?) {
        if (offered != answered) throw SdpNegotiationError("mc_priority answered $answered, offered $offered")
    }
}

/** The media description helper for tests and diagnostics. */
internal fun MediaDescription.fmtpParams(format: String) = fmtp(format)
