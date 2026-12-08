//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import java.util.UUID


/** The application an Application ID and an Extended application ID name, for the log; null: the user (neither). */
internal fun applicationName(applicationId: Int?, extendedApplicationId: ExtendedApplicationId?): String? =
    listOfNotNull(applicationId?.let { "application $it" }, extendedApplicationId?.let { "application ${it.data}" })
        .joinToString(", ").ifEmpty { null }

/**
 * The applications of this phone, which a received SDS or file may be for (TS 24.282 §9.2.1.2 7), 8), §10.2.1.2.2 5), 6),
 * §10.2.1.2.3 2), 2A)). A message for a known one is the application's, not shown to the user; for any other it is discarded.
 */
class McdataApplications(ids: Collection<Int> = emptyList(), extended: Collection<String> = emptyList()) {
    @Volatile var ids: Set<Int> = ids.toSet()
    /** Compared with the data of the Extended application ID, not its content type (table 15.2.24-3, as the Linux client). */
    @Volatile var extended: Set<String> = extended.toSet()

    /** Whether a message with these identifiers is for the user or for a known application. */
    fun accepts(applicationId: Int?, extendedApplicationId: ExtendedApplicationId?) =
        (applicationId == null || applicationId in ids) && (extendedApplicationId == null || extendedApplicationId.data in extended)
}

/**
 * What the user gives for a message or file (TS 24.282 §6.2.2.1 3)-7), §6.2.2.2 3)-7), §6.2.2.3 3)-7)): the conversation it
 * belongs to (null: a new one), the message it is in reply to, the application it is for.
 */
data class MessageIds(val conversationId: UUID? = null, val inReplyTo: UUID? = null, val applicationId: Int? = null,
                      val extendedApplicationId: ExtendedApplicationId? = null) {
    init { require(applicationId == null || applicationId in 0..255) { "an Application ID is 0 to 255" } }
    /** The conversation, a new one when none is given. */
    fun conversation(): UUID = conversationId ?: UUID.randomUUID()
}
