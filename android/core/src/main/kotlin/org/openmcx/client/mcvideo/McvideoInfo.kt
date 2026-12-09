//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import org.openmcx.client.body.Xml
import org.openmcx.client.body.XmlElement
import org.openmcx.client.body.child
import org.openmcx.client.body.childText
import org.openmcx.client.body.descendants
import org.openmcx.client.body.text

/**
 * The mcvideo-info document (TS 24.281 Annex F.1), namespace `urn:3gpp:ns:mcvideoInfo:1.0`:
 * the mcptt-info shape with the `mcvideo` prefix. Elements are written in schema order.
 */
data class McvideoInfo(
    val accessToken: String? = null,
    val sessionType: String? = null,
    val requestUri: String? = null,
    val callingUserId: String? = null,
    val calledPartyId: String? = null,
    val callingGroupId: String? = null,
    val clientId: String? = null,
    /** §6.2.8: the emergency, alert and imminent peril indications (absent: not stated). */
    val emergency: Boolean? = null,
    val alert: Boolean? = null,
    val imminentPeril: Boolean? = null,
    /** <alert-ind-rcvd>: the server's receipt of an emergency alert or of its cancellation (§11.2.1.2). */
    val alertReceived: Boolean? = null,
    /** Whose alert an authorised user cancels (§11.2.1.2). */
    val originatedBy: String? = null,
    /** The recording to pull from the server (§12.2.2.4). */
    val videoPullUrl: String? = null,
    /** Where the server saved a push to it (§13.2.3.2.3), in `<anyExt>`. */
    val videoPushUrl: String? = null,
    /** An ambient viewing call's type, `remote-init` or `local-init` (§15.2.1.1 step 8), in `<anyExt>`. */
    val ambientViewingType: String? = null,
    /** Why the server released the call (§15.4.3), in `<anyExt>` of a BYE. */
    val releaseReason: String? = null,
    /** In `<anyExt>`: the ad hoc group emergency alert (TS 24.379 §12.1A as TS 24.281 uses it), its receipt and criteria. */
    val participantCriteria: String? = null,
    val adhocAlert: Boolean? = null,
    val adhocAlertReceived: Boolean? = null,
    /** In `<anyExt>`: an emergency ad hoc group call (TS 24.281 §6.2.8.1.19 step 2, §22.2.2.2.1 step 4). */
    val adhocEmergency: Boolean? = null,
    /**
     * In `<anyExt>` (TS 24.281 Annex F.1.2), functional aliases (§20): the alias presented by the caller, the alias
     * called, the call to an alias, and the <req-type> of the alias status subscription (§20.2.1.3 step 2).
     */
    val functionalAlias: String? = null,
    val calledFunctionalAlias: String? = null,
    val callToFunctionalAlias: Boolean? = null,
    val reqType: String? = null,
    /**
     * In `<anyExt>` (annex F.1.3): <end-to-end-security> "true", the request for an end-to-end protected ad hoc group
     * call (§22.2.2.1.1 step 10 d) iii)), and <preconfigured-group-id>, the preconfigured group whose security related
     * information (its GMK) keys it (§22.2.2.1.1 2xx step 3, §22.2.2.1.2 step 8).
     */
    val endToEndSecurity: Boolean? = null,
    val preconfiguredGroupId: String? = null,
    /**
     * The server's area notices (TS 24.281 §11.2.1.4, §11.2.1.5): <emergency-alert-area-ind> and <group-geo-area-ind>
     * in `<anyExt>`, and the group a group geographic area belongs to in <associated-group-id>.
     */
    val emergencyAlertArea: Boolean? = null,
    val groupGeoArea: Boolean? = null,
    val associatedGroupId: String? = null,
    /**
     * In `<anyExt>`: the <request-type> or <response-type> of a MESSAGE (annex F.1.2): the binding of a functional alias
     * with groups (§20.4.2.1.2 3)), with <binding-ind> and the alias bound or unbound; the remote change of the selected
     * group (§9.2.4.2), with <affiliation-required> in the request and <selected-group-change-outcome> in the response.
     */
    val requestType: String? = null,
    val responseType: String? = null,
    val binding: Boolean? = null,
    val bindingAlias: String? = null,
    val unbindingAlias: String? = null,
    val affiliationRequired: Boolean? = null,
    val groupChangeOutcome: String? = null,
    /**
     * In `<anyExt>`: the <resp-type> of the server's response MESSAGE to this user's participant criteria modification
     * of an ad hoc group emergency alert (TS 24.281 §12.1A.1.5), "ad-hoc-emergency-alert-participant-criteria-modification".
     */
    val respType: String? = null,
    /**
     * In `<anyExt>` (§6.2.0.1, §6.3.3.1.25): the notification of an ad hoc group call redirection (§22.2.7.1):
     * <forwarding-reason> "migrated", the migrating user's <partner-mcvideo-id> and <primary-mcvideo-id>.
     */
    val forwardingReason: String? = null,
    val partnerId: String? = null,
    val primaryId: String? = null,
) {
    fun encode(): String = Xml.document("mcvideoinfo", NAMESPACE) {
        element("mcvideo-Params") {
            wrapped("mcvideo-access-token", accessToken, "mcvideoString")
            leaf("session-type", sessionType)
            wrapped("mcvideo-request-uri", requestUri, "mcvideoURI")
            wrapped("mcvideo-calling-user-id", callingUserId, "mcvideoURI")
            wrapped("mcvideo-called-party-id", calledPartyId, "mcvideoURI")
            wrapped("mcvideo-calling-group-id", callingGroupId, "mcvideoURI")
            wrapped("emergency-ind", emergency?.toString(), "mcvideoBoolean")
            wrapped("alert-ind", alert?.toString(), "mcvideoBoolean")
            wrapped("imminentperil-ind", imminentPeril?.toString(), "mcvideoBoolean")
            // Annex F.1.2 types <associated-group-id> xs:string: the group identity is its text.
            leaf("associated-group-id", associatedGroupId)
            wrapped("originated-by", originatedBy, "mcvideoURI")
            wrapped("mcvideo-client-id", clientId, "mcvideoString")
            wrapped("alert-ind-rcvd", alertReceived?.toString(), "mcvideoBoolean")
            wrapped("video-pull-url", videoPullUrl, "mcvideoURI")
            if (emergencyAlertArea != null || groupGeoArea != null || ambientViewingType != null || participantCriteria != null || adhocAlert != null || adhocAlertReceived != null || adhocEmergency != null ||
                functionalAlias != null || calledFunctionalAlias != null || callToFunctionalAlias != null || reqType != null ||
                endToEndSecurity != null || preconfiguredGroupId != null || requestType != null || responseType != null || releaseReason != null ||
                binding != null || bindingAlias != null || unbindingAlias != null || affiliationRequired != null || groupChangeOutcome != null ||
                respType != null || forwardingReason != null || partnerId != null || primaryId != null) element("anyExt") {
                leaf("ambient-viewing-type", ambientViewingType)
                leaf("call-participants-criteria", participantCriteria)
                leaf("adhoc-emergency-ind", adhocEmergency?.toString())
                leaf("adhoc-alert-ind", adhocAlert?.toString())
                leaf("adhoc-alert-ind-rcvd", adhocAlertReceived?.toString())
                wrapped("functional-alias-URI", functionalAlias, "mcvideoURI")
                wrapped("called-functional-alias-URI", calledFunctionalAlias, "mcvideoURI")
                leaf("call-to-functional-alias-ind", callToFunctionalAlias?.toString())
                // TS 24.281 annex F.1.2 (as TS 24.379 F.1.2, F.1.3 2) a), c)): <req-type> is of contentType, its value in
                // <mcvideoString>. The reader takes either form (the element's text).
                wrapped("req-type", reqType, "mcvideoString")
                leaf("end-to-end-security", endToEndSecurity?.toString())
                // Annex F.1.2: of xs:anyURI, its value the element's text.
                leaf("preconfigured-group-id", preconfiguredGroupId)
                leaf("emergency-alert-area-ind", emergencyAlertArea?.toString())
                leaf("group-geo-area-ind", groupGeoArea?.toString())
                leaf("release-reason", releaseReason)
                leaf("request-type", requestType)
                leaf("response-type", responseType)
                leaf("selected-group-change-outcome", groupChangeOutcome)
                leaf("affiliation-required", affiliationRequired?.toString())
                leaf("binding-ind", binding?.toString())
                leaf("binding-fa-uri", bindingAlias)
                leaf("unbinding-fa-uri", unbindingAlias)
                wrapped("resp-type", respType, "mcvideoString")
                wrapped("partner-mcvideo-id", partnerId, "mcvideoURI")
                wrapped("primary-mcvideo-id", primaryId, "mcvideoURI")
                leaf("forwarding-reason", forwardingReason)
            }
        }
    }

    private fun XmlElement.wrapped(name: String, value: String?, wrapper: String) {
        if (value != null) element(name) { attr("type", "Normal"); leaf(wrapper, value) }
    }

    companion object {
        const val NAMESPACE = "urn:3gpp:ns:mcvideoInfo:1.0"
        const val CONTENT_TYPE = "application/vnd.3gpp.mcvideo-info+xml"

        fun parse(text: String): McvideoInfo {
            val root = Xml.parse(text)
            val params = root.child("mcvideo-Params") ?: root
            fun ext(name: String) = params.descendants(name).firstOrNull()?.text()?.trim()?.ifEmpty { null }
            fun flag(name: String) = ext(name)?.let { it == "true" || it == "1" }
            fun value(name: String) = params.child(name)?.let { it.child("mcvideoURI") ?: it.child("mcvideoString") ?: it.child("mcvideoBoolean") ?: it }?.text()
            return McvideoInfo(
                accessToken = value("mcvideo-access-token"),
                sessionType = params.childText("session-type"),
                requestUri = value("mcvideo-request-uri"),
                callingUserId = value("mcvideo-calling-user-id"),
                calledPartyId = value("mcvideo-called-party-id"),
                callingGroupId = value("mcvideo-calling-group-id"),
                clientId = value("mcvideo-client-id"),
                emergency = value("emergency-ind")?.toBooleanStrictOrNull(),
                alert = value("alert-ind")?.toBooleanStrictOrNull(),
                imminentPeril = value("imminentperil-ind")?.toBooleanStrictOrNull(),
                originatedBy = value("originated-by"),
                alertReceived = value("alert-ind-rcvd")?.trim()?.toBooleanStrictOrNull(),
                videoPullUrl = value("video-pull-url"),
                videoPushUrl = params.descendants("video-push-url").firstOrNull()?.text(),
                ambientViewingType = params.descendants("ambient-viewing-type").firstOrNull()?.text(),
                releaseReason = params.descendants("release-reason").firstOrNull()?.text(),
                participantCriteria = params.descendants("call-participants-criteria").firstOrNull()?.text(),
                adhocAlert = params.descendants("adhoc-alert-ind").firstOrNull()?.text()?.trim()?.let { it == "true" || it == "1" },
                adhocEmergency = params.descendants("adhoc-emergency-ind").firstOrNull()?.text()?.trim()?.let { it == "true" || it == "1" },
                adhocAlertReceived = params.descendants("adhoc-alert-ind-rcvd").firstOrNull()?.text()?.trim()?.let { it == "true" || it == "1" },
                functionalAlias = params.descendants("functional-alias-URI").firstOrNull()?.text(),
                calledFunctionalAlias = params.descendants("called-functional-alias-URI").firstOrNull()?.text(),
                callToFunctionalAlias = params.descendants("call-to-functional-alias-ind").firstOrNull()?.text()?.trim()?.let { it == "true" || it == "1" },
                reqType = params.descendants("req-type").firstOrNull()?.text(),
                endToEndSecurity = params.descendants("end-to-end-security").firstOrNull()?.text()?.trim()?.let { it == "true" || it == "1" },
                preconfiguredGroupId = params.descendants("preconfigured-group-id").firstOrNull()
                    ?.let { it.child("mcvideoURI") ?: it }?.text()?.trim()?.ifEmpty { null },
                emergencyAlertArea = params.descendants("emergency-alert-area-ind").firstOrNull()?.text()?.trim()?.let { it == "true" || it == "1" },
                groupGeoArea = params.descendants("group-geo-area-ind").firstOrNull()?.text()?.trim()?.let { it == "true" || it == "1" },
                // In <mcvideo-Params> (annex F.1), or in <anyExt> (§9.2.1.2.1.1 step 14 d) i)).
                associatedGroupId = (value("associated-group-id") ?: params.descendants("associated-group-id").firstOrNull()
                    ?.let { it.child("mcvideoURI") ?: it }?.text())?.trim()?.ifEmpty { null },
                requestType = ext("request-type"), responseType = ext("response-type"),
                binding = flag("binding-ind"), bindingAlias = ext("binding-fa-uri"), unbindingAlias = ext("unbinding-fa-uri"),
                affiliationRequired = flag("affiliation-required"), groupChangeOutcome = ext("selected-group-change-outcome"),
                respType = ext("resp-type"), forwardingReason = ext("forwarding-reason"),
                partnerId = ext("partner-mcvideo-id"), primaryId = ext("primary-mcvideo-id"),
            )
        }
    }
}
