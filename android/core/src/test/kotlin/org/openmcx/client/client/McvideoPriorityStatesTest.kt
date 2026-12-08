//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.alert.EmergencyAlerts
import org.openmcx.client.client.McvideoLab.Companion.A
import org.openmcx.client.client.McvideoLab.Companion.ALICE
import org.openmcx.client.client.McvideoLab.Companion.BOB
import org.openmcx.client.client.McvideoLab.Companion.CAROL
import org.openmcx.client.location.LocationService
import org.openmcx.client.mcptt.AhMea
import org.openmcx.client.mcptt.Mea
import org.openmcx.client.mcptt.Meag
import org.openmcx.client.mcptt.Meagc
import org.openmcx.client.mcptt.Meg
import org.openmcx.client.mcptt.Megc
import org.openmcx.client.mcptt.Mepc
import org.openmcx.client.mcptt.Mepp
import org.openmcx.client.mcptt.Miagc
import org.openmcx.client.mcptt.Mig
import org.openmcx.client.mcptt.Migc
import org.openmcx.client.mcptt.Mpea
import org.openmcx.client.mcvideo.EmergencyLocation
import org.openmcx.client.mcvideo.McvideoAuthorisationTest
import org.openmcx.client.mcvideo.McvideoInfo
import org.openmcx.client.mcvideo.McvideoPriority

/** The MCVideo client's emergency and imminent peril states (TS 24.281 §6.2.8, §11.2, annex G), on the wire of a fake SIP core. */
class McvideoPriorityStatesTest {
    private val here = EmergencyLocation(48.0, 2.0)
    private var lab: McvideoLab? = null
    @After fun stop() { lab?.stop() }

    private val all = listOf("allow-emergency-group-call", "allow-imminent-peril-call", "allow-activate-emergency-alert", "allow-cancel-emergency-alert",
        "allow-cancel-group-emergency", "allow-cancel-imminent-peril", "allow-emergency-private-call", "allow-cancel-private-emergency-call",
        "allow-emergency-adhoc-group-call", "allow-imminent-peril-adhoc-group-call", "allow-activate-adhoc-group-emergency-alert",
        "allow-cancel-adhoc-group-emergency-alert")

    private fun lab(without: Set<String> = emptySet(), change: (String) -> String = { it }): McvideoLab {
        val rights = all.associateWith { it !in without }
        return McvideoLab(profile = change(McvideoAuthorisationTest.profile(ALICE, rights))).also { lab = it; it.video.alertLocation = { here } }
    }

    private fun McvideoLab.states(group: String = A) = video.groupStore.of(group)
    private fun receipt(alert: Boolean, emergency: Boolean? = null, clientId: String = "urn:uuid:1", originatedBy: String? = null) =
        McvideoInfo(callingGroupId = A, clientId = clientId, alert = alert, alertReceived = true, emergency = emergency, originatedBy = originatedBy)

    @Test fun names() {
        assertEquals("MVEG 2: in-progress, MVEGC 3: emergency-call-granted, MVPEA 1: no-alert, MVIAG 1: x, AH-MEA 2: y",
            McvideoPriority.names("MEG 2: in-progress, MEGC 3: emergency-call-granted, MPEA 1: no-alert, MIAG 1: x, AH-MEA 2: y"))
        val info = McvideoInfo(clientId = "c", alert = false, alertReceived = true)
        assertEquals(info, McvideoInfo.parse(info.encode()))
    }

    /** V27, §6.2.8.1.1, §6.2.8.1.4: an emergency group call with the user's alert, its location, and the states as it goes and is granted. */
    @Test fun emergencyGroupCallWithAlert() = runBlocking {
        val lab = lab()
        var going: Any? = null
        lab.answer = { if (it.method == "INVITE") going = lab.states(); VideoAnswer() }
        lab.video.groupCall(A, "emergency", alert = true)
        val invite = lab.sent("INVITE").single()
        assertEquals(true to true, lab.info(invite)!!.let { it.emergency to it.alert })
        assertNotNull(lab.part(invite, EmergencyLocation.CONTENT_TYPE))
        assertEquals("mcpttp.15", invite.headers["Resource-Priority"])
        assertTrue("$going", (going as org.openmcx.client.mcptt.GroupPriorityStates).let { it.meg == Meg.CONFIRM_PENDING && it.megc == Megc.REQUESTED && it.mea == Mea.CONFIRM_PENDING })
        assertTrue(lab.states().let { it.meg == Meg.IN_PROGRESS && it.megc == Megc.GRANTED && it.mea == Mea.INITIATED })
        assertTrue(lab.video.inEmergencyState)
        assertEquals(setOf(A), lab.video.alerting.value)
        // §6.2.8.1.17: out of the call the group's emergency and the alert stay.
        lab.video.hangup()
        assertTrue(lab.states().let { it.meg == Meg.IN_PROGRESS && it.megc == Megc.CAPABLE && it.mea == Mea.INITIATED })
    }

