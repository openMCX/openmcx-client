//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.ClientConfig
import org.openmcx.client.client.Icsi
import org.openmcx.client.client.McxClient
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.msrp.MsrpMessage
import org.openmcx.client.msrp.PassiveEndpoint
import org.openmcx.client.msrp.SocketMsrpConnector
import org.openmcx.client.security.GroupKeys
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.KeyProperties
import org.openmcx.client.security.Mikey
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.util.UUID
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.TimeUnit
import kotlin.random.Random

/**
 * End-to-end security of MCData ad hoc group communications (TS 24.282 §24.1, §24.2.2.1.1, §24.2.2.1.2, §24.2.7.2 and
 * §9.2.2.2.1 3A), TS 33.180 §8.4) and of one-to-one communications to a functional alias (§9.2.2.2.1 with the 300 of
 * §9.2.2.4.2 5)b)ii), §9.2.3.2.1 step 2), with two users keyed by the OpenMCS KMS (the keytool vectors).
 */
class McdataAdhocSecurityTest {
    private val security = "sip:adhoc-security@mcx.test"
    private val other = "sip:other-security@mcx.test"
    private val adhocGroup = "sip:adhoc-7@mcx.test"
    private val alias = "sip:dispatcher.fa@mcx.test"
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val endpoints = CopyOnWriteArrayList<PassiveEndpoint>()

    @After fun close() { endpoints.forEach { it.close() } }

    // The rules (McdataAdhocSecurity), as the Linux client's test_mcdata_adhoc_security.

    @Test fun theKeyGroupOfAnAdhocGroup() {
        val configured = listOf("sip:first@x", "sip:second@x")
        assertEquals("sip:told@x", McdataAdhocSecurity.keyGroup("sip:told@x", configured))
        assertEquals("sip:first@x", McdataAdhocSecurity.keyGroup(null, configured))
        assertNull(McdataAdhocSecurity.keyGroup(null, emptyList()))
        assertEquals("sip:second@x", McdataAdhocSecurity.keyGroup(null, listOf("first", "sip:second@x")))
        assertNull(McdataAdhocSecurity.keyGroup("told", emptyList()))
        assertTrue(McdataAdhocSecurity.agreed("sip:first@x", "sip:first@x"))
        assertTrue(McdataAdhocSecurity.agreed("sip:first@x", " sip:first@x\n"))
        assertTrue(McdataAdhocSecurity.agreed(null, null))
        assertFalse(McdataAdhocSecurity.agreed("sip:first@x", null))
        assertFalse(McdataAdhocSecurity.agreed("sip:first@x", "sip:second@x"))
        assertFalse(McdataAdhocSecurity.agreed(null, "sip:first@x"))
        assertTrue(McdataAdhocSecurity.determinesFirst(true, true, AdhocTarget.parse("sip:b@x,sip:c@x")))
        assertTrue(McdataAdhocSecurity.determinesFirst(true, true, AdhocTarget.parse("criteria=member:sip:g@x")))
        assertFalse(McdataAdhocSecurity.determinesFirst(true, true, AdhocTarget.parse("group=sip:adhoc-1@x")))
        assertFalse(McdataAdhocSecurity.determinesFirst(true, true, AdhocTarget.parse("alert=sip:adhoc-1@x")))
        assertFalse(McdataAdhocSecurity.determinesFirst(false, true, AdhocTarget.parse("sip:b@x")))
        assertFalse(McdataAdhocSecurity.determinesFirst(true, false, AdhocTarget.parse("sip:b@x")))
        assertEquals("sip:first@x", McdataAdhocSecurity.payloadKeyGroup("sip:adhoc-1@x", "sip:first@x"))
        assertEquals("sip:group@x", McdataAdhocSecurity.payloadKeyGroup("sip:group@x", null))
        assertEquals("sip:group@x", McdataAdhocSecurity.payloadKeyGroup("sip:group@x", "bogus"))
        assertTrue(McdataAdhocSecurity.clearRefused(true, "sip:first@x", false))
        assertFalse(McdataAdhocSecurity.clearRefused(true, "sip:first@x", true))
        assertFalse(McdataAdhocSecurity.clearRefused(true, null, false))
        assertFalse(McdataAdhocSecurity.clearRefused(false, "sip:first@x", false))
    }

