//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import org.openmcx.client.mcptt.GroupPriorityStore
import org.openmcx.client.mcptt.Mea
import org.openmcx.client.mcptt.Step

// The MCData emergency and imminent peril state machines of the MCData client (TS 24.282 V19.7.0 §6.2.8, annex G.4), as
// the Linux client keeps them (linux/src/client/mcdata/priority.cpp, client_rules.hpp McdataPriorityStates):
//   MDEG  (G.4.4)  the emergency state of the group:          1 no-emergency, 2 in-progress, 3 cancel-pending, 4 confirm-pending
//   MDEGC (G.4.5)  the emergency group communication state:  1 capable, 2 requested, 3 granted
//   MDEA  (G.4.6)  the emergency alert state:                1 no-alert, 2 confirm-pending, 3 initiated, 4 cancel-pending
//   MDIG  (G.4.7)  the imminent peril state of the group:     1 no-imminent-peril, 2 in-progress, 3 cancel-pending, 4 confirm-pending
//   MDIGC (G.4.8)  the imminent peril group communication:    1 capable, 2 requested, 3 granted
//   MDEPC (G.4.11) the emergency private communication:       1 capable, 2 requested, 3 granted
//   MDEPP (G.4.10) the emergency private priority state:      1 no-emergency, 2 in-progress, 3 cancel-pending
//   MDPEA          the private emergency alert state:         1 no-alert, 2 confirm-pending, 3 initiated, 4 cancel-pending
// The group states are those of the one group [McdataPriority.States.group] the last priority communication named (the
// Linux client's mcdata_priority_group_): a plain communication on that group (or with none named) carries the
// Resource-Priority of its in-progress state (TS 24.282 §9.2.4.2.3 8)e)-f), §9.2.5.3.1.1 3B), 3D), §10.2.5.2.3 9)e)-f)).

/** The MCData priority states (TS 24.282 annex G.4); a pure state holder, the procedures are in [McdataMediaService]. */
class McdataPriority {
    data class States(
        val mdeg: Int = 1, val mdegc: Int = 1, val mdea: Int = 1, val mdig: Int = 1, val mdigc: Int = 1,
        val mdepc: Int = 1, val mdepp: Int = 1, val mdpea: Int = 1,
        /** The group the priority states are of. */
        val group: String? = null,
        /** TS 24.282 §6.2.7.4: the user whose emergency alert is in progress on the group (another user). */
        val groupAlertOriginator: String? = null,
        /** TS 24.282 §6.2.8.3.8: the peer whose emergency alert came with a one-to-one emergency communication. */
        val privateAlertOriginator: String? = null,
    ) {
        fun names() = mapOf("mdeg" to mdegName(mdeg), "mdegc" to mdegcName(mdegc), "mdea" to mdeaName(mdea),
            "mdig" to mdigName(mdig), "mdigc" to mdigcName(mdigc), "mdepc" to mdepcName(mdepc), "mdepp" to mdeppName(mdepp),
            "mdpea" to mdeaName(mdpea).replace("MDEA", "MDPEA"))
    }

    /**
     * The one holder of MDEA, by group, and of the MCData emergency state (G.4.2): the MCData EmergencyAlerts' store, which
     * the app gives it, so that an alert raised or cancelled in a communication is the alert of §16.2 too, and the reverse.
     */
    @Volatile var alerts = GroupPriorityStore()
    @Volatile private var own = States()

    /** The states; its MDEA is that of [States.group] in [alerts]. */
    val states: States get() = own.let { it.copy(mdea = mdeaOf(it.group)) }
    /** MDEA of [group]. */
    fun mdeaOf(group: String?) = group?.let { alerts.of(it).mea.number } ?: 1

    /**
     * The states as they were [before]; MDEA, which the alerts of §16.2 move too, only as far as the failed [request] had
     * moved it (MDEA 2, which a request enters from MDEA 1).
     */
    @Synchronized fun restore(before: States, request: Boolean = false, emergencyState: Boolean? = null) {
        if (request && states.mdea == 2) update { it.copy(mdea = 1) }
        own = before
        emergencyState?.let { alerts.applyEmergencyState(it) }
    }
    /** The states are from now on those of [group]. */
    @Synchronized private fun on(group: String) { own = own.copy(group = group) }
    @Synchronized private fun update(change: (States) -> States): States {
        val from = states
        val to = change(from)
        own = to
        val group = to.group
        if (group != null && to.mdea != from.mdea) alerts.update(group) { it.copy(mea = Mea.entries[to.mdea - 1]) }
        return states
    }

