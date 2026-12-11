//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** The MCData priority states of TS 24.282 §6.2.8 (annex G.4), as the Linux client keeps them. */
class McdataPriorityTest {
    private val group = "sip:operations@mcx.test"
    private val alice = "sip:alice.mcdata@mcx.test"
    private val bob = "sip:bob.mcdata@mcx.test"

    @Test fun anEmergencyGroupRequestGrantedSetsTheGroupInProgress() {
        val p = McdataPriority()
        // §6.2.8.1.1: MDEGC 2, MDEG 4, with an alert MDEA 2.
        p.requested(true, group, emergency = true, imminent = false, alert = true)
        assertEquals(McdataPriority.States(mdeg = 4, mdegc = 2, mdea = 2, group = group), p.states)
        // §6.2.8.1.4 1): MDEG 2, MDEGC 3; the alert initiated.
        p.answered(200, null)
        assertEquals(2, p.states.mdeg); assertEquals(3, p.states.mdegc); assertEquals(3, p.states.mdea)
        // §9.2.4.2.3 8)e): the next plain communication on the group has the emergency priority, another group none.
        assertEquals("emergency", p.level(true, false, group, false, false))
        assertNull(p.level(true, false, "sip:other@mcx.test", false, false))
        assertNull(p.level(false, false, bob, false, false))
        // §6.2.8.1.17 with the Linux client: the release keeps the in-progress state, the communication state capable.
        p.released()
        assertEquals(2, p.states.mdeg); assertEquals(1, p.states.mdegc)
    }

    /** One MDEA (annex G.4.6): an alert raised in a communication is up in the alerts' store, and one raised by MESSAGE is seen here. */
    @Test fun theAlertStateIsTheAlertsStore() {
        val p = McdataPriority()
        val store = org.openmcx.client.mcptt.GroupPriorityStore()
        p.alerts = store
        p.requested(true, group, emergency = true, imminent = false, alert = true); p.answered(200, null)
        assertEquals(setOf(group), store.alerting.value)
        assertTrue(store.emergencyState.value)
        // §16.2.1.2: cancelled by MESSAGE.
        store.step(group) { org.openmcx.client.mcptt.PriorityTransitions.alertCancelRequested(it) }
        assertEquals(4, p.states.mdea)
        store.update(group) { it.copy(mea = org.openmcx.client.mcptt.Mea.NO_ALERT) }
        assertEquals(1, p.states.mdea)
        // MDEA is each group's own: a request on another group neither finds nor moves it.
        store.update(group) { it.copy(mea = org.openmcx.client.mcptt.Mea.INITIATED) }
        p.requested(true, "sip:other@mcx.test", emergency = true, imminent = false, alert = true)
        assertEquals(2, p.states.mdea)
        p.answered(403, null)
        assertEquals(1, p.states.mdea)
        assertEquals(setOf(group), store.alerting.value)
        // A request that comes to nothing (§9.2.5.2.1.1 2)i)) is undone.
        val before = p.states
        p.requested(true, "sip:third@mcx.test", emergency = true, imminent = false, alert = true)
        p.restore(before, request = true)
        assertEquals(before, p.states)
        assertEquals(setOf(group), store.all.value.keys)
    }

    @Test fun aRefusedEmergencyRequestReturnsTheStates() {
        val p = McdataPriority()
        p.requested(true, group, emergency = true, imminent = false, alert = true)
        // §6.2.8.1.5: MDEGC 1, MDEG 4 -> 1, MDEA 2 -> 1.
        p.answered(403, null)
        assertEquals(1, p.states.mdeg); assertEquals(1, p.states.mdegc); assertEquals(1, p.states.mdea)
        assertNull(p.level(true, false, group, false, false))
    }

    @Test fun anImminentPerilRequestWarned149WaitsForTheInfo() {
        val p = McdataPriority()
        p.requested(true, group, emergency = false, imminent = true, alert = false)
        assertEquals(4, p.states.mdig)
        p.answered(200, "399 mcdata-server \"149 SIP INFO request pending\"")
        // §6.2.8.1.4 2): not granted while the SIP INFO is pending.
        assertEquals(2, p.states.mdigc)
        // §6.2.8.1.13 3): the INFO carries it at the emergency level.
        p.info(McdataInfo(emergency = true, imminentPeril = false))
        assertEquals(1, p.states.mdig); assertEquals(1, p.states.mdigc); assertEquals(2, p.states.mdeg)
        assertEquals("emergency", p.level(true, false, group, false, false))
    }

