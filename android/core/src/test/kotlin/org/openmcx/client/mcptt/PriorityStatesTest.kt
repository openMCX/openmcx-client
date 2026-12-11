//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.mcptt.PriorityTransitions as T

/**
 * The annex G transitions of [PriorityTransitions], item by item from the text of TS 24.379 V19.7.0 (as
 * linux/tests/test_emergency_states.cpp, test_group_states.cpp and test_private_states.cpp check the Linux client).
 */
class PriorityStatesTest {
    private val initial = GroupPriorityStates()
    private val w149 = "399 mcptt.test \"149 SIP INFO request pending\""

    @Test
    fun namesAreTheAnnexGNames() {
        assertEquals("MEG 2: in-progress", Meg.IN_PROGRESS.toString())
        assertEquals("MEGC 3: emergency-call-granted", Megc.GRANTED.toString())
        assertEquals("MEA 4: emergency-alert-cancel-pending", Mea.CANCEL_PENDING.toString())
        assertEquals("MIG 1: no-imminent-peril", Mig.NO_IMMINENT_PERIL.toString())
        assertEquals("MIGC 2: imminent-peril-call-requested", Migc.REQUESTED.toString())
        assertEquals("MEPP 4: confirm-pending", Mepp.CONFIRM_PENDING.toString())
        assertEquals("MEPC 1: emergency-pc-capable", Mepc.CAPABLE.toString())
        assertEquals("MPEA 3: emergency-alert-initiated", Mpea.INITIATED.toString())
        assertEquals(mapOf("meg" to "MEG 1: no-emergency", "megc" to "MEGC 1: emergency-gc-capable", "mig" to "MIG 1: no-imminent-peril",
            "migc" to "MIGC 1: imminent-peril-gc-capable", "mea" to "MEA 1: no-alert"), initial.names())
        assertTrue(initial.groupInitial)
        assertFalse(initial.emergency)
    }

    /** §6.2.8.1.1 second case (MES clear) 1), 2), 3) a), 5) and first case (MES set, MEG 2). */
    @Test
    fun emergencyGroupCallRequest() {
        val step = T.emergencyRequested(initial, alert = true)
        assertEquals(true, step.mes)
        assertEquals(Megc.REQUESTED, step.states.megc)
        assertEquals(Mea.CONFIRM_PENDING, step.states.mea)
        assertEquals(Meg.CONFIRM_PENDING, step.states.meg)
        // 5): a group already in MEG 2 stays there; 3): no alert asked, MEA unchanged; an alert already up is not asked again.
        val inProgress = T.emergencyRequested(initial.copy(meg = Meg.IN_PROGRESS)).states
        assertEquals(Meg.IN_PROGRESS, inProgress.meg)
        assertEquals(Mea.NO_ALERT, inProgress.mea)
        assertEquals(Mea.INITIATED, T.emergencyRequested(initial.copy(mea = Mea.INITIATED), alert = true).states.mea)
    }

    /** §6.2.8.1.9 1) and its NOTE: only with MIGC 1 and MEG 1. */
    @Test
    fun imminentPerilGroupCallRequest() {
        assertTrue(T.imminentIndicated(initial))
        val s = T.imminentRequested(initial)
        assertEquals(Migc.REQUESTED, s.migc)
        assertEquals(Mig.CONFIRM_PENDING, s.mig)
        assertEquals(Mig.IN_PROGRESS, T.imminentRequested(initial.copy(mig = Mig.IN_PROGRESS)).mig)
        val emergencyGroup = initial.copy(meg = Meg.IN_PROGRESS)
        assertFalse(T.imminentIndicated(emergencyGroup))
        assertEquals(emergencyGroup, T.imminentRequested(emergencyGroup))
    }