    /** V27: without an alert <alert-ind> "false"; one not authorised is left out, the call still made; §6.2.8.1.5: refused. */
    @Test fun emergencyGroupCallRefused() = runBlocking {
        val lab = lab(without = setOf("allow-activate-emergency-alert"))
        lab.answer = { if (it.method == "INVITE") VideoAnswer(403) else VideoAnswer() }
        assertTrue(runCatching { lab.video.groupCall(A, "emergency") }.isFailure)
        assertEquals(false, lab.info(lab.sent("INVITE").last())!!.alert)
        assertTrue(lab.states().let { it.meg == Meg.NO_EMERGENCY && it.megc == Megc.CAPABLE && it.mea == Mea.NO_ALERT })
        assertTrue(runCatching { lab.video.groupCall(A, "emergency", alert = true) }.isFailure)
        assertNull(lab.info(lab.sent("INVITE").last())!!.alert)
        assertNull(lab.part(lab.sent("INVITE").last(), EmergencyLocation.CONTENT_TYPE))
    }

    /** V27, §6.2.8.1.1 NOTE 1, §22.2.2.1.1 15): while the MCVideo emergency state is set, a call the user makes is an emergency call; V28. */
    @Test fun emergencyStateMakesEmergencyCalls() = runBlocking {
        val lab = lab(without = setOf("allow-emergency-adhoc-group-call"))
        lab.video.sendAlert(A, on = true, location = here)
        assertTrue(lab.video.inEmergencyState)
        lab.video.joinChat("sip:chat@mcx.test")
        assertEquals(true to null, lab.info(lab.sent("INVITE").last())!!.let { it.emergency to it.adhocEmergency })
        lab.video.hangup()
        lab.video.adhocCall(listOf(BOB)) // not authorised for an emergency ad hoc call: a normal one
        assertNull(lab.info(lab.sent("INVITE").last())!!.adhocEmergency)
        lab.video.hangup()
        lab.video.privateCall(BOB)
        assertNull(lab.info(lab.sent("INVITE").last())!!.emergency)
        assertEquals("mcpttp.4", lab.sent("INVITE").last().headers["Resource-Priority"])
        lab.video.hangup()
        assertTrue(runCatching { lab.video.clearEmergencyState() }.isFailure) // the alert is outstanding
    }

    /** V28, V35, §9.2.1.2.1.1 12), 13): the group's notified state gives a normal call's Resource-Priority, no indication sent. */
    @Test fun notifiedStatesGiveTheResourcePriority() = runBlocking {
        val lab = lab()
        fun notify(emergency: Boolean? = null, imminent: Boolean? = null) =
            assertEquals(200, lab.message(McvideoInfo(callingUserId = BOB, callingGroupId = A, emergency = emergency, imminentPeril = imminent)))
        suspend fun call(): Triple<String?, Boolean?, Boolean?> {
            lab.video.groupCall(A)
            lab.video.hangup()
            return lab.sent("INVITE").last().let { Triple(it.headers["Resource-Priority"], lab.info(it)!!.emergency, lab.info(it)!!.imminentPeril) }
        }
        notify(imminent = true)
        lab.waitFor("MVIG 2") { lab.states().mig == Mig.IN_PROGRESS }
        assertEquals(Triple("mcpttp.14", null, null), call())
        // §11.2.1.3 3): <emergency-ind> "true" sets MVEG alone.
        notify(emergency = true)
        lab.waitFor("MVEG 2") { lab.states().meg == Meg.IN_PROGRESS }
        assertEquals(Mig.IN_PROGRESS, lab.states().mig)
        assertEquals(Triple("mcpttp.15", null, null), call())
        // §6.2.8.1.9 1): no imminent peril request in the group's emergency state.
        lab.video.groupCall(A, "imminent")
        assertEquals("mcpttp.15" to null, lab.sent("INVITE").last().let { it.headers["Resource-Priority"] to lab.info(it)!!.imminentPeril })
        lab.video.hangup()
        notify(emergency = false, imminent = false)
        lab.waitFor("no state") { lab.states().groupInitial }
        assertEquals("mcpttp.4", call().first)
        // With an <alert-ind> too (V35): the alert and the group's state.
        assertEquals(200, lab.message(McvideoInfo(callingUserId = BOB, callingGroupId = A, emergency = true, alert = true)))
        lab.waitFor("both") { lab.states().meg == Meg.IN_PROGRESS && BOB in lab.video.alerts.value }
    }

