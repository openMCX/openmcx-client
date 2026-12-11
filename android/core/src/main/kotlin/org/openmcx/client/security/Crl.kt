//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.security

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.InputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.net.URI
import java.security.cert.CertificateException
import java.security.cert.CertificateFactory
import java.security.cert.X509CRL
import java.security.cert.X509Certificate
import javax.net.ssl.SSLEngine
import javax.net.ssl.X509ExtendedTrustManager
import javax.net.ssl.X509TrustManager
import org.openmcx.client.http.Endpoints

/**
 * Certificate revocation by CRLs retrieved from the CRL distribution points the received certificates name: TS 33.310
 * V19.5.0 clauses 6.3.1 ("Validity of certificates received from the TLS entity shall be verified by CRLs ... based on
 * the CRL Distribution Point ... extensions in the certificates"), 7.1 (HTTP, "accessible without relying on a secure
 * connection") and 7.6 (a cached CRL while valid, else a new one; none to be had is an error), with the CRL profile of
 * clause 6.1a (version 2, not signed with MD2, MD5 or SHA-1; full CRLs only, clause 7.6) and RFC 5280 sections
 * 4.2.1.13, 5 and 6.3. TS 33.180 V19.4.0 clause 6.1.1 asks the same of the MC client's TLS.
 *
 * Every certificate of a verified chain that names http distribution points is checked against the CRL of its issuer
 * from the first of them that gives one; a certificate that names none is not checked (the C++ programs do the same,
 * mcx/crl.hpp in openmcs-server). The limits are OpenMCS's choices, as in the C++ programs: a fetch is given 5 s, a
 * CRL at most 1 MiB, the cache 32 distribution points (least recently used evicted); a CRL is used until its
 * nextUpdate but fetched again after an hour, and a failed refetch keeps the cached CRL while it is valid; after a
 * failed fetch the distribution point is not asked again for 30 s.
 */
