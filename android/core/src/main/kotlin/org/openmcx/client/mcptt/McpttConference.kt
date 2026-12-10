//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.body.Multipart
import org.openmcx.client.mcvideo.ConferenceInfo
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipRequest

/**
 * The subscription to the conference event package of an MCPTT group call (TS 24.379 §10.1.3.2, RFC 4575, RFC 6665):
 * who takes part in the group session. As the Linux client (`subscribe_conference`) and this app's MCVideo calls
 * (TS 24.281 §9.2.3): made once a group call (prearranged, chat or ad hoc, §17.2.2.1.1 2xx step 5; on demand or over
 * the pre-established session) is set up, with
 * `mcptt.conference_auto_subscribe` (on by default), never in a broadcast group call (§10.1.3.2 p1); ended with the
 * call.
 */
internal class McpttConference(private val service: McpttService) {
    private val ua get() = service.ua

    /** The Call-IDs of the subscriptions ended with their calls, whose final NOTIFY may still come (RFC 6665 §4.1.2.3). */
    private val ended: MutableSet<String> = java.util.Collections.synchronizedSet(LinkedHashSet())

    /** The Call-IDs of the fetches (§10.1.3.2 6): Expires 0) and their calls: the one NOTIFY of each has the full state. */
    private val fetches: MutableMap<String, Call> = java.util.concurrent.ConcurrentHashMap()

    /**
     * §10.1.3.2 p1: "when a group call is ongoing and the ongoing group call is not initiated as a broadcast group call";
     * the group session's identity is the Request-URI (step 2): the Contact of its 2xx or of the server's INVITE, or,
     * over the pre-established session, the MCPTT Session Identity of the Connect (TS 24.380 §8.3.3.2, §9.2.2.3.2 1 b).
     */
    fun wanted(call: Call): Boolean = service.config.conferenceAutoSubscribe && ConferenceRules.groupSession(call.type, call.broadcast) &&
        call.sessionUri != null && call.groupId != null && call.state == "established"

    /** Subscribe in the background when [wanted]. */
    fun auto(call: Call) {
        if (wanted(call)) service.scope.launch { runCatching { subscribe(call) }.onFailure { service.event("call ${call.id}: conference subscription: ${it.message}") } }
    }

    /**
     * §10.1.3.2 steps 1) to 9): a SUBSCRIBE in a new dialog to the MCPTT session identity, P-Preferred-Service and the
     * Accept-Contact of the MCPTT ICSI, Expires 4294967295 (or 0 to [fetch] the current state only), Accept
     * application/conference-info+xml, and the mcptt-info with <mcptt-request-uri> the group (and the client ID, as the
     * Linux client); the final status.
     */
    suspend fun subscribe(call: Call, fetch: Boolean = false): Int {
        val uri = call.sessionUri ?: throw CallError("no MCPTT session identity to subscribe to")
        val group = call.groupId ?: throw CallError("no group")
        if (!fetch && call.conferenceCallId != null) return 200
        val request = ua.newRequest("SUBSCRIBE", uri, NameAddr(uri))
        service.commonHeaders(request)
        request.headers.add("Event", "conference").add("Accept", ConferenceInfo.CONTENT_TYPE)
            .add("Expires", if (fetch) "0" else FOREVER).add("Content-Type", McpttInfo.CONTENT_TYPE)
        val subscribe = SipRequest(request.method, request.uri, request.headers, info(group).encode().toByteArray())
        if (!fetch) { call.conferenceCallId = subscribe.callId; call.conferenceVersion = null } else fetches[subscribe.callId] = call
        val response = ua.send(subscribe)
        service.event("call ${call.id}: conference ${if (fetch) "fetch" else "subscription"} ${response.status}")
        if (fetch) { if (!response.isSuccess) fetches.remove(subscribe.callId); return response.status }
        if (!response.isSuccess) { call.conferenceCallId = null; return response.status }
        call.conference = Dialog.fromResponse(ua.lastSent[subscribe.callId] ?: subscribe, response)
        service.changed(call)
        return response.status
    }

    private fun info(group: String) = McpttInfo(requestUri = group, clientId = service.client.config.clientId)

    /** RFC 6665 §4.1.2.2: the subscription refreshed in its dialog; the NOTIFY that follows has the full state (RFC 4575 §4.6). */
    private suspend fun refresh(call: Call) {
        val dialog = call.conference ?: return
        val request = ua.inDialog(dialog, "SUBSCRIBE")
        service.commonHeaders(request)
        request.headers.add("Event", "conference").add("Accept", ConferenceInfo.CONTENT_TYPE).add("Expires", FOREVER)
            .add("Content-Type", McpttInfo.CONTENT_TYPE)
        val refresh = SipRequest(request.method, request.uri, request.headers, info(call.groupId ?: return).encode().toByteArray())
        service.event("call ${call.id}: conference subscription refreshed ${runCatching { ua.send(refresh, dialog) }.getOrNull()?.status}")
    }

