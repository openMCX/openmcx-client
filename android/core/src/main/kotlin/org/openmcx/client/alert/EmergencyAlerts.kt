//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.alert

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import org.openmcx.client.body.Affiliation
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.McService
import org.openmcx.client.body.Part
import org.openmcx.client.client.Icsi
import org.openmcx.client.client.McxClient
import org.openmcx.client.client.ServiceHandler
import org.openmcx.client.location.LocationService
import org.openmcx.client.mcdata.McdataAuthorisation
import org.openmcx.client.mcdata.McdataGroupRules
import org.openmcx.client.mcdata.McdataInfo
import org.openmcx.client.mcdata.McdataProfile
import org.openmcx.client.mcdata.McdataTransmission
import org.openmcx.client.mcptt.AdhocPriorityTransitions
import org.openmcx.client.mcptt.AhMea
import org.openmcx.client.mcptt.FunctionalAliasRules
import org.openmcx.client.mcptt.GroupPriorityStates
import org.openmcx.client.mcptt.GroupPriorityStore
import org.openmcx.client.mcptt.Mea
import org.openmcx.client.mcptt.Step
import org.openmcx.client.mcptt.McpttInfo
import org.openmcx.client.mcptt.PriorityTransitions
import org.openmcx.client.mcvideo.EmergencyLocation
import org.openmcx.client.mcvideo.McvideoInfo
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipRequest
import java.util.concurrent.CopyOnWriteArrayList

class AlertError(message: String, val status: Int? = null) : Exception(message)

/** Another user's emergency alert: on a group, or an ad hoc group alert to the users its [criteria] select. */
data class EmergencyAlert(val service: LocationService, val user: String, val group: String?, val adhoc: Boolean,
                          val location: EmergencyLocation?, val criteria: String? = null, val at: Long = System.currentTimeMillis())

/**
 * A group's emergency and imminent peril states (TS 24.379 annex G.3 to G.8), with the user named in the last
 * notification (§12.1.1.3 steps 3 to 6); its emergency and imminentPeril are "MEG 2"/"MEG 3" and "MIG 2"/"MIG 3".
 */
typealias GroupPriorityState = org.openmcx.client.mcptt.GroupPriorityState

/** This user's ad hoc group emergency alert: the group identity the server gave it, and its criteria. */
data class OwnAdhocAlert(val group: String, val criteria: String)

/** The <req-type> (TS 24.281 §12.1A.1.4) and <resp-type> (§12.1A.1.5) of an ad hoc group emergency alert's criteria modification. */
internal const val ADHOC_CRITERIA_MODIFICATION = "ad-hoc-emergency-alert-participant-criteria-modification"

/** The server's notice that this user entered or left an emergency alert area or a group's geographic area. */
data class AreaNotice(val service: LocationService, val alertArea: Boolean, val entered: Boolean, val group: String?,
                      val alerted: String? = null, val at: Long = System.currentTimeMillis(),
                      /** A group geographic area notice: affiliated to (true) or de-affiliated from (false) [group]. */
                      val affiliation: Boolean? = null)

interface AlertListener {
    /** Another user's alert raised ([active]) or cancelled. */
    fun alert(alert: EmergencyAlert, active: Boolean) {}
    /** This user's own alert on [group] was cancelled by [by], an authorised user. */
    fun ownCancelled(service: LocationService, group: String, by: String?) {}
    fun area(notice: AreaNotice) {}
}

/**
 * Emergency alerts of one MC service, as the client sends and receives them:
 * - the group emergency alert of MCPTT (TS 24.379 §12.1) and MCData (TS 24.282 §16.2), with its receipt and the
 *   cancellation of another user's alert by an authorised user (`originated-by`); MCVideo's is in the McvideoService;
 * - the ad hoc group emergency alert (TS 24.379 §12.1A, TS 24.281 §12.1A for MCVideo, TS 24.282 §16.2A for MCData) to the users that participant
 *   criteria select (`affiliated:<group>` or `member:<group>`, comma separated);
 * - the server's area notices (TS 24.379 §6.3.2.4, TS 24.282 §17.2.4): entering an emergency alert area raises an
 *   alert on [defaultGroup] (§12.1.1.6, TS 24.282 §16.2.1.5), unless this user's alert is already active; entering or
 *   leaving a group geographic area affiliates to or de-affiliates from the group it names (§12.1.1.4, TS 24.282 §16.2.1.4).
 * Each alert carries where the phone is, as an Emergency location report.
 */
