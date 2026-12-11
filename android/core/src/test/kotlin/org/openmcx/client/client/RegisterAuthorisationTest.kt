//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Multipart
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.idms.Tokens
import org.openmcx.client.mcptt.McpttInfo
import org.openmcx.client.sip.SipRequest
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

/**
 * The service authorisation by REGISTER (TS 24.379, TS 24.281 and TS 24.282 §7.2.1; `mcptt.authorise_by_register`): each
 * service's info body with the access token and the client ID in a REGISTER on the client's registration, no
 * poc-settings PUBLISH with a token (§7.2.2); the MCPTT and MCVideo service settings by the PUBLISH of §7.2.3; a refused
 * REGISTER tried again on the same registration; the log-off.
 */
class RegisterAuthorisationTest {
    private fun config(byRegister: String) = ClientConfig.parse("""{
        "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
        "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
        "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8902/callback"},
        "cms": "https://cms", "gms": "https://gms",
        "mcptt": {"user_id": "sip:alice.mcptt@mcx.test", "psi": "sip:mcptt@mcx.test", "groups": [],
                  "answer_mode": "automatic", "session_expires": 1800, "manual_answer_timeout": 20,
                  "subscribe_configuration": false, "subscribe_group_documents": false $byRegister},
        "mcdata": {"user_id": "sip:alice.mcdata@mcx.test", "psi": "sip:mcdata@mcx.test", "groups": []},
        "mcvideo": {"user_id": "sip:alice.mcvideo@mcx.test", "psi": "sip:mcvideo@mcx.test", "groups": []},
        "recovery": {"first_retry_ms": 300, "last_retry_ms": 600},
        "media": {"port_range": [20000, 20400], "amr_wb_mode": 2}}""")

