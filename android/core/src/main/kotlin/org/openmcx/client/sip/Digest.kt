//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.sip

import java.security.MessageDigest
import java.security.SecureRandom

/** A Digest challenge from WWW-Authenticate or Proxy-Authenticate (RFC 7616 §3.3, RFC 3261 §22). */
data class DigestChallenge(
    val realm: String,
    val nonce: String,
    val algorithm: String = "MD5",
    val qop: List<String> = emptyList(),
    val opaque: String? = null,
    val stale: Boolean = false,
) {
    /**
     * Whether [DigestAuth] can answer this challenge: MD5 or SHA-256, with qop "auth" or without qop. Of the
     * challenges of a 401 or 407, listed in the server's order of preference, the first such one is answered (RFC 7616
     * §3.7; TS 33.203 clause N.2.1.1: "selects the first algorithm it supports").
     */
    val supported: Boolean
        get() = algorithm.uppercase() in DigestAuth.ALGORITHMS && (qop.isEmpty() || qop.any { it.equals("auth", ignoreCase = true) })

    companion object {
        fun parse(header: String): DigestChallenge {
            val value = header.trim()
            if (!value.regionMatches(0, "Digest", 0, 6, ignoreCase = true)) throw SipParseError("not a Digest challenge: $header")
            val fields = authParams(value.substring(6))
            return DigestChallenge(
                realm = fields["realm"] ?: throw SipParseError("challenge without realm"),
                nonce = fields["nonce"] ?: throw SipParseError("challenge without nonce"),
                algorithm = fields["algorithm"] ?: "MD5",
                qop = fields["qop"]?.split(',')?.map { it.trim() }?.filter { it.isNotEmpty() } ?: emptyList(),
                opaque = fields["opaque"],
                stale = fields["stale"].equals("true", ignoreCase = true),
            )
        }

        /** `a="b", c=d` auth-params, unquoting values. */
        fun authParams(text: String): Map<String, String> = splitOutsideQuotes(text, ',').mapNotNull { part ->
            val eq = part.indexOf('=')
            if (eq < 0) null
            else part.substring(0, eq).trim().lowercase() to part.substring(eq + 1).trim().removeSurrounding("\"").replace("\\\"", "\"")
        }.toMap()
    }
}

/**
 * The credentials made for a challenge: the Authorization or Proxy-Authorization value and, when made with qop
 * "auth", what the server's Authentication-Info has to carry (RFC 7616 §3.5): the response digest [rspauth] over
 * A2 = ":" request-uri, and the [cnonce] and nonce count [nc] of the request.
 */
data class DigestCredentials(val header: String, val rspauth: String? = null, val cnonce: String? = null, val nc: String? = null) {
    /**
     * TS 33.203 clause N.2.1.1 (SM12): "the UE shall calculate the expected response from the HN ... To authenticate
     * the HN, the UE shall compare its expected response to the response provided by the HN." True when
     * [authenticationInfo] (the Authentication-Info of the 2xx) carries that response with this request's cnonce and
     * nonce count; also when the credentials were made without qop (a registrar that offers none, as OpenMCS 1.0.0,
     * gives nothing to compare).
     */
    fun networkAuthenticated(authenticationInfo: String?): Boolean {
        if (rspauth == null) return true
        val info = DigestChallenge.authParams(authenticationInfo ?: return false)
        return info["rspauth"].equals(rspauth, ignoreCase = true) && info["cnonce"] == cnonce && info["nc"] == nc
    }
}

/** Computes Digest credentials (RFC 7616 §3.4, MD5 and SHA-256, qop auth or none). */
class DigestAuth(private val username: String, private val password: String, private val random: SecureRandom = SecureRandom()) {
    /**
     * RFC 7616 §3.4: the nonce count of each nonce in use (the challenges of REGISTER and of the other requests have
     * their own; TS 33.203 clause N.2.1.2 NOTE 1a), "the count of the number of requests (including the current
     * request) that the client has sent with the nonce value". The few last nonces are kept.
     */
    private val nonceCounts = object : LinkedHashMap<String, Int>() {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, Int>?) = size > 8
    }

    fun authorization(challenge: DigestChallenge, method: String, uri: String, cnonce: String = newCnonce()): String =
        credentials(challenge, method, uri, cnonce).header

    @Synchronized
    fun credentials(challenge: DigestChallenge, method: String, uri: String, cnonce: String = newCnonce()): DigestCredentials {
        val alg = challenge.algorithm.uppercase()
        val hash: (String) -> String = when (alg) {
            "MD5" -> { s -> hex("MD5", s) }
            "SHA-256" -> { s -> hex("SHA-256", s) }
            else -> throw IllegalArgumentException("unsupported digest algorithm ${challenge.algorithm}")
        }
        val ha1 = hash("$username:${challenge.realm}:$password")
        val ha2 = hash("$method:$uri")
        val parts = mutableListOf(
            "username=\"$username\"", "realm=\"${challenge.realm}\"", "nonce=\"${challenge.nonce}\"", "uri=\"$uri\"",
        )
        var rspauth: String? = null
        var nc: String? = null
        val response = if (challenge.qop.any { it.equals("auth", ignoreCase = true) }) {
            val count = (nonceCounts[challenge.nonce] ?: 0) + 1
            nonceCounts[challenge.nonce] = count
            nc = "%08x".format(count)
            parts += listOf("qop=auth", "nc=$nc", "cnonce=\"$cnonce\"")
            rspauth = hash("$ha1:${challenge.nonce}:$nc:$cnonce:auth:${hash(":$uri")}")
            hash("$ha1:${challenge.nonce}:$nc:$cnonce:auth:$ha2")
        } else {
            hash("$ha1:${challenge.nonce}:$ha2")
        }
        parts += "response=\"$response\""
        parts += "algorithm=${challenge.algorithm}"
        challenge.opaque?.let { parts += "opaque=\"$it\"" }
        return DigestCredentials("Digest " + parts.joinToString(", "), rspauth, cnonce.takeIf { rspauth != null }, nc)
    }

    private fun newCnonce(): String = ByteArray(8).also(random::nextBytes).joinToString("") { "%02x".format(it) }

    companion object {
        /** The digest algorithms answered (RFC 7616 §3.3; TS 33.203 clause N.2.1.1: SHA-256, and MD5 for older networks). */
        val ALGORITHMS = setOf("SHA-256", "MD5")

        fun hex(algorithm: String, text: String): String =
            MessageDigest.getInstance(algorithm).digest(text.toByteArray(Charsets.UTF_8)).joinToString("") { "%02x".format(it) }
    }
}