    /** Annex D.1: <end-to-end-security> and <preconfigured-group-id> in <anyExt>; the procedures' <preconfigured-group> read too. */
    @Test fun theMcdataInfoElements() {
        val info = McdataInfo(requestType = "adhoc-group-sds-session", endToEndSecurity = true, preconfiguredGroup = security)
        val xml = info.encode()
        assertTrue(xml.substringAfter("<anyExt>").contains("<end-to-end-security>true</end-to-end-security>"))
        assertTrue(xml.contains("<preconfigured-group-id>$security</preconfigured-group-id>"))
        assertEquals(info, McdataInfo.parse(xml))
        val procedures = "<mcdatainfo xmlns=\"${McdataInfo.NAMESPACE}\"><mcdata-Params><anyExt>" +
            "<preconfigured-group>$security</preconfigured-group></anyExt></mcdata-Params></mcdatainfo>"
        assertEquals(security, McdataInfo.parse(procedures).preconfiguredGroup)
        assertNull(McdataInfo.parse(McdataInfo(requestType = "group-sds").encode()).preconfiguredGroup)
    }

    @Test fun theConfiguredGroups() {
        assertEquals(listOf(security), config(adhoc = true).mcdata!!.adhocSecurityGroups)
        assertTrue(config(adhoc = false).mcdata!!.adhocSecurityGroups.isEmpty())
    }

    // The keys: McdataProtection.

    @Test fun anAdhocPayloadIsOpenedWithTheGmkOfItsPreconfiguredGroup() = runBlocking {
        val keys = ProtectionFixture(listOf(security)).also { it.addGmk(security) }
        // §24.2.2.1.1: a new ad hoc group is expected to get the first configured group; a known one keeps its own.
        assertEquals(security, keys.alice.adhocKeyGroup(AdhocTarget.parse("sip:b@x")))
        assertEquals(security, keys.alice.adhocKeyGroup(AdhocTarget.parse("group=$adhocGroup")))
        keys.alice.adhocLearned(adhocGroup, other)
        assertEquals(other, keys.alice.adhocKeyGroup(AdhocTarget.parse("group=$adhocGroup")))
        keys.alice.adhocLearned(adhocGroup, null)
        assertNull(keys.alice.adhocKnownGroup(adhocGroup))
        assertEquals(mapOf(adhocGroup to null), keys.alice.adhocSecurity)
        val gmk = keys.alice.adhocGmk(security)
        val sealed = keys.alice.seal(DataPayload(listOf(Payload.text("secret"))).encode(), gmk)
        // §24.2.2.1.2 step 6: the GMK of the named preconfigured group, not one of the ad hoc group (which has none).
        assertEquals("secret", DataPayload.decode(keys.bob.open(sealed, keys.aliceId, adhocGroup, security)).payloads.single().text)
        assertTrue(runCatching { keys.bob.open(sealed, keys.aliceId, adhocGroup) }.isFailure)
        assertTrue(runCatching { keys.bob.open(sealed, keys.aliceId, adhocGroup, other) }.isFailure)
        // The configured group and the one learned, with the GMK-ID held of each (none yet of the learned one).
        assertEquals(mapOf(security to gmk.csbId, other to null), keys.alice.adhocKeyIds)
    }

    /** A protected payload to a functional alias before the 300: under a key no one is given. */
    @Test fun aWithheldPayloadCannotBeOpened() = runBlocking {
        val keys = ProtectionFixture()
        val plain = DataPayload(listOf(Payload.text("for the dispatcher"))).encode()
        val withheld = keys.alice.withheld(plain)
        assertEquals(1L, keys.alice.keyId(withheld) ushr 28)
        assertFalse(String(withheld, Charsets.ISO_8859_1).contains("for the dispatcher"))
        assertTrue(runCatching { keys.bob.open(withheld, keys.aliceId, null) }.isFailure)
    }

