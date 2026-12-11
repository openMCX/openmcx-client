//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test

/** The MCData user profile (TS 24.484 §10.3) and what it authorises (TS 24.282 §6.2.8.1.6 to §6.2.8.3.1, §11.1 1)). */
class McdataProfileTest {
    private val group = "sip:operations@mcx.test"
    private val other = "sip:other@mcx.test"
    private val alice = "sip:alice.mcdata@mcx.test"
    private val bob = "sip:bob.mcdata@mcx.test"

    private fun profile(actions: String, ext: String = "", common: String = "", onNetwork: String = "") = McdataProfile.parse(
        "<mcdata-user-profile xmlns=\"urn:3gpp:ns:mcdata:user-profile:1.0\" xmlns:cp=\"urn:ietf:params:xml:ns:common-policy\" " +
            "XUI-URI=\"$alice\" user-profile-index=\"1\"><Common index=\"0\"><MCDataUserID><uri-entry>$alice</uri-entry></MCDataUserID>$common</Common>" +
            "<OnNetwork index=\"0\">$onNetwork</OnNetwork><cp:ruleset><cp:rule id=\"r\"><cp:actions>" +
            actions.split(' ').filter { it.isNotEmpty() }.joinToString("") { "<$it>true</$it>" } + "<anyExt>$ext</anyExt></cp:actions></cp:rule></cp:ruleset></mcdata-user-profile>")

    private fun entry(info: String, uri: String = "") = "<entry entry-info=\"$info\"><uri-entry>$uri</uri-entry></entry>"

    @Test fun theElementsRead() {
        val p = profile("allow-transmit-data", "<allow-emergency-group-call>true</allow-emergency-group-call><allow-imminent-peril-call>false</allow-imminent-peril-call>",
            onNetwork = "<anyExt><MCDataContentServerURI>https://content:8443</MCDataContentServerURI></anyExt>")
        assertEquals(alice, p.userId)
        assertEquals(setOf("allow-transmit-data", "allow-emergency-group-call"), p.actions)
        assertEquals("https://content:8443", p.contentServer)
        assertNull(McdataAuthorisation.transmit(p))
        assertNotNull(McdataAuthorisation.transmit(profile("")))
    }

    @Test fun aPriorityGroupCommunicationNeedsItsRightAndItsEntry() {
        // TS 24.282 §6.2.8.1.8.
        fun call(e: String) = "<allow-emergency-group-call>true</allow-emergency-group-call>" +
            "<MCData-group-call><EmergencyCall><MCDataGroupInitiation>$e</MCDataGroupInitiation></EmergencyCall></MCData-group-call>"
        assertNull(McdataAuthorisation.groupCommunication(profile("", call(entry("UseCurrentlySelectedGroup"))), true, group))
        assertNull(McdataAuthorisation.groupCommunication(profile("", call(entry("DedicatedGroup", group))), true, group))
        assertNotNull(McdataAuthorisation.groupCommunication(profile("", call(entry("DedicatedGroup", other))), true, group))
        // The right alone, the entry alone, the emergency's for an imminent peril: "in all other cases" unauthorised.
        assertNotNull(McdataAuthorisation.groupCommunication(profile("allow-emergency-group-call"), true, group))
        assertNotNull(McdataAuthorisation.groupCommunication(profile("", call(entry("UseCurrentlySelectedGroup"))), false, group))
        // A profile not read: the server decides.
        assertNull(McdataAuthorisation.groupCommunication(null, true, group))
    }

    @Test fun aGroupAlertNeedsItsRightItsEntryAndTheGroupDocument() {
        // TS 24.282 §6.2.8.1.6.
        val selected = profile("allow-activate-emergency-alert", common = "<GroupEmergencyAlert>${entry("UseCurrentlySelectedGroup")}</GroupEmergencyAlert>")
        val allows = McdataGroupRules(rules = listOf(McdataGroupRules.Rule(null, false, false, setOf("mcdata-allow-emergency-alert"))))
        assertNull(McdataAuthorisation.groupAlert(selected, group, allows, listOf(alice)))
        assertNotNull(McdataAuthorisation.groupAlert(selected, group, McdataGroupRules(), listOf(alice)))
        assertNotNull(McdataAuthorisation.groupAlert(selected, group, McdataGroupRules(preconfiguredUseOnly = true), listOf(alice)))
        val dedicated = profile("allow-activate-emergency-alert", common = "<GroupEmergencyAlert>${entry("DedicatedGroup", group)}</GroupEmergencyAlert>")
        assertNull(McdataAuthorisation.groupAlert(dedicated, group, McdataGroupRules(), listOf(alice)))
        assertNotNull(McdataAuthorisation.groupAlert(dedicated, other, allows, listOf(alice)))
        // Cancelling: the user's own, another user's (§16.2.1.2).
        assertNull(McdataAuthorisation.alertCancel(profile("allow-cancel-emergency-alert")))
        assertNotNull(McdataAuthorisation.alertCancel(profile("allow-cancel-emergency-alert"), anyUser = true))
    }

    @Test fun aOneToOneEmergencyAndItsAlert() {
        // TS 24.282 §6.2.8.3.1.1, §6.2.8.3.1.3.
        fun one(e: String) = "<One-to-One-Communication><anyExt><EmergencyCall><MCDataPrivateRecipient>$e</MCDataPrivateRecipient></EmergencyCall></anyExt></One-to-One-Communication>"
        val right = "allow-emergency-private-call"
        assertNull(McdataAuthorisation.privateCommunication(profile(right, common = one(entry("LocallyDetermined"))), bob))
        assertNull(McdataAuthorisation.privateCommunication(profile(right, common = one(entry("UsePreConfigured", bob))), bob))
        assertNotNull(McdataAuthorisation.privateCommunication(profile(right, common = one(entry("UsePreConfigured", alice))), bob))
        assertNotNull(McdataAuthorisation.privateCommunication(profile("", common = one(entry("LocallyDetermined"))), bob))
        // The <MCDataPrivateRecipient> of the <EmergencyCall> of <MCData-group-call> is not the one §6.2.8.3.1.1 reads:
        // alone it authorises nothing, and the one of <One-to-One-Communication> decides over it.
        val groupCall = { e: String -> "<MCData-group-call><EmergencyCall><MCDataPrivateRecipient>$e</MCDataPrivateRecipient></EmergencyCall></MCData-group-call>" }
        assertNotNull(McdataAuthorisation.privateCommunication(profile(right, groupCall(entry("LocallyDetermined"))), bob))
        assertNotNull(McdataAuthorisation.privateCommunication(profile(right, groupCall(entry("LocallyDetermined")),
            common = one(entry("UsePreConfigured", alice))), bob))
        assertNull(McdataAuthorisation.privateCommunication(profile(right, groupCall(entry("UsePreConfigured", alice)),
            common = one(entry("UsePreConfigured", bob))), bob))
        // "UsePreConfigured" without a <uri-entry> value (the CMS's "no recipient"): no target.
        assertNotNull(McdataAuthorisation.privateCommunication(profile(right, common = one(entry("UsePreConfigured"))), bob))
        val alert = "<One-To-One-EmergencyAlert>${entry("UsePreConfigured", bob)}</One-To-One-EmergencyAlert>"
        assertNull(McdataAuthorisation.privateAlert(profile("allow-activate-emergency-alert", onNetwork = alert), bob))
        assertNotNull(McdataAuthorisation.privateAlert(profile("allow-activate-emergency-alert", onNetwork = alert), alice))
        assertNotNull(McdataAuthorisation.privateCancel(profile("")))
    }
}