    /** §6.2.8.1.4 1) a) to d), 2) a), b), and the warning 149 of 1) b) and 2). */
    @Test
    fun priorityGroupCallGranted() {
        val requested = T.emergencyRequested(initial.copy(mig = Mig.IN_PROGRESS, migc = Migc.GRANTED), alert = true).states
        val granted = T.groupGranted(requested)
        assertEquals(GroupPriorityStates(meg = Meg.IN_PROGRESS, megc = Megc.GRANTED, mea = Mea.INITIATED), granted)
        assertEquals(Mea.CONFIRM_PENDING, T.groupGranted(requested, w149).mea)
        assertEquals(Megc.GRANTED, T.groupGranted(requested, w149).megc)
        val imminent = T.imminentRequested(initial)
        assertEquals(initial.copy(migc = Migc.GRANTED, mig = Mig.IN_PROGRESS), T.groupGranted(imminent))
        assertEquals(imminent, T.groupGranted(imminent, w149))
        assertEquals(initial, T.groupGranted(initial))
    }

    /** §6.2.8.1.5 1) a) to c), 2) a), b). */
    @Test
    fun priorityGroupCallRefused() {
        val requested = T.emergencyRequested(initial, alert = true).states
        assertEquals(initial, T.groupRefused(requested, alertSent = true))
        assertEquals(Mea.CONFIRM_PENDING, T.groupRefused(requested, alertSent = false).mea)
        // 1) b): a group in MEG 2 before the request stays there.
        assertEquals(Meg.IN_PROGRESS, T.groupRefused(T.emergencyRequested(initial.copy(meg = Meg.IN_PROGRESS)).states).meg)
        assertEquals(initial, T.groupRefused(T.imminentRequested(initial.copy(mig = Mig.IN_PROGRESS))))
    }

    /** §6.2.8.1.13 2) a) i), ii), 3) a) i) to iii), 4) a), b). */
    @Test
    fun infoInThePriorityGroupCall() {
        val pending = GroupPriorityStates(meg = Meg.IN_PROGRESS, megc = Megc.GRANTED, mea = Mea.CONFIRM_PENDING)
        assertEquals(Mea.INITIATED, T.groupInfo(pending, null, null, alert = true).mea)
        assertEquals(Mea.NO_ALERT, T.groupInfo(pending, null, null, alert = false).mea)
        assertEquals(pending, T.groupInfo(pending, null, null, alert = null))
        val denied = T.groupInfo(T.imminentRequested(initial), emergency = true, imminent = false, alert = null)
        assertEquals(initial.copy(meg = Meg.IN_PROGRESS), denied)
        val cancelling = GroupPriorityStates(meg = Meg.CANCEL_PENDING, mea = Mea.CANCEL_PENDING)
        assertEquals(Mea.INITIATED, T.groupInfo(cancelling, null, null, alert = true).mea)
        assertEquals(Mea.NO_ALERT, T.groupInfo(cancelling, null, null, alert = false).mea)
        assertEquals(Mea.CANCEL_PENDING, T.groupInfo(cancelling, null, null, alert = false, originatedBySent = true).mea)
    }

    /** §6.2.8.1.16 1) a), b), 2) a), b). */
    @Test
    fun preEstablishedSessionGrant() {
        val requested = T.emergencyRequested(initial, alert = true).states
        val granted = T.preGranted(requested, emergency = null, imminent = null, alert = null)
        assertEquals(Meg.IN_PROGRESS, granted.meg)
        assertEquals(Megc.GRANTED, granted.megc)
        assertEquals(Mea.INITIATED, granted.mea)
        assertEquals(Mea.NO_ALERT, T.preGranted(requested, emergency = true, imminent = null, alert = false).mea)
        // 1) a): with an <imminentperil-ind> the emergency is not granted.
        assertEquals(Megc.REQUESTED, T.preGranted(requested, emergency = true, imminent = false, alert = null).megc)
        val imminent = T.imminentRequested(initial)
        assertEquals(initial.copy(migc = Migc.GRANTED, mig = Mig.IN_PROGRESS), T.preGranted(imminent, null, null, null))
        assertEquals(initial.copy(meg = Meg.IN_PROGRESS), T.preGranted(imminent, emergency = true, imminent = false, alert = null))
    }

