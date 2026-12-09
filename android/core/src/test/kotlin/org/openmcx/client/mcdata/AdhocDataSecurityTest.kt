//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.ClientConfig
import org.openmcx.client.client.ConfigError
import org.openmcx.client.client.Icsi
import org.openmcx.client.client.McxClient
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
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
import kotlin.random.Random

/**
 * The end-to-end security of MCData ad hoc group data communications (TS 24.282 §24.1, §24.2.2.1.1 with its 2xx step 3,
 * §24.2.2.1.2 step 6, §24.2.7.2 and §9.2.2.2.1 3A) a) iv) A), with TS 33.180 §8.4): the rules (as the Linux client's
 * test_mcdata_adhoc_security), the mcdata-info elements, the configuration, and the procedures of [sendAdhoc],
 * [determineAdhoc] and [McdataMediaService] against a server that names a preconfigured group, none, or another one.
 */
class AdhocDataSecurityTest {
    private val alice = "sip:alice.mcdata@mcx.test"
    private val bob = "sip:bob.mcdata@mcx.test"
    private val carol = "sip:client-c.mcdata@mcx.test"
    private val security = "sip:adhoc-security@mcx.test"
    private val other = "sip:other-security@mcx.test"
    private val adhocGroup = "sip:adhoc-7@mcx.test"
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val endpoints = CopyOnWriteArrayList<PassiveEndpoint>()

    @After fun close() { endpoints.forEach { it.close() } }

    @Test fun rules() {
        val configured = listOf("sip:first@x", "sip:second@x")
        assertEquals("sip:told@x", AdhocDataSecurity.expectedKeyGroup("sip:told@x", configured)) // the group the ad hoc group was given
        assertEquals("sip:first@x", AdhocDataSecurity.expectedKeyGroup(null, configured))        // a new ad hoc group: the first configured
        assertNull(AdhocDataSecurity.expectedKeyGroup(null, emptyList()))                        // nothing configured, nothing told: clear
        assertEquals("sip:second@x", AdhocDataSecurity.expectedKeyGroup(null, listOf("first", "sip:second@x")))
        assertNull(AdhocDataSecurity.expectedKeyGroup("told", emptyList()))                      // a told group that is no SIP URI is none
        assertTrue(AdhocDataSecurity.agreed("sip:first@x", "sip:first@x"))
        assertTrue(AdhocDataSecurity.agreed("sip:first@x", " sip:first@x\n"))                    // white space around the element
        assertTrue(AdhocDataSecurity.agreed(null, null))                                         // clear, and no <preconfigured-group-id>
        assertTrue(AdhocDataSecurity.agreed(null, ""))
        assertFalse(AdhocDataSecurity.agreed("sip:first@x", null))                               // protected, the 2xx names no group
        assertFalse(AdhocDataSecurity.agreed("sip:first@x", "sip:second@x"))                     // the 2xx names another group
        assertFalse(AdhocDataSecurity.agreed(null, "sip:first@x"))                               // clear for a protected ad hoc group
        assertTrue(AdhocDataSecurity.determinesFirst(true, true, AdhocTarget.parse("sip:b@x,sip:c@x")))
        assertTrue(AdhocDataSecurity.determinesFirst(true, true, AdhocTarget.parse("criteria=member:sip:g@x")))
        assertFalse(AdhocDataSecurity.determinesFirst(true, true, AdhocTarget.parse("group=sip:adhoc-1@x")))
        assertFalse(AdhocDataSecurity.determinesFirst(false, true, AdhocTarget.parse("sip:b@x")))  // no payload protection
        assertFalse(AdhocDataSecurity.determinesFirst(true, false, AdhocTarget.parse("sip:b@x")))  // no preconfigured group configured
        assertEquals("sip:first@x", AdhocDataSecurity.payloadKeyGroup("sip:adhoc-1@x", "sip:first@x"))
        assertEquals("sip:group@x", AdhocDataSecurity.payloadKeyGroup("sip:group@x", null))
        assertEquals("sip:group@x", AdhocDataSecurity.payloadKeyGroup("sip:group@x", "bogus"))
    }

