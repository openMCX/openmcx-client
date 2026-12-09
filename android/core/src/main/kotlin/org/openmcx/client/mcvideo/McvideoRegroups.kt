//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.update
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Xml
import org.openmcx.client.body.child
import org.openmcx.client.body.children
import org.openmcx.client.body.text
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction

/**
 * An MCVideo regroup document (TS 24.281 annex F.4, `application/vnd.3gpp.mcvideo-regroup+xml`): the preconfigured
 * group, the regroup's identity, the groups (a group regroup, §21.2) or the users (a user regroup, §21.3), the action.
 */
data class VideoRegroup(val action: String, val uri: String, val preconfigured: String?, val groups: List<String> = emptyList(),
                        val users: List<String> = emptyList()) {
    /** §21.2.1.3 3) b), c): a user regroup names users, a group regroup groups. */
    val userRegroup: Boolean get() = users.isNotEmpty()

    companion object {
        const val NAMESPACE = "urn:3gpp:ns:preconfiguredRegroup:1.0"
        const val CONTENT_TYPE = "application/vnd.3gpp.mcvideo-regroup+xml"

        fun parse(text: String): VideoRegroup {
            val root = Xml.parse(text)
            require(root.localName == "mcvideoregroup" && root.namespaceURI == NAMESPACE) { "not an MCVideo regroup document" }
            val params = root.child("mcvideoregroup-Params") ?: throw IllegalArgumentException("no mcvideoregroup-Params")
            fun list(container: String, item: String) = params.child(container)?.children(item)?.map { it.text() }?.filter { it.isNotEmpty() } ?: emptyList()
            val action = params.child("regroup-action")?.text() ?: throw IllegalArgumentException("no regroup-action")
            require(action == "create" || action == "remove") { "unsupported regroup action $action" }
            val uri = params.child("mcvideo-regroup-uri")?.let { it.child("mcvideo-regroup-uri") ?: it }?.text().orEmpty()
            require(uri.isNotBlank()) { "a regroup needs its identity" }
            return VideoRegroup(action, uri, params.child("preconfig-group-id")?.child("preconfigured-group")?.text()?.ifEmpty { null },
                list("groups-for-regroup", "group"), list("users-for-regroup", "user"))
        }
    }
}

/**
 * The MCVideo client's side of a regroup using a preconfigured group (TS 24.281 §21.2.1.3, §21.2.1.4, §21.3.1.3): the
 * server's notices of a regroup's creation and removal. The regroup is stored (3)) and this client considered affiliated
 * with it (4)) until removed; the user is told (1)) through [regroups].
 */
class McvideoRegroups(private val psi: () -> String, private val event: (String) -> Unit) {
    private val _regroups = MutableStateFlow<Map<String, VideoRegroup>>(emptyMap())
    /** The regroups notified created and not removed since, by identity: this client is affiliated with them (4)). */
    val regroups: StateFlow<Map<String, VideoRegroup>> = _regroups

    /** §21.2.1.3, §21.2.1.4: a regroup notice; false for any other MESSAGE. */
    suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        val part = Multipart.parse(request.contentType, request.body).firstOrNull { it.mediaType == VideoRegroup.CONTENT_TYPE } ?: return false
        // The notice comes from the MCVideo server (the participating function).
        val from = request.headers["From"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() }
        if (from != null && from != psi()) { tx.respond(403); event("a regroup notice from $from refused"); return true }
        val regroup = try { VideoRegroup.parse(part.text) } catch (e: Exception) {
            tx.respond(400); event("a regroup notice not read: ${e.message}"); return true
        }
        // 3), 4): stored, then 2): 200 (OK).
        _regroups.update { if (regroup.action == "create") it + (regroup.uri to regroup) else it - regroup.uri }
        tx.respond(200)
        // 1): the user told.
        event("regroup ${regroup.action} ${regroup.uri}" + (regroup.preconfigured?.let { " of $it" } ?: "") +
            (if (regroup.groups.isNotEmpty()) " groups ${regroup.groups}" else "") + (if (regroup.users.isNotEmpty()) " users ${regroup.users}" else ""))
        return true
    }

    /** The registration ended: what was notified is no longer known to be current. */
    fun drop() { _regroups.value = emptyMap() }
}
