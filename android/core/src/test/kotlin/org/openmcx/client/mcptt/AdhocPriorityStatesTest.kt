//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.mcptt.AdhocPriorityTransitions as T
import org.openmcx.client.mcptt.AdhocPriorityTransitions.Release

/**
 * The ad hoc group call and ad hoc alert transitions of [AdhocPriorityTransitions] (TS 24.379 V19.7.0 annex G.15, G.16,
 * G.18 to G.20), item by item from the clause text, with the expectations of the Linux client's
 * linux/tests/test_client_rules.cpp and test_group_states.cpp where it has the same transition (client_rules.hpp
 * adhoc_priority_*).
 */
class AdhocPriorityStatesTest {
    private val initial = AdhocPriorityStates()
    private val emergencyRequested = AdhocPriorityStates(meag = Meag.CONFIRM_PENDING, meagc = Meagc.REQUESTED)
    private val imminentRequested = AdhocPriorityStates(miag = Miag.CONFIRM_PENDING, miagc = Miagc.REQUESTED)

    @Test
    fun namesAreTheAnnexGNames() {
        assertEquals("MEAG 4: confirm-pending", Meag.CONFIRM_PENDING.toString())
        assertEquals("MEAGC 3: emergency-call-granted", Meagc.GRANTED.toString())
        assertEquals("MIAG 3: cancel-pending", Miag.CANCEL_PENDING.toString())
        assertEquals("MIAGC 2: imminent-peril-call-requested", Miagc.REQUESTED.toString())
        assertEquals("AH-MEA 1: no-adhoc-alert", AhMea.NO_ALERT.toString())
        assertEquals("AH-MEA 4: adhoc-emergency-alert-cancel-pending", AhMea.CANCEL_PENDING.toString())
        assertEquals(mapOf("meag" to "MEAG 1: no-emergency", "meagc" to "MEAGC 1: emergency-gc-capable",
            "miag" to "MIAG 1: no-imminent-peril", "miagc" to "MIAGC 1: imminent-peril-gc-capable"), initial.names())
        assertFalse(initial.emergency)
        assertEquals("MEAG 2: in-progress, MEAGC 3: emergency-call-granted",
            AdhocPriorityStates.changes(emergencyRequested, T.granted(emergencyRequested)).substringBefore(", MIAG"))
        assertTrue(AhMea.INITIATED.outstanding && AhMea.CONFIRM_PENDING.outstanding && !AhMea.CANCEL_PENDING.outstanding)
    }

    /** §6.2.8.1.21 1), 3), 4): the MCPTT emergency state set, "MEAGC 2", "MEAG 4" (also from "MEAG 2": the clause has no condition). */
    @Test
    fun emergencyAdhocCallRequest() {
        val step = T.emergencyRequested(initial)
        assertEquals(true, step.mes)
        assertEquals(emergencyRequested, step.states)
        assertEquals(Meag.CONFIRM_PENDING, T.emergencyRequested(initial.copy(meag = Meag.IN_PROGRESS)).states.meag)
    }

    /** §6.2.8.1.25 1): only with "MIAGC 1" and "MEAG 1": b) "MIAGC 2", c) "MIAG 4". */
    @Test
    fun imminentPerilAdhocCallRequest() {
        assertTrue(T.imminentIndicated(initial))
        assertEquals(imminentRequested, T.imminentRequested(initial))
        val inEmergency = initial.copy(meag = Meag.IN_PROGRESS)
        assertFalse(T.imminentIndicated(inEmergency))
        assertEquals(inEmergency, T.imminentRequested(inEmergency))
        assertFalse(T.imminentIndicated(initial.copy(miagc = Miagc.GRANTED)))
    }