    /** §6.2.8.1.3 first, second and third cases; §6.2.8.1.14 (a third party). */
    @Test
    fun emergencyCancelRequest() {
        val own = GroupPriorityStates(meg = Meg.IN_PROGRESS, megc = Megc.GRANTED)
        val first = T.emergencyCancelRequested(own)
        assertEquals(Meg.CANCEL_PENDING, first.states.meg)
        assertEquals(false, first.mes)
        val withAlert = own.copy(mea = Mea.INITIATED)
        val second = T.emergencyCancelRequested(withAlert, cancelAlert = false)
        assertEquals(withAlert.copy(meg = Meg.CANCEL_PENDING), second.states)
        assertNull(second.mes)
        val third = T.emergencyCancelRequested(withAlert, cancelAlert = true)
        assertEquals(Mea.CANCEL_PENDING, third.states.mea)
        assertEquals(false, third.mes)
        // §6.2.8.1.14: another user's emergency; MEA and MES are this user's own and stay.
        val other = T.emergencyCancelRequested(GroupPriorityStates(meg = Meg.IN_PROGRESS))
        assertEquals(Meg.CANCEL_PENDING, other.states.meg)
        assertNull(other.mes)
    }

    /** §10.1.1.2.1.4 2xx 2) to 4) and 4xx to 6xx 1) to 3). */
    @Test
    fun emergencyCancelAnswered() {
        val pending = GroupPriorityStates(meg = Meg.CANCEL_PENDING, megc = Megc.GRANTED, mea = Mea.CANCEL_PENDING)
        assertEquals(initial, T.emergencyCancelAnswered(pending, 200).states)
        assertEquals(Mea.CANCEL_PENDING, T.emergencyCancelAnswered(pending, 200, w149).states.mea)
        assertEquals(Mea.CANCEL_PENDING, T.emergencyCancelAnswered(pending, 200, originatedBySent = true).states.mea)
        val refused = T.emergencyCancelAnswered(pending, 403, alert = true)
        assertEquals(Meg.IN_PROGRESS, refused.states.meg)
        assertEquals(Mea.INITIATED, refused.states.mea)
        assertEquals(true, refused.mes)
        assertEquals(Mea.INITIATED, T.emergencyCancelAnswered(pending, 500, meaBefore = Mea.INITIATED).states.mea)
        assertEquals(Mea.CANCEL_PENDING, T.emergencyCancelAnswered(pending, 500, originatedBySent = true, meaBefore = Mea.INITIATED).states.mea)
        assertEquals(Megc.GRANTED, T.emergencyCancelAnswered(pending, 486).states.megc)
    }

    /** §6.2.8.1.11 2), §10.1.1.2.1.5 (2xx, 4xx to 6xx) and §10.1.6.2.1 7) and its answers. */
    @Test
    fun imminentPerilCancel() {
        val granted = GroupPriorityStates(mig = Mig.IN_PROGRESS, migc = Migc.GRANTED)
        val pending = T.imminentCancelRequested(granted)
        assertEquals(Mig.CANCEL_PENDING, pending.mig)
        assertEquals(initial, T.imminentCancelAnswered(pending, 200))
        assertEquals(Mig.IN_PROGRESS, T.imminentCancelAnswered(pending, 403, imminent = true).mig)
        assertEquals(Mig.IN_PROGRESS, T.imminentCancelAnswered(pending, 403, imminent = null).mig)
        assertEquals(Mig.CANCEL_PENDING, T.imminentCancelAnswered(pending, 403, imminent = false).mig)
        val outOfCall = T.imminentCancelRequested(GroupPriorityStates(mig = Mig.IN_PROGRESS))
        assertEquals(initial, T.imminentCancelAnswered(outOfCall, 200, inCall = false))
        assertEquals(Mig.IN_PROGRESS, T.imminentCancelAnswered(outOfCall, 404, inCall = false).mig)
    }

