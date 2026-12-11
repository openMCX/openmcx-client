//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import org.openmcx.client.body.Xml
import org.openmcx.client.body.child
import org.openmcx.client.body.childText
import org.openmcx.client.body.descendants
import org.openmcx.client.body.text

/**
 * The mcdata-info document (TS 24.282 Annex D.1), namespace `urn:3gpp:ns:mcdataInfo:1.0`.
 * Elements are written in the schema's sequence order.
 */
data class McdataInfo(
    val accessToken: String? = null,
    val requestType: String? = null,
    val requestUri: String? = null,
    val callingUserId: String? = null,
    val calledPartyId: String? = null,
    val callingGroupId: String? = null,
    val clientId: String? = null,
    /** The emergency alert (§16.2) and whose alert an authorised user cancels. */
    val alert: Boolean? = null,
    val originatedBy: String? = null,
    /** In `<anyExt>`: the server's receipt of this client's alert (§16.2.1.1). */
    val alertReceived: Boolean? = null,
    /** In `<anyExt>`: entry into (true) or exit from an emergency alert area or a group's geographic area (§17.2.4). */
    val associatedGroupId: String? = null,
    val emergencyAlertArea: Boolean? = null,
    val groupGeoArea: Boolean? = null,
    val usedPriority: Int? = null,
    val userRequestedPriority: Int? = null,
    val controllerPsi: String? = null,
    /**
     * In `<anyExt>` (TS 24.282 Annex D.1), functional aliases (§22): the call to an alias, the alias presented by the
     * sender and the alias called.
     */
    val callToFunctionalAlias: Boolean? = null,
    val functionalAlias: String? = null,
    val calledFunctionalAlias: String? = null,
    /** In `<anyExt>` (TS 24.282 Annex D.1): an emergency (§6.2.8.1.1, §6.2.8.3.2) or imminent peril (§6.2.8.1.9) communication. */
    val emergency: Boolean? = null,
    val imminentPeril: Boolean? = null,
    /** In `<anyExt>` (TS 24.282 §18.3.2.1 step 9): the INVITE establishes a pre-established session. */
    val preEstablishedSession: Boolean? = null,
    /**
     * In `<anyExt>` (TS 24.282 §9.2.5.1.2, §9.2.5.1.3): the state the participating function's re-INVITE in a
     * pre-established session reports: "establish-request", "establish-success", "establish-fail",
     * "terminate-request", "terminated".
     */
    val communicationState: String? = null,
    /**
     * In `<anyExt>` (TS 24.282 Annex D.1), the control of communications storage (§21.3.2.2): all private, all group
     * communications, or "enable"/"disable" for the users and groups of the msgstore-ctrl-request body (Annex D.7).
     */
    val storeAllPrivate: Boolean? = null,
    val storeAllGroup: Boolean? = null,
    val storeSpecificPrivate: String? = null,
    val storeSpecificGroup: String? = null,
    /** In `<anyExt>`: the participant criteria of an ad hoc group communication (§9.2.2.2.1 step 3A, §24.2.2.1.1). */
    val participantCriteria: String? = null,
    /**
     * In `<anyExt>`, the ad hoc group emergency alert (§16.2A.1): raised or cancelled, the server's receipt of the request,
     * the additional information the user gave with it; and a communication that follows such an alert, on its ad hoc
     * group (§24.2.2.2.1 10)d)).
     */
    val adhocAlert: Boolean? = null,
    val adhocAlertReceived: Boolean? = null,
    val adhocInformation: String? = null,
    val adhocAlertGroup: Boolean? = null,
    /**
     * In `<anyExt>` (annex D.1), the end-to-end security of an ad hoc group (§24.1): <end-to-end-security> "true", the
     * originator's request for it (§24.2.2.1.1 steps 5 e) ii) C), 6 e) ii) C), 7 c) iii)), and the preconfigured group whose
     * security related information protects it, written <preconfigured-group-id> (the annex D.1 element; the procedures,
     * §9.2.2.2.1 3A) a) iv) A) and §24.2.7.2, name it <preconfigured-group>, also read).
     */
    val endToEndSecurity: Boolean? = null,
    val preconfiguredGroup: String? = null,
) {
    fun encode(): String = Xml.document("mcdatainfo", NAMESPACE) {
        element("mcdata-Params") {
            if (accessToken != null) element("mcdata-access-token") { attr("type", "Normal"); leaf("mcdataString", accessToken) }
            leaf("request-type", requestType)
            uri("mcdata-request-uri", requestUri)
            uri("mcdata-calling-user-id", callingUserId)
            uri("mcdata-called-party-id", calledPartyId)
            uri("mcdata-calling-group-id", callingGroupId)
            if (alert != null) element("alert-ind") { attr("type", "Normal"); leaf("mcdataBoolean", alert.toString()) }
            uri("originated-by", originatedBy)
            if (clientId != null) element("mcdata-client-id") { attr("type", "Normal"); leaf("mcdataString", clientId) }
            uri("mcdata-controller-psi", controllerPsi)
            if (emergency != null || imminentPeril != null || alertReceived != null || associatedGroupId != null || userRequestedPriority != null || usedPriority != null ||
                emergencyAlertArea != null || groupGeoArea != null || callToFunctionalAlias != null || functionalAlias != null ||
                calledFunctionalAlias != null || preEstablishedSession != null || communicationState != null ||
                storeAllPrivate != null || storeAllGroup != null || storeSpecificPrivate != null ||
                storeSpecificGroup != null || participantCriteria != null || adhocAlert != null || adhocAlertReceived != null ||
                adhocInformation != null || adhocAlertGroup != null || endToEndSecurity != null || preconfiguredGroup != null) element("anyExt") {
                leaf("emergency-ind", emergency?.toString())
                leaf("imminentperil-ind", imminentPeril?.toString())
                leaf("alert-ind-rcvd", alertReceived?.toString())
                leaf("associated-group-id", associatedGroupId)
                leaf("user-requested-priority", userRequestedPriority?.toString())
                leaf("used-priority", usedPriority?.toString())
                leaf("emergency-alert-area-ind", emergencyAlertArea?.toString())
                leaf("group-geo-area-ind", groupGeoArea?.toString())
                leaf("call-to-functional-alias-ind", callToFunctionalAlias?.toString())
                uri("functional-alias-URI", functionalAlias)
                uri("called-functional-alias-URI", calledFunctionalAlias)
                leaf("pre-established-session-ind", preEstablishedSession?.toString())
                leaf("mcdata-communication-state", communicationState)
                leaf("comn-participants-criteria", participantCriteria)
                leaf("adhoc-grp-emg-alert-grp-ind", adhocAlertGroup?.toString())
                leaf("adhoc-additional-information", adhocInformation)
                leaf("adhoc-alert-ind", adhocAlert?.toString())
                leaf("adhoc-alert-ind-rcvd", adhocAlertReceived?.toString())
                leaf("end-to-end-security", endToEndSecurity?.toString())
                leaf("preconfigured-group-id", preconfiguredGroup)
                leaf("store-all-private-comms-in-msgstore", storeAllPrivate?.toString())
                leaf("store-all-group-comms-in-msgstore", storeAllGroup?.toString())
                leaf("store-specific-private-comms-in-msgstore", storeSpecificPrivate)
                leaf("store-specific-group-comms-in-msgstore", storeSpecificGroup)
            }
        }
    }

    private fun org.openmcx.client.body.XmlElement.uri(name: String, value: String?) {
        if (value != null) element(name) { attr("type", "Normal"); leaf("mcdataURI", value) }
    }

    companion object {
        const val NAMESPACE = "urn:3gpp:ns:mcdataInfo:1.0"
        const val CONTENT_TYPE = "application/vnd.3gpp.mcdata-info+xml"

        /**
         * The <mcdata-communication-state>, white space trimmed; TS 37.579-7 writes "terminate request" (tables
         * 6.1.14.3.3-11 and others), read as "terminate-request" (as the Linux client does).
         */
        fun communicationState(value: String?): String? =
            value?.trim()?.ifEmpty { null }?.let { if (it == "terminate request") "terminate-request" else it }

        fun parse(text: String): McdataInfo {
            val root = Xml.parse(text)
            val params = root.child("mcdata-Params") ?: root
            fun value(name: String) = params.child(name)?.let { it.child("mcdataURI") ?: it.child("mcdataString") ?: it.child("mcdataBoolean") ?: it }?.text()
            fun ext(name: String) = params.child("anyExt")?.descendants(name)?.firstOrNull()?.text()?.trim()
            fun flag(name: String) = ext(name)?.let { it == "true" || it == "1" }
            return McdataInfo(
                accessToken = value("mcdata-access-token"),
                requestType = params.childText("request-type"),
                requestUri = value("mcdata-request-uri"),
                callingUserId = value("mcdata-calling-user-id"),
                calledPartyId = value("mcdata-called-party-id"),
                callingGroupId = value("mcdata-calling-group-id"),
                clientId = value("mcdata-client-id"),
                alert = value("alert-ind")?.trim()?.let { it == "true" || it == "1" },
                originatedBy = value("originated-by"),
                alertReceived = flag("alert-ind-rcvd"),
                associatedGroupId = ext("associated-group-id"),
                emergencyAlertArea = flag("emergency-alert-area-ind"),
                groupGeoArea = flag("group-geo-area-ind"),
                usedPriority = params.descendants("used-priority").firstOrNull()?.text()?.toIntOrNull(),
                userRequestedPriority = params.descendants("user-requested-priority").firstOrNull()?.text()?.toIntOrNull(),
                controllerPsi = value("mcdata-controller-psi"),
                callToFunctionalAlias = flag("call-to-functional-alias-ind"),
                functionalAlias = ext("functional-alias-URI"),
                calledFunctionalAlias = ext("called-functional-alias-URI"),
                emergency = flag("emergency-ind"),
                imminentPeril = flag("imminentperil-ind"),
                preEstablishedSession = flag("pre-established-session-ind"),
                communicationState = communicationState(params.descendants("mcdata-communication-state").firstOrNull()?.text()),
                storeAllPrivate = flag("store-all-private-comms-in-msgstore"),
                storeAllGroup = flag("store-all-group-comms-in-msgstore"),
                storeSpecificPrivate = ext("store-specific-private-comms-in-msgstore"),
                storeSpecificGroup = ext("store-specific-group-comms-in-msgstore"),
                participantCriteria = ext("comn-participants-criteria"),
                adhocAlert = flag("adhoc-alert-ind"),
                adhocAlertReceived = flag("adhoc-alert-ind-rcvd"),
                adhocInformation = ext("adhoc-additional-information"),
                adhocAlertGroup = flag("adhoc-grp-emg-alert-grp-ind"),
                endToEndSecurity = flag("end-to-end-security"),
                preconfiguredGroup = (ext("preconfigured-group-id") ?: ext("preconfigured-group"))?.ifEmpty { null },
            )
        }
    }
}
