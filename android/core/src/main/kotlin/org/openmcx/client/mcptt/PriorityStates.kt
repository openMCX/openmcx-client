//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

// The MCPTT client's emergency and imminent peril state machines (TS 24.379 V19.7.0 annex G), as pure state holders and
// transitions; the procedures that send and receive the requests are in McpttService and the MCPTT EmergencyAlerts:
//   MES   (G.1)   the MCPTT emergency state of the user:          set or clear
//   MEG   (G.3)   the emergency state of a group:                 1 no-emergency, 2 in-progress, 3 cancel-pending, 4 confirm-pending
//   MEGC  (G.4)   the emergency group call state:                 1 emergency-gc-capable, 2 emergency-call-requested, 3 emergency-call-granted
//   MEA   (G.5)   the emergency alert state (of a group's alert): 1 no-alert, 2 confirm-pending, 3 initiated, 4 cancel-pending
//   MIG   (G.7)   the imminent peril state of a group:            1 no-imminent-peril, 2 in-progress, 3 cancel-pending, 4 confirm-pending
//   MIGC  (G.8)   the imminent peril group call state:            1 imminent-peril-gc-capable, 2 requested, 3 granted
//   MEPP  (G.10)  the emergency private priority state of a call: 1 no-emergency, 2 in-progress, 3 cancel-pending, 4 confirm-pending
//   MEPC  (G.11)  the emergency private call state:               1 emergency-pc-capable, 2 emergency-pc-requested, 3 emergency-pc-granted
//   MPEA  (G.12)  the private emergency alert state:              1 no-alert, 2 confirm-pending, 3 initiated, 4 cancel-pending
//   MEAG  (G.15)  the emergency state of an ad hoc group:         1 no-emergency, 2 in-progress, 3 cancel-pending, 4 confirm-pending
//   MEAGC (G.16)  the emergency ad hoc group call state:          1 emergency-gc-capable, 2 emergency-call-requested, 3 emergency-call-granted
//   MIAG  (G.18)  the imminent peril state of an ad hoc group:    1 no-imminent-peril, 2 in-progress, 3 cancel-pending, 4 confirm-pending
//   MIAGC (G.19)  the imminent peril ad hoc group call state:     1 imminent-peril-gc-capable, 2 requested, 3 granted
//   AH-MEA (G.20) the ad hoc group emergency alert state:         1 no-adhoc-alert, 2 confirm-pending, 3 initiated, 4 cancel-pending
// G.14 and G.17 are the controlling function's in-progress states of the ad hoc group ("true", "false"); MEAG and MIAG
// are this client's view of them. An ad hoc group is new with each ad hoc call (§17.2.2.1.1 2xx step 4): the ad hoc
// machines MEAG, MEAGC, MIAG and MIAGC are kept per call ([AdhocPriorityStates] on the Call; the Linux client keeps
// them for its one call, client_rules.hpp); AH-MEA, of the user's one ad hoc alert, once ([GroupPriorityStore.adhocAlert]).
// The group machines are kept per group (the Linux client keeps them for its one selected group, priority.cpp); MEGC,
// MIGC and MEA, which annex G gives the client once, are kept per group too, as a client may be in a call on one group
// while its alert is up on another. MES is the client's one state: transitions that set or clear it say so in [Step.mes].
// Each transition names the clause and item it follows; where the Linux client (linux/tests/test_*_states.cpp)
// reads an item differently, the comment says so.

/** One state of an annex G machine: shown as "MEG 2: in-progress". */
sealed interface AnnexGState {
    val machine: String
    val number: Int
    val label: String
    val text: String get() = "$machine $number: $label"
}

