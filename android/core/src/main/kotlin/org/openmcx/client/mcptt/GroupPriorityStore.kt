//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/**
 * A group's annex G states (TS 24.379 G.3 to G.8, [GroupPriorityStates]), with the user named in the last indication
 * of them (§12.1.1.3 steps 3 to 6, §10.1.1.2.1.6) and when they last changed.
 */
data class GroupPriorityState(val states: GroupPriorityStates = GroupPriorityStates(), val by: String? = null,
                              val at: Long = System.currentTimeMillis()) {
    /** The group's in-progress emergency state as this client sees it ("MEG 2", or "MEG 3" until the cancel is accepted). */
    val emergency: Boolean get() = states.emergency
    /** The same for imminent peril ("MIG 2", "MIG 3"). */
    val imminentPeril: Boolean get() = states.imminentPeril
}

/**
 * The MCPTT client's annex G group states, by group, and its MCPTT emergency state (G.1): one store that the call
 * control (McpttService: the calls' requests, answers and indications) and the MCPTT EmergencyAlerts (the MESSAGE
 * notifications, receipts and alerts) both move, the app giving them the same one.
 */
class GroupPriorityStore {
    private val _all = MutableStateFlow<Map<String, GroupPriorityState>>(emptyMap())
    /** Every group with a state other than the initial one, the user's alert (MEA) included. */
    val all: StateFlow<Map<String, GroupPriorityState>> = _all
    private val _shown = MutableStateFlow<Map<String, GroupPriorityState>>(emptyMap())
    /** The groups whose own states (MEG, MEGC, MIG, MIGC) are not all initial: the group states the app shows. */
    val shown: StateFlow<Map<String, GroupPriorityState>> = _shown
    private val _alerting = MutableStateFlow<Set<String>>(emptySet())
    /** The groups on which this user's own alert is up: "MEA 3", or "MEA 4" until its cancellation is confirmed (G.5). */
    val alerting: StateFlow<Set<String>> = _alerting
    private val _emergencyState = MutableStateFlow(false)
    /** G.1: the MCPTT emergency state of the user, as the transitions set and clear it ([Step.mes]). */
    val emergencyState: StateFlow<Boolean> = _emergencyState

    private val _adhocAlert = MutableStateFlow(AhMea.NO_ALERT)
    /** G.20: the state of this user's ad hoc group emergency alert (MCPTT, TS 24.379 §12.1A.1), "AH-MEA 1: no-adhoc-alert" first. */
    val adhocAlert: StateFlow<AhMea> = _adhocAlert

    fun of(group: String): GroupPriorityStates = _all.value[group]?.states ?: GroupPriorityStates()

    /** Move the ad hoc alert state (G.20) by [change], the MCPTT emergency state with it. Returns the states before and after. */
    @Synchronized
    fun stepAdhocAlert(change: (AhMea) -> Step<AhMea>): Pair<AhMea, AhMea> {
        val before = _adhocAlert.value
        val step = change(before)
        _adhocAlert.value = step.states
        step.mes?.let { applyEmergencyState(it) }
        return before to step.states
    }

    /** Move [group]'s states by [change]; [by] the user the indication named. Returns the states before and after. */
    @Synchronized
    fun update(group: String, by: String? = null, change: (GroupPriorityStates) -> GroupPriorityStates): Pair<GroupPriorityStates, GroupPriorityStates> =
        step(group, by) { Step(change(it)) }

    /** As [update], for a transition that also sets or clears the MCPTT emergency state. */
    @Synchronized
    fun step(group: String, by: String? = null, change: (GroupPriorityStates) -> Step<GroupPriorityStates>): Pair<GroupPriorityStates, GroupPriorityStates> {
        val record = _all.value[group]
        val before = record?.states ?: GroupPriorityStates()
        val step = change(before)
        val after = step.states
        // G.1: a cancellation clears the MCPTT emergency state; with the user's alert still outstanding on another group
        // ("MEA 2" or "MEA 3" there) it stays set, as the emergency call's cancellation leaves it with an alert outstanding.
        step.mes?.let { applyEmergencyState(it, group) }
        if (after != before || by != null) {
            _all.value = if (after == GroupPriorityStates()) _all.value - group
                else _all.value + (group to GroupPriorityState(after, by ?: record?.by))
            _shown.value = _all.value.filterValues { !it.states.groupInitial }
            _alerting.value = _all.value.filterValues { it.states.alerting }.keys
        }
        return before to after
    }

    /**
     * G.1: set or clear the MCPTT emergency state, as a transition says ([Step.mes]; a private call's too, [except] null);
     * a clearing leaves it set while the user's alert is outstanding on another group ("MEA 2" or "MEA 3" there), as the
     * emergency call's cancellation leaves it with an alert outstanding; and while the user's ad hoc group emergency alert
     * is ("AH-MEA 2" or "AH-MEA 3", G.1: "MCPTT emergency adhoc group call cancelled by initiator (if there is no
     * outstanding MCPTT adhoc emergency alert)").
     */
    @Synchronized
    fun applyEmergencyState(set: Boolean, except: String? = null) {
        _emergencyState.value = set || _adhocAlert.value.outstanding || _all.value.any { (g, r) -> g != except &&
            (r.states.mea == Mea.CONFIRM_PENDING || r.states.mea == Mea.INITIATED) }
    }

    companion object {
        /** The states [after] changed from [before], as "MEG 2: in-progress, MIG 1: no-imminent-peril"; empty if none. */
        fun changes(before: GroupPriorityStates, after: GroupPriorityStates): String = listOfNotNull(
            after.meg.takeIf { it != before.meg }, after.megc.takeIf { it != before.megc }, after.mig.takeIf { it != before.mig },
            after.migc.takeIf { it != before.migc }, after.mea.takeIf { it != before.mea }).joinToString(", ")
    }
}