    /** The MCData emergency state (annex G.4.2), set by the user's emergency request or alert and cleared with its cancellation. */
    val emergencyState: Boolean get() = alerts.emergencyState.value

    /**
     * The Resource-Priority level ("emergency", "imminent" or null) of a new request: its own priority (TS 24.282
     * §6.2.8.3.3, §6.2.8.1.2, §6.2.8.1.12), else on a group in the in-progress emergency (MDEG 2) or imminent peril
     * (MDIG 2) state that group's (§9.2.4.2.3 8)e)-f), §9.2.5.3.1.1 3B), 3D), §10.2.5.2.3 9)e)-f)).
     */
    fun level(group: Boolean, adhoc: Boolean, target: String, emergency: Boolean, imminent: Boolean): String? {
        if (emergency) return "emergency"
        if (imminent) return "imminent"
        val s = states
        if (!group || adhoc || (s.group != null && s.group != target)) return null
        return if (s.mdeg == 2) "emergency" else if (s.mdig == 2) "imminent" else null
    }

    /**
     * TS 24.282 §6.2.8.3.2 (one-to-one emergency: MDEPC 2, MDEPP 3 unless 2, with an alert MDPEA 2), §6.2.8.1.1 (emergency group: MDEGC 2, MDEG
     * 4 unless 2, with an alert MDEA 2) and §6.2.8.1.9 (imminent peril group: MDIGC 2, MDIG 4 unless 2): the states a
     * priority request moves before it is sent.
     */
    fun requested(group: Boolean, target: String, emergency: Boolean, imminent: Boolean, alert: Boolean): States {
        if (emergency) alerts.applyEmergencyState(true) // §6.2.8.1.1 1), §6.2.8.3.2 1)
        if (group && (emergency || imminent)) on(target)
        return update { s -> when {
            emergency && !group -> s.copy(mdepc = 2, mdepp = if (s.mdepp != 2) 3 else 2, mdpea = if (alert) 2 else s.mdpea)
            emergency -> s.copy(mdegc = 2, mdeg = if (s.mdeg != 2) 4 else 2, mdea = if (alert) 2 else s.mdea)
            imminent -> s.copy(mdigc = 2, mdig = if (s.mdig != 2) 4 else 2)
            else -> s
        } }
    }

    /**
     * TS 24.282 §6.2.8.1.4 (2xx) and §6.2.8.1.5 (4xx, 5xx, 6xx), with §6.2.8.3.4 / §6.2.8.3.5 for a one-to-one
     * communication: the response to a priority request grants it or returns the states it moved. A 2xx with warning 149
     * ("SIP INFO request pending") leaves an imminent peril request to the SIP INFO of §6.2.8.1.13 ([info]).
     */
    fun answered(status: Int, warning: String?) = update { s0 ->
        var s = s0
        if (status >= 300) {
            if (s.mdepc == 2 || s.mdepc == 3) s = s.copy(mdepc = 1, mdepp = if (s.mdepp == 3) 1 else s.mdepp, mdpea = if (s.mdpea == 2) 1 else s.mdpea)
            if (s.mdegc != 1) s = s.copy(mdegc = 1, mdeg = if (s.mdeg == 4) 1 else s.mdeg, mdea = if (s.mdea == 2) 1 else s.mdea)
            if (s.mdigc != 1) s = s.copy(mdigc = 1, mdig = if (s.mdig == 4) 1 else s.mdig)
            return@update s
        }
        val pendingInfo = pendingInfo(warning)
        if (s.mdepc == 2) s = s.copy(mdepc = 3, mdepp = 2, mdpea = if (s.mdpea == 2 && !pendingInfo) 3 else s.mdpea)
        if (s.mdegc != 1) {
            s = s.copy(mdeg = 2, mdegc = 3, mdigc = 1, mdig = 1, mdea = if (s.mdea == 2 && !pendingInfo) 3 else s.mdea)
        } else if (s.mdigc != 1 && !pendingInfo) {
            s = s.copy(mdigc = 3, mdig = 2)
        }
        s
    }