    /** §10.1.1.2.1.6 1) c) to e), 2) b), 3) b) ii) B), c), d), 4) b), c). */
    @Test
    fun reinviteIndications() {
        val imminent = GroupPriorityStates(mig = Mig.IN_PROGRESS, migc = Migc.GRANTED)
        assertEquals(initial.copy(meg = Meg.IN_PROGRESS), T.callIndicated(imminent, emergency = true, imminent = null))
        assertEquals(Mig.IN_PROGRESS, T.callIndicated(initial, emergency = null, imminent = true).mig)
        val granted = GroupPriorityStates(meg = Meg.IN_PROGRESS, megc = Megc.GRANTED, mea = Mea.INITIATED)
        assertEquals(initial.copy(mea = Mea.INITIATED), T.callIndicated(granted, emergency = false, imminent = null))
        assertEquals(initial, T.callIndicated(granted, emergency = false, imminent = null, alert = false, ownAlertNamed = true))
        // 3) d): a request pending (MEGC 2) is not this item's.
        assertEquals(Megc.REQUESTED, T.callIndicated(initial.copy(megc = Megc.REQUESTED), emergency = false, imminent = null).megc)
        assertEquals(initial, T.callIndicated(imminent, emergency = null, imminent = false))
        // The emergency takes over from imminent peril when both come (§6.2.8.1.13 3) a) i)).
        assertEquals(Mig.NO_IMMINENT_PERIL, T.callIndicated(initial, emergency = true, imminent = true).mig)
    }

    /** §12.1.1.3 2) b), c), 3) b), 4) b), c), 5) b), 6) b), c). */
    @Test
    fun notifications() {
        val alerting = GroupPriorityStates(meg = Meg.IN_PROGRESS, megc = Megc.GRANTED, mea = Mea.INITIATED)
        val cancelled = T.notified(alerting, emergency = false, imminent = null, alert = false, ownAlertNamed = true)
        assertEquals(initial, cancelled.states)
        assertEquals(false, cancelled.mes)
        val other = T.notified(alerting, emergency = null, imminent = null, alert = false, ownAlertNamed = false)
        assertEquals(alerting, other.states)
        assertNull(other.mes)
        assertEquals(Meg.IN_PROGRESS, T.notified(initial, emergency = true, imminent = null).states.meg)
        assertEquals(initial.copy(mig = Mig.IN_PROGRESS), T.notified(initial, emergency = null, imminent = true).states)
        assertEquals(initial, T.notified(GroupPriorityStates(mig = Mig.IN_PROGRESS, migc = Migc.GRANTED), null, imminent = false).states)
        assertEquals(initial.copy(meg = Meg.IN_PROGRESS), T.notified(GroupPriorityStates(mig = Mig.IN_PROGRESS), true, null).states)
    }

    /** §6.2.8.1.17 1) a) to c), 2) a), b), 3), 4). */
    @Test
    fun priorityGroupCallReleased() {
        assertEquals(initial, T.groupReleased(T.emergencyRequested(initial, alert = true).states))
        assertEquals(initial, T.groupReleased(T.imminentRequested(initial)))
        assertEquals(GroupPriorityStates(meg = Meg.IN_PROGRESS), T.groupReleased(GroupPriorityStates(meg = Meg.IN_PROGRESS, megc = Megc.GRANTED)))
        assertEquals(GroupPriorityStates(mig = Mig.IN_PROGRESS), T.groupReleased(GroupPriorityStates(mig = Mig.IN_PROGRESS, migc = Migc.GRANTED)))
        // 3): released after a 2xx with warning 149 (MEGC 3, MEA 2): no MEA change (1) c) is MEGC 2 only).
        assertEquals(Mea.CONFIRM_PENDING, T.groupReleased(GroupPriorityStates(megc = Megc.GRANTED, mea = Mea.CONFIRM_PENDING)).mea)
        assertEquals(Meg.IN_PROGRESS, T.groupReleased(T.emergencyRequested(initial.copy(meg = Meg.IN_PROGRESS)).states).meg)
    }