    @Test fun infoElements() {
        val request = McdataInfo(requestType = "adhoc-group-sds-session", clientId = "urn:uuid:1", endToEndSecurity = true).encode()
        assertTrue(request, "<anyExt><end-to-end-security>true</end-to-end-security></anyExt>" in request)
        assertEquals(true, McdataInfo.parse(request).endToEndSecurity)
        val sds = McdataInfo(requestType = "ad-hoc-group-sds", requestUri = adhocGroup, preconfiguredGroupId = security).encode()
        assertTrue(sds, "<preconfigured-group-id>$security</preconfigured-group-id>" in sds)
        assertEquals(security, McdataInfo.parse(sds).preconfiguredGroupId)
        // §24.2.7.2 writes <preconfigured-group> for the element of annex D.1: read as the same.
        assertEquals(security, McdataInfo.parse(sds.replace("preconfigured-group-id", "preconfigured-group")).preconfiguredGroupId)
        val plain = McdataInfo.parse(McdataInfo(requestType = "ad-hoc-group-sds").encode())
        assertNull(plain.preconfiguredGroupId); assertNull(plain.endToEndSecurity)
    }

    private fun json(extra: String) = """{
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "mcdata": {"user_id": "$alice", "psi": "sip:mcdata@mcx.test", "groups": [], "max_payload_size_sds_cplane_bytes": 100$extra},
        "security": {"kms_uri": "https://kms:8443", "key_parameter_profile": {}},
        "media": {"port_range": [20000, 20400], "amr_wb_mode": 2}}"""

    @Test fun configuration() {
        assertEquals(emptyList<String>(), ClientConfig.parse(json("")).mcdata!!.adhocSecurityGroups)
        assertEquals(listOf(security), ClientConfig.parse(json(""", "adhoc_security_groups": ["$security"]""")).mcdata!!.adhocSecurityGroups)
        assertThrows(ConfigError::class.java) { ClientConfig.parse(json(""", "adhoc_security_groups": ["tel:+1"]""")) }
    }

    private fun gmk(group: String, id: Long): KeyMessage {
        val unix = System.currentTimeMillis() / 1000
        return KeyMessage(Random.nextBytes(16), Random.nextBytes(16), id, unix + Mikey.NTP_EPOCH,
            KeyProperties(0, 1, unix - 60, unix + 3600, "", listOf(group)))
    }

