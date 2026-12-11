//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import org.openmcx.client.body.Xml
import org.openmcx.client.body.child
import org.openmcx.client.body.children
import org.openmcx.client.body.text

/**
 * One participant of a conference-info document: its MC ID and endpoint status (`connected`, `disconnected`, …),
 * whether a partial document removes it (RFC 4575 §5.6, `state="deleted"`, no endpoint needed), and the functional
 * alias it has bound to the group, if the server gives one (TS 24.379 §10.1.3.2 2), §6.3.3.4, the `<functional-alias>`
 * of the `urn:3gpp:ns:mcpttConfInfo:1.0` schema in §10.1.3.6.1; MCVideo's `mcvideoConfInfo` alike).
 */
data class ConferenceUser(val id: String, val status: String, val deleted: Boolean = false, val alias: String? = null)

/**
 * A conference-info document (RFC 4575) as the MC servers send it for a group session
 * (TS 24.281 §9.2.3, TS 24.379 §10.1.3): the group as `entity`, a full or partial state, and
 * one `<user>` per participant with its endpoint status.
 */
data class ConferenceInfo(val group: String, val version: Long, val full: Boolean, val deleted: Boolean, val users: List<ConferenceUser>) {
    /** Apply this document to [participants] (MC ID to status): a full one replaces them, a partial one updates them. */
    fun applyTo(participants: Map<String, String>): Map<String, String> {
        if (deleted) return emptyMap()
        val next = if (full) linkedMapOf() else LinkedHashMap(participants)
        for (user in users) if (user.deleted || user.status == "disconnected") next.remove(user.id) else next[user.id] = user.status
        return next
    }

    /**
     * The functional aliases of the participants after this document, from [aliases] (MC ID to alias) as [applyTo]
     * treats their statuses: a user listed again without one has none any more.
     */
    fun aliasesApplied(aliases: Map<String, String>): Map<String, String> {
        if (deleted) return emptyMap()
        val next = if (full) linkedMapOf() else LinkedHashMap(aliases)
        for (user in users) if (user.deleted || user.status == "disconnected" || user.alias == null) next.remove(user.id) else next[user.id] = user.alias
        return next
    }

    /**
     * RFC 4575 §4.6: whether this document applies after the one of version [last] (null: none yet): a full one when
     * newer, a partial one only as the next version (after a gap the subscriber fetches the full state again).
     */
    fun follows(last: Long?): Boolean = if (full || deleted) last == null || version > last else last != null && version == last + 1

    companion object {
        const val CONTENT_TYPE = "application/conference-info+xml"

        private fun aliasOf(element: org.w3c.dom.Element): String? {
            val nodes = element.childNodes
            for (i in 0 until nodes.length) {
                val node = nodes.item(i) as? org.w3c.dom.Element ?: continue
                if ((node.localName ?: node.nodeName.substringAfter(':')) == "functional-alias") return node.textContent?.trim()
            }
            return null
        }
        const val NAMESPACE = "urn:ietf:params:xml:ns:conference-info"

        fun parse(text: String): ConferenceInfo {
            val root = Xml.parse(text)
            require(root.localName == "conference-info" && root.namespaceURI == NAMESPACE) { "not a conference-info document" }
            val state = root.getAttribute("state").ifEmpty { "full" }
            require(state in setOf("full", "partial", "deleted")) { "invalid conference state $state" }
            val users = root.child("users")?.children("user").orEmpty().map { user ->
                val status = user.child("endpoint")?.child("status")?.text() ?: user.child("status")?.text() ?: "connected"
                val removed = user.getAttribute("state") == "deleted"
                // The OpenMCS servers put <functional-alias> in the <endpoint> (TS 24.379 §10.1.3.6.1 "child element of
                // endpoint element"); one in the <user> is read too. Any namespace prefix: the local name is the key.
                val alias = (user.child("endpoint")?.let { aliasOf(it) } ?: aliasOf(user))?.takeIf { it.isNotEmpty() }
                ConferenceUser(user.getAttribute("entity"), if (removed) "disconnected" else status, removed, alias)
            }.filter { it.id.isNotEmpty() }
            return ConferenceInfo(root.getAttribute("entity"), root.getAttribute("version").toLongOrNull() ?: 0,
                state == "full", state == "deleted", users)
        }
    }
}
