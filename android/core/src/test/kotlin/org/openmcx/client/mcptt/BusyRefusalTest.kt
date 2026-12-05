//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.junit.Assert.assertEquals
import org.junit.Test

class BusyRefusalTest {
    @Test
    fun busyRefusalCarriesTheWarningText() {
        // TS 24.379 §11.1.1.2.1.2 2), §11.1.6.2.1.2 2) a) i): a private or ambient listening call, warning 124.
        assertEquals(486 to BusyRefusal.PRIVATE_WARNING, BusyRefusal.of("private", false))
        assertEquals(486 to BusyRefusal.PRIVATE_WARNING, BusyRefusal.of(CallType.AMBIENT, false))
        // §10.1.1.2.1.2, §17.2.2.1.2 2): a group or ad hoc group call, warning 103.
        assertEquals(486 to BusyRefusal.GROUP_WARNING, BusyRefusal.of("prearranged", false))
        assertEquals(486 to BusyRefusal.GROUP_WARNING, BusyRefusal.of("chat", false))
        assertEquals(486 to BusyRefusal.GROUP_WARNING, BusyRefusal.of("adhoc", false))
    }

    @Test
    fun failureRestrictionGivesA480WithoutWarning() {
        // <allow-failure-restriction>: 480 without a warning text; a first-to-answer call stays 486 (§11.1.1.2.1.2 8) c)).
        assertEquals(480 to null, BusyRefusal.of("private", true))
        assertEquals(480 to null, BusyRefusal.of(CallType.AMBIENT, true))
        assertEquals(480 to null, BusyRefusal.of("adhoc", true))
        assertEquals(486 to BusyRefusal.PRIVATE_WARNING, BusyRefusal.of(CallType.FIRST_TO_ANSWER, true))
        assertEquals(486 to BusyRefusal.PRIVATE_WARNING, BusyRefusal.of(CallType.FIRST_TO_ANSWER, false))
    }
}
