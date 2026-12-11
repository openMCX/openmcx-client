//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.sip

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayOutputStream
import java.io.InputStream
import java.io.OutputStream
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.LinkedBlockingQueue

/**
 * SIP digest as TS 33.203 annex N (clause N.2.1.1) against a fake registrar on an in-memory connection: the
 * challenge answered is the first one the UE supports (SHA-256 before MD5), and the 2xx has to carry the home
 * network's response digest (RFC 7616 §3.5).
 */
class DigestRegistrationTest {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    @After fun tearDown() = scope.cancel()

    /** The registrar's side of the connection: [answer] gives the response to each request. */
    private class Registrar(val answer: (SipRequest) -> SipResponse) : Connection {
        val requests = CopyOnWriteArrayList<SipRequest>()
        private val toClient = LinkedBlockingQueue<ByteArray>()
        private val framer = StreamFramer()
        override val localHost = "10.0.0.5"
        override val localPort = 40000
        override val transport = "TCP"
        override val input: InputStream = object : InputStream() {
            private var current = ByteArray(0)
            private var at = 0
            override fun read(): Int = ByteArray(1).let { if (read(it, 0, 1) < 0) -1 else it[0].toInt() and 0xff }
            override fun read(buffer: ByteArray, offset: Int, length: Int): Int {
                if (at == current.size) { current = toClient.take(); at = 0 }
                if (current.isEmpty()) { toClient.put(current); return -1 }
                val count = minOf(length, current.size - at)
                System.arraycopy(current, at, buffer, offset, count)
                at += count
                return count
            }
        }
        override val output: OutputStream = object : OutputStream() {
            private val pending = ByteArrayOutputStream()
            override fun write(byte: Int) = pending.write(byte)
            override fun write(buffer: ByteArray, offset: Int, length: Int) = pending.write(buffer, offset, length)
            override fun flush() {
                val bytes = pending.toByteArray().also { pending.reset() }
                for (item in framer.feed(bytes, bytes.size)) (((item as? Framed.Message)?.message) as? SipRequest)?.let {
                    requests += it
                    toClient.put(answer(it).encode())
                }
            }
        }
        override fun close() { toClient.put(ByteArray(0)) }
    }

    private fun reply(request: SipRequest, status: Int, reason: String, vararg extra: Pair<String, String>): SipResponse {
        val headers = Headers()
        request.headers.all("Via").forEach { headers.add("Via", it) }
        headers.add("From", request.headers["From"]!!).add("To", request.headers["To"]!! + ";tag=registrar")
            .add("Call-ID", request.callId).add("CSeq", request.headers["CSeq"]!!)
        extra.forEach { headers.add(it.first, it.second) }
        return SipResponse(status, reason, headers)
    }

    private val realm = "mcx.test"
    private val password = "alice-secret"

    /** The registrar's check of a response (RFC 7616 §3.4.1) and its Authentication-Info (§3.5), or null when wrong. */
    private fun authenticationInfo(request: SipRequest): String? {
        val auth = DigestChallenge.authParams(request.headers["Authorization"]!!.removePrefix("Digest"))
        val name = if (auth["algorithm"] == "SHA-256") "SHA-256" else "MD5"
        val hash = { text: String -> DigestAuth.hex(name, text) }
        val ha1 = hash("alice:$realm:$password")
        val tail = "${auth["nonce"]}:${auth["nc"]}:${auth["cnonce"]}:auth"
        if (auth["response"] != hash("$ha1:$tail:${hash("REGISTER:${auth["uri"]}")}")) return null
        return "nextnonce=\"${auth["nonce"]}\", qop=auth, rspauth=\"${hash("$ha1:$tail:${hash(":${auth["uri"]}")}")}\", " +
            "cnonce=\"${auth["cnonce"]}\", nc=${auth["nc"]}"
    }

