//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.ice

// The ICE attributes of the SDP of an MCPTT pre-established session (RFC 8839, TS 24.379 §8.2.1 step 9): the
// credentials at session level, the "a=candidate" lines of the speech ("audio": RTP and RTCP) and media plane control
// ("application") sections, "a=ice-lite" and "a=ice-options". As the OpenMCS server's src/protocol/ice_sdp.cpp: one
// set of credentials for the whole SDP.
//
// Specifications: RFC 8839, RFC 8445, TS 24.379 V19.7.0 (Rel-19).

object IceSdp {
    private fun iceChars(t: String) = t.isNotEmpty() && t.all { it.isLetterOrDigit() && it.code < 128 || it == '+' || it == '/' }

    /** RFC 8839 §5.1: a candidate's value (after "candidate:"); extensions after the related address ignored. */
    fun parseCandidate(value: String): IceCandidate {
        val f = value.trim().split(' ').filter { it.isNotEmpty() }
        if (f.size < 8 || f[6] != "typ") throw IllegalArgumentException("malformed ICE candidate (RFC 8839 §5.1)")
        if (f[0].length > 32 || !iceChars(f[0])) throw IllegalArgumentException("invalid ICE foundation")
        val component = f[1].toIntOrNull()?.takeIf { it in 1..256 } ?: throw IllegalArgumentException("invalid ICE component-id")
        val priority = f[3].toLongOrNull()?.takeIf { it in 0..0xffffffffL } ?: throw IllegalArgumentException("invalid ICE priority")
        val port = f[5].toIntOrNull()?.takeIf { it in 0..65535 } ?: throw IllegalArgumentException("invalid ICE port")
        var raddr: String? = null; var rport: Int? = null
        var i = 8
        while (i + 1 < f.size) {
            when (f[i]) { "raddr" -> raddr = f[i + 1]; "rport" -> rport = f[i + 1].toIntOrNull() }
            i += 2
        }
        return IceCandidate(f[0], component, f[2], priority, f[4], port, f[7], raddr, rport)
    }

    fun candidateValue(c: IceCandidate): String =
        "${c.foundation} ${c.component} ${c.transport} ${c.priority} ${c.address} ${c.port} typ ${c.type}" +
            (c.relatedAddress?.let { " raddr $it rport ${c.relatedPort ?: 0}" } ?: "")

    /**
     * RFC 8839 §5.1, §5.3 to §5.6: the ICE attributes of an SDP; null when it has none. Throws on credentials outside
     * RFC 8839 §5.4 (ufrag 4 to 256 ice-char, pwd 22 to 256) or different per section.
     */
    fun parse(sdp: String): IceDescription? {
        var ufrag: String? = null; var pwd: String? = null; var lite = false; var seen = false
        val options = mutableListOf<String>(); val audio = mutableListOf<IceCandidate>(); val control = mutableListOf<IceCandidate>()
        var section = ""
        fun credential(held: String?, value: String): String {
            if (held != null && held != value) throw IllegalArgumentException("different ICE credentials per media section (RFC 8839 §5.4)")
            return value
        }
        for (raw in sdp.split('\n')) {
            val line = raw.trimEnd('\r')
            if (line.startsWith("m=")) { section = line.removePrefix("m=").substringBefore(' '); continue }
            if (!line.startsWith("a=")) continue
            val a = line.substring(2)
            when {
                a.startsWith("candidate:") -> {
                    val c = parseCandidate(a.removePrefix("candidate:"))
                    when (section) { "audio" -> audio += c; "application" -> control += c }
                    seen = true
                }
                a.startsWith("ice-ufrag:") -> { ufrag = credential(ufrag, a.removePrefix("ice-ufrag:").trim()); seen = true }
                a.startsWith("ice-pwd:") -> { pwd = credential(pwd, a.removePrefix("ice-pwd:").trim()); seen = true }
                a == "ice-lite" -> { lite = true; seen = true }
                a.startsWith("ice-options:") -> { options += a.removePrefix("ice-options:").trim().split(' ').filter { it.isNotEmpty() }; seen = true }
            }
        }
        if (!seen) return null
        val u = ufrag; val p = pwd
        if (u == null || u.length !in 4..256 || !iceChars(u)) throw IllegalArgumentException("invalid ice-ufrag (RFC 8839 §5.4)")
        if (p == null || p.length !in 22..256 || !iceChars(p)) throw IllegalArgumentException("invalid ice-pwd (RFC 8839 §5.4)")
        return IceDescription(u, p, lite, options, audio, control)
    }

    /**
     * RFC 8839 §5.1, §5.4 (TS 24.379 §8.2.1 step 9): [sdp] with [ice]'s credentials at session level (before the first
     * m= line) and each section's candidates at its end: the speech section's RTP and RTCP, the control section's
     * (none when [control] is false, a section without media plane control: TS 24.380 §14.2.6). A section with port 0
     * gets none.
     */
    fun write(sdp: String, ice: IceDescription, control: Boolean = true): String {
        val out = StringBuilder()
        var section: String? = null
        fun close() {
            when (section) {
                "audio" -> ice.audio.forEach { out.append("a=candidate:").append(candidateValue(it)).append("\r\n") }
                "application" -> if (control) ice.control.forEach { out.append("a=candidate:").append(candidateValue(it)).append("\r\n") }
            }
        }
        for (line in sdp.split("\r\n").filter { it.isNotEmpty() }) {
            if (line.startsWith("m=")) {
                if (section == null) {
                    if (ice.lite) out.append("a=ice-lite\r\n")
                    out.append("a=ice-ufrag:${ice.ufrag}\r\na=ice-pwd:${ice.pwd}\r\n")
                } else close()
                val words = line.removePrefix("m=").split(' ')
                section = if (words.getOrNull(1) == "0") "" else words[0]
            }
            out.append(line).append("\r\n")
        }
        close()
        return out.toString()
    }
}
