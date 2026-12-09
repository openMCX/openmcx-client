//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.idms.Tokens
import org.openmcx.client.mcdata.AdhocTarget
import org.openmcx.client.mcdata.DataPayload
import org.openmcx.client.mcdata.McdataInfo
import org.openmcx.client.mcdata.McdataService
import org.openmcx.client.mcdata.SdsError
import org.openmcx.client.mcdata.sendAdhoc
import org.openmcx.client.security.GroupKeys
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.KeyProperties
import org.openmcx.client.security.Mikey
import org.openmcx.client.sip.SipRequest
import kotlin.random.Random

/**
 * End-to-end protected ad hoc group SDS over the signalling plane (TS 24.282 §9.2.2.2.1 3A) with §24.2.7.2 and §24.1,
 * TS 33.180 §8.4) and a protected one-to-one SDS to a functional alias (§9.2.2.2.1 with §9.2.2.4.2 5)b)ii)), on the wire of
 * a fake SIP core.
 */
class McdataAdhocSdsSecurityTest {
    private val alice = "sip:alice.mcdata@mcx.test"
    private val bob = "sip:bob.mcdata@mcx.test"
    private val carol = "sip:client-c.mcdata@mcx.test"
    private val psi = "sip:mcdata@mcx.test"
    private val security = "sip:adhoc-security@mcx.test"
    private val adhocGroup = "sip:adhoc-1@mcx.test"
    private val alias = "sip:dispatcher.fa@mcx.test"
    private val cores = java.util.concurrent.CopyOnWriteArrayList<FakeSipCore>()

