//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.alert.EmergencyAlerts
import org.openmcx.client.idms.Tokens
import org.openmcx.client.body.Multipart
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.location.LocationService
import org.openmcx.client.mcdata.McdataInfo
import org.openmcx.client.mcdata.McdataProfile
import org.openmcx.client.mcdata.sendAdhoc
import org.openmcx.client.mcptt.AhMea
import org.openmcx.client.mcvideo.EmergencyLocation
import org.openmcx.client.sip.SipRequest

/** The MCData ad hoc group emergency alert (TS 24.282 §16.2A.1) at the client, on the wire of a fake SIP core. */
class McdataAdhocAlertTest {
    private val alice = "sip:alice.mcdata@mcx.test"
    private val bob = "sip:bob.mcdata@mcx.test"
    private val psi = "sip:mcdata@mcx.test"
    private val adhocGroup = "sip:adhoc-1@mcx.test"
    private val where = EmergencyLocation(48.0, 2.0)
    private val cores = java.util.concurrent.CopyOnWriteArrayList<FakeSipCore>()
    private var refuse = false

    private val config = ClientConfig.parse("""{
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "mcdata": {"user_id": "$alice", "psi": "$psi", "groups": []},
        "media": {"port_range": [20000, 20400], "amr_wb_mode": 2}}""")
    private val noHttp = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) =
            HttpResponse(404, emptyMap(), ByteArray(0))
    }
    private val client = McxClient(CoroutineScope(SupervisorJob() + Dispatchers.Default), config, noHttp,
        connector = { _, _ -> FakeSipCore(statusFor = { if (refuse && it.method == "MESSAGE") 403 else null }).also { cores += it } })
    private val alerts = EmergencyAlerts(client, LocationService.MCDATA, psi, alice)

    private fun start() {
        client.tokens = Tokens(accessToken = "AT", idToken = "ID", expiresAt = System.currentTimeMillis() / 1000 + 3600,
            mcpttId = null, mcdataId = alice, mcvideoId = null, sipUri = null, clientId = null, refreshToken = "RT", nonce = "n")
        client.serviceProtection = mapOf("mcdata" to (false to false))
        client.handlers.add(0, alerts)
        client.start()
        waitFor("ready") { client.status.value.phase == "ready" }
    }
    @After fun stop() { client.stop() }

    private fun waitFor(what: String, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + 10_000
        while (!condition()) { if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what"); Thread.sleep(20) }
    }
    private fun sent(): List<SipRequest> = cores.last().requests.filter { it.method == "MESSAGE" }
    private fun SipRequest.part(type: String) = Multipart.parse(contentType, body).firstOrNull { it.mediaType == type }?.text
    private fun SipRequest.info() = McdataInfo.parse(part(McdataInfo.CONTENT_TYPE)!!)
    private fun fromServer(info: McdataInfo) {
        cores.last().message(McdataInfo.CONTENT_TYPE, info.encode(), from = psi)
        assertEquals(200, cores.last().answers.poll(5, java.util.concurrent.TimeUnit.SECONDS)?.status)
    }
    private fun receipt(on: Boolean?, group: String = adhocGroup, criteria: String? = null) =
        McdataInfo(requestUri = alice, callingGroupId = group, clientId = "urn:uuid:1", adhocAlert = on, adhocAlertReceived = true, participantCriteria = criteria)

    private fun raise() = runBlocking {
        alerts.sendAdhoc("affiliated:sip:operations@mcx.test", where)
        fromServer(receipt(true))
        waitFor("the receipt") { alerts.adhoc.value?.group == adhocGroup }
    }

    /** Annex D.1.2: the elements are in <anyExt>. */
    @Test fun elementsRoundTrip() {
        val info = McdataInfo(adhocAlert = true, adhocAlertReceived = false, adhocInformation = "x", adhocAlertGroup = true)
        assertTrue(info.encode().substringAfter("<anyExt>").contains("adhoc-alert-ind-rcvd"))
        assertEquals(info, McdataInfo.parse(info.encode()))
    }

    /** §16.2A.1.1, §16.2A.1.2: the alert, its group from the receipt, its cancellation and the receipt of that. */
    @Test fun raisedAndCancelled() = runBlocking {
        start()
        assertTrue(runCatching { alerts.sendAdhoc("affiliated:x", null) }.isFailure) // 5): it carries the location
        assertTrue(sent().isEmpty())
        alerts.sendAdhoc("affiliated:x", where)
        val alert = sent().single()
        assertEquals(psi, alert.uri)
        assertEquals(Icsi.MCDATA, alert.headers["P-Preferred-Service"])
        assertEquals(true, alert.info().adhocAlert)
        assertNull(alert.info().alert)
        assertEquals("affiliated:x", alert.info().participantCriteria)
        assertEquals("urn:uuid:1", alert.info().clientId)
        assertTrue(alert.part(LocationService.MCDATA.mime)!!.contains("ReportType=\"Emergency\""))
        assertEquals(AhMea.INITIATED, alerts.adhocAlertState.value)
        assertTrue(alerts.inEmergencyState())
        assertNull(alerts.adhocAlertGroup()) // not known yet
        fromServer(receipt(true))
        waitFor("the group") { alerts.adhoc.value?.group == adhocGroup }
        assertEquals("affiliated:x", alerts.adhoc.value!!.criteria)
        assertEquals(adhocGroup, alerts.adhocAlertGroup())
        alerts.cancelAdhoc()
        val cancel = sent().last().info()
        assertEquals(false, cancel.adhocAlert)
        assertEquals(adhocGroup, cancel.requestUri)
        assertNull(cancel.originatedBy)
        assertEquals(AhMea.CANCEL_PENDING, alerts.adhocAlertState.value)
        fromServer(receipt(false))
        waitFor("ended") { alerts.adhoc.value == null }
        assertEquals(AhMea.NO_ALERT, alerts.adhocAlertState.value)
        assertTrue(!alerts.inEmergencyState())
    }

    /** §16.2A.1.1 (4xx): "AH-MEA 1", the emergency state left set; §6.2.8.1.19: an unauthorised request is not sent. */
    @Test fun refusedOrNotAuthorised() = runBlocking {
        start()
        client.mcdataProfile = McdataProfile()
        assertTrue(runCatching { alerts.sendAdhoc("affiliated:x", where) }.isFailure)
        assertTrue(sent().isEmpty())
        client.mcdataProfile = McdataProfile(actions = setOf("allow-activate-adhoc-group-emergency-alert"))
        refuse = true
        assertTrue(runCatching { alerts.sendAdhoc("affiliated:x", where) }.isFailure)
        assertEquals(AhMea.NO_ALERT, alerts.adhocAlertState.value)
        assertTrue(alerts.inEmergencyState())
        refuse = false
        raise()
        val before = sent().size
        assertTrue(runCatching { alerts.cancelAdhoc() }.isFailure)
        assertTrue(runCatching { alerts.cancelAdhoc(bob, "sip:g@mcx.test") }.isFailure)
        assertEquals(before, sent().size)
    }

    /** §16.2A.1.4, §16.2A.1.5: the criteria modified; the response MESSAGE has the group and criteria, no <adhoc-alert-ind>. */
    @Test fun criteriaModified() = runBlocking {
        start()
        raise()
        alerts.modifyAdhoc("member:y", where)
        val m = sent().last()
        assertEquals("ad-hoc-emergency-alert-participant-criteria-modification", m.info().requestType)
        assertEquals(adhocGroup, m.info().requestUri)
        assertEquals(true, m.info().adhocAlert)
        assertEquals("member:y", m.info().participantCriteria)
        assertNotNull(m.part(LocationService.MCDATA.mime))
        fromServer(receipt(null, "sip:adhoc-2@mcx.test", "member:y"))
        waitFor("the new group") { alerts.adhoc.value?.group == "sip:adhoc-2@mcx.test" }
        assertEquals("member:y", alerts.adhoc.value!!.criteria)
        assertEquals(AhMea.INITIATED, alerts.adhocAlertState.value)
    }

    /** §16.2A.1.3, §16.2A.1.2 4)e): another user's alert, its cancellation by this user leaving this user's own alert up. */
    @Test fun anotherUsersAlert() = runBlocking {
        start()
        raise()
        val theirs = "sip:adhoc-9@mcx.test"
        // The server's notification has <alert-ind> as well: it is the ad hoc alert, not a group alert.
        fromServer(McdataInfo(callingUserId = bob, callingGroupId = theirs, alert = true, adhocAlert = true, participantCriteria = "c"))
        waitFor("bob's alert") { alerts.alerts.value.values.singleOrNull()?.let { it.adhoc && it.user == bob && it.group == theirs } == true }
        assertEquals(adhocGroup, alerts.adhocAlertGroup()) // the own alert's first
        alerts.cancelAdhoc(bob)
        assertEquals(bob, sent().last().info().originatedBy)
        assertEquals(theirs, sent().last().info().requestUri)
        waitFor("withdrawn") { alerts.alerts.value.isEmpty() }
        fromServer(receipt(false, theirs))
        Thread.sleep(200)
        assertEquals(adhocGroup, alerts.adhoc.value?.group)
        assertEquals(AhMea.INITIATED, alerts.adhocAlertState.value)
        // §16.2A.1.3 2)b): this user's alert cancelled by an authorised user.
        fromServer(McdataInfo(callingUserId = bob, callingGroupId = adhocGroup, adhocAlert = false, originatedBy = alice))
        waitFor("own alert cancelled") { alerts.adhoc.value == null }
        assertEquals(AhMea.NO_ALERT, alerts.adhocAlertState.value)
    }

    /**
     * §9.2.2.2.1 3A) has no check of <allow-adhoc-group-data-comn-support>: the signalling plane's ad hoc SDS is sent whatever
     * it says, the media plane's (§24.2.2.1.1 p1) is not.
     */
    @Test fun theSignallingPlaneNeedsNoServiceConfiguration() = runBlocking {
        start()
        client.mcdataAdhocSupported = false
        val sds = org.openmcx.client.mcdata.McdataService(client)
        sds.media = org.openmcx.client.mcdata.McdataMediaService(client.scope, org.openmcx.client.mcdata.ClientMediaPeer(client), sds,
            org.openmcx.client.msrp.SocketMsrpConnector())
        sds.sendAdhoc(org.openmcx.client.mcdata.AdhocTarget(listOf(bob)), "short")
        assertEquals("ad-hoc-group-sds", sent().single().info().requestType)
        val error = runCatching { sds.sendAdhoc(org.openmcx.client.mcdata.AdhocTarget(listOf(bob)), "x".repeat(100_000)) }.exceptionOrNull()
        assertTrue("$error", error!!.message!!.contains("allow-adhoc-group-data-comn-support"))
        assertTrue(cores.last().requests.none { it.method == "INVITE" })
    }

    /** §8.2.7 (D40): the subscription to a group's dynamic data, and the data of its NOTIFY. */
    @Test fun groupDynamicData() = runBlocking {
        start()
        val group = "sip:operations@mcx.test"
        val p = client.dataProcedures!!
        p.gddSubscribe(group)
        val subscribe = cores.last().requests.last { it.method == "SUBSCRIBE" && it.headers["Event"] == "presence" }
        assertEquals(psi, subscribe.uri)
        assertEquals(group, subscribe.info().requestUri)
        assertEquals(Icsi.MCDATA, subscribe.headers["P-Preferred-Service"])
        assertEquals("4294967295", subscribe.headers["Expires"])
        assertTrue(subscribe.part("application/simple-filter+xml")!!.contains("mcdataPI10"))
        cores.last().notify(subscribe, "presence", "active;expires=3600", "application/pidf+xml", """<?xml version="1.0"?>
            <presence xmlns="urn:ietf:params:xml:ns:pidf" xmlns:mcdataPI10="urn:3gpp:ns:mcdataPresInfo:1.0" entity="$group">
            <tuple id="$bob"><status><mcdataPI10:affiliation client="urn:uuid:b"/><mcdataPI10:functionalAlias functionalAliasID="sip:fa@x"/></status></tuple></presence>""")
        waitFor("the data") { p.state.value.groupDynamicData[group]?.data?.members?.singleOrNull()?.id == bob }
        assertEquals(listOf("sip:fa@x"), p.state.value.groupDynamicData[group]!!.data!!.members.single().functionalAliases)
        // The MCPTT and MCVideo settings procedures are not MCData's.
        assertNull(client.proceduresOf(org.openmcx.client.body.McService.MCDATA))
    }

    /** §9.2.2.2.1 3A) (D29): an ad hoc SDS that follows the ad hoc alert names its group, with neither list nor criteria. */
    @Test fun anSdsOnTheAlertsGroup() = runBlocking {
        start()
        val sds = org.openmcx.client.mcdata.McdataService(client)
        sds.adhocAlertGroup = { alerts.adhocAlertGroup() }
        val target = org.openmcx.client.mcdata.AdhocTarget.parse("alert")
        assertTrue(runCatching { sds.sendAdhoc(target, "help") }.isFailure)
        raise()
        sds.sendAdhoc(target, "help")
        val info = sent().last().info()
        assertEquals("ad-hoc-group-sds", info.requestType)
        assertEquals(adhocGroup, info.requestUri)
        assertEquals(true, info.adhocAlertGroup)
        assertNull(info.participantCriteria)
        assertNull(sent().last().part(org.openmcx.client.body.ResourceLists.CONTENT_TYPE))
    }
}