    /**
     * TS 24.282 §6.2.8.1.13: the controlling function's SIP INFO in the dialog corrects the priority: 2) the alert of a
     * granted emergency communication; 3) an imminent peril request on a group in the in-progress emergency state carried
     * at the emergency level; 4) a pending alert cancellation settled. §6.2.8.3.7, not [group]: a one-to-one alert, or
     * its cancellation, settled.
     */
    fun info(info: McdataInfo, group: Boolean = true) = update { s0 ->
        var s = s0
        if (!group) return@update if ((s.mdpea == 2 || s.mdpea == 4) && info.alert != null) s.copy(mdpea = if (info.alert) 3 else 1) else s
        if (s.mdegc == 3 && s.mdea == 2 && info.alert != null) s = s.copy(mdea = if (info.alert) 3 else 1)
        if ((s.mdigc == 2 || s.mdigc == 3) && info.imminentPeril == false && info.emergency == true)
            s = s.copy(mdig = 1, mdigc = 1, mdeg = 2)
        if (s.mdea == 4 && info.alert != null) s = s.copy(mdea = if (info.alert) 3 else 1)
        s
    }

    /**
     * TS 24.282 §9.2.4.2.4 steps 4A and 4B, §6.2.7.4 and §6.3.7.1.2: the in-progress states of the group a received
     * INVITE, re-INVITE or notification carries ([callingUser] another user's alert noted for a cancel, §6.2.7.4 1), 3)).
     */
    fun groupReceived(info: McdataInfo, self: String?): States {
        if (info.emergency != null || info.imminentPeril != null) (info.callingGroupId ?: info.requestUri)?.let(::on)
        val s = update { s0 -> received(s0, info, self) }
        // §6.2.7.4 3)b)ii)B): the user's own alert cancelled with the emergency, by another user (<originated-by>).
        if (info.emergency != false || info.alert != false || self == null || info.originatedBy != self) return s
        s.group?.let { g -> alerts.step(g) { Step(it.copy(mea = Mea.NO_ALERT), mes = false) } }
        return states
    }

    private fun received(s0: States, info: McdataInfo, self: String?): States {
        var s = s0
        s = if (info.emergency == true && info.alert == true && info.callingUserId != self) s.copy(groupAlertOriginator = info.callingUserId)
            else if (info.emergency == false || info.alert == false) s.copy(groupAlertOriginator = null) else s
        if (info.emergency == true) s = s.copy(mdeg = 2, mdig = 1, mdigc = 1)
        else if (info.emergency == false) s = s.copy(mdeg = 1, mdegc = 1)
        if (info.imminentPeril == true) s = s.copy(mdig = 2)
        else if (info.imminentPeril == false && info.emergency != true) s = s.copy(mdig = 1, mdigc = 1)
        return s
    }

    /**
     * TS 24.282 §6.2.8.4.2: the other party upgraded (MDEPP 2, its alert's originator kept for a cancel, §6.2.8.3.8) or
     * cancelled (MDEPP 1, MDEPC 1; 2)a)iii)B): the alert [originatedBy] this user MDPEA 1) the one-to-one communication;
     * and §9.2.4.2.4 for an emergency invitation (MDEPP 2).
     */
    fun privateReceived(emergency: Boolean, alert: Boolean?, caller: String?, originatedBy: String? = null, self: String? = null) = update { s ->
        s.copy(mdepp = if (emergency) 2 else 1, mdepc = if (emergency && s.mdepc == 3) 3 else 1,
            mdpea = if (!emergency && originatedBy != null && originatedBy == self) 1 else s.mdpea,
            privateAlertOriginator = if (emergency && alert == true) caller else if (!emergency) null else s.privateAlertOriginator)
    }