    /** §12.1.1.1 6), 7) and its answers (NOTE 3: MES left set on a refusal). */
    @Test
    fun emergencyAlert() {
        val sent = T.alertRequested(initial)
        assertEquals(Mea.CONFIRM_PENDING, sent.states.mea)
        assertEquals(true, sent.mes)
        assertFalse(sent.states.alerting)
        assertEquals(Mea.INITIATED, T.alertAnswered(sent.states, 200).mea)
        assertTrue(T.alertAnswered(sent.states, 200).alerting)
        assertEquals(Mea.NO_ALERT, T.alertAnswered(sent.states, 403).mea)
        assertEquals(Mea.CONFIRM_PENDING, T.alertAnswered(sent.states, 180).mea)
    }

    /** §12.1.1.2 7), the receipt 1) to 3), and 4xx to 6xx 1), 2). */
    @Test
    fun emergencyAlertCancel() {
        val up = initial.copy(mea = Mea.INITIATED, meg = Meg.IN_PROGRESS, megc = Megc.GRANTED)
        val sent = T.alertCancelRequested(up)
        assertEquals(Mea.CANCEL_PENDING, sent.states.mea)
        assertEquals(false, sent.mes)
        assertTrue(sent.states.alerting)
        val done = T.alertCancelReceipt(sent.states, alert = false)
        assertEquals(Mea.NO_ALERT, done.states.mea)
        assertEquals(false, done.mes)
        assertEquals(Mea.INITIATED, T.alertCancelReceipt(sent.states, alert = true).states.mea)
        assertEquals(initial, T.alertCancelReceipt(sent.states, alert = false, emergency = false, emergencySent = true).states)
        assertEquals(Meg.IN_PROGRESS, T.alertCancelReceipt(sent.states, alert = false, emergency = false, emergencySent = false).states.meg)
        assertEquals(Mea.INITIATED, T.alertCancelRefused(sent.states, alert = true).states.mea)
        assertEquals(Mea.INITIATED, T.alertCancelRefused(sent.states, alert = null).states.mea)
        assertEquals(true, T.alertCancelRefused(sent.states, alert = null).mes)
        assertEquals(Mea.CANCEL_PENDING, T.alertCancelRefused(sent.states, alert = false).states.mea)
    }

    /** §12.1.1.5 receipt 1) to 3). */
    @Test
    fun emergencyStateCancelReceipt() {
        val sent = GroupPriorityStates(meg = Meg.IN_PROGRESS, mea = Mea.CANCEL_PENDING)
        val done = T.emergencyStateCancelReceipt(sent, emergency = false, alert = false, alertSent = true)
        assertEquals(initial, done.states)
        assertEquals(false, done.mes)
        assertEquals(Mea.INITIATED, T.emergencyStateCancelReceipt(sent, emergency = false, alert = true, alertSent = true).states.mea)
        assertEquals(Mea.CANCEL_PENDING, T.emergencyStateCancelReceipt(sent, emergency = false, alert = false, alertSent = false).states.mea)
        assertEquals(Meg.IN_PROGRESS, T.emergencyStateCancelReceipt(sent, emergency = true, alert = null, alertSent = true).states.meg)
    }