class CrlRevocation(
    private val fetcher: CrlFetcher,
    private val limits: Limits = Limits(),
    private val clock: () -> Long = System::currentTimeMillis,
    private val events: (kind: String, uri: String, detail: String) -> Unit = { _, _, _ -> },
) {
    data class Limits(
        val fetchTimeoutMs: Int = 5_000,
        val maxCrlBytes: Int = 1 shl 20,
        val cacheEntries: Int = 32,
        val refreshAfterMs: Long = 3_600_000,
        val retryAfterMs: Long = 30_000,
    )

    private class Entry(var crl: X509CRL? = null, var fetchedAt: Long = 0, var retryAt: Long = 0, var usedAt: Long = 0)

    private val cache = LinkedHashMap<String, Entry>()

    /**
     * Clause 6.3.1: checks the revocation status of every certificate of [chain] (the peer's, already verified) that
     * names http distribution points; [anchors] are the trust anchors, for the issuer of the chain's last certificate.
     * Throws [CertificateException] for a revoked certificate or when no valid CRL can be had (clause 7.6).
     */
    fun check(chain: List<X509Certificate>, anchors: List<X509Certificate>) = check(chain) { anchors }

    /** [check] with the trust anchors asked for only when a certificate names a distribution point. */
    fun check(chain: List<X509Certificate>, anchors: () -> List<X509Certificate>) {
        chain.forEachIndexed { index, certificate ->
            val uris = distributionPoints(certificate)?.filter { it.startsWith("http://", ignoreCase = true) } ?: return@forEachIndexed
            if (uris.isEmpty()) return@forEachIndexed
            val issuer = (chain.drop(index + 1) + anchors()).firstOrNull {
                it.subjectX500Principal == certificate.issuerX500Principal && runCatching { certificate.verify(it.publicKey) }.isSuccess
            } ?: throw CertificateException("no issuer to check the CRL of ${certificate.subjectX500Principal}")
            val crl = uris.firstNotNullOfOrNull { crlOf(it, issuer) }
                ?: throw CertificateException("no valid CRL for ${certificate.subjectX500Principal} (TS 33.310 clause 7.6)")
            if (crl.isRevoked(certificate)) throw CertificateException("certificate revoked: ${certificate.subjectX500Principal}")
        }
    }

    /** Clause 7.6: the cache's CRL of [uri] while valid and not due for a refresh, else a newly fetched one; null without one. */
    private fun crlOf(uri: String, issuer: X509Certificate): X509CRL? {
        val now = clock()
        synchronized(cache) {
            val entry = cache[uri]
            if (entry != null) {
                entry.usedAt = now
                val valid = entry.crl?.takeIf { current(it, now) && issuedBy(it, issuer) }
                if (valid != null && now - entry.fetchedAt < limits.refreshAfterMs) return valid
                if (now < entry.retryAt) return valid
            }
        }
        val fetched = try {
            parse(fetcher.fetch(URI(uri), limits), uri)
        } catch (e: Exception) {
            synchronized(cache) {
                val entry = cache.getOrPut(uri) { Entry() }
                entry.retryAt = now + limits.retryAfterMs
                entry.usedAt = now
                val kept = entry.crl?.takeIf { current(it, now) && issuedBy(it, issuer) }
                events("crl_fetch_failed", uri, (e.message ?: e.javaClass.simpleName) + if (kept != null) " (the cached CRL stays in use)" else "")
                return kept
            }
        }
        synchronized(cache) {
            val entry = cache.getOrPut(uri) { Entry() }
            entry.crl = fetched
            entry.fetchedAt = now
            entry.usedAt = now
            entry.retryAt = if (current(fetched, now)) 0 else now + limits.retryAfterMs
            while (cache.size > maxOf(limits.cacheEntries, 1)) {
                val oldest = cache.entries.filter { it.key != uri }.minByOrNull { it.value.usedAt } ?: break
                cache.remove(oldest.key)
            }
        }
        events("crl_fetched", uri, "${fetched.revokedCertificates?.size ?: 0} revoked")
        return fetched.takeIf { current(it, now) && issuedBy(it, issuer) }
    }

    /** RFC 5280 section 6.3.3 (a)(1): thisUpdate passed, nextUpdate not. */
    private fun current(crl: X509CRL, now: Long): Boolean = crl.thisUpdate.time <= now && crl.nextUpdate.time > now

    /** RFC 5280 section 6.3.3 (f): the CRL's issuer is the certificate's, whose key signed it (and may sign CRLs). */
    private fun issuedBy(crl: X509CRL, issuer: X509Certificate): Boolean =
        crl.issuerX500Principal == issuer.subjectX500Principal &&
            issuer.keyUsage.let { it == null || it.getOrElse(6) { false } } &&
            runCatching { crl.verify(issuer.publicKey) }.isSuccess

    companion object {
        /** Clause 6.1a: CRL signatures with MD2, MD5 or SHA-1 are refused (RSA, DSA and ECDSA signature OIDs). */
        private val REFUSED_SIGNATURES = setOf(
            "1.2.840.113549.1.1.2", "1.2.840.113549.1.1.4", "1.2.840.113549.1.1.5",
            "1.2.840.10040.4.3", "1.2.840.10045.4.1",
        )
        private const val DELTA_CRL_INDICATOR = "2.5.29.27"
        private const val CRL_DISTRIBUTION_POINTS = "2.5.29.31"

        /**
         * A CRL as a distribution point serves it (DER, RFC 5280 section 4.2.1.13; PEM accepted too), in the profile of
         * clause 6.1a, a full CRL (clause 7.6) with a nextUpdate (RFC 5280 section 5.1.2.5: "Conforming CRL issuers MUST
         * include the nextUpdate time in all CRLs"). Throws otherwise.
         */
        fun parse(body: ByteArray, what: String): X509CRL {
            val crl = try {
                CertificateFactory.getInstance("X.509").generateCRL(ByteArrayInputStream(body)) as X509CRL
            } catch (e: Exception) {
                throw CertificateException("no CRL in the response: $what")
            }
            if (crl.version != 2) throw CertificateException("CRL not version 2 (TS 33.310 clause 6.1a): $what")
            if (crl.sigAlgOID in REFUSED_SIGNATURES) throw CertificateException("CRL signature algorithm refused (TS 33.310 clause 6.1a): $what")
            if (crl.getExtensionValue(DELTA_CRL_INDICATOR) != null) throw CertificateException("delta CRL refused (TS 33.310 clause 7.6): $what")
            if (crl.nextUpdate == null) throw CertificateException("CRL without nextUpdate (RFC 5280 section 5.1.2.5): $what")
            return crl
        }

        /**
         * RFC 5280 section 4.2.1.13: the URIs of the full names of a certificate's CRL distribution points (a name
         * relative to the CRL issuer is skipped); null without the extension.
         */
        fun distributionPoints(certificate: X509Certificate): List<String>? {
            val wrapped = certificate.getExtensionValue(CRL_DISTRIBUTION_POINTS) ?: return null
            return runCatching {
                val value = Der(wrapped).only(0x04) // the extension's OCTET STRING
                val uris = mutableListOf<String>()
                for (point in Der(value).only(0x30).let(::Der).all()) {
                    if (point.tag != 0x30) continue
                    val name = Der(point.content).all().firstOrNull { it.tag == 0xA0 } ?: continue // distributionPoint [0]
                    val full = Der(name.content).all().firstOrNull { it.tag == 0xA0 } ?: continue // fullName [0]
                    Der(full.content).all().filter { it.tag == 0x86 }.forEach { uris += String(it.content, Charsets.US_ASCII) }
                }
                uris
            }.getOrElse { emptyList() }
        }
    }

    /** A minimal DER reader: the TLVs of one level. */
    private class Der(private val bytes: ByteArray) {
        class Tlv(val tag: Int, val content: ByteArray)

        fun all(): List<Tlv> {
            val items = mutableListOf<Tlv>()
            var at = 0
            while (at < bytes.size) {
                val tag = bytes[at++].toInt() and 0xFF
                require(tag and 0x1F != 0x1F) { "high tag number" }
                var length = bytes[at++].toInt() and 0xFF
                if (length and 0x80 != 0) {
                    val count = length and 0x7F
                    require(count in 1..3) { "DER length" }
                    length = 0
                    repeat(count) { length = (length shl 8) or (bytes[at++].toInt() and 0xFF) }
                }
                require(length >= 0 && at + length <= bytes.size) { "DER length" }
                items += Tlv(tag, bytes.copyOfRange(at, at + length))
                at += length
            }
            return items
        }

        fun only(tag: Int): ByteArray = all().single().also { require(it.tag == tag) { "DER tag" } }.content
    }
}