    /**
     * TS 24.282 §9.2.5.3.1.1 0)a) -> §6.2.8.1.16 (group) and §9.2.5.2.1.1 3)a) (one-to-one): the grant of the priority
     * communication the REFER asked for, by the participating function's re-INVITE "establish-success":
     *   1) MDEGC 2: a) no <emergency-ind> or "true", and no <imminentperil-ind>: MDEG 2, MDEGC 3; b) MDEA 2: <alert-ind>
     *      "true" or absent MDEA 3, "false" MDEA 1;
     *   2) MDIGC 2: a) <imminentperil-ind> "true" or absent: MDIGC 3, MDIG 2; b) "false" with <emergency-ind> "true":
     *      MDEG 2, and the denied request's MDIGC 1, MDIG 4 -> 1 (as §6.2.8.1.13 3));
     *   one-to-one: MDEPC 2 or 3: MDEPP 2, MDEPC 3; iii) MDPEA 2: <alert-ind> "true" or absent MDPEA 3, "false" MDPEA 1.
     */
    fun preGranted(group: Boolean, emergency: Boolean?, imminent: Boolean?, alert: Boolean?) = update { s0 ->
        var s = s0
        if (!group) return@update if (s.mdepc == 2 || s.mdepc == 3) s.copy(mdepp = 2, mdepc = 3,
            mdpea = if (s.mdpea != 2) s.mdpea else if (alert == false) 1 else 3) else s
        if (s.mdegc == 2) {
            if (emergency != false && imminent == null) s = s.copy(mdeg = 2, mdegc = 3)
            if (s.mdea == 2) s = s.copy(mdea = if (alert == false) 1 else 3)
        }
        if (s.mdigc == 2) {
            if (imminent != false) s = s.copy(mdigc = 3, mdig = 2)
            else if (emergency == true) s = s.copy(mdeg = 2, mdigc = 1, mdig = if (s.mdig == 4) 1 else s.mdig)
        }
        s
    }

    /**
     * The release of a communication, granted or still being established: TS 24.282 §6.2.8.1.17 (group: MDEGC 2 -> 1,
     * MDEG 4 -> 1 (the clause's "MDEG 3: confirm-pending" read as MDEG 4), MDEA 2 -> 1; MDIGC 2 -> 1, MDIG 4 -> 1) and
     * §6.2.8.1.18 (one-to-one: MDEPC 2 -> 1, MDEPP 3 -> 1, MDPEA 2 -> 1). As the Linux client, a granted communication's states return
     * to "capable" too (the next communication is a new request) and MDEPP, the state of the private communication, to
     * 1; the in-progress states of the group (MDEG 2, MDIG 2) last until cancelled.
     */
    fun released() = update { s0 ->
        var s = s0
        if (s.mdegc == 2) s = s.copy(mdeg = if (s.mdeg == 4) 1 else s.mdeg, mdea = if (s.mdea == 2) 1 else s.mdea)
        if (s.mdigc == 2 && s.mdig == 4) s = s.copy(mdig = 1)
        if (s.mdepc == 2 && s.mdpea == 2) s = s.copy(mdpea = 1)
        s.copy(mdegc = 1, mdigc = 1, mdepc = 1, mdepp = 1, mdeg = if (s.mdeg == 4) 1 else s.mdeg, mdig = if (s.mdig == 4) 1 else s.mdig)
    }

    /**
     * A change of an open communication's priority that the user asked for ([groupChange], [privateChange]): the <alert-ind>
     * and <originated-by> of its re-INVITE, and the states and emergency state before it.
     */
    class Change internal constructor(val group: Boolean, val emergency: Boolean, val enable: Boolean, val alert: Boolean?,
                                      val originatedBy: String?, internal val before: States, internal val emergencyState: Boolean)

