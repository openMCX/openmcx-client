//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.openmcx.client.documents.ProfileEntry
import org.openmcx.client.documents.UserProfile

/**
 * The MCPTT client's authorisation of the user's priority call requests from the MCPTT user profile (TS 24.379 V19.7.0
 * §6.2.8, TS 24.484 §8.3.2), as the Linux client's `require_priority_right`. An unauthorised request is refused before
 * anything is sent: the user is told ("should indicate to the MCPTT user that they are not authorised") and the
 * procedure "shall skip the remaining steps" (§10.1.1.2.1.3 1)b), 2)b), §10.1.2.2.1.4, §10.1.2.2.1.5 1)b),
 * §11.1.1.2.1.5, §11.1.1.2.1.4). A profile not read leaves the decision to the server.
 */
object PriorityRights {
    enum class Request {
        /** §6.2.8.1.8: <allow-emergency-group-call> and <EmergencyCall>/<MCPTTGroupInitiation>. */
        EMERGENCY_GROUP,
        /** §6.2.8.1.8: <allow-imminent-peril-call> and <ImminentPerilCall>/<MCPTTGroupInitiation>. */
        IMMINENT_GROUP,
        /** §6.2.8.1.10: <allow-cancel-imminent-peril>. */
        IMMINENT_CANCEL,
        /** §6.2.8.3.1.1: <allow-emergency-private-call> and <PrivateCall>/<EmergencyCall>/<MCPTTPrivateRecipient>. */
        EMERGENCY_PRIVATE,
        /** §6.2.8.3.1.2: <allow-cancel-private-emergency-call>. */
        EMERGENCY_PRIVATE_CANCEL,
    }

    /**
     * Null when [profile] authorises [request] on [target] (the group, or the called user), else what is missing.
     * An entry authorises the target when its "entry-info" is the locally decided value ("UseCurrentlySelectedGroup",
     * "LocallyDetermined") or the dedicated one ("DedicatedGroup", "UsePreConfigured") with the target's <uri-entry>.
     */
    fun refusal(profile: UserProfile?, request: Request, target: String?): String? {
        profile ?: return null
        fun right(name: String) = if (profile.allowsMcptt(name)) null else "<$name>"
        fun entry(entry: ProfileEntry?, dedicated: String, local: String, what: String) =
            if (entry != null && (entry.entryInfo == local || (entry.entryInfo == dedicated && target != null && target in entry.uris))) null
            else what
        return when (request) {
            Request.EMERGENCY_GROUP -> right("allow-emergency-group-call")
                ?: entry(profile.emergencyGroupEntry, "DedicatedGroup", "UseCurrentlySelectedGroup", "<EmergencyCall> <MCPTTGroupInitiation>")
            Request.IMMINENT_GROUP -> right("allow-imminent-peril-call")
                ?: entry(profile.imminentGroupEntry, "DedicatedGroup", "UseCurrentlySelectedGroup", "<ImminentPerilCall> <MCPTTGroupInitiation>")
            Request.IMMINENT_CANCEL -> right("allow-cancel-imminent-peril")
            Request.EMERGENCY_PRIVATE -> right("allow-emergency-private-call")
                ?: entry(profile.emergencyPrivateEntry, "UsePreConfigured", "LocallyDetermined", "<EmergencyCall> <MCPTTPrivateRecipient>")
            Request.EMERGENCY_PRIVATE_CANCEL -> right("allow-cancel-private-emergency-call")
        }
    }

    /**
     * The request of a priority change in a call ([McpttService.setPriority]): [emergency] or imminent peril,
     * [enabled] (the upgrade) or not (the cancel); null for the emergency cancel of a group call, whose authorisation
     * is local policy (§6.2.8.1.7, §10.1.1.2.1.4 1), §10.1.2.2.1.3 1)).
     */
    fun ofChange(privateCall: Boolean, emergency: Boolean, enabled: Boolean): Request? = when {
        privateCall -> if (enabled) Request.EMERGENCY_PRIVATE else Request.EMERGENCY_PRIVATE_CANCEL
        emergency && enabled -> Request.EMERGENCY_GROUP
        emergency -> null
        enabled -> Request.IMMINENT_GROUP
        else -> Request.IMMINENT_CANCEL
    }
}
