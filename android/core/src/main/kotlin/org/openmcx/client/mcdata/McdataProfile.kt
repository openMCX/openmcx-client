//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import org.openmcx.client.body.Xml
import org.openmcx.client.body.children
import org.openmcx.client.body.text
import org.w3c.dom.Element

/**
 * What the MCData client takes from its MCData user profile (TS 24.484 §10.3, namespace of §10.3.2.4), read from the CMS
 * at the login:
 * - [actions]: the granted rights, the boolean elements "true" of the <cp:ruleset> actions (§10.3.2.1 item 11, directly
 *   or in their <anyExt>; an absent one is not granted), and [targets], the <entry> of the priority requests' target
 *   elements: what TS 24.282 §6.2.8.1.6, §6.2.8.1.8, §6.2.8.3.1 and §11.1 1) authorise a request by ([McdataAuthorisation]);
 * - [contentServer]: <OnNetwork>/<anyExt>/<MCDataContentServerURI>, the absolute URI of the media storage function (TS
 *   24.282 §10.2.2.1).
 */
data class McdataProfile(
    val userId: String? = null,
    val actions: Set<String> = emptySet(),
    val targets: Map<String, Target> = emptyMap(),
    val contentServer: String? = null,
) {
    /** TS 24.484 §10.3.2.3 EntryType: the "entry-info" of an <entry> and its <uri-entry> (null when empty). */
    data class Target(val entryInfo: String, val uri: String?)

    fun allows(action: String) = action in actions

    companion object {
        const val NS = "urn:3gpp:ns:mcdata:user-profile:1.0"
        private const val COMMON_POLICY_NS = "urn:ietf:params:xml:ns:common-policy"

        const val EMERGENCY_GROUP = "EmergencyCall/MCDataGroupInitiation"
        const val IMMINENT_GROUP = "ImminentPerilCall/MCDataGroupInitiation"
        const val EMERGENCY_PRIVATE = "EmergencyCall/MCDataPrivateRecipient"
        const val GROUP_ALERT = "GroupEmergencyAlert"
        const val PRIVATE_ALERT = "One-To-One-EmergencyAlert"

        private fun Element.kids(name: String) = children(name).filter { it.namespaceURI == NS }
        /** The children [name], directly or in an <anyExt>. */
        private fun List<Element>.kids(name: String) = flatMap { e -> e.kids(name) + e.kids("anyExt").flatMap { it.kids(name) } }
        private fun List<Element>.target() = kids("entry").firstOrNull()?.let { e ->
            Target(e.getAttribute("entry-info").trim(), e.kids("uri-entry").firstOrNull()?.text()?.trim()?.takeIf { it.isNotEmpty() })
        }

        fun parse(text: String): McdataProfile {
            val root = Xml.parse(text)
            if (root.localName != "mcdata-user-profile" || root.namespaceURI != NS) throw McdataCodecError("not an MCData user profile")
            val common = root.kids("Common")
            val onNetwork = root.kids("OnNetwork")
            val actions = root.children("ruleset").filter { it.namespaceURI == COMMON_POLICY_NS }
                .flatMap { it.children("rule") }.flatMap { it.children("actions") }
            val granted = (actions + actions.flatMap { it.kids("anyExt") }).flatMap { it.children() }
                .filter { it.namespaceURI == NS && it.text().trim() in setOf("true", "1") }.map { it.localName }.toSet()
            // §10.3.2.1 item 11 b) xx) H): <MCData-group-call> in the actions' <anyExt>.
            val groupCall = actions.kids("MCData-group-call")
            val emergency = groupCall.kids("EmergencyCall")
            // TS 24.282 §6.2.8.3.1.1 1)a), b): the <MCDataPrivateRecipient> of the <EmergencyCall> contained within
            // <One-to-One-Communication> (TS 24.484 §10.3.2.1 item 8 j ii: in its <anyExt>; §10.3.2.7). The one of the
            // <EmergencyCall> of <MCData-group-call>, which the schema's EmergencyCallType requires there, has no meaning
            // (§10.3.2.7) and is not read: a profile without the former authorises no emergency private communication.
            val recipient = common.kids("One-to-One-Communication").kids("EmergencyCall").kids("MCDataPrivateRecipient").target()
            val targets = listOfNotNull(
                emergency.kids("MCDataGroupInitiation").target()?.let { EMERGENCY_GROUP to it },
                groupCall.kids("ImminentPerilCall").kids("MCDataGroupInitiation").target()?.let { IMMINENT_GROUP to it },
                recipient?.let { EMERGENCY_PRIVATE to it },
                common.kids("GroupEmergencyAlert").target()?.let { GROUP_ALERT to it },
                onNetwork.kids("One-To-One-EmergencyAlert").target()?.let { PRIVATE_ALERT to it }).toMap()
            return McdataProfile(
                userId = common.kids("MCDataUserID").kids("uri-entry").firstOrNull()?.text()?.trim()
                    ?: root.getAttribute("XUI-URI").takeIf { it.isNotEmpty() },
                actions = granted, targets = targets,
                contentServer = onNetwork.kids("MCDataContentServerURI").firstOrNull()?.text()?.trim()?.takeIf { it.isNotEmpty() })
        }
    }
}

