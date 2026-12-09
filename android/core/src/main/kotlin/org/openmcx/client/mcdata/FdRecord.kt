//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.serialization.json.*

enum class FdDirection { OUTGOING, INCOMING }

/**
 * Where one file distribution stands. Outgoing: STAGED → UPLOADING → SENDING → SENT (or FAILED).
 * Incoming: OFFERED (or DEFERRED after TDU2) → DOWNLOADING → COMPLETED, or REJECTED, EXPIRED
 * (the network withdrew the file), FAILED (a retry is possible) or INTERRUPTED (the process stopped).
 */
enum class FdState {
    STAGED, UPLOADING, SENDING, SENT, OFFERED, DEFERRED, DOWNLOADING, COMPLETED, REJECTED, EXPIRED, FAILED, INTERRUPTED;

    val active get() = this == UPLOADING || this == SENDING || this == DOWNLOADING
}

/** TS 24.282 §12.2.1.2 2): one FD notification received for an outgoing file, in the order received. */
data class FdNotice(val from: String, val type: FdNotificationType, val at: Long)

/** One file sent or offered, keyed by its FD Message ID. */
data class FdRecord(
    val id: String,
    val conversationId: String,
    val direction: FdDirection,
    /** The other MCData user: the target of an outgoing file, the sender of an incoming one. */
    val peer: String,
    val group: String?,
    val metadata: FileMetadata,
    val url: String? = null,
    /** The staged file (outgoing) or the completed download (incoming); never shown to peers. */
    val localPath: String? = null,
    val state: FdState,
    val transferred: Long = 0,
    val error: String? = null,
    /** Recipient MCData ID to the latest FD notification from them (outgoing). */
    val notifications: Map<String, FdNotificationType> = emptyMap(),
    /**
     * TS 24.282 §12.2.1.2 2): every FD notification received (outgoing), each of which the user is told: a recipient's
     * ACCEPTED followed at once by its COMPLETED leaves only COMPLETED in [notifications].
     */
    val notificationLog: List<FdNotice> = emptyList(),
    val completionRequested: Boolean = false,
    val mandatory: Boolean = false,
    val applicationId: Int? = null,
    /** Whether ACCEPTED has been sent for an incoming file. */
    val accepted: Boolean = false,
    val at: Long = System.currentTimeMillis(),
    /** TS 24.282 §13.2: where the release of the distribution stands (release pending, extended, terminated...). */
    val release: String? = null,
    /** TS 24.282 §13.2.4.5.2.1: the controlling function's PSI, for an extension request (§13.2.4.5.2.2 3)a)). */
    val controllerPsi: String? = null,
    val extendedApplicationId: ExtendedApplicationId? = null,
    /** TS 24.282 §6.2.2.2 5): the Message ID of the message the file is in reply to. */
    val inReplyTo: String? = null,
    /** TS 24.282 §13.2.3.3.2.1 3): the reason the server gave with the release. */
    val releaseReason: String? = null,
) {
    /** TS 24.282 §10.2.1.2.2 5), 6): a file for an application, not for the user. */
    val forApplication get() = applicationId != null || extendedApplicationId != null
    val incoming get() = direction == FdDirection.INCOMING
    /** An incoming file the user can still fetch. */
    val downloadable get() = incoming && state in setOf(FdState.OFFERED, FdState.DEFERRED, FdState.FAILED, FdState.INTERRUPTED) && url != null

    fun toJson(): JsonObject = buildJsonObject {
        put("id", id); put("conversation_id", conversationId); put("direction", direction.name); put("peer", peer)
        group?.let { put("group", it) }
        put("name", metadata.name); put("type", metadata.mediaType); put("size", metadata.size)
        metadata.sha256?.let { put("sha256", it) }; metadata.availableUntil?.let { put("available_until", it) }
        metadata.modified?.let { put("modified", it) }; metadata.description?.let { put("description", it) }
        url?.let { put("url", it) }; localPath?.let { put("local_path", it) }
        put("state", state.name); put("transferred", transferred); error?.let { put("error", it) }
        put("notifications", buildJsonObject { notifications.forEach { (k, v) -> put(k, v.name) } })
        if (notificationLog.isNotEmpty()) put("notification_log", buildJsonArray {
            notificationLog.forEach { n -> add(buildJsonObject { put("from", n.from); put("type", n.type.name); put("at", n.at) }) } })
        put("completion_requested", completionRequested); put("mandatory", mandatory)
        applicationId?.let { put("application_id", it) }
        extendedApplicationId?.let { put("extended_application_id", it.data); put("extended_application_type", it.type) }
        inReplyTo?.let { put("in_reply_to", it) }; releaseReason?.let { put("release_reason", it) }
        put("accepted", accepted); put("at", at)
        release?.let { put("release", it) }; controllerPsi?.let { put("controller_psi", it) }
    }

    companion object {
        fun fromJson(o: JsonObject): FdRecord {
            fun s(k: String) = o[k]?.jsonPrimitive?.contentOrNull
            fun l(k: String) = o[k]?.jsonPrimitive?.longOrNull
            fun b(k: String) = o[k]?.jsonPrimitive?.booleanOrNull ?: false
            return FdRecord(
                id = s("id")!!, conversationId = s("conversation_id")!!, direction = FdDirection.valueOf(s("direction")!!),
                peer = s("peer")!!, group = s("group"),
                metadata = FileMetadata(s("name")!!, s("type")!!, l("size")!!, s("sha256"), l("available_until"), l("modified"), s("description")),
                url = s("url"), localPath = s("local_path"), state = FdState.valueOf(s("state")!!),
                transferred = l("transferred") ?: 0, error = s("error"),
                notifications = (o["notifications"] as? JsonObject)?.mapValues { FdNotificationType.valueOf(it.value.jsonPrimitive.content) } ?: emptyMap(),
                notificationLog = (o["notification_log"] as? JsonArray)?.map { e ->
                    val n = e.jsonObject
                    FdNotice(n["from"]!!.jsonPrimitive.content, FdNotificationType.valueOf(n["type"]!!.jsonPrimitive.content),
                        n["at"]?.jsonPrimitive?.longOrNull ?: 0)
                } ?: emptyList(),
                completionRequested = b("completion_requested"), mandatory = b("mandatory"),
                applicationId = l("application_id")?.toInt(), accepted = b("accepted"), at = l("at") ?: 0,
                release = s("release"), controllerPsi = s("controller_psi"),
                extendedApplicationId = s("extended_application_id")?.let {
                    ExtendedApplicationId(l("extended_application_type")?.toInt() ?: ExtendedApplicationId.TEXT, it) },
                inReplyTo = s("in_reply_to"), releaseReason = s("release_reason"),
            )
        }
    }
}

/** Durable storage of FD records (the app keeps them across restarts). */
interface FdPersistence {
    fun load(): List<FdRecord>
    fun put(record: FdRecord)
    /** Forget a record (the user cleared the messages). */
    fun remove(id: String) {}

    object None : FdPersistence {
        override fun load() = emptyList<FdRecord>()
        override fun put(record: FdRecord) {}
    }
}