    /** §6.2.8.1.22 1) a) to c), 2) a), b); nothing without a request. */
    @Test
    fun priorityAdhocCallGranted() {
        assertEquals(AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED), T.granted(emergencyRequested))
        assertEquals(AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED),
            T.granted(emergencyRequested.copy(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED)))
        assertEquals(AdhocPriorityStates(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED), T.granted(imminentRequested))
        assertEquals(initial, T.granted(initial))
    }

    /** §6.2.8.1.23 1) a), b), 2) a) (the confirm-pending MIAG, written "MIAG 1"), b); "MEAG 2" stays. */
    @Test
    fun priorityAdhocCallRefused() {
        assertEquals(initial, T.refused(emergencyRequested))
        assertEquals(initial, T.refused(imminentRequested))
        assertEquals(initial.copy(meag = Meag.IN_PROGRESS), T.refused(AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.REQUESTED)))
        val granted = AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED)
        assertEquals(granted, T.refused(granted))
    }

    /** §6.2.8.1.26 1) a), 2) a), b) with its NOTE (the denied imminent peril request read as a refusal, as the Linux client). */
    @Test
    fun preEstablishedSessionReinvite() {
        val emergencyGranted = AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED)
        assertEquals(emergencyGranted, T.preGranted(emergencyRequested, null, null))
        assertEquals(emergencyGranted, T.preGranted(emergencyRequested, true, null))
        assertEquals(emergencyRequested, T.preGranted(emergencyRequested, false, null))
        assertEquals(emergencyRequested, T.preGranted(emergencyRequested, true, false))
        val imminentGranted = AdhocPriorityStates(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED)
        assertEquals(imminentGranted, T.preGranted(imminentRequested, null, null))
        assertEquals(imminentGranted, T.preGranted(imminentRequested, null, true))
        assertEquals(AdhocPriorityStates(meag = Meag.IN_PROGRESS), T.preGranted(imminentRequested, true, false))
        assertEquals(imminentRequested, T.preGranted(imminentRequested, null, false))
    }

    /** §17.2.2.1.2 4) b), c), 5) b); "false" as the group's indications (G.15, G.18: the release request received). */
    @Test
    fun invitationIndications() {
        assertEquals(initial.copy(meag = Meag.IN_PROGRESS), T.indicated(initial.copy(miag = Miag.IN_PROGRESS), true, null))
        assertEquals(initial.copy(miag = Miag.IN_PROGRESS), T.indicated(initial, null, true))
        assertEquals(initial.copy(meag = Meag.IN_PROGRESS), T.indicated(initial, true, true))
        assertEquals(initial, T.indicated(AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED), false, null))
        assertEquals(initial, T.indicated(AdhocPriorityStates(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED), null, false))
        assertEquals(initial, T.indicated(initial, null, null))
    }

    /**
     * §6.2.8.1.27 1) to 4) (the confirm-pending and granted states as the Linux client reads the clause's names), then
     * G.15 and G.18 for the ad hoc group's release, and G.1's clearing by the initiator's release of its emergency call.
     */
    @Test
    fun priorityAdhocCallReleased() {
        assertEquals(initial, T.released(emergencyRequested).states)
        assertEquals(initial, T.released(imminentRequested).states)
        val emergencyGranted = AdhocPriorityStates(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED)
        assertEquals(initial, T.released(emergencyGranted).states)
        assertNull("a leave leaves the MCPTT emergency state", T.released(emergencyGranted).mes)
        assertEquals(initial, T.released(AdhocPriorityStates(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED)).states)
        // An invitee's MEAG 2: §6.2.8.1.27 has no item for it; the server's release ends it (G.15), a leave does not.
        val invited = initial.copy(meag = Meag.IN_PROGRESS)
        assertEquals(invited, T.released(invited).states)
        assertEquals(initial, T.released(invited, Release.BY_SERVER).states)
        assertNull(T.released(invited, Release.BY_SERVER).mes)
        // The initiator's release for all: G.15 "MEAG 3", then "MEAG 1" and the MCPTT emergency state cleared (G.1).
        val releasing = T.releaseRequested(emergencyGranted)
        assertEquals(Meag.CANCEL_PENDING, releasing.meag)
        assertTrue(releasing.emergency)
        val released = T.released(releasing, Release.BY_INITIATOR)
        assertEquals(initial, released.states)
        assertEquals(false, released.mes)
        assertEquals(Miag.CANCEL_PENDING, T.releaseRequested(initial.copy(miag = Miag.IN_PROGRESS, miagc = Miagc.GRANTED)).miag)
        assertEquals(initial, T.releaseRequested(initial))
        assertNull("not an emergency call of its own", T.released(initial, Release.BY_INITIATOR).mes)
    }

    /** §12.1A.1.1 6), 7), its 2xx 1) and 4xx to 6xx (the MCPTT emergency state left set, NOTE 5). */
    @Test
    fun adhocAlert() {
        val sent = T.alertRequested(AhMea.NO_ALERT)
        assertEquals(AhMea.CONFIRM_PENDING, sent.states)
        assertEquals(true, sent.mes)
        assertEquals(AhMea.INITIATED, T.alertAnswered(AhMea.CONFIRM_PENDING, 200))
        assertEquals(AhMea.NO_ALERT, T.alertAnswered(AhMea.CONFIRM_PENDING, 403))
        assertEquals(AhMea.CONFIRM_PENDING, T.alertAnswered(AhMea.CONFIRM_PENDING, 100))
        // The receipt of the alert (as the Linux client): "AH-MEA 2" -> "AH-MEA 3".
        assertEquals(AhMea.INITIATED, T.alertReceipt(AhMea.CONFIRM_PENDING, true).states)
        assertEquals(AhMea.INITIATED, T.alertReceipt(AhMea.INITIATED, true).states)
    }

    /** §12.1A.1.2 4) f), 7), the receipt 1), 2), the 4xx to 6xx 1), 2); §12.1A.1.3 2) b). */
    @Test
    fun adhocAlertCancel() {
        val sent = T.alertCancelRequested(AhMea.INITIATED)
        assertEquals(AhMea.CANCEL_PENDING, sent.states)
        assertEquals(false, sent.mes)
        assertEquals(AhMea.NO_ALERT, T.alertReceipt(AhMea.CANCEL_PENDING, false).states)
        assertEquals(false, T.alertReceipt(AhMea.CANCEL_PENDING, false).mes)
        assertEquals(AhMea.INITIATED, T.alertReceipt(AhMea.CANCEL_PENDING, true).states)
        assertEquals(true, T.alertReceipt(AhMea.CANCEL_PENDING, true).mes)
        assertEquals(AhMea.INITIATED, T.alertCancelRefused(AhMea.CANCEL_PENDING, true).states)
        assertEquals(AhMea.INITIATED, T.alertCancelRefused(AhMea.CANCEL_PENDING, null).states)
        assertEquals(AhMea.CANCEL_PENDING, T.alertCancelRefused(AhMea.CANCEL_PENDING, false).states)
        assertEquals(AhMea.NO_ALERT, T.alertCancelRefused(AhMea.NO_ALERT, null).states)
        assertEquals(AhMea.NO_ALERT, T.alertCancelledByOther(AhMea.INITIATED).states)
        assertEquals(false, T.alertCancelledByOther(AhMea.INITIATED).mes)
        assertNull(T.alertCancelledByOther(AhMea.NO_ALERT).mes)
    }

    /** G.1 with the store: an outstanding ad hoc alert keeps the MCPTT emergency state set when a cancellation clears it. */
    @Test
    fun outstandingAdhocAlertKeepsTheEmergencyState() {
        val store = GroupPriorityStore()
        store.stepAdhocAlert { T.alertRequested(it) }
        assertTrue(store.emergencyState.value)
        store.stepAdhocAlert { Step(T.alertAnswered(it, 200)) }
        store.applyEmergencyState(false) // e.g. the release for all of an emergency ad hoc call
        assertTrue(store.emergencyState.value)
        store.stepAdhocAlert { T.alertCancelRequested(it) }
        assertFalse(store.emergencyState.value)
        assertEquals(AhMea.CANCEL_PENDING, store.adhocAlert.value)
    }
}
