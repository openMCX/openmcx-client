//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class McpttInfoTest {
    @Test
    fun privateRequestMatchesTheContract() {
        assertEquals("<?xml version=\"1.0\" encoding=\"UTF-8\"?><mcpttinfo xmlns=\"urn:3gpp:ns:mcpttInfo:1.0\"><mcptt-Params>" +
            "<session-type>private</session-type><mcptt-client-id type=\"Normal\"><mcpttString>urn:uuid:1</mcpttString>" +
            "</mcptt-client-id></mcptt-Params></mcpttinfo>",
            McpttInfo(sessionType = "private", clientId = "urn:uuid:1").encode())
    }

    @Test
    fun parsesTheServersForm() {
        val info = McpttInfo.parse("<?xml version=\"1.0\"?><mcpttinfo xmlns=\"urn:3gpp:ns:mcpttInfo:1.0\"><mcptt-Params>" +
            "<session-type>adhoc</session-type><mcptt-request-uri type=\"Normal\"><mcpttURI>sip:alice.mcptt@mcx.test</mcpttURI>" +
            "</mcptt-request-uri><mcptt-calling-user-id type=\"Normal\"><mcpttURI>sip:alice.mcptt@mcx.test</mcpttURI>" +
            "</mcptt-calling-user-id><mcptt-calling-group-id type=\"Normal\"><mcpttURI>sip:adhoc-x@mcx.test</mcpttURI>" +
            "</mcptt-calling-group-id><floor-state>floor-idle</floor-state></mcptt-Params></mcpttinfo>")
        assertEquals("adhoc", info.sessionType)
        assertEquals("sip:adhoc-x@mcx.test", info.callingGroupId)
        assertEquals("floor-idle", info.extra["floor-state"])
    }

    @Test
    fun emergencyAndImminentPerilIndications() {
        val emergency = McpttInfo(sessionType = "prearranged", requestUri = "sip:operations@mcx.test", emergency = true, alert = false).encode()
        // §6.2.8.1.1: an emergency call states that it is not an alert, in schema order.
        assertTrue(emergency, "<emergency-ind type=\"Normal\"><mcpttBoolean>true</mcpttBoolean></emergency-ind>" +
            "<alert-ind type=\"Normal\"><mcpttBoolean>false</mcpttBoolean></alert-ind>" in emergency)
        val peril = McpttInfo(sessionType = "prearranged", imminentPeril = true).encode()
        assertTrue(peril, "<imminentperil-ind type=\"Normal\"><mcpttBoolean>true</mcpttBoolean></imminentperil-ind>" in peril)
        assertEquals(true, McpttInfo.parse(peril).imminentPeril)
        assertEquals(false, McpttInfo.parse(emergency).alert)
    }

    /** TS 24.379 annex F.1.3 ao), §17.2.2.1.1 10) d) iv): <adhoc-grp-emg-alert-grp-ind> in <anyExt>, read back. */
    @Test
    fun adhocEmergencyAlertGroupIndication() {
        val xml = McpttInfo(sessionType = "adhoc", requestUri = "sip:adhoc-alert-1@mcx.test", adhocEmergencyAlertGroup = true).encode()
        assertTrue(xml, "<anyExt><adhoc-grp-emg-alert-grp-ind>true</adhoc-grp-emg-alert-grp-ind>" in xml)
        val parsed = McpttInfo.parse(xml)
        assertEquals(true, parsed.adhocEmergencyAlertGroup)
        assertEquals("sip:adhoc-alert-1@mcx.test", parsed.requestUri)
        assertEquals(null, McpttInfo.parse(McpttInfo(sessionType = "adhoc").encode()).adhocEmergencyAlertGroup)
    }

    /** TS 24.379 §11.1.1.2.1.1 14B) a), annex F.1.3 af): <forwarding-sequence-number> in <anyExt>, read back. */
    @Test
    fun forwardingSequenceNumber() {
        val xml = McpttInfo(sessionType = "private", forwardingSequenceNumber = 0).encode()
        org.junit.Assert.assertTrue(xml, xml.contains("<anyExt><forwarding-sequence-number>0</forwarding-sequence-number></anyExt>"))
        org.junit.Assert.assertEquals(0, McpttInfo.parse(xml).forwardingSequenceNumber)
        org.junit.Assert.assertFalse(McpttInfo(sessionType = "prearranged").encode().contains("forwarding"))
    }

    /**
     * Annex F.1.2 mcpttIdListType: the forwarding lists round-trip, and the elements of their entries are not taken
     * for the request's own service elements (<forwarded-by-mcptt-id> of the request stays absent).
     */
    @Test
    fun forwardingListsRoundTrip() {
        val entry = ForwardingEntry("sip:carol@mcx.test", linkedMapOf("forwarding-sequence-number" to "2",
            "forwarded-by-mcptt-id" to "sip:carol@mcx.test", "forwarding-reason" to "manual-input"))
        val info = McpttInfo(sessionType = "private", service = mapOf("call-forwarding-ind" to "true"),
            forwardingLists = ForwardingLists(other = listOf(entry)))
        val back = McpttInfo.parse(info.encode())
        assertEquals(ForwardingLists(other = listOf(entry)), back.forwardingLists)
        assertEquals(mapOf("call-forwarding-ind" to "true"), back.service)
        assertEquals(null, McpttInfo.parse(McpttInfo(sessionType = "private").encode()).forwardingLists)
        // 14C) b): appending an immediate forwarding to a cached list.
        val more = ForwardingLists.appended(back.forwardingLists!!, mapOf("forwarding-reason" to "immediate",
            "forwarded-by-mcptt-id" to "sip:dave@mcx.test", "forwarding-target-id" to "sip:erin@mcx.test"), 3)
        assertEquals(1, more.other.size)
        assertEquals("3", more.immediate.single().fields["forwarding-sequence-number"])
    }
}