/** Fetches a CRL from a distribution point. */
fun interface CrlFetcher {
    fun fetch(uri: URI, limits: CrlRevocation.Limits): ByteArray
}

/**
 * TS 33.310 clause 7.1: a plain HTTP GET (no TLS, no redirect) over a socket, to the address [endpoints] gives for the
 * URI's host and port (a phone reaches the lab's servers through the provisioned address map), within the fetch
 * timeout and the size limit; the answer must be 200 with a Content-Length or ending with the connection.
 */
class HttpCrlFetcher(private val endpoints: Endpoints = Endpoints.DIRECT) : CrlFetcher {
    override fun fetch(uri: URI, limits: CrlRevocation.Limits): ByteArray {
        require(uri.scheme.equals("http", true)) { "not an http URI: $uri" }
        val host = uri.host ?: throw IllegalArgumentException("no host in $uri")
        val port = if (uri.port > 0) uri.port else 80
        val deadline = System.nanoTime() + limits.fetchTimeoutMs * 1_000_000L
        val (address, mapped) = endpoints.resolve(host, port)
        Socket().use { socket ->
            socket.soTimeout = limits.fetchTimeoutMs
            socket.connect(InetSocketAddress(address, mapped), limits.fetchTimeoutMs)
            val path = (uri.rawPath?.ifEmpty { "/" } ?: "/") + (uri.rawQuery?.let { "?$it" } ?: "")
            val hostHeader = if (port == 80) host else "$host:$port"
            socket.getOutputStream().apply {
                write("GET $path HTTP/1.1\r\nHost: $hostHeader\r\nAccept: application/pkix-crl\r\nConnection: close\r\n\r\n".toByteArray())
                flush()
            }
            val input = socket.getInputStream().buffered()
            val status = line(input, deadline) ?: throw CertificateException("no HTTP response from $uri")
            val code = status.split(' ').getOrNull(1)?.toIntOrNull() ?: throw CertificateException("bad status line from $uri")
            var length: Int? = null
            while (true) {
                val header = line(input, deadline) ?: break
                if (header.isEmpty()) break
                val name = header.substringBefore(':').trim()
                val value = header.substringAfter(':', "").trim()
                if (name.equals("Content-Length", true)) length = value.toIntOrNull()
                if (name.equals("Transfer-Encoding", true)) throw CertificateException("transfer coding not supported: $value")
            }
            if (code != 200) throw CertificateException("HTTP status $code")
            if (length != null && length > limits.maxCrlBytes) throw CertificateException("CRL larger than ${limits.maxCrlBytes} bytes")
            val out = ByteArrayOutputStream()
            val buffer = ByteArray(8192)
            while (length == null || out.size() < length) {
                if (System.nanoTime() > deadline) throw CertificateException("CRL fetch timed out")
                val wanted = if (length == null) buffer.size else minOf(buffer.size, length - out.size())
                val read = input.read(buffer, 0, wanted)
                if (read < 0) break
                out.write(buffer, 0, read)
                if (out.size() > limits.maxCrlBytes) throw CertificateException("CRL larger than ${limits.maxCrlBytes} bytes")
            }
            if (length != null && out.size() < length) throw CertificateException("CRL truncated")
            return out.toByteArray()
        }
    }

