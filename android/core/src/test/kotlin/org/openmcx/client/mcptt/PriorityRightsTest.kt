//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test
import org.openmcx.client.documents.ProfileEntry
import org.openmcx.client.documents.UserProfile
import org.openmcx.client.mcptt.PriorityRights.Request

/** TS 24.379 §6.2.8.1.8, §6.2.8.1.10, §6.2.8.3.1.1, §6.2.8.3.1.2: the user profile's authorisation of priority requests. */
class PriorityRightsTest {
    private val ops = "sip:operations@mcx.test"
    private val bob = "sip:bob.mcptt@mcx.test"

    private fun profile(rights: String, groupEntry: String = "<entry entry-info=\"UseCurrentlySelectedGroup\"><uri-entry/></entry>",
                        privateEntry: String = "") =
        UserProfile.parse("<mcptt-user-profile xmlns=\"urn:3gpp:mcptt:user-profile:1.0\" XUI-URI=\"sip:alice.mcptt@mcx.test\">" +
            "<Common index=\"0\"><PrivateCall><PrivateCallList/>$privateEntry</PrivateCall>" +
            "<MCPTT-group-call><MaxSimultaneousCallsN6>1</MaxSimultaneousCallsN6>" +
            "<EmergencyCall><MCPTTGroupInitiation>$groupEntry</MCPTTGroupInitiation></EmergencyCall>" +
            "<ImminentPerilCall><MCPTTGroupInitiation>$groupEntry</MCPTTGroupInitiation></ImminentPerilCall>" +
            "<EmergencyAlert><entry entry-info=\"UseCurrentlySelectedGroup\"><uri-entry/></entry></EmergencyAlert></MCPTT-group-call></Common>" +
            "<ruleset xmlns=\"urn:ietf:params:xml:ns:common-policy\"><rule id=\"rights\"><actions>$rights</actions></rule></ruleset>" +
            "</mcptt-user-profile>")

    private fun right(name: String, value: Boolean) = "<$name xmlns=\"urn:3gpp:mcptt:user-profile:1.0\">$value</$name>"

    @Test
    fun entriesFromTheUserProfile() {
        val p = profile("", "<entry entry-info=\"DedicatedGroup\"><uri-entry>$ops</uri-entry></entry>",
            "<EmergencyCall><MCPTTPrivateRecipient><entry entry-info=\"UsePreConfigured\"><uri-entry>$bob</uri-entry></entry>" +
                "<ProSeUserID-entry><User-Info-ID>000000000000</User-Info-ID></ProSeUserID-entry></MCPTTPrivateRecipient></EmergencyCall>")
        assertEquals(ProfileEntry("DedicatedGroup", listOf(ops)), p.emergencyGroupEntry)
        assertEquals(ProfileEntry("DedicatedGroup", listOf(ops)), p.imminentGroupEntry)
        assertEquals(ProfileEntry("UsePreConfigured", listOf(bob)), p.emergencyPrivateEntry)
        assertNull(profile("").emergencyPrivateEntry)
    }

    @Test
    fun unauthorisedUpgradesAndCancelAreRefused() {
        // Suite P.12.1: the three rights "false" (10.1.1.2.1.3 1)b), 2)b), 10.1.2.2.1.5 1)b)).
        val p = profile(right("allow-emergency-group-call", false) + right("allow-imminent-peril-call", false) +
            right("allow-cancel-imminent-peril", false))
        assertEquals("<allow-emergency-group-call>", PriorityRights.refusal(p, Request.EMERGENCY_GROUP, ops))
        assertEquals("<allow-imminent-peril-call>", PriorityRights.refusal(p, Request.IMMINENT_GROUP, ops))
        assertEquals("<allow-cancel-imminent-peril>", PriorityRights.refusal(p, Request.IMMINENT_CANCEL, ops))
    }