    @Test fun anImminentPerilGrantedGivesTheImminentPriority() {
        val p = McdataPriority()
        p.requested(true, group, emergency = false, imminent = true, alert = false)
        p.answered(200, null)
        assertEquals(2, p.states.mdig); assertEquals(3, p.states.mdigc)
        assertEquals("imminent", p.level(true, false, group, false, false))
    }

    @Test fun aRequestReleasedWhileBeingEstablished() {
        // §6.2.8.1.17 1): MDEGC 2 -> 1, MDEG 4 -> 1 (the clause's "MDEG 3: confirm-pending"), MDEA 2 -> 1; 2): MDIG 4 -> 1.
        val p = McdataPriority()
        p.requested(true, group, emergency = true, imminent = false, alert = true)
        p.released()
        assertEquals(McdataPriority.States(group = group), p.states)
        p.requested(true, group, emergency = false, imminent = true, alert = false)
        p.released()
        assertEquals(1, p.states.mdig); assertEquals(1, p.states.mdigc)
        // §6.2.8.1.18 1): MDEPC 2 -> 1, MDEPP 3 -> 1.
        p.requested(false, bob, emergency = true, imminent = false, alert = false)
        assertEquals(2, p.states.mdepc); assertEquals(3, p.states.mdepp)
        p.released()
        assertEquals(1, p.states.mdepc); assertEquals(1, p.states.mdepp)
    }

    @Test fun thePreEstablishedGrant() {
        // §6.2.8.1.16 1)a): granted; b) <alert-ind> false: MDEA 1.
        val p = McdataPriority()
        p.requested(true, group, emergency = true, imminent = false, alert = true)
        p.preGranted(true, emergency = true, imminent = null, alert = false)
        assertEquals(2, p.states.mdeg); assertEquals(3, p.states.mdegc); assertEquals(1, p.states.mdea)
        // 2)b): an imminent peril request on a group in an emergency: raised to the emergency level, the request denied.
        val q = McdataPriority()
        q.requested(true, group, emergency = false, imminent = true, alert = false)
        q.preGranted(true, emergency = true, imminent = false, alert = null)
        assertEquals(2, q.states.mdeg); assertEquals(1, q.states.mdigc); assertEquals(1, q.states.mdig)
        assertEquals("emergency", q.level(true, false, group, false, false))
        // One-to-one (§9.2.5.2.1.1 3)a)): MDEPP 2, MDEPC 3.
        val r = McdataPriority()
        r.requested(false, bob, emergency = true, imminent = false, alert = false)
        r.preGranted(false, null, null, null)
        assertEquals(3, r.states.mdepc); assertEquals(2, r.states.mdepp)
    }

    @Test fun theStatesAReceivedRequestCarries() {
        val p = McdataPriority()
        // §9.2.4.2.4 4A): another user's emergency with an alert on the group.
        p.groupReceived(McdataInfo(callingGroupId = group, callingUserId = bob, emergency = true, alert = true), alice)
        assertEquals(2, p.states.mdeg); assertEquals(bob, p.states.groupAlertOriginator); assertEquals(group, p.states.group)
        // §6.2.7.4: the emergency ended.
        p.groupReceived(McdataInfo(callingGroupId = group, callingUserId = bob, emergency = false), alice)
        assertEquals(1, p.states.mdeg); assertNull(p.states.groupAlertOriginator)
        // §6.2.8.4.2: the peer upgraded a one-to-one communication, then cancelled it.
        p.privateReceived(true, null, bob); assertEquals(2, p.states.mdepp)
        p.privateReceived(false, null, bob); assertEquals(1, p.states.mdepp); assertEquals(1, p.states.mdepc)
    }

    @Test fun theUsersGroupPriorityChanges() {
        val p = McdataPriority()
        p.requested(true, group, emergency = true, imminent = false, alert = false); p.answered(200, null)
        assertTrue(p.emergencyState)
        // §6.2.8.1.3 first case (MDEA 1): MDEG 3, no <alert-ind>, the emergency state cleared; granted MDEG 1.
        val c = p.groupChange(emergency = true, enable = false, cancelAlert = false)
        assertEquals(null to null, c.alert to c.originatedBy)
        assertEquals(3, p.states.mdeg)
        assertFalse(p.emergencyState)
        p.changeAnswered(c, 200, null, null)
        assertEquals(1, p.states.mdeg)
        // Not in an emergency state any more: a second cancel is refused locally.
        assertTrue(runCatching { p.groupChange(emergency = true, enable = false, cancelAlert = false) }.exceptionOrNull() is SdsError)
        // §6.2.8.1.1 upgrade then §6.2.7.2 a refused cancel: MDEG 2 again.
        p.changeAnswered(p.groupChange(emergency = true, enable = true, cancelAlert = false), 200, null, null)
        p.changeAnswered(p.groupChange(emergency = true, enable = false, cancelAlert = false), 403, null, McdataInfo(emergency = true))
        assertEquals(2, p.states.mdeg)
        // §6.2.7.2 3) -> §6.2.8.1.14: another user's emergency and alert cancelled by this user names that user.
        val q = McdataPriority()
        q.groupReceived(McdataInfo(callingGroupId = group, callingUserId = bob, emergency = true, alert = true), alice)
        val third = q.groupChange(emergency = true, enable = false, cancelAlert = true)
        assertEquals(false to bob, third.alert to third.originatedBy)
    }