    /** §6.2.8.3.2 1) to 3), 5); §6.2.8.3.4 1) to 3); §6.2.8.3.5 1) to 3). */
    @Test
    fun emergencyPrivateCallRequest() {
        val p = PrivatePriorityStates()
        val step = T.privateRequested(p, alert = true)
        assertEquals(true, step.mes)
        assertEquals(PrivatePriorityStates(Mepc.REQUESTED, Mepp.CONFIRM_PENDING, Mpea.CONFIRM_PENDING), step.states)
        assertEquals(PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS, Mpea.INITIATED), T.privateGranted(step.states))
        assertEquals(Mpea.CONFIRM_PENDING, T.privateGranted(step.states, w149).mpea)
        assertEquals(p, T.privateRefused(step.states, alertSent = true))
        assertEquals(Mpea.CONFIRM_PENDING, T.privateRefused(step.states).mpea)
        // 5): a call already in MEPP 2 (the peer's emergency) stays there.
        assertEquals(Mepp.IN_PROGRESS, T.privateRequested(p.copy(mepp = Mepp.IN_PROGRESS)).states.mepp)
        assertEquals(Mepp.IN_PROGRESS, T.privateRefused(T.privateRequested(p.copy(mepp = Mepp.IN_PROGRESS)).states).mepp)
        // Not MEPC 1: no change.
        assertEquals(Step(PrivatePriorityStates(mepc = Mepc.GRANTED)), T.privateRequested(PrivatePriorityStates(mepc = Mepc.GRANTED)))
    }

    /** §6.2.8.3.6 three cases, §6.2.8.3.8, §11.1.1.2.1.4 answers. */
    @Test
    fun emergencyPrivateCallCancel() {
        val granted = PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS)
        assertEquals(Step(granted.copy(mepp = Mepp.CANCEL_PENDING), mes = false), T.privateCancelRequested(granted))
        val alerting = granted.copy(mpea = Mpea.INITIATED)
        assertEquals(Step(alerting.copy(mepp = Mepp.CANCEL_PENDING)), T.privateCancelRequested(alerting))
        assertEquals(Step(alerting.copy(mepp = Mepp.CANCEL_PENDING, mpea = Mpea.CANCEL_PENDING), mes = false),
            T.privateCancelRequested(alerting, cancelAlert = true))
        assertEquals(Step(PrivatePriorityStates(mepp = Mepp.CANCEL_PENDING)), T.privateCancelRequested(PrivatePriorityStates(mepp = Mepp.IN_PROGRESS)))
        val pending = T.privateCancelRequested(alerting, cancelAlert = true).states
        assertEquals(PrivatePriorityStates(), T.privateCancelAnswered(pending, 200))
        assertEquals(Mpea.CANCEL_PENDING, T.privateCancelAnswered(pending, 200, w149).mpea)
        assertEquals(Mepp.IN_PROGRESS, T.privateCancelAnswered(pending, 403, body = true, emergency = true).mepp)
        assertEquals(Mpea.INITIATED, T.privateCancelAnswered(pending, 403, body = true, alert = true).mpea)
        val reverted = T.privateCancelAnswered(pending, 500, body = false, mpeaBefore = Mpea.INITIATED)
        assertEquals(Mepp.IN_PROGRESS, reverted.mepp)
        assertEquals(Mpea.INITIATED, reverted.mpea)
    }

    /** §6.2.8.3.7 1), 2); §11.1.1.2.1.3 1) b), 2) a) iii) B), b), c); §6.2.8.1.18. */
    @Test
    fun privateIndicationsAndRelease() {
        val pending = PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS, Mpea.CONFIRM_PENDING)
        assertEquals(Mpea.INITIATED, T.privateInfo(pending, true).mpea)
        assertEquals(Mpea.NO_ALERT, T.privateInfo(pending, false).mpea)
        assertEquals(Mpea.INITIATED, T.privateInfo(pending.copy(mpea = Mpea.CANCEL_PENDING), true).mpea)
        assertEquals(Mpea.NO_ALERT, T.privateInfo(pending.copy(mpea = Mpea.CANCEL_PENDING), false).mpea)
        assertEquals(Mpea.INITIATED, T.privateInfo(pending.copy(mpea = Mpea.INITIATED), false).mpea)
        assertEquals(Mepp.IN_PROGRESS, T.privateIndicated(PrivatePriorityStates(), true).mepp)
        val alerting = PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS, Mpea.INITIATED)
        assertEquals(PrivatePriorityStates(mpea = Mpea.INITIATED), T.privateIndicated(alerting, false))
        assertEquals(PrivatePriorityStates(), T.privateIndicated(alerting, false, ownAlertNamed = true))
        assertEquals(PrivatePriorityStates(), T.privateReleased(T.privateRequested(PrivatePriorityStates(), alert = true).states))
        assertEquals(alerting, T.privateReleased(alerting))
    }
}