/** G.3: the MCPTT emergency group state (the client's view of the group's in-progress emergency state, G.2). */
enum class Meg(override val label: String) : AnnexGState {
    NO_EMERGENCY("no-emergency"), IN_PROGRESS("in-progress"), CANCEL_PENDING("cancel-pending"), CONFIRM_PENDING("confirm-pending");
    override val machine get() = "MEG"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.4: the MCPTT emergency group call state. */
enum class Megc(override val label: String) : AnnexGState {
    CAPABLE("emergency-gc-capable"), REQUESTED("emergency-call-requested"), GRANTED("emergency-call-granted");
    override val machine get() = "MEGC"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.5: the MCPTT emergency alert state (G.12, MPEA, for the alert of an emergency private call). */
enum class Mea(override val label: String) : AnnexGState {
    NO_ALERT("no-alert"), CONFIRM_PENDING("emergency-alert-confirm-pending"), INITIATED("emergency-alert-initiated"),
    CANCEL_PENDING("emergency-alert-cancel-pending");
    override val machine get() = "MEA"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.7: the MCPTT imminent peril group state (the client's view of G.6). */
enum class Mig(override val label: String) : AnnexGState {
    NO_IMMINENT_PERIL("no-imminent-peril"), IN_PROGRESS("in-progress"), CANCEL_PENDING("cancel-pending"), CONFIRM_PENDING("confirm-pending");
    override val machine get() = "MIG"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.8: the MCPTT imminent peril group call state. */
enum class Migc(override val label: String) : AnnexGState {
    CAPABLE("imminent-peril-gc-capable"), REQUESTED("imminent-peril-call-requested"), GRANTED("imminent-peril-call-granted");
    override val machine get() = "MIGC"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.10: the MCPTT emergency private priority state (the client's view of the call's G.9 state). */
enum class Mepp(override val label: String) : AnnexGState {
    NO_EMERGENCY("no-emergency"), IN_PROGRESS("in-progress"), CANCEL_PENDING("cancel-pending"), CONFIRM_PENDING("confirm-pending");
    override val machine get() = "MEPP"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.11: the MCPTT emergency private call state. */
enum class Mepc(override val label: String) : AnnexGState {
    CAPABLE("emergency-pc-capable"), REQUESTED("emergency-pc-requested"), GRANTED("emergency-pc-granted");
    override val machine get() = "MEPC"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.12: the MCPTT private emergency alert state. */
enum class Mpea(override val label: String) : AnnexGState {
    NO_ALERT("no-alert"), CONFIRM_PENDING("emergency-alert-confirm-pending"), INITIATED("emergency-alert-initiated"),
    CANCEL_PENDING("emergency-alert-cancel-pending");
    override val machine get() = "MPEA"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.15: the MCPTT emergency ad hoc group state (the client's view of the ad hoc group's in-progress emergency state, G.14). */
enum class Meag(override val label: String) : AnnexGState {
    NO_EMERGENCY("no-emergency"), IN_PROGRESS("in-progress"), CANCEL_PENDING("cancel-pending"), CONFIRM_PENDING("confirm-pending");
    override val machine get() = "MEAG"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.16: the MCPTT emergency ad hoc group call state. */
enum class Meagc(override val label: String) : AnnexGState {
    CAPABLE("emergency-gc-capable"), REQUESTED("emergency-call-requested"), GRANTED("emergency-call-granted");
    override val machine get() = "MEAGC"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.18: the MCPTT imminent peril ad hoc group state (the client's view of G.17). */
enum class Miag(override val label: String) : AnnexGState {
    NO_IMMINENT_PERIL("no-imminent-peril"), IN_PROGRESS("in-progress"), CANCEL_PENDING("cancel-pending"), CONFIRM_PENDING("confirm-pending");
    override val machine get() = "MIAG"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.19: the MCPTT imminent peril ad hoc group call state. */
enum class Miagc(override val label: String) : AnnexGState {
    CAPABLE("imminent-peril-gc-capable"), REQUESTED("imminent-peril-call-requested"), GRANTED("imminent-peril-call-granted");
    override val machine get() = "MIAGC"
    override val number get() = ordinal + 1
    override fun toString() = text
}

/** G.20: the MCPTT ad hoc group emergency alert state. */
enum class AhMea(override val label: String) : AnnexGState {
    NO_ALERT("no-adhoc-alert"), CONFIRM_PENDING("adhoc-emergency-alert-confirm-pending"), INITIATED("adhoc-emergency-alert-initiated"),
    CANCEL_PENDING("adhoc-emergency-alert-cancel-pending");
    override val machine get() = "AH-MEA"
    override val number get() = ordinal + 1
    override fun toString() = text
    /** The alert is outstanding (G.1: it keeps the MCPTT emergency state set): being raised or initiated (AH-MEA 2, 3). */
    val outstanding: Boolean get() = this == CONFIRM_PENDING || this == INITIATED
}

/** The annex G states of one ad hoc group call and its ad hoc group (G.15, G.16, G.18, G.19). */
data class AdhocPriorityStates(
    val meag: Meag = Meag.NO_EMERGENCY,
    val meagc: Meagc = Meagc.CAPABLE,
    val miag: Miag = Miag.NO_IMMINENT_PERIL,
    val miagc: Miagc = Miagc.CAPABLE,
) {
    /** The ad hoc group is in its in-progress emergency state, as this client sees it (MEAG 2, or MEAG 3 until released). */
    val emergency: Boolean get() = meag == Meag.IN_PROGRESS || meag == Meag.CANCEL_PENDING
    /** The same for imminent peril (MIAG 2, MIAG 3). */
    val imminentPeril: Boolean get() = miag == Miag.IN_PROGRESS || miag == Miag.CANCEL_PENDING
    fun names(): Map<String, String> = mapOf("meag" to meag.text, "meagc" to meagc.text, "miag" to miag.text, "miagc" to miagc.text)
    companion object {
        /** The states [after] changed from [before], as "MEAG 2: in-progress, MEAGC 3: emergency-call-granted"; empty if none. */
        fun changes(before: AdhocPriorityStates, after: AdhocPriorityStates): String = listOfNotNull(
            after.meag.takeIf { it != before.meag }, after.meagc.takeIf { it != before.meagc }, after.miag.takeIf { it != before.miag },
            after.miagc.takeIf { it != before.miagc }).joinToString(", ")
    }
}

/** The annex G states of one group (G.3, G.4, G.5, G.7, G.8). */
data class GroupPriorityStates(
    val meg: Meg = Meg.NO_EMERGENCY,
    val megc: Megc = Megc.CAPABLE,
    val mig: Mig = Mig.NO_IMMINENT_PERIL,
    val migc: Migc = Migc.CAPABLE,
    val mea: Mea = Mea.NO_ALERT,
) {
    /** The group is in its in-progress emergency state, as this client sees it (MEG 2, or MEG 3 until the cancel is accepted). */
    val emergency: Boolean get() = meg == Meg.IN_PROGRESS || meg == Meg.CANCEL_PENDING
    /** The same for imminent peril (MIG 2, MIG 3). */
    val imminentPeril: Boolean get() = mig == Mig.IN_PROGRESS || mig == Mig.CANCEL_PENDING
    /** The group's own states (not MEA) are all initial: nothing to show of the group. */
    val groupInitial: Boolean get() = meg == Meg.NO_EMERGENCY && megc == Megc.CAPABLE && mig == Mig.NO_IMMINENT_PERIL && migc == Migc.CAPABLE
    /** This user's alert on the group is up: initiated, or its cancellation not confirmed yet (MEA 3, MEA 4). */
    val alerting: Boolean get() = mea == Mea.INITIATED || mea == Mea.CANCEL_PENDING
    fun names(): Map<String, String> = mapOf("meg" to meg.text, "megc" to megc.text, "mig" to mig.text, "migc" to migc.text, "mea" to mea.text)
}

/** The annex G states of one private call (G.10, G.11, G.12). */
data class PrivatePriorityStates(
    val mepc: Mepc = Mepc.CAPABLE,
    val mepp: Mepp = Mepp.NO_EMERGENCY,
    val mpea: Mpea = Mpea.NO_ALERT,
) {
    /** The call is an emergency private call, as this client sees it (MEPP 2, or MEPP 3 until the cancel is accepted). */
    val emergency: Boolean get() = mepp == Mepp.IN_PROGRESS || mepp == Mepp.CANCEL_PENDING
    fun names(): Map<String, String> = mapOf("mepc" to mepc.text, "mepp" to mepp.text, "mpea" to mpea.text)
}

/** The acknowledged group call (TS 24.379 §6.3.3.3), the originating client's side. */
object AcknowledgedCall {
    /**
     * Whether the Warning header fields of a 2xx carry the mcptt-warn-code 111, "group call proceeded without all
     * required group members" (§6.3.3.3 1) a) ii), clause 4.4): the first word of a quoted warn-text.
     */
    fun proceededWithoutRequired(warnings: List<String>): Boolean = warnings.any { Regex("\"111\\b").containsMatchIn(it) }
}

/** A transition's states, and what it does to the MCPTT emergency state (G.1): true sets it, false clears it, null leaves it. */
data class Step<S>(val states: S, val mes: Boolean? = null)

/** The annex G transitions, one per clause item; no I/O. */
object PriorityTransitions {
    private fun warning149(warning: String?): Boolean = warning?.let { Regex("\"149\\b").containsMatchIn(it) } == true

    /** Whether a Warning header field carries the mcptt-warn-code 149 ("SIP INFO request pending", clause 4.4). */
    fun infoPending(warning: String?): Boolean = warning149(warning)

    // Group calls: requests (§6.2.8.1.1, §6.2.8.1.9).

    /**
     * §6.2.8.1.1 (an emergency group call, its INVITE, REFER or upgrade re-INVITE, §10.1.1.2.1.3 3)): the MCPTT
     * emergency state set (second case 1); in the first case it is already); 2) "MEGC 1" -> "MEGC 2:
     * emergency-call-requested"; 3) a) with an authorised [alert] and "MEA 1": "MEA 2: emergency-alert-confirm-pending";
     * 5) unless "MEG 2: in-progress", "MEG 4: confirm-pending".
     */
    fun emergencyRequested(s: GroupPriorityStates, alert: Boolean = false): Step<GroupPriorityStates> = Step(s.copy(
        megc = if (s.megc == Megc.CAPABLE) Megc.REQUESTED else s.megc,
        mea = if (alert && s.mea == Mea.NO_ALERT) Mea.CONFIRM_PENDING else s.mea,
        meg = if (s.meg != Meg.IN_PROGRESS) Meg.CONFIRM_PENDING else s.meg), mes = true)

    /**
     * §6.2.8.1.9 1): an imminent peril group call request carries <imminentperil-ind> "true" and moves the states only
     * with "MIGC 1" and the group in "MEG 1: no-emergency" (its NOTE: on a group in the in-progress emergency state the
     * call has that priority anyway).
     */
    fun imminentIndicated(s: GroupPriorityStates): Boolean = s.migc == Migc.CAPABLE && s.meg == Meg.NO_EMERGENCY

    /** §6.2.8.1.9 1) a) "MIGC 2: imminent-peril-call-requested", b) unless "MIG 2: in-progress", "MIG 4: confirm-pending". */
    fun imminentRequested(s: GroupPriorityStates): GroupPriorityStates = if (!imminentIndicated(s)) s else s.copy(
        migc = Migc.REQUESTED, mig = if (s.mig != Mig.IN_PROGRESS) Mig.CONFIRM_PENDING else s.mig)

    // Group calls: the answers (§6.2.8.1.4, §6.2.8.1.5, §6.2.8.1.13, §6.2.8.1.16).

    /**
     * §6.2.8.1.4: a 2xx to a priority group call request: 1) with "MEGC 2" or "MEGC 3": a) "MEG 2: in-progress", b)
     * "MEA 2" -> "MEA 3: emergency-alert-initiated" unless the [warning] has 149, c) "MEGC 3: emergency-call-granted", d)
     * "MIGC 1", "MIG 1"; or 2) with "MIGC 2" or "MIGC 3" and no warning 149: a) "MIGC 3", b) "MIG 2: in-progress".
     */
    fun groupGranted(s: GroupPriorityStates, warning: String? = null): GroupPriorityStates = when {
        s.megc != Megc.CAPABLE -> s.copy(meg = Meg.IN_PROGRESS,
            mea = if (s.mea == Mea.CONFIRM_PENDING && !warning149(warning)) Mea.INITIATED else s.mea,
            megc = Megc.GRANTED, migc = Migc.CAPABLE, mig = Mig.NO_IMMINENT_PERIL)
        s.migc != Migc.CAPABLE && !warning149(warning) -> s.copy(migc = Migc.GRANTED, mig = Mig.IN_PROGRESS)
        else -> s
    }

    /**
     * §6.2.8.1.5: a 4xx, 5xx or 6xx to a priority group call request: 1) with "MEGC 2" or "MEGC 3": a) "MEGC 1", b)
     * "MEG 4" -> "MEG 1", c) the request had <alert-ind> "true" ([alertSent]): "MEA 1: no-alert"; 2) with "MIGC 2" or
     * "MIGC 3": a) "MIG 1", b) "MIGC 1".
     */
    fun groupRefused(s: GroupPriorityStates, alertSent: Boolean = false): GroupPriorityStates {
        var t = s
        if (t.megc != Megc.CAPABLE) t = t.copy(megc = Megc.CAPABLE, meg = if (t.meg == Meg.CONFIRM_PENDING) Meg.NO_EMERGENCY else t.meg,
            mea = if (alertSent) Mea.NO_ALERT else t.mea)
        if (t.migc != Migc.CAPABLE) t = t.copy(mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE)
        return t
    }

    /**
     * §6.2.8.1.13: a SIP INFO in the dialog of a priority group call: 2) with "MEGC 3" and "MEA 2": <alert-ind> "false"
     * "MEA 1", "true" "MEA 3"; 3) with "MIGC 2" or "MIGC 3", <imminentperil-ind> "false" with <emergency-ind> "true": i)
     * "MIG 1", ii) "MIGC 1", iii) "MEG 2: in-progress" (NOTE 1: the imminent peril request denied, the call at the
     * emergency level); 4) the request sent without <originated-by> ([originatedBySent] false) and "MEA 4": <alert-ind>
     * "true" "MEA 3", "false" "MEA 1".
     */
    fun groupInfo(s: GroupPriorityStates, emergency: Boolean?, imminent: Boolean?, alert: Boolean?,
                  originatedBySent: Boolean = false): GroupPriorityStates {
        var t = s
        if (t.megc == Megc.GRANTED && t.mea == Mea.CONFIRM_PENDING && alert != null) t = t.copy(mea = if (alert) Mea.INITIATED else Mea.NO_ALERT)
        if (t.migc != Migc.CAPABLE && imminent == false && emergency == true)
            t = t.copy(mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE, meg = Meg.IN_PROGRESS)
        if (!originatedBySent && t.mea == Mea.CANCEL_PENDING && alert != null) t = t.copy(mea = if (alert) Mea.INITIATED else Mea.NO_ALERT)
        return t
    }

    /**
     * §6.2.8.1.16: the participating function's re-INVITE in the pre-established session after this client's REFER for
     * a priority group call: 1) with "MEGC 2": a) no <emergency-ind> or "true", and no <imminentperil-ind>: "MEG 2",
     * "MEGC 3"; b) with "MEA 2": <alert-ind> "true" or absent "MEA 3", "false" "MEA 1"; 2) with "MIGC 2": a)
     * <imminentperil-ind> "true" or absent: "MIGC 3", "MIG 2"; b) "false" with <emergency-ind> "true": "MEG 2" (NOTE:
     * the imminent peril request denied; the request's "MIGC 2" and "MIG 4" are left as §6.2.8.1.13 3) leaves them:
     * "MIGC 1", "MIG 1").
     */
    fun preGranted(s: GroupPriorityStates, emergency: Boolean?, imminent: Boolean?, alert: Boolean?): GroupPriorityStates {
        var t = s
        if (t.megc == Megc.REQUESTED) {
            if (emergency != false && imminent == null) t = t.copy(meg = Meg.IN_PROGRESS, megc = Megc.GRANTED)
            if (t.mea == Mea.CONFIRM_PENDING) t = t.copy(mea = if (alert == false) Mea.NO_ALERT else Mea.INITIATED)
        }
        if (t.migc == Migc.REQUESTED) {
            if (imminent != false) t = t.copy(migc = Migc.GRANTED, mig = Mig.IN_PROGRESS)
            else if (emergency == true) t = t.copy(meg = Meg.IN_PROGRESS, migc = Migc.CAPABLE, mig = Mig.NO_IMMINENT_PERIL)
        }
        return t
    }

    // Group calls: cancellations (§6.2.8.1.3, §6.2.8.1.14, §10.1.1.2.1.4, §6.2.8.1.11, §10.1.1.2.1.5, §10.1.6.2.1).

    /**
     * §6.2.8.1.3 (this user's emergency group call, "MEGC 3") and §6.2.8.1.14 (another user's, [own] false): the
     * re-INVITE cancelling the in-progress emergency state: "MEG 3: cancel-pending" in every case. Of this user's own:
     * first case ("MEA 1") 2) the MCPTT emergency state cleared; second case (an alert up, only the call cancelled) the
     * state left set (NOTE 3); third case ([cancelAlert]: the alert cancelled with it, authorised by §6.2.8.1.6) 2) b) "MEA
     * 4: Emergency-alert-cancel-pending", c) the state cleared. The user's own alert is cancelled with the emergency of
     * another user's call too (the state then cleared as in the third case), as the existing Android client does.
     */
    fun emergencyCancelRequested(s: GroupPriorityStates, cancelAlert: Boolean = false, own: Boolean = s.megc == Megc.GRANTED): Step<GroupPriorityStates> {
        val t = s.copy(meg = Meg.CANCEL_PENDING)
        return when {
            cancelAlert && s.mea != Mea.NO_ALERT -> Step(t.copy(mea = Mea.CANCEL_PENDING), mes = false)
            own && s.mea == Mea.NO_ALERT -> Step(t, mes = false)
            else -> Step(t)
        }
    }

    /**
     * §10.1.1.2.1.4 (§10.1.2.2.1.3 for a chat group call): the answer to the cancelling re-INVITE. 2xx: 2) "MEG 1", 3)
     * "MEGC 1", 4) "MEA 4" -> "MEA 1" when the request had no <originated-by> and the [warning] no 149 (with 149 the INFO
     * of §6.2.8.1.13 4) settles it). 4xx to 6xx: 1) "MEG 2: in-progress"; 2) the response's <alert-ind> "true" ([alert])
     * and no <originated-by> sent: "MEA 3"; 3) no <alert-ind> in the response and no <originated-by> sent: MEA back to
     * [meaBefore], its value before the procedure. A restored "MEA 3" sets the MCPTT emergency state again (G.5: "is set").
     */
    fun emergencyCancelAnswered(s: GroupPriorityStates, status: Int, warning: String? = null, originatedBySent: Boolean = false,
                                alert: Boolean? = null, meaBefore: Mea = s.mea): Step<GroupPriorityStates> {
        if (status in 200..299) return Step(s.copy(meg = Meg.NO_EMERGENCY, megc = Megc.CAPABLE,
            mea = if (s.mea == Mea.CANCEL_PENDING && !originatedBySent && !warning149(warning)) Mea.NO_ALERT else s.mea))
        if (status < 300) return Step(s)
        val mea = when {
            originatedBySent -> s.mea
            alert == true -> Mea.INITIATED
            alert == null -> meaBefore
            else -> s.mea
        }
        return Step(s.copy(meg = Meg.IN_PROGRESS, mea = mea), mes = if (mea != s.mea && (mea == Mea.INITIATED || mea == Mea.CONFIRM_PENDING)) true else null)
    }

    /**
     * §6.2.8.1.11 2) (the re-INVITE in a call, §10.1.1.2.1.5) and §10.1.6.2.1 7) (the MESSAGE with no call on the
     * group): "MIG 3: cancel-pending".
     */
    fun imminentCancelRequested(s: GroupPriorityStates): GroupPriorityStates = s.copy(mig = Mig.CANCEL_PENDING)

    /**
     * The answer to an imminent peril cancellation. In a call (§10.1.1.2.1.5): 2xx 2) "MIG 1", 3) "MIGC 1"; 4xx to 6xx
     * 1) a) the response's <imminentperil-ind> "true" ([imminent]) or b) none: "MIG 2: in-progress". With no call
     * ongoing ([inCall] false, §10.1.6.2.1): 2xx "MIG 1", 4xx to 6xx "MIG 2".
     */
    fun imminentCancelAnswered(s: GroupPriorityStates, status: Int, inCall: Boolean = true, imminent: Boolean? = null): GroupPriorityStates = when {
        status in 200..299 -> if (inCall) s.copy(mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE) else s.copy(mig = Mig.NO_IMMINENT_PERIL)
        status < 300 -> s
        !inCall || imminent != false -> s.copy(mig = Mig.IN_PROGRESS)
        else -> s
    }

    // Group calls: the server's indications (§10.1.1.2.1.2, §10.1.1.2.1.6, §12.1.1.3).

    /**
     * §10.1.1.2.1.6 (a re-INVITE of a group call; also the INVITE inviting this client, §10.1.1.2.1.2 4), and the
     * indications of its answers): 1) <emergency-ind> "true": c) "MEG 2", d) "MIG 1", e) "MIGC 1"; 2) <imminentperil-ind>
     * "true": b) "MIG 2" (not when 1) applies: the emergency state takes over, §6.2.8.1.13 3) a) i)); 3) <emergency-ind>
     * "false": b) ii) B) <alert-ind> "false" with <originated-by> this user ([own]): "MEA 1"; c) "MEG 1"; d) "MEGC 3" ->
     * "MEGC 1"; 4) <imminentperil-ind> "false": b) "MIG 1", c) "MIGC 1".
     */
    fun callIndicated(s: GroupPriorityStates, emergency: Boolean?, imminent: Boolean?, alert: Boolean? = null,
                      ownAlertNamed: Boolean = false): GroupPriorityStates {
        var t = s
        if (emergency == true) t = t.copy(meg = Meg.IN_PROGRESS, mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE)
        if (imminent == true && emergency != true) t = t.copy(mig = Mig.IN_PROGRESS)
        if (emergency == false) {
            if (alert == false && ownAlertNamed) t = t.copy(mea = Mea.NO_ALERT)
            t = t.copy(meg = Meg.NO_EMERGENCY, megc = if (t.megc == Megc.GRANTED) Megc.CAPABLE else t.megc)
        }
        if (imminent == false) t = t.copy(mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE)
        return t
    }

    /**
     * §12.1.1.3 (a MESSAGE notifying the group's states): 2) <alert-ind> "false": b) <originated-by> this user
     * ([ownAlertNamed]): "MEA 1" (G.1: the alert cancelled by an authorised user clears the MCPTT emergency state); c)
     * with <emergency-ind> "false" "MEG 1", "MEGC 1"; 3) <emergency-ind> "true": b) "MEG 2" (and, as in a call
     * (§10.1.1.2.1.6 1) d), e)), "MIG 1", "MIGC 1": the emergency takes over); 4) "false": b) "MEG 1", c) "MEGC 1"; 5)
     * <imminentperil-ind> "true": b) "MIG 2"; 6) "false": b) "MIG 1", c) "MIGC 1".
     */
    fun notified(s: GroupPriorityStates, emergency: Boolean?, imminent: Boolean?, alert: Boolean? = null,
                 ownAlertNamed: Boolean = false): Step<GroupPriorityStates> {
        var t = s
        var mes: Boolean? = null
        if (alert == false && ownAlertNamed && t.mea != Mea.NO_ALERT) { t = t.copy(mea = Mea.NO_ALERT); mes = false }
        if (emergency == true) t = t.copy(meg = Meg.IN_PROGRESS, mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE)
        if (emergency == false) t = t.copy(meg = Meg.NO_EMERGENCY, megc = Megc.CAPABLE)
        if (imminent == true && emergency != true) t = t.copy(mig = Mig.IN_PROGRESS)
        if (imminent == false) t = t.copy(mig = Mig.NO_IMMINENT_PERIL, migc = Migc.CAPABLE)
        return Step(t, mes)
    }

    /**
     * §6.2.8.1.17: a priority group call released, established or not: 1) "MEGC 2": a) "MEGC 1", b) "MEG 4" -> "MEG 1",
     * c) "MEA 2" -> "MEA 1"; 2) "MIGC 2": a) "MIG 4" -> "MIG 1", b) "MIGC 1"; 3) "MEGC 3" -> "MEGC 1"; 4) "MIGC 3" ->
     * "MIGC 1". Items 3) and 4) name "MEGC 2: emergency-call-granted" and "MIGC 2: imminent peril-call-granted": read, as
     * the Linux client does, as the granted states. The group's in-progress states (MEG 2, MIG 2) stay.
     */
    fun groupReleased(s: GroupPriorityStates): GroupPriorityStates {
        var t = s
        when (t.megc) {
            Megc.REQUESTED -> t = t.copy(megc = Megc.CAPABLE, meg = if (t.meg == Meg.CONFIRM_PENDING) Meg.NO_EMERGENCY else t.meg,
                mea = if (t.mea == Mea.CONFIRM_PENDING) Mea.NO_ALERT else t.mea)
            Megc.GRANTED -> t = t.copy(megc = Megc.CAPABLE)
            Megc.CAPABLE -> Unit
        }
        when (t.migc) {
            Migc.REQUESTED -> t = t.copy(migc = Migc.CAPABLE, mig = if (t.mig == Mig.CONFIRM_PENDING) Mig.NO_IMMINENT_PERIL else t.mig)
            Migc.GRANTED -> t = t.copy(migc = Migc.CAPABLE)
            Migc.CAPABLE -> Unit
        }
        return t
    }

    // The emergency alert (§12.1.1.1, §12.1.1.2, §12.1.1.5).

    /** §12.1.1.1 6) the MCPTT emergency state set, 7) "MEA 2: emergency-alert-confirm-pending". */
    fun alertRequested(s: GroupPriorityStates): Step<GroupPriorityStates> = Step(s.copy(mea = Mea.CONFIRM_PENDING), mes = true)

    /**
     * §12.1.1.1: a 2xx "MEA 3: emergency-alert-initiated"; a 4xx, 5xx or 6xx "MEA 1: no-alert", the MCPTT emergency state
     * left set (NOTE 3).
     */
    fun alertAnswered(s: GroupPriorityStates, status: Int): GroupPriorityStates = when {
        status in 200..299 -> s.copy(mea = Mea.INITIATED)
        status >= 300 -> s.copy(mea = Mea.NO_ALERT)
        else -> s
    }

    /**
     * §12.1.1.2 7) (this user's own alert, no <originated-by>) and §12.1.1.5 8) (with the group's emergency state, its
     * <alert-ind> "false"): "MEA 4: Emergency-alert-cancel-pending". G.1 clears the MCPTT emergency state with the
     * initiator's cancellation; the Linux client clears it as the request goes, as here.
     */
    fun alertCancelRequested(s: GroupPriorityStates): Step<GroupPriorityStates> = Step(s.copy(mea = Mea.CANCEL_PENDING), mes = false)

    /**
     * §12.1.1.2 (the receipt, <alert-ind-rcvd> "true" for this client), the request without <originated-by>: 1) <alert-ind>
     * "false" with "MEA 4": a) "MEA 1", b) the emergency state cleared; 2) "true" with "MEA 4": "MEA 3"; 3) <emergency-ind>
     * "false" and the request had it ([emergencySent]): a) "MEGC 1", b) "MEG 1".
     */
    fun alertCancelReceipt(s: GroupPriorityStates, alert: Boolean?, emergency: Boolean? = null, emergencySent: Boolean = false): Step<GroupPriorityStates> {
        var t = s
        var mes: Boolean? = null
        if (t.mea == Mea.CANCEL_PENDING && alert == false) { t = t.copy(mea = Mea.NO_ALERT); mes = false }
        if (t.mea == Mea.CANCEL_PENDING && alert == true) t = t.copy(mea = Mea.INITIATED)
        if (emergency == false && emergencySent) t = t.copy(megc = Megc.CAPABLE, meg = Meg.NO_EMERGENCY)
        return Step(t, mes)
    }

    /**
     * §12.1.1.2 and §12.1.1.5 (4xx to 6xx), the request without <originated-by>: with "MEA 4", 1) the response's
     * <alert-ind> "true" or 2) (§12.1.1.2) no <alert-ind>: "MEA 3: emergency-alert-initiated" (G.5: the MCPTT emergency
     * state then set again).
     */
    fun alertCancelRefused(s: GroupPriorityStates, alert: Boolean?): Step<GroupPriorityStates> =
        if (s.mea == Mea.CANCEL_PENDING && alert != false) Step(s.copy(mea = Mea.INITIATED), mes = true) else Step(s)

    /**
     * §12.1.1.5 receipt (<emergency-ind-rcvd> "true" for this client): 1) <emergency-ind> "false": "MEG 1"; with the
     * request's <alert-ind> "false" ([alertSent]) and "MEA 4": 2) <alert-ind> "true" "MEA 3"; 3) "false" a) "MEA 1", b)
     * the emergency state cleared.
     */
    fun emergencyStateCancelReceipt(s: GroupPriorityStates, emergency: Boolean?, alert: Boolean?, alertSent: Boolean): Step<GroupPriorityStates> {
        var t = s
        var mes: Boolean? = null
        if (emergency == false) t = t.copy(meg = Meg.NO_EMERGENCY)
        if (alertSent && t.mea == Mea.CANCEL_PENDING && alert == true) t = t.copy(mea = Mea.INITIATED)
        if (alertSent && t.mea == Mea.CANCEL_PENDING && alert == false) { t = t.copy(mea = Mea.NO_ALERT); mes = false }
        return Step(t, mes)
    }

    // Private calls (§6.2.8.3, §11.1.1.2.1.3 to .5, §6.2.8.1.18).

    /**
     * §6.2.8.3.2 (an emergency private call's INVITE or REFER, or the upgrade re-INVITE, §11.1.1.2.1.5 1)), with "MEPC
     * 1": 1) the MCPTT emergency state set; 2) "MEPC 2: emergency-pc-requested"; 3) a) with an authorised [alert] "MPEA 2";
     * 5) unless "MEPP 2", "MEPP 4: confirm-pending".
     */
    fun privateRequested(s: PrivatePriorityStates, alert: Boolean = false): Step<PrivatePriorityStates> {
        if (s.mepc != Mepc.CAPABLE) return Step(s)
        return Step(s.copy(mepc = Mepc.REQUESTED, mpea = if (alert) Mpea.CONFIRM_PENDING else s.mpea,
            mepp = if (s.mepp != Mepp.IN_PROGRESS) Mepp.CONFIRM_PENDING else s.mepp), mes = true)
    }

    /**
     * §6.2.8.3.4: a 2xx, with "MEPC 2" or "MEPC 3": 1) "MEPP 2: in-progress", 2) "MEPC 3: emergency-pc-granted", 3)
     * "MPEA 2" -> "MPEA 3" unless the [warning] has 149.
     */
    fun privateGranted(s: PrivatePriorityStates, warning: String? = null): PrivatePriorityStates =
        if (s.mepc == Mepc.CAPABLE) s else s.copy(mepp = Mepp.IN_PROGRESS, mepc = Mepc.GRANTED,
            mpea = if (s.mpea == Mpea.CONFIRM_PENDING && !warning149(warning)) Mpea.INITIATED else s.mpea)

    /**
     * §6.2.8.3.5: a 4xx, 5xx or 6xx, with "MEPC 2" or "MEPC 3": 1) "MEPC 1", 2) "MEPP 4" -> "MEPP 1", 3) the request had
     * <alert-ind> "true" ([alertSent]): "MPEA 1".
     */
    fun privateRefused(s: PrivatePriorityStates, alertSent: Boolean = false): PrivatePriorityStates =
        if (s.mepc == Mepc.CAPABLE) s else s.copy(mepc = Mepc.CAPABLE,
            mepp = if (s.mepp == Mepp.CONFIRM_PENDING) Mepp.NO_EMERGENCY else s.mepp, mpea = if (alertSent) Mpea.NO_ALERT else s.mpea)

    /**
     * §6.2.8.3.6 (this user's emergency private call, "MEPC 3") and §6.2.8.3.8 (a third party's cancel, [own] false):
     * "MEPP 3: cancel-pending" in every case. Of this user's own: first case ("MPEA 1") 2) the MCPTT emergency state
     * cleared; second case (alert up, only the call) left set (NOTE 3); third case ([cancelAlert], authorised by
     * §6.2.8.3.1.3) 2) b) "MPEA 4", 5) the state cleared.
     */
    fun privateCancelRequested(s: PrivatePriorityStates, cancelAlert: Boolean = false, own: Boolean = s.mepc == Mepc.GRANTED): Step<PrivatePriorityStates> {
        val t = s.copy(mepp = Mepp.CANCEL_PENDING)
        return when {
            !own -> Step(t)
            s.mpea == Mpea.NO_ALERT -> Step(t, mes = false)
            cancelAlert -> Step(t.copy(mpea = Mpea.CANCEL_PENDING), mes = false)
            else -> Step(t)
        }
    }

    /**
     * §11.1.1.2.1.4: the answer to the cancelling re-INVITE. 2xx: 2) "MEPP 1", 3) "MEPC 1", 4) "MPEA 4" -> "MPEA 1" with
     * no <originated-by> sent and no warning 149. 4xx to 6xx: 1) the response's <emergency-ind> "true": "MEPP 2"; 2) its
     * <alert-ind> "true", no <originated-by> sent: "MPEA 3"; 3) no MCPTT-Info body ([body] false): "MEPP 2" and MPEA back
     * to [mpeaBefore].
     */
    fun privateCancelAnswered(s: PrivatePriorityStates, status: Int, warning: String? = null, originatedBySent: Boolean = false,
                              body: Boolean = false, emergency: Boolean? = null, alert: Boolean? = null,
                              mpeaBefore: Mpea = s.mpea): PrivatePriorityStates {
        if (status in 200..299) return s.copy(mepp = Mepp.NO_EMERGENCY, mepc = Mepc.CAPABLE,
            mpea = if (s.mpea == Mpea.CANCEL_PENDING && !originatedBySent && !warning149(warning)) Mpea.NO_ALERT else s.mpea)
        if (status < 300) return s
        var t = s
        if (body && emergency == true) t = t.copy(mepp = Mepp.IN_PROGRESS)
        if (body && alert == true && !originatedBySent) t = t.copy(mpea = Mpea.INITIATED)
        if (!body) t = t.copy(mepp = Mepp.IN_PROGRESS, mpea = mpeaBefore)
        return t
    }

    /**
     * §6.2.8.3.7: a SIP INFO in the dialog of a priority private call: 1) "MPEA 2": <alert-ind> "false" "MPEA 1", "true"
     * "MPEA 3"; 2) "MPEA 4": "true" "MPEA 3", "false" "MPEA 1".
     */
    fun privateInfo(s: PrivatePriorityStates, alert: Boolean?): PrivatePriorityStates = when {
        alert == null -> s
        s.mpea == Mpea.CONFIRM_PENDING || s.mpea == Mpea.CANCEL_PENDING -> s.copy(mpea = if (alert) Mpea.INITIATED else Mpea.NO_ALERT)
        else -> s
    }

    /**
     * §11.1.1.2.1.3 (a re-INVITE of the private call; and §11.1.1.2.1.2 for the INVITE inviting this client): 1)
     * <emergency-ind> "true": b) "MEPP 2"; 2) "false": a) iii) B) <originated-by> this user ([ownAlertNamed]) "MPEA 1", b)
     * "MEPP 1", c) "MEPC 3" -> "MEPC 1".
     */
    fun privateIndicated(s: PrivatePriorityStates, emergency: Boolean?, ownAlertNamed: Boolean = false): PrivatePriorityStates = when (emergency) {
        true -> s.copy(mepp = Mepp.IN_PROGRESS)
        false -> s.copy(mepp = Mepp.NO_EMERGENCY, mepc = if (s.mepc == Mepc.GRANTED) Mepc.CAPABLE else s.mepc,
            mpea = if (ownAlertNamed) Mpea.NO_ALERT else s.mpea)
        null -> s
    }

    /**
     * §6.2.8.1.18: an emergency private call released, established or not: with "MEPC 2: emergency-call-requested", a)
     * "MEPC 1", b) "MEPP 4" -> "MEPP 1", c) "MPEA 2" -> "MPEA 1". (The clause has no item for "MEPC 3": the granted state
     * stays with the call, which is gone.)
     */
    fun privateReleased(s: PrivatePriorityStates): PrivatePriorityStates =
        if (s.mepc != Mepc.REQUESTED) s else s.copy(mepc = Mepc.CAPABLE,
            mepp = if (s.mepp == Mepp.CONFIRM_PENDING) Mepp.NO_EMERGENCY else s.mepp,
            mpea = if (s.mpea == Mpea.CONFIRM_PENDING) Mpea.NO_ALERT else s.mpea)
}

/**
 * The ad hoc group call transitions (TS 24.379 §6.2.8.1.21 to §6.2.8.1.27, §17.2.2.1.2 4), 5), annex G.15, G.16, G.18,
 * G.19) and the ad hoc group emergency alert's (§12.1A.1.1 to §12.1A.1.3, annex G.20), one per clause item; no I/O.
 * Checked item by item against the Linux client's (client_rules.hpp adhoc_priority_*, adhoc.cpp, incoming_calls.cpp).
 */
object AdhocPriorityTransitions {
    // The calls: requests (§6.2.8.1.21, §6.2.8.1.25).

    /**
     * §6.2.8.1.21 (the INVITE or REFER of an emergency ad hoc group call, also one originated in the MCPTT emergency
     * state, §17.2.2.1.1 15), §17.2.2.2.1 10)): 1) the MCPTT emergency state set; 3) "MEAGC 2: emergency-call-requested";
     * 4) "MEAG 4: confirm-pending" (unconditionally, unlike §6.2.8.1.1 5) for a group: the ad hoc group is the call's).
     */
    fun emergencyRequested(s: AdhocPriorityStates): Step<AdhocPriorityStates> =
        Step(s.copy(meagc = Meagc.REQUESTED, meag = Meag.CONFIRM_PENDING), mes = true)

    /**
     * §6.2.8.1.25 1): an imminent peril ad hoc group call request carries <imminentperil-ind> "true" and the
     * Resource-Priority, and moves the states, only with "MIAGC 1" and the ad hoc group in "MEAG 1: no-emergency". A new
     * ad hoc call's group is new, so it holds at the call's start (as the Linux client).
     */
    fun imminentIndicated(s: AdhocPriorityStates): Boolean = s.miagc == Miagc.CAPABLE && s.meag == Meag.NO_EMERGENCY

    /** §6.2.8.1.25 1) b) "MIAGC 2: imminent-peril-call-requested", c) "MIAG 4: confirm-pending". */
    fun imminentRequested(s: AdhocPriorityStates): AdhocPriorityStates =
        if (!imminentIndicated(s)) s else s.copy(miagc = Miagc.REQUESTED, miag = Miag.CONFIRM_PENDING)

    // The calls: the answers (§6.2.8.1.22, §6.2.8.1.23, §6.2.8.1.26).

    /**
     * §6.2.8.1.22 (a 2xx to the INVITE of a priority ad hoc group call, §17.2.2.1.1 2xx 6)): 1) with "MEAGC 2": a) "MEAG
     * 2: in-progress", b) "MEAGC 3: emergency-call-granted", c) "MIAGC 1", "MIAG 1"; or 2) with "MIAGC 2": a) "MIAGC 3", b)
     * "MIAG 2: in-progress".
     */
    fun granted(s: AdhocPriorityStates): AdhocPriorityStates = when {
        s.meagc == Meagc.REQUESTED -> s.copy(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED, miagc = Miagc.CAPABLE, miag = Miag.NO_IMMINENT_PERIL)
        s.miagc == Miagc.REQUESTED -> s.copy(miagc = Miagc.GRANTED, miag = Miag.IN_PROGRESS)
        else -> s
    }

    /**
     * §6.2.8.1.23 (a 4xx, 5xx or 6xx to the INVITE or REFER of a priority ad hoc group call): 1) with "MEAGC 2": a)
     * "MEAGC 1", b) "MEAG 4" -> "MEAG 1"; or 2) with "MIAGC 2": a) the confirm-pending MIAG -> "MIAG 1" (the clause writes
     * "MIAG 1: confirm-pending": confirm-pending is MIAG 4, G.18, as the Linux client reads it), b) "MIAGC 1".
     */
    fun refused(s: AdhocPriorityStates): AdhocPriorityStates = when {
        s.meagc == Meagc.REQUESTED -> s.copy(meagc = Meagc.CAPABLE, meag = if (s.meag == Meag.CONFIRM_PENDING) Meag.NO_EMERGENCY else s.meag)
        s.miagc == Miagc.REQUESTED -> s.copy(miagc = Miagc.CAPABLE, miag = if (s.miag == Miag.CONFIRM_PENDING) Miag.NO_IMMINENT_PERIL else s.miag)
        else -> s
    }

    /**
     * §6.2.8.1.26: the participating function's re-INVITE in the pre-established session after this client's REFER for a
     * priority ad hoc group call, with its <adhoc-emergency-ind> and <imminentperil-ind> (null: absent): 1) with "MEAGC
     * 2": a) no <adhoc-emergency-ind> or "true", and no <imminentperil-ind>: i) "MEAG 2", ii) "MEAGC 3"; 2) with "MIAGC 2":
     * a) <imminentperil-ind> "true" or absent: i) "MIAGC 3", ii) "MIAG 2"; or b) "false" with <adhoc-emergency-ind>
     * "true": "MEAG 2" (the NOTE: the imminent peril request denied, the user takes part at the emergency level). In b)
     * the clause leaves MIAGC and MIAG; they go back to "MIAGC 1" and (from "MIAG 4") "MIAG 1" as after a refusal
     * (§6.2.8.1.23 2)), as the Linux client does, so that the release (§6.2.8.1.27) finds them as after a refusal.
     */
    fun preGranted(s: AdhocPriorityStates, adhocEmergency: Boolean?, imminent: Boolean?): AdhocPriorityStates {
        var t = s
        if (t.meagc == Meagc.REQUESTED && adhocEmergency != false && imminent == null) t = t.copy(meag = Meag.IN_PROGRESS, meagc = Meagc.GRANTED)
        if (t.miagc == Miagc.REQUESTED) {
            if (imminent != false) t = t.copy(miagc = Miagc.GRANTED, miag = Miag.IN_PROGRESS)
            else if (adhocEmergency == true) t = t.copy(meag = Meag.IN_PROGRESS, miagc = Miagc.CAPABLE,
                miag = if (t.miag == Miag.CONFIRM_PENDING) Miag.NO_IMMINENT_PERIL else t.miag)
        }
        return t
    }

    // The calls: the server's indications (§17.2.2.1.2, §17.2.2.2.2).

    /**
     * §17.2.2.1.2 (the INVITE inviting this client, and §17.2.2.2.2 its re-INVITE over the pre-established session; a
     * re-INVITE in the call too: G.15 "Emergency adhoc group call request received (on behalf of another user)", G.18
     * the same): 4) <adhoc-emergency-ind> "true": b) "MEAG 2: in-progress", c) "MIAGC 1", "MIAG 1"; 5) <imminentperil-ind>
     * "true": b) "MIAG 2: in-progress" (not with 4): the emergency takes over, §6.2.8.1.22 1) c)). An indication "false"
     * has no ad hoc clause; read as the group's (§10.1.1.2.1.6 3) c), d), 4) b), c)): G.15 "Emergency adhoc group call
     * release request received from the MCPTT server" "MEAG 1", "MEAGC 3" -> "MEAGC 1"; "MIAG 1", "MIAGC 1".
     */
    fun indicated(s: AdhocPriorityStates, adhocEmergency: Boolean?, imminent: Boolean?): AdhocPriorityStates {
        var t = s
        if (adhocEmergency == true) t = t.copy(meag = Meag.IN_PROGRESS, miagc = Miagc.CAPABLE, miag = Miag.NO_IMMINENT_PERIL)
        if (imminent == true && adhocEmergency != true) t = t.copy(miag = Miag.IN_PROGRESS)
        if (adhocEmergency == false) t = t.copy(meag = Meag.NO_EMERGENCY, meagc = if (t.meagc == Meagc.GRANTED) Meagc.CAPABLE else t.meagc)
        if (imminent == false) t = t.copy(miag = Miag.NO_IMMINENT_PERIL, miagc = if (t.miagc == Miagc.GRANTED) Miagc.CAPABLE else t.miagc)
        return t
    }

    // The calls: release (§6.2.8.1.27; §17.2.3, §17.2.4).

    /**
     * G.15 "MEAG 3: cancel-pending": "Emergency adhoc group call release request sent by authorized user", the
     * originator's release of its ad hoc call for all (§17.2.3.1.1, §17.2.3.2.1); G.18 "MIAG 3" the same for imminent
     * peril. Only from the in-progress states.
     */
    fun releaseRequested(s: AdhocPriorityStates): AdhocPriorityStates = s.copy(
        meag = if (s.meag == Meag.IN_PROGRESS) Meag.CANCEL_PENDING else s.meag,
        miag = if (s.miag == Miag.IN_PROGRESS) Miag.CANCEL_PENDING else s.miag)

    /** How an ad hoc call ended, for [released]: left (or failed), released by the server, released by this user for all. */
    enum class Release { LEFT, BY_SERVER, BY_INITIATOR }

    /**
     * §6.2.8.1.27 (the release of a priority ad hoc group call in progress or being established, by either side, on
     * demand or over the pre-established session, §17.2.3, §17.2.4; TS 24.380 §9.2.2): 1) "MEAGC 2": a) "MEAGC 1", b) the
     * confirm-pending MEAG -> "MEAG 1" (written "MEAG 3: confirm-pending": confirm-pending is MEAG 4, G.15); 2) "MIAGC
     * 2": a) "MIAGC 1", b) the confirm-pending MIAG (written "MIAG 3") -> "MIAG 1"; 3) the granted emergency call (written
     * "MEAGC 2: emergency-call-granted": granted is MEAGC 3, G.16): a) "MEAG 1", b) "MEAGC 1"; 4) the granted imminent
     * peril call (written "MIAGC 2"; MIAGC 3, G.19): a) "MIAG 1", b) "MIAGC 1". The same readings as the Linux client.
     * Then the ad hoc group's release ([how] not LEFT): G.15 "MEAG 1" on the "release request received from the MCPTT
     * server" or the "release response (success) in response to initiator's request", G.18 "MIAG 1" the same. G.1: "MCPTT
     * emergency adhoc group call cancelled by initiator" clears the MCPTT emergency state (its "if there is no
     * outstanding MCPTT adhoc emergency alert" is the store's, GroupPriorityStore.applyEmergencyState): this user's
     * release for all of the emergency ad hoc call it was granted.
     */
    fun released(s: AdhocPriorityStates, how: Release = Release.LEFT): Step<AdhocPriorityStates> {
        var t = s
        if (t.meagc == Meagc.REQUESTED) t = t.copy(meagc = Meagc.CAPABLE, meag = if (t.meag == Meag.CONFIRM_PENDING) Meag.NO_EMERGENCY else t.meag)
        if (t.miagc == Miagc.REQUESTED) t = t.copy(miagc = Miagc.CAPABLE, miag = if (t.miag == Miag.CONFIRM_PENDING) Miag.NO_IMMINENT_PERIL else t.miag)
        if (t.meagc == Meagc.GRANTED) t = t.copy(meag = Meag.NO_EMERGENCY, meagc = Meagc.CAPABLE)
        if (t.miagc == Miagc.GRANTED) t = t.copy(miag = Miag.NO_IMMINENT_PERIL, miagc = Miagc.CAPABLE)
        if (how != Release.LEFT) t = t.copy(meag = Meag.NO_EMERGENCY, miag = Miag.NO_IMMINENT_PERIL)
        return Step(t, mes = if (how == Release.BY_INITIATOR && s.meagc == Meagc.GRANTED) false else null)
    }

    // The ad hoc group emergency alert (§12.1A.1.1, §12.1A.1.2, §12.1A.1.3).

    /** §12.1A.1.1 6) the MCPTT emergency state set ("may"), 7) "AH-MEA 2: adhoc-emergency-alert-confirm-pending" ("may"). */
    fun alertRequested(s: AhMea): Step<AhMea> = Step(AhMea.CONFIRM_PENDING, mes = true)

    /**
     * §12.1A.1.1: a 2xx 1) "AH-MEA 2" -> "AH-MEA 3: adhoc-emergency-alert-initiated"; a 4xx, 5xx or 6xx "AH-MEA 1:
     * no-adhoc-alert", the MCPTT emergency state left set (NOTE 5).
     */
    fun alertAnswered(s: AhMea, status: Int): AhMea = when {
        status in 200..299 -> if (s == AhMea.CONFIRM_PENDING) AhMea.INITIATED else s
        status >= 300 -> AhMea.NO_ALERT
        else -> s
    }

    /**
     * §12.1A.1.2 4) f), 7): the cancellation of this user's own alert (no <originated-by>) "AH-MEA 4:
     * adhoc-emergency-alert-cancel-pending" (G.20: the MCPTT emergency state "is clear"; G.1 clears it with the
     * initiator's cancellation). Another user's alert cancelled (with <originated-by>) leaves this user's state.
     */
    fun alertCancelRequested(s: AhMea): Step<AhMea> = Step(AhMea.CANCEL_PENDING, mes = false)

    /**
     * The controlling function's receipt (<adhoc-alert-ind-rcvd> "true" with this client's <mcptt-client-id>): of the
     * cancellation (§12.1A.1.2), the request without <originated-by>: 1) <adhoc-alert-ind> "false" with "AH-MEA 4": a)
     * "AH-MEA 1", b) the MCPTT emergency state cleared; 2) "true" with "AH-MEA 4": "AH-MEA 3" (G.20: the state then "is
     * set"); of the alert (§12.1A.3.1 3) e), as the Linux client): "true" with "AH-MEA 2": "AH-MEA 3".
     */
    fun alertReceipt(s: AhMea, alert: Boolean): Step<AhMea> = when {
        s == AhMea.CANCEL_PENDING && !alert -> Step(AhMea.NO_ALERT, mes = false)
        s == AhMea.CANCEL_PENDING -> Step(AhMea.INITIATED, mes = true)
        s == AhMea.CONFIRM_PENDING && alert -> Step(AhMea.INITIATED)
        else -> Step(s)
    }

    /**
     * §12.1A.1.2 (4xx, 5xx or 6xx to the cancellation, the request without <originated-by>): with "AH-MEA 4", 1) the
     * response's <adhoc-alert-ind> "true" or 2) none: "AH-MEA 3: adhoc-emergency-alert-initiated" (G.20: the MCPTT
     * emergency state then set again). [alert]: the response's <adhoc-alert-ind> (null: none).
     */
    fun alertCancelRefused(s: AhMea, alert: Boolean?): Step<AhMea> =
        if (s == AhMea.CANCEL_PENDING && alert != false) Step(AhMea.INITIATED, mes = true) else Step(s)

    /**
     * §12.1A.1.3 2) b): a cancellation notice whose <originated-by> is this user (its alert cancelled by an authorised
     * user, NOTE 2): "AH-MEA 1: no-adhoc-alert"; G.1 "MCPTT adhoc emergency alert cancelled (by authorised-user)" clears
     * the MCPTT emergency state.
     */
    fun alertCancelledByOther(s: AhMea): Step<AhMea> = Step(AhMea.NO_ALERT, mes = if (s == AhMea.NO_ALERT) null else false)
}