    /** An emergency with this user's alert, granted. */
    private fun alerting() = McdataPriority().also { p ->
        p.requested(true, group, emergency = true, imminent = false, alert = true); p.answered(200, null)
        assertEquals(3, p.states.mdea)
    }

    /** TS 24.282 §6.2.8.1.3 second and third cases, §6.2.7.2 on the answers: the user's own alert with the group's emergency. */
    @Test fun theOwnAlertAndTheCancelledGroupEmergency() {
        // Only the emergency cancelled: no <alert-ind>, the alert and the emergency state stay.
        val p = alerting()
        val only = p.groupChange(emergency = true, enable = false, cancelAlert = false)
        assertNull(only.alert)
        p.changeAnswered(only, 200, null, null)
        assertEquals(1, p.states.mdeg); assertEquals(3, p.states.mdea); assertTrue(p.emergencyState)
        // Both: <alert-ind> "false", MDEA 4, the emergency state cleared; 2xx MDEA 1.
        val q = alerting()
        val both = q.groupChange(emergency = true, enable = false, cancelAlert = true)
        assertEquals(false to null, both.alert to both.originatedBy)
        assertEquals(4, q.states.mdea); assertFalse(q.emergencyState)
        q.changeAnswered(both, 200, null, null)
        assertEquals(1, q.states.mdea)
        // Warned 149: MDEA 4 until the SIP INFO.
        val w = alerting()
        w.changeAnswered(w.groupChange(emergency = true, enable = false, cancelAlert = true), 200, "399 mcdata \"149 SIP INFO request pending\"", null)
        assertEquals(4, w.states.mdea); assertEquals(1, w.states.mdeg)
        // The alert's cancellation not authorised (§6.2.8.1.6): no <alert-ind>, MDEA 3.
        val n = alerting()
        assertNull(n.groupChange(emergency = true, enable = false, cancelAlert = true, cancelAllowed = false).alert)
        assertEquals(3, n.states.mdea); assertEquals(3, n.states.mdeg)
        // Refused: MDEG 2; without <alert-ind> MDEA as it was, with "true" MDEA 3.
        for (body in listOf(null, McdataInfo(emergency = true), McdataInfo(alert = true))) {
            val r = alerting()
            r.changeAnswered(r.groupChange(emergency = true, enable = false, cancelAlert = true), 403, null, body)
            assertEquals(2, r.states.mdeg); assertEquals(3, r.states.mdea); assertTrue(r.emergencyState)
        }
    }

    /** TS 24.282 §6.2.7.1 3)a) -> §6.2.8.1.1 3): an upgrade with an alert, on a group no request has named yet. */
    @Test fun anUpgradeWithAnAlert() {
        val p = McdataPriority()
        val c = p.groupChange(emergency = true, enable = true, cancelAlert = false, alert = true, group = group)
        assertEquals(true, c.alert); assertEquals(2, p.states.mdea); assertTrue(p.emergencyState)
        p.changeAnswered(c, 200, null, null)
        assertEquals(3, p.states.mdea); assertEquals(3, p.states.mdegc)
    }

    /** TS 24.282 §6.2.7.4 3)b)ii)B): the own alert cancelled by another user with the group's emergency. */
    @Test fun theOwnAlertCancelledByAnother() {
        val info = McdataInfo(callingGroupId = group, callingUserId = bob, emergency = false, alert = false)
        val p = alerting()
        p.groupReceived(info.copy(originatedBy = "sip:carol.mcdata@mcx.test"), alice)
        assertEquals(3, p.states.mdea)
        p.groupReceived(info.copy(originatedBy = alice), alice)
        assertEquals(1, p.states.mdea); assertEquals(1, p.states.mdeg); assertFalse(p.emergencyState)
    }

