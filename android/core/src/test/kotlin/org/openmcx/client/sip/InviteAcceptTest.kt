//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.sip

import org.junit.Assert.assertEquals
import org.junit.Test

class InviteAcceptTest {
    // TS 24.229 clause 5.1.3.1: "application/sdp", the 3GPP IM CN subsystem XML body (clause 7.6.1), then the other
    // types the UE accepts: multipart answers and the service's info body.
    @Test
    fun initialInviteAccept() {
        assertEquals(
            "application/sdp, application/3gpp-ims+xml, multipart/mixed, application/vnd.3gpp.mcptt-info+xml",
            InviteAccept.of("application/vnd.3gpp.mcptt-info+xml"),
        )
    }
}
