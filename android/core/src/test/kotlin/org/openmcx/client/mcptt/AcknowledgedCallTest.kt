//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** TS 24.379 §6.3.3.3 and annex F.1.3 n): what the originator of an acknowledged group call receives. */
class AcknowledgedCallTest {
    private val bob = "sip:bob.mcptt@mcx.test"
    private val carol = "sip:carol.mcptt@mcx.test"

    /** Annex F.1.3 n): one <non-acknowledged-user> per MCPTT ID in <anyExt>, as the controlling function writes it. */
    @Test
    fun nonAcknowledgedUsersParsedAndEncoded() {
        val server = "<?xml version=\"1.0\"?><mcpttinfo xmlns=\"urn:3gpp:ns:mcpttInfo:1.0\"><mcptt-Params>" +
            "<mcptt-request-uri type=\"Normal\"><mcpttURI>sip:alice.mcptt@mcx.test</mcpttURI></mcptt-request-uri><anyExt>" +
            "<non-acknowledged-user type=\"Normal\"><mcpttURI>$bob</mcpttURI></non-acknowledged-user>" +
            "<non-acknowledged-user type=\"Normal\"><mcpttURI>$carol</mcpttURI></non-acknowledged-user></anyExt></mcptt-Params></mcpttinfo>"
        assertEquals(listOf(bob, carol), McpttInfo.parse(server).nonAcknowledgedUsers)
        val encoded = McpttInfo(nonAcknowledgedUsers = listOf(bob)).encode()
        assertTrue(encoded, "<anyExt><non-acknowledged-user type=\"Normal\"><mcpttURI>$bob</mcpttURI></non-acknowledged-user></anyExt>" in encoded)
        assertEquals(listOf(bob), McpttInfo.parse(encoded).nonAcknowledgedUsers)
        assertTrue(McpttInfo.parse(McpttInfo(sessionType = "prearranged").encode()).nonAcknowledgedUsers.isEmpty())
    }

    /** Clause 4.4.2: warning 111 (step 1) a) ii)) and 112 (step 2) a)) in the Warning header field. */
    @Test
    fun warningOutcome() {
        assertEquals("proceeded-without-required",
            AcknowledgedCall.outcome(listOf("399 mcx.test \"111 group call proceeded without all required group members\"")))
        assertEquals("abandoned", AcknowledgedCall.outcome(listOf("399 mcx.test \"112 group call abandoned due to required group members not part of the group session\"")))
        assertNull(AcknowledgedCall.outcome(listOf("399 mcx.test \"149 SIP INFO request pending\"")))
        assertNull(AcknowledgedCall.outcome(emptyList()))
    }

    /** The SIP INFO with the info package g.3gpp.mcptt-info; anything else is no list. The in-dialog MESSAGE notice. */
    @Test
    fun infoAndNotice() {
        val info = McpttInfo(nonAcknowledgedUsers = listOf(bob))
        assertEquals(listOf(bob), AcknowledgedCall.nonAcknowledged("INFO", "g.3gpp.mcptt-info", info))
        assertNull(AcknowledgedCall.nonAcknowledged("INFO", null, info))
        assertNull(AcknowledgedCall.nonAcknowledged("INFO", "g.3gpp.mcdata-info", info))
        assertNull(AcknowledgedCall.nonAcknowledged("MESSAGE", "g.3gpp.mcptt-info", info))
        assertNull(AcknowledgedCall.nonAcknowledged("INFO", "g.3gpp.mcptt-info", McpttInfo(emergency = true)))
        assertTrue(AcknowledgedCall.notice("MESSAGE", "group call proceeded without all required group members"))
        assertFalse(AcknowledgedCall.notice("MESSAGE", "hello"))
        assertFalse(AcknowledgedCall.notice("INFO", "group call proceeded without all required group members"))
    }
}