    @Test fun theUsersPrivatePriorityChanges() {
        val p = McdataPriority()
        p.requested(false, bob, emergency = true, imminent = false, alert = false); p.answered(200, null)
        assertEquals(3, p.states.mdepc)
        val c = p.privateChange(false); assertEquals(3, p.states.mdepp); assertFalse(p.emergencyState)
        p.changeAnswered(c, 200, null, null)
        assertEquals(1, p.states.mdepc); assertEquals(1, p.states.mdepp)
        // §6.2.8.3.2 5): the upgrade MDEPP 3; §6.2.8.3.5: refused MDEPC 1, MDEPP 1.
        val u = p.privateChange(true); assertEquals(3, p.states.mdepp)
        p.changeAnswered(u, 403, null, null)
        assertEquals(1, p.states.mdepc); assertEquals(1, p.states.mdepp)
        // §6.2.8.4.3 4xx 1), 3): a refused cancellation MDEPP 2, the communication still granted.
        p.changeAnswered(p.privateChange(true), 200, null, null)
        for (body in listOf(null, McdataInfo(emergency = true))) {
            p.changeAnswered(p.privateChange(false), 403, null, body)
            assertEquals(2, p.states.mdepp); assertEquals(3, p.states.mdepc)
        }
    }

    /** TS 24.282 §6.2.8.3.2 3), §6.2.8.3.4 3), §6.2.8.3.5 3), §6.2.8.3.7, §6.2.8.1.18, §9.2.5.2.1.1 3)a)iii): MDPEA. */
    @Test fun theOneToOneAlert() {
        fun requested() = McdataPriority().also { it.requested(false, bob, emergency = true, imminent = false, alert = true) }
        val warning = "399 mcdata \"149 SIP INFO request pending\""
        fun mdpea(change: McdataPriority.() -> Unit) = requested().also(change).states.mdpea
        assertEquals(2, mdpea {})
        assertEquals(3, mdpea { answered(200, null) })
        assertEquals(2, mdpea { answered(200, warning) })
        assertEquals(3, mdpea { answered(200, warning); info(McdataInfo(alert = true), group = false) })
        assertEquals(1, mdpea { answered(200, warning); info(McdataInfo(alert = false), group = false) })
        assertEquals(1, mdpea { answered(403, null) })
        assertEquals(1, mdpea { released() })
        assertEquals(3, mdpea { answered(200, null); released() })
        assertEquals(3, mdpea { preGranted(false, true, null, null) })
        assertEquals(1, mdpea { preGranted(false, true, null, false) })
        // The group alert's state is another.
        assertEquals(1, requested().states.mdea)
    }

    /** TS 24.282 §6.2.8.3.6, §6.2.8.3.8 and §6.2.8.4.3: the cancellations of an emergency one-to-one communication and its alert. */
    @Test fun theOneToOneAlertCancelled() {
        fun alerting() = McdataPriority().also { it.requested(false, bob, emergency = true, imminent = false, alert = true); it.answered(200, null) }
        val only = alerting()
        val o = only.privateChange(false)
        assertNull(o.alert); only.changeAnswered(o, 200, null, null)
        assertEquals(3, only.states.mdpea); assertEquals(1, only.states.mdepp); assertTrue(only.emergencyState)
        val both = alerting()
        val b = both.privateChange(false, cancelAlert = true)
        assertEquals(false to null, b.alert to b.originatedBy); assertEquals(4, both.states.mdpea); assertFalse(both.emergencyState)
        both.changeAnswered(b, 200, null, null); assertEquals(1, both.states.mdpea)
        val refused = alerting()
        refused.changeAnswered(refused.privateChange(false, cancelAlert = true), 403, null, null)
        assertEquals(3, refused.states.mdpea); assertEquals(2, refused.states.mdepp)
        val unauthorised = alerting()
        assertNull(unauthorised.privateChange(false, cancelAlert = true, cancelAllowed = false).alert)
        assertEquals(3, unauthorised.states.mdpea)
        // §6.2.8.3.8: the other user's.
        val third = McdataPriority()
        third.privateReceived(true, true, bob)
        val t = third.privateChange(false, cancelAlert = true)
        assertEquals(false to bob, t.alert to t.originatedBy)
        // §6.2.8.4.2 2)a)iii)B): this user's alert cancelled by the other.
        val mine = alerting()
        mine.privateReceived(false, false, bob, originatedBy = alice, self = alice)
        assertEquals(1, mine.states.mdpea); assertEquals(1, mine.states.mdepc)
    }
}
