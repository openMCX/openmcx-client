//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.update
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Xml
import org.openmcx.client.body.child
import org.openmcx.client.body.children
import org.openmcx.client.body.text
import org.openmcx.client.client.ServiceHandler
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction

/**
 * An MCData regroup document (TS 24.282 annex D.6, `application/vnd.3gpp.mcdata-regroup+xml`): the preconfigured group,
 * the regroup's identity (the temporary group identity), the groups (a group regroup, §23.2) or the users (a user
 * regroup, §23.3), and the action.
 */
data class McdataRegroup(val action: String, val uri: String, val preconfigured: String?, val groups: List<String> = emptyList(),
                         val users: List<String> = emptyList()) {
    /** §23.2.1.3 3)b), c): a user regroup when <users-for-regroup> is there, else a group regroup. */
    val userRegroup: Boolean get() = users.isNotEmpty()

    companion object {
        const val CONTENT_TYPE = "application/vnd.3gpp.mcdata-regroup+xml"
        const val NAMESPACE = "urn:3gpp:ns:preconfiguredRegroup:1.0"

        fun parse(text: String): McdataRegroup {
            val root = Xml.parse(text)
            require(root.localName == "mcdataregroup" && root.namespaceURI == NAMESPACE) { "not an MCData regroup document" }
            val params = root.child("mcdataregroup-Params") ?: throw IllegalArgumentException("no mcdataregroup-Params")
            fun list(container: String, item: String) =
                params.child(container)?.children(item)?.map { it.text() }?.filter { it.isNotEmpty() } ?: emptyList()
            val action = params.child("regroup-action")?.text() ?: throw IllegalArgumentException("no regroup-action")
            require(action == "create" || action == "remove") { "unsupported regroup action $action" }
            val uri = params.child("mcdata-regroup-uri")?.let { it.child("mcdata-regroup-uri") ?: it }?.text().orEmpty()
            require(uri.isNotBlank()) { "a regroup needs its identity" }
            return McdataRegroup(action, uri, params.child("preconfig-group-id")?.child("preconfigured-group")?.text()?.ifEmpty { null },
                list("groups-for-regroup", "group"), list("users-for-regroup", "user"))
        }
    }
}

/** What the MCData client knows of the regroups it was told of (TS 24.282 §23.2.1.3, §23.2.1.4). */
data class McdataRegroupsState(val regroups: Map<String, McdataRegroup> = emptyMap(), val notifications: Int = 0)

/**
 * The MCData client's side of a regroup using a preconfigured group, created or removed by another user
 * (TS 24.282 §23.2.1.3, §23.2.1.4; §23.3.1.3 for a user regroup): the participating function's SIP MESSAGE with the
 * regroup document is answered 200 (OK); on "create" the regroup identity is stored as a temporary group identity with
 * its groups or users, and the client considers itself affiliated with it (step 4); on "remove" it is forgotten. The
 * user is told through [state] and [event] (step 1, "should").
 */
class McdataRegroups(private val psi: String, private val event: (String) -> Unit = {}) : ServiceHandler {
    private val _state = MutableStateFlow(McdataRegroupsState())
    val state: StateFlow<McdataRegroupsState> = _state

    /** The answer to a MESSAGE carrying [contentType] / [body] from [from]; null when it holds no MCData regroup document. */
    fun received(contentType: String?, body: ByteArray, from: String?): Int? {
        val part = runCatching { Multipart.parse(contentType, body) }.getOrNull()
            ?.firstOrNull { it.mediaType == McdataRegroup.CONTENT_TYPE } ?: return null
        // The notice comes from the participating function (§23.2.2.4).
        if (from != null && from != psi) { event("mcdata regroup: a notice from $from refused"); return 403 }
        val regroup = try { McdataRegroup.parse(part.text) } catch (e: Exception) {
            event("mcdata regroup: a notice not read: ${e.message}"); return 400
        }
        _state.update {
            it.copy(regroups = if (regroup.action == "create") it.regroups + (regroup.uri to regroup) else it.regroups - regroup.uri,
                notifications = it.notifications + 1)
        }
        event("mcdata regroup: ${regroup.action} ${regroup.uri}" + (regroup.preconfigured?.let { " of $it" } ?: "") +
            (if (regroup.groups.isNotEmpty()) " groups ${regroup.groups}" else "") +
            (if (regroup.users.isNotEmpty()) " users ${regroup.users}" else ""))
        return 200
    }

    /** §23.2.1.3 4): the client is affiliated with the regroups it was told were created. */
    fun affiliated(group: String): Boolean = group in _state.value.regroups

    override suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        if (request.method != "MESSAGE") return false
        val from = request.headers["From"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() }
        val status = received(request.contentType, request.body, from) ?: return false
        tx.respond(status)
        return true
    }

    /** The registration ended: what was notified is no longer known to be current. */
    fun drop() = _state.update { it.copy(regroups = emptyMap()) }
}