class EmergencyAlerts(
    private val client: McxClient,
    val service: LocationService,
    private val psi: String,
    private val userId: String,
    /** Whether this handler does the group alert; MCVideo's is the McvideoService's. */
    private val groupAlerts: Boolean = service != LocationService.MCVIDEO,
) : ServiceHandler {
    private val _alerts = MutableStateFlow<Map<String, EmergencyAlert>>(emptyMap())
    /** Other users' active alerts, by user and group. */
    val alerts: StateFlow<Map<String, EmergencyAlert>> = _alerts
    /**
     * The annex G states of the groups (MEG, MEGC, MIG, MIGC), this user's alert on each (MEA, G.5) and the MCPTT
     * emergency state (G.1); the MCPTT call control's too: the app gives McpttService this store (its groupStore).
     */
    val groupStore = GroupPriorityStore()
    /**
     * The groups on which this user's own alert is up: "MEA 3: emergency-alert-initiated", or "MEA 4" until its
     * cancellation is confirmed (an alert being raised, "MEA 2", is not up yet).
     */
    val alerting: StateFlow<Set<String>> = groupStore.alerting
    /**
     * TS 24.379 annex G.1 (TS 24.282 annex G.4 for MCData): whether the user is in the MCPTT emergency state, set by
     * this client's own alert (§12.1.1.1 6), TS 24.282 §16.2.1.1) or emergency call (§6.2.8.1.1, §6.2.8.3.2) and cleared
     * by their cancellation. An own alert the server only reports ([alerting]: one this client did not raise, e.g. kept
     * by the server across a restart of the app) is shown and may be cancelled, but it does not set the emergency state
     * that §12.1.1.6 1)a)ii) (TS 24.282 §16.2.1.5) tests.
     */
    fun inEmergencyState(): Boolean = groupStore.emergencyState.value
    private val _adhoc = MutableStateFlow<OwnAdhocAlert?>(null)
    /** This user's ad hoc group emergency alert, while it is up: initiated, or its cancellation not confirmed yet (MCPTT: AH-MEA 3, 4). */
    val adhoc: StateFlow<OwnAdhocAlert?> = _adhoc
    /** TS 24.379 annex G.20, TS 24.281 annex G, TS 24.282 annex G.4.13: the ad hoc group emergency alert state (AH-MEA), in the [groupStore]. */
    val adhocAlertState: StateFlow<AhMea> = groupStore.adhocAlert
    /** The ad hoc groups of other users' alerts whose cancellation this user asked for: their receipts are not of this user's alert. */
    private val adhocCancelsOfOthers: MutableSet<String> = java.util.concurrent.ConcurrentHashMap.newKeySet()
    /** MCData: the criteria of the ad hoc alert sent, until the receipt names its group (TS 24.282 §16.2A.3: the 2xx has no body). */
    @Volatile private var adhocCriteria: String? = null
    val notices: MutableList<AreaNotice> = CopyOnWriteArrayList()
    /** The emergency and imminent peril states of the groups not in their initial states (§12.1.1.3 steps 3 to 6), by group. */
    val groupStates: StateFlow<Map<String, GroupPriorityState>> = groupStore.shown
    val events: MutableList<String> = CopyOnWriteArrayList()
    var listener: AlertListener? = null
    /** Where the phone is, for an alert the area notice raises; the group it goes to. */
    var position: () -> EmergencyLocation? = { null }
    var defaultGroup: () -> String? = { null }
    /**
     * A notification of a group's in-progress emergency or imminent peril state (TS 24.379 §12.1.1.3, TS 24.282
     * §6.3.7.1.2): (group, user, <emergency-ind>, <imminentperil-ind>), for the service's own priority states.
     */
    var onGroupState: ((String, String?, Boolean?, Boolean?) -> Unit)? = null

    /**
     * The group alert of a service that does it itself (MCVideo's McvideoService, TS 24.281 §11.2.1.1): the groups its
     * user's alert is up on, and the raising of one, for the alert an emergency alert area notice raises (§11.2.1.5).
     */
    interface ServiceGroupAlert {
        /** The groups on which the service's own alert set the user's emergency state (not one only reported). */
        fun alerting(): Set<String>
        suspend fun raise(group: String, location: EmergencyLocation)
    }
    var serviceGroupAlert: ServiceGroupAlert? = null

    /**
     * TS 24.379 §6.2.9.1 2) c) (TS 24.281 §6.2.9.1): the Emergency <Report> of an alert as the location reporting
     * configuration's <EmergencyLocationInformation> asks for it (LocationClient.emergencyAlertReport); null without
     * one, when the alert carries the coordinate (2) d)).
     */
    var emergencyReport: (() -> String?)? = null

    /** The client's own authorisation of an ad hoc group emergency alert ([cancel]: its cancellation); throws when refused. */
    var authoriseAdhoc: (suspend (cancel: Boolean) -> Unit)? = null

    /**
     * TS 24.281 §12.1A.1.1 5) and §12.1A.1.4 5) with §6.2.9.1, TS 24.282 §16.2A.1.1 5) and §16.2A.1.4: an MCVideo or
     * MCData ad hoc alert always carries the location.
     */
    private val adhocNeedsLocation = service != LocationService.MCPTT

    /** Neither the report the location configuration asks for nor the phone's position is there to send with an ad hoc alert. */
    private fun locationMissing(location: EmergencyLocation?) = adhocNeedsLocation && location == null && emergencyReport?.invoke() == null

    private fun event(text: String) {
        events += text
        while (events.size > 50) events.removeAt(0)
        client.event("alert ${service.lower}: $text")
    }

    private fun key(user: String, group: String?) = "$user ${group ?: ""}"

    // The fields of the three info documents.

    private class Fields(val requestUri: String? = null, val callingUser: String? = null, val callingGroup: String? = null,
                         val clientId: String? = null, val alert: Boolean? = null, val originatedBy: String? = null,
                         val alertReceived: Boolean? = null, val adhocAlert: Boolean? = null, val adhocAlertReceived: Boolean? = null,
                         val criteria: String? = null, val alertArea: Boolean? = null, val groupArea: Boolean? = null,
                         val associatedGroup: String? = null, val reqType: String? = null,
                         val emergency: Boolean? = null, val imminentPeril: Boolean? = null, val functionalAlias: String? = null,
                         val emergencyReceived: Boolean? = null)

    private fun Fields.withAlias(alias: String) = Fields(requestUri, callingUser, callingGroup, clientId, alert, originatedBy,
        alertReceived, adhocAlert, adhocAlertReceived, criteria, alertArea, groupArea, associatedGroup, reqType, emergency, imminentPeril, alias,
        emergencyReceived)

    private val infoType = when (service) {
        LocationService.MCPTT -> McpttInfo.CONTENT_TYPE; LocationService.MCDATA -> McdataInfo.CONTENT_TYPE; LocationService.MCVIDEO -> McvideoInfo.CONTENT_TYPE
    }

    private fun encode(f: Fields): String = when (service) {
        LocationService.MCPTT -> McpttInfo(requestUri = f.requestUri, clientId = f.clientId, emergency = f.emergency, alert = f.alert,
            imminentPeril = f.imminentPeril,
            originatedBy = f.originatedBy, adhocAlert = f.adhocAlert, participantCriteria = f.criteria, functionalAlias = f.functionalAlias).encode()
        LocationService.MCDATA -> McdataInfo(requestUri = f.requestUri, clientId = f.clientId, alert = f.alert, originatedBy = f.originatedBy,
            requestType = f.reqType, adhocAlert = f.adhocAlert, participantCriteria = f.criteria, functionalAlias = f.functionalAlias).encode()
        LocationService.MCVIDEO -> McvideoInfo(requestUri = f.requestUri, clientId = f.clientId, adhocAlert = f.adhocAlert,
            originatedBy = f.originatedBy, participantCriteria = f.criteria, reqType = f.reqType, functionalAlias = f.functionalAlias).encode()
    }

    private fun decode(text: String): Fields = when (service) {
        LocationService.MCPTT -> McpttInfo.parse(text).let {
            Fields(it.requestUri, it.callingUserId, it.callingGroupId, it.clientId, it.alert, it.originatedBy, it.alertReceived,
                it.adhocAlert, it.adhocAlertReceived, it.participantCriteria, it.emergencyAlertArea, it.groupGeoArea, it.associatedGroupId,
                emergency = it.emergency, imminentPeril = it.imminentPeril, emergencyReceived = it.emergencyReceived)
        }
        LocationService.MCDATA -> McdataInfo.parse(text).let {
            Fields(it.requestUri, it.callingUserId, it.callingGroupId, it.clientId, it.alert, it.originatedBy, it.alertReceived,
                it.adhocAlert, it.adhocAlertReceived, it.participantCriteria, alertArea = it.emergencyAlertArea, groupArea = it.groupGeoArea, associatedGroup = it.associatedGroupId,
                emergency = it.emergency, imminentPeril = it.imminentPeril)
        }
        LocationService.MCVIDEO -> McvideoInfo.parse(text).let {
            Fields(it.requestUri, it.callingUserId, it.callingGroupId, it.clientId, adhocAlert = it.adhocAlert,
                originatedBy = it.originatedBy, adhocAlertReceived = it.adhocAlertReceived, criteria = it.participantCriteria,
                alertArea = it.emergencyAlertArea, groupArea = it.groupGeoArea, associatedGroup = it.associatedGroupId,
                reqType = it.respType)
        }
    }

    // Sending.

    /** [located]: the MESSAGE carries the location even without a position, as the configured report has it ([locationMissing]). */
    private suspend fun message(fields: Fields, location: EmergencyLocation?, located: Boolean = location != null): org.openmcx.client.sip.SipResponse {
        val icsi = when (service) { LocationService.MCPTT -> Icsi.MCPTT; LocationService.MCDATA -> Icsi.MCDATA; LocationService.MCVIDEO -> Icsi.MCVIDEO }
        val request = client.ua.newRequest("MESSAGE", psi, NameAddr(psi))
        request.headers.add("P-Preferred-Service", icsi)
        if (service != LocationService.MCDATA) request.headers.add("Accept-Contact", "*;+g.3gpp.${service.lower};require;explicit")
        request.headers.add("Accept-Contact", "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(icsi)}\";require;explicit")
        // TS 24.379 §12.1.1.1 4) d), §12.1.1.2 4) d), §12.1A.1.1 4) d), §12.1A.1.2 4) d) (TS 24.281 §11.2.1.1, §12.1A.1.x):
        // TS 24.282 §16.2.1.1 4)d), §16.2A.1.1 4)d): the active functional alias the user uses, if any.
        val alias = when (service) {
            LocationService.MCPTT -> FunctionalAliasRules.presented(client.aliases.value)
            LocationService.MCVIDEO -> client.aliasesOf(McService.MCVIDEO).value.let { s -> s.inUse?.takeIf { it in s.active } }
            LocationService.MCDATA -> client.aliasesOf(McService.MCDATA).value.let { s -> s.inUse?.takeIf { it in s.active } }
        }
        val parts = mutableListOf(Part(infoType, encode(if (alias != null) fields.withAlias(alias) else fields).toByteArray()))
        if (located) (emergencyReport?.invoke() ?: location?.encode(service))?.let { parts += Part(service.mime, it.toByteArray()) }
        // §6.5: a cancellation carries one body, sent as itself; an alert with its location, multipart/mixed.
        val (type, body) = Multipart.body(parts)
        request.headers.add("Content-Type", type)
        return client.ua.send(SipRequest(request.method, request.uri, request.headers, body))
    }

    private fun failure(what: String, response: org.openmcx.client.sip.SipResponse): AlertError {
        val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
        event("$what: ${response.status}$warning")
        return AlertError("${response.status} ${response.reason}$warning", response.status)
    }

    /**
     * Raise ([on], with where the phone is) or cancel this user's alert on [group]; with [originatedBy], an authorised
     * user cancels that user's alert (TS 24.379 §12.1.1.2, TS 24.282 §16.2.1.2).
     */
    suspend fun send(group: String, on: Boolean, location: EmergencyLocation?, originatedBy: String? = null) {
        check(groupAlerts) { "the ${service.lower} group alert is the service's own" }
        require(originatedBy == null || !on) { "only a cancellation names another user's alert" }
        // TS 24.379 §12.1.1.1 p1 1), 2): no alert on a group whose document says <preconfigured-group-use-only>: the user
        // is told and nothing is sent (the cancellation has no such condition). A document not read yet is read now; one
        // that cannot be read leaves it to the server.
        if (on && service == LocationService.MCPTT &&
            (client.groupDocuments[group] ?: runCatching { client.refreshGroupDocument(group) }.getOrNull())?.preconfiguredUseOnly == true)
            throw AlertError("emergency alerts are not allowed on the preconfigured group $group")
        if (on && location == null) throw AlertError("an emergency alert needs this phone's location")
        val own = originatedBy == null || originatedBy == userId
        if (service == LocationService.MCDATA) authoriseMcdata(group, on, own)
        // §12.1.1.1 6), 7): the MCPTT emergency state set, "MEA 2: emergency-alert-confirm-pending"; §12.1.1.2 7): this
        // user's own alert's cancellation (no <originated-by>) "MEA 4: Emergency-alert-cancel-pending".
        if (own) moveAlert(group, if (on) "raise sent (§12.1.1.1)" else "cancel sent (§12.1.1.2)") {
            if (on) PriorityTransitions.alertRequested(it) else PriorityTransitions.alertCancelRequested(it)
        }
        val response = try {
            message(Fields(requestUri = group, clientId = client.config.clientId, alert = on,
                originatedBy = originatedBy?.takeIf { it != userId }), if (on) location else null)
        } catch (e: Exception) {
            if (own) alertAnswered(group, on, 408, null)
            throw e
        }
        if (own) alertAnswered(group, on, response.status, responseInfo(response)?.alert)
        if (!response.isSuccess) throw failure("alert on $group ${if (on) "raise" else "cancel"}", response)
        if (!own) _alerts.value = _alerts.value - key(originatedBy!!, group)
        event("alert on $group ${if (on) "raised at ${location?.latitude}, ${location?.longitude}" else "cancelled"}" +
            (originatedBy?.let { " (of $it)" } ?: "") + ": ${response.status}")
    }

    /**
     * TS 24.282 §16.2.1.1 p1, p2 and §16.2.1.2 1), 2) with §6.2.8.1.6: an MCData alert, or a cancellation (another user's
     * alert: <allow-cancel-emergency-alert-any-user>), the MCData user profile or the group document does not authorise:
     * the user is told and nothing is sent.
     */
    private suspend fun authoriseMcdata(group: String, on: Boolean, own: Boolean) {
        val rules = if (on) client.groupDocumentText(group)?.let { runCatching { McdataGroupRules.parse(it) }.getOrNull() } else null
        val reason = (if (on) McdataAuthorisation.groupAlert(client.mcdataProfile, group, rules, McdataTransmission.identities(client))
            else McdataAuthorisation.alertCancel(client.mcdataProfile, anyUser = !own)) ?: return
        event("alert on $group ${if (on) "raise" else "cancel"} not authorised: $reason")
        throw AlertError("an emergency alert ${if (on) "" else "cancellation "}is not allowed on this group ($reason)", 403)
    }

    /**
     * The answer to this user's own alert (§12.1.1.1: 2xx "MEA 3", 4xx to 6xx "MEA 1", the MCPTT emergency state left set,
     * NOTE 3) or to its cancellation (§12.1.1.2: 4xx to 6xx with <alert-ind> "true" or none, "MEA 3"). The cancellation's
     * 2xx ends the alert here ("MEA 1"), as before: §12.1.1.2 leaves it to the controlling function's receipt (alert-ind-rcvd),
     * which still settles it ("MEA 3" when it says the alert stays), but the user sees the cancellation done when it is
     * accepted, and a client whose receipt is lost is not left with the alert shown.
     */
    private fun alertAnswered(group: String, on: Boolean, status: Int, alert: Boolean?) {
        if (status < 200) return
        moveAlert(group, "${if (on) "raise" else "cancel"} answered $status") { s ->
            when {
                on -> Step(PriorityTransitions.alertAnswered(s, status))
                status >= 300 -> PriorityTransitions.alertCancelRefused(s, alert)
                s.mea == Mea.CANCEL_PENDING -> Step(s.copy(mea = Mea.NO_ALERT))
                else -> Step(s)
            }
        }
    }

    /** Move [group]'s alert state (and the MCPTT emergency state) by [change] and say so. */
    private fun moveAlert(group: String, why: String, change: (GroupPriorityStates) -> Step<GroupPriorityStates>) {
        val (before, after) = groupStore.step(group, null, change)
        if (before != after) event("own alert on $group $why${changesOf(before, after)}")
    }

    private fun responseInfo(response: org.openmcx.client.sip.SipResponse): Fields? =
        runCatching { Multipart.parse(response.contentType, response.body) }.getOrNull()
            ?.firstOrNull { it.mediaType == infoType }?.let { runCatching { decode(it.text) }.getOrNull() }

    /**
     * The in-progress emergency group state cancellations sent out of a call (§12.1.1.5) and not yet confirmed, by
     * group: true when it carried <alert-ind> "false", the user's own alert then "MEA 4: Emergency-alert-cancel-pending".
     */
    private val stateCancels = java.util.concurrent.ConcurrentHashMap<String, Boolean>()

    /** The groups whose own alert awaits the receipt of its cancellation sent with the emergency state's ("MEA 4"). */
    fun alertCancelPending(): Set<String> = stateCancels.filterValues { it }.keys

    /**
     * TS 24.379 §12.1.1.5: cancel the in-progress emergency state of [group], on which no call is ongoing (a call's is
     * cancelled in its dialog, McpttService.setPriority), by an out-of-dialog MESSAGE (NOTE 1). 1) §6.2.8.1.7 leaves the
     * authorisation to local policy: as the Linux client, a user affiliated to the group; an unauthorised user is told
     * and nothing is sent. 2), 3) the MCPTT ICSI; 5) <mcptt-request-uri> the group, <emergency-ind> "false"; 6) with
     * [withAlert], the user's own alert on the group cancelled too, <alert-ind> "false": only when it is up ("MEA 3";
     * with "MEA 1" there is none to cancel) and the profile allows its cancellation (§6.2.8.1.6; otherwise the user is
     * told and the emergency state alone is cancelled); 7) to the PSI; 8) "MEA 4: Emergency-alert-cancel-pending". The
     * outcome comes in the controlling function's receipt (<emergency-ind-rcvd>, [stateCancelReceipt]); a 4xx to 6xx
     * leaves the alert as it was ("MEA 3").
     */
    suspend fun cancelGroupEmergency(group: String, withAlert: Boolean = false) {
        check(service == LocationService.MCPTT) { "the in-progress emergency group state cancellation is the MCPTT procedure here" }
        if (!Affiliation.counts(client.status.value.mcptt.affiliations[group]))
            throw AlertError("not authorised to cancel the in-progress emergency state of $group: not affiliated to it")
        var cancelAlert = withAlert && group in alerting.value
        if (withAlert && !cancelAlert) event("no own alert on $group to cancel (MEA 1): the emergency state alone is cancelled")
        if (cancelAlert && client.profile?.allows("allow-cancel-emergency-alert") == false) {
            cancelAlert = false
            event("cancelling the emergency alert is not allowed for this user: the emergency state of $group alone is cancelled")
        }
        stateCancels[group] = cancelAlert
        // 8): with <alert-ind> "false", "MEA 4: Emergency-alert-cancel-pending" (and the MCPTT emergency state cleared, G.1).
        if (cancelAlert) moveAlert(group, "cancel sent with the emergency state's (§12.1.1.5)") { PriorityTransitions.alertCancelRequested(it) }
        val response = try {
            message(Fields(requestUri = group, clientId = client.config.clientId, emergency = false,
                alert = if (cancelAlert) false else null), null)
        } catch (e: Exception) {
            stateCancels.remove(group)
            if (cancelAlert) moveAlert(group, "cancel not sent") { PriorityTransitions.alertCancelRefused(it, null) }
            throw e
        }
        if (!response.isSuccess) {
            stateCancels.remove(group)
            // 4xx to 6xx 1): <alert-ind> "true" "MEA 3"; with none, the alert as it was ("MEA 3", as §12.1.1.2 2)).
            if (cancelAlert) moveAlert(group, "cancel refused ${response.status} (§12.1.1.5)") {
                PriorityTransitions.alertCancelRefused(it, responseInfo(response)?.alert)
            }
            throw failure("emergency state of $group cancel", response)
        }
        event("emergency state of $group cancel sent${if (cancelAlert) " with the own alert (MEA 4)" else ""}: ${response.status}")
    }

    /**
     * TS 24.379 §10.1.6.2.1: cancel the in-progress imminent peril state of [group], on which no call is ongoing (a call's
     * is cancelled in its dialog, McpttService.setPriority, §10.1.1.2.1.5), by an out-of-dialog MESSAGE (NOTE 1). 1)
     * without <allow-cancel-imminent-peril> (§6.2.8.1.10; a profile not read leaves it to the server) the user is told
     * and nothing is sent; 2), 3) the MCPTT ICSI; 5) a) <mcptt-request-uri> the group, b) <imminentperil-ind> "false", c)
     * the client ID, d) the functional alias in use; 6) to the PSI; 7) "MIG 3: cancel-pending". The 2xx sets "MIG 1:
     * no-imminent-peril", a 4xx, 5xx or 6xx "MIG 2: in-progress".
     */
    suspend fun cancelGroupImminent(group: String) {
        check(service == LocationService.MCPTT) { "the in-progress imminent peril state cancellation is the MCPTT procedure here" }
        if (client.profile?.allows("allow-cancel-imminent-peril") == false)
            throw AlertError("not authorised to cancel the in-progress imminent peril state of $group")
        moveImminent(group, "cancel sent (§10.1.6.2.1 7))") { PriorityTransitions.imminentCancelRequested(it) }
        val response = try {
            message(Fields(requestUri = group, clientId = client.config.clientId, imminentPeril = false), null)
        } catch (e: Exception) {
            moveImminent(group, "cancel not sent") { PriorityTransitions.imminentCancelAnswered(it, 408, inCall = false) }
            throw e
        }
        moveImminent(group, "cancel answered ${response.status} (§10.1.6.2.1)") {
            PriorityTransitions.imminentCancelAnswered(it, response.status, inCall = false)
        }
        if (!response.isSuccess) throw failure("imminent peril state of $group cancel", response)
    }

    private fun moveImminent(group: String, why: String, change: (GroupPriorityStates) -> GroupPriorityStates) {
        val (before, after) = groupStore.update(group, null, change)
        event("imminent peril state of $group $why${changesOf(before, after)}")
    }

    /**
     * TS 24.379 §12.1.1.5, on the receipt (<emergency-ind-rcvd> "true" with this client's <mcptt-client-id>; the
     * caller checked both) of an in-progress emergency group state cancellation: the group is the one the MESSAGE
     * names, else the one cancellation pending (§6.3.3.1.20 names only this user). 1) <emergency-ind> "false": "MEG 1:
     * no-emergency"; with the own alert's cancellation pending ("MEA 4", sent with <alert-ind> "false"): 2) <alert-ind>
     * "true", the alert was not cancelled ("MEA 3: emergency-alert-initiated"); 3) "false": "MEA 1: no-alert" and the
     * emergency state cleared.
     */
    private fun stateCancelReceipt(info: Fields) {
        val group = info.callingGroup?.takeIf { stateCancels.containsKey(it) } ?: stateCancels.keys.singleOrNull() ?: info.callingGroup
        if (group == null) { event("emergency state cancel receipt for no pending cancellation"); return }
        val sentAlert = stateCancels.remove(group) == true
        val (before, after) = groupStore.step(group, info.callingUser) {
            PriorityTransitions.emergencyStateCancelReceipt(it, info.emergency, info.alert, sentAlert)
        }
        if (info.emergency == false) {
            onGroupState?.invoke(group, info.callingUser, false, null)
            event("$group: emergency cancelled" + (info.callingUser?.let { " ($it)" } ?: "") + changesOf(before, after))
        }
        if (sentAlert && info.alert == true) event("own alert on $group not cancelled (MEA 3)")
        if (sentAlert && info.alert == false) event("own alert on $group cancelled with its emergency state (MEA 1)")
        event("emergency state of $group cancel received" + (info.emergency?.let { if (it) ": the emergency stays" else "" } ?: ""))
    }

    /**
     * TS 24.379 §12.1.1.1 4) a) i): the group of an MCPTT emergency alert the user profile's <EmergencyAlert> sets: A)
     * its "DedicatedGroup", or B) its "UseCurrentlySelectedGroup" entry when no group is [selected]; null when the
     * selected group is the target (ii)).
     * MCData, TS 24.282 §16.2.1.1 p3: the group the user [selected], else the profile's <GroupEmergencyAlert> <uri-entry>,
     * else the group of the most recent communication or affiliation request; null when none can be determined.
     */
    fun alertTarget(selected: String?): String? {
        if (service == LocationService.MCDATA)
            return selected ?: client.mcdataProfile?.targets?.get(McdataProfile.GROUP_ALERT)?.uri ?: client.mcdataLastGroup
        if (service != LocationService.MCPTT) return null
        val (info, uri) = client.profile?.emergencyAlertEntry ?: return null
        return uri?.takeIf { info == "DedicatedGroup" || (info == "UseCurrentlySelectedGroup" && selected == null) }
    }

    /**
     * TS 24.379 §6.2.8.1.3 third case, §10.1.1.2.1.4 (2xx) 4): this user's alert on [group] cancelled with the emergency
     * of a group call (the re-INVITE of McpttService.setPriority): "MEA 1: no-alert", the emergency state cleared.
     */
    fun ownAlertCancelledWithCall(group: String) {
        moveAlert(group, "cancelled with the call's emergency") { s ->
            if (s.mea == Mea.NO_ALERT) Step(s) else Step(s.copy(mea = Mea.NO_ALERT), mes = false)
        }
    }

    /**
     * TS 24.379 §6.2.8.1.19: whether the MCPTT user profile authorises this user to originate ([cancel] false) or cancel
     * an ad hoc group emergency alert (<allow-activate-adhoc-group-emergency-alert>,
     * <allow-cancel-adhoc-group-emergency-alert>). A profile not read leaves the decision to the server, as for the other
     * MCPTT rights of the client.
     */
    private fun adhocAuthorised(cancel: Boolean): Boolean {
        // TS 24.282 §6.2.8.1.19: the same two rights of the MCData user profile.
        if (service == LocationService.MCDATA) return McdataAuthorisation.adhocAlert(client.mcdataProfile, cancel) == null
        if (service != LocationService.MCPTT) return true
        val right = if (cancel) "allow-cancel-adhoc-group-emergency-alert" else "allow-activate-adhoc-group-emergency-alert"
        return client.profile?.allows(right) ?: true
    }

    /**
     * §12.1A.1.1: an ad hoc group emergency alert to the users [criteria] select; the server names its group. An
     * unauthorised request (§6.2.8.1.19) is refused here, nothing sent (1), 2)); the MCPTT alert carries the location
     * (5) -> §6.2.9.1 2): a <Report> with the <CurrentCoordinate>), so without a position it is not sent either.
     */
    suspend fun sendAdhoc(criteria: String, location: EmergencyLocation?) {
        if (!adhocAuthorised(cancel = false)) throw AlertError("ad hoc group emergency alerts are not allowed for this user")
        if (service == LocationService.MCPTT && location == null) throw AlertError("an ad hoc emergency alert needs this phone's location")
        if (_adhoc.value != null) throw AlertError("an ad hoc alert is already active")
        if (locationMissing(location)) throw AlertError("an ad hoc emergency alert needs this phone's location")
        // TS 24.281 §6.2.8.1.27: only an authorised request is sent.
        authoriseAdhoc?.invoke(false)
        // §12.1A.1.1 6) the MCPTT emergency state set, 7) "AH-MEA 2: adhoc-emergency-alert-confirm-pending".
        adhocCriteria = criteria
        moveAdhocAlert("sent (§12.1A.1.1)") { AdhocPriorityTransitions.alertRequested(it) }
        val response = try { message(Fields(clientId = client.config.clientId, adhocAlert = true, criteria = criteria), location, adhocNeedsLocation || location != null) }
            catch (e: Exception) { moveAdhocAlert("not sent") { Step(AdhocPriorityTransitions.alertAnswered(it, 408)) }; throw e }
        // §12.1A.1.1: 2xx "AH-MEA 3", 4xx to 6xx "AH-MEA 1" (the MCPTT emergency state left set, NOTE 5).
        moveAdhocAlert("answered ${response.status} (§12.1A.1.1)") { Step(AdhocPriorityTransitions.alertAnswered(it, response.status)) }
        if (!response.isSuccess) throw failure("ad hoc alert to $criteria", response)
        val group = responseInfo(response)?.callingGroup
        if (group == null && service == LocationService.MCDATA) {
            // TS 24.282 §16.2A.1.1: the 2xx names no group; the controlling function's receipt does ([adhoc]).
            event("ad hoc alert to $criteria: ${response.status}${if (_adhoc.value == null) ", awaiting the receipt" else ""}")
            return
        }
        if (group == null) throw AlertError("no ad hoc group in the answer")
        _adhoc.value = OwnAdhocAlert(group, criteria)
        event("ad hoc alert $group to $criteria: ${response.status}")
    }

    /**
     * TS 24.281 §12.1A.1.4 (MCVideo): modify the participant criteria of this user's ad hoc group emergency alert: a
     * MESSAGE with the ad hoc group, <adhoc-alert-ind> "true", <req-type>
     * "ad-hoc-emergency-alert-participant-criteria-modification" and the new criteria (step 4), with the location (step 5).
     * TS 24.282 §16.2A.1.4 (MCData): the same, as <request-type>; the group and criteria come in the server's response
     * MESSAGE (§16.2A.1.5, [adhoc]).
     */
    suspend fun modifyAdhoc(criteria: String, location: EmergencyLocation?) {
        check(service != LocationService.MCPTT) { "participant criteria modification is the MCVideo and MCData procedure here" }
        val own = _adhoc.value ?: throw AlertError("no ad hoc alert to modify")
        if (locationMissing(location)) throw AlertError("an ad hoc emergency alert needs this phone's location")
        val response = message(Fields(requestUri = own.group, clientId = client.config.clientId, adhocAlert = true, criteria = criteria,
            reqType = ADHOC_CRITERIA_MODIFICATION), location, adhocNeedsLocation || location != null)
        if (!response.isSuccess) throw failure("ad hoc alert ${own.group} modification", response)
        if (service != LocationService.MCDATA) _adhoc.value = OwnAdhocAlert(own.group, criteria)
        event("ad hoc alert ${own.group} criteria now $criteria: ${response.status}")
    }

    /** Move the ad hoc alert state (G.20) and the emergency state by [change] and say so. */
    private fun moveAdhocAlert(why: String, change: (AhMea) -> Step<AhMea>) {
        val (before, after) = groupStore.stepAdhocAlert(change)
        if (before != after) event("own ad hoc alert $why: $after")
    }

    /**
     * §12.1A.1.2: cancel this user's ad hoc alert, addressed to the group the server gave it (4) a)); with [originator]
     * the ad hoc alert another user originated (4) e): <originated-by>): in [group], else in the one ad hoc
     * group of that user's alerts this client was notified of (§12.1A.1.3 1)). This user's own ad hoc alert state is
     * left as it is (7) applies to a request without <originated-by>). The own cancellation: 4) f), 7) "AH-MEA 4:
     * adhoc-emergency-alert-cancel-pending" as it goes; its 2xx leaves it pending (the alert still shown), the receipt
     * settles it ([adhoc]); a 4xx to 6xx with <adhoc-alert-ind> "true" or none, "AH-MEA 3".
     */
    suspend fun cancelAdhoc(originator: String? = null, group: String? = null) {
        if (originator != null && originator != userId) return cancelAdhocOf(originator, group)
        val own = _adhoc.value ?: throw AlertError("no ad hoc alert to cancel")
        if (groupStore.adhocAlert.value == AhMea.CANCEL_PENDING)
            throw AlertError("the ad hoc alert's cancellation is pending (${AhMea.CANCEL_PENDING})")
        // §12.1A.1.2 1), 2): an unauthorised cancellation (§6.2.8.1.19) is not sent.
        if (!adhocAuthorised(cancel = true)) throw AlertError("cancelling ad hoc group emergency alerts is not allowed for this user")
        authoriseAdhoc?.invoke(true)
        moveAdhocAlert("cancel sent (§12.1A.1.2)") { AdhocPriorityTransitions.alertCancelRequested(it) }
        val response = try { message(Fields(requestUri = own.group, clientId = client.config.clientId, adhocAlert = false), null) }
            catch (e: Exception) { moveAdhocAlert("cancel not sent") { AdhocPriorityTransitions.alertCancelRefused(it, null) }; throw e }
        if (!response.isSuccess) {
            moveAdhocAlert("cancel refused ${response.status} (§12.1A.1.2)") { AdhocPriorityTransitions.alertCancelRefused(it, responseInfo(response)?.adhocAlert) }
            throw failure("ad hoc alert ${own.group} cancel", response)
        }
        event("ad hoc alert ${own.group} cancel accepted, awaiting the receipt: ${response.status}")
    }

    private suspend fun cancelAdhocOf(originator: String, named: String?) {
        // §12.1A.1.2 1), 2) (§6.2.8.1.19): any cancellation, of this user's alert or of another user's, needs the right.
        if (!adhocAuthorised(cancel = true)) throw AlertError("cancelling ad hoc group emergency alerts is not allowed for this user")
        val group = named ?: _alerts.value.values.filter { it.adhoc && it.user == originator }.mapNotNull { it.group }.distinct().let {
            when (it.size) {
                1 -> it.single()
                0 -> throw AlertError("no ad hoc alert of $originator known: name the ad hoc group")
                else -> throw AlertError("several ad hoc alerts of $originator: name the ad hoc group")
            }
        }
        authoriseAdhoc?.invoke(true)
        adhocCancelsOfOthers += group
        val response = try { message(Fields(requestUri = group, clientId = client.config.clientId, adhocAlert = false, originatedBy = originator), null) }
            catch (e: Exception) { adhocCancelsOfOthers -= group; throw e }
        if (!response.isSuccess) { adhocCancelsOfOthers -= group; throw failure("ad hoc alert $group of $originator cancel", response) }
        event("ad hoc alert $group of $originator cancel requested: ${response.status}")
        // TS 24.282 §16.2A.3: the controlling function notifies the alert's other users, not the one who cancels it.
        if (service == LocationService.MCDATA) adhocWithdrawn(originator, group, userId)
    }

    /** Another user's ad hoc alert is over, cancelled [by] its originator or an authorised user. */
    private fun adhocWithdrawn(originator: String, group: String?, by: String) {
        val gone = _alerts.value.filter { (_, a) -> a.adhoc && a.user == originator && (group == null || a.group == group) }
        if (gone.isEmpty()) return
        _alerts.value = _alerts.value - gone.keys
        event("ad hoc alert from $originator ($group) withdrawn" + if (by != originator) " by $by" else "")
        gone.values.forEach { listener?.alert(it, false) }
    }

    /**
     * TS 24.282 §24.2.2.1.1 5)e)ii), NOTE 1: the ad hoc group of an ongoing ad hoc group emergency alert, for a
     * communication that follows it: this user's alert ("AH-MEA 3"), else the one last received; null when there is none.
     */
    fun adhocAlertGroup(): String? = _adhoc.value?.group?.takeIf { groupStore.adhocAlert.value == AhMea.INITIATED }
        ?: _alerts.value.values.filter { it.adhoc && it.group != null }.maxByOrNull { it.at }?.group

    // Receiving.

    override suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        if (request.method != "MESSAGE") return false
        val parts = Multipart.parse(request.contentType, request.body)
        val info = parts.firstOrNull { it.mediaType == infoType }?.let { runCatching { decode(it.text) }.getOrNull() } ?: return false
        // §12.1.1.5: the receipt of this client's in-progress emergency group state cancellation; one naming another
        // client of the user is not this client's to act on.
        if (info.emergencyReceived == true && groupAlerts) {
            tx.respond(200)
            if (info.clientId == client.config.clientId) stateCancelReceipt(info)
            else event("emergency state cancel receipt for client ${info.clientId} ignored")
            return true
        }
        val group = info.alert != null && groupAlerts
        // §12.1.1.3 steps 3 to 6: a notification of a group's emergency or imminent peril state, without an alert (an
        // imminent peril group call, another user in the emergency group call, or the state's cancellation).
        val callNotice = groupAlerts && (info.emergency != null || info.imminentPeril != null) && (info.callingGroup ?: info.requestUri) != null
        // TS 24.282 §16.2A.1.5: the response to a criteria modification has <adhoc-alert-ind-rcvd> without <adhoc-alert-ind>;
        // TS 24.281 §12.1A.1.5 (MCVideo): the same, with <resp-type> "ad-hoc-emergency-alert-participant-criteria-modification".
        val criteriaResponse = info.adhocAlert == null && info.adhocAlertReceived == true &&
            (service == LocationService.MCDATA || (service == LocationService.MCVIDEO && info.reqType == ADHOC_CRITERIA_MODIFICATION))
        val adhoc = info.adhocAlert != null || criteriaResponse
        if (!group && !callNotice && !adhoc && info.alertArea == null && info.groupArea == null) return false
        val location = parts.firstOrNull { it.mediaType == service.mime }?.let { runCatching { EmergencyLocation.parse(it.text) }.getOrNull() }
        // TS 24.281 §12.1A.1.2: an MCVideo receipt for another client of the user is refused, as the Linux client
        // (§12.1A.1.5 makes no such check of the response to a criteria modification: answered 200 (OK), step 3).
        if (service == LocationService.MCVIDEO && !criteriaResponse && info.adhocAlertReceived == true && info.clientId != null && info.clientId != client.config.clientId) {
            event("ad hoc alert receipt for client ${info.clientId} refused")
            tx.respond(403)
            return true
        }
        tx.respond(200) // §12.1.1.3 steps 7, 8
        when {
            info.alertArea != null || info.groupArea != null -> area(info)
            adhoc -> adhoc(info, location)
            else -> {
                if (callNotice) groupState(info)
                if (group) groupAlert(info, location)
            }
        }
        return true
    }

    /**
     * An alert cancelled in a call re-INVITE rather than by MESSAGE (TS 24.379 §10.1.1.2.1.6 3) b) ii) B),
     * §10.1.2.2.1.2 3) b) ii) B)): [originator]'s alert on [group], cancelled by [by]; this user's own alert when
     * [originator] is this user.
     */
    fun cancelledInCall(group: String, originator: String, by: String?) =
        groupAlert(Fields(callingUser = by, callingGroup = group, alert = false, originatedBy = originator), null)

    /**
     * A group call's emergency or imminent peril indications (an INVITE, re-INVITE or INFO of the call, McpttService):
     * the group's state as a notification sets it (§10.1.1.2.1.6, §10.1.2.2.1.6, §6.2.8.1.13 3)).
     */
    fun callIndication(group: String, user: String?, emergency: Boolean?, imminent: Boolean?) {
        if (emergency == null && imminent == null) return
        groupState(Fields(callingGroup = group, callingUser = user, emergency = emergency, imminentPeril = imminent), inCall = true)
    }

    private fun groupAlert(info: Fields, location: EmergencyLocation?) {
        val on = info.alert!!
        val group = info.callingGroup ?: info.requestUri
        val originator = info.originatedBy ?: info.callingUser
        if (info.alertReceived == true || originator == null || originator == userId) {
            // The receipt of our own alert or its cancellation (§12.1.1.2: with "MEA 4", <alert-ind> "false" "MEA 1" and
            // the emergency state cleared, "true" "MEA 3"), or an authorised user cancelled it (§12.1.1.3 2) b) "MEA 1",
            // G.1: the emergency state cleared); the server's report of the alert up: "MEA 3", which does not set the
            // emergency state (an alert only reported, see [inEmergencyState]).
            if (group != null) moveAlert(group, if (info.alertReceived == true) "receipt" else "reported") { s ->
                when {
                    s.mea == Mea.CANCEL_PENDING && info.alertReceived == true -> PriorityTransitions.alertCancelReceipt(s, on)
                    on -> Step(s.copy(mea = Mea.INITIATED))
                    else -> PriorityTransitions.notified(s, null, null, alert = false, ownAlertNamed = true).let {
                        if (it.mes == null) it.copy(mes = false) else it
                    }
                }
            }
            val by = info.callingUser?.takeIf { it != userId && info.alertReceived != true }
            event("own alert on $group ${if (on) "active" else "cancelled"}${by?.let { " by $it" } ?: ""}")
            if (!on && by != null && group != null) listener?.ownCancelled(service, group, by)
            return
        }
        val alert = EmergencyAlert(service, originator, group, false, location)
        _alerts.value = if (on) _alerts.value + (key(originator, group) to alert) else _alerts.value - key(originator, group)
        event("alert from $originator on $group: ${if (on) "raised at ${location?.latitude}, ${location?.longitude}" else "cancelled"}")
        listener?.alert(alert, on)
    }

    /**
     * §12.1.1.3 steps 2 c), 3 to 6 (a MESSAGE notification, PriorityTransitions.notified): <emergency-ind> "true" sets
     * the group's "MEG 2: in-progress", "false" "MEG 1: no-emergency" and "MEGC 1"; <imminentperil-ind> the same for "MIG
     * 2" and "MIG 1"/"MIGC 1"; [inCall]: a group call's indications (§10.1.1.2.1.6, PriorityTransitions.callIndicated).
     */
    private fun groupState(info: Fields, inCall: Boolean = false) {
        val group = info.callingGroup ?: info.requestUri ?: return
        onGroupState?.invoke(group, info.callingUser, info.emergency, info.imminentPeril)
        // §6.2.8.1.13 3) a) i) (and the NOTE of §6.3.3.1.6 step 3) d)): the emergency state takes over from an imminent
        // peril state, which ends ("MIG 1: no-imminent-peril") even when <imminentperil-ind> is absent.
        val (before, after) = if (inCall) groupStore.update(group, info.callingUser) { PriorityTransitions.callIndicated(it, info.emergency, info.imminentPeril) }
            else groupStore.step(group, info.callingUser) { PriorityTransitions.notified(it, info.emergency, info.imminentPeril) }
        event("$group: " + listOfNotNull(info.emergency?.let { if (it) "emergency in progress" else "emergency cancelled" },
            info.imminentPeril?.let { if (it) "imminent peril in progress" else "imminent peril cancelled" }).joinToString(", ") +
            (info.callingUser?.let { " ($it)" } ?: "") + changesOf(before, after))
    }

    private fun changesOf(before: GroupPriorityStates, after: GroupPriorityStates) =
        GroupPriorityStore.changes(before, after).let { if (it.isEmpty()) "" else ": $it" }

    private fun adhoc(info: Fields, location: EmergencyLocation?) {
        val on = info.adhocAlert ?: true
        val group = info.callingGroup ?: info.requestUri
        if (service == LocationService.MCVIDEO && info.adhocAlert == null && info.adhocAlertReceived == true) {
            // TS 24.281 §12.1A.1.5: the response to this user's criteria modification: the ad hoc group identity and the
            // criteria stored (step 1) and shown (step 2); the 200 (OK) is sent ([handle], step 3).
            val own = _adhoc.value
            val stored = group ?: own?.group
            if (stored != null) _adhoc.value = OwnAdhocAlert(stored, info.criteria ?: own?.criteria ?: "")
            event("own ad hoc alert $stored: criteria now ${info.criteria} (§12.1A.1.5)")
            return
        }
        if (info.adhocAlertReceived == true) {
            // §12.1A.1.2: the receipt "with an <mcptt-client-id> matching the MCPTT client ID included in the sent SIP
            // MESSAGE request"; one for another client of the user is not this client's.
            if (info.clientId != null && info.clientId != client.config.clientId) {
                event("ad hoc alert receipt for client ${info.clientId} ignored"); return
            }
            // The receipt of the cancellation of another user's alert ([cancelAdhocOf]) leaves this user's alert as it is.
            if (group != null && group != _adhoc.value?.group && adhocCancelsOfOthers.remove(group)) {
                event("ad hoc alert $group of another user: ${if (on) "not cancelled" else "cancelled"}"); return
            }
            // §12.1A.1.2 receipt 1) "AH-MEA 4" -> "AH-MEA 1", the emergency state cleared; 2) -> "AH-MEA 3"; the alert's own
            // receipt "AH-MEA 2" -> "AH-MEA 3".
            if (info.adhocAlert != null) moveAdhocAlert("receipt (§12.1A.1.2)") { AdhocPriorityTransitions.alertReceipt(it, on) }
            if (group != null) _adhoc.value = if (on) OwnAdhocAlert(group, info.criteria ?: _adhoc.value?.criteria ?: adhocCriteria ?: "") else null
            event("own ad hoc alert $group ${if (on) "active" else "ended"}")
            return
        }
        val user = info.callingUser ?: return
        if (!on) {
            // §12.1A.1.3: a cancellation; with <originated-by>, of that user's alert by an authorised user (NOTE 2).
            val originator = info.originatedBy ?: user
            if (originator == userId) {
                // 2) b): this user's own alert cancelled by an authorised user: "AH-MEA 1: no-adhoc-alert".
                if (info.originatedBy == userId) moveAdhocAlert("cancelled by $user (§12.1A.1.3 2) b))") { AdhocPriorityTransitions.alertCancelledByOther(it) }
                if (user != userId && _adhoc.value != null) {
                    val own = _adhoc.value!!
                    _adhoc.value = null
                    event("own ad hoc alert ${own.group} cancelled by $user")
                    listener?.ownCancelled(service, group ?: own.group, user)
                }
                return
            }
            adhocWithdrawn(originator, group, user)
            return
        }
        if (user == userId) return
        val alert = EmergencyAlert(service, user, group, true, location, info.criteria)
        _alerts.value = if (on) _alerts.value + (key(user, group) to alert) else _alerts.value - key(user, group)
        event("ad hoc alert from $user ($group, ${info.criteria}): ${if (on) "raised" else "withdrawn"}")
        listener?.alert(alert, on)
    }

    private fun area(info: Fields) {
        val alertArea = info.alertArea != null
        val entered = (info.alertArea ?: info.groupArea)!!
        var notice = AreaNotice(service, alertArea, entered, info.associatedGroup)
        val own = serviceGroupAlert
        val raising = groupAlerts || own != null
        if (alertArea && entered && raising && (if (groupAlerts) !inEmergencyState() else own!!.alerting().isEmpty())) {
            // §12.1.1.6 (TS 24.282 §16.2.1.5, TS 24.281 §11.2.1.5 1) a) ii)): entering an emergency alert area raises an
            // alert, unless the user is in the emergency state: one this client's own alert set. An own alert the server
            // reports after a restart of the app (still active there) is not that state: the alert is raised again.
            val target = defaultGroup()
            val where = position()
            notice = notice.copy(alerted = target)
            if (target != null && where != null) client.scope.launch {
                runCatching { if (groupAlerts) send(target, true, where) else own!!.raise(target, where) }
                    .onFailure { event("area alert on $target: ${it.message}") }
            } else notice = notice.copy(alerted = null).also { event("area alert: no ${if (target == null) "group" else "position"}") }
        }
        // TS 24.281 §11.2.1.4 for MCVideo, as the other services.
        if (!alertArea && (groupAlerts || service == LocationService.MCVIDEO)) {
            // TS 24.379 §12.1.1.4 step 2 (TS 24.282 §16.2.1.4 step 2): affiliate to (entered) or de-affiliate from (left)
            // the group the participating function indicates in <associated-group-id>, by the affiliation status change
            // procedure (§9.2.1.2, TS 24.282 §8.2.2): that group only, the user's other groups kept.
            val group = info.associatedGroup
            val mc = when (service) { LocationService.MCPTT -> McService.MCPTT; LocationService.MCDATA -> McService.MCDATA; LocationService.MCVIDEO -> McService.MCVIDEO }
            if (group == null) event("group geographic area notice without <associated-group-id>")
            else client.scope.launch {
                runCatching { if (entered) client.changeAffiliation(mc, listOf(group), emptyList()) else client.changeAffiliation(mc, emptyList(), listOf(group)) }
                    .onSuccess { event("group geographic area of $group ${if (entered) "entered: affiliated" else "left: de-affiliated"}") }
                    .onFailure { event("group geographic area of $group: affiliation change: ${it.message}") }
            }
            notice = notice.copy(affiliation = if (group == null) null else entered)
        }
        notices += notice
        while (notices.size > 20) notices.removeAt(0)
        event("${if (alertArea) "emergency alert area" else "geographic area of ${info.associatedGroup}"} ${if (entered) "entered" else "left"}")
        listener?.area(notice)
    }

    /** Alerts are soft state of the server; a new registration keeps ours, the server repeats the others' (§16.2.3.3). */
    override suspend fun flowLost() {}
}
