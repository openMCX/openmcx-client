//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import org.openmcx.client.body.McService
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.McxClient
import org.openmcx.client.client.ProcedureResult
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.GroupSelection
import org.openmcx.client.mcptt.PrivateServiceRules
import org.openmcx.client.mcptt.ServiceRecord
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction

/**
 * @property selectedGroup the group the user, or a remote change, selected; null while none has.
 * @property handled the last request of another user and its outcome.
 * @property outcome the last response to this user's own requests.
 */
data class VideoGroupSelectionState(val selectedGroup: String? = null, val handled: ServiceRecord? = null, val outcome: ServiceRecord? = null,
                                    val lastRequest: ProcedureResult? = null)

/**
 * The remote change of an MCVideo user's selected group (TS 24.281 §9.2.4), as MCPTT's
 * ([org.openmcx.client.mcptt.PrivateServices]): the request and the response are MESSAGEs through the PSI.
 */
class McvideoGroupSelection internal constructor(private val client: McxClient, private val service: McvideoService) {
    private val config = client.config.mcvideo!!
    // §9.2.4.2.2 step 2 has no condition on a call in progress.
    private val rules = GroupSelection(client, McService.MCVIDEO,
        known = { client.wantedGroups(McService.MCVIDEO) + config.chatGroups + service.profile?.groups.orEmpty() }, inCall = { false })
    private val _state = MutableStateFlow(VideoGroupSelectionState())
    val state: StateFlow<VideoGroupSelectionState> = _state
    /** Told of a change another user asked for, and of the outcomes of this user's requests. */
    var listener: ((ServiceRecord) -> Unit)? = null

    /** The selected group: the group a call or an alert goes to unless another is named; the first configured one until one is selected. */
    val selected: String? get() = _state.value.selectedGroup ?: config.groups.firstOrNull()

    private fun event(text: String) = client.event("mcvideo: $text")

    /** The user selects [group]. */
    fun select(group: String) = _state.update { it.copy(selectedGroup = group) }

    private suspend fun send(target: String, info: McvideoInfo, what: String): ProcedureResult {
        if (!client.status.value.mcvideo.authorised) throw CallError("MCVideo not authorised")
        val response = runCatching { service.sendMessage(listOf(
            Part(McvideoInfo.CONTENT_TYPE, info.copy(clientId = client.config.clientId).encode().toByteArray()),
            Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(listOf(target)).toByteArray()))) }.getOrNull()
        val result = ProcedureResult("$what $target", response?.status ?: 0, response?.headers?.get("Warning"))
        _state.update { it.copy(lastRequest = result) }
        event("${result.action}: ${result.status}${result.warning?.let { " ($it)" } ?: ""}")
        return result
    }

    /**
     * §9.2.4.2.1: ask [target]'s client to make [group] its selected group. Steps 1 and 1A: only a user of the profile's
     * <RemoteGroupSelectionURIList>, and no group with <preconfigured-group-use-only>; steps 2 to 4: the MESSAGE, the
     * group in <mcvideo-request-uri> and [target] in the resource list. The outcome comes in the target's response.
     */
    suspend fun changeSelectedGroup(target: String, group: String): ProcedureResult {
        val profile = service.profile ?: service.readProfile()
        rules.check(profile?.remoteSelectionTargets.orEmpty(), target, group)
        val result = send(target, McvideoInfo(requestType = PrivateServiceRules.GROUP_SELECTION, requestUri = group), "group selection change request to")
        if (result.status !in 200..299) throw CallError("${result.action}: ${result.status}${result.warning?.let { " ($it)" } ?: ""}", result.status)
        return result
    }

    /** A MESSAGE with a group selection change request or response; false for any other MESSAGE. */
    internal suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        val part = Multipart.parse(request.contentType, request.body).firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE } ?: return false
        val info = runCatching { McvideoInfo.parse(part.text) }.getOrNull() ?: return false
        val asked = info.requestType == PrivateServiceRules.GROUP_SELECTION
        if (!asked && info.responseType != PrivateServiceRules.GROUP_SELECTION_RESPONSE) return false
        val from = request.headers["From"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() }
        val sender = info.callingUserId
        if ((from != null && from != config.psi) || (info.requestUri != null && info.requestUri != config.userId) || sender.isNullOrEmpty()) {
            tx.respond(403); event("group selection change message from $from refused"); return true
        }
        tx.respond(200)
        // The answer first: the affiliation and the response are requests of their own.
        if (asked) client.scope.launch { runCatching { requested(sender, info) }.onFailure { event("group selection change request: ${it.message}") } }
        else {
            // §9.2.4.2.1, on the response: 1) the outcome, 2) shown to the user.
            val record = ServiceRecord(PrivateServiceRules.GROUP_SELECTION_RESPONSE, sender, info.callingGroupId, info.groupChangeOutcome)
            _state.update { it.copy(outcome = record) }
            event("group selection change of $sender: ${record.outcome}")
            listener?.invoke(record)
        }
        return true
    }

    /** §9.2.4.2.2: steps 1 and 2, the change; 3, 5 and 6, the response to the requester; 4, the user told. */
    private suspend fun requested(from: String, info: McvideoInfo) {
        val group = info.callingGroupId ?: return event("group selection change request from $from names no group")
        event("group selection change request from $from for $group${if (info.affiliationRequired == true) " (affiliation required)" else ""}")
        val success = rules.change(group, info.affiliationRequired == true)
        val outcome = if (success) "success" else "fail"
        val record = ServiceRecord(PrivateServiceRules.GROUP_SELECTION, from, group, outcome)
        _state.update { it.copy(selectedGroup = if (success) group else it.selectedGroup, handled = record) }
        if (success) event("selected group $group, as $from asked")
        send(from, McvideoInfo(requestUri = group, responseType = PrivateServiceRules.GROUP_SELECTION_RESPONSE, groupChangeOutcome = outcome),
            "group selection change outcome to")
        listener?.invoke(record)
    }
}