    /**
     * RFC 6665 §4.1.2.3 ("When needed the MCPTT client shall terminate the subscription", §10.1.3.2): a SUBSCRIBE in its
     * dialog with Expires 0, with the Accept and the mcptt-info of the subscription (TS 37.579-2 table 6.1.3.1.3.3-14,
     * as the Linux client); its final NOTIFY is still answered.
     */
    suspend fun end(call: Call): Int? {
        call.conferenceCallId?.let { ended += it; while (ended.size > 50) ended.remove(ended.first()) }
        call.conferenceCallId = null
        val dialog = call.conference ?: return null
        call.conference = null
        val request = ua.inDialog(dialog, "SUBSCRIBE")
        service.commonHeaders(request)
        request.headers.add("Event", "conference").add("Accept", ConferenceInfo.CONTENT_TYPE).add("Expires", "0")
            .add("Content-Type", McpttInfo.CONTENT_TYPE)
        val end = SipRequest(request.method, request.uri, request.headers, info(call.groupId ?: "").encode().toByteArray())
        val status = runCatching { withTimeoutOrNull(3_000) { ua.send(end, dialog) } }.getOrNull()?.status
        service.event("call ${call.id}: conference subscription ended $status")
        return status
    }

    /** The subscription of a released call ends with it, in the background (the server may have ended it already). */
    fun released(call: Call) {
        fetches.values.removeAll { it === call }
        if (call.conference == null) { call.conferenceCallId?.let { ended += it }; call.conferenceCallId = null; return }
        service.scope.launch { end(call) }
    }

    /**
     * A NOTIFY of the conference event package: 1) handled according to RFC 6665 (200, or 481 for no subscription of
     * this client) and RFC 4575; 2) the participants, and the functional alias each has bound to the group if
     * available, updated from the conference-info (a full document replaces them, a partial one only as the next
     * version, a gap fetches the full state by a refresh, §4.6). False when it is not one.
     */
    suspend fun handle(tx: ServerTransaction, calls: List<Call>): Boolean {
        val request = tx.request
        if (request.method != "NOTIFY" || request.headers["Event"]?.substringBefore(';')?.trim() != "conference") return false
        val call = calls.firstOrNull { it.conferenceCallId == request.callId }
        // A fetch's NOTIFY: the current state, whatever the version the subscription is at; the subscription ends with it.
        fetches.remove(request.callId)?.let { fetched ->
            tx.respond(200)
            val info = Multipart.parse(request.contentType, request.body).firstOrNull { it.mediaType == ConferenceInfo.CONTENT_TYPE }
                ?.let { runCatching { ConferenceInfo.parse(it.text) }.getOrNull() }
            if (info != null && info.full && fetched.conference == null) {
                fetched.participants = info.applyTo(emptyMap())
                fetched.participantAliases = info.aliasesApplied(emptyMap())
            }
            if (info != null) fetched.conferenceNotifications++
            service.event("call ${fetched.id}: participants fetched ${info?.applyTo(emptyMap())?.keys}")
            service.changed(fetched)
            return true
        }
        if (call == null) {
            if (request.callId !in ended) return false
            tx.respond(200)
            return true
        }
        tx.respond(200)
        for (part in Multipart.parse(request.contentType, request.body)) {
            if (part.mediaType != ConferenceInfo.CONTENT_TYPE) continue
            val info = runCatching { ConferenceInfo.parse(part.text) }.getOrElse { service.event("call ${call.id}: bad conference-info: ${it.message}"); continue }
            if (!info.follows(call.conferenceVersion)) {
                if (!info.full && !info.deleted && (call.conferenceVersion ?: -1) < info.version) service.scope.launch { refresh(call) }
                continue
            }
            call.conferenceVersion = info.version
            call.participants = info.applyTo(call.participants)
            call.participantAliases = info.aliasesApplied(call.participantAliases)
            call.conferenceNotifications++
        }
        if (request.headers["Subscription-State"]?.startsWith("terminated") == true) { call.conference = null; call.conferenceCallId = null }
        service.event("call ${call.id}: participants ${call.participants.keys}" +
            if (call.participantAliases.isEmpty()) "" else ", functional aliases ${call.participantAliases}")
        service.changed(call)
        return true
    }

    companion object {
        /** RFC 3261: the highest Expires value, "the current status and later notification" (§10.1.3.2 5)). */
        const val FOREVER = "4294967295"
    }
}

/** The calls whose group session the conference event package describes (TS 24.379 §10.1.3.2 p1). */
internal object ConferenceRules {
    fun groupSession(type: CallType, broadcast: Boolean): Boolean =
        (type == CallType.PREARRANGED || type == CallType.CHAT || type == CallType.ADHOC) && !broadcast
}
