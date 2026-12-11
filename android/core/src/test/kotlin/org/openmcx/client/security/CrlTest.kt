//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.security

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.http.Endpoints
import java.net.InetAddress
import java.net.ServerSocket
import java.security.KeyStore
import java.security.cert.CertificateException
import java.security.cert.CertificateFactory
import java.security.cert.X509CRL
import java.security.cert.X509Certificate
import java.util.concurrent.atomic.AtomicInteger
import javax.net.ssl.TrustManagerFactory
import javax.net.ssl.X509ExtendedTrustManager
import javax.net.ssl.X509TrustManager
import kotlin.concurrent.thread

/**
 * CRL revocation by distribution points (CrlRevocation, CrlTrust), against the test CA of resources/crl (make.sh) and a
 * loopback HTTP server standing in for http://crl.test/ca.crl: TS 33.310 V19.5.0 clauses 6.1a, 6.3.1, 7.1 and 7.6;
 * RFC 5280 sections 4.2.1.13 and 6.3.3.
 */
class CrlTest {
    private fun bytes(name: String) = CrlTest::class.java.classLoader!!.getResourceAsStream("crl/$name")!!.use { it.readBytes() }
    private fun certificate(name: String) =
        CertificateFactory.getInstance("X.509").generateCertificate(bytes(name).inputStream()) as X509Certificate

    private val ca = certificate("ca.crt")
    private val leaf = certificate("leaf.crt")
    private val leafWithoutPoint = certificate("leaf-nodp.crt")
    private val valid = bytes("valid.crl")
    private val revoked = bytes("revoked.crl")
    private val thisUpdate = (CertificateFactory.getInstance("X.509").generateCRL(valid.inputStream()) as X509CRL).thisUpdate.time
    private var now = thisUpdate + 86_400_000L

    /** The distribution point: answers every GET with the status and body set last, counting the requests. */
    private class Point {
        @Volatile var status = 200
        @Volatile var body = ByteArray(0)
        val requests = AtomicInteger()
        val server = ServerSocket(0, 8, InetAddress.getLoopbackAddress())
        val endpoints = Endpoints.of(mapOf("crl.test:80" to "127.0.0.1:${server.localPort}"))

        init {
            thread(isDaemon = true) {
                while (!server.isClosed) {
                    val socket = runCatching { server.accept() }.getOrNull() ?: break
                    socket.use {
                        val input = it.getInputStream().bufferedReader(Charsets.ISO_8859_1)
                        while (!input.readLine().isNullOrEmpty()) Unit
                        requests.incrementAndGet()
                        val out = it.getOutputStream()
                        out.write("HTTP/1.1 $status X\r\nContent-Length: ${body.size}\r\nConnection: close\r\n\r\n".toByteArray())
                        out.write(body)
                        out.flush()
                    }
                }
            }
        }

        fun answer(status: Int, body: ByteArray) { this.status = status; this.body = body }
    }

    private val point = Point()

    @After
    fun close() = point.server.close()

    private fun revocation(limits: CrlRevocation.Limits = CrlRevocation.Limits(retryAfterMs = 0)) =
        CrlRevocation(HttpCrlFetcher(point.endpoints), limits, clock = { now })

    private fun refused(what: String, revocation: CrlRevocation, chain: List<X509Certificate> = listOf(leaf, ca)) {
        val error = assertThrows(what, CertificateException::class.java) { revocation.check(chain, listOf(ca)) }
        assertTrue(what, error.message!!.isNotEmpty())
    }

    @Test
    fun distributionPointsOfACertificate() {
        assertEquals(listOf("http://crl.test/ca.crl"), CrlRevocation.distributionPoints(leaf))
        assertNull(CrlRevocation.distributionPoints(leafWithoutPoint))
        assertNull(CrlRevocation.distributionPoints(ca))
    }

    @Test
    fun aValidCrlPassesAndIsCached() {
        point.answer(200, valid)
        val revocation = revocation()
        revocation.check(listOf(leaf, ca), listOf(ca))
        revocation.check(listOf(leaf), listOf(ca)) // the issuer from the anchors
        assertEquals("clause 7.6: the cached CRL serves the next handshake", 1, point.requests.get())
    }

