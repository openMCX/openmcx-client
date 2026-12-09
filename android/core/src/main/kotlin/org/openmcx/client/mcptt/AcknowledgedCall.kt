//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

/**
 * TS 24.379 §6.3.3.3 (handling of the acknowledged call setup timer TNG1): what the originator of a group call with
 * required members (<on-network-required>, TS 24.481) receives from the controlling function, and shows the user:
 *  - step 1) a) ii) (and the policy case f)): the SIP 200 (OK) with the warning text "111 group call proceeded without
 *    all required group members" (clause 4.4.2: the required members "did not respond within the acknowledged call
 *    time, but the call still went ahead");
 *  - step 2) a) (and the policy case 2)): the SIP 480 or the required member's final response with warning "112 group
 *    call abandoned due to required group members not part of the group session";
 *  - after the ACK of that 200 (OK), when the user profile has <allow-to-receive-non-acknowledged-users-information>:
 *    a SIP INFO request in the call's dialog with the Info-Package g.3gpp.mcptt-info and a <non-acknowledged-user>
 *    element for "each of the invited members that have not sent a SIP 200 (OK) response" (annex F.1.3 n)), answered
 *    200 (OK) (RFC 6086) and listed to the user;
 *  - steps 1) b) and c): an in-dialog SIP MESSAGE request "with the text "group call proceeded without all required
 *    group members"" when a member answers or leaves later, answered 200 (OK) and shown.
 */
object AcknowledgedCall {
    const val PROCEEDED = 111
    const val ABANDONED = 112
    const val NOTICE_TEXT = "group call proceeded without all required group members"
    const val INFO_PACKAGE = "g.3gpp.mcptt-info"

    /** "proceeded-without-required" ([PROCEEDED]) or "abandoned" ([ABANDONED]) by the Warning header fields of a response; else null. */
    fun outcome(warnings: List<String>): String? {
        val codes = warnings.flatMap { codes(it) }
        return when {
            PROCEEDED in codes -> "proceeded-without-required"
            ABANDONED in codes -> "abandoned"
            else -> null
        }
    }

    /** The MCPTT warning codes (clause 4.4: `399 <host> "<code> <text>"`) of a Warning header field. */
    fun codes(warning: String): List<Int> =
        Regex("\"(\\d{3})\\s").findAll(warning).mapNotNull { it.groupValues[1].toIntOrNull() }.toList()

    /**
     * The <non-acknowledged-user> list of a request in the call's dialog: a SIP INFO with the info package
     * g.3gpp.mcptt-info that names at least one; null for any other request.
     */
    fun nonAcknowledged(method: String, infoPackage: String?, info: McpttInfo?): List<String>? {
        if (method != "INFO" || info == null || info.nonAcknowledgedUsers.isEmpty()) return null
        if (infoPackage?.substringBefore(';')?.trim()?.lowercase() != INFO_PACKAGE) return null
        return info.nonAcknowledgedUsers
    }

    /** Steps 1) b), c): an in-dialog SIP MESSAGE request whose text is the notice. */
    fun notice(method: String, body: String): Boolean = method == "MESSAGE" && NOTICE_TEXT in body.lowercase()
}