    /** What the MCData server answers: the ad hoc group and the preconfigured group it names (null: none). */
    private inner class Server(val client: McxClient, var preconfigured: String?) : McdataMediaPeer {
        val invites = CopyOnWriteArrayList<List<Part>>()
        val messages = CopyOnWriteArrayList<SipRequest>()
        @Volatile var byes = 0
        override val userId = alice
        override val clientId = "urn:uuid:1"
        override fun localAddress() = "127.0.0.1"
        override fun contact(feature: String) = "<sip:alice@127.0.0.1>;+g.3gpp.mcdata.$feature"
        override fun resourcePriority(level: String): String? = null
        override val protection get() = client.mcdataProtection
        private fun answerInfo() = Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingGroupId = adhocGroup, preconfiguredGroupId = preconfigured).encode().toByteArray())
        override suspend fun invite(parts: List<Part>, headers: List<Pair<String, String>>): Pair<SipResponse, Dialog?> {
            invites += parts
            val e = PassiveEndpoint().also { endpoints += it }
            val answer = MsrpMedia("127.0.0.1", e.uri.port, e.uri.text(), "passive", "recvonly").encode()
            val (type, body) = Multipart.encode(listOf(Part("application/sdp", answer.toByteArray()), answerInfo()))
            return SipResponse(200, "OK", Headers().add("Content-Type", type), body) to
                Dialog("c@x", "lt", "rt", NameAddr(alice), NameAddr("sip:mcdata@mcx.test"), "sip:mcdata@mcx.test", emptyList(), 1)
        }
        override suspend fun reinvite(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>) = SipResponse(200, "OK")
        override suspend fun bye(dialog: Dialog, headers: List<Pair<String, String>>) { byes++ }
        override suspend fun info(dialog: Dialog, parts: List<Part>, headers: List<Pair<String, String>>) = SipResponse(200, "OK")
        override fun event(text: String) = println(text)
        /** The MESSAGE requests of Adhoc.kt: the determination and the ad hoc group SDS, answered 200 with the mcdata-info. */
        fun message(request: SipRequest): SipResponse {
            messages += request
            return SipResponse(200, "OK", Headers().add("Content-Type", McdataInfo.CONTENT_TYPE), answerInfo().content)
        }
    }

    private class Fixture(val client: McxClient, val sds: McdataService, val media: McdataMediaService, val server: AdhocDataSecurityTest.Server,
                          val keys: GroupKeys)

    /** A client with `protect_payload` ([protect]) and the preconfigured groups [configured], holding the GMK of [held]. */
    private fun fixture(protect: Boolean = true, configured: List<String> = listOf(security), held: List<String> = listOf(security),
                        answered: String? = security): Fixture {
        val groups = configured.joinToString(",") { "\"$it\"" }
        val config = ClientConfig.parse(json(""", "protect_payload": $protect, "adhoc_security_groups": [$groups]"""))
        val http = object : HttpClient {
            override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) = HttpResponse(404, emptyMap(), ByteArray(0))
        }
        val client = McxClient(scope, config, http, connector = { _, _ -> throw IllegalStateException("offline") })
        val keys = GroupKeys()
        held.forEachIndexed { i, group -> keys.add(group, gmk(group, 0x0123450L + i)) }
        client.mcpttGroupKeys = keys
        val server = Server(client, answered)
        val sds = McdataService(client)
        sds.transact = { server.message(it) }
        val media = McdataMediaService(scope, server, sds, SocketMsrpConnector()).also { sds.media = it }
        return Fixture(client, sds, media, server, keys)
    }

    private fun info(parts: List<Part>) = McdataInfo.parse(parts.first { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
    private fun parts(request: SipRequest) = Multipart.parse(request.contentType, request.body)

    @Test fun theKeyGroupIsTheOneToldElseTheFirstConfigured() = runBlocking {
        val f = fixture(configured = listOf(security, other), held = listOf(security, other))
        val p = f.client.mcdataProtection!!
        assertEquals(setOf(security, other), p.adhocKeyGroups)
        assertEquals(security, p.adhocKeyGroup(AdhocTarget.parse("$bob,$carol")))
        assertEquals(security, p.adhocKeyGroup(AdhocTarget.parse("group=$adhocGroup")))
        assertEquals(other, p.adhocLearned(adhocGroup, " $other "))
        assertEquals(other, p.adhocKeyGroup(AdhocTarget.parse("group=$adhocGroup")))
        assertEquals(mapOf(adhocGroup to other), p.adhocSecurityKnown)
        // Told none: the group is in the clear, but this client still expects protection for what it starts.
        assertNull(p.adhocLearned("sip:adhoc-8@mcx.test", null))
        assertEquals(security, p.adhocKeyGroup(AdhocTarget.parse("group=sip:adhoc-8@mcx.test")))
        assertEquals(f.keys.active(security)!!.csbId, p.adhocKeyIds[security])
        // A payload on the ad hoc group opens under the GMK of its preconfigured group only.
        val payload = DataPayload(listOf(Payload.text("hello"))).encode()
        val sealed = p.seal(payload, p.gmkFor(other))
        assertArrayEquals(payload, p.open(sealed, bob, adhocGroup, other))
        assertTrue(runCatching { p.open(sealed, bob, adhocGroup) }.isFailure)
        assertTrue(runCatching { p.open(sealed, bob, adhocGroup, security) }.isFailure)
        // Without payload protection nothing is expected.
        assertNull(fixture(protect = false).client.mcdataProtection!!.adhocKeyGroup(AdhocTarget.parse(bob)))
    }

    @Test fun aGroupToldWithoutItsGmkIsSubscribedTo() = runBlocking {
        val f = fixture(held = emptyList())
        val asked = CopyOnWriteArrayList<String>()
        f.client.mcdataProtection!!.obtainGroupKey = { asked += it }
        f.client.mcdataProtection!!.adhocLearned(adhocGroup, other)
        assertEquals(listOf(other), asked.toList())
    }

    @Test fun determination() = runBlocking {
        val f = fixture()
        val d = f.sds.determineAdhoc(AdhocTarget.parse("$bob,$carol"))
        assertEquals(AdhocDetermination(200, adhocGroup, security, null), d)
        assertEquals(d, f.sds.adhocDetermined.value)
        val request = f.server.messages.single()
        assertEquals("MESSAGE", request.method)
        assertEquals(Icsi.MCDATA, request.headers["P-Preferred-Service"])
        val info = info(parts(request))
        assertEquals("ad-hoc-group-determination", info.requestType)
        assertNull(info.preconfiguredGroupId)
        assertEquals(listOf(bob, carol), ResourceLists.parse(parts(request).first { it.mediaType == ResourceLists.CONTENT_TYPE }.text))
        assertTrue(parts(request).none { it.mediaType == McdataService.PAYLOAD })
        // §24.2.7.2: the preconfigured MCData group ID is stored for what is sent to the group.
        assertEquals(security, f.client.mcdataProtection!!.adhocSecurityOf(adhocGroup))
        // Criteria go in the mcdata-info; an ad hoc group identity is not determined.
        f.sds.determineAdhoc(AdhocTarget.parse("criteria=medics"))
        assertEquals("medics", info(parts(f.server.messages.last())).participantCriteria)
        assertTrue(runCatching { f.sds.determineAdhoc(AdhocTarget.parse("group=$adhocGroup")) }.exceptionOrNull() is SdsError)
    }

    @Test fun anSdsToUsersIsPrecededByTheDeterminationAndProtected() = runBlocking {
        val f = fixture()
        val sent = f.sds.sendAdhoc(AdhocTarget.parse("$bob,$carol"), "hello")
        val (first, second) = f.server.messages
        assertEquals("ad-hoc-group-determination", info(parts(first)).requestType)
        val info = info(parts(second))
        assertEquals("ad-hoc-group-sds", info.requestType)
        assertEquals(adhocGroup, info.requestUri)
        assertEquals(security, info.preconfiguredGroupId)
        assertTrue(parts(second).none { it.mediaType == ResourceLists.CONTENT_TYPE })
        val payload = parts(second).first { it.mediaType == McdataService.PAYLOAD }.content
        val gmk = f.keys.active(security)!!
        assertEquals(0x40, payload[0].toInt() and 0x40)
        assertEquals(gmk.csbId, f.client.mcdataProtection!!.keyId(payload))
        assertEquals(gmk.csbId, sent.dppkId); assertEquals(security, sent.keyGroup); assertEquals(adhocGroup, sent.target)
        // To the ad hoc group identity: sent at once, under the same GMK (a reply of a participant).
        f.sds.sendAdhoc(AdhocTarget.parse("group=$adhocGroup"), "again")
        assertEquals(3, f.server.messages.size)
        // The recipient: the SDS names the group, whose GMK opens the payload; it is kept for the replies.
        val peer = fixture().also { it.keys.add(security, gmk) }
        val p = peer.client.mcdataProtection!!
        val received = info.copy(callingUserId = alice, callingGroupId = adhocGroup)
        val opened = peer.sds.openPayload(emptyList(), received, payload, p.adhocLearned(adhocGroup, received.preconfiguredGroupId))
        assertEquals("hello", DataPayload.decode(opened.data!!).payloads.single().text)
        assertEquals(gmk.csbId, opened.dppkId)
        assertEquals(security, p.adhocSecurityOf(adhocGroup))
        // A payload in the clear on the protected ad hoc group is not rendered (no data, and no failure to answer with).
        val clear = peer.sds.openPayload(emptyList(), received, DataPayload(listOf(Payload.text("clear"))).encode(), security)
        assertNull(clear.data); assertNull(clear.failure)
        assertEquals(1, p.failures.get())
        // On an ad hoc group without a preconfigured group it is rendered.
        assertNotNull(peer.sds.openPayload(emptyList(), received, DataPayload(listOf(Payload.text("clear"))).encode(), null).data)
    }

    @Test fun nothingGoesInTheClearFromAClientConfiguredForIt() = runBlocking {
        // The determination names no preconfigured group: the SDS is not sent.
        val f = fixture(answered = null)
        val error = runCatching { f.sds.sendAdhoc(AdhocTarget.parse("$bob,$carol"), "hello") }.exceptionOrNull()
        assertTrue(error is SdsError && "no preconfigured group" in error.message!!)
        assertEquals(1, f.server.messages.size)
        // Without the configuration: no determination, the payload in the clear, as before.
        val clear = fixture(configured = emptyList(), answered = null)
        val sent = clear.sds.sendAdhoc(AdhocTarget.parse("$bob,$carol"), "hello")
        assertNull(sent.dppkId); assertNull(sent.keyGroup)
        val request = clear.server.messages.single()
        assertEquals("ad-hoc-group-sds", info(parts(request)).requestType)
        assertEquals(0, parts(request).first { it.mediaType == McdataService.PAYLOAD }.content[0].toInt() and 0x40)
    }

    @Test fun mediaPlaneAsksForEndToEndSecurityAndTheAnswerMustAgree() = runBlocking {
        val f = fixture()
        val gmk = f.keys.active(security)!!
        // §24.2.2.1.1 step 5 e) ii) C): <end-to-end-security> "true"; the 2xx names the expected group: sent, protected.
        val sent = f.media.sendStandalone("adhoc=$bob,$carol", "hello", group = false)
        assertEquals(true, info(f.server.invites[0]).endToEndSecurity)
        assertNull(info(f.server.invites[0]).preconfiguredGroupId)
        assertEquals(gmk.csbId, sent.dppkId); assertEquals(security, sent.keyGroup)
        val c = f.media.communications.value.single()
        assertEquals("delivered", c.state); assertEquals(adhocGroup, c.group); assertEquals(security, c.keyGroup)
        val send = generateSequence { endpoints[0].next() }.first { it.body.isNotEmpty() } // after the binding SEND
        val body = Multipart.parse(send.contentType!!, send.body).first { it.mediaType == McdataService.PAYLOAD }.content
        assertEquals(gmk.csbId, f.client.mcdataProtection!!.keyId(body))
        // A session (step 7 c) iii)) and a file (step 6 e) ii) C)) ask for it too; the file is a protected series.
        val s = f.media.openSession("adhoc=$bob,$carol", group = false)
        assertEquals(true, info(f.server.invites[1]).endToEndSecurity)
        assertEquals(gmk.csbId, f.media.sessionSend("in the session", c = s).dppkId)
        f.media.close(s)
        val file = f.media.sendFile("adhoc=$bob,$carol", false, "a.bin", ByteArray(300) { 1 })
        assertEquals(true, info(f.server.invites[2]).endToEndSecurity)
        assertEquals(gmk.csbId, file.dppkId); assertTrue(file.transferredSize!! > 300)
        // The 2xx names no group: nothing is sent, the dialog is released.
        val none = fixture(answered = null)
        val error = runCatching { none.media.sendStandalone("adhoc=$bob,$carol", "hello", group = false) }.exceptionOrNull()
        assertTrue(error is SdsError && "not end-to-end protected" in error.message!!)
        assertEquals(1, none.server.byes); assertEquals("failed", none.media.communications.value.single().state)
        assertNull(endpoints.last().received.poll())
        // The 2xx names another group: nothing either.
        val another = fixture(answered = other)
        assertTrue(runCatching { another.media.sendFile("adhoc=$bob,$carol", false, "a.bin", ByteArray(300)) }.exceptionOrNull() is SdsError)
        assertEquals(1, another.server.byes)
        // A clear payload prepared for an ad hoc group the 2xx says is protected: nothing either.
        val clear = fixture(configured = emptyList())
        assertNull(info(clear.media.runCatching { sendStandalone("adhoc=$bob,$carol", "hello", group = false) }.let { clear.server.invites[0] }).endToEndSecurity)
        assertEquals("failed", clear.media.communications.value.single().state)
        // Without the configuration and without a group named: in the clear, as before.
        val plain = fixture(configured = emptyList(), answered = null)
        assertNull(plain.media.sendStandalone("adhoc=$bob,$carol", "hello", group = false).dppkId)
    }

    private class Answer(override val request: SipRequest) : MediaInvite {
        override val localTag = "ours"
        val responses = CopyOnWriteArrayList<Int>()
        override suspend fun respond(status: Int, body: ByteArray, contentType: String?, extra: List<Pair<String, String>>) { responses += status }
    }

    private fun incoming(preconfigured: String?): SipRequest {
        val e = PassiveEndpoint().also { endpoints += it }
        val offer = MsrpMedia("127.0.0.1", e.uri.port, e.uri.text(), "passive", "sendrecv").encode()
        val info = McdataInfo(requestType = "adhoc-group-sds-session", requestUri = alice, callingUserId = bob, callingGroupId = "sip:adhoc-9@mcx.test",
            preconfiguredGroupId = preconfigured)
        val (type, body) = Multipart.encode(listOf(Part("application/sdp", offer.toByteArray()), Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val headers = Headers().add("Via", "SIP/2.0/TLS 10.0.0.1:5061;branch=z9hG4bK${UUID.randomUUID()}")
            .add("From", "<sip:mcdata@mcx.test>;tag=srv").add("To", "<$alice>").add("Call-ID", "in-${UUID.randomUUID()}")
            .add("CSeq", "1 INVITE").add("Contact", "<sip:mcdata@10.0.0.1>;isfocus").add("P-Asserted-Service", Icsi.MCDATA_SDS)
            .add("Content-Type", type)
        return SipRequest("INVITE", "sip:alice@127.0.0.1", headers, body)
    }

    @Test fun anInvitationNamesTheGroupThatKeysTheSession() = runBlocking {
        val f = fixture()
        // §24.2.2.1.2 step 6: the session is keyed with the GMK of the named group, kept for the replies.
        val invite = Answer(incoming(security))
        f.media.handle(invite)
        assertEquals(200, invite.responses.single())
        val c = f.media.communications.value.last()
        assertTrue(c.adhoc); assertEquals(security, c.keyGroup); assertEquals(f.keys.active(security)!!.csbId, c.dppkId)
        assertEquals(security, f.client.mcdataProtection!!.adhocSecurityOf("sip:adhoc-9@mcx.test"))
        // Without the element the ad hoc group is in the clear.
        f.media.handle(Answer(incoming(null)))
        val clear = f.media.communications.value.last()
        assertNull(clear.keyGroup); assertNull(clear.dppkId)
    }
}
