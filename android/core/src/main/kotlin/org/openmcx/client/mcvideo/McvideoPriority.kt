//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import org.openmcx.client.mcptt.GroupPriorityStates
import org.openmcx.client.mcptt.Mea
import org.openmcx.client.mcptt.Meg
import org.openmcx.client.mcptt.Megc
import org.openmcx.client.mcptt.Mig
import org.openmcx.client.mcptt.Migc
import org.openmcx.client.mcptt.Mpea
import org.openmcx.client.mcptt.PriorityTransitions
import org.openmcx.client.mcptt.PrivatePriorityStates
import org.openmcx.client.mcptt.Step

/**
 * The MCVideo client's emergency and imminent peril states (TS 24.281 annex G) are the MCPTT client's (TS 24.379 annex G)
 * under their own names: MVEG is MEG, MVPEA is MPEA and so on (AH-MEA keeps its name). The state types and the store are
 * those of `mcptt/`, and so are the transitions whose clauses say the same ([PriorityTransitions],
 * [org.openmcx.client.mcptt.AdhocPriorityTransitions]); here are those TS 24.281 writes differently.
 * The "MVEG 3: confirm-pending" and "MVIG 3: confirm-pending" of §6.2.8 are annex G's state 4.
 */
object McvideoPriority {
    /** §6.2.8.1.9 1): <imminentperil-ind> is sent with "MVIGC 1" while the group's in-progress emergency state is not "true". */
    fun imminentIndicated(s: GroupPriorityStates): Boolean =
        s.migc == Migc.CAPABLE && s.meg != Meg.IN_PROGRESS && s.meg != Meg.CANCEL_PENDING

    /** §6.2.8.1.9 1): "MVIGC 2", and "MVIG 4: confirm-pending" unless "MVIG 2". */
    fun imminentRequested(s: GroupPriorityStates): GroupPriorityStates = if (!imminentIndicated(s)) s else
        s.copy(migc = Migc.REQUESTED, mig = if (s.mig != Mig.IN_PROGRESS) Mig.CONFIRM_PENDING else s.mig)

    /** §11.2.1.2 7): "MVEA 4"; the MCVideo emergency state is cleared by the receipt only. */
    fun alertCancelRequested(s: GroupPriorityStates): Step<GroupPriorityStates> = Step(s.copy(mea = Mea.CANCEL_PENDING))

    /** §11.2.1.2 (4xx to 6xx) 1), 2): with "MVEA 4" and <alert-ind> "true" or none, "MVEA 3". */
    fun alertCancelRefused(s: GroupPriorityStates, alert: Boolean?): Step<GroupPriorityStates> =
        Step(if (s.mea == Mea.CANCEL_PENDING && alert != false) s.copy(mea = Mea.INITIATED) else s)

    /**
     * §11.2.1.2, the receipt (<alert-ind-rcvd> "true"): 1) <alert-ind> "false" "MVEA 1" and the MCVideo emergency state
     * cleared, 2) "true" with "MVEA 4" "MVEA 3", neither when the request named another user ([originatedBySent]); 3)
     * <emergency-ind> "false" "MVEGC 1" and "MVEG 1".
     */
    fun alertReceipt(s: GroupPriorityStates, alert: Boolean?, emergency: Boolean?, originatedBySent: Boolean): Step<GroupPriorityStates> {
        var t = s
        var mes: Boolean? = null
        if (!originatedBySent && alert == false) { t = t.copy(mea = Mea.NO_ALERT); mes = false }
        if (!originatedBySent && alert == true && t.mea == Mea.CANCEL_PENDING) t = t.copy(mea = Mea.INITIATED)
        if (emergency == false) t = t.copy(megc = Megc.CAPABLE, meg = Meg.NO_EMERGENCY)
        return Step(t, mes)
    }

    /**
     * §11.2.1.3 (a notification): 2) b) this user's alert cancelled ([ownAlertCancelled]) "MVEA 1" (annex G.1: the MCVideo
     * emergency state cleared); 3) <emergency-ind> "true" "MVEG 2", 4) "false" "MVEG 1" and "MVEGC 1"; 5)
     * <imminentperil-ind> "true" "MVIG 2", 6) "false" "MVIG 1" and "MVIGC 1".
     */
    fun notified(s: GroupPriorityStates, emergency: Boolean?, imminent: Boolean?, ownAlertCancelled: Boolean = false): Step<GroupPriorityStates> {
        var t = s
        if (ownAlertCancelled) t = t.copy(mea = Mea.NO_ALERT)
        if (emergency == true) t = t.copy(meg = Meg.IN_PROGRESS)
        if (emergency == false) t = t.copy(meg = Meg.NO_EMERGENCY, megc = Megc.CAPABLE)
        if (imminent == true) t = t.copy(mig = Mig.IN_PROGRESS)
        if (imminent == false) t = t.copy(mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE)
        return Step(t, if (ownAlertCancelled) false else null)
    }

    /**
     * §6.2.8.3.6: as the MCPTT client's cancel, but 5) of its last case clears the MCVideo emergency state even when the
     * alert the user asked to cancel with the call ([alertAsked]) may not be ([cancelAlert] false, 3)).
     */
    fun privateCancelRequested(s: PrivatePriorityStates, alertAsked: Boolean, cancelAlert: Boolean, own: Boolean): Step<PrivatePriorityStates> {
        val step = PriorityTransitions.privateCancelRequested(s, cancelAlert, own)
        return if (own && alertAsked && s.mpea != Mpea.NO_ALERT) step.copy(mes = false) else step
    }

    /** The annex G names of TS 24.281 in [text]: "MEG 2: in-progress" is "MVEG 2: in-progress". */
    fun names(text: String): String = MACHINE.replace(text) { "MV" + it.groupValues[1] }

    private val MACHINE = Regex("(?<![-A-Za-z])M((?:E|I|P)[A-Z]+ \\d)")
}
