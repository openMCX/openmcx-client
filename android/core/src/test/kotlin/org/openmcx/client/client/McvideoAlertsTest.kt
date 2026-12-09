//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.alert.EmergencyAlerts
import org.openmcx.client.client.McvideoLab.Companion.A
import org.openmcx.client.client.McvideoLab.Companion.ALICE
import org.openmcx.client.location.LocationService
import org.openmcx.client.mcvideo.EmergencyLocation
import org.openmcx.client.mcvideo.McvideoInfo

/** The MCVideo emergency alert (TS 24.281 §11.2) and ad hoc group emergency alert (§12.1A) at the client, on the wire of a fake SIP core. */
class McvideoAlertsTest {
    private var lab: McvideoLab? = null
    private fun lab(vararg rights: String) = McvideoLab(rights.associateWith { true }).also { lab = it }
    @After fun stop() { lab?.stop() }

    /**
     * §11.2.1.1 5), 6) and §12.1A.1.1 5) with §6.2.9.1: the location information configured for the alert is what it
     * carries; a configuration that asks for no coordinate needs no position, and only without either is it refused.
     */
    @Test fun configuredReportNeedsNoPosition() = runBlocking {
        val lab = lab("allow-activate-emergency-alert")
        val alerts = EmergencyAlerts(lab.client, LocationService.MCVIDEO, "sip:mcvideo@mcx.test", ALICE)
        for (attempt in listOf<suspend () -> Unit>({ lab.video.sendAlert(A, on = true) }, { alerts.sendAdhoc("affiliated:$A", null) })) {
            assertTrue(runCatching { attempt() }.exceptionOrNull()?.message!!.contains("location"))
            assertTrue(lab.sent("MESSAGE").isEmpty())
        }
        val report = "<location-info xmlns=\"urn:3gpp:ns:mcvideoLocationInfo:1.0\"><Report ReportType=\"Emergency\"><CurrentLocation/></Report></location-info>"
        lab.video.emergencyReport = { report }
        alerts.emergencyReport = { report }
        lab.answer = { VideoAnswer(info = McvideoInfo(callingGroupId = "sip:adhoc@mcx.test")) }
        lab.video.sendAlert(A, on = true)
        assertEquals(report, lab.part(lab.sent("MESSAGE").last(), EmergencyLocation.CONTENT_TYPE))
        alerts.sendAdhoc("affiliated:$A", null)
        alerts.modifyAdhoc("member:$A", null)
        assertEquals(3, lab.sent("MESSAGE").size)
        lab.sent("MESSAGE").drop(1).forEach { assertEquals(report, lab.part(it, EmergencyLocation.CONTENT_TYPE)) }
    }

    /**
     * §12.1A.1.5: the server's response MESSAGE to this user's criteria modification (<adhoc-alert-ind-rcvd> "true" and
     * <resp-type> "ad-hoc-emergency-alert-participant-criteria-modification", no <adhoc-alert-ind>): the ad hoc group and
     * the criteria stored (1)) and the MESSAGE answered 200 (OK) (3)).
     */
    @Test fun criteriaModificationResponseAnswered() = runBlocking {
        val lab = lab("allow-activate-adhoc-group-emergency-alert")
        val alerts = EmergencyAlerts(lab.client, LocationService.MCVIDEO, "sip:mcvideo@mcx.test", ALICE)
        lab.client.handlers.add(0, alerts)
        lab.core.answers.clear()
        assertEquals(200, lab.message(McvideoInfo(requestUri = ALICE, callingGroupId = "sip:adhoc-7@mcx.test",
            clientId = lab.client.config.clientId, participantCriteria = "member:$A", adhocAlertReceived = true,
            respType = "ad-hoc-emergency-alert-participant-criteria-modification")))
        lab.waitFor("criteria stored") { alerts.adhoc.value != null }
        assertEquals("sip:adhoc-7@mcx.test", alerts.adhoc.value?.group)
        assertEquals("member:$A", alerts.adhoc.value?.criteria)
    }
}