    /** V29, §6.2.8.1.13: warning 149 leaves the alert pending, the INFO settles it; V30: and an imminent peril upgrade the emergency took over. */
    @Test fun infoSettlesPendingRequests() = runBlocking {
        val lab = lab()
        lab.answer = { if (it.method == "INVITE") VideoAnswer(warning = "149 SIP INFO request pending") else VideoAnswer() }
        val call = lab.video.groupCall(A, "emergency", alert = true)
        assertEquals(Mea.CONFIRM_PENDING, lab.states().mea)
        assertEquals(200, lab.inDialog("INFO", call.invite!!.callId, McvideoInfo(alert = false)))
        lab.waitFor("MVEA 1") { lab.states().mea == Mea.NO_ALERT }
        lab.video.setPriority(emergency = true, enabled = false)
        assertTrue(lab.states().let { it.meg == Meg.NO_EMERGENCY && it.megc == Megc.CAPABLE })
        assertFalse(lab.video.inEmergencyState)
        lab.video.setPriority(emergency = false, enabled = true)
        assertEquals(Migc.REQUESTED to "normal", lab.states().migc to call.priority)
        lab.inDialog("INFO", call.invite!!.callId, McvideoInfo(emergency = true, imminentPeril = false))
        lab.waitFor("emergency took over") { call.priority == "emergency" && lab.states().let { it.migc == Migc.CAPABLE && it.mig == Mig.NO_IMMINENT_PERIL && it.meg == Meg.IN_PROGRESS } }
    }

    /** V30, §9.2.1.2.1.3 to .5: upgrades and cancellations, granted and refused; §6.2.8.1.3 last case: the own alert with them. */
    @Test fun upgradesAndCancellations() = runBlocking {
        val lab = lab()
        val call = lab.video.groupCall(A)
        lab.video.setPriority(emergency = true, enabled = true, alert = true)
        val up = lab.sent("INVITE").last()
        assertEquals(true, lab.info(up)!!.alert)
        assertNotNull(lab.part(up, EmergencyLocation.CONTENT_TYPE))
        assertTrue(lab.states().let { it.megc == Megc.GRANTED && it.mea == Mea.INITIATED })
        // Refused: "MVEG 2" and, without an <alert-ind>, the alert as it was.
        lab.answer = { if (it.method == "INVITE") VideoAnswer(403) else VideoAnswer() }
        assertTrue(runCatching { lab.video.setPriority(emergency = true, enabled = false, alert = true) }.isFailure)
        assertEquals(false to false, lab.info(lab.sent("INVITE").last())!!.let { it.emergency to it.alert })
        assertTrue(lab.states().let { it.meg == Meg.IN_PROGRESS && it.megc == Megc.GRANTED && it.mea == Mea.INITIATED })
        assertEquals("emergency", call.priority)
        // Accepted: both over.
        lab.answer = { VideoAnswer() }
        lab.video.setPriority(emergency = true, enabled = false, alert = true)
        assertTrue(lab.states().groupInitial && lab.states().mea == Mea.NO_ALERT && !lab.video.inEmergencyState)
        lab.video.setPriority(emergency = false, enabled = true)
        assertTrue(lab.states().let { it.migc == Migc.GRANTED && it.mig == Mig.IN_PROGRESS })
        lab.answer = { if (it.method == "INVITE") VideoAnswer(403, info = McvideoInfo(imminentPeril = true)) else VideoAnswer() }
        assertTrue(runCatching { lab.video.setPriority(emergency = false, enabled = false) }.isFailure)
        assertEquals(Mig.IN_PROGRESS, lab.states().mig)
        lab.answer = { VideoAnswer() }
        lab.video.setPriority(emergency = false, enabled = false)
        assertTrue(lab.states().groupInitial)
    }