    private fun register(challenges: List<String>, granted: (SipRequest) -> SipResponse): Pair<Registrar, SipResponse> = runBlocking {
        val registrar = Registrar { request ->
            if (request.headers["Authorization"] == null)
                reply(request, 401, "Unauthorized", *challenges.map { "WWW-Authenticate" to it }.toTypedArray())
            else granted(request)
        }
        val ua = UserAgent(scope, UaIdentity("sip:alice@mcx.test", "alice", password, realm, "urn:uuid:1"), transactionTimeoutMs = 5_000)
        val flow = SipFlow(scope, registrar, { ua.receive(it) }, keepaliveMs = 0)
        ua.flow = flow
        flow.start()
        val request = ua.newRequest("REGISTER", "sip:mcx.test", NameAddr("sip:alice@mcx.test"))
        request.headers.add("Contact", "<sip:alice@10.0.0.5:40000;transport=tcp>").add("Expires", "600")
        registrar to withTimeout(10_000) { ua.send(request) }
    }

    private val both = listOf(
        "Digest realm=\"mcx.test\", nonce=\"nonce-sha-256\", algorithm=SHA-256, qop=\"auth\"",
        "Digest realm=\"mcx.test\", nonce=\"nonce-md5\", algorithm=MD5, qop=\"auth\"",
    )

    @Test fun answersTheSha256ChallengeListedFirstAndAuthenticatesTheNetwork() {
        val (registrar, response) = register(both) { request ->
            authenticationInfo(request)?.let { reply(request, 200, "OK", "Authentication-Info" to it) } ?: reply(request, 403, "Forbidden")
        }
        assertEquals(200, response.status)
        val auth = DigestChallenge.authParams(registrar.requests.last().headers["Authorization"]!!.removePrefix("Digest"))
        assertEquals("SHA-256", auth["algorithm"]); assertEquals("nonce-sha-256", auth["nonce"])
        assertEquals("auth", auth["qop"]); assertEquals("00000001", auth["nc"])
        assertEquals(1, registrar.requests.last().headers.all("Authorization").size)
    }

    @Test fun answersMd5WhenTheFirstAlgorithmIsNotSupported() {
        val challenges = listOf("Digest realm=\"mcx.test\", nonce=\"nonce-512\", algorithm=SHA-512-256, qop=\"auth\"", both[1])
        val (registrar, response) = register(challenges) { request ->
            authenticationInfo(request)?.let { reply(request, 200, "OK", "Authentication-Info" to it) } ?: reply(request, 403, "Forbidden")
        }
        assertEquals(200, response.status)
        val auth = DigestChallenge.authParams(registrar.requests.last().headers["Authorization"]!!.removePrefix("Digest"))
        assertEquals("MD5", auth["algorithm"]); assertEquals("nonce-md5", auth["nonce"])
    }

    @Test fun aWrongResponseDigestFailsTheRegistration() {
        val (_, response) = register(both) { request ->
            reply(request, 200, "OK", "Authentication-Info" to authenticationInfo(request)!!.replace(Regex("rspauth=\"[0-9a-f]{8}"), "rspauth=\"00000000"))
        }
        assertEquals(403, response.status)
        assertEquals("Network authentication failed", response.reason)
    }

    @Test fun aMissingResponseDigestFailsTheRegistration() {
        val (_, response) = register(both) { request -> reply(request, 200, "OK") }
        assertEquals(403, response.status)
    }

    /** A registrar that offers no qop (OpenMCS 1.0.0: MD5 without qop) gives no response digest to compare. */
    @Test fun aChallengeWithoutQopIsAnsweredAsBefore() {
        val (registrar, response) = register(listOf("Digest realm=\"mcx.test\", nonce=\"old-nonce\", algorithm=MD5")) { request -> reply(request, 200, "OK") }
        assertEquals(200, response.status)
        val auth = DigestChallenge.authParams(registrar.requests.last().headers["Authorization"]!!.removePrefix("Digest"))
        assertNull(auth["qop"])
        assertEquals(DigestAuth.hex("MD5", "${DigestAuth.hex("MD5", "alice:mcx.test:$password")}:old-nonce:${DigestAuth.hex("MD5", "REGISTER:sip:mcx.test")}"),
            auth["response"])
    }

