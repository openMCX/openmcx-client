//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.schema

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Affiliation
import org.openmcx.client.body.AffiliationCommand
import org.openmcx.client.body.GroupDynamicData
import org.openmcx.client.body.McService
import org.openmcx.client.body.PocSettings
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.body.SimpleFilter
import org.openmcx.client.location.Area
import org.openmcx.client.location.Configuration
import org.openmcx.client.location.Current
import org.openmcx.client.location.Dimension
import org.openmcx.client.location.Event
import org.openmcx.client.location.Filter
import org.openmcx.client.location.LocationInfo
import org.openmcx.client.location.LocationService
import org.openmcx.client.location.Point
import org.openmcx.client.location.Report
import org.openmcx.client.location.Request
import org.openmcx.client.location.Requested
import org.openmcx.client.location.Trigger
import org.openmcx.client.mcdata.McdataInfo
import org.openmcx.client.mcptt.FunctionalAliasPidf
import org.openmcx.client.mcvideo.EmergencyLocation
import org.openmcx.client.mcvideo.McvideoInfo
import org.openmcx.client.security.XmlProtection
import java.lang.reflect.Modifier

/**
 * The XML bodies of MCVideo (TS 24.281 annex F) and MCData (TS 24.282 annex D) as the encoders write them, against the
 * schemas ([Schemas]). Of the presence extensions of the two services (mcvideoPresInfo, mcdataPresInfo and their
 * functional alias counterparts), the group store control and signed bodies no schema is held: the document around
 * them is checked.
 */
class BodySchemaTest {
    private val user = "sip:alice@mcx.test"
    private val group = "sip:fire&rescue@mcx.test"
    private val client = "urn:uuid:8f3a7c52-0d0e-4c8e-9d6f-1b2c3d4e5f60"

    private fun valid(what: String, xml: String) {
        val errors = Schemas.errors(xml)
        assertTrue("$what: $errors\n$xml", errors.isEmpty())
    }

    /** The properties of [type] none of [bodies] has, so that one added later is not left out here. */
    private fun unused(type: Class<*>, bodies: List<Any>) = type.declaredFields.filter { !Modifier.isStatic(it.modifiers) }
        .onEach { it.isAccessible = true }.filter { f -> bodies.all { f.get(it) == null } }.map { it.name }

    private val videoInfos = listOf(
        McvideoInfo(accessToken = "a.b.c", sessionType = "chat", requestUri = group, callingUserId = user, calledPartyId = user, callingGroupId = group,
            clientId = client, emergency = true, alert = false, imminentPeril = true, alertReceived = true, originatedBy = user,
            videoPullUrl = "https://video.mcx.test/1?a=b&c=d", associatedGroupId = group),
        McvideoInfo(sessionType = "ambient-viewing", ambientViewingType = "remote-init", functionalAlias = user, callToFunctionalAlias = true, calledFunctionalAlias = user),
        McvideoInfo(sessionType = "ambient-viewing", ambientViewingType = "local-init", releaseReason = "call-request-for-viewed-to-client"),
        McvideoInfo(sessionType = "adhoc", participantCriteria = "a,b", adhocEmergency = true, endToEndSecurity = true, preconfiguredGroupId = group,
            adhocAlert = true, adhocAlertReceived = true),
        McvideoInfo(associatedGroupId = group, originatedBy = user, emergencyAlertArea = true, groupGeoArea = false),
        McvideoInfo(requestUri = user, clientId = client, reqType = "functional-alias-status-determination"),
        McvideoInfo(clientId = client, requestType = "fa-group-binding-req", binding = true, bindingAlias = user, unbindingAlias = user),
        McvideoInfo(requestUri = group, requestType = "group-selection-change-request", affiliationRequired = true),
        McvideoInfo(requestUri = group, responseType = "group-selection-change-response", groupChangeOutcome = "success"),
        McvideoInfo(responseType = "group-selection-change-response", groupChangeOutcome = "fail"),
        // §12.1A.1.5 and §22.2.7.1: the server's criteria modification response and ad hoc call redirection (the test labs send them).
        McvideoInfo(requestUri = user, callingGroupId = group, clientId = client, participantCriteria = "a,b", adhocAlertReceived = true,
            respType = "ad-hoc-emergency-alert-participant-criteria-modification"),
        McvideoInfo(requestUri = user, callingGroupId = group, partnerId = user, primaryId = user, forwardingReason = "migrated"),
    )

    @Test fun mcvideoInfo() {
        videoInfos.forEach { valid("$it", it.encode()) }
        // Received only (§13.2.3.2.3).
        assertEquals(listOf("videoPushUrl"), unused(McvideoInfo::class.java, videoInfos))
    }