    // The signalling plane recipient (McdataService.openPayload).

    @Test fun aClearPayloadOnAProtectedAdhocGroupIsNotDelivered() = runBlocking {
        val client = McxClient(scope, config(adhoc = true), noHttp, connector = { _, _ -> throw IllegalStateException("offline") })
        val gmks = GroupKeys().also { it.add(security, gmk(security)) }
        client.mcpttGroupKeys = gmks
        val sds = McdataService(client)
        val protection = client.mcdataProtection!!
        val plain = DataPayload(listOf(Payload.text("secret"))).encode()
        val info = McdataInfo(requestType = "ad-hoc-group-sds", callingUserId = "sip:bob.mcdata@mcx.test", callingGroupId = adhocGroup,
            preconfiguredGroup = security)
        val keyGroup = protection.adhocLearned(info.callingGroupId, info.preconfiguredGroup)
        assertEquals(security, keyGroup)
        assertEquals(security, protection.adhocKnownGroup(adhocGroup))
        val opened = sds.openPayload(emptyList(), info, protection.seal(plain, gmks.active(security)!!), keyGroup)
        assertEquals("secret", DataPayload.decode(opened.data!!).payloads.single().text)
        val clear = sds.openPayload(emptyList(), info, plain, keyGroup)
        assertNull(clear.data)
        assertNotNull(clear.failure)
        // An ad hoc group in the clear (no preconfigured group named) delivers clear payloads, as before.
        assertNotNull(sds.openPayload(emptyList(), info.copy(preconfiguredGroup = null), plain, null).data)
    }

    // The media plane (McdataMediaService).