    /** V30: an alert the user may not cancel is left, the emergency alone cancelled. */
    @Test fun cancelWithoutTheAlertRight() = runBlocking {
        val lab = lab(without = setOf("allow-cancel-emergency-alert"))
        lab.video.groupCall(A, "emergency", alert = true)
        lab.video.setPriority(emergency = true, enabled = false, alert = true)
        assertNull(lab.info(lab.sent("INVITE").last())!!.alert)
        assertTrue(lab.states().let { it.meg == Meg.NO_EMERGENCY && it.mea == Mea.INITIATED } && lab.video.inEmergencyState)
    }

    /** V30, §6.2.8.1.14: the user's own emergency call cancelled with another user's alert: no emergency state left to make the next call one. */
    @Test fun cancelWithAnotherUsersAlert() = runBlocking {
        val lab = lab()
        lab.message(McvideoInfo(callingUserId = BOB, callingGroupId = A, alert = true))
        lab.waitFor("bob's alert") { BOB in lab.video.alerts.value }
        lab.video.groupCall(A, "emergency")
        lab.video.setPriority(emergency = true, enabled = false, cancelAlertOf = BOB)
        assertEquals(Triple(false, false, BOB), lab.info(lab.sent("INVITE").last())!!.let { Triple(it.emergency, it.alert, it.originatedBy) })
        assertTrue(lab.states().groupInitial && !lab.video.inEmergencyState && lab.video.alerts.value.isEmpty())
        lab.video.hangup()
        lab.video.groupCall(A, "imminent")
        assertEquals(null to true, lab.info(lab.sent("INVITE").last())!!.let { it.emergency to it.imminentPeril })
    }

    /** V31, §9.2.1.2.1.6: indications in the call move the states; the canceller's own alert leaves without <originated-by>, ours with it. */
    @Test fun indicationsInTheCall() = runBlocking {
        val lab = lab()
        val call = lab.video.groupCall(A)
        val id = call.invite!!.callId
        lab.video.sendAlert(A, on = true, location = here)
        assertEquals(200, lab.inDialog("INVITE", id, McvideoInfo(callingUserId = BOB, callingGroupId = A, emergency = true, alert = true)))
        lab.waitFor("emergency") { lab.states().meg == Meg.IN_PROGRESS && BOB in lab.video.alerts.value && call.priority == "emergency" }
        assertEquals(200, lab.inDialog("INVITE", id, McvideoInfo(callingUserId = BOB, callingGroupId = A, emergency = false, alert = false)))
        lab.waitFor("over") { lab.states().meg == Meg.NO_EMERGENCY && lab.video.alerts.value.isEmpty() }
        assertEquals(Mea.INITIATED, lab.states().mea)
        lab.inDialog("INVITE", id, McvideoInfo(callingUserId = BOB, callingGroupId = A, emergency = false, alert = false, originatedBy = ALICE))
        lab.waitFor("own alert over") { lab.states().mea == Mea.NO_ALERT && !lab.video.inEmergencyState }
    }

    /** V33, §6.2.8.3: an emergency private call with its alert, refused, granted and cancelled; §6.2.8.3.7 its INFO. */
    @Test fun emergencyPrivateCall() = runBlocking {
        val lab = lab { it.replace("</Common>", "</Common><OnNetwork index=\"1\"><PrivateEmergencyAlert><entry entry-info=\"LocallyDetermined\"/></PrivateEmergencyAlert></OnNetwork>") }
        lab.answer = { if (it.method == "INVITE") VideoAnswer(403) else VideoAnswer() }
        assertTrue(runCatching { lab.video.privateCall(BOB, emergency = true, alert = true) }.isFailure)
        assertEquals(Triple(Mepc.CAPABLE, Mepp.NO_EMERGENCY, Mpea.NO_ALERT), lab.video.history.last().privateStates.let { Triple(it.mepc, it.mepp, it.mpea) })
        lab.answer = { if (it.method == "INVITE") VideoAnswer(warning = "149 SIP INFO request pending") else VideoAnswer() }
        val call = lab.video.privateCall(BOB, emergency = true, alert = true)
        val invite = lab.sent("INVITE").last()
        assertEquals(true to true, lab.info(invite)!!.let { it.emergency to it.alert })
        assertNotNull(lab.part(invite, EmergencyLocation.CONTENT_TYPE))
        assertEquals(Triple(Mepc.GRANTED, Mepp.IN_PROGRESS, Mpea.CONFIRM_PENDING), call.privateStates.let { Triple(it.mepc, it.mepp, it.mpea) })
        lab.inDialog("INFO", call.invite!!.callId, McvideoInfo(alert = true))
        lab.waitFor("MVPEA 3") { call.privateStates.mpea == Mpea.INITIATED }
        lab.answer = { VideoAnswer() }
        lab.video.setPriority(emergency = true, enabled = false, alert = true)
        assertEquals(false to false, lab.info(lab.sent("INVITE").last())!!.let { it.emergency to it.alert })
        assertEquals(Triple(Mepc.CAPABLE, Mepp.NO_EMERGENCY, Mpea.NO_ALERT), call.privateStates.let { Triple(it.mepc, it.mepp, it.mpea) })
        assertFalse(lab.video.inEmergencyState)
        lab.inDialog("INVITE", call.invite!!.callId, McvideoInfo(sessionType = "private", callingUserId = BOB, emergency = true))
        lab.waitFor("MVEPP 2") { call.privateStates.mepp == Mepp.IN_PROGRESS }
    }

