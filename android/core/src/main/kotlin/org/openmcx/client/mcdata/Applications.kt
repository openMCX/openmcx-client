//
// OpenMCS Licence Information : AGPL-3.0-or-later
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

/**
 * The conversation threads of TS 24.282 §9.2.1.2 3), 4), §10.2.1.2.2 1), 2) and §10.2.1.2.3 8)b), c), of SDS and files, sent and
 * received: a new Conversation ID makes a conversation, its message the thread's first; a message in an existing one joins
 * its thread, associated with the message its InReplyTo names. The last conversations and messages are kept.
 */
class McdataThreads {
    data class Entry(val messageId: UUID, val inReplyTo: UUID?)
    /** A message's place: whether it began the conversation, the [first] message of it, and whether the one replied to is in the thread. */
    data class Place(val newConversation: Boolean, val first: UUID, val inReplyTo: UUID?, val inReplyToKnown: Boolean)

    private class Thread(val first: UUID) { val messages = ArrayDeque<Entry>() }
    private val threads = LinkedHashMap<UUID, Thread>()

    fun add(conversation: UUID, message: UUID, inReplyTo: UUID? = null): Place = synchronized(threads) {
        val existing = threads[conversation]
        val thread = existing ?: Thread(message).also {
            if (threads.size >= MAX_CONVERSATIONS) threads.remove(threads.keys.first())
            threads[conversation] = it
        }
        val known = inReplyTo != null && thread.messages.any { it.messageId == inReplyTo }
        if (thread.messages.none { it.messageId == message }) {
            thread.messages += Entry(message, inReplyTo)
            if (thread.messages.size > MAX_MESSAGES) thread.messages.removeFirst()
        }
        Place(existing == null, thread.first, inReplyTo, known)
    }

    /** The conversations kept and their messages, oldest first. */
    fun all(): Map<UUID, List<Entry>> = synchronized(threads) { threads.mapValues { it.value.messages.toList() } }

    private companion object {
        const val MAX_CONVERSATIONS = 64
        const val MAX_MESSAGES = 50
    }
}