    /**
     * The real CMS's profile carries the MCData rights of the same names (TS 24.282, urn:3gpp:ns:mcdata:user-profile:1.0)
     * next to the MCPTT ones: an MCData <allow-emergency-group-call> true does not authorise an MCPTT upgrade (P.12.1 on
     * the real server).
     */
    @Test
    fun theMcdataRightOfTheSameNameDoesNotAuthorise() {
        fun mcdata(name: String) = "<$name xmlns=\"urn:3gpp:ns:mcdata:user-profile:1.0\">true</$name>"
        val p = profile(right("allow-emergency-group-call", false) + right("allow-imminent-peril-call", false) +
            right("allow-cancel-imminent-peril", false) + mcdata("allow-emergency-group-call") +
            mcdata("allow-imminent-peril-call") + mcdata("allow-cancel-imminent-peril"))
        assertEquals("<allow-emergency-group-call>", PriorityRights.refusal(p, Request.EMERGENCY_GROUP, ops))
        assertEquals("<allow-imminent-peril-call>", PriorityRights.refusal(p, Request.IMMINENT_GROUP, ops))
        assertEquals("<allow-cancel-imminent-peril>", PriorityRights.refusal(p, Request.IMMINENT_CANCEL, ops))
    }

    @Test
    fun theRightAndTheEntryAuthorise() {
        val rights = right("allow-emergency-group-call", true) + right("allow-imminent-peril-call", true) +
            right("allow-cancel-imminent-peril", true)
        // 6.2.8.1.8 1)b): "UseCurrentlySelectedGroup" authorises any group.
        val p = profile(rights)
        assertNull(PriorityRights.refusal(p, Request.EMERGENCY_GROUP, ops))
        assertNull(PriorityRights.refusal(p, Request.IMMINENT_GROUP, ops))
        assertNull(PriorityRights.refusal(p, Request.IMMINENT_CANCEL, ops))
        // 1)a): "DedicatedGroup" authorises only the group it names.
        val dedicated = profile(rights, "<entry entry-info=\"DedicatedGroup\"><uri-entry>$ops</uri-entry></entry>")
        assertNull(PriorityRights.refusal(dedicated, Request.EMERGENCY_GROUP, ops))
        assertNotNull(PriorityRights.refusal(dedicated, Request.EMERGENCY_GROUP, "sip:logistics@mcx.test"))
        assertNotNull(PriorityRights.refusal(dedicated, Request.IMMINENT_GROUP, "sip:logistics@mcx.test"))
        // "In all other cases": the right without an entry is unauthorised.
        assertNotNull(PriorityRights.refusal(profile(rights, ""), Request.EMERGENCY_GROUP, ops))
    }

    @Test
    fun privateEmergency() {
        val recipient = "<EmergencyCall><MCPTTPrivateRecipient><entry entry-info=\"LocallyDetermined\"><uri-entry/></entry>" +
            "</MCPTTPrivateRecipient></EmergencyCall>"
        val p = profile(right("allow-emergency-private-call", true), privateEntry = recipient)
        assertNull(PriorityRights.refusal(p, Request.EMERGENCY_PRIVATE, bob))
        assertEquals("<allow-cancel-private-emergency-call>", PriorityRights.refusal(p, Request.EMERGENCY_PRIVATE_CANCEL, bob))
        // 6.2.8.3.1.1: no <MCPTTPrivateRecipient> entry, unauthorised.
        assertNotNull(PriorityRights.refusal(profile(right("allow-emergency-private-call", true)), Request.EMERGENCY_PRIVATE, bob))
    }

    @Test
    fun noProfileLeavesItToTheServer() {
        Request.values().forEach { assertNull(PriorityRights.refusal(null, it, ops)) }
    }

    @Test
    fun theRequestOfAChange() {
        assertEquals(Request.EMERGENCY_GROUP, PriorityRights.ofChange(false, emergency = true, enabled = true))
        // §6.2.8.1.7: the emergency cancel of a group call is local policy.
        assertNull(PriorityRights.ofChange(false, emergency = true, enabled = false))
        assertEquals(Request.IMMINENT_GROUP, PriorityRights.ofChange(false, emergency = false, enabled = true))
        assertEquals(Request.IMMINENT_CANCEL, PriorityRights.ofChange(false, emergency = false, enabled = false))
        assertEquals(Request.EMERGENCY_PRIVATE, PriorityRights.ofChange(true, emergency = true, enabled = true))
        assertEquals(Request.EMERGENCY_PRIVATE_CANCEL, PriorityRights.ofChange(true, emergency = true, enabled = false))
    }
}