    @Test
    fun aListedCertificateIsRefused() {
        point.answer(200, revoked)
        refused("a certificate the distribution point's CRL lists", revocation())
    }

    @Test
    fun noValidCrlIsAnError() {
        // Clause 7.6: "If no valid CRL can be fetched ... treat this as an error".
        point.answer(404, ByteArray(0))
        refused("a distribution point answering 404", revocation())
        point.answer(200, "not a CRL".toByteArray())
        refused("a distribution point answering no CRL", revocation())
        // Clause 6.1a: version 2, not signed with SHA-1; clause 7.6: no delta CRL.
        point.answer(200, bytes("v1.crl"))
        refused("a version 1 CRL", revocation())
        point.answer(200, bytes("sha1.crl"))
        refused("a CRL signed with SHA-1", revocation())
        point.answer(200, bytes("delta.crl"))
        refused("a delta CRL", revocation())
        // RFC 5280 section 6.3.3 (f): a CRL under the issuer's name that its key did not sign.
        point.answer(200, bytes("other.crl"))
        refused("another CA's CRL", revocation())
        // RFC 5280 section 6.3.3 (a)(1): past its nextUpdate.
        point.answer(200, valid)
        now = Long.MAX_VALUE / 2
        refused("an expired CRL", revocation())
        now = thisUpdate + 86_400_000L
        // The size limit.
        refused("a CRL beyond the size limit", revocation(CrlRevocation.Limits(retryAfterMs = 0, maxCrlBytes = 64)))
    }

    @Test
    fun aCertificateWithoutADistributionPointIsNotChecked() {
        point.answer(404, ByteArray(0))
        revocation().check(listOf(leafWithoutPoint, ca), listOf(ca))
        assertEquals(0, point.requests.get())
    }

    @Test
    fun refreshAndFailedFetches() {
        point.answer(200, valid)
        val revocation = revocation(CrlRevocation.Limits(refreshAfterMs = 60_000, retryAfterMs = 30_000))
        revocation.check(listOf(leaf, ca), listOf(ca))
        // Past the refresh time the CRL is fetched again: revoked since, refused.
        now += 61_000
        point.answer(200, revoked)
        refused("a certificate revoked since the cached CRL", revocation)
        // A failed refresh keeps the cached CRL while it is valid, and the point is not asked again before the retry time.
        now += 61_000
        point.answer(503, ByteArray(0))
        val before = point.requests.get()
        refused("the cached CRL listing it stays in use", revocation)
        assertEquals(before + 1, point.requests.get())
        refused("no new fetch within the retry time", revocation)
        assertEquals(before + 1, point.requests.get())
        now += 31_000
        point.answer(200, valid)
        revocation.check(listOf(leaf, ca), listOf(ca))
    }

    @Test
    fun theTrustManagerChecksAfterThePlatformsVerification() {
        val store = KeyStore.getInstance(KeyStore.getDefaultType()).apply { load(null, null); setCertificateEntry("ca", ca) }
        val inner = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm()).apply { init(store) }
            .trustManagers.filterIsInstance<X509TrustManager>().first()
        val trust = CrlTrust.wrap(inner, revocation())
        assertTrue("an extended trust manager stays extended", trust is X509ExtendedTrustManager)
        point.answer(200, valid)
        trust.checkServerTrusted(arrayOf(leaf), "ECDHE_ECDSA")
        val listed = CrlTrust.wrap(inner, revocation())
        point.answer(200, revoked)
        assertThrows(CertificateException::class.java) { listed.checkServerTrusted(arrayOf(leaf), "ECDHE_ECDSA") }
        // The platform's own verification comes first: a certificate of another CA fails before any fetch.
        val requests = point.requests.get()
        assertThrows(CertificateException::class.java) {
            listed.checkServerTrusted(arrayOf(certificate("other-ca.crt")), "ECDHE_ECDSA")
        }
        assertEquals(requests, point.requests.get())
        // Pem.sslContext with a revocation check builds such trust managers.
        assertTrue(Pem.trustManagers(store, revocation()).all { it !is X509TrustManager || it is X509ExtendedTrustManager })
    }
}
