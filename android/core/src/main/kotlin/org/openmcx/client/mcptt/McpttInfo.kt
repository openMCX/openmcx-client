//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.openmcx.client.body.Xml
import org.openmcx.client.body.XmlElement
import org.openmcx.client.body.child
import org.openmcx.client.body.childText
import org.openmcx.client.body.children
import org.openmcx.client.body.descendants
import org.openmcx.client.body.text

/**
 * The mcptt-info document (TS 24.379 Annex F.1), namespace `urn:3gpp:ns:mcpttInfo:1.0`.
 * Elements are written in the `mcptt-ParamsType` sequence order. [extra] carries
 * elements this client does not model, as (name, value) text pairs, when parsing.
 */
data class McpttInfo(
    val accessToken: String? = null,
    val sessionType: String? = null,
    val requestUri: String? = null,
    val callingUserId: String? = null,
    val calledPartyId: String? = null,
    val callingGroupId: String? = null,
    val emergency: Boolean? = null,
    /** The emergency alert indication (§12.1), and whose alert an authorised user cancels. */
    val alert: Boolean? = null,
    val imminentPeril: Boolean? = null,
    /** A broadcast group call (TS 24.379 §6.2.8.2, annex F.1: `<broadcast-ind>`, an xs:boolean without a wrapper). */
    val broadcast: Boolean? = null,
    val associatedGroupId: String? = null,
    val originatedBy: String? = null,
    val clientId: String? = null,
    /** The server's receipt of this client's alert (§12.1.1.1 step 7). */
    val alertReceived: Boolean? = null,
    /**
     * In `<anyExt>` (annex F.1.2 declares it a global element, F.1.3 its value in <mcpttBoolean>): <emergency-ind-rcvd>,
     * the controlling function's receipt of this client's in-progress emergency group state cancellation (§12.1.1.5,
     * §12.1.3.3 1) b) vi), 2) h)); also read from <mcptt-Params>, where older peers put it.
     */
    val emergencyReceived: Boolean? = null,
    /** In `<anyExt>`: the ad hoc group emergency alert (§12.1A) and its receipt, with the participant criteria. */
    val participantCriteria: String? = null,
    /** In `<anyExt>`: entry into (true) or exit from an emergency alert area or a group's geographic area (§6.3.2.4). */
    val emergencyAlertArea: Boolean? = null,
    val groupGeoArea: Boolean? = null,
    val adhocAlert: Boolean? = null,
    val adhocAlertReceived: Boolean? = null,
    /**
     * In `<anyExt>` (annex F.1.3): <adhoc-emergency-ind>, the emergency of an ad hoc group call (§6.2.8.1.21 2),
     * §17.2.2.1.2 4) b)).
     */
    val adhocEmergency: Boolean? = null,
    /**
     * In `<anyExt>` (annex F.1.3 ao)): <adhoc-grp-emg-alert-grp-ind>, an ad hoc group call that follows an ad hoc group
     * emergency alert, to the alert's ad hoc group (§17.2.2.1.1 step 10 b) NOTE 1, d) iv)).
     */
    val adhocEmergencyAlertGroup: Boolean? = null,
    /**
     * In `<anyExt>` (TS 24.379 Annex F.1.3), functional aliases (§9A): the alias presented by the caller, the alias
     * called, the call to an alias (§11.1.1.2.1.1 step 14c), and the request type of the alias status subscription
     * (`functional-alias-status-determination`, §9A.2.1.3).
     */
    val functionalAlias: String? = null,
    val calledFunctionalAlias: String? = null,
    val callToFunctionalAlias: Boolean? = null,
    val requestType: String? = null,
    /** In `<anyExt>` (annex F.1.3 af)): the number of forwardings of a private call (§11.1.1.2.1.1 14B), 14C)). */
    val forwardingSequenceNumber: Int? = null,
    /**
     * In `<anyExt>` (annex F.1.2 `releaseReasonType`): why the server ends the call, e.g. "not selected for call" for a
     * first-to-answer invitee that another one beat (§11.1.1.2.1.2, SIP BYE step 1 a)).
     */
    val releaseReason: String? = null,
    /** In `<anyExt>`: the preconfigured group whose configuration an ad hoc group call uses (§17.2.2.1.1, 2xx step 3). */
    val preconfiguredGroupId: String? = null,
    /**
     * In `<anyExt>`: <end-to-end-security> "true", the originator's request for an end-to-end protected ad hoc group
     * call (§17.2.2.1.1 step 10 c) iii), annex F.1.3 al)); the 2xx names the preconfigured group that keys it.
     */
    val endToEndSecurity: Boolean? = null,
    /** In `<anyExt>` (annex F.1.3): the type of an ambient listening call (§11.1.6), `remote-init` or `local-init`. */
    val ambientListeningType: String? = null,
    /**
     * In `<anyExt>` (annex F.1.2, F.1.3): the elements of the private call services (call-back §11.1.5, remotely
     * initiated calls §10.1.5 and §11.1.7, transfer §11.1.8, forwarding §11.1.9) other than <request-type> and
     * <forwarding-sequence-number>, by name ([SERVICE_ELEMENTS]): <response-type>, <urgency-ind>, ...
     */
    val service: Map<String, String> = emptyMap(),
    /** In `<anyExt>` (annex F.1.3): a call placed for a remotely initiated private call request (§11.1.1.2.1.1 14A) D)). */
    val remotelyInitiatedCallRequest: Boolean? = null,
    /**
     * In `<anyExt>` (annex F.1.2 mcpttIdListType): the <forwarding-immediate-list> and <forwarding-other-list> of a
     * forwarded private call (§11.1.1.2.1.1 14C) e) ii) C), D), §11.1.1.2.2.1 8) c) ii) G) III), IV)), both written, an
     * empty list without an <entry>; null for any other call.
     */
    val forwardingLists: ForwardingLists? = null,
    /**
     * In `<anyExt>` (annex F.1.3 n)): one <non-acknowledged-user> per MCPTT ID, the required members of an acknowledged
     * group call that have not answered, in the controlling function's SIP INFO request (TS 24.379 §6.3.3.3).
     */
    val nonAcknowledgedUsers: List<String> = emptyList(),
    val extra: Map<String, String> = emptyMap(),
) {
    fun encode(): String = Xml.document("mcpttinfo", NAMESPACE) {
        element("mcptt-Params") {
            wrapped("mcptt-access-token", accessToken, "mcpttString")
            leaf("session-type", sessionType)
            wrapped("mcptt-request-uri", requestUri, "mcpttURI")
            wrapped("mcptt-calling-user-id", callingUserId, "mcpttURI")
            wrapped("mcptt-called-party-id", calledPartyId, "mcpttURI")
            wrapped("mcptt-calling-group-id", callingGroupId, "mcpttURI")
            emergency?.let { wrapped("emergency-ind", it.toString(), "mcpttBoolean") }
            alert?.let { wrapped("alert-ind", it.toString(), "mcpttBoolean") }
            imminentPeril?.let { wrapped("imminentperil-ind", it.toString(), "mcpttBoolean") }
            leaf("broadcast-ind", broadcast?.toString())
            wrapped("associated-group-id", associatedGroupId, "mcpttURI")
            wrapped("originated-by", originatedBy, "mcpttURI")
            wrapped("mcptt-client-id", clientId, "mcpttString")
            alertReceived?.let { wrapped("alert-ind-rcvd", it.toString(), "mcpttBoolean") }
            if (participantCriteria != null || emergencyAlertArea != null || groupGeoArea != null || adhocAlert != null ||
                adhocAlertReceived != null || adhocEmergency != null || adhocEmergencyAlertGroup != null || functionalAlias != null || calledFunctionalAlias != null ||
                callToFunctionalAlias != null || requestType != null || forwardingSequenceNumber != null || releaseReason != null ||
                preconfiguredGroupId != null || ambientListeningType != null || service.isNotEmpty() ||
                remotelyInitiatedCallRequest != null || endToEndSecurity != null || forwardingLists != null || emergencyReceived != null ||
                nonAcknowledgedUsers.isNotEmpty()) element("anyExt") {
                leaf("ambient-listening-type", ambientListeningType)
                leaf("call-participants-criterias", participantCriteria)
                leaf("emergency-alert-area-ind", emergencyAlertArea?.toString())
                leaf("group-geo-area-ind", groupGeoArea?.toString())
                leaf("adhoc-alert-ind", adhocAlert?.toString())
                leaf("adhoc-alert-ind-rcvd", adhocAlertReceived?.toString())
                leaf("adhoc-emergency-ind", adhocEmergency?.toString())
                leaf("adhoc-grp-emg-alert-grp-ind", adhocEmergencyAlertGroup?.toString())
                leaf("end-to-end-security", endToEndSecurity?.toString())
                wrapped("functional-alias-URI", functionalAlias, "mcpttURI")
                wrapped("called-functional-alias-URI", calledFunctionalAlias, "mcpttURI")
                leaf("call-to-functional-alias-ind", callToFunctionalAlias?.toString())
                emergencyReceived?.let { wrapped("emergency-ind-rcvd", it.toString(), "mcpttBoolean") }
                // The service elements in the schema's order (annex F.1.2), <forwarding-sequence-number> among them.
                leaf("request-type", requestType)
                for (name in SERVICE_ELEMENTS) leaf(name, if (name == "forwarding-sequence-number") forwardingSequenceNumber?.toString() else service[name])
                leaf("release-reason", releaseReason)
                wrapped("preconfigured-group-id", preconfiguredGroupId, "mcpttURI")
                remotelyInitiatedCallRequest?.let { wrapped("remotely-initiated-call-request-ind", it.toString(), "mcpttBoolean") }
                for (user in nonAcknowledgedUsers) wrapped("non-acknowledged-user", user, "mcpttURI")
                forwardingLists?.let { lists ->
                    for ((name, entries) in listOf("forwarding-immediate-list" to lists.immediate, "forwarding-other-list" to lists.other))
                        element(name) {
                            for (e in entries) element("entry") {
                                leaf("uri-entry", e.user)
                                if (e.fields.isNotEmpty()) element("anyExt") { for ((k, v) in e.fields) leaf(k, v) }
                            }
                        }
                }
            }
        }
    }

    private fun XmlElement.wrapped(name: String, value: String?, wrapper: String) {
        if (value != null) element(name) { attr("type", "Normal"); leaf(wrapper, value) }
    }

    companion object {
        const val NAMESPACE = "urn:3gpp:ns:mcpttInfo:1.0"
        const val CONTENT_TYPE = "application/vnd.3gpp.mcptt-info+xml"

        /**
         * TS 24.379 annex F.1.2: the private call service elements of <anyExt> after <request-type>, in schema order
         * (as the OpenMCS servers write them), with those of the remote change of a selected group (§10.1.4);
         * <forwarding-sequence-number> is [forwardingSequenceNumber].
         */
        val SERVICE_ELEMENTS = listOf("response-type", "urgency-ind", "time-of-request", "selected-group-change-outcome",
            "affiliation-required", "notify-remote-user",
            "ric-app-level-priority", "ric-commencement-mode", "remotely-initiated-call-outcome", "call-transfer-ind",
            "transfer-call-outcome", "transfer-announced-ind", "replaces-header-value", "call-forwarding-ind",
            "forwarding-reason", "forwarded-by-mcptt-id", "forwarding-target-id", "forwarding-target-orig-id",
            "forwarding-sequence-number", "forwarding-call-outcome", "forwarded-by-functional-alias",
            "forwarding-target-is-functional-alias")

        fun parse(text: String): McpttInfo {
            val root = Xml.parse(text)
            val params = root.child("mcptt-Params") ?: root
            fun value(name: String) = params.child(name)?.let {
                it.child("mcpttURI") ?: it.child("mcpttString") ?: it.child("mcpttBoolean") ?: it
            }?.text()
            val known = setOf("mcptt-access-token", "session-type", "mcptt-request-uri", "mcptt-calling-user-id",
                "mcptt-called-party-id", "mcptt-calling-group-id", "emergency-ind", "alert-ind", "imminentperil-ind", "broadcast-ind", "associated-group-id",
                "originated-by", "mcptt-client-id", "alert-ind-rcvd", "emergency-ind-rcvd", "anyExt")
            // The elements of the forwarding lists' entries are not the request's own (annex F.1.2 mcpttIdListType).
            fun inList(e: org.w3c.dom.Node): Boolean = generateSequence(e.parentNode) { it.parentNode }
                .any { it.localName in ForwardingLists.NAMES }
            fun ext(name: String) = params.child("anyExt")?.descendants(name)?.firstOrNull { !inList(it) }?.text()
            fun flag(name: String) = ext(name)?.trim()?.let { it == "true" || it == "1" }
            return McpttInfo(
                accessToken = value("mcptt-access-token"),
                sessionType = params.childText("session-type"),
                requestUri = value("mcptt-request-uri"),
                callingUserId = value("mcptt-calling-user-id"),
                calledPartyId = value("mcptt-called-party-id"),
                callingGroupId = value("mcptt-calling-group-id"),
                emergency = value("emergency-ind")?.toBooleanStrictOrNull(),
                alert = value("alert-ind")?.toBooleanStrictOrNull(),
                imminentPeril = value("imminentperil-ind")?.toBooleanStrictOrNull(),
                broadcast = params.childText("broadcast-ind")?.trim()?.let { it == "true" || it == "1" },
                associatedGroupId = value("associated-group-id"),
                originatedBy = value("originated-by"),
                clientId = value("mcptt-client-id"),
                alertReceived = value("alert-ind-rcvd")?.toBooleanStrictOrNull(),
                emergencyReceived = (value("emergency-ind-rcvd") ?: params.child("anyExt")?.descendants("emergency-ind-rcvd")?.firstOrNull()
                    ?.let { (it.child("mcpttBoolean") ?: it).text() })?.trim()?.let { it == "true" || it == "1" },
                participantCriteria = ext("call-participants-criterias"),
                emergencyAlertArea = flag("emergency-alert-area-ind"),
                groupGeoArea = flag("group-geo-area-ind"),
                adhocAlert = flag("adhoc-alert-ind"),
                adhocAlertReceived = flag("adhoc-alert-ind-rcvd"),
                adhocEmergency = flag("adhoc-emergency-ind"),
                adhocEmergencyAlertGroup = flag("adhoc-grp-emg-alert-grp-ind"),
                functionalAlias = ext("functional-alias-URI"),
                calledFunctionalAlias = ext("called-functional-alias-URI"),
                callToFunctionalAlias = flag("call-to-functional-alias-ind"),
                requestType = ext("request-type"),
                forwardingSequenceNumber = ext("forwarding-sequence-number")?.trim()?.toIntOrNull(),
                releaseReason = ext("release-reason")?.trim(),
                preconfiguredGroupId = params.child("anyExt")?.descendants("preconfigured-group-id")?.firstOrNull()
                    ?.let { it.child("mcpttURI") ?: it }?.text()?.trim(),
                endToEndSecurity = flag("end-to-end-security"),
                ambientListeningType = ext("ambient-listening-type")?.trim(),
                service = SERVICE_ELEMENTS.filter { it != "forwarding-sequence-number" }
                    .mapNotNull { name -> params.child("anyExt")?.descendants(name)?.firstOrNull { !inList(it) }
                        ?.let { (it.child("mcpttURI") ?: it.child("mcpttString") ?: it).text().trim() }?.let { name to it } }.toMap(),
                remotelyInitiatedCallRequest = params.child("anyExt")?.descendants("remotely-initiated-call-request-ind")?.firstOrNull()
                    ?.let { (it.child("mcpttBoolean") ?: it).text().trim() }?.let { it == "true" || it == "1" },
                forwardingLists = params.child("anyExt")?.let { ext ->
                    fun list(name: String) = ext.descendants(name).firstOrNull()?.children("entry")?.map { entry ->
                        ForwardingEntry(entry.childText("uri-entry")?.trim() ?: "",
                            entry.child("anyExt")?.children()?.associate { it.localName to it.text() } ?: emptyMap())
                    }
                    val immediate = list("forwarding-immediate-list"); val other = list("forwarding-other-list")
                    if (immediate == null && other == null) null else ForwardingLists(immediate.orEmpty(), other.orEmpty())
                },
                nonAcknowledgedUsers = params.child("anyExt")?.descendants("non-acknowledged-user")?.filter { !inList(it) }
                    ?.mapNotNull { (it.child("mcpttURI") ?: it).text().trim().ifEmpty { null } }.orEmpty(),
                extra = params.children().filter { it.localName !in known }.associate { it.localName to it.text() },
            )
        }
    }
}