    private fun config(adhoc: Boolean) = ClientConfig.parse("""{
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8903/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "security": {"kms_uri": "https://kms.mcx.test", "key_parameter_profile": {}},
        "mcdata": {"user_id": "$alice", "psi": "$psi", "groups": [], "protect_payload": true
                   ${if (adhoc) ", \"adhoc_security_groups\": [\"$security\"]" else ""}},
        "media": {"port_range": [20000, 20400], "amr_wb_mode": 2}}""")
    private val noHttp = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) =
            HttpResponse(404, emptyMap(), ByteArray(0))
    }

    private fun SipRequest.info() = McdataInfo.parse(Multipart.parse(contentType, body).first { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
    private fun SipRequest.payload() = Multipart.parse(contentType, body).first { it.mediaType == McdataService.PAYLOAD }.content
    private fun SipRequest.list() = Multipart.parse(contentType, body).firstOrNull { it.mediaType == ResourceLists.CONTENT_TYPE }?.let { ResourceLists.parse(it.text) }

    /** The MCData server's answers: the determination and an ad hoc group SDS name the group; a call to an alias is redirected. */
    private fun core(answered: String?) = FakeSipCore(
        statusFor = { r -> if (r.method == "MESSAGE" && r.info().callToFunctionalAlias == true) 300 else null },
        refusalBodyFor = { McdataInfo.CONTENT_TYPE to McdataInfo(requestUri = bob).encode().toByteArray() },
        bodyFor = { r ->
            if (r.method != "MESSAGE") null else when (r.info().requestType) {
                "ad-hoc-group-determination", "ad-hoc-group-sds" ->
                    McdataInfo.CONTENT_TYPE to McdataInfo(callingGroupId = adhocGroup, preconfiguredGroup = answered).encode().toByteArray()
                else -> null
            }
        }).also { cores += it }

    private var client: McxClient? = null

    private fun start(adhoc: Boolean, answered: String? = security): McxClient {
        val c = McxClient(CoroutineScope(SupervisorJob() + Dispatchers.Default), config(adhoc), noHttp, connector = { _, _ -> core(answered) })
        client = c
        c.tokens = Tokens(accessToken = "AT", idToken = "ID", expiresAt = System.currentTimeMillis() / 1000 + 3600,
            mcpttId = null, mcdataId = alice, mcvideoId = null, sipUri = null, clientId = null, refreshToken = "RT", nonce = "n")
        c.serviceProtection = mapOf("mcdata" to (false to false))
        c.mcpttGroupKeys = GroupKeys().also { it.add(security, gmk(security)) }
        c.start()
        val end = System.currentTimeMillis() + 10_000
        // With a KMS configured and none reachable the services stay unauthorised ("limited-service"); the flow is up.
        while (c.status.value.phase !in setOf("ready", "limited-service")) { if (System.currentTimeMillis() > end) throw AssertionError("not ready"); Thread.sleep(20) }
        return c
    }
    @After fun stop() { client?.stop() }

    private fun gmk(group: String): KeyMessage {
        val unix = System.currentTimeMillis() / 1000
        return KeyMessage(Random.nextBytes(16), Random.nextBytes(16), 0x0345678L, unix + Mikey.NTP_EPOCH,
            KeyProperties(0, 1, unix - 60, unix + 3600, "", listOf(group)))
    }

    private fun messages(): List<SipRequest> = cores.last().requests.filter { it.method == "MESSAGE" }

    /**
     * §9.2.2.2.1 3A) a) iv) A) with §24.2.7.2: the determination first, then the SDS to the ad hoc group with its stored
     * preconfigured group, the payload under that group's GMK (§24.1).
     */
    @Test fun aProtectedAdhocSdsToUsersIsPrecededByTheDetermination() = runBlocking {
        val c = start(adhoc = true)
        val sds = McdataService(c)
        val sent = sds.sendAdhoc(AdhocTarget.parse("$bob,$carol"), "secret")
        val (determination, message) = messages()
        assertEquals("ad-hoc-group-determination", determination.info().requestType)
        assertEquals(listOf(bob, carol), determination.list())
        assertEquals(Icsi.MCDATA, determination.headers["P-Preferred-Service"])
        assertEquals("ad-hoc-group-sds", message.info().requestType)
        assertEquals(adhocGroup, message.info().requestUri)
        assertEquals(security, message.info().preconfiguredGroup)
        assertNull(message.list())
        val payload = message.payload()
        assertEquals(0x40, payload[0].toInt() and 0x40)
        val protection = c.mcdataProtection!!
        assertEquals("secret", DataPayload.decode(protection.open(payload, alice, adhocGroup, security)).payloads.single().text)
        assertEquals(security, sent.keyGroup)
        assertEquals(adhocGroup, sent.target)
        assertEquals(security, protection.adhocKnownGroup(adhocGroup))
        // A reply to the ad hoc group goes at once, under the same group.
        sds.sendAdhoc(AdhocTarget(group = adhocGroup), "again")
        assertEquals(3, messages().size)
        assertEquals(security, messages().last().info().preconfiguredGroup)
    }

    /** A client configured for the security of ad hoc groups sends none in the clear: a determination without a group stops it. */
    @Test fun noAdhocPayloadInTheClearWhenConfigured() = runBlocking {
        val c = start(adhoc = true, answered = null)
        assertTrue(runCatching { McdataService(c).sendAdhoc(AdhocTarget.parse(bob), "secret") }.exceptionOrNull() is SdsError)
        assertEquals(listOf("ad-hoc-group-determination"), messages().map { it.info().requestType })
    }

    /** Without the configuration an ad hoc group SDS goes as before: no determination, in the clear. */
    @Test fun withoutConfiguredGroupsAnAdhocSdsIsInTheClear() = runBlocking {
        val c = start(adhoc = false, answered = null)
        McdataService(c).sendAdhoc(AdhocTarget.parse(bob), "plain")
        val message = messages().single()
        assertEquals("ad-hoc-group-sds", message.info().requestType)
        assertEquals("plain", DataPayload.decode(message.payload()).payloads.single().text)
    }

    /**
     * §9.2.2.2.1 2)c) and the 300 of §9.2.2.4.2 5)b)ii): the request to a functional alias does not carry the payload in
     * the clear (the user it stands for is not known: no PCK can be made for them yet); the request to the selected user
     * is protected with a PCK, which here cannot be had (no KMS): nothing goes in the clear, the SDS fails.
     */
    @Test fun anSdsToAnAliasNeverCarriesItsPayloadInTheClear() = runBlocking {
        val c = start(adhoc = false)
        val sds = McdataService(c)
        assertTrue(runCatching { sds.send(alias, "for the dispatcher", group = false, toAlias = true) }.exceptionOrNull() is SdsError)
        val first = messages().first()
        assertEquals(true, first.info().callToFunctionalAlias)
        assertEquals(listOf(alias), first.list())
        assertEquals(0x40, first.payload()[0].toInt() and 0x40)
        for (m in messages()) assertFalse(String(m.body, Charsets.ISO_8859_1).contains("for the dispatcher"))
    }
}