    private inner class Server(val keys: ProtectionFixture, var answered: String? = null, var redirect: String? = null) : McdataMediaPeer {
        val invites = CopyOnWriteArrayList<List<Part>>()
        val byes = CopyOnWriteArrayList<List<Pair<String, String>>>()
        var endpoint: PassiveEndpoint? = null
        override val protection get() = keys.alice
        override val userId get() = keys.aliceId
        override val clientId = "urn:uuid:1"
        override fun localAddress() = "127.0.0.1"
        override fun contact(feature: String) = "<sip:alice@127.0.0.1>;+g.3gpp.mcdata.$feature"
        override fun resourcePriority(level: String): String? = null
        override suspend fun invite(parts: List<Part>, headers: List<Pair<String, String>>): Pair<SipResponse, Dialog?> {
            invites += parts
            redirect?.let { selected ->
                redirect = null
                return SipResponse(300, "Multiple Choices", Headers().add("Content-Type", McdataInfo.CONTENT_TYPE),
                    McdataInfo(requestUri = selected).encode().toByteArray()) to null
            }
            val e = PassiveEndpoint().also { endpoints += it; endpoint = it }
            val answer = MsrpMedia("127.0.0.1", e.uri.port, e.uri.text(), "passive", "recvonly").encode()
            val adhoc = McdataInfo.parse(parts.first { it.mediaType == McdataInfo.CONTENT_TYPE }.text).requestType?.startsWith("adhoc-") == true
            val bodies = listOf(Part("application/sdp", answer.toByteArray())) + if (adhoc)
                listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingGroupId = adhocGroup, preconfiguredGroup = answered).encode().toByteArray())) else emptyList()
            val (type, body) = Multipart.encode(bodies)
            return SipResponse(200, "OK", Headers().add("Content-Type", type), body) to
                Dialog("c@x", "lt", "rt", NameAddr(keys.aliceId), NameAddr("sip:mcdata@mcx.test"), "sip:mcdata@mcx.test", emptyList(), 1)
        }
        override suspend fun reinvite(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>) = SipResponse(200, "OK")
        override suspend fun bye(dialog: Dialog, headers: List<Pair<String, String>>) { byes += headers }
        override suspend fun info(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>) = SipResponse(200, "OK")
        override fun event(text: String) = println(text)
    }

    private val noHttp = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) = HttpResponse(404, emptyMap(), ByteArray(0))
    }

    private fun config(adhoc: Boolean) = ClientConfig.parse("""{
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "security": {"kms_uri": "https://kms.mcx.test", "key_parameter_profile": {}},
        "mcdata": {"user_id": "sip:alice.mcdata@mcx.test", "psi": "sip:mcdata@mcx.test", "groups": [], "max_payload_size_sds_cplane_bytes": 100,
                   "protect_payload": true${if (adhoc) ", \"adhoc_security_groups\": [\"$security\"]" else ""}},
        "media": {"port_range": [20000, 20400], "amr_wb_mode": 2}}""")

    private fun gmk(group: String): KeyMessage {
        val unix = System.currentTimeMillis() / 1000
        return KeyMessage(Random.nextBytes(16), Random.nextBytes(16), 0x0234567L, unix + Mikey.NTP_EPOCH,
            KeyProperties(0, 1, unix - 60, unix + 3600, "", listOf(group)))
    }

    private fun media(server: Server): McdataMediaService {
        val sds = McdataService(McxClient(scope, config(adhoc = false), noHttp, connector = { _, _ -> throw IllegalStateException("offline") }))
        return McdataMediaService(scope, server, sds, SocketMsrpConnector()).also { sds.media = it }
    }

    private fun info(parts: List<Part>) = McdataInfo.parse(parts.first { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
    private fun sdp(parts: List<Part>) = MsrpMedia.parse(parts.first { it.mediaType == "application/sdp" }.text)

    /** The DATA PAYLOAD of the next SDS received at [e]. */
    private fun sentPayload(e: PassiveEndpoint): ByteArray {
        var m = e.next()
        while (m.contentType?.startsWith("multipart/") != true) m = e.next()
        return Multipart.parse(m.contentType, m.body).first { it.mediaType == McdataService.PAYLOAD }.content
    }

    /** §24.2.2.1.1 steps 5 e) ii) C) and 2xx step 3: protected under the GMK of the group the 2xx names, which was asked for. */
    @Test fun anAdhocStandaloneSdsIsProtectedUnderThePreconfiguredGroup() = runBlocking {
        val keys = ProtectionFixture(listOf(security)).also { it.addGmk(security) }
        val server = Server(keys, answered = security)
        val m = media(server)
        val sent = m.sendStandalone("adhoc=${keys.bobId}", "secret", group = false)
        val request = info(server.invites.single())
        assertEquals(true, request.endToEndSecurity)
        val c = m.communications.value.single()
        assertEquals(security, c.securityGroup)
        assertEquals(adhocGroup, c.group)
        assertEquals("delivered", c.state)
        assertNotNull(sent.dppkId)
        val payload = sentPayload(server.endpoint!!)
        assertEquals(0x40, payload[0].toInt() and 0x40)
        assertEquals("secret", DataPayload.decode(keys.bob.open(payload, keys.aliceId, adhocGroup, security)).payloads.single().text)
        // The group is kept for what follows on it.
        assertEquals(security, keys.alice.adhocKnownGroup(adhocGroup))
    }

    /** §24.2.2.1.1 2xx step 3: a 2xx that names no group, or another, sends nothing (the payload was protected for one). */
    @Test fun anAdhocCommunicationWhoseAnswerDisagreesSendsNothing() = runBlocking {
        val keys = ProtectionFixture(listOf(security)).also { it.addGmk(security) }
        for (answered in listOf(null, other)) {
            val server = Server(keys, answered = answered)
            val m = media(server)
            assertTrue(runCatching { m.sendStandalone("adhoc=${keys.bobId}", "secret", group = false) }.exceptionOrNull() is SdsError)
            assertEquals("failed", m.communications.value.single().state)
            assertEquals(1, server.byes.size)
            // Nothing reached the media plane: no connection was made.
            assertNull(server.endpoint!!.received.poll(300, TimeUnit.MILLISECONDS))
        }
    }

    /** Without `adhoc_security_groups` (and nothing learned) an ad hoc group stays in the clear, and asks for nothing. */
    @Test fun anAdhocGroupWithoutConfiguredGroupsStaysInTheClear() = runBlocking {
        val keys = ProtectionFixture()
        val server = Server(keys)
        val m = media(server)
        m.sendStandalone("adhoc=${keys.bobId}", "plain", group = false)
        assertNull(info(server.invites.single()).endToEndSecurity)
        assertNull(m.communications.value.single().securityGroup)
        assertEquals("plain", DataPayload.decode(sentPayload(server.endpoint!!)).payloads.single().text)
    }

    /** §24.2.2.1.1 step 6 e) ii) C): an ad hoc group file under the GMK of the preconfigured group. */
    @Test fun anAdhocFileIsProtectedUnderThePreconfiguredGroup() = runBlocking {
        val keys = ProtectionFixture(listOf(security)).also { it.addGmk(security) }
        val server = Server(keys, answered = security)
        val m = media(server)
        val contents = ByteArray(700) { it.toByte() }
        val c = m.sendFile("adhoc=${keys.bobId}", group = false, name = "a.bin", contents = contents)
        assertEquals(true, info(server.invites.single()).endToEndSecurity)
        assertEquals("delivered", c.state)
        var file: MsrpMessage
        do { file = server.endpoint!!.next() } while (file.contentType?.startsWith(McdataMediaService.FILE) != true)
        assertNotEquals(contents.size, file.body.size)
        assertTrue(keys.bob.openFile(file.body, keys.aliceId, adhocGroup, security).contentEquals(contents))
    }

    private class Answer(override val request: SipRequest) : MediaInvite {
        override val localTag = "ours"
        val responses = CopyOnWriteArrayList<Int>()
        override suspend fun respond(status: Int, body: ByteArray, contentType: String?, extra: List<Pair<String, String>>) { responses += status }
    }

    private fun incoming(e: PassiveEndpoint, from: String, preconfigured: String?): SipRequest {
        val offer = MsrpMedia("127.0.0.1", e.uri.port, e.uri.text(), "passive", "sendrecv").encode()
        val info = McdataInfo(requestType = "adhoc-group-sds-session", callingUserId = from, callingGroupId = adhocGroup,
            preconfiguredGroup = preconfigured)
        val (type, body) = Multipart.encode(listOf(Part("application/sdp", offer.toByteArray()), Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val headers = Headers().add("Via", "SIP/2.0/TLS 10.0.0.1:5061;branch=z9hG4bK${UUID.randomUUID()}")
            .add("From", "<sip:mcdata@mcx.test>;tag=srv").add("To", "<sip:alice@mcx.test>").add("Call-ID", "in-${UUID.randomUUID()}")
            .add("CSeq", "1 INVITE").add("Contact", "<sip:mcdata@10.0.0.1>;isfocus").add("P-Asserted-Service", Icsi.MCDATA_SDS)
            .add("Content-Type", type)
        return SipRequest("INVITE", "sip:alice@127.0.0.1", headers, body)
    }

    private fun waitFor(what: String, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + 5000
        while (!condition()) { if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what"); Thread.sleep(20) }
    }

    /** §24.2.2.1.2 step 6: invited, the client uses the group the invitation names, keeps it, and protects its replies. */
    @Test fun anInviteeUsesTheNamedGroupAndKeepsItForItsReplies() = runBlocking {
        // Alice has no group configured: she learns it from the invitation.
        val keys = ProtectionFixture().also { it.addGmk(security) }
        val m = media(Server(keys))
        val e = PassiveEndpoint().also { endpoints += it }
        val tx = Answer(incoming(e, keys.bobId, security))
        m.handle(tx)
        assertEquals(200, tx.responses.single())
        waitFor("open") { m.session != null }
        val c = m.session!!
        assertEquals(security, c.securityGroup)
        assertEquals(security, keys.alice.adhocKnownGroup(adhocGroup))
        // Her reply in the session is under the GMK of that group.
        m.sessionSend("reply")
        assertEquals("reply", DataPayload.decode(keys.bob.open(sentPayload(e), keys.aliceId, adhocGroup, security)).payloads.single().text)
        m.close()
        // And so is what she sends to the ad hoc group later (its identity, a group now known).
        assertEquals(security, keys.alice.adhocKeyGroup(AdhocTarget.parse("group=$adhocGroup")))
    }

    /** §24.2.2.1.2 step 6: without a GMK for the named group nothing goes in the clear. */
    @Test fun anInviteeWithoutTheGmkSendsNothingInTheClear() = runBlocking {
        val keys = ProtectionFixture()
        val m = media(Server(keys))
        val e = PassiveEndpoint().also { endpoints += it }
        m.handle(Answer(incoming(e, keys.bobId, security)))
        waitFor("open") { m.session != null }
        e.next() // the binding SEND
        assertTrue(runCatching { m.sessionSend("reply") }.exceptionOrNull() is SdsError)
        assertNull(e.received.poll(200, TimeUnit.MILLISECONDS))
        m.close()
    }

    /**
     * §9.2.2.2.1 (300) with §9.2.3.2.1 step 2 and TS 33.180 §8.3: a one-to-one media-plane SDS to a functional alias: the
     * first INVITE has no PCK (the user is not known), the one to the MCData ID of the 300 has, and the SDS is under it.
     */
    @Test fun aMediaPlaneSdsToAnAliasIsProtectedForTheSelectedUser() = runBlocking {
        val keys = ProtectionFixture()
        val server = Server(keys, redirect = keys.bobId)
        val m = media(server)
        val sent = m.sendStandalone("fa=$alias", "to the dispatcher", group = false)
        val (first, second) = server.invites
        assertNull(sdp(first).keyMgmt)
        assertEquals(true, info(first).callToFunctionalAlias)
        val keyMgmt = sdp(second).keyMgmt
        assertNotNull(keyMgmt)
        assertEquals(alias, info(second).calledFunctionalAlias)
        assertEquals(listOf(keys.bobId), ResourceLists.parse(second.first { it.mediaType == ResourceLists.CONTENT_TYPE }.text))
        val pck = keys.bob.acceptPck(keyMgmt!!, keys.aliceId)
        assertEquals(pck.csbId, sent.dppkId)
        assertEquals("to the dispatcher", DataPayload.decode(keys.bob.open(sentPayload(server.endpoint!!), keys.aliceId, null)).payloads.single().text)
    }

    /** The same for a file to an alias: its selector describes the protected series (RFC 5547, TS 33.180 §8.5.4). */
    @Test fun aMediaPlaneFileToAnAliasIsProtectedForTheSelectedUser() = runBlocking {
        val keys = ProtectionFixture()
        val server = Server(keys, redirect = keys.bobId)
        val m = media(server)
        val contents = ByteArray(500) { (it * 3).toByte() }
        m.sendFile("fa=$alias", group = false, name = "f.bin", contents = contents)
        val second = server.invites[1]
        val pck = keys.bob.acceptPck(sdp(second).keyMgmt!!, keys.aliceId)
        var file: MsrpMessage
        do { file = server.endpoint!!.next() } while (file.contentType?.startsWith(McdataMediaService.FILE) != true)
        assertEquals(FileMetadata.parse("file-selector:" + sdp(second).fileSelector!!).size, file.body.size.toLong())
        assertTrue(keys.bob.openFile(file.body, keys.aliceId, null).contentEquals(contents))
        assertEquals(1L, pck.csbId ushr 28)
    }
}