/**
 * The client's own authorisation of the user's requests by the MCData user profile: each function returns why the request
 * is unauthorised (the element that refuses it), or null when it is authorised. Without a profile (null: not read, or not
 * served) the decision is the server's, as the Linux client; in a profile that was read, "in all other cases" a request
 * is unauthorised, so an absent right or entry refuses it.
 */
object McdataAuthorisation {
    private fun right(p: McdataProfile, name: String): String? = if (p.allows(name)) null else name

    private fun entry(p: McdataProfile, name: String, target: String?, dedicated: String, free: String): String? {
        val e = p.targets[name]
        val ok = e != null && (e.entryInfo == free || (e.entryInfo == dedicated && e.uri != null && e.uri == target))
        return if (ok) null else "$name ${e?.let { "${it.entryInfo} ${it.uri ?: ""}".trim() } ?: "absent"}"
    }

    /** TS 24.282 §6.2.8.1.8: an [emergency], else imminent peril, group communication on [group]. */
    fun groupCommunication(p: McdataProfile?, emergency: Boolean, group: String): String? = if (p == null) null else
        right(p, if (emergency) "allow-emergency-group-call" else "allow-imminent-peril-call")
            ?: entry(p, if (emergency) McdataProfile.EMERGENCY_GROUP else McdataProfile.IMMINENT_GROUP, group, "DedicatedGroup", "UseCurrentlySelectedGroup")

    /** TS 24.282 §6.2.8.1.10: the cancellation of a group's imminent peril state. */
    fun imminentPerilCancel(p: McdataProfile?): String? = p?.let { right(it, "allow-cancel-imminent-peril") }

    /**
     * TS 24.282 §6.2.8.1.6 1): an emergency alert on [group], whose document is [rules] (null: not readable, its conditions
     * then left to the server): the right, not <preconfigured-group-use-only>, and the <GroupEmergencyAlert> entry, with
     * "UseCurrentlySelectedGroup" the group document's <mcdata-allow-emergency-alert> for one of [identities].
     */
    fun groupAlert(p: McdataProfile?, group: String, rules: McdataGroupRules?, identities: Collection<String>): String? {
        if (rules?.preconfiguredUseOnly == true) return "preconfigured-group-use-only"
        if (p == null) return null
        right(p, "allow-activate-emergency-alert")?.let { return it }
        entry(p, McdataProfile.GROUP_ALERT, group, "DedicatedGroup", "UseCurrentlySelectedGroup")?.let { return it }
        val selected = p.targets[McdataProfile.GROUP_ALERT]?.entryInfo == "UseCurrentlySelectedGroup"
        return if (selected && rules != null && !rules.allows("mcdata-allow-emergency-alert", identities)) "mcdata-allow-emergency-alert" else null
    }

    /** TS 24.282 §6.2.8.1.6 2), §6.2.8.3.1.3: an alert's cancellation; [anyUser]: another user's, by MESSAGE (§16.2.1.2). */
    fun alertCancel(p: McdataProfile?, anyUser: Boolean = false): String? =
        p?.let { right(it, if (anyUser) "allow-cancel-emergency-alert-any-user" else "allow-cancel-emergency-alert") }

    /** TS 24.282 §6.2.8.1.19: an ad hoc group emergency alert, or the [cancel]lation of one (this user's or another's). */
    fun adhocAlert(p: McdataProfile?, cancel: Boolean): String? =
        p?.let { right(it, if (cancel) "allow-cancel-adhoc-group-emergency-alert" else "allow-activate-adhoc-group-emergency-alert") }

    /** TS 24.282 §6.2.8.3.1.1: an emergency one-to-one communication with [target]. */
    fun privateCommunication(p: McdataProfile?, target: String?): String? = if (p == null) null else
        right(p, "allow-emergency-private-call") ?: entry(p, McdataProfile.EMERGENCY_PRIVATE, target, "UsePreConfigured", "LocallyDetermined")

    /** TS 24.282 §6.2.8.3.1.2: its cancellation. */
    fun privateCancel(p: McdataProfile?): String? = p?.let { right(it, "allow-cancel-private-emergency-call") }

    /** TS 24.282 §6.2.8.3.1.3: an emergency alert to the user [target]. */
    fun privateAlert(p: McdataProfile?, target: String?): String? = if (p == null) null else
        right(p, "allow-activate-emergency-alert") ?: entry(p, McdataProfile.PRIVATE_ALERT, target, "UsePreConfigured", "LocallyDetermined")

    /** TS 24.282 §11.1 1): a one-to-one SDS or FD. */
    fun transmit(p: McdataProfile?): String? = p?.let { right(it, "allow-transmit-data") }
}