    private val dataInfos = listOf("establish-request", "establish-success", "establish-fail", "terminate-request", "terminated").map { McdataInfo(communicationState = it) } + listOf(
        McdataInfo(accessToken = "a.b.c", requestType = "group-sds", requestUri = group, callingUserId = user, calledPartyId = user, callingGroupId = group,
            clientId = client, alert = true, originatedBy = user, controllerPsi = "sip:psi@mcx.test"),
        McdataInfo(alertReceived = true, associatedGroupId = group, emergencyAlertArea = true, groupGeoArea = false, usedPriority = 3, userRequestedPriority = 0),
        McdataInfo(callToFunctionalAlias = true, functionalAlias = user, calledFunctionalAlias = user, emergency = true, imminentPeril = false),
        McdataInfo(preEstablishedSession = true),
        McdataInfo(storeAllPrivate = true, storeAllGroup = false, storeSpecificPrivate = "enable", storeSpecificGroup = "disable"),
        McdataInfo(requestType = "ad-hoc-group-sds", participantCriteria = "a,b"),
        McdataInfo(adhocAlert = true, adhocAlertReceived = false, adhocInformation = "a < b", adhocAlertGroup = true),
        // TS 24.282 clause 24.1, annex D.1 <anyExt>: the end-to-end security of an ad hoc group.
        McdataInfo(requestType = "adhoc-group-sds-session", endToEndSecurity = true, preconfiguredGroup = group),
    )

    @Test fun mcdataInfo() {
        dataInfos.forEach { valid("$it", it.encode()) }
        assertEquals(emptyList<String>(), unused(McdataInfo::class.java, dataInfos))
    }

    private val services = listOf(LocationService.MCVIDEO, LocationService.MCDATA)
    private val point = Point(encoded(-12), 0x800000, altitude = -120, horizontalAccuracy = 127, verticalAccuracy = 0)
    private fun encoded(degrees: Int) = org.openmcx.client.location.encodeLatitude(degrees.toDouble())
    private val cell = "001001" + "01".repeat(14)
    private val nrCell = "001001" + "01".repeat(18)
    private val current = Current(servingEcgi = cell, neighbouringEcgi = listOf(cell, cell), mbmsSa = "65535", mbsfn = "255", coordinate = point,
        servingNcgi = nrCell, neighbouringNcgi = listOf(nrCell), mbsfsa = "00A1B2", timestamp = "2026-12-08T10:11:12Z", functionalAlias = user)

    @Test fun locationReportsAndRequests() {
        for (s in services) {
            valid("$s report", LocationInfo.reportXml(Report("r1", false, listOf("a", "b"), user, current), s))
            valid("$s emergency report", LocationInfo.reportXml(Report(emergency = true), s))
            valid("$s bearing", LocationInfo.reportXml(Report(location = Current(bearingSpeed = "00112233445566")), s))
            valid("$s emergency alert", EmergencyLocation(-33.5, -70.1).encode(s))
            valid("$s request", LocationInfo.requestXml(Request("q1"), s))
            valid("$s request with a filter", LocationInfo.requestXml(Request("q<1", refresh = true, filter = Filter("area 1", false)), s))
        }
        assertEquals(emptyList<String>(), unused(Current::class.java, listOf(current.copy(bearingSpeed = ""))))
    }

    @Test fun locationConfigurations() {
        val requested = Requested(true, true, true, true, true, true, true, true, true, 5)
        val polygon = Area(polygon = listOf(point, point, point), innerBorder = 3, outerBorder = 4)
        val arc = Area(center = Point.at(1.0, 2.0), radius = 100, offsetAngle = 10, includedAngle = 20)
        val radio = listOf(Dimension.CELL to cell, Dimension.NR_CELL to nrCell, Dimension.TRACKING_AREA to "001001" + "01".repeat(8), Dimension.PLMN to "001001")
            .flatMap { (d, v) -> listOf(Trigger.Kind.AnyChange, Trigger.Kind.Enter, Trigger.Kind.Exit).map { Trigger(it, "$d$it", d, v) } }
            .filter { it.dimension != Dimension.NR_CELL || it.kind != Trigger.Kind.AnyChange }
        val triggers = radio + Trigger(Trigger.Kind.Periodic, "p", amount = 10) + Trigger(Trigger.Kind.Distance, "d", amount = 10) +
            Event.entries.map { Trigger(Trigger.Kind.Signalling, it.name, event = it) } +
            Trigger(Trigger.Kind.AnyArea, "any") + Trigger(Trigger.Kind.EnterArea, "in", area = polygon) + Trigger(Trigger.Kind.ExitArea, "out", area = arc) +
            Trigger(Trigger.Kind.AnyChange, "rat", Dimension.RAT) + Trigger(Trigger.Kind.AnyChange, "tac", Dimension.TRACKING_AREA_5G)
        for (s in services) {
            valid("$s full", LocationInfo.configurationXml(Configuration(true, requested, requested, triggers, triggers), s))
            valid("$s empty", LocationInfo.configurationXml(Configuration(full = false), s))
        }
    }