    /** V33, §6.2.8.3.1.3: a private alert without its target entry is not sent; §6.2.8.3.6 5): asking to cancel one clears the emergency state. */
    @Test fun privateAlertNeedsItsEntry() = runBlocking {
        val lab = lab()
        val call = lab.video.privateCall(BOB, emergency = true, alert = true)
        assertNull(lab.info(lab.sent("INVITE").last())!!.alert)
        assertEquals(Mpea.NO_ALERT, call.privateStates.mpea)
        val step = McvideoPriority.privateCancelRequested(org.openmcx.client.mcptt.PrivatePriorityStates(Mepc.GRANTED, Mepp.IN_PROGRESS, Mpea.INITIATED),
            alertAsked = true, cancelAlert = false, own = true)
        assertEquals(false, step.mes)
        assertEquals(Mpea.INITIATED, step.states.mpea)
    }

    /** V32, §6.2.8.1.17, §6.2.8.1.18: a call that ends while its request is pending. */
    @Test fun releasedWhilePending() = runBlocking {
        val lab = lab()
        val s = org.openmcx.client.mcptt.GroupPriorityStates(Meg.CONFIRM_PENDING, Megc.REQUESTED, mea = Mea.CONFIRM_PENDING)
        val call = lab.video.groupCall(A)
        lab.video.groupStore.update(A) { s }
        lab.video.hangup()
        assertTrue(lab.states().groupInitial && lab.states().mea == Mea.NO_ALERT)
        assertEquals("released", call.state)
    }

    /** V34, §11.2.1.1, §11.2.1.2: the alert's states; its cancellation ends with the receipt, not its 2xx. */
    @Test fun alertEndsWithTheReceipt() = runBlocking {
        val lab = lab()
        lab.video.sendAlert(A, on = true, location = here)
        assertEquals(Mea.INITIATED to true, lab.states().mea to lab.video.inEmergencyState)
        lab.video.sendAlert(A, on = false)
        assertEquals(Mea.CANCEL_PENDING to setOf(A), lab.states().mea to lab.video.alerting.value)
        assertEquals(403, lab.message(receipt(false, clientId = "urn:uuid:other")))
        assertEquals(Mea.CANCEL_PENDING, lab.states().mea)
        assertEquals(200, lab.message(receipt(true)))
        lab.waitFor("MVEA 3") { lab.states().mea == Mea.INITIATED }
        lab.video.sendAlert(A, on = false)
        assertEquals(200, lab.message(receipt(false)))
        lab.waitFor("MVEA 1") { lab.states().mea == Mea.NO_ALERT && !lab.video.inEmergencyState }
        // Refused: the alert's 4xx "MVEA 1" with the emergency state left set; its cancellation's "MVEA 3".
        lab.answer = { if (it.method == "MESSAGE") VideoAnswer(403) else VideoAnswer() }
        assertTrue(runCatching { lab.video.sendAlert(A, on = true, location = here) }.isFailure)
        assertEquals(Mea.NO_ALERT to true, lab.states().mea to lab.video.inEmergencyState)
        lab.video.clearEmergencyState()
        assertFalse(lab.video.inEmergencyState)
        assertTrue(runCatching { lab.video.sendAlert(A, on = false) }.isFailure)
        assertEquals(Mea.INITIATED, lab.states().mea)
    }