    /**
     * The user changes the priority of an open group communication: checks the state, moves it.
     * - an upgrade (TS 24.282 §6.2.7.1 3) -> §6.2.8.1.1, §6.2.8.1.9), its <alert-ind> [alert] decided by the caller: the
     *   emergency state set, MDEGC 2, MDEG 4, with an alert MDEA 2;
     * - the user's own emergency cancelled (§6.2.8.1.3): MDEG 3; with MDEA 1 the emergency state cleared; with an alert up
     *   (another MDEA) and [cancelAlert] too: when [cancelAllowed] (§6.2.8.1.6) <alert-ind> "false" and MDEA 4, and the
     *   emergency state cleared; without [cancelAlert] the alert and the emergency state stay;
     * - another user's (§6.2.7.2 3) -> §6.2.8.1.14): MDEG 3; with [cancelAlert], when allowed, <alert-ind> "false" and that user in <originated-by>;
     * - imminent peril cancelled (§6.2.8.1.11): MDIG 3.
     */
    @Synchronized fun groupChange(emergency: Boolean, enable: Boolean, cancelAlert: Boolean, alert: Boolean? = if (emergency && enable) false else null,
                                  cancelAllowed: Boolean = true, group: String? = null): Change {
        if (enable && group != null) on(group)
        val s = states
        if (emergency && enable && s.mdeg == 2) throw SdsError("the group is already in an emergency state")
        if (emergency && !enable && s.mdeg != 2) throw SdsError("the group is not in an emergency state")
        if (!emergency && enable && s.mdig == 2) throw SdsError("the group is already in an imminent peril state")
        if (!emergency && !enable && s.mdig != 2) throw SdsError("the group is not in an imminent peril state")
        val set = emergencyState
        fun change(a: Boolean?, by: String? = null) = Change(true, emergency, enable, a, by, s, set)
        if (!emergency) {
            update { if (enable) it.copy(mdigc = 2, mdig = 4) else it.copy(mdig = 3) }
            return change(null)
        }
        if (enable) {
            alerts.applyEmergencyState(true)
            update { it.copy(mdegc = 2, mdeg = 4, mdea = if (alert == true) 2 else it.mdea) }
            return change(alert)
        }
        val cancel = cancelAlert && cancelAllowed
        if (s.mdegc != 3 && s.groupAlertOriginator != null) {
            update { it.copy(mdeg = 3) }
            return change(if (cancel) false else null, if (cancel) s.groupAlertOriginator else null)
        }
        val ownAlert = s.mdea != 1
        update { it.copy(mdeg = 3, mdea = if (ownAlert && cancel) 4 else it.mdea) }
        if (!ownAlert || cancelAlert) alerts.applyEmergencyState(false, s.group)
        return change(if (ownAlert && cancel) false else null)
    }

    /**
     * The user upgrades (§6.2.8.4.4 -> §6.2.8.3.2: MDEPC 2, MDEPP 3 unless 2, with an alert MDPEA 2) or cancels the
     * emergency of a one-to-one communication: the user's own (MDEPC 3, §6.2.8.3.6): MDEPP 3; with MDPEA 1 the emergency
     * state cleared; with an alert up and [cancelAlert] too: when [cancelAllowed] (§6.2.8.3.1.3) <alert-ind> "false" and
     * MDPEA 4, and the emergency state cleared; the other user's (§6.2.8.3.8): MDEPP 3; with [cancelAlert], when allowed,
     * <alert-ind> "false" and that user in <originated-by>.
     */
    @Synchronized fun privateChange(enable: Boolean, cancelAlert: Boolean = false, alert: Boolean? = if (enable) false else null,
                                    cancelAllowed: Boolean = true): Change {
        val s = states
        val set = emergencyState
        fun change(a: Boolean?, by: String? = null) = Change(false, true, enable, a, by, s, set)
        if (enable) {
            alerts.applyEmergencyState(true)
            update { it.copy(mdepc = 2, mdepp = if (it.mdepp != 2) 3 else 2, mdpea = if (alert == true) 2 else it.mdpea) }
            return change(alert)
        }
        val cancel = cancelAlert && cancelAllowed
        if (s.mdepc != 3) {
            val by = s.privateAlertOriginator.takeIf { cancel }
            update { it.copy(mdepp = 3) }
            return change(if (by != null) false else null, by)
        }
        val ownAlert = s.mdpea != 1
        update { it.copy(mdepp = 3, mdpea = if (ownAlert && cancel) 4 else it.mdpea) }
        if (!ownAlert || cancelAlert) alerts.applyEmergencyState(false)
        return change(if (ownAlert && cancel) false else null)
    }