    @Test fun affiliationsAndAliases() {
        for (s in listOf(McService.MCVIDEO, McService.MCDATA)) {
            valid("$s affiliation", Affiliation.publish(s, user, client, listOf(group, user)))
            valid("$s no affiliation", Affiliation.publish(s, user, client, emptyList()))
            valid("$s alias", FunctionalAliasPidf.request(user, client, listOf(user), true, service = s))
            valid("$s filter", SimpleFilter.forClient(s, client))
            valid("$s dynamic data", GroupDynamicData.filter(s, group, GroupDynamicData.ITEMS.keys, "f1"))
        }
        val items = org.openmcx.client.mcvideo.GroupDynamicData.Item.entries
        valid("MCVideo dynamic data", org.openmcx.client.mcvideo.GroupDynamicData.filter(group, "f1", items))
        valid("command", AffiliationCommand.encode(listOf(group), listOf(group, user)))
        valid("de-affiliation", AffiliationCommand.encode(emptyList(), listOf(group)))
    }

    @Test fun settingsAndLists() {
        for (mode in listOf("automatic", "manual", null)) valid("settings", PocSettings.encode(client, mode, 2))
        valid("list", ResourceLists.encode(listOf(user, group)))
        valid("empty list", ResourceLists.encode(emptyList()))
        valid("REFER entry", ResourceLists.encode(listOf("$user?Content-Type=multipart%2Fmixed%3Bboundary%3Dx&body=%0D%0A")))
    }

    /** TS 24.281 §6.6.2.3: the MCVideo bodies with their protected content as <EncryptedData> (xmlenc), "type" "Encrypted". */
    @Test fun encryptedBodies() {
        val key = XmlProtection.Key(ByteArray(16) { it.toByte() }, 0x20000001, user)
        val profile = XmlProtection.signallingProfile("mcvideo")
        val bodies = videoInfos.map { it.encode() } + LocationInfo.reportXml(Report("r1", location = current), LocationService.MCVIDEO) +
            ResourceLists.encode(listOf(group)) + Affiliation.publish(McService.MCVIDEO, user, client, listOf(group))
        bodies.forEach { valid("encrypted", XmlProtection.encrypt(it, key, profile)) }
        assertTrue(XmlProtection.encrypt(bodies[0], key, profile).contains("EncryptedData"))
    }

    /** The validator finds what it must: an element out of order or unknown, a value of another type. */
    @Test fun wrongBodiesAreFound() {
        val ns = McvideoInfo.NAMESPACE
        fun params(inner: String) = Schemas.errors("<mcvideoinfo xmlns=\"$ns\"><mcvideo-Params>$inner</mcvideo-Params></mcvideoinfo>")
        assertEquals(emptyList<String>(), params("<session-type>chat</session-type>"))
        assertTrue(params("<mc-org>x</mc-org><session-type>chat</session-type>").isNotEmpty())
        assertTrue(params("<no-such-element/>").isNotEmpty())
        assertTrue(params("<broadcast-ind>maybe</broadcast-ind>").isNotEmpty())
        assertTrue("an element of <anyExt>", params("<anyExt><binding-ind>maybe</binding-ind></anyExt>").isNotEmpty())
        assertTrue(Schemas.errors("<other xmlns=\"urn:other\"/>").isNotEmpty())
        // SPEC_DEFECTS.md, where they are met.
        fun defects(xml: String) = Schemas.rawErrors(xml).mapNotNull { Schemas.defect(it) }.toSet()
        assertEquals(setOf("XSD-3"), defects(Affiliation.publish(McService.MCVIDEO, user, client, listOf(group))))
        assertEquals(setOf("XSD-4"), defects(LocationInfo.configurationXml(Configuration(), LocationService.MCVIDEO)))
        assertEquals(setOf("XSD-6"), defects(LocationInfo.reportXml(Report(location = Current(bearingSpeed = "00112233445566")), LocationService.MCDATA)))
    }
}