    /** RFC 7616 §3.4: the nonce count is that of the nonce, each nonce in use having its own. */
    @Test fun eachNonceHasItsCount() {
        val digest = DigestAuth("alice", password)
        val registrar = DigestChallenge.parse(both[0])
        val proxy = DigestChallenge.parse(both[1])
        val counts = listOf(registrar, proxy, registrar, proxy, proxy).map { digest.credentials(it, "MESSAGE", "sip:mcx.test").nc }
        assertEquals(listOf("00000001", "00000001", "00000002", "00000002", "00000003"), counts)
    }

    /**
     * RFC 7616 §3.4: concurrent requests reach the wire in the order of their nonce counts, though the body protection
     * of the first takes longer (a proxy checking the count, Kamailio's nonce_count, refuses a lower one as stale).
     */
    @Test fun concurrentRequestsReachTheWireInNonceCountOrder() = runBlocking {
        val proxyChallenge = "Digest realm=\"mcx.test\", nonce=\"proxy-nonce\", algorithm=SHA-256, qop=\"auth\""
        val registrar = Registrar { request ->
            if (request.headers["Proxy-Authorization"] == null) reply(request, 407, "Proxy Authentication Required", "Proxy-Authenticate" to proxyChallenge)
            else reply(request, 200, "OK")
        }
        val ua = UserAgent(scope, UaIdentity("sip:alice@mcx.test", "alice", password, realm, "urn:uuid:1"), transactionTimeoutMs = 5_000)
        val flow = SipFlow(scope, registrar, { ua.receive(it) }, keepaliveMs = 0)
        ua.flow = flow
        flow.start()
        fun message(slow: Boolean) = ua.newRequest("MESSAGE", "sip:bob@mcx.test", NameAddr("sip:bob@mcx.test")).let {
            it.headers.add("Content-Type", "text/plain")
            SipRequest(it.method, it.uri, it.headers, (if (slow) "slow" else "fast").toByteArray())
        }
        withTimeout(10_000) { ua.send(message(false)) }
        ua.outgoingBodies = { transmission, parts ->
            if (String(transmission.message.body) == "slow") Thread.sleep(300)
            parts
        }
        withTimeout(10_000) {
            val slow = scope.async { ua.send(message(true)) }
            Thread.sleep(50)
            val fast = scope.async { ua.send(message(false)) }
            assertEquals(200, slow.await().status); assertEquals(200, fast.await().status)
        }
        val counts = registrar.requests.mapNotNull { it.headers["Proxy-Authorization"] }
            .map { DigestChallenge.authParams(it.removePrefix("Digest"))["nc"]!!.toInt(16) }
        assertEquals(listOf(1, 2, 3), counts)
        flow.close()
    }

    /** RFC 7616 §3.5 with the values of §3.9.1: rspauth is the response with A2 = ":" request-uri. */
    @Test fun responseDigestOfRfc7616() {
        val challenge = DigestChallenge.parse("Digest realm=\"http-auth@example.org\", qop=\"auth, auth-int\", algorithm=SHA-256, " +
            "nonce=\"7ypf/xlj9XXwfDPEoM4URrv/xwf94BcCAzFZH4GiTo0v\"")
        val made = DigestAuth("Mufasa", "Circle of Life").credentials(challenge, "GET", "/dir/index.html",
            cnonce = "f2/wE4q74E6zIJEtWaHKaf5wv/H5QzzpXusqGemxURZJ")
        assertEquals("86d3b25618d41854ca5039a5d7e53ff6355d5134a9b1fb088a78ac3c462195a0", made.rspauth)
        val info = "qop=auth, rspauth=\"${made.rspauth}\", cnonce=\"${made.cnonce}\", nc=00000001"
        assertTrue(made.networkAuthenticated(info))
        assertFalse(made.networkAuthenticated(info.replace("nc=00000001", "nc=00000002")))
        assertFalse(made.networkAuthenticated(null))
        assertTrue(challenge.supported)
        assertFalse(DigestChallenge.parse("Digest realm=\"r\", nonce=\"n\", algorithm=SHA-256, qop=\"auth-int\"").supported)
        assertFalse(DigestChallenge.parse("Digest realm=\"r\", nonce=\"n\", algorithm=AKAv1-MD5, qop=\"auth\"").supported)
    }
}