    /** A CRLF-terminated header line (at most 8 KiB), or null at the end of the stream. */
    private fun line(input: InputStream, deadline: Long): String? {
        val out = ByteArrayOutputStream()
        while (true) {
            if (System.nanoTime() > deadline) throw CertificateException("CRL fetch timed out")
            val b = input.read()
            if (b < 0) return if (out.size() == 0) null else out.toString(Charsets.ISO_8859_1.name())
            if (b == '\n'.code) return out.toString(Charsets.ISO_8859_1.name()).trimEnd('\r')
            out.write(b)
            if (out.size() > 8192) throw CertificateException("HTTP header line too long")
        }
    }
}

/**
 * The trust of a TLS context with the revocation check of [CrlRevocation] after [inner]'s verification, of server
 * and client certificates. An [X509ExtendedTrustManager] stays one, so that the platform keeps the endpoint
 * identification it does in it; a plain [X509TrustManager] stays plain, so that the platform adds it.
 */
object CrlTrust {
    fun wrap(inner: X509TrustManager, revocation: CrlRevocation): X509TrustManager =
        if (inner is X509ExtendedTrustManager) Extended(inner, revocation) else Plain(inner, revocation)

    /** The trust anchors, read only for a certificate with a distribution point (a system trust store's are many). */
    private fun X509TrustManager.anchors(): () -> List<X509Certificate> = { acceptedIssuers.toList() }

    private class Plain(private val inner: X509TrustManager, private val revocation: CrlRevocation) : X509TrustManager {
        override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String) {
            inner.checkClientTrusted(chain, authType)
            revocation.check(chain.toList(), inner.anchors())
        }
        override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String) {
            inner.checkServerTrusted(chain, authType)
            revocation.check(chain.toList(), inner.anchors())
        }
        override fun getAcceptedIssuers(): Array<X509Certificate> = inner.acceptedIssuers
    }

    private class Extended(private val inner: X509ExtendedTrustManager, private val revocation: CrlRevocation) : X509ExtendedTrustManager() {
        private fun revoked(chain: Array<X509Certificate>) = revocation.check(chain.toList(), inner.anchors())
        override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String) {
            inner.checkClientTrusted(chain, authType); revoked(chain)
        }
        override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String) {
            inner.checkServerTrusted(chain, authType); revoked(chain)
        }
        override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String, socket: Socket?) {
            inner.checkClientTrusted(chain, authType, socket); revoked(chain)
        }
        override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String, socket: Socket?) {
            inner.checkServerTrusted(chain, authType, socket); revoked(chain)
        }
        override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String, engine: SSLEngine?) {
            inner.checkClientTrusted(chain, authType, engine); revoked(chain)
        }
        override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String, engine: SSLEngine?) {
            inner.checkServerTrusted(chain, authType, engine); revoked(chain)
        }
        override fun getAcceptedIssuers(): Array<X509Certificate> = inner.acceptedIssuers
    }
}