    /**
     * The answer to a [change]: an upgrade's as [answered]. A cancellation's:
     * - 2xx (§6.2.7.2 2xx 2)-4), §6.2.7.3, §6.2.8.4.3 2xx 2)-4)): the in-progress and communication states 1; the user's own
     *   alert MDEA or MDPEA 4 -> 1, unless warned 149 (the SIP INFO then settles it, [info]);
     * - refused, a group emergency (§6.2.7.2 4xx): MDEG 2; <alert-ind> "true" in [body] MDEA 3, none MDEA as it was; a
     *   one-to-one one (§6.2.8.4.3 4xx): MDEPP 2, unless [body] says <emergency-ind> "false"; MDPEA as MDEA; imminent peril
     *   (§6.2.7.3): MDIG 2 unless [body] says otherwise. The emergency state is again as it was with them.
     */
    @Synchronized fun changeAnswered(change: Change, status: Int, warning: String?, body: McdataInfo?): States {
        if (change.enable && change.group) return answered(status, warning)
        val ok = status in 200..299
        val own = change.originatedBy == null
        val settled = ok && own && !pendingInfo(warning)
        if (!ok && !change.enable && change.emergency) alerts.applyEmergencyState(change.emergencyState, change.before.group.takeIf { change.group })
        return update { s ->
            /** The alert's state, of which [now] and [was] are the present and former ones. */
            fun alert(now: Int, was: Int) = when {
                ok -> if (settled && now == 4) 1 else now
                !own || now != 4 -> now
                body?.alert == true -> 3
                body?.alert == null -> was
                else -> now
            }
            when {
                // §6.2.8.4.4: §6.2.8.3.4, §6.2.8.3.5.
                change.enable && ok -> s.copy(mdepc = 3, mdepp = 2, mdpea = if (s.mdpea == 2 && !pendingInfo(warning)) 3 else s.mdpea)
                change.enable -> s.copy(mdepc = 1, mdepp = if (s.mdepp == 3) 1 else s.mdepp, mdpea = if (change.alert == true) 1 else s.mdpea)
                !change.group && ok -> s.copy(mdepp = 1, mdepc = 1, mdpea = alert(s.mdpea, 1), privateAlertOriginator = null)
                !change.group -> s.copy(mdepp = if (body?.emergency == false) 1 else 2, mdpea = alert(s.mdpea, change.before.mdpea))
                !change.emergency && ok -> s.copy(mdig = 1, mdigc = 1)
                !change.emergency -> if (body?.imminentPeril != false) s.copy(mdig = 2) else s
                ok -> s.copy(mdeg = 1, mdegc = 1, mdea = alert(s.mdea, 1), groupAlertOriginator = null)
                else -> s.copy(mdeg = 2, mdea = alert(s.mdea, change.before.mdea))
            }
        }
    }

    companion object {
        /** TS 24.282 §4.9: the warning 149 "SIP INFO request pending". */
        private fun pendingInfo(warning: String?) = warning?.let { Regex("\"149\\b").containsMatchIn(it) } == true

        fun mdegName(n: Int) = when (n) { 2 -> "MDEG 2: in-progress"; 3 -> "MDEG 3: cancel-pending"; 4 -> "MDEG 4: confirm-pending"; else -> "MDEG 1: no-emergency" }
        fun mdegcName(n: Int) = when (n) { 2 -> "MDEGC 2: emergency-communication-requested"; 3 -> "MDEGC 3: emergency-communication-granted"; else -> "MDEGC 1: emergency-gc-capable" }
        fun mdeaName(n: Int) = when (n) { 2 -> "MDEA 2: emergency-alert-confirm-pending"; 3 -> "MDEA 3: emergency-alert-initiated"; 4 -> "MDEA 4: emergency-alert-cancel-pending"; else -> "MDEA 1: no-alert" }
        fun mdigName(n: Int) = when (n) { 2 -> "MDIG 2: in-progress"; 3 -> "MDIG 3: cancel-pending"; 4 -> "MDIG 4: confirm-pending"; else -> "MDIG 1: no-imminent-peril" }
        fun mdigcName(n: Int) = when (n) { 2 -> "MDIGC 2: imminent-peril-communication-requested"; 3 -> "MDIGC 3: imminent-peril-communication-granted"; else -> "MDIGC 1: imminent-peril-gc-capable" }
        fun mdepcName(n: Int) = when (n) { 2 -> "MDEPC 2: emergency-pc-requested"; 3 -> "MDEPC 3: emergency-pc-granted"; else -> "MDEPC 1: emergency-pc-capable" }
        fun mdeppName(n: Int) = when (n) { 2 -> "MDEPP 2: in-progress"; 3 -> "MDEPP 3: cancel-pending"; else -> "MDEPP 1: no-emergency" }
    }
}
