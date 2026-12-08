//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.openmcx.client.body.Affiliation
import org.openmcx.client.body.McService
import org.openmcx.client.client.McxClient

/**
 * The remote change of a user's selected group (TS 24.379 §10.1.4 for MCPTT, TS 24.281 §9.2.4 for MCVideo): what the
 * two services have in common, the checks before a request and the change a request asks for.
 *
 * @param known the groups of the service this user may select, besides those affiliated to.
 * @param inCall whether a call in progress keeps the selected group from changing.
 */
internal class GroupSelection(private val client: McxClient, private val service: McService,
                              private val known: () -> Collection<String>, private val inCall: () -> Boolean) {
    /**
     * §10.1.4.2.1 (TS 24.281 §9.2.4.2.1) steps 1 and 1A, before the request: [target] must be in the user profile's
     * <RemoteGroupSelectionURIList> ([allowed]; null when the profile is not known), and the document of [group] must not
     * say <preconfigured-group-use-only>; it is read now when this client has none.
     */
    suspend fun check(allowed: List<String>?, target: String, group: String) {
        if (allowed != null && !PrivateServiceRules.selectionAuthorised(allowed, target))
            throw CallError("not authorised to change the selected group of $target")
        if ((client.groupDocuments[group] ?: runCatching { client.refreshGroupDocument(group) }.getOrNull())?.preconfiguredUseOnly == true)
            throw CallError("calls are not allowed on the preconfigured group $group")
    }

    /**
     * §10.1.4.2.2 (TS 24.281 §9.2.4.2.2) steps 1 and 2: whether [group] becomes the selected group: when [affiliate]
     * (<affiliation-required>), once this client is affiliated to it ([McxClient.affiliateForSelection]).
     */
    suspend fun change(group: String, affiliate: Boolean): Boolean {
        val affiliated = if (affiliate) client.affiliateForSelection(service, group) else true
        return affiliated && PrivateServiceRules.selectable(group, Affiliation.counts(client.affiliationsOf(service)[group]), known(), inCall())
    }
}