    /** V26, §11.2.1.2 4) c), 5): another user's alert, with the group's emergency; dropped with the receipt, our own alert untouched. */
    @Test fun anotherUsersAlertEndsWithTheReceipt() = runBlocking {
        val lab = lab()
        lab.video.sendAlert(A, on = true, location = here)
        lab.message(McvideoInfo(callingUserId = BOB, callingGroupId = A, alert = true, emergency = true))
        lab.waitFor("bob's alert") { BOB in lab.video.alerts.value && lab.states().meg == Meg.IN_PROGRESS }
        lab.video.sendAlert(A, on = false, originatedBy = BOB, cancelEmergency = true)
        assertEquals(Triple(false, false, BOB), lab.info(lab.sent("MESSAGE").last())!!.let { Triple(it.alert, it.emergency, it.originatedBy) })
        assertTrue(BOB in lab.video.alerts.value)
        lab.message(receipt(false, emergency = false, originatedBy = BOB))
        lab.waitFor("gone") { lab.video.alerts.value.isEmpty() && lab.states().meg == Meg.NO_EMERGENCY }
        assertEquals(Mea.INITIATED to true, lab.states().mea to lab.video.inEmergencyState)
    }

    /** V26: <emergency-ind> only with the right; the alert's cancellation goes without it. */
    @Test fun emergencyCancelNeedsTheRight() = runBlocking {
        val lab = lab(without = setOf("allow-cancel-group-emergency"))
        lab.video.sendAlert(A, on = false, cancelEmergency = true)
        assertEquals(false to null, lab.info(lab.sent("MESSAGE").single())!!.let { it.alert to it.emergency })
        assertTrue(lab.video.lastRefusal!!.contains("allow-cancel-group-emergency"))
    }

    /** V36, §12.1A.1.1 to .3: the ad hoc alert's states, its cancellation settled by the receipt; another user's alert cancelled. */
    @Test fun adhocAlertStates() = runBlocking {
        val lab = lab()
        val alerts = EmergencyAlerts(lab.client, LocationService.MCVIDEO, "sip:mcvideo@mcx.test", ALICE)
        alerts.authoriseAdhoc = { lab.video.authoriseAdhocAlert(it) }
        lab.video.groupStore = alerts.groupStore
        lab.client.handlers.add(0, alerts)
        val group = "sip:adhoc@mcx.test"
        lab.answer = { if (it.method == "MESSAGE") VideoAnswer(info = McvideoInfo(callingGroupId = group)) else VideoAnswer() }
        alerts.sendAdhoc("affiliated:$A", here)
        assertTrue(alerts.adhocAlertState.value == AhMea.INITIATED && lab.video.inEmergencyState)
        alerts.cancelAdhoc()
        assertEquals(AhMea.CANCEL_PENDING, alerts.adhocAlertState.value)
        assertNotNull(alerts.adhoc.value)
        fun receipt(id: String) = McvideoInfo(callingGroupId = group, clientId = id, adhocAlert = false, adhocAlertReceived = true)
        assertEquals(403, lab.message(receipt("urn:uuid:other")))
        assertEquals(AhMea.CANCEL_PENDING, alerts.adhocAlertState.value)
        assertEquals(200, lab.message(receipt("urn:uuid:1")))
        lab.waitFor("AH-MEA 1") { alerts.adhocAlertState.value == AhMea.NO_ALERT && alerts.adhoc.value == null && !lab.video.inEmergencyState }
        alerts.cancelAdhoc(CAROL, group)
        assertEquals(Triple(false, CAROL, group), lab.info(lab.sent("MESSAGE").last())!!.let { Triple(it.adhocAlert, it.originatedBy, it.requestUri) })
    }

    /** V37, §6.2.8.1.19 to .25: an ad hoc group call's states. */
    @Test fun adhocCallStates() = runBlocking {
        val lab = lab()
        lab.answer = { if (it.method == "INVITE") VideoAnswer(403) else VideoAnswer() }
        assertTrue(runCatching { lab.video.adhocCall(listOf(BOB), priority = "imminent") }.isFailure)
        assertEquals(Miagc.CAPABLE, lab.video.history.last().adhocStates.miagc)
        lab.answer = { if (it.method == "INVITE") VideoAnswer(info = McvideoInfo(callingGroupId = "sip:adhoc@mcx.test")) else VideoAnswer() }
        val call = lab.video.adhocCall(listOf(BOB), priority = "emergency")
        assertEquals(Meagc.GRANTED to Meag.IN_PROGRESS, call.adhocStates.meagc to call.adhocStates.meag)
        assertTrue(lab.video.inEmergencyState)
        assertTrue(lab.video.groupStore.all.value.isEmpty())
        lab.video.hangup(releaseForAll = true)
        assertEquals(Meagc.CAPABLE to Meag.NO_EMERGENCY, call.adhocStates.meagc to call.adhocStates.meag)
        assertFalse(lab.video.inEmergencyState)
    }
}