/** An <entry> of a forwarding list (annex F.1.2): the forwarded user's MCPTT ID and the elements of its <anyExt>, in order. */
data class ForwardingEntry(val user: String, val fields: Map<String, String> = emptyMap())

/** The <forwarding-immediate-list> and <forwarding-other-list> of a forwarded private call (TS 24.379 §11.1.1.2.1.1 14C)). */
data class ForwardingLists(val immediate: List<ForwardingEntry> = emptyList(), val other: List<ForwardingEntry> = emptyList()) {
    companion object {
        val NAMES = setOf("forwarding-immediate-list", "forwarding-other-list")

        /**
         * §11.1.1.2.1.1 14C) b) ("immediate"), c) ("no-answer", "manual-input"): [cached] (the lists of the forwarded
         * call, 14C) d)) with an entry appended for a forwarding request [request] (its service elements): the forwarded
         * user's MCPTT ID (<forwarded-by-mcptt-id>) and in its <anyExt> the new sequence number [sequence] (b) i), c) i)),
         * the request's <forwarded-by-mcptt-id>, <forwarded-by-functional-alias>, <forwarding-target-orig-id>,
         * <forwarding-target-is-functional-alias>, <forwarding-target-id> (ii) to vi)), each if present, and in the
         * other list <forwarding-reason> (c) vii)).
         */
        fun appended(cached: ForwardingLists, request: Map<String, String>, sequence: Int): ForwardingLists {
            val reason = request["forwarding-reason"]
            val user = request["forwarded-by-mcptt-id"] ?: return cached
            val fields = linkedMapOf("forwarding-sequence-number" to sequence.toString())
            for (name in listOf("forwarded-by-mcptt-id", "forwarded-by-functional-alias", "forwarding-target-orig-id",
                    "forwarding-target-is-functional-alias", "forwarding-target-id")) request[name]?.let { fields[name] = it }
            return when (reason) {
                "immediate" -> cached.copy(immediate = cached.immediate + ForwardingEntry(user, fields))
                "no-answer", "manual-input" -> cached.copy(other = cached.other + ForwardingEntry(user, fields + ("forwarding-reason" to reason)))
                else -> cached
            }
        }
    }
}
