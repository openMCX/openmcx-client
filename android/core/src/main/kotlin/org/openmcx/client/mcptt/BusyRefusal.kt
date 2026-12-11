//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

/**
 * TS 24.379: the answer of a client busy in another call to an invitation. Clauses 10.1.1.2.1.2 and 10.1.2.2.1.2
 * step 2) (group calls), 11.1.1.2.1.2 step 2) (private calls), 11.1.6.2.1.2 step 2) a) (ambient listening) and
 * 17.2.2.1.2 step 2) (ad hoc group calls): "either with appropriate reject code as specified in 3GPP TS 24.229 and
 * warning texts as specified in clause 4.4.2 or with SIP 480 (Temporarily unavailable) response not including warning
 * texts if the user is authorised to restrict the reason for failure" (<allow-failure-restriction>, TS 24.484): 486
 * (Busy Here) with "124 maximum number of private calls reached" for a private or ambient listening call, "103 maximum
 * simultaneous MCPTT group calls reached" for a group or ad hoc group call. A first-to-answer call is always 486
 * (§11.1.1.2.1.2 step 8) c)), with the private call's warning text.
 */
object BusyRefusal {
    const val PRIVATE_WARNING = "124 maximum number of private calls reached"
    const val GROUP_WARNING = "103 maximum simultaneous MCPTT group calls reached"

    /** The status and the warning text (null: none) for an invitation of [sessionType] while busy. */
    fun of(sessionType: String?, failureRestricted: Boolean): Pair<Int, String?> {
        val firstToAnswer = sessionType == CallType.FIRST_TO_ANSWER
        if (failureRestricted && !firstToAnswer) return 480 to null
        val private = firstToAnswer || sessionType == CallType.AMBIENT || sessionType == CallType.PRIVATE.sessionType
        return 486 to if (private) PRIVATE_WARNING else GROUP_WARNING
    }
}