    private val http = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) =
            HttpResponse(500, emptyMap(), ByteArray(0))
    }

    private fun tokens() = Tokens(accessToken = "AT", idToken = "ID", expiresAt = System.currentTimeMillis() / 1000 + 3600,
        mcpttId = "sip:alice.mcptt@mcx.test", mcdataId = "sip:alice.mcdata@mcx.test", mcvideoId = "sip:alice.mcvideo@mcx.test",
        sipUri = null, clientId = null, refreshToken = "RT", nonce = "n")

    private fun waitFor(what: String, seconds: Int = 10, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + seconds * 1000L
        while (!condition()) {
            if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what")
            Thread.sleep(50)
        }
    }

    private fun start(byRegister: String, cores: MutableList<FakeSipCore>, statusFor: (SipRequest) -> Int? = { null }): McxClient {
        val client = McxClient(CoroutineScope(SupervisorJob() + Dispatchers.Default), config(byRegister), http,
            connector = { _, _ -> FakeSipCore(statusFor = statusFor).also { cores += it } })
        client.tokens = tokens()
        client.serviceProtection = mapOf("mcptt" to (false to false), "mcdata" to (false to false), "mcvideo" to (false to false))
        client.start()
        return client
    }

    private fun parts(request: SipRequest) = if (request.body.isEmpty()) emptyList() else Multipart.parse(request.contentType, request.body)
    /** The service ("mcptt", "mcdata", "mcvideo") whose info body [request] carries, if any. */
    private fun infoOf(request: SipRequest): String? = parts(request).firstNotNullOfOrNull {
        Regex("""application/vnd\.3gpp\.(mcptt|mcdata|mcvideo)-info\+xml""").matchEntire(it.mediaType)?.groupValues?.get(1) }
    private fun registers(core: FakeSipCore) = core.requests.filter { it.method == "REGISTER" && it.headers["Expires"] != "0" }
    private fun settings(core: FakeSipCore) = core.requests.filter { it.method == "PUBLISH" && it.headers["Event"] == "poc-settings" }
    private fun withToken(request: SipRequest) = "access-token" in String(request.body)

    @Test
    fun theSettingIsOffByDefault() {
        assertFalse(config("").mcptt!!.authoriseByRegister)
        assertTrue(config(""", "authorise_by_register": true""").mcptt!!.authoriseByRegister)
        assertTrue(config("").mcptt!!.conferenceAutoSubscribe)
        assertFalse(config(""", "conference_auto_subscribe": false""").mcptt!!.conferenceAutoSubscribe)
    }

    /** Off (the default): the poc-settings PUBLISH of §7.2.2 carries the token; the one REGISTER has no body. */
    @Test
    fun byPublishWithoutTheSetting() = runBlocking {
        val cores = CopyOnWriteArrayList<FakeSipCore>()
        val client = start("", cores)
        waitFor("authorised") { client.status.value.let { it.mcptt.authorised && it.mcdata.authorised && it.mcvideo.authorised } }
        assertEquals(1, registers(cores[0]).size)
        assertTrue(registers(cores[0]).all { it.body.isEmpty() })
        assertEquals(3, settings(cores[0]).count(::withToken))
        assertFalse(client.status.value.mcptt.byRegister)
        client.stop()
    }

    @Test
    fun eachServiceAuthorisedInARegister() = runBlocking {
        val cores = CopyOnWriteArrayList<FakeSipCore>()
        val client = start(""", "authorise_by_register": true""", cores)
        waitFor("authorised") { client.status.value.let { it.mcptt.authorised && it.mcdata.authorised && it.mcvideo.authorised } }
        waitFor("the MCPTT and MCVideo settings published") { settings(cores[0]).size >= 2 }
        val core = cores[0]
        val sent = registers(core)
        // The registration, then one REGISTER per service on it (RFC 3261 §10.2.4: the Call-ID kept, the CSeq raised).
        assertEquals(4, sent.size)
        assertTrue(sent[0].body.isEmpty())
        assertEquals(setOf("mcptt", "mcdata", "mcvideo"), sent.drop(1).mapNotNull(::infoOf).toSet())
        assertEquals(1, sent.map { it.callId }.toSet().size)
        assertEquals(sent.map { it.cseq.number }.sorted(), sent.map { it.cseq.number })
        assertEquals(4, sent.map { it.cseq.number }.toSet().size)
        for (register in sent.drop(1)) {
            // §7.2.1 1), 2): the access token and the client ID; the Contact of the registration, with its feature tags.
            assertTrue(String(register.body), ">AT<" in String(register.body))
            assertTrue(String(register.body), "urn:uuid:1" in String(register.body))
            assertEquals(sent[0].headers["Contact"], register.headers["Contact"])
            assertEquals("3600", register.headers["Expires"])
            assertEquals(1, parts(register).size)
        }
        val mcptt = McpttInfo.parse(parts(sent.first { infoOf(it) == "mcptt" }).single().text)
        assertEquals("AT", mcptt.accessToken)
        assertEquals("urn:uuid:1", mcptt.clientId)
        assertNull(mcptt.requestUri)
        // No token in a PUBLISH; the MCPTT and MCVideo service settings by the PUBLISH of §7.2.3, none for MCData.
        assertTrue(settings(core).none(::withToken))
        assertEquals(listOf("sip:mcptt@mcx.test", "sip:mcvideo@mcx.test"), settings(core).map { it.uri }.sorted())
        assertTrue(settings(core).all { r -> parts(r).any { it.mediaType == "application/poc-settings+xml" } && r.headers["Expires"] == "4294967295" })
        val status = client.status.value
        assertTrue(status.mcptt.byRegister && status.mcdata.byRegister && status.mcvideo.byRegister)
        assertEquals("ready", status.phase)
        // The log-off: the publications removed (§7.2.1A NOTE 3), then the de-registration, which is MCData's log-off.
        client.logOff()
        val removed = settings(core).filter { it.headers["Expires"] == "0" }
        assertEquals(listOf("sip:mcptt@mcx.test", "sip:mcvideo@mcx.test"), removed.map { it.uri }.sorted())
        assertTrue(removed.all { it.headers["SIP-If-Match"] != null })
        assertEquals(1, core.requests.count { it.method == "REGISTER" && it.headers["Expires"] == "0" })
        assertFalse(client.status.value.mcdata.authorised)
        assertFalse(client.status.value.mcptt.authorised)
        client.stop()
    }

    /** A refused REGISTER of one service: that service is tried again on the same registration, the others stay. */
    @Test
    fun refusedRegisterIsRetried() = runBlocking {
        val refusals = AtomicInteger()
        val cores = CopyOnWriteArrayList<FakeSipCore>()
        val client = start(""", "authorise_by_register": true""", cores) { request ->
            if (request.method == "REGISTER" && infoOf(request) == "mcvideo" && refusals.getAndIncrement() < 2) 403 else null
        }
        waitFor("MCVideo authorised after the retries") { client.status.value.mcvideo.authorised }
        assertTrue(client.status.value.mcptt.authorised)
        assertNull(client.status.value.mcvideo.refused)
        assertEquals(1, cores.size)
        assertEquals(3, registers(cores[0]).count { infoOf(it) == "mcvideo" })
        assertEquals(1, registers(cores[0]).count { infoOf(it) == "mcptt" })
        assertTrue(client.status.value.registered)
        client.stop()
    }
}
