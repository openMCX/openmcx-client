//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.withContext
import org.openmcx.client.mcvideo.CallProtection
import org.openmcx.client.mcvideo.GroupKeySubscriptions
import org.openmcx.client.security.GroupKeys
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.KmsDocuments
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.selects.select
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.ClientRules
import org.openmcx.client.client.Icsi
import org.openmcx.client.client.McxClient
import org.openmcx.client.client.ServiceHandler
import org.openmcx.client.body.McService
import org.openmcx.client.media.AudioDevices
import org.openmcx.client.media.SpeechCodecFactory
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.InviteAccept
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.net.InetAddress
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

open class CallError(message: String, val status: Int? = null) : Exception(message)

/**
 * The call types of TS 24.379: private (§11.1; a first-to-answer call is a private call once an invitee answered,
 * §11.1.1, its session type "first-to-answer" kept in [Call.firstToAnswer]), prearranged (§10.1.1), chat (§10.1.2)
 * and ad hoc (§17) group calls. A broadcast group call (§6.2.8.2) is a prearranged or ad hoc call with
 * [Call.broadcast].
 */
enum class CallType(val sessionType: String) {
    PRIVATE("private"), PREARRANGED("prearranged"), ADHOC("adhoc"), CHAT("chat");

    companion object {
        const val FIRST_TO_ANSWER = "first-to-answer"
        /** An ambient listening call (§11.1.6) is a private call; its type and our role are in [Call.ambientType]. */
        const val AMBIENT = "ambient-listening"
        fun of(sessionType: String?) = if (sessionType == FIRST_TO_ANSWER || sessionType == AMBIENT) PRIVATE
            else entries.firstOrNull { it.sessionType == sessionType }
    }
}

/** Commencement modes of a private call (TS 24.379 §11.1.1.2.1.1 step 14, RFC 5373). */
enum class Commencement { AUTOMATIC, MANUAL, FORCED }

/** One MCPTT call and its media. */
class Call internal constructor(
    val id: Int,
    val type: CallType,
    val outgoing: Boolean,
    /** The called or calling MCPTT ID (private), or the group ID (group and ad hoc). */
    @Volatile var peer: String?,
    @Volatile var groupId: String?,
) {
    @Volatile var state: String = "setup" // setup, ringing, established, released
    /** False for a private call without floor control (TS 24.379 §11.1.2): both parties speak at once. */
    @Volatile var floorControl: Boolean = true
    @Volatile var dialog: Dialog? = null
    @Volatile var media: MediaSession? = null
    @Volatile var releaseReason: String? = null
    @Volatile var invite: SipRequest? = null
    internal var incoming: ServerTransaction? = null
    internal val answered = CompletableDeferred<Boolean>()
    internal var refresher: Job? = null
    @Volatile var sessionExpires = 0
    /** `normal`, `emergency` or `imminent` (peril): as requested, or as the server last announced (§6.2.8). */
    @Volatile var priority: String = "normal"
    /** A private call's annex G states (TS 24.379 G.10 to G.12: MEPP, MEPC, MPEA); initial for any other call. */
    @Volatile var privateStates: PrivatePriorityStates = PrivatePriorityStates()
    /** An ad hoc group call's annex G states (TS 24.379 G.15, G.16, G.18, G.19: MEAG, MEAGC, MIAG, MIAGC); initial for any other call. */
    @Volatile var adhocStates: AdhocPriorityStates = AdhocPriorityStates()
    /** How an ad hoc call is ending, for §6.2.8.1.27 and G.15, G.18 ([AdhocPriorityTransitions.released]); left by default. */
    @Volatile internal var adhocRelease: AdhocPriorityTransitions.Release = AdhocPriorityTransitions.Release.LEFT
    val startedAt = System.currentTimeMillis()
    /** Functional aliases (TS 24.379 §9A): the alias the caller presented, and the alias that was called. */
    @Volatile var callingAlias: String? = null
    @Volatile var calledAlias: String? = null
    val floorEvents: MutableList<String> = CopyOnWriteArrayList()
    /** The last floor event for the user: not a report of received speech being rendered. */
    val lastFloorEvent: String? get() = floorEvents.lastOrNull { !it.startsWith("rendering ") }
    /**
     * The implicit floor request of the call's initial INVITE (TS 24.380 §14.2.5): null without one, then "offered",
     * and at the 200 (OK) "accepted", "granted" (by the answer's "mc_granted", §14.2.4) or "not accepted".
     */
    @Volatile var implicitFloorRequest: String? = null
    /** The o= of this client's SDP in the call: one session ID, the version incremented (RFC 3264 §8). */
    internal val origin = McpttSdp.Origin()
    /** Our initial INVITE's offer had "mc_granted" (TS 24.380 §14.2.4). */
    @Volatile var grantedOffered: Boolean = false
    /** A first-to-answer call (§11.1.1.2.1.1 step 15, §11.1.1.2.1.2 step 8): [invitees] the users it was made to. */
    @Volatile var firstToAnswer: Boolean = false
    @Volatile var invitees: List<String> = emptyList()
    /** A broadcast group call (TS 24.379 §6.2.8.2, `<broadcast-ind>`): only its initiator talks (TS 24.380 bit B). */
    @Volatile var broadcast: Boolean = false
    /** An ad hoc group call's participant criteria (§17.2.2.1.1 step 12), as last accepted (§17.2.6.1.1 step 2a). */
    @Volatile var criteria: String? = null
    /** The constituent group a call on a regroup or temporary group is placed from (§10.1.1.2.1.1 step 14 d)). */
    @Volatile var associatedGroup: String? = null
    /** The MCPTT session identity (the 200 (OK)'s Contact): rejoining an ad hoc call targets it (§17.2.5.1.1). */
    @Volatile var sessionUri: String? = null
    /** The floor priority negotiated ("mc_priority", TS 24.380 §14.3.3) that our Floor Requests carry. */
    @Volatile var floorPriority: Int? = null
    /** The outcome of the last modification of an ad hoc call's participants or criteria (§17.2.6.1.1). */
    @Volatile var lastModification: String? = null
    /**
     * An end-to-end protected ad hoc group call (§17.2.2.1.1 2xx step 3, §17.2.2.1.2 step 7): the preconfigured group
     * named in <preconfigured-group-id>, whose GMK keys its speech (TS 33.180 §5.7, §7.3); null in the clear.
     */
    @Volatile var securityGroup: String? = null
    /** An ad hoc call's listed participants (§17.2.2.1.1 step 11), candidates for the sender of its protected speech. */
    @Volatile var adhocParticipants: List<String> = emptyList()
    /** A protected incoming call's keys, opened before it is answered: its PCK (private) or GMK (group). */
    internal var keys: Pair<org.openmcx.client.security.KeyMessage?, org.openmcx.client.security.KeyMessage?> = null to null
    /**
     * The CSB-ID of the PCK an offered private call is keyed with (TS 33.180 §7.2.1), or this client's first-to-answer
     * call's, from the invitee that answered (§7.2.4), if any.
     */
    val offeredPckId: Long? get() = keys.first?.csbId
    /** Why the PCK of the invitee that answered this client's protected first-to-answer call was refused ([McpttService.answerKey]). */
    @Volatile internal var answerKeyRefusal: String? = null
    /** A first-to-answer invitee's PCK I_MESSAGE for its answer's a=key-mgmt (§11.1.1.2.1.2 step 5). */
    internal var answerKeyMgmt: String? = null
    /** An ambient listening call (§11.1.6): its type, `remote-init` or `local-init`, and our role, `listening` or `listened-to`. */
    @Volatile var ambientType: String? = null
    @Volatile var ambientRole: String? = null
    /** §11.1.6.2.1.3 step 1: an ambient listening call is released here only with the release capability (annex D.3). */
    @Volatile var mayRelease: Boolean = true
    /**
     * §11.1.6.2.0: the listened-to user is given no indication of an ambient listening call's progress: the call is not
     * shown. For a remotely initiated one (§11.1.6.2.1.2, TS 23.379 §10.14.3.2) not even its start or end; for one the
     * listened-to user initiated (local-init), no indication of its establishment (§11.1.6.2.1.1, 200 (OK) step 3)) or
     * of its release (§11.1.6.2.1.3 step 2), §11.1.6.2.1.4 step 2)).
     */
    val hidden: Boolean get() = ambientRole == "listened-to" || (silentSetup && state != "established")
    /**
     * §11.1.7.2.2 3) a) ii), 4) a) ii): a call placed for a remotely initiated private call request with
     * <notify-remote-user> "false", "without any indication [...] that the origination of the [...] call is in
     * progress": hidden until it is established (as the Linux client).
     */
    @Volatile var silentSetup: Boolean = false
    /**
     * A hidden call the user did not ask for (remote-init): never [McpttService.active], ended by the user's own call
     * request. A local-init one is the user's call: the user may release it (§11.1.6.2.1.3).
     */
    val concealed: Boolean get() = hidden && ambientType == "remote-init"
    /** The answer mode of this private call ("Auto" or "Manual"), which its transfer or forwarding repeats (§11.1.1.2.1.1 14A) a), 14C) a)). */
    @Volatile var answerMode: String? = null
    /** Its <forwarding-sequence-number> (§11.1.1.2.1.1 14B), 14C) a1)). */
    @Volatile var forwardingSequence: Int = 0
    /** An incoming call's <mcptt-request-uri>: the MCPTT ID called, the forwarding user of a manual forwarding (§11.1.9.2.1 2) d) i) E)). */
    @Volatile var requestUri: String? = null
    /** The private call service the call is placed for or received as: `transfer`, `forwarding`, `remote` or `call-back`. */
    @Volatile var service: String? = null
    /** A ringing call declined with this status and warning (manual forwarding, §11.1.9.2.1: 480 with warning 175). */
    internal var declineWith: Pair<Int, String>? = null
    /** Over the pre-established session (TS 24.379 §8): its media the session's, left by REFER "BYE" ([McpttPreSession]). */
    @Volatile var preEstablished: Boolean = false
    /** Its REFER over the session refused with 480 "175"/"191": the call forwarded (§11.1.9.2.2). */
    @Volatile var forwardedRefusal: Boolean = false
    /**
     * §11.1.6.2.2.4: the <release-reason> of the participating function's INFO ending this ambient listening call over
     * the session; the listening user is told the call is being terminated, and the Disconnect that follows ends it.
     */
    @Volatile var terminating: String? = null
    /**
     * §11.1.8.2.3 2) b): the <replaces-header-value> of the target's 200 (OK) to this call, when it announced a transfer
     * (<transfer-announced-ind>): the target's dialog, for the transfer request.
     */
    @Volatile var transferReplaces: String? = null
    /** RFC 5359 §2.1: this user put the call on hold (a re-INVITE offering "sendonly"), for an announced transfer (§11.1.8.2.3 1)). */
    @Volatile var held: Boolean = false
    /**
     * A group call's participants, MCPTT ID to endpoint status, from the conference event package (TS 24.379 §10.1.3.2,
     * RFC 4575; [McpttConference]); the version of the last notification applied (§4.6), the notifications applied.
     */
    @Volatile var participants: Map<String, String> = emptyMap()
    /** §10.1.3.2 2): the functional alias each participant has bound to the group, where the notifications give one. */
    @Volatile var participantAliases: Map<String, String> = emptyMap()
    @Volatile var conferenceVersion: Long? = null
    @Volatile var conferenceNotifications: Int = 0
    /** The conference subscription: its Call-ID (a NOTIFY may beat its 2xx) and, once answered, its dialog. */
    @Volatile internal var conferenceCallId: String? = null
    @Volatile internal var conference: Dialog? = null
    /** The conference subscription is held (its 2xx in). */
    val conferenceSubscribed: Boolean get() = conference != null
    /**
     * An acknowledged group call (TS 24.379 §6.3.3.3, [AcknowledgedCall]): "proceeded-without-required" (2xx with
     * warning 111) or "abandoned" (warning 112), null otherwise; the <non-acknowledged-user> list of the SIP INFO; the
     * in-dialog SIP MESSAGE notices received.
     */
    @Volatile var acknowledgement: String? = null
    @Volatile var nonAcknowledgedUsers: List<String> = emptyList()
    @Volatile var acknowledgementNotices: Int = 0
}

/**
 * What a call placed for a private call service carries (TS 24.379 §11.1.1.2.1.1 14A) to 14C)): the service elements
 * of <anyExt> (<call-transfer-ind>, <call-forwarding-ind>, ...), a Priv-Answer-Mode in place of the commencement
 * mode, the Resource-Priority asked for (<ric-app-level-priority>), <remotely-initiated-call-request-ind>, the
 * <forwarding-sequence-number>; [alongside]: placed while the user's call with the requester goes on (the transferred
 * user, §11.1.8.2.2). [outcome] completes with the success of the origination: true on 180, 183 or 2xx, and on 480 with
 * warning 175 or 191 (the call was forwarded), false otherwise.
 */
class ServiceCall(
    val kind: String,
    val service: Map<String, String> = emptyMap(),
    val privAnswerMode: String? = null,
    val resourcePriority: String? = null,
    val remoteRequest: Boolean = false,
    val forwardingSequence: Int? = null,
    val alongside: Boolean = false,
    /** A forwarded call's forwarding lists (§11.1.1.2.1.1 14C) b) to e)): the cached ones with the request's entry. */
    val forwardingLists: ForwardingLists? = null,
    /** The <called-functional-alias-URI> the call carries (§11.1.1.2.1.1 14) c) ii) D), 14C) e) ii) F)). */
    val calledAlias: String? = null,
    /** §11.1.7.2.2 3) a) ii), 4) a) ii): placed without any indication that its origination is in progress. */
    val silent: Boolean = false,
    /**
     * §11.1.1.2.1.1 14) b1): the Replaces header field (RFC 3891) of the call a transfer request with a
     * <replaces-header-value> asks for (an announced transfer, §11.1.8.2.2 3)): it replaces the requester's call with the
     * target. Over the pre-established session it goes in the REFER's entry (§11.1.1.2.2.1 8) b1)).
     */
    val replaces: String? = null,
) {
    val outcome = CompletableDeferred<Boolean>()
    /** The final non-2xx response that refused the call: its status and Warning header field. */
    @Volatile var refusal: Pair<Int, String?>? = null
}

/** Tells the UI and the service about call events. */
interface CallListener {
    fun incoming(call: Call) {}
    fun changed(call: Call) {}
}

/**
 * The MCPTT client's call control (TS 24.379 §10, §11, §17; on-demand sessions only):
 * private, prearranged group and ad hoc group calls, originating and terminating, with
 * session refresh by UPDATE (docs/android/wire/phase2-mcptt.md §7).
 */
class McpttService(
    internal val client: McxClient,
    private val codecs: SpeechCodecFactory,
    val audio: AudioDevices,
) : ServiceHandler {
    internal val config = client.config.mcptt!!
    internal val ua = client.ua
    internal val scope = client.scope
    private val lock = Mutex()
    internal val ids = AtomicInteger()
    internal val _calls = MutableStateFlow<List<Call>>(emptyList())
    val calls: StateFlow<List<Call>> = _calls
    /** Finished calls, newest last, for the status view. */
    val history: MutableList<Call> = CopyOnWriteArrayList()
    var listener: CallListener? = null
    /**
     * The local answer mode for calls that do not dictate one; the client's, so that the service settings carry it
     * (TS 24.379 §7.2.3 4) a)).
     */
    var answerMode: String
        get() = client.answerModeOf(McService.MCPTT) ?: config.answerMode
        set(value) = client.setAnswerMode(McService.MCPTT, value)

    /**
     * The user's call: the newest one not released (a transferred user's call to the target is newer than its call
     * with the requester, §11.1.8.2.2); a hidden ambient listening call (§11.1.6.2.1.2) is never the user's call.
     */
    val active: Call? get() = _calls.value.lastOrNull { it.state != "released" && !it.concealed }

    /** The call-back, remotely initiated call, transfer and forwarding procedures (TS 24.379 §10.1.5, §11.1.5, §11.1.7-§11.1.9). */
    val services = PrivateServices(client, this)

    /** Regroups and temporary groups (TS 24.379 §16, TS 24.481 §6.3.14): their notices and the requests for them. */
    val regroups = Regroups(client).also { r ->
        r.inEmergency = { uri -> current.any { it.groupId == uri && it.priority == "emergency" } }
        // TS 33.180 §7.3.11, §7.3.12: the users of a regroup "shall have obtained the preconfigured group configuration
        // and GMK": its GMK is subscribed to on the notice when not held (as the Linux client), so that its calls are
        // keyed at once.
        r.created = { regroup ->
            val keyGroup = Regroup.keyGroup(regroup.uri, mapOf(regroup.uri to regroup))
            if (protectedMedia) scope.launch { withContext(NonCancellable) { obtainGroupKey(keyGroup) } }
        }
    }

    /** The pre-established session (TS 24.379 §8): calls go over it while it is usable (McpttPreSession.kt). */
    val preSession = McpttPreSession(this)

    /** The conference event package subscriptions of the group calls (TS 24.379 §10.1.3.2, McpttConference.kt). */
    internal val conference = McpttConference(this)

    /** §10.1.3.2 at the user's request: subscribe to the conference event package of [call] (or [fetch] its state once). */
    suspend fun subscribeConference(call: Call? = active, fetch: Boolean = false): Int {
        call ?: throw CallError("no call")
        if (!ConferenceRules.groupSession(call.type, call.broadcast)) throw CallError("the conference event package is for group calls that are not broadcast (§10.1.3.2)")
        return conference.subscribe(call, fetch)
    }

    /** §10.1.3.2 ("When needed the MCPTT client shall terminate the subscription"): end [call]'s conference subscription. */
    suspend fun unsubscribeConference(call: Call? = active): Int {
        call ?: throw CallError("no call")
        if (call.conference == null) throw CallError("no conference event subscription")
        return conference.end(call) ?: 0
    }

    /**
     * The annex G group states (TS 24.379 G.3 to G.8: MEG, MEGC, MIG, MIGC) this client's group calls move; the app
     * gives it the MCPTT EmergencyAlerts' store, so that the MESSAGE notifications move the same states.
     */
    @Volatile var groupStore = GroupPriorityStore()

    init {
        ua.onAck = { ack -> onAck(ack) }
        // TS 33.180 5.7, TS 24.481 §6.3.13.2.1: with protected media, once authorised, subscribe to each group's GMK
        // (the <GKTPs> of its MCS GKTP document) at the GMS-URI; each subscription is refreshed in its dialog before it
        // expires (RFC 6665 §4.1.2.2).
        if (client.config.security?.protectMedia == true) scope.launch {
            client.status.map { it.mcptt.authorised }.distinctUntilChanged().collect { authorised ->
                keyRefresh?.cancel()
                if (!authorised) { keyRefresh = null; return@collect }
                // A round of SUBSCRIBEs is not cut short, so each accepted subscription has its dialog to end it with.
                keyRefresh = scope.launch { withContext(NonCancellable) { subscribeGroupKeys() }; refreshGroupKeys() }
            }
        }
    }

    /** Each group's GMKs (TS 33.180 5.7), their CSB-IDs the GMK-IDs; from the GKTP subscriptions. */
    private val groupKeys = GroupKeys()
    val groupKeyIds: Map<String, Long> get() = groupKeys.ids

    // TS 33.180 clause 8.4: the GMK of a group also protects MCData payloads for its MC group IDs (as the Linux client).
    init { client.mcpttGroupKeys = groupKeys; client.mcpttGroupKeyFetch = { group -> adhocGroupKey(group) } }
    private val keySubscriptions = GroupKeySubscriptions()

    /** The group whose GMK keys a call on [group] (TS 24.380 §13.3.3, TS 33.180 §7.3.11, §7.3.12). */
    internal fun callKeyGroupOf(group: String): String = regroups.callKeyGroupOf(group) { groupKeys.active(it) != null }

    private fun keyedWith(group: String, keyGroup: String) =
        if (regroups.keyGroupOf(group) == keyGroup) "regroup $group keyed with the GMK %08x of its preconfigured group $keyGroup"
        else "group $group keyed with the GMK %08x of the temporary group $keyGroup it is in"

    // TS 24.380 §13.3.3 2. A): the GMK of a temporary group formed from a group of this client (its document's
    // <on-network-regrouped>) is subscribed to as the document shows it; at the authorisation by subscribeGroupKeys.
    init {
        client.groupDocumentRead = { document ->
            if (protectedMedia && document.regroupedInto.isNotEmpty() && client.status.value.mcptt.authorised)
                scope.launch { withContext(NonCancellable) { document.regroupedInto.forEach { obtainGroupKey(it) } } }
        }
    }
    private var keyRefresh: Job? = null

    private suspend fun subscribeGroupKeys() {
        val token = client.tokens?.accessToken ?: return
        val gms = config.gmsSubscriptionPsi ?: run { event("group key subscription: no GMS-URI configured"); return }
        // §17.1: the preconfigured groups of ad hoc calls too, so that their GMKs are held when a call names one.
        // TS 24.282 §24.1: and those of MCData ad hoc groups, whose payloads they protect (`mcdata.adhoc_security_groups`).
        val mcdataAdhoc = client.config.mcdata?.takeIf { it.protectPayload }?.adhocSecurityGroups.orEmpty()
        for (group in AdhocSecurity.keyGroups(config.groups, config.adhocSecurityGroups + mcdataAdhoc)) subscribeGroupKey(gms, group, token)
        config.groups.flatMap { client.groupDocuments[it]?.regroupedInto.orEmpty() }.distinct().forEach { obtainGroupKey(it) }
    }

    /**
     * The GMK of [group], the preconfigured group an ad hoc call names (§17.2.2.1.1 2xx step 3, §17.2.2.1.2 step 7),
     * the broadcast group of a hierarchy call (TS 33.180 7.3.4, 7.3.5) or the preconfigured group of a regroup (TS
     * 33.180 7.3.11, 7.3.12): subscribed to now unless it is already (TS 24.481 §6.3.13.2.1), its document read for its
     * members (the senders), then awaited.
     */
    private suspend fun adhocGroupKey(group: String): KeyMessage {
        withContext(NonCancellable) { obtainGroupKey(group) }
        return awaitGroupKey(group)
    }

    /** [adhocGroupKey] without the wait: the GKTP subscription for [group] unless its GMK is held or subscribed to. */
    private suspend fun obtainGroupKey(group: String) {
        if (groupKeys.active(group) == null && group !in keySubscriptions.groupsSubscribed()) {
            val token = client.tokens?.accessToken
            val gms = config.gmsSubscriptionPsi
            if (token != null && gms != null) subscribeGroupKey(gms, group, token)
        }
        if (group !in client.groupDocuments) scope.launch { runCatching { client.refreshGroupDocument(group) } }
    }

    /**
     * TS 24.481 §6.3.13.2.1: the initial SIP SUBSCRIBE for [group]'s <GKTPs>: b) the Request-URI the GMS-URI, the
     * MCPTT ICSI in P-Preferred-Service (c)) and in the Contact (f)), an mcptt-info body with the access token, and the
     * resource list; Event xcap-diff (RFC 5875), as the Linux client.
     */
    private suspend fun subscribeGroupKey(gms: String, group: String, token: String) {
        val request = ua.newRequest("SUBSCRIBE", gms, NameAddr(gms))
        request.headers.add("Contact", client.contactFor(McService.MCPTT)).add("P-Preferred-Service", Icsi.MCPTT)
            .add("Event", GroupKeySubscriptions.EVENT).add("Accept", GroupKeySubscriptions.ACCEPT)
            .add("Expires", GroupKeySubscriptions.EXPIRES_SECONDS.toString())
        val (contentType, body) = Multipart.encode(listOf(
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(accessToken = token, requestUri = group, clientId = client.config.clientId).encode().toByteArray()),
            Part(ResourceLists.CONTENT_TYPE, KmsDocuments.gktpResourceList(group).toByteArray())))
        request.headers.add("Content-Type", contentType)
        val subscribe = SipRequest(request.method, request.uri, request.headers, body)
        keySubscriptions.sent(subscribe.callId, group)
        val response = runCatching { ua.send(subscribe) }.getOrNull()
        val expires = response?.headers?.get("Expires")?.let { ", $it s" } ?: ""
        event("group key subscription for $group: ${response?.status}$expires")
        if (response == null || !response.isSuccess) { keySubscriptions.ended(subscribe.callId); return }
        runCatching { Dialog.fromResponse(ua.lastSent[subscribe.callId] ?: subscribe, response) }.getOrNull()
            ?.let { keySubscriptions.accepted(it, GroupKeySubscriptions.granted(response)) }
    }

    private suspend fun refreshGroupKeys() {
        while (true) {
            val next = keySubscriptions.nextRefresh() ?: return
            delay((next - System.currentTimeMillis()).coerceAtLeast(0))
            for ((dialog, group) in keySubscriptions.due())
                withContext(NonCancellable) { refreshGroupKey(dialog, group) }
        }
    }

    /**
     * TS 24.481 §6.3.13.2.1: the re-SUBSCRIBE in [dialog], the MCPTT ICSI in the Contact. A refused or failed refresh
     * ends that subscription (RFC 6665 §4.1.2.2); a new initial SUBSCRIBE takes its place.
     */
    private suspend fun refreshGroupKey(dialog: Dialog, group: String) {
        val request = GroupKeySubscriptions.refresh(ua, dialog, group)
        request.headers.add("Contact", client.contactFor(McService.MCPTT)).add("P-Preferred-Service", Icsi.MCPTT)
        val response = runCatching { ua.send(request, dialog) }.getOrNull()
        event("group key subscription for $group refreshed: ${response?.status}")
        if (response != null && response.isSuccess) {
            keySubscriptions.accepted(dialog, GroupKeySubscriptions.granted(response))
            return
        }
        keySubscriptions.ended(dialog.callId)
        val gms = config.gmsSubscriptionPsi ?: return
        client.tokens?.accessToken?.let { subscribeGroupKey(gms, group, it) }
    }

    /**
     * End every GKTP subscription in its dialog (RFC 6665 §4.1.2.3, Expires 0): before the SIP de-REGISTER the UE
     * releases all dialogs that use the contact address (TS 24.229 §5.1.1.6.1). The renewal stops first; the final
     * NOTIFYs are still answered 200 (the dialogs stay known until then).
     */
    private suspend fun endGroupKeySubscriptions() {
        keyRefresh?.cancelAndJoin()
        keyRefresh = null
        for (dialog in keySubscriptions.takeDialogs()) {
            val group = keySubscriptions.group(dialog.callId)
            val request = GroupKeySubscriptions.unsubscribe(ua, dialog)
            request.headers.add("P-Preferred-Service", Icsi.MCPTT)
            val response = runCatching { ua.send(request, dialog) }.getOrNull()
            event("group key subscription for $group ended: ${response?.status}")
        }
    }

    /** A GKTP NOTIFY (xcap-diff): open the group's GMK, authenticated as from the GMS (TS 33.180 5.7). */
    private suspend fun keyNotify(group: String, tx: ServerTransaction) {
        val request = tx.request
        if (request.headers["Subscription-State"]?.startsWith("terminated") == true) {
            tx.respond(200); keySubscriptions.ended(request.callId); return
        }
        val security = client.config.security
        val keys = client.keysOf(McService.MCPTT)
        val gms = security?.gmsUri; val root = security?.xcapRoot
        if (keys == null || gms == null || root == null || request.contentType?.startsWith(GroupKeySubscriptions.ACCEPT) != true) { tx.respond(400); return }
        tx.respond(200)
        try {
            val key = keys.openGroupMessage(gms, group, KmsDocuments.parseGktpXcapDiff(String(request.body), group, root))
            groupKeys.add(group, key)
            event("group key for $group: GMK %08x".format(key.csbId) + (if (groupKeys.active(group)?.csbId != key.csbId) ", not active yet" else ""))
            rekeyCalls(group, key)
        } catch (e: Exception) {
            event("group key for $group refused: ${e.message}")
        }
    }

    /**
     * A new GMK of [group] received during calls keyed with it (TS 33.180 §5.7.1, §5.7.2; TS 24.380 §13.3.3 1. A), 2. A)):
     * each such call (a group call on [group], or one whose speech [group]'s GMK keys: a regroup, a constituent of a
     * temporary group, an ad hoc call's preconfigured group) holds it too, sends under it from its Activation time and
     * opens media under it at once ([CallProtection.Group.addGroupKey]), as the Linux client's group_key_notify.
     */
    internal fun rekeyCalls(group: String, key: KeyMessage) {
        for (call in _calls.value) {
            if (call.state == "released") continue
            val keys = call.media?.protection as? CallProtection.Group ?: continue
            if ((call.securityGroup ?: call.groupId) != group) continue
            try {
                if (keys.addGroupKey(key)) event("call ${call.id}: re-keyed with the GMK %08x of $group".format(key.csbId))
            } catch (e: Exception) {
                event("call ${call.id}: GMK %08x of $group not taken: ${e.message}".format(key.csbId))
            }
        }
    }

    /** The group's active GMK, waiting a little for it (sent by the GMS after start-up, TS 33.180 5.7). */
    private suspend fun awaitGroupKey(group: String): KeyMessage =
        groupKeys.active(group) ?: withTimeoutOrNull(GROUP_KEY_WAIT_MS) {
            event("waiting for the group key for $group")
            while (groupKeys.active(group) == null) delay(100)
            groupKeys.active(group)
        } ?: throw CallError("no group key for $group yet")

    internal fun event(text: String) = client.event("mcptt: $text")
    internal fun changed(call: Call) { _calls.value = _calls.value.toList(); listener?.changed(call) }

    internal fun commonHeaders(request: SipRequest, initialInvite: Boolean = false) {
        request.headers.add("Contact", if (initialInvite) client.sessionContact(McService.MCPTT) else client.contactFor(McService.MCPTT))
            .add("Allow", ALLOW)
            .add("Supported", "timer")
            .add("Accept-Contact", "*;+g.3gpp.mcptt;require;explicit")
            .add("Accept-Contact", "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCPTT)}\";require;explicit")
            .add("P-Preferred-Service", Icsi.MCPTT)
    }

    internal val protectedMedia get() = client.config.security?.protectMedia == true
    internal val protectedFloor get() = client.config.security?.protectFloor == true

    /** The packet keys of a call whose speech is in the clear: floor control under the CSK when it is protected. */
    /** TS 24.379 §4.4.2 warning 136 (format with the host). */
    private val MIKEY_FAILED = "399 %s \"136 authentication of the MIKEY-SAKE I_MESSAGE failed\""

    internal fun clearSpeech(call: Call): CallProtection? = protection(null, localInitiator = false, gmk = null, call = call)

    /** The packet keys of a call offered to this client (its [Call.keys]: the caller's PCK, or the group's GMK). */
    internal fun offeredProtection(call: Call): CallProtection? =
        protection(call.keys.first, localInitiator = false, gmk = call.keys.second, call = call)

    /** The keys of a call offered to this client ([offerKeys]): its PCK and GMK, or a 488 with its Warning. */
    internal sealed class OfferKeys {
        class Keyed(val pck: KeyMessage?, val gmk: KeyMessage?) : OfferKeys()
        class Refused(val warning: String?, val why: String) : OfferKeys()
    }

    /**
     * The end-to-end keys of a call offered by an INVITE, or by a re-INVITE in the pre-established session (TS 24.379
     * §10.1.1.2.2.2, §11.1.1.2.2.2, §17.2.2.2.2 read with the INVITE procedures they name): nothing for clear media; for
     * protected media (TS 33.180 §7.3, §7.4) the group's GMK, the GMK of an ad hoc call's preconfigured group
     * (§17.2.2.1.2 step 7), the caller's PCK authenticated as from the calling MCPTT ID (§11.1.1.2.1.2 step 4: else
     * warning 136) or, for a first-to-answer invitee, a new PCK for the caller (step 5). Sets [Call.securityGroup] and
     * [Call.answerKeyMgmt] as it goes.
     */
    internal suspend fun offerKeys(call: Call, type: CallType, info: McpttInfo, remote: RemoteMedia, firstToAnswer: Boolean): OfferKeys {
        var pck: KeyMessage? = null
        var gmk: KeyMessage? = null
        if (remote.protected) {
            val group = call.groupId
            if (type == CallType.PREARRANGED && group != null) {
                // TS 33.180 7.3.4, 7.3.5: a broadcast hierarchy call (reaching this user through <associated-group-id>)
                // is keyed with the broadcast group's own GMK, subscribed to now when not held (as the Linux client);
                // 7.3.11, 7.3.12: a call on a regroup with its preconfigured group's GMK, the regroup's own never.
                // TS 24.380 §13.3.3 2. A): a call on a constituent of a temporary group with the temporary group's GMK, once held.
                val keyGroup = callKeyGroupOf(group)
                gmk = runCatching {
                    if (keyGroup != group || (call.broadcast && info.associatedGroupId != null)) adhocGroupKey(keyGroup) else awaitGroupKey(group)
                }.getOrNull()
                if (gmk == null) return OfferKeys.Refused(null, "protected call on $group without the group key of $keyGroup")
                if (keyGroup != group) {
                    call.securityGroup = keyGroup
                    event("call ${call.id}: ${keyedWith(group, keyGroup)}".format(gmk.csbId))
                }
            } else if (type == CallType.ADHOC) {
                // §17.2.2.1.2 step 7: the GMK of the preconfigured group named in <preconfigured-group-id> (TS 33.180
                // §5.7); a protected ad hoc call without it cannot be keyed (488, as the Linux client).
                when (val keying = AdhocSecurity.keying(true, info.preconfiguredGroupId)) {
                    is AdhocSecurity.Keying.Group -> {
                        gmk = runCatching { adhocGroupKey(keying.group) }.getOrNull()
                        if (gmk == null) return OfferKeys.Refused(AdhocRules.securityWarning(ua.sentBy), "protected ad hoc call on $group: no GMK of ${keying.group}")
                        call.securityGroup = keying.group
                    }
                    is AdhocSecurity.Keying.Refused ->
                        return OfferKeys.Refused(AdhocRules.securityWarning(ua.sentBy), "protected ad hoc call on $group: ${keying.reason}")
                    AdhocSecurity.Keying.Clear -> Unit
                }
            } else if (type == CallType.PRIVATE && firstToAnswer) try {
                // §11.1.1.2.1.2 step 5: for a first-to-answer call the invitee makes the PCK, for the caller, and offers
                // it in its answer (NOTE 4: the invitee is the initiator of the I_MESSAGE).
                val keys = client.keysOf(McService.MCPTT) ?: throw CallError("no MCPTT keys")
                val made = keys.makePck(info.callingUserId ?: throw CallError("no caller"))
                pck = made.first
                call.answerKeyMgmt = made.second
            } catch (e: Exception) {
                return OfferKeys.Refused(null, "first-to-answer call from ${info.callingUserId}: no PCK: ${e.message}")
            } else if (type == CallType.PRIVATE) try {
                pck = pckAcceptor(info.callingUserId ?: throw CallError("no caller"), remote.keyMgmt ?: throw CallError("protected call without a PCK"))
            } catch (e: Exception) {
                return OfferKeys.Refused(MIKEY_FAILED.format(ua.sentBy), "call from ${info.callingUserId}: PCK refused: ${e.message}")
            } else return OfferKeys.Refused(null, "protected ${type.sessionType} call: no key for it")
        }
        return OfferKeys.Keyed(pck, gmk)
    }

    /** TS 24.379 §11.1.1.2.1.1 (200 (OK)) 2) d) ii), §11.1.1.2.2.1 (re-INVITE) 1) a) iv) D) I): the <release-reason>. */
    internal val MIKEY_RELEASE_REASON = "authentication of the MIKEY-SAKE I_MESSAGE failed"

    /**
     * TS 24.379 §11.1.1.2.1.1 (200 (OK) step 2) and §11.1.1.2.2.1 (re-INVITE step 1) a) i)-v)), as the Linux client's
     * answer_private_key: this client's protected first-to-answer [call] takes the PCK of [keyMgmt], the I_MESSAGE of
     * the invitee that answered: its sender from the initiator field (IDRi), one of the invitees, the signature
     * validated as that user's (TS 33.180 §7.2.1). The call's speech is then under it, this client (the caller)
     * the initiator of the private call for its CS-IDs (TS 33.180 annex E.1.3), as the Linux client.
     * Throws (the reason kept in [Call.answerKeyRefusal]) when there is none or it does not authenticate.
     */
    internal suspend fun answerKey(call: Call, keyMgmt: String?): KeyMessage {
        try {
            val encoded = keyMgmt ?: throw CallError("no PCK in the answer")
            val sender = runCatching { pckSender(encoded) }.getOrElse { throw CallError("unreadable I_MESSAGE") }
            if (!GroupCallRules.firstToAnswerKeySender(sender, call.invitees)) throw CallError("PCK from $sender, who was not invited")
            val key = pckAcceptor(sender, encoded)
            call.keys = key to null
            call.peer = sender
            event("call ${call.id}: first-to-answer call keyed with the PCK %08x of $sender".format(key.csbId))
            changed(call)
            return key
        } catch (e: Exception) {
            val why = "first-to-answer call: PCK refused: ${e.message}"
            call.answerKeyRefusal = why
            // §11.1.1.2.1.1 2) d) i), §11.1.1.2.2.1 1) a) iv) A)-C): an emergency private call still requested falls back.
            movePrivate(call, "emergency private call refused (§6.2.8.3.5)") { Step(PriorityTransitions.privateRefused(it)) }
            event("call ${call.id}: $why")
            throw CallError(why)
        }
    }

    /** The initiator (IDRi) an I_MESSAGE (base64) names, not yet authenticated; replaced in tests. */
    internal var pckSender: (encoded: String) -> String = { encoded ->
        org.openmcx.client.security.Mikey.envelope(java.util.Base64.getDecoder().decode(encoded)).initiator
    }

    /** A new PCK for [peer] and its I_MESSAGE (base64), TS 33.180 §7.2.1; replaced in tests. */
    internal var pckMaker: suspend (peer: String) -> Pair<KeyMessage, String> = { peer ->
        (client.keysOf(McService.MCPTT) ?: throw CallError("no MCPTT keys for a protected call")).makePck(peer)
    }

    /** Opens a caller's PCK I_MESSAGE (base64), authenticated as from the caller (TS 33.180 §7.2.1); replaced in tests. */
    internal var pckAcceptor: suspend (caller: String, encoded: String) -> KeyMessage = { caller, encoded ->
        (client.keysOf(McService.MCPTT) ?: throw CallError("no MCPTT keys")).acceptPck(caller, encoded)
    }

    /** What a Connect offering a protected call over the pre-established session is answered ([connectKeys]). */
    internal sealed class ConnectKeying {
        class Keyed(val pck: KeyMessage?, val gmk: KeyMessage?, val keyGroup: String?) : ConnectKeying()
        class Refused(val reasonCode: Int, val why: String) : ConnectKeying()
    }

    /**
     * The end-to-end keys of a call offered over the pre-established session by [connect] while media is protected
     * (TS 24.380 §9.2.2.3.2 1. or 2. a), as the Linux client's pre_session_message):
     *  - a private call: the caller's PCK in the PCK I_MESSAGE field (TS 24.380 §8.3.3.10, §9.3.2.3.3 1 c iv; TS 24.379
     *    §11.1.1.2.1.2 step 4: authenticated as from the inviting MCPTT user, TS 33.180 §7.2.1), else 'MIKEY-SAKKE
     *    authentication failed' (TS 24.380 table 8.3.3.6-1);
     *  - a group call: the GMK of the group whose key the call takes (TS 33.180 §7.3, TS 24.380 §13.3.3 1. A), 2. A):
     *    the group's own, a regroup's preconfigured group's, a temporary group's), held now; without it 'Not Accepted'.
     */
    internal suspend fun connectKeys(connect: McpcMessage): ConnectKeying {
        if (connect.sessionType == McpcSessionType.PRIVATE) {
            val message = connect.pckIMessage ?: return ConnectKeying.Refused(McpcReasonCode.MIKEY_AUTHENTICATION_FAILED, "no PCK I_MESSAGE")
            val caller = connect.invitingUser ?: return ConnectKeying.Refused(McpcReasonCode.MIKEY_AUTHENTICATION_FAILED, "no inviting user")
            return try {
                ConnectKeying.Keyed(pckAcceptor(caller, java.util.Base64.getEncoder().encodeToString(message)), null, null)
            } catch (e: Exception) {
                ConnectKeying.Refused(McpcReasonCode.MIKEY_AUTHENTICATION_FAILED, "PCK of $caller refused: ${e.message}")
            }
        }
        val group = connect.groupIdentity ?: return ConnectKeying.Refused(McpcReasonCode.NOT_ACCEPTED, "no group identity")
        val keyGroup = callKeyGroupOf(group)
        val gmk = groupKeys.active(keyGroup) ?: return ConnectKeying.Refused(McpcReasonCode.NOT_ACCEPTED, "no GMK of $keyGroup")
        return ConnectKeying.Keyed(null, gmk, keyGroup)
    }

    /**
     * The call's packet keys (MCPTT CS-IDs, TS 33.180 annex E): floor control under the CSK (9.4), a private call's
     * speech under its [pck] (7.4), a group call's under its [gmk] (7.3).
     */
    internal fun protection(pck: KeyMessage?, localInitiator: Boolean, gmk: KeyMessage?, call: Call): CallProtection? {
        val csk = client.cskOf(McService.MCPTT).takeIf { protectedFloor }
        if (protectedFloor && csk == null) throw CallError("no MCPTT CSK for protected floor control")
        return when {
            pck != null -> CallProtection.privateCall(csk, pck, localInitiator, mcvideo = false)
            // The sender of received group speech: the floor's talker, else any member of the group (its group
            // document): speech can arrive before the Floor Taken that names the talker.
            // An ad hoc call (§17.1): the initiator, the listed participants and the preconfigured group's members.
            gmk != null && call.type == CallType.ADHOC -> CallProtection.Group(csk, gmk, config.userId, mcvideo = false) {
                AdhocSecurity.senders(runCatching { call.media?.floor?.talker }.getOrNull(), call.peer.takeIf { !call.outgoing },
                    call.adhocParticipants, call.securityGroup?.let { client.groupDocuments[it]?.members } ?: emptyList(), config.userId)
            }
            // A regroup has no document of its own: the members of its preconfigured group (TS 33.180 §7.3.11, §7.3.12).
            gmk != null -> CallProtection.Group(csk, gmk, config.userId, mcvideo = false) {
                listOfNotNull(runCatching { call.media?.floor?.talker }.getOrNull()) +
                    (call.groupId?.let { client.groupDocuments[it]?.members } ?: emptyList()) +
                    (call.securityGroup?.takeIf { it != call.groupId }?.let { client.groupDocuments[it]?.members } ?: emptyList())
            }
            csk != null -> CallProtection(csk, null, null, mcvideo = false)
            else -> null
        }
    }

    private fun bindMedia(): Pair<MediaPorts, LocalMedia> {
        val flow = ua.flow ?: throw CallError("not connected")
        val address = flow.connection.localHost
        val ports = MediaPorts.bind(InetAddress.getByName(address), client.config.media.portRange)
        return ports to LocalMedia(address, ports.audioPort, ports.floorPort, McpttSdp.newFloorSsrc(), queueing = client.mcpttFloorQueue)
    }

    internal fun newMedia(call: Call, ports: MediaPorts, local: LocalMedia) = MediaSession(scope, ports, local, codecs, audio,
        client.config.media.amrWbMode) { event("call ${call.id}: $it") }.also { media ->
        media.floorEvents = object : FloorListener {
            override fun granted(mediaSsrc: Long, durationSeconds: Int?) = floor(call, "granted ssrc=%08x %ss".format(mediaSsrc, durationSeconds))
            override suspend fun stopTalking() = floor(call, "stop talking")
            override fun rendering(state: FloorState) = floor(call, "rendering $state")
            override fun taken(party: String?, mediaSsrc: Long?) = floor(call, "taken by $party")
            override fun idle() = floor(call, "idle")
            override fun denied(cause: Int?, text: String?) = floor(call, "denied cause $cause")
            override fun revoked(cause: Int?) = floor(call, "revoked cause $cause")
            override fun requestFailed() = floor(call, "request failed")
            override fun queued(position: Int?, priority: Int?) = floor(call, "queued position $position priority $priority")
            override fun queuedGrantOffered(seconds: Int) = floor(call, "queued grant offered ${seconds}s")
            override fun queuedGrantLapsed() = floor(call, "queued grant lapsed")
            override fun queueTimeout() = floor(call, "queue position request timed out")
        }
    }

    /**
     * TS 24.380 §6.2.4.3.5 1 b): the Floor Indicator of the call's Floor Request and Floor Release: emergency (a group
     * or private emergency call) or imminent peril, else normal; bit F when the call negotiated queueing.
     * Bit B for a broadcast group call (§6.2.8.2).
     */
    internal fun indicatorOf(call: Call, local: LocalMedia, remote: RemoteMedia): Int = ClientRules.floorIndicator(
        broadcast = call.broadcast, emergency = call.priority == "emergency", imminent = call.priority == "imminent",
        queueing = local.queueing && remote.queueing)

    private fun floor(call: Call, text: String) { call.floorEvents += text; event("call ${call.id} floor $text"); changed(call) }

    // Originating calls.

    /**
     * Private call (TS 24.379 §11.1.1.2.1.1); without [floorControl], a private call without floor control
     * (§11.1.2.2): offered without `m=application`, both parties then speak at once, like a telephone call.
     */
    suspend fun privateCall(target: String, commencement: Commencement = Commencement.AUTOMATIC, floorControl: Boolean = true,
                            emergency: Boolean = false, implicit: Implicit? = null, alert: Boolean = false): Call {
        if (alert && !emergency) throw CallError("only an emergency private call carries an emergency alert")
        return originate(CallType.PRIVATE, target, null, listOf(target), commencement, floorControl, if (emergency) "emergency" else "normal",
            implicit = implicit, privateAlert = alert)
    }

    /**
     * The Emergency location report of an emergency private call's alert (TS 24.379 §6.2.8.3.2 3) b), §6.2.9.1), as the
     * MCPTT EmergencyAlerts makes it for a group alert (wired by the app); null: none, and no alert is sent.
     */
    @Volatile var emergencyLocation: (() -> String?)? = null

    /**
     * A private call to a functional alias (§11.1.1.2.1.1 step 14c): the request names the alias with
     * <call-to-functional-alias-ind>; the server answers 300 with the MCPTT ID it selected, which is then called
     * with the alias as <called-functional-alias-URI>.
     */
    suspend fun privateCallToAlias(alias: String, commencement: Commencement = Commencement.AUTOMATIC, floorControl: Boolean = true): Call {
        val redirect = try {
            return originate(CallType.PRIVATE, alias, null, listOf(alias), commencement, floorControl, toAlias = true)
        } catch (e: AliasRedirect) { e }
        return originate(CallType.PRIVATE, redirect.selected, null, listOf(redirect.selected), commencement, floorControl,
            calledAlias = redirect.alias ?: alias)
    }

    /** The server's 300 to a call to a functional alias: the MCPTT ID it selected (§11.1.1.2.1.1). */
    private class AliasRedirect(val selected: String, val alias: String?) : Exception("redirected to $selected")

    /**
     * Prearranged group call (TS 24.379 §10.1.1.2.1.1); with [priority] `emergency` or `imminent`, an emergency or
     * imminent peril group call (§6.2.8.1).
     */
    suspend fun groupCall(group: String, priority: String = "normal", implicit: Implicit? = null, broadcast: Boolean = false): Call {
        val doc = regroups.configurationOf(group)
        // A chat group's calls are chat group calls (§10.1.2): joining is the same request.
        if (doc?.chat == true && !broadcast) return chatCall(group, priority, implicit)
        return originate(CallType.PREARRANGED, null, group, emptyList(), null, priority = priority, implicit = implicit, broadcast = broadcast)
    }

    /**
     * Initiate or join a chat group call (TS 24.379 §10.1.2.2.1.1): the INVITE with session type "chat" naming the group;
     * the same request joins the call once it is ongoing, and the server invites nobody. Leaving is [hangup] (BYE,
     * §10.1.2.2.3.1), and rejoining is joining again.
     */
    suspend fun chatCall(group: String, priority: String = "normal", implicit: Implicit? = null): Call =
        originate(CallType.CHAT, null, group, emptyList(), null, priority = priority, implicit = implicit)

    /**
     * A broadcast group call (TS 24.379 §10.1.1.2.1.1 with §6.2.8.2): a prearranged group call with <broadcast-ind>
     * "true"; only the initiator talks, and the server ends the call when its transmission ends.
     */
    suspend fun broadcastCall(group: String, priority: String = "normal"): Call = groupCall(group, priority, broadcast = true)

    /**
     * A first-to-answer call (TS 24.379 §11.1.1.2.1.1 steps 2, 10 a) and 15): to two or more users; the server rings
     * them all and the call continues as a private call with the first to answer, named in the 200 (OK)'s
     * <mcptt-called-party-id> (200 step 4).
     */
    suspend fun firstToAnswerCall(targets: List<String>, emergency: Boolean = false, floorControl: Boolean = true,
                                  implicit: Implicit? = null): Call {
        val list = GroupCallRules.firstToAnswerTargets(targets, config.userId)
        val profile = client.profile
        if (!GroupCallRules.mayRequestFirstToAnswer(profile != null, profile?.allows("allow-request-first-to-answer-call") == true))
            throw CallError("the user profile does not allow first-to-answer calls")
        return originate(CallType.PRIVATE, null, null, list, null, floorControl, if (emergency) "emergency" else "normal",
            implicit = implicit, firstToAnswer = true)
    }

    /** The highest floor priority to offer in group calls (TS 24.380 §14.3.3); the user's choice over the configured one. */
    @Volatile var floorPriority: Int? = null

    private fun floorPriorityOffer(group: String?): Int? = GroupCallRules.floorPriorityOffer(floorPriority ?: config.floorPriority,
        group?.let { client.groupDocuments[it]?.userPriorities?.get(config.userId) }, client.profile?.groupCallPriority)

    /**
     * The implicit floor request of one call (TS 24.380 §14.2.5) and whether its offer has "mc_granted" (§14.2.4),
     * instead of the configured `implicit_floor_request` and `offer_granted`.
     */
    data class Implicit(val request: Boolean, val granted: Boolean)

    /**
     * Ad hoc group call (TS 24.379 §17.2.2.1.1): the participants are chosen here (step 11), or the criteria the
     * server determines them by (step 12, <call-participants-criterias>); [broadcast] makes it a broadcast ad hoc group
     * call (step 9). [priority] "emergency" or "imminent": an MCPTT emergency (§6.2.8.1.21) or imminent peril
     * (§6.2.8.1.25) ad hoc group call, authorised by the user profile (§6.2.8.1.24). [alertGroup]: the call follows the
     * ad hoc group emergency alert of that ad hoc group ([alertGroupCall]).
     */
    suspend fun adhocCall(participants: List<String>, criteria: String? = null, broadcast: Boolean = false, priority: String = "normal",
                          alertGroup: String? = null): Call {
        if (alertGroup != null) return alertGroupCall(alertGroup, priority)
        if (participants.isEmpty() == (criteria == null)) throw CallError("an ad hoc call names its participants or the criteria for them")
        requireAdhocSupport()
        client.profile?.let { if (!AdhocRules.priorityAuthorised(priority, it::allows)) throw CallError("the user profile does not allow $priority ad hoc group calls") }
        return originate(CallType.ADHOC, null, null, participants, null, criteria = criteria?.let(GroupCallRules::adhocCriteria),
            broadcast = broadcast, priority = adhocPriority(priority))
    }

    /**
     * §17.2.2.1.1 for "the call setup request follows an emergency alert for an adhoc group" (as the Linux client's
     * `adhoc alert-group`): step 10 b) <mcptt-request-uri> the ad hoc group learned in the ad hoc group emergency alert
     * procedures ([group]: this user's own alert's, §12.1A.1.1 2xx, or a received alert's, §12.1A.1.3), d) iv)
     * <adhoc-grp-emg-alert-grp-ind> "true", no resource list and no criteria (steps 11, 12, NOTE 6): the server invites
     * the alert's participants (§17.4.2.2 step 12 d)), or joins the user to the ongoing session of that group (step 7B).
     * Step 15: the MCPTT emergency state the alert set (§12.1A.1.1 6), G.20 "AH-MEA 2", "AH-MEA 3") makes it an emergency
     * ad hoc group call (§6.2.8.1.21: <adhoc-emergency-ind>, Resource-Priority, "MEAGC 2", "MEAG 4"), when authorised.
     * This is the alert's emergency group call of annex G.20 (see docs/CONFORMANCE.md). Over a pre-established session
     * when one is usable (§17.2.2.2.1, as the Linux client): the REFER's resource list has the alert's ad hoc group as
     * its single entry (step 9 a)-c)), and the MCPTT-Info <adhoc-grp-emg-alert-grp-ind> "true" (9 d)).
     */
    private suspend fun alertGroupCall(group: String, priority: String): Call {
        requireAdhocSupport()
        client.profile?.let { if (!AdhocRules.priorityAuthorised(priority, it::allows)) throw CallError("the user profile does not allow $priority ad hoc group calls") }
        return originate(CallType.ADHOC, null, group, emptyList(), null, priority = adhocPriority(priority), alertGroup = true)
    }

    /**
     * §17.2.2.1.1 p1 (§17.2.5.1.1; §17.2.2.2.1 p1 over the session): without <allow-adhoc-group-call-support> "true" in
     * the service configuration 1) the user is told that ad hoc group calls are not allowed and 2) nothing is sent.
     */
    private suspend fun requireAdhocSupport() {
        if (!client.mcpttAdhocSupport()) throw CallError("ad hoc group calls are not allowed (service configuration)")
    }

    /**
     * §17.2.2.1.1 15), §17.2.2.2.1 10): an ad hoc group call originated while the MCPTT emergency state is set (G.1) is an
     * emergency ad hoc group call (§6.2.8.1.21; G.16: "If the MCPTT user initiates a call while the MCPTT emergency state
     * is still set, that call will be an MCPTT emergency adhoc group call"), when the profile authorises it (§6.2.8.1.24;
     * a profile not read, or one without <allow-emergency-adhoc-group-call>, leaves the call as asked, as the Linux client).
     */
    private fun adhocPriority(asked: String): String {
        if (asked != "normal" || !groupStore.emergencyState.value) return asked
        if (client.profile?.let { AdhocRules.priorityAuthorised("emergency", it::allows) } != true) return asked
        event("ad hoc call in the MCPTT emergency state: an emergency ad hoc group call (§17.2.2.1.1 15))")
        return "emergency"
    }

    /** The last ad hoc call left (§17.2.4), which [rejoinAdhoc] rejoins by its session identity. */
    @Volatile var lastAdhoc: Call? = null
        private set

    /**
     * Rejoin the ad hoc call left (§17.2.5.1.1): §17.2.2.1.1 with the Request-URI the MCPTT session identity; over the
     * pre-established session (§17.2.5.2.1) the REFER's Refer-To names it. A call left in the emergency state is
     * rejoined as an emergency call (§17.2.2.1.1 10), §17.2.2.2.1 10): "the MCPTT emergency state is already set",
     * §6.2.8.1.21); its preconfigured group keys it unless the 2xx names another (§17.2.2.2.1 2xx 2)).
     */
    suspend fun rejoinAdhoc(): Call {
        val left = lastAdhoc ?: throw CallError("no ad hoc call to rejoin")
        requireAdhocSupport()
        val uri = left.sessionUri ?: throw CallError("the ad hoc call's session identity is not known")
        return originate(CallType.ADHOC, null, left.groupId, emptyList(), null, requestUriOverride = uri,
            priority = adhocPriority(if (left.priority == "emergency") "emergency" else "normal"), rejoined = left)
    }

    /**
     * Modify an established ad hoc call (TS 24.379 §17.2.6.1.1): a re-INVITE with the mcptt-info as established (step 1)
     * and either a resource list of the users to [invite] and to [remove] ("method" INVITE or BYE, step 2) or the new
     * [criteria] (step 2a), with the established media (step 3). Needs <allow-to-modify-adhoc-group-call-participants-info>.
     */
    suspend fun modifyAdhoc(invite: List<String> = emptyList(), remove: List<String> = emptyList(), criteria: String? = null,
                            call: Call? = active): String {
        call ?: throw CallError("no call")
        if (call.type != CallType.ADHOC || call.state != "established") throw CallError("no established ad hoc call")
        val dialog = call.dialog ?: throw CallError("the call is not established")
        val media = call.media ?: throw CallError("no media")
        client.profile?.let { if (!it.allows("allow-to-modify-adhoc-group-call-participants-info")) throw CallError("the user profile does not allow modifying ad hoc calls") }
        val entries = try { GroupCallRules.adhocModificationEntries(invite, remove, criteria?.let(GroupCallRules::adhocCriteria)) }
            catch (e: IllegalArgumentException) { throw CallError(e.message ?: "invalid modification") }
        val newCriteria = criteria?.let(GroupCallRules::adhocCriteria)
        val info = McpttInfo(sessionType = "adhoc", callingGroupId = call.groupId, clientId = client.config.clientId,
            participantCriteria = newCriteria ?: call.criteria, functionalAlias = call.callingAlias)
        val parts = mutableListOf(Part("application/sdp", McpttSdp.offer(media.local, call.origin).toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray()))
        if (entries.isNotEmpty()) parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(entries).toByteArray())
        val request = ua.inDialog(dialog, "INVITE")
        commonHeaders(request)
        val (contentType, body) = Multipart.encode(parts)
        request.headers.add("Content-Type", contentType)
        val reinvite = SipRequest(request.method, request.uri, request.headers, body)
        val response = ua.send(reinvite, dialog)
        if (response.isSuccess) ua.ack(dialog, ua.lastSent[reinvite.callId] ?: reinvite)
        val outcome = "${response.status}" + (response.headers["Warning"]?.let { " $it" } ?: "")
        call.lastModification = outcome
        if (response.isSuccess && newCriteria != null) call.criteria = newCriteria
        event("call ${call.id}: ad hoc modification ${entries.ifEmpty { listOf("criteria $newCriteria") }}: $outcome")
        changed(call)
        if (!response.isSuccess) throw CallError("${response.status} ${response.reason}" + (response.headers["Warning"]?.let { " ($it)" } ?: ""), response.status)
        return outcome
    }

    private suspend fun originate(type: CallType, peer: String?, group: String?, targets: List<String>, commencement: Commencement?,
                                  floorControl: Boolean = true, priority: String = "normal", toAlias: Boolean = false,
                                  calledAlias: String? = null, implicit: Implicit? = null, broadcast: Boolean = false,
                                  firstToAnswer: Boolean = false, criteria: String? = null, requestUriOverride: String? = null,
                                  extra: ServiceCall? = null, ambientType: String? = null, rejoined: Call? = null,
                                  privateAlert: Boolean = false, alertGroup: Boolean = false): Call {
        if (active != null && extra?.alongside != true) throw CallError("already in a call")
        // TS 23.379 §10.14.3.3: a call request of the listened-to user ends a hidden ambient listening call; the server
        // releases it before setting up the new call.
        _calls.value.filter { it.concealed }.forEach { release(it, "call-request-initiated-by-listened-to-client") }
        val groupCall = type == CallType.PREARRANGED || type == CallType.CHAT
        // §10.1.1.2.1.1, §10.1.2.2.1.1: no call on a group whose document says <preconfigured-group-use-only>. A group
        // the client has no document of (one affiliated to later than the start-up, not in the provisioning) has it
        // read now (TS 24.481 §6.3.14), unless it is a regroup (§16.1: no document of its own).
        if (groupCall && group != null && group !in client.groupDocuments && regroups.regroupOf(group) == null)
            withTimeoutOrNull(GROUP_DOCUMENT_WAIT_MS) { runCatching { client.refreshGroupDocument(group) } }
        if (groupCall && !GroupCallRules.callsAllowed(group?.let { client.groupDocuments[it]?.preconfiguredUseOnly }))
            throw CallError("calls are not allowed on the preconfigured group $group")
        // §10.1.1.2.1.1 step 14 d), §10.1.2.2.1.1 step 13 d): the constituent group of a regroup or temporary group.
        val associated = if (groupCall && group != null) regroups.callingConstituent(group) else null
        // §10.1.1.2.1.1, §10.1.2.2.1.1 (§6.2.8.1.8) and §11.1.1.2.1.1 (§6.2.8.3.1.1): a priority call the user profile
        // does not authorise is not requested; the user is told.
        val priorityRequest = when {
            priority == "normal" -> null
            groupCall -> if (priority == "emergency") PriorityRights.Request.EMERGENCY_GROUP else PriorityRights.Request.IMMINENT_GROUP
            type == CallType.PRIVATE && priority == "emergency" && !firstToAnswer -> PriorityRights.Request.EMERGENCY_PRIVATE
            else -> null
        }
        priorityRequest?.let { request ->
            PriorityRights.refusal(client.profile, request, if (groupCall) group else peer)?.let {
                event("$priority call: not authorised by the user profile: $it")
                throw CallError("not authorised by the user profile: $it")
            }
        }
        val resource = resourcePriority(priority)
        // TS 33.180 7.4 (TS 24.379 §11.1.1.2.1.1): a protected private call's media under a new PCK for the called
        // MCPTT ID, offered in a=key-mgmt; 7.3: a protected group call's media under the group's GMK. A call to a
        // functional alias has no MCPTT ID to key the PCK for yet; an ad hoc group call's GMK is the one of the
        // preconfigured group the 2xx names (§17.2.2.1.1 2xx step 3): its offer is protected ([adhocProtected]).
        val pck = if (protectedMedia && type == CallType.PRIVATE && !toAlias && !firstToAnswer) pckMaker(peer ?: throw CallError("no one to call")) else null
        // TS 33.180 §7.3.11, §7.3.12: a call on a regroup under its preconfigured group's GMK.
        // TS 24.380 §13.3.3 2. A): on a constituent of a temporary group, under the temporary group's GMK once held.
        val keyGroup = if (protectedMedia && groupCall) callKeyGroupOf(group ?: throw CallError("no group")) else null
        val gmk = keyGroup?.let { if (it != group) adhocGroupKey(it) else awaitGroupKey(it) }
        val adhocProtected = protectedMedia && type == CallType.ADHOC
        val call = Call(ids.incrementAndGet(), type, true, peer, group).also {
            if (type == CallType.ADHOC) it.adhocParticipants = rejoined?.adhocParticipants ?: targets
            it.securityGroup = rejoined?.securityGroup ?: keyGroup?.takeIf { k -> k != group }
            it.floorControl = floorControl; it.priority = priority; it.broadcast = broadcast; it.firstToAnswer = firstToAnswer
            it.invitees = if (firstToAnswer) targets else emptyList(); it.criteria = criteria; it.associatedGroup = associated
            it.ambientType = ambientType
            it.ambientRole = when (ambientType) { "remote-init" -> "listening"; "local-init" -> "listened-to"; else -> null }
            it.service = extra?.kind
            it.silentSetup = extra?.silent == true
        }
        val protection = protection(pck?.first, localInitiator = true, gmk = gmk, call = call)
        _calls.value = _calls.value + call
        if (gmk != null && keyGroup != group)
            event("call ${call.id}: ${keyedWith(group!!, keyGroup!!)}".format(gmk.csbId))
        // TS 24.379 §10.1.1.2.2.1, §10.1.2.2.2.1, §11.1.1.2.2.1, §11.1.6.2.2.1: over the pre-established session when
        // there is one to use (not a rejoin or a protected call); §17.2.2.2.1, §17.2.5.2.1: an ad hoc call and its rejoin
        // too, protected or not (its GMK comes with the REFER's 2xx). A call alongside another (the transferred user's,
        // §11.1.8.2.2 5); the announcing call, §11.1.8.2.3 2) a)) and one that replaces a call (§11.1.1.2.2.1 8) b1))
        // go over it too when the other call does not hold it, as the Linux client.
        // An emergency private call with its alert carries the alert's location body: on demand.
        // Protected calls too, as the Linux client: a group call keyed here with its GMK; a private call's PCK in the
        // entry's SDP offer (§11.1.1.2.2.1 step 8 c) i)); a first-to-answer call's PCK in the participating function's
        // re-INVITE (§11.1.1.2.2.1, re-INVITE step 1).
        val overPre = preSession.usable && !privateAlert && if (type == CallType.ADHOC) true
            else requestUriOverride == null && !toAlias
        val (ports, bound) = if (overPre) preSession.media() else bindMedia()
        // §11.1.2.2 steps 12-13: no media-floor control section; the speech SSRC is announced instead.
        // Over the pre-established session (p2 1), 2); TS 24.380 §14.2.6) the session's control section stays, "mc_no_floor_ctrl".
        val keepControl = overPre && preSession.hasControl
        val floored = if (floorControl) bound
            else bound.copy(floorControl = keepControl, noFloorControl = keepControl, audioSsrc = McpttSdp.newFloorSsrc())
        // TS 24.380 §14.3.3: a group call offers the floor priority asked for ("mc_priority").
        val prioritised = if (groupCall && floorControl) floored.copy(floorPriority = floorPriorityOffer(group)) else floored
        // TS 24.379 §6.2.1 item 2c: an ambient listening call's speech is recvonly for the listening user, sendonly
        // for the listened-to user.
        val directed = when (call.ambientRole) { "listening" -> prioritised.copy(direction = "recvonly")
            "listened-to" -> prioritised.copy(direction = "sendonly"); else -> prioritised }
        val local = when {
            pck != null -> directed.copy(protected = true, keyMgmt = pck.second)
            gmk != null || adhocProtected && !overPre -> directed.copy(protected = true)
            // TS 33.180 §7.2.4.2: a protected first-to-answer call offers SRTP without a key; the PCK comes from the
            // invitee that answers (§11.1.1.2.1.1 200 (OK) step 2, §11.1.1.2.2.1 re-INVITE step 1).
            firstToAnswer && protectedMedia -> directed.copy(protected = true, keyMgmt = null)
            else -> directed
        }
        // TS 24.379 §6.4, TS 24.380 §14.2.5: the initial INVITE may request the floor implicitly; §14.2.4: with
        // "mc_granted" when the floor granted in the 200 (OK) is accepted (offer_granted). Only this offer carries them
        // (§14.5): the call's own media ([local]) has neither, so no re-INVITE repeats them.
        // §11.1.6.2.1.1 steps 12, 13 (§6.4): an ambient listening call's offer is always an implicit request: the
        // listened-to originator's own floor request (local-init), else a request to grant the floor to the invited user.
        val implicitRequest = floorControl && call.ambientRole != "listening" &&
            (call.ambientRole == "listened-to" || (implicit?.request ?: config.implicitFloorRequest))
        val grantedOffer = implicitRequest && call.ambientType == null && (implicit?.granted ?: config.offerGranted)
        val offered = when {
            implicitRequest -> local.copy(implicitRequest = true, granted = grantedOffer, audioSsrc = McpttSdp.newFloorSsrc())
            call.ambientRole == "listening" -> local.copy(implicitRequest = true)
            else -> local
        }
        call.implicitFloorRequest = if (implicitRequest) "offered" else null
        call.grantedOffered = grantedOffer
        val media = newMedia(call, ports, local)
        media.protection = protection
        if (overPre) { media.keepPorts = true; media.externalFloor = true; media.stunSink = preSession::audioStun }
        pck?.let { event("call ${call.id}: PCK %08x for $peer".format(it.first.csbId)) }
        call.media = media
        try {
            if (overPre) preSession.continued(protection)
            // §6.2.8.1.1 2), 5) (an emergency group call: "MEGC 2", "MEG 4" unless "MEG 2", the MCPTT emergency state set),
            // §6.2.8.1.9 1) (an imminent peril one: "MIGC 2", "MIG 4" unless "MIG 2"), as the request goes; a release before
            // the answer undoes them (§6.2.8.1.17, [release]).
            when (priority) {
                "emergency" -> moveGroupStep(call, "emergency group call requested (§6.2.8.1.1)") { PriorityTransitions.emergencyRequested(it) }
                "imminent" -> moveGroup(call, "imminent peril group call requested (§6.2.8.1.9)") { PriorityTransitions.imminentRequested(it) }
            }
            // §6.2.8.1.21 (an emergency ad hoc group call: the MCPTT emergency state set, "MEAGC 2", "MEAG 4") and
            // §6.2.8.1.25 1) (an imminent peril one: "MIAGC 2", "MIAG 4"), as the INVITE or REFER goes.
            when (priority) {
                "emergency" -> moveAdhoc(call, "emergency ad hoc group call requested (§6.2.8.1.21)") { AdhocPriorityTransitions.emergencyRequested(it) }
                "imminent" -> moveAdhoc(call, "imminent peril ad hoc group call requested (§6.2.8.1.25)") { Step(AdhocPriorityTransitions.imminentRequested(it)) }
            }
            // §6.2.8.3.2 (an emergency private call, §11.1.1.2.1.1 step 10 a)): the MCPTT emergency state set, "MEPC 2",
            // "MEPP 4" unless "MEPP 2"; 3) with the alert, authorised by §6.2.8.3.1.3 (<allow-activate-emergency-alert>)
            // and with the location to send (3) b)), "MPEA 2" and <alert-ind> "true".
            val alertLocation = if (privateAlert && type == CallType.PRIVATE && priority == "emergency") {
                if (client.profile?.allows("allow-activate-emergency-alert") == false) { event("call ${call.id}: the emergency alert is not allowed for this user"); null }
                else emergencyLocation?.invoke().also { if (it == null) event("call ${call.id}: no location for the emergency alert: not sent") }
            } else null
            if (type == CallType.PRIVATE && priority == "emergency")
                movePrivate(call, "emergency private call requested (§6.2.8.3.2)") { PriorityTransitions.privateRequested(it, alertLocation != null) }
            // §17.2.5.1.1: a rejoin goes to the MCPTT session identity; every other call to the participating function's PSI.
            val target = requestUriOverride ?: config.psi
            val request = ua.newRequest("INVITE", target, NameAddr(target))
            commonHeaders(request, initialInvite = true)
            request.headers.add("Session-Expires", config.sessionExpires.coerceAtLeast(90).toString()).add("Min-SE", "90")
                .add("Accept", InviteAccept.of(McpttInfo.CONTENT_TYPE))
            // §11.1.1.2.1.1 14A) a), 14C) a): a transferred or forwarded call repeats the answer mode of the call it
            // follows in Priv-Answer-Mode; §11.1.6.2.1.1 step 14: an ambient listening call is always Priv-Answer-Mode Auto.
            val privAnswerMode = extra?.privAnswerMode ?: "Auto".takeIf { ambientType != null }
            when {
                privAnswerMode != null -> request.headers.add("Priv-Answer-Mode", privAnswerMode)
                commencement == Commencement.AUTOMATIC -> request.headers.add("Answer-Mode", "Auto")
                commencement == Commencement.MANUAL -> request.headers.add("Answer-Mode", "Manual")
                commencement == Commencement.FORCED -> request.headers.add("Priv-Answer-Mode", "Auto")
            }
            // §11.1.1.2.1.1 14) b1): a transfer call naming the target's dialog with the requester replaces it.
            extra?.replaces?.let { request.headers.add("Replaces", it) }
            call.answerMode = privAnswerMode ?: when (commencement) { Commencement.MANUAL -> "Manual"; null -> null; else -> "Auto" }
            // §11.1.7.2.2 3) b), §10.1.5.2.2: the Resource-Priority of a remotely initiated call's <ric-app-level-priority>.
            (resource ?: extra?.resourcePriority)?.let { request.headers.add("Resource-Priority", it) }
            // §9A: the active alias this user presents: §10.1.1.2.1.1 14) e) (prearranged), §10.1.2.2.1.1 13) e) (chat),
            // §11.1.1.2.1.1 step 14c (private), §17.2.2.1.1 (ad hoc), as the reference client; over a pre-established
            // session the REFER carries it (§10.1.1.2.2.1, §10.1.2.2.2.1). Not an ambient listening call (§11.1.6.2.1.1
            // has no item for it). Then the call to an alias, and the alias called once the server selected its MCPTT ID.
            val presented = FunctionalAliasRules.presented(client.aliases.value, ambientType)
            call.callingAlias = presented
            call.calledAlias = calledAlias ?: peer.takeIf { toAlias }
            // §11.1.1.2.1.1 14B) a): a private call the user initiates has <forwarding-sequence-number> 0; 14C) a1): a
            // forwarded one the forwarded call's, incremented; a transferred or remotely initiated one none.
            // §11.1.1.2.1.1 step 15 a): a first-to-answer call's session type; 14B a) is for private calls only.
            // §11.1.6.2.1.1 steps 7, 8: an ambient listening call's session type and <ambient-listening-type>.
            val sequence = extra?.forwardingSequence ?: if (type == CallType.PRIVATE && !firstToAnswer && ambientType == null && extra == null) 0 else null
            call.forwardingSequence = sequence ?: 0
            val info = priorityInfo(McpttInfo(sessionType = when { firstToAnswer -> CallType.FIRST_TO_ANSWER; ambientType != null -> CallType.AMBIENT
                    else -> type.sessionType },
                ambientListeningType = ambientType, service = extra?.service ?: emptyMap(),
                remotelyInitiatedCallRequest = if (extra?.remoteRequest == true) true else null,
                requestUri = group, clientId = client.config.clientId, broadcast = if (broadcast) true else null,
                associatedGroupId = associated, participantCriteria = criteria,
                // §17.2.2.1.1 step 10 c) iii): end-to-end security for a protected ad hoc call (a rejoin too, §17.2.5.1.1).
                endToEndSecurity = if (type == CallType.ADHOC) AdhocSecurity.requested(adhocProtected) else null,
                // §17.2.2.1.1 step 10 d) iv): the call follows an ad hoc group emergency alert.
                adhocEmergencyAlertGroup = if (alertGroup) true else null,
                functionalAlias = presented, callToFunctionalAlias = if (toAlias) true else null, calledFunctionalAlias = calledAlias,
                forwardingSequenceNumber = sequence, forwardingLists = extra?.forwardingLists), priority)
                .let { if (alertLocation != null) it.copy(alert = true) else it }
            // §11.1.1.2.1.1 14C) d): the cache is the lists of this request (none for a call that is not forwarded).
            if (type == CallType.PRIVATE && !firstToAnswer && ambientType == null) forwardingLists = extra?.forwardingLists ?: ForwardingLists()
            if (overPre && type == CallType.ADHOC) {
                // §17.2.2.2.1 9) a)-c): a call following an ad hoc group emergency alert names the alert's ad hoc group
                // as the single entry of the REFER's resource list, not in <mcptt-request-uri> (7) d) "may" is for the
                // other calls; NOTE 5: no list of users and no criteria), as the Linux client.
                adhocOverPre(call, if (alertGroup) listOfNotNull(group) else targets, criteria != null, requestUriOverride,
                    if (alertGroup) info.copy(requestUri = null) else info, offered.takeIf { implicitRequest },
                    resource, adhocProtected, media)
                if (implicitRequest) call.implicitFloorRequest = "accepted"
                return call
            }
            if (overPre) {
                val referTargets = if (groupCall) listOfNotNull(group) else targets.ifEmpty { listOfNotNull(peer) }
                val connect = try {
                    // §11.1.8.2.2 (§11.1.7.2.2, §11.1.9.2.2 the same): the REFER's 2xx, the final success response of
                    // §11.1.1.2.2.1, is the success of a transfer, remote or forwarding request's call.
                    preSession.originate(call, referTargets, info, offered, PreSessionEntries.headers(type, privAnswerMode, commencement, extra?.replaces),
                        resource ?: extra?.resourcePriority, accepted = { extra?.outcome?.complete(true) })
                } catch (e: CallError) {
                    // §11.1.9.2.2 (§11.1.8.2.2, §11.1.7.2.2): a 480 "175"/"191" to the REFER is the follow-up's success.
                    if (call.forwardedRefusal) extra?.outcome?.complete(true)
                    // A first-to-answer call left for its invitee's PCK (§11.1.1.2.2.1 re-INVITE 1) a) iv)) says why.
                    call.answerKeyRefusal?.let { why -> throw CallError(why) }
                    // §10.1.2.2.2.1 (REFER 4xx to 6xx) -> §6.2.8.1.5: a priority group call refused.
                    if (priority != "normal") moveGroup(call, "priority group call refused (§6.2.8.1.5)") { PriorityTransitions.groupRefused(it) }
                    // §11.1.1.2.2.1 (REFER 4xx to 6xx) 1) -> §6.2.8.3.5.
                    movePrivate(call, "emergency private call refused (§6.2.8.3.5)") { Step(PriorityTransitions.privateRefused(it)) }
                    throw e
                }
                // §11.1.1.2.2.1 (re-INVITE) 1) a): a protected first-to-answer call is keyed by the re-INVITE before the
                // Connect ([answerKey]); a Connect without it leaves the call clear: it is left.
                if (firstToAnswer && protectedMedia && call.keys.first == null) {
                    if (call.state != "released") preSession.leave(call, releaseReason = MIKEY_RELEASE_REASON)
                    throw CallError(call.answerKeyRefusal ?: "first-to-answer call: no PCK from the invitee that answered")
                }
                // §6.2.8.3.4: the REFER's 2xx grants the emergency private call ("MEPC 3", "MEPP 2").
                movePrivate(call, "emergency private call granted (§6.2.8.3.4)") { Step(PriorityTransitions.privateGranted(it)) }
                extra?.outcome?.complete(true)
                if (implicitRequest && call.ambientRole == null) call.implicitFloorRequest = "accepted"
                preSession.startCall(call, connect, implicitOffered = implicitRequest, media = media)
                return call
            }
            val parts = mutableListOf(Part("application/sdp", McpttSdp.offer(offered, call.origin).toByteArray()),
                Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray()))
            if (targets.isNotEmpty()) parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(targets).toByteArray())
            alertLocation?.let { parts += Part(org.openmcx.client.location.LocationService.MCPTT.mime, it.toByteArray()) }
            val (contentType, body) = Multipart.encode(parts)
            request.headers.add("Content-Type", contentType)
            val invite = SipRequest(request.method, request.uri, request.headers, body)
            call.invite = invite
            event("call ${call.id}: ${info.sessionType}${if (broadcast) " broadcast" else ""} call to ${peer ?: group ?: targets}" +
                (criteria?.let { " by criteria $it" } ?: "") + (associated?.let { " from $it" } ?: "") +
                (if (floorControl) "" else " without floor control") + (local.floorPriority?.let { ", floor priority $it" } ?: "") +
                if (priority != "normal") " ($priority)" else "")
            val response = ua.send(invite, provisional = { r ->
                if (r.status == 180 || r.status == 183) {
                    extra?.outcome?.complete(true) // §11.1.7.2.2, §11.1.8.2.2, §11.1.9.2.2: progress is success
                    // §11.1.6.2.1.1: the listened-to originator of a local-init call sees nothing ring.
                    if (call.ambientRole != "listened-to") { call.state = "ringing"; changed(call) }
                }
            })
            val sent = ua.lastSent[invite.callId] ?: invite
            call.invite = sent
            if (toAlias && response.status == 300) {
                val redirect = Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }
                    ?.let { McpttInfo.parse(it.text) }
                val selected = redirect?.requestUri ?: throw CallError("functional alias redirect without an MCPTT ID", 300)
                event("call ${call.id}: functional alias ${redirect.calledFunctionalAlias ?: peer} is $selected")
                throw AliasRedirect(selected, redirect.calledFunctionalAlias)
            }
            if (type == CallType.PRIVATE) privateCallAnswered(response.status, response.headers["Warning"])
            // §11.1.1.2.1.1 (480 "175") 1), 2): a forwarding request is awaited.
            if (type == CallType.PRIVATE && PrivateServiceRules.forwardedBy175(response.status, response.headers["Warning"]))
                peer?.let { services.awaitForwardingRequest(it) }
            // §6.2.8.1.4 (2xx: "MEGC 3", "MEG 2"; or "MIGC 3", "MIG 2" unless warning 149) and §6.2.8.1.5 (4xx to 6xx:
            // "MEGC 1", "MEG 4" -> "MEG 1"; "MIGC 1", "MIG 1") for a priority group call.
            if (priority != "normal" && response.status >= 200) {
                if (response.isSuccess) moveGroup(call, "priority group call granted (§6.2.8.1.4)") { PriorityTransitions.groupGranted(it, response.headers["Warning"]) }
                else moveGroup(call, "priority group call refused (§6.2.8.1.5)") { PriorityTransitions.groupRefused(it) }
                // §11.1.1.2.1.1 (2xx) 3) -> §6.2.8.3.4, (4xx to 6xx) -> §6.2.8.3.5, for an emergency private call.
                if (response.isSuccess) movePrivate(call, "emergency private call granted (§6.2.8.3.4)") { Step(PriorityTransitions.privateGranted(it, response.headers["Warning"])) }
                else movePrivate(call, "emergency private call refused (§6.2.8.3.5)") { Step(PriorityTransitions.privateRefused(it, alertLocation != null)) }
                // §17.2.2.1.1 (2xx) 6) -> §6.2.8.1.22, (4xx to 6xx) 2) -> §6.2.8.1.23, for a priority ad hoc group call.
                if (response.isSuccess) moveAdhoc(call, "priority ad hoc group call granted (§6.2.8.1.22)") { Step(AdhocPriorityTransitions.granted(it)) }
                else moveAdhoc(call, "priority ad hoc group call refused (§6.2.8.1.23)") { Step(AdhocPriorityTransitions.refused(it)) }
            }
            // §6.3.3.3: a group call that went ahead without all required members (111) or was abandoned (112).
            if (type != CallType.PRIVATE && response.status >= 200) AcknowledgedCall.outcome(response.headers.values("Warning"))?.let {
                call.acknowledgement = it
                event("call ${call.id}: acknowledged group call $it (§6.3.3.3)")
            }
            if (!response.isSuccess) {
                val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
                extra?.refusal = response.status to response.headers["Warning"]
                // 480 with warning 175 or 191: the call is forwarded, the origination a success (§11.1.9.2.2).
                extra?.outcome?.complete(PrivateServiceRules.forwarded(response.status, response.headers["Warning"]))
                throw CallError("${response.status} ${response.reason}$warning", response.status)
            }
            extra?.outcome?.complete(true)
            // §11.1.6.2.1.1 (200 (OK)): the release capability of an ambient listening call (annex D.3).
            if (ambientType != null) call.mayRelease = PrivateServiceRules.ambientReleaseAllowed(response.headers.values("Feature-Caps"))
            val dialog = Dialog.fromResponse(sent, response)
            call.dialog = dialog
            ua.ack(dialog, sent)
            val parts2 = Multipart.parse(response.contentType, response.body)
            val sdp = parts2.firstOrNull { it.mediaType == "application/sdp" } ?: throw CallError("200 without SDP")
            val answered = parts2.firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { McpttInfo.parse(it.text) }
            answered?.let { answerInfo ->
                if (type == CallType.ADHOC) call.groupId = answerInfo.callingGroupId ?: call.groupId // D8: the ad hoc group identity
                // §11.1.1.2.1.1, 200 step 4: the invitee that answered a first-to-answer call.
                if (firstToAnswer) call.peer = answerInfo.calledPartyId ?: answerInfo.requestUri ?: call.peer
                else if (type == CallType.PRIVATE && answerInfo.requestUri != null) call.peer = answerInfo.requestUri
                if (answerInfo.broadcast == true) call.broadcast = true
                // §11.1.8.2.3 2) b): the target's dialog, named in the answer to a call announcing a transfer.
                if (extra?.service?.get("transfer-announced-ind") == "true") call.transferReplaces = answerInfo.service["replaces-header-value"]
                notePriority(call, answerInfo, quiet = true)
            }
            // The MCPTT session identity, for a rejoin (§17.2.5.1.1).
            call.sessionUri = response.headers["Contact"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() }
            val remote = McpttSdp.remote(sdp.text)
            // §17.2.2.1.1 2xx step 3: a protected ad hoc call's speech under the GMK of the <preconfigured-group-id>;
            // without it, or without that GMK, the call cannot be keyed and ends.
            if (adhocProtected) when (val keying = AdhocSecurity.keying(remote.protected, answered?.preconfiguredGroupId)) {
                is AdhocSecurity.Keying.Group -> {
                    call.securityGroup = keying.group
                    val key = try { adhocGroupKey(keying.group) } catch (e: CallError) { throw CallError("no GMK of the ad hoc call's preconfigured group ${keying.group}") }
                    media.protection = protection(null, localInitiator = true, gmk = key, call = call)
                    event("call ${call.id}: ad hoc call keyed with the GMK %08x of ${keying.group}".format(key.csbId))
                }
                is AdhocSecurity.Keying.Refused -> throw CallError(keying.reason)
                AdhocSecurity.Keying.Clear -> Unit
            }
            // §11.1.1.2.1.1 (200 (OK)) step 2: a protected first-to-answer call takes the PCK of the invitee that
            // answered, from the answer's a=key-mgmt (its IDRi one of the invitees, authenticated); failing that the
            // call is released, the BYE saying why (2) d)).
            if (firstToAnswer && protectedMedia) {
                val key = try { answerKey(call, remote.keyMgmt) } catch (e: CallError) {
                    val bye = ua.inDialog(dialog, "BYE")
                    val reason = McpttInfo(releaseReason = MIKEY_RELEASE_REASON).encode().toByteArray()
                    val (t, b) = McpttInfo.CONTENT_TYPE to reason
                    bye.headers.add("Content-Type", t)
                    runCatching { withTimeoutOrNull(5_000) { ua.send(SipRequest(bye.method, bye.uri, bye.headers, b), dialog) } }
                    throw e
                }
                // TS 33.180 annex E.1.3: the caller keys its streams with CS-ID 0 as the initiator of the private call
                // (the invitee initiates only the I_MESSAGE, TS 24.379 §11.1.1.2.1.2 step 5 NOTE 4), as the Linux client.
                media.protection = protection(key, localInitiator = true, gmk = null, call = call)
            }
            if (remote.floorControl != floorControl) throw CallError("floor control not negotiated as offered")
            // TS 24.380 §14.3.3: the Floor Request priority is the one negotiated.
            call.floorPriority = GroupCallRules.negotiatedFloorPriority(local.floorPriority, remote.floorPriority)
            if (remote.protected != local.protected) throw CallError("media protection not negotiated as offered")
            // TS 24.380 §14.4: the answer's "mc_implicit_request" and "mc_granted" count only when our offer had them.
            val accepted = ClientRules.answerParameterKept(remote.implicitRequest, implicitRequest)
            val grantedByAnswer = accepted && ClientRules.answerParameterKept(remote.granted, grantedOffer)
            if (implicitRequest && call.ambientRole == null) {
                call.implicitFloorRequest = when { grantedByAnswer -> "granted"; accepted -> "accepted"; else -> "not accepted" }
                event("call ${call.id}: implicit floor request ${call.implicitFloorRequest}")
            }
            // §14.3.6: the RTP SSRC of a grant in the answer is its "mc_ssrc", else the one our offer announced.
            media.start(remote, priority = call.floorPriority, implicit = accepted,
                grantedSsrc = if (grantedByAnswer) remote.grantedSsrc ?: offered.audioSsrc else null,
                indicator = { indicatorOf(call, local, remote) })
            // The microphone opens while the grant is awaited, as on a PTT press (pttPress).
            if (accepted && !grantedByAnswer) { media.requestedAt = System.currentTimeMillis(); media.prepareTalk() }
            if (grantedByAnswer) floor(call, "granted by mc_granted in the 200 (OK)")
            call.state = "established"
            call.sessionExpires = response.headers["Session-Expires"]?.substringBefore(';')?.trim()?.toIntOrNull() ?: 0
            val refresher = response.headers["Session-Expires"]?.substringAfter("refresher=", "")?.substringBefore(';')?.trim()
            if (call.sessionExpires > 0 && refresher != "uas") startRefresh(call)
            event("call ${call.id}: established${call.groupId?.let { " on $it" } ?: ""}")
            changed(call)
            // §10.1.1.2.1.1, §10.1.2.2.1.1 (2xx), §17.2.2.1.1 2xx step 5: "may subscribe to the conference event package".
            conference.auto(call)
            return call
        } catch (e: Exception) {
            extra?.outcome?.complete(false)
            release(call, e.message ?: "failed")
            throw e
        }
    }

    /**
     * TS 24.379 §17.2.2.2.1 (§17.2.5.2.1 for a [rejoin] of the MCPTT session identity it names): an ad hoc group call
     * over the pre-established session, its REFER the one of [McpttPreSession.originateAdhoc] with the SDP offer only
     * for an implicit floor request (step 14, [offered]). On the 2xx: 2) a protected call is keyed with the GMK of the
     * <preconfigured-group-id> named (else, for a rejoin, of the group that keyed the call left); without one, or
     * without its GMK, the call cannot be keyed and is left (§17.2.4.2.1), as the on-demand call ends; 3) the ad hoc
     * group identity. 1) The media plane: the Connect, then the call takes the session's media. A refused REFER ends
     * the priority call too (§6.2.8.1.23), as the on-demand one.
     */
    private suspend fun adhocOverPre(call: Call, targets: List<String>, criteria: Boolean, rejoin: String?, info: McpttInfo,
                                     offered: LocalMedia?, resourcePriority: String?, adhocProtected: Boolean, media: MediaSession) {
        val (connect, answered) = try { preSession.originateAdhoc(call, targets, criteria, rejoin, info, offered, resourcePriority) }
            catch (e: CallError) {
                // §17.2.2.2.1 (REFER 4xx to 6xx) 2) -> §6.2.8.1.23. Its 2xx leaves the request pending: the participating
                // function's re-INVITE grants it (§6.2.8.1.26, [notePreSessionPriority]).
                if ((e.status ?: 0) >= 300) moveAdhoc(call, "priority ad hoc group call refused (§6.2.8.1.23)") { Step(AdhocPriorityTransitions.refused(it)) }
                throw e
            }
        answered?.let { notePriority(call, it, quiet = true); if (it.broadcast == true) call.broadcast = true }
        if (adhocProtected) {
            val keying = AdhocSecurity.keying(true, answered?.preconfiguredGroupId ?: call.securityGroup)
            val key = (keying as? AdhocSecurity.Keying.Group)?.let { runCatching { adhocGroupKey(it.group) }.getOrNull() }
            if (keying !is AdhocSecurity.Keying.Group || key == null) {
                val why = (keying as? AdhocSecurity.Keying.Refused)?.reason ?: "no GMK of the ad hoc call's preconfigured group ${(keying as? AdhocSecurity.Keying.Group)?.group}"
                event("call ${call.id}: $why: left")
                preSession.leave(call)
                throw CallError(why)
            }
            call.securityGroup = keying.group
            media.protection = preSession.continued(protection(null, localInitiator = true, gmk = key, call = call))
            event("call ${call.id}: ad hoc call keyed with the GMK %08x of ${keying.group}".format(key.csbId))
        }
        preSession.startCall(call, connect, implicitOffered = offered != null, media = media)
    }

    /**
     * An ambient listening call (TS 24.379 §11.1.6.2.1.1): listen to [target] without them doing anything (`remote-init`,
     * needs <allow-request-remote-initiated-ambient-listening>), or let [target] listen to this phone ([local],
     * `local-init`, needs <allow-request-locally-initiated-ambient-listening>). Automatic commencement (Priv-Answer-Mode
     * Auto, step 14), one target in the resource list (step 9), the speech recvonly or sendonly; the listened-to user
     * holds the floor for the whole call.
     */
    suspend fun ambientCall(target: String, local: Boolean = false): Call {
        if (target == config.userId) throw CallError("an ambient listening call is to another user")
        val right = if (local) "allow-request-locally-initiated-ambient-listening" else "allow-request-remote-initiated-ambient-listening"
        client.profile?.let { if (!it.allows(right)) throw CallError("the user profile does not allow this ambient listening call ($right)") }
        return originate(CallType.PRIVATE, target, null, listOf(target), null, ambientType = if (local) "local-init" else "remote-init")
    }

    /**
     * §11.1.1.2.1.1 14C) d) (§11.1.1.2.2.1 8) c) ii) G) I)): the forwarding lists of the private call request last
     * sent, cached until its final response; a 480 "175"/"191" (the call forwarded) keeps them for the forwarding
     * request that follows, whose call appends to them. Empty for a call that is not a forwarded one.
     */
    @Volatile var forwardingLists: ForwardingLists = ForwardingLists()
        internal set

    /** The final response [status] of the private call request last sent: the lists stay only when it was forwarded. */
    internal fun privateCallAnswered(status: Int, warning: String?) {
        if (status >= 200 && !PrivateServiceRules.forwarded(status, warning)) forwardingLists = ForwardingLists()
    }

    /**
     * A private call placed for a private call service (call-back fulfilment, remotely initiated, transfer, forwarding),
     * with what [extra] says it carries.
     */
    internal suspend fun serviceCall(target: String, commencement: Commencement?, extra: ServiceCall): Call =
        originate(CallType.PRIVATE, target, null, listOf(target), commencement, calledAlias = extra.calledAlias, extra = extra)

    /** A prearranged group call placed for a remotely initiated group call request (§10.1.5.2.2). */
    internal suspend fun serviceGroupCall(group: String, extra: ServiceCall): Call {
        val doc = regroups.configurationOf(group)
        val type = if (doc?.chat == true) CallType.CHAT else CallType.PREARRANGED
        return originate(type, null, group, emptyList(), null, extra = extra)
    }

    /** The calls not released, hidden ones included. */
    internal val current: List<Call> get() = _calls.value.filter { it.state != "released" }

    // Terminating calls.

    override suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        // TS 24.379 §8.3.1.2, §8.4.1.2, §10.1.1.2.2.2: the requests in the pre-established session's dialog.
        if (preSession.handle(tx)) return true
        if (request.method == "NOTIFY" && request.headers["Event"]?.substringBefore(';')?.trim() == GroupKeySubscriptions.EVENT) {
            val group = keySubscriptions.group(request.callId) ?: return false
            keyNotify(group, tx)
            return true
        }
        // §10.1.3.2: the notifications of a conference event subscription.
        if (conference.handle(tx, _calls.value + history)) return true
        val call = _calls.value.firstOrNull { it.dialog?.callId == request.callId || it.invite?.callId == request.callId }
        when (request.method) {
            "INVITE" -> if (call == null) incoming(tx) else reinvite(call, tx)
            "UPDATE" -> if (call == null) tx.respond(481) else update(call, tx)
            "BYE" -> {
                if (call == null) { tx.respond(481); return true }
                tx.respond(200)
                // §11.1.1.2.1.2 (SIP BYE) 1): a first-to-answer invitee not selected; b) the user may be told why.
                val notSelected = GroupCallRules.firstToAnswerRelease(call.firstToAnswer, infoOf(request)?.releaseReason)
                event("call ${call.id}: released by the server" + (notSelected?.let { " ($it)" } ?: ""))
                // §17.2.3.1.2: an ad hoc group call released by the server (G.15, G.18: the release request received).
                if (call.type == CallType.ADHOC && call.adhocRelease == AdhocPriorityTransitions.Release.LEFT)
                    call.adhocRelease = AdhocPriorityTransitions.Release.BY_SERVER
                release(call, notSelected ?: request.headers["Reason"] ?: "released by the server")
            }
            "INFO", "MESSAGE" -> {
                // TS 24.379 §16.2.1.3, §16.2.1.4: a regroup notice.
                if (call == null && request.method == "MESSAGE" && regroups.handle(tx)) return true
                // §10.1.5.2.2, §11.1.5.2.2, §11.1.7.2.2, §11.1.8.2, §11.1.9.2: a private call service request or response.
                if (call == null && request.method == "MESSAGE" && services.handle(tx)) return true
                if (call == null) return false
                val info = infoOf(request)
                // §11.1.6.2.2.4: an INFO (g.3gpp.mcptt-info package) with a <release-reason> releasing the ambient
                // listening call over the session: 1) the listened-to user gets no indication, 2) the listening user
                // is told it is being terminated, 3) 200 (OK); 4) the Disconnect that follows ends it, with the reason.
                val reason = info?.releaseReason
                if (request.method == "INFO" && call.preEstablished && call.ambientType != null && reason != null &&
                    request.headers["Info-Package"]?.substringBefore(';')?.trim()?.let { it == "g.3gpp.mcptt-info" } != false) {
                    tx.respond(200)
                    call.terminating = reason
                    if (call.ambientRole == "listening") {
                        event("call ${call.id}: ambient listening call terminating ($reason)")
                        changed(call)
                    } else event("call ${call.id}: release reason $reason recorded")
                    return true
                }
                tx.respond(200)
                // §6.3.3.3: the required members that did not answer an acknowledged group call, and the later notices.
                if (acknowledged(call, request, info)) return true
                // §6.2.8.1.13 2) to 4): a SIP INFO in the dialog of a priority group call settles the alert and an
                // imminent peril request the group's emergency state took over.
                if (request.method == "INFO" && info != null && (info.emergency != null || info.imminentPeril != null || info.alert != null))
                    moveGroup(call, "INFO (§6.2.8.1.13)") { PriorityTransitions.groupInfo(it, info.emergency, info.imminentPeril, info.alert) }
                // §6.2.8.3.7: in a priority private call's dialog, the INFO's <alert-ind> settles a pending alert (MPEA).
                if (request.method == "INFO" && info?.alert != null)
                    movePrivate(call, "INFO (§6.2.8.3.7)") { Step(PriorityTransitions.privateInfo(it, info.alert)) }
                info?.let { notePriority(call, it) }
            }
            else -> return false
        }
        return true
    }

    /** TS 24.379 §6.3.3.3 ([AcknowledgedCall]): a SIP INFO or MESSAGE about an acknowledged group call, shown; false for another request. */
    private fun acknowledged(call: Call, request: SipRequest, info: McpttInfo?): Boolean {
        if (call.type == CallType.PRIVATE) return false
        val users = AcknowledgedCall.nonAcknowledged(request.method, request.headers["Info-Package"], info)
        if (users != null) {
            call.nonAcknowledgedUsers = users
            event("call ${call.id}: required members that did not acknowledge: ${users.joinToString()}")
        } else if (info == null && AcknowledgedCall.notice(request.method, String(request.body))) {
            call.acknowledgementNotices++
            event("call ${call.id}: ${AcknowledgedCall.NOTICE_TEXT}")
        } else return false
        changed(call)
        return true
    }

    /** The busy client's answer to an invitation of [sessionType] (BusyRefusal), with the user profile's restriction. */
    internal suspend fun refuseBusy(tx: ServerTransaction, sessionType: String?) {
        val (status, warning) = BusyRefusal.of(sessionType, client.profile?.allows("allow-failure-restriction") == true)
        tx.respond(status, extra = warning?.let { listOf("Warning" to "399 ${ua.sentBy} \"$it\"") } ?: emptyList())
    }

    private suspend fun incoming(tx: ServerTransaction) {
        val request = tx.request
        val parts = Multipart.parse(request.contentType, request.body)
        val info = parts.firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { McpttInfo.parse(it.text) }
        val sdp = parts.firstOrNull { it.mediaType == "application/sdp" }?.text
        val type = CallType.of(info?.sessionType)
        if (info == null || sdp == null || type == null) { tx.respond(400, "Bad Request"); return }
        val ambient = info.sessionType == CallType.AMBIENT
        // The server releases a hidden ambient listening call before it invites the listened-to user to another call
        // (§11.1.6.4.3): what is left of it here goes.
        if (!ambient) _calls.value.filter { it.concealed }.forEach { release(it, "released for another call") }
        // §11.1.1.2.1.2 steps 1) a), 2) and 8) c), §11.1.6.2.1.2 step 1) a), 2) a), §10.1.1.2.1.2, §17.2.2.1.2: busy on
        // another call, the reject code with its warning text, or 480 without one (BusyRefusal). A transferred user's
        // call to the target may arrive while it is in the call with the requester (two at most).
        if (current.isNotEmpty() && !(current.size == 1 && request.headers["Replaces"] != null)) { refuseBusy(tx, info.sessionType); return }
        // §17.2.2.1.2 1) c), 2): an ad hoc invitation whose MCPTT-Info does not make sense, 488 with warning 150.
        if (type == CallType.ADHOC && AdhocRules.invalid(info, config.userId)) {
            tx.respond(488, extra = listOf("Warning" to AdhocRules.invalidWarning(ua.sentBy))); return
        }
        // RFC 3891 §3 with TS 24.379 §11.1.8.2.2: a transferred user's call whose Replaces names this user's established
        // private call (an announced transfer): it takes that call's place, accepted without alerting the user.
        val replacing = request.headers["Replaces"]?.let { r ->
            current.firstOrNull { c -> c.type == CallType.PRIVATE && c.state == "established" && c.dialog?.let { PrivateServiceRules.replacesNames(r, it) } == true }
        }
        val firstToAnswer = info.sessionType == CallType.FIRST_TO_ANSWER
        val remote = try { McpttSdp.remote(sdp) } catch (e: SdpNegotiationError) { tx.respond(488); return }
        // §11.1.2.2; "mc_no_floor_ctrl" (TS 24.380 §12.1.2.2) too: the control channel without floor control.
        val floorControl = remote.floorControl && !remote.noFloorControl
        // §11.1.6.2.1.2: an ambient listening call names one calling user, no group, no emergency, imminent peril,
        // alert or broadcast (488 otherwise), and is answered automatically (Priv-Answer-Mode Auto, else 400).
        if (ambient) PrivateServiceRules.ambientRefusal(info, config.userId, request.headers["Priv-Answer-Mode"])?.let { tx.respond(it); return }
        // §11.1.2: only a private call (a first-to-answer call included, §11.1.2.1) comes without floor control.
        if (!floorControl && type != CallType.PRIVATE) {
            tx.respond(488, extra = if (type == CallType.ADHOC) listOf("Warning" to AdhocRules.invalidWarning(ua.sentBy)) else emptyList()); return
        }
        val call = Call(ids.incrementAndGet(), type, false, info.callingUserId,
            if (type == CallType.PRIVATE) null else info.callingGroupId).also {
            it.floorControl = floorControl
            it.callingAlias = info.functionalAlias
            it.calledAlias = info.calledFunctionalAlias
            it.firstToAnswer = firstToAnswer
            it.broadcast = info.broadcast == true
            // §6.3.4.1.2 step 6 b): a call on a regroup names the member's constituent group.
            it.associatedGroup = info.associatedGroupId
            // The MCPTT session identity, the controlling function's Contact (isfocus), to rejoin an ad hoc call left.
            it.sessionUri = request.headers["Contact"]?.let { c -> runCatching { NameAddr.parse(c).uri }.getOrNull() }
            if (ambient) {
                it.ambientType = info.ambientListeningType
                it.ambientRole = if (info.ambientListeningType == "remote-init") "listened-to" else "listening"
                it.mayRelease = PrivateServiceRules.ambientReleaseAllowed(request.headers.values("Feature-Caps"))
            }
            // §11.1.1.2.1.1 14A) a), 14C) a): the answer mode and forwarding count of the call, for its transfer or
            // forwarding; §11.1.9.2.1 2) d) i) E): the MCPTT ID it was addressed to.
            it.answerMode = PrivateServiceRules.answerMode(request.headers["Priv-Answer-Mode"]) ?: PrivateServiceRules.answerMode(request.headers["Answer-Mode"])
                ?: if (answerMode == "manual") "Manual" else "Auto"
            it.forwardingSequence = info.forwardingSequenceNumber ?: 0
            it.requestUri = info.requestUri
            it.service = when { info.service["call-transfer-ind"] == "true" -> "transfer"; info.service["call-forwarding-ind"] == "true" -> "forwarding"
                else -> null }
        }
        // TS 33.180 7.4 with TS 24.379 §11.1.1.2.1.2: a protected private call's offer carries the caller's PCK, which
        // must authenticate as from the calling MCPTT ID, else 488 with warning 136; a protected group call needs the
        // group's GMK (7.3).
        when (val keying = offerKeys(call, type, info, remote, firstToAnswer)) {
            is OfferKeys.Refused -> { tx.respond(488, extra = listOfNotNull(keying.warning?.let { "Warning" to it })); event(keying.why); return }
            is OfferKeys.Keyed -> call.keys = keying.pck to keying.gmk
        }
        notePriority(call, info, quiet = true)
        call.incoming = tx
        call.invite = request
        _calls.value = _calls.value + call
        event("call ${call.id}: incoming ${info.sessionType}${if (call.broadcast) " broadcast" else ""} call from ${info.callingUserId}" +
            (call.groupId?.let { " on $it" } ?: "") + (call.associatedGroup?.let { " through $it" } ?: ""))
        // Commencement mode (§11.1.1.2.1.2 steps 9-10), the header values by token (RFC 5373 §2: "Auto;require" is Auto).
        // Step 8 a): a first-to-answer call is always notified to the user, who answers it (the server's Priv-Answer-Mode
        // is Manual, NOTE 5); step 8 d) the client's time out is the manual answer timeout, then 480.
        val manual = !ambient && replacing == null && (firstToAnswer || ClientRules.manualCommencement(request.headers["Answer-Mode"], request.headers["Priv-Answer-Mode"],
            answerMode, type == CallType.PRIVATE))
        // §11.1.6.2.1.2: the listened-to user of a remotely initiated ambient listening call is not told.
        if (!call.hidden) listener?.incoming(call)
        if (manual) {
            tx.respond(180, extra = listOf("Require" to "timer", "Contact" to client.sessionContact(McService.MCPTT)))
            call.state = "ringing"
            changed(call)
            val decision = withTimeoutOrNull(config.manualAnswerTimeout * 1000L) {
                select<Boolean?> {
                    call.answered.onAwait { it }
                    tx.cancelled.onAwait { null }
                }
            }
            when (decision) {
                true -> Unit
                false -> {
                    // §11.1.9.2.1 NOTE 1: a call forwarded by the user is declined with 480 and warning 175.
                    val (status, warning) = call.declineWith ?: (480 to "110 user declined the call invitation")
                    tx.respond(status, extra = listOf("Warning" to "399 ${ua.sentBy} \"$warning\""))
                    release(call, if (call.declineWith != null) "forwarded" else "declined"); return
                }
                null -> {
                    if (!tx.finalSent) tx.respond(480)
                    release(call, if (tx.cancelled.isCompleted) "cancelled" else "not answered"); return
                }
            }
        }
        val replaces = request.headers["Replaces"]
        // §6.2.3.1.1 7a): a call announcing a transfer (<transfer-announced-ind>) has its answer name this dialog.
        val named = if (info.service["transfer-announced-ind"] == "true") request.from.tag?.let { from ->
            { localTag: String -> McpttInfo(service = mapOf("replaces-header-value" to PrivateServiceRules.replacesHeaderValue(request.callId, from, localTag))) }
        } else null
        val handedOver = accept(call, tx, remote, replaces, named)
        // RFC 3891 §3: the replaced call ends once the replacing one is accepted.
        if (replacing != null && call.state == "established") {
            event("call ${replacing.id}: replaced by call ${call.id} (RFC 3891)")
            runCatching { hangup(replacing, releaseAll = false) }
        }
        // §11.1.5.2.3: a call from the user this user asked to call back fulfils the request once this client has sent
        // its 200 (OK); a call declined or not answered leaves the request in force.
        if (call.state == "established" && type == CallType.PRIVATE && !ambient) info.callingUserId?.let { services.calledBy(it) }
        // RFC 3891 with TS 24.379 §6.3.2.2.5.3 step 1, §6.2.3.1.1 9): a call replacing the pre-established session ends
        // it once accepted (and so does a failed answer that took its media). A call that replaces this user's call over
        // the session (an announced transfer whose target named the session's dialog, §11.1.1.2.1.3 5A)) ends that call
        // only (REFER "BYE", §6.2.4.2, by [hangup] above): the session stays.
        if (replaces != null && replacing?.preEstablished != true && (call.state == "established" || handedOver)) preSession.replacedBy(replaces)
    }

    /** The 2xx to an incoming INVITE; true when the media of the pre-established session [replaces] names was taken. */
    private suspend fun accept(call: Call, tx: ServerTransaction, remote: RemoteMedia, replaces: String?,
                               named: ((localTag: String) -> McpttInfo)? = null): Boolean {
        // §6.2.3.1.1 6): an INVITE with Replaces naming the pre-established session is answered with the session's
        // parameters (its media ports and local media); §6.2.3.1.1 7) otherwise, new media.
        val handed = replaces?.let { preSession.handOver(it) }
        val (ports, bound) = handed ?: try { bindMedia() } catch (e: Exception) { tx.respond(480); release(call, "no media ports"); return false }
        // §11.1.2.3: an offer without floor control is answered without it, announcing our speech SSRC.
        // One with "mc_no_floor_ctrl" keeps its section (TS 24.380 §12.1.2.2).
        val floored = if (call.floorControl) bound
            else bound.copy(floorControl = remote.floorControl, noFloorControl = remote.noFloorControl, audioSsrc = McpttSdp.newFloorSsrc())
        // §6.2.1 item 2c: the listened-to user's speech sendonly, the listening user's recvonly.
        val local = floored.copy(protected = remote.protected, direction = when (call.ambientRole) {
            "listened-to" -> "sendonly"; "listening" -> "recvonly"; else -> "sendrecv" })
        // TS 33.180 annex E.1.3: CS-ID 0 for the streams of the initiator of the private call, the caller, also in a
        // first-to-answer call, whose invitee initiates only the I_MESSAGE (TS 24.379 §11.1.1.2.1.2 step 5 NOTE 4), as
        // the Linux client.
        val protection = try { protection(call.keys.first, localInitiator = false, gmk = call.keys.second, call = call)
                .let { if (handed != null) preSession.continued(it) else it } }
            catch (e: CallError) { ports.close(); tx.respond(480); release(call, e.message ?: "no keys"); return handed != null }
        val media = newMedia(call, ports, local)
        media.protection = protection
        call.media = media
        val offered = tx.request.headers["Session-Expires"]?.substringBefore(';')?.trim()?.toIntOrNull() ?: 90
        call.sessionExpires = offered
        val answer = McpttSdp.answer(remote, local, call.origin, keyMgmt = call.answerKeyMgmt)
        // §6.2.3.1.1 7a): with the dialog named in <replaces-header-value>, the answer is multipart (SDP and MCPTT-Info).
        val (answerType, answerBody) = named?.let { n ->
            Multipart.encode(listOf(Part("application/sdp", answer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, n(tx.localTag).encode().toByteArray())))
        } ?: ("application/sdp" to answer.toByteArray())
        val response = tx.response(200, body = answerBody, contentType = answerType, extra = listOf(
            "Contact" to client.sessionContact(McService.MCPTT), "Require" to "timer", "Supported" to "timer",
            "Session-Expires" to "$offered;refresher=uas", "Allow" to ALLOW))
        call.dialog = Dialog.fromRequest(tx.request, tx.localTag)
        // RFC 3264 §6.1: ready to receive once the answer is sent, so the media starts first; but speech (a call without
        // floor control speaks at once, §11.1.2) may go out only once the answer has been sent.
        media.start(remote.copy(floorControl = call.floorControl), indicator = { indicatorOf(call, local, remote) }, speakLater = true)
        // §6.4: the INVITE of a remotely initiated ambient listening call asks to grant the floor to this client; the
        // speech then goes out without the user (the microphone, kept by the foreground service, TS 23.379 §10.14.3.2).
        if (call.ambientRole == "listened-to") media.floor.grantExpected = true
        tx.send(response)
        media.speakWithoutFloor()
        call.state = "established"
        startRefresh(call) // we are the refresher (§6.2.3.1.1 step 5)
        event("call ${call.id}: answered" + if (handed != null) " with the replaced pre-established session's media" else "")
        changed(call)
        // §10.1.3.1: "The MCPTT client may subscribe to the conference event package at any time in a group session".
        conference.auto(call)
        return handed != null
    }

    private fun onAck(ack: SipRequest) { /* the server marks the leg active on ACK; nothing to do here */ }

    private suspend fun reinvite(call: Call, tx: ServerTransaction) {
        val media = call.media
        if (media == null) { tx.respond(491); return }
        val sdp = Multipart.parse(tx.request.contentType, tx.request.body).firstOrNull { it.mediaType == "application/sdp" }?.text
        val remote = sdp?.let { runCatching { McpttSdp.remote(it) }.getOrNull() }
        val answer = if (remote != null) McpttSdp.answer(remote, media.local, call.origin) else null
        // §11.1.1.2.1.3 5A): a re-INVITE announcing a transfer (<transfer-announced-ind> "true", §11.1.8.2.3 3) a)) has
        // the 200 (OK) name this dialog: the Call-ID, the requester's from-tag and this client's to-tag.
        val dialog = call.dialog
        val announced = infoOf(tx.request)?.service?.get("transfer-announced-ind") == "true" && dialog != null && answer != null
        val (type, body) = if (announced) Multipart.encode(listOf(Part("application/sdp", answer!!.toByteArray()),
            Part(McpttInfo.CONTENT_TYPE, McpttInfo(service = mapOf("replaces-header-value" to
                PrivateServiceRules.replacesHeaderValue(dialog!!.callId, dialog.remoteTag, dialog.localTag))).encode().toByteArray())))
            else (answer?.let { "application/sdp" } to (answer?.toByteArray() ?: ByteArray(0)))
        tx.respond(200, body = body, contentType = type, extra = sessionTimerHeaders(tx.request))
        // The server announces a changed call state (emergency, imminent peril) by re-INVITE (§6.2.8.1).
        infoOf(tx.request)?.let { notePriority(call, it); noteAlertCancelled(call, it) }
    }

    private fun infoOf(request: SipRequest) = Multipart.parse(request.contentType, request.body)
        .firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { runCatching { McpttInfo.parse(it.text) }.getOrNull() }

    // Emergency and imminent peril (§6.2.8).

    private fun priorityInfo(info: McpttInfo, priority: String) = when (priority) {
        // §6.2.8.1.21 2): an ad hoc group call's emergency is <adhoc-emergency-ind>; §6.2.8.1.25 a): its imminent
        // peril <imminentperil-ind>, as other calls'.
        // §6.2.8.1.1 step 3: another emergency call says whether it is also an alert; this one is not (the Call tab's
        // Emergency alert is separate).
        "emergency" -> if (info.sessionType == CallType.ADHOC.sessionType) info.copy(adhocEmergency = true)
            else info.copy(emergency = true, alert = false)
        "imminent" -> info.copy(imminentPeril = true)
        else -> info
    }

    // TS 24.379 §6.2.8.1.15: from the MCPTT service configuration document.
    private fun resourcePriority(priority: String): String? = client.serviceResourcePriorities["mcptt"]?.get(priority)?.takeIf { it.isNotBlank() }
        ?: if (priority != "normal") throw CallError("no Resource-Priority for $priority calls: the MCPTT service configuration document was not read") else null

    /**
     * An alert cancelled together with the emergency state in a call (another user's emergency cancellation naming the
     * alert in <originated-by>, §6.2.8.1.3 with §10.1.1.2.1.4): the server tells the joined members in the re-INVITE,
     * with <emergency-ind> and <alert-ind> "false", and sends them no separate MESSAGE (§12.1.3.2 2) d)). Naming this user,
     * the own alert is over ("MEA 1: no-alert", §10.1.1.2.1.6 3) b) ii) B) for a pre-arranged group call,
     * §10.1.2.2.1.2 3) b) ii) B) for a chat group call); naming another user, that user's alert is gone.
     */
    internal fun noteAlertCancelled(call: Call, info: McpttInfo) {
        if (info.emergency != false || info.alert != false) return
        val originator = info.originatedBy ?: return
        val group = info.callingGroupId ?: call.groupId ?: return
        event("call ${call.id}: alert of $originator on $group cancelled by ${info.callingUserId}")
        onAlertCancelledInCall?.invoke(group, originator, info.callingUserId)
    }

    /** Where an alert cancelled in a call goes (the MCPTT EmergencyAlerts): (group, the alert's originator, who cancelled it). */
    @Volatile var onAlertCancelledInCall: ((group: String, originator: String, by: String?) -> Unit)? = null

    /**
     * The emergency and imminent peril indications of a group call's INVITE, re-INVITE or INFO, for the group's state
     * (the MCPTT EmergencyAlerts' group states): (group, the user named, <emergency-ind>, <imminentperil-ind>).
     */
    @Volatile var onGroupPriority: ((group: String, user: String?, emergency: Boolean?, imminent: Boolean?) -> Unit)? = null

    /** Follow the call state in a request from the server: its emergency and imminent peril indications. */
    internal fun notePriority(call: Call, info: McpttInfo, quiet: Boolean = false) {
        // §10.1.1.2.1.2 4) c), §10.1.1.2.1.6 1) d), 4) b), §10.1.2.2.1.2 1) d), 4) b), §10.1.2.2.1.6 3) c), §6.2.8.1.13
        // 3) a) i): the indications of a pre-arranged or chat group call set the group's MEG and MIG states.
        val group = call.groupId
        if (group != null && (call.type == CallType.PREARRANGED || call.type == CallType.CHAT) && (info.emergency != null || info.imminentPeril != null)) {
            moveGroup(call, "indicated (§10.1.1.2.1.6)", info.callingUserId) {
                PriorityTransitions.callIndicated(it, info.emergency, info.imminentPeril, info.alert, info.originatedBy == config.userId)
            }
            onGroupPriority?.invoke(group, info.callingUserId, info.emergency, info.imminentPeril)
        }
        // §11.1.1.2.1.2 (the INVITE), §11.1.1.2.1.3 (a re-INVITE): <emergency-ind> "true" "MEPP 2"; "false" "MEPP 1",
        // "MEPC 3" -> "MEPC 1", with <alert-ind> "false" naming this user in <originated-by> "MPEA 1".
        if (call.type == CallType.PRIVATE && info.emergency != null) movePrivate(call, "indicated (§11.1.1.2.1.3)") {
            Step(PriorityTransitions.privateIndicated(it, info.emergency, ownAlertNamed = info.alert == false && info.originatedBy == config.userId))
        }
        // §17.2.2.1.2 4) b), c), 5) b) (§17.2.2.2.2): the indications of an ad hoc group call's INVITE or re-INVITE set its
        // MEAG and MIAG; not those of the answers to this client's own requests ([quiet] on an outgoing call), which
        // §6.2.8.1.22 and §6.2.8.1.26 settle.
        if (call.type == CallType.ADHOC && (!quiet || !call.outgoing) && (info.adhocEmergency != null || info.imminentPeril != null))
            moveAdhoc(call, "indicated (§17.2.2.1.2)") { Step(AdhocPriorityTransitions.indicated(it, info.adhocEmergency, info.imminentPeril)) }
        val next = when {
            // §17.2.2.1.2 4) b), 5) b): an ad hoc group call's emergency (MEAG) is <adhoc-emergency-ind>.
            info.adhocEmergency == true -> "emergency"
            info.adhocEmergency == false && call.type == CallType.ADHOC && call.priority == "emergency" -> "normal"
            info.emergency == true -> "emergency"
            info.imminentPeril == true -> "imminent"
            info.emergency == false || info.imminentPeril == false -> "normal"
            else -> return
        }
        if (next == call.priority) return
        call.priority = next
        event("call ${call.id}: now $next")
        if (!quiet) changed(call)
    }

    /**
     * This user's own emergency alert: whether it is outstanding on a group (G.5: a state other than "MEA 1: no-alert",
     * in the [groupStore] the app shares with the MCPTT EmergencyAlerts), and its end with the emergency cancellation of
     * a group call ([setPriority] withAlert; the store's "MEA 1" is set by the transitions, this tells the app).
     */
    @Volatile var ownAlertUp: (group: String) -> Boolean = { groupStore.of(it).mea != Mea.NO_ALERT }
    @Volatile var onOwnAlertCancelled: ((group: String) -> Unit)? = null

    /**
     * The answer to [setPriority]'s re-INVITE for a group call, on the group's annex G states: an upgrade's 2xx
     * §6.2.8.1.4, its 4xx to 6xx §6.2.8.1.5 (§10.1.1.2.1.3); the emergency cancel's §10.1.1.2.1.4 (2xx "MEG 1", "MEGC 1";
     * 4xx to 6xx "MEG 2", the alert's state as the response's <alert-ind> says or as it was [before]); the imminent
     * peril cancel's §10.1.1.2.1.5 (2xx "MIG 1", "MIGC 1"; 4xx to 6xx "MIG 2" unless <imminentperil-ind> "false").
     */
    private fun groupAnswered(call: Call, emergency: Boolean, enabled: Boolean, status: Int, warning: String?, info: McpttInfo?,
                              before: GroupPriorityStates?) {
        when {
            enabled && status in 200..299 -> moveGroup(call, "upgrade granted (§6.2.8.1.4)") { PriorityTransitions.groupGranted(it, warning) }
            enabled -> moveGroup(call, "upgrade refused (§6.2.8.1.5)") { PriorityTransitions.groupRefused(it) }
            emergency -> moveGroupStep(call, "emergency cancel answered $status (§10.1.1.2.1.4)") {
                PriorityTransitions.emergencyCancelAnswered(it, status, warning, alert = info?.alert, meaBefore = before?.mea ?: it.mea)
            }
            else -> moveGroup(call, "imminent peril cancel answered $status (§10.1.1.2.1.5)") {
                PriorityTransitions.imminentCancelAnswered(it, status, inCall = true, imminent = info?.imminentPeril)
            }
        }
    }

    /**
     * The answer to [setPriority]'s re-INVITE for a private call: the upgrade's §6.2.8.3.4 (2xx) or §6.2.8.3.5
     * (§11.1.1.2.1.5); the cancel's §11.1.1.2.1.4 (2xx "MEPP 1", "MEPC 1", "MPEA 4" -> "MPEA 1" unless warning 149; 4xx to
     * 6xx as the response's MCPTT-Info says, or without one "MEPP 2" and the alert as it was [before]).
     */
    private fun privateAnswered(call: Call, enabled: Boolean, status: Int, warning: String?, info: McpttInfo?, before: PrivatePriorityStates) {
        when {
            enabled && status in 200..299 -> movePrivate(call, "upgrade granted (§6.2.8.3.4)") { Step(PriorityTransitions.privateGranted(it, warning)) }
            enabled -> movePrivate(call, "upgrade refused (§6.2.8.3.5)") { Step(PriorityTransitions.privateRefused(it)) }
            else -> movePrivate(call, "emergency cancel answered $status (§11.1.1.2.1.4)") {
                Step(PriorityTransitions.privateCancelAnswered(it, status, warning, body = info != null, emergency = info?.emergency,
                    alert = info?.alert, mpeaBefore = before.mpea))
            }
        }
    }

    /** Move a private call's annex G states (G.10 to G.12; none for another call), the MCPTT emergency state with them. */
    internal fun movePrivate(call: Call, why: String, change: (PrivatePriorityStates) -> Step<PrivatePriorityStates>) {
        if (call.type != CallType.PRIVATE) return
        val (before, step) = synchronized(call) { call.privateStates.let { it to change(it) }.also { call.privateStates = it.second.states } }
        step.mes?.let { groupStore.applyEmergencyState(it) }
        val after = step.states
        if (before != after) event("call ${call.id}: $why: " + listOfNotNull(after.mepc.takeIf { it != before.mepc },
            after.mepp.takeIf { it != before.mepp }, after.mpea.takeIf { it != before.mpea }).joinToString(", "))
    }

    private fun infoOfResponse(response: org.openmcx.client.sip.SipResponse): McpttInfo? =
        runCatching { Multipart.parse(response.contentType, response.body) }.getOrNull()
            ?.firstOrNull { it.mediaType == McpttInfo.CONTENT_TYPE }?.let { runCatching { McpttInfo.parse(it.text) }.getOrNull() }

    /** Move an ad hoc group call's annex G states (G.15, G.16, G.18, G.19; none for another call), the MCPTT emergency state with them. */
    internal fun moveAdhoc(call: Call, why: String, change: (AdhocPriorityStates) -> Step<AdhocPriorityStates>) {
        if (call.type != CallType.ADHOC) return
        val (before, step) = synchronized(call) { call.adhocStates.let { it to change(it) }.also { call.adhocStates = it.second.states } }
        step.mes?.let { groupStore.applyEmergencyState(it) }
        val changes = AdhocPriorityStates.changes(before, step.states)
        if (changes.isNotEmpty() || step.mes != null) event("call ${call.id}: $why: $changes" + when (step.mes) {
            true -> " (MCPTT emergency state set)"; false -> " (MCPTT emergency state cleared)"; null -> "" })
    }

    /** The group of a pre-arranged or chat group call, whose annex G group states its priority moves. */
    private fun priorityGroup(call: Call): String? = call.groupId.takeIf { call.type == CallType.PREARRANGED || call.type == CallType.CHAT }

    /** Move the annex G states of [call]'s group (a pre-arranged or chat group call; none for another call) and say so. */
    internal fun moveGroup(call: Call, why: String, by: String? = null, change: (GroupPriorityStates) -> GroupPriorityStates) =
        moveGroupStep(call, why, by) { Step(change(it)) }

    internal fun moveGroupStep(call: Call, why: String, by: String? = null, change: (GroupPriorityStates) -> Step<GroupPriorityStates>) {
        val group = priorityGroup(call) ?: return
        val (before, after) = groupStore.step(group, by, change)
        if (before != after) event("call ${call.id}: $group $why: ${GroupPriorityStore.changes(before, after)}")
    }

    /**
     * §6.2.8.1.16 (§10.1.2.2.2.1, §10.1.1.2.2.1): a re-INVITE in the pre-established session during this client's group
     * call, after its REFER for a priority group call ("MEGC 2" or "MIGC 2"): no indication grants the priority asked
     * for, <imminentperil-ind> "false" with <emergency-ind> "true" puts the group in its emergency state; then the
     * indications as any re-INVITE's ([notePriority]).
     */
    internal fun notePreSessionPriority(call: Call, info: McpttInfo?) {
        // §17.2.2.2.1 (re-INVITE) 1) -> §6.2.8.1.26: this client's REFER for a priority ad hoc group call ("MEAGC 2" or "MIAGC 2").
        if (call.type == CallType.ADHOC && call.outgoing && (call.adhocStates.meagc == Meagc.REQUESTED || call.adhocStates.miagc == Miagc.REQUESTED))
            moveAdhoc(call, "priority ad hoc group call answered in the pre-established session (§6.2.8.1.26)") {
                Step(AdhocPriorityTransitions.preGranted(it, info?.adhocEmergency, info?.imminentPeril))
            }
        val group = priorityGroup(call)
        if (group != null) groupStore.of(group).takeIf { it.megc == Megc.REQUESTED || it.migc == Migc.REQUESTED }?.let {
            moveGroup(call, "priority group call granted in the pre-established session (§6.2.8.1.16)") {
                PriorityTransitions.preGranted(it, info?.emergency, info?.imminentPeril, info?.alert)
            }
        }
        info?.let { notePriority(call, it); noteAlertCancelled(call, it) }
    }

    /**
     * Raise or cancel the emergency (or imminent peril, group calls only) state of the call in progress by re-INVITE
     * in its dialog (§6.2.8.1.4, §6.2.8.1.9, §6.2.8.3): the server tells the other participants. [withAlert]: the
     * emergency cancellation of a group call cancels the user's own emergency alert on the group too (§6.2.8.1.3 third
     * case, §10.1.1.2.1.4 2), §10.1.2.2.1.3).
     */
    suspend fun setPriority(emergency: Boolean, enabled: Boolean, call: Call? = active, withAlert: Boolean = false) {
        call ?: throw CallError("no call")
        if (withAlert && (!emergency || enabled))
            throw CallError("only the emergency cancellation of a call cancels the alert with it")
        val dialog = call.dialog ?: throw CallError("the call is not established")
        val media = call.media ?: throw CallError("no media")
        if (!emergency && call.type == CallType.PRIVATE) throw CallError("imminent peril is for group calls")
        // TS 24.379 §17.2 has no upgrade or cancel re-INVITE for an ad hoc group call: its priority is the one it is
        // originated with (§6.2.8.1.21, §6.2.8.1.25), its emergency ends with its release (G.15 "MEAG 3", [hangup]).
        if (call.type == CallType.ADHOC) throw CallError("an ad hoc group call's priority is set when it is originated; release it to end it")
        // §10.1.1.2.1.3 1), 2), §10.1.2.2.1.4 1), 2) (§6.2.8.1.8), §10.1.2.2.1.5 1), §10.1.1.2.1.5 1) (§6.2.8.1.10),
        // §11.1.1.2.1.5, §11.1.1.2.1.4 (§6.2.8.3.1.1, §6.2.8.3.1.2): an unauthorised request is not sent; the user is told.
        PriorityRights.ofChange(call.type == CallType.PRIVATE, emergency, enabled)?.let { request ->
            PriorityRights.refusal(client.profile, request, if (call.type == CallType.PRIVATE) call.peer else call.groupId)?.let {
                event("call ${call.id}: not authorised by the user profile: $it")
                throw CallError("not authorised by the user profile: $it")
            }
        }
        val wanted = if (!enabled) "normal" else if (emergency) "emergency" else "imminent"
        val resource = resourcePriority(wanted)
        var info = if (call.type == CallType.PRIVATE) McpttInfo(sessionType = "private", callingUserId = config.userId, clientId = client.config.clientId)
        else McpttInfo(sessionType = call.type.sessionType, requestUri = call.groupId, clientId = client.config.clientId)
        // §6.2.8.1.3: with no alert of the user's up ("MEA 1") the first case applies, the emergency alone; an alert
        // cancellation the profile does not authorise (§6.2.8.1.6, 2), 3)) is not added: the user is told, the
        // emergency is cancelled.
        val group = call.groupId
        // §6.2.8.3.6: a private call's own alert (MPEA) the same, its first case with "MPEA 1".
        var cancelAlert = withAlert && if (call.type == CallType.PRIVATE) call.privateStates.mpea != Mpea.NO_ALERT else group != null && ownAlertUp(group)
        if (withAlert && !cancelAlert) event("call ${call.id}: no own alert ${if (group != null) "on $group " else ""}to cancel (MEA 1)")
        if (cancelAlert && client.profile?.allows("allow-cancel-emergency-alert") == false) {
            cancelAlert = false
            event("call ${call.id}: cancelling the emergency alert is not allowed for this user; the emergency alone is cancelled")
        }
        info = when {
            emergency && enabled -> info.copy(emergency = true, alert = false)
            // Third case 2) a): <alert-ind> "false" with <emergency-ind> "false".
            emergency && cancelAlert -> info.copy(emergency = false, alert = false)
            emergency -> info.copy(emergency = false)
            enabled -> info.copy(imminentPeril = true)
            else -> info.copy(imminentPeril = false)
        }
        val parts = mutableListOf(Part("application/sdp", McpttSdp.offer(media.local, call.origin).toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray()))
        if (call.type == CallType.PRIVATE) parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(listOfNotNull(call.peer)).toByteArray())
        val (contentType, body) = Multipart.encode(parts)
        // The group's annex G states as the request goes: §6.2.8.1.1 (emergency upgrade, §10.1.1.2.1.3 3)), §6.2.8.1.9
        // (imminent peril upgrade, 4)), §6.2.8.1.3 / §6.2.8.1.14 ("MEG 3", the emergency cancel, §10.1.1.2.1.4 2), 3)),
        // §6.2.8.1.11 ("MIG 3", the imminent peril cancel, §10.1.1.2.1.5 2)); the states before, for a refusal.
        val groupBefore = group?.let { groupStore.of(it) }
        when {
            emergency && enabled -> moveGroupStep(call, "emergency upgrade requested (§6.2.8.1.1)") { PriorityTransitions.emergencyRequested(it) }
            emergency -> moveGroupStep(call, "emergency cancel requested (§6.2.8.1.3)") { PriorityTransitions.emergencyCancelRequested(it, cancelAlert) }
            enabled -> moveGroup(call, "imminent peril upgrade requested (§6.2.8.1.9)") { PriorityTransitions.imminentRequested(it) }
            else -> moveGroup(call, "imminent peril cancel requested (§6.2.8.1.11)") { PriorityTransitions.imminentCancelRequested(it) }
        }
        // §11.1.1.2.1.5 1) -> §6.2.8.3.2 (the upgrade), §11.1.1.2.1.4 2), 3) -> §6.2.8.3.6 / §6.2.8.3.8 (the cancel).
        val privateBefore = call.privateStates
        if (enabled) movePrivate(call, "emergency upgrade requested (§6.2.8.3.2)") { PriorityTransitions.privateRequested(it) }
        else movePrivate(call, "emergency cancel requested (§6.2.8.3.6)") { PriorityTransitions.privateCancelRequested(it, cancelAlert) }
        var response: org.openmcx.client.sip.SipResponse
        var attempt = 0
        while (true) {
            val request = ua.inDialog(dialog, "INVITE")
            commonHeaders(request)
            resource?.let { request.headers.add("Resource-Priority", it) }
            request.headers.add("Content-Type", contentType)
            val reinvite = SipRequest(request.method, request.uri, request.headers, body)
            response = try { ua.send(reinvite, dialog) } catch (e: Exception) {
                groupAnswered(call, emergency, enabled, 408, null, null, groupBefore)
                privateAnswered(call, enabled, 408, null, null, privateBefore)
                throw e
            }
            if (response.isSuccess) ua.ack(dialog, ua.lastSent[reinvite.callId] ?: reinvite)
            // RFC 3261 §14.1: 491 (Request Pending), the server's own re-INVITE crossing this one (over a pre-established
            // session, its priority re-INVITE of TS 24.379 §6.3.2.1.8.5): again after 2.1 to 4 s.
            if (response.status != 491 || attempt++ >= 2) break
            kotlinx.coroutines.delay(2100L + java.util.concurrent.ThreadLocalRandom.current().nextLong(1900L))
        }
        groupAnswered(call, emergency, enabled, response.status, response.headers["Warning"], infoOfResponse(response), groupBefore)
        privateAnswered(call, enabled, response.status, response.headers["Warning"], infoOfResponse(response), privateBefore)
        if (!response.isSuccess) {
            val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
            throw CallError("${response.status} ${response.reason}$warning", response.status)
        }
        call.priority = wanted
        event("call ${call.id}: $wanted")
        // §10.1.1.2.1.4 (2xx) 4): the alert cancelled with the emergency, "MEA 1: no-alert", unless warning 149 says the
        // server's INFO settles it (§6.2.8.1.13 4)); a refusal (4xx to 6xx 2), 3)) leaves it up.
        if (cancelAlert && group != null && response.headers["Warning"]?.contains("\"149 ") != true) onOwnAlertCancelled?.invoke(group)
        changed(call)
    }

    /**
     * RFC 5359 §2.1 (TS 24.379 §11.1.8.2.3 1)): put the private [call] on hold (a re-INVITE offering "sendonly") or take
     * it off hold ("sendrecv"), with the MCPTT-Info of the call. A call over the pre-established session is held in the
     * session's dialog (its [Call.dialog]), as the Linux client; the participating function passes it on to the call.
     */
    internal suspend fun hold(call: Call, held: Boolean) {
        privateReinvite(call, if (held) "sendonly" else "sendrecv", emptyMap(), if (held) "hold" else "resume")
        call.held = held
        event("call ${call.id}: ${if (held) "on hold" else "resumed"}${if (call.preEstablished) " (in the pre-established session's dialog)" else ""}")
        changed(call)
    }

    /**
     * TS 24.379 §11.1.8.2.3 3) a), b): the re-INVITE to the target of an announced transfer with whom this user already
     * has [call]: <transfer-announced-ind> "true" and an SDP offer with the media as currently established (the call's
     * own direction, "sendonly" while this user holds it); in the session's dialog for a call over the pre-established
     * session. Returned: c) the <replaces-header-value> of its 200 (OK), null without one (d)); a refusal is a CallError.
     */
    internal suspend fun announceInCall(call: Call): String? {
        val answer = privateReinvite(call, if (call.held) "sendonly" else "sendrecv", mapOf("transfer-announced-ind" to "true"), "announcing re-INVITE")
        val replaces = answer?.service?.get("replaces-header-value")
        event("call ${call.id}: announcing re-INVITE answered${replaces?.let { " ($it)" } ?: " without <replaces-header-value>"}")
        return replaces
    }

    /**
     * A re-INVITE in the private [call]'s dialog offering its media with [direction] and the MCPTT-Info [service]
     * elements; the 2xx's MCPTT-Info. RFC 3261 §14.1: a 491 (the other side's offer crossed it, such as the
     * participating function's re-INVITE in the pre-established session right after the call's answer) is retried
     * after 2.1 to 4 s when this client owns the dialog's Call-ID (it sent the session's or the call's INVITE), else
     * after 0 to 2 s; twice at most.
     */
    private suspend fun privateReinvite(call: Call, direction: String, service: Map<String, String>, what: String): McpttInfo? {
        for (attempt in 0..2) {
            val dialog = call.dialog ?: throw CallError("the call is not established")
            val media = call.media ?: throw CallError("no media")
            val offer = McpttSdp.offer(media.local.copy(direction = direction), call.origin)
            val info = McpttInfo(sessionType = "private", clientId = client.config.clientId, service = service)
            val (contentType, body) = Multipart.encode(listOf(Part("application/sdp", offer.toByteArray()), Part(McpttInfo.CONTENT_TYPE, info.encode().toByteArray())))
            val request = ua.inDialog(dialog, "INVITE")
            commonHeaders(request)
            request.headers.add("Content-Type", contentType)
            val reinvite = SipRequest(request.method, request.uri, request.headers, body)
            val response = ua.send(reinvite, dialog)
            if (response.isSuccess) {
                ua.ack(dialog, ua.lastSent[reinvite.callId] ?: reinvite)
                return infoOfResponse(response)
            }
            if (response.status == 491 && attempt < 2) {
                val owner = call.preEstablished || call.outgoing
                val wait = if (owner) 2_100L + (0..1_900).random() else (0..2_000).random().toLong()
                event("call ${call.id}: $what: 491, again in $wait ms (RFC 3261 §14.1)")
                delay(wait)
                continue
            }
            throw CallError("$what: ${response.status} ${response.reason}" + (response.headers["Warning"]?.let { " ($it)" } ?: ""), response.status)
        }
        throw CallError("$what: 491 Request Pending", 491)
    }

    private suspend fun update(call: Call, tx: ServerTransaction) = tx.respond(200, extra = sessionTimerHeaders(tx.request))

    private fun sessionTimerHeaders(request: SipRequest): List<Pair<String, String>> {
        val se = request.headers["Session-Expires"] ?: return listOf("Contact" to client.contactFor(McService.MCPTT))
        return listOf("Contact" to client.contactFor(McService.MCPTT), "Require" to "timer", "Supported" to "timer", "Session-Expires" to se)
    }

    /** Refresh the session with UPDATE at half the interval (RFC 4028 §10; re-INVITE is refused, contract D9). */
    private fun startRefresh(call: Call) {
        if (call.sessionExpires <= 0) return
        call.refresher?.cancel()
        call.refresher = scope.launch {
            while (call.state == "established") {
                delay(call.sessionExpires * 500L)
                val dialog = call.dialog ?: return@launch
                if (call.state != "established") return@launch
                val update = ua.inDialog(dialog, "UPDATE")
                update.headers.add("Contact", client.contactFor(McService.MCPTT)).add("Supported", "timer")
                    .add("Session-Expires", "${call.sessionExpires};refresher=uac")
                val response = runCatching { ua.send(update, dialog) }.getOrNull()
                event("call ${call.id}: session refresh ${response?.status}")
                if (response == null || response.status == 481 || response.status == 408) { release(call, "session refresh failed"); return@launch }
                response.headers["Session-Expires"]?.substringBefore(';')?.trim()?.toIntOrNull()?.let { call.sessionExpires = it }
            }
        }
    }

    // User actions.

    fun answer(): Boolean = _calls.value.firstOrNull { it.state == "ringing" && !it.outgoing }?.answered?.complete(true) ?: false
    fun reject(): Boolean = _calls.value.firstOrNull { it.state == "ringing" && !it.outgoing }?.answered?.complete(false) ?: false

    /**
     * Leave or release the call (§6.2.4.1, §10.1.2.2.3.1 for a chat call, §17.2.3.1.1). The originator of an ad hoc
     * call releases it for all ([releaseAll], the BYE's Reason "User requested release"), or only leaves it (§17.2.4.1.1,
     * a BYE without it); a left ad hoc call can be rejoined ([rejoinAdhoc]).
     */
    suspend fun hangup(call: Call? = active, releaseAll: Boolean = true) {
        call ?: throw CallError("no call")
        // §11.1.6.2.1.3 step 1: an ambient listening call is released only with the release capability (annex D.3).
        if (call.ambientType != null && !call.mayRelease && call.dialog != null) throw CallError("this ambient listening call may not be released here")
        if (call.preEstablished) {
            // TS 24.379 §6.2.4.2: a call over the pre-established session is left by REFER "BYE"; the session stays.
            if (!call.outgoing && call.state == "ringing") { call.answered.complete(false); return }
            call.media?.releaseCall() // TS 24.380 §6.2.4.7.2
            // §17.2.4.2.1: an ad hoc call left can be rejoined (§17.2.5.2.1); §17.2.3.2.1: its originator releases it for all.
            if (call.type == CallType.ADHOC) lastAdhoc = call
            adhocReleaseForAll(call, releaseAll)
            preSession.leave(call, releaseAll = call.type == CallType.ADHOC && call.outgoing && releaseAll)
            return
        }
        val dialog = call.dialog
        if (call.type == CallType.ADHOC && dialog != null) lastAdhoc = call
        if (dialog != null) adhocReleaseForAll(call, releaseAll)
        when {
            dialog != null -> {
                call.media?.releaseCall() // TS 24.380 §6.2.4.7.2
                val bye = ua.inDialog(dialog, "BYE")
                if (call.type == CallType.ADHOC && call.outgoing && releaseAll) bye.headers.add("Reason", "SIP;cause=200;text=\"User requested release\"")
                runCatching { withTimeoutOrNull(5_000) { ua.send(bye, dialog) } }
                release(call, "released")
            }
            call.outgoing && call.invite != null -> { ua.cancel(call.invite!!); release(call, "cancelled") }
            call.incoming != null -> { call.answered.complete(false) }
            else -> release(call, "released")
        }
    }

    /**
     * The originator's release of its ad hoc group call for all (§17.2.3.1.1, §17.2.3.2.1): G.15 "MEAG 3: cancel-pending"
     * ("Emergency adhoc group call release request sent by authorized user"), G.18 "MIAG 3", as the request goes; the
     * call's end is then "release response (success) in response to initiator's request" ([release], §6.2.8.1.27).
     */
    private fun adhocReleaseForAll(call: Call, releaseAll: Boolean) {
        if (call.type != CallType.ADHOC || !call.outgoing || !releaseAll) return
        moveAdhoc(call, "release for all requested (G.15, G.18)") { Step(AdhocPriorityTransitions.releaseRequested(it)) }
        call.adhocRelease = AdhocPriorityTransitions.Release.BY_INITIATOR
    }

    /** A call without floor control: stop or start sending the microphone. */
    fun setMuted(muted: Boolean, call: Call? = active) {
        val media = call?.media?.takeIf { it.isStarted && it.duplex } ?: return
        media.muted = muted
        event("call ${call.id}: ${if (muted) "muted" else "unmuted"}")
        changed(call)
    }

    /**
     * Push to talk: request the floor. [hold]: the user keeps PTT pressed, so a queued grant is accepted at once
     * (TS 24.380 §6.2.4.9.12); without it a queued grant waits for [confirmFloor] within T132.
     * [preempt]: with pre-emptive floor priority (§6.2.4.4.11 7.). False when no Floor Request was sent: the user
     * already has the permission, or a request is pending or queued (TS 24.380 §6.2.4.3.4: only 'U: has no permission').
     */
    suspend fun pttPress(call: Call? = active, hold: Boolean = true, preempt: Boolean = false): Boolean {
        val media = call?.media ?: throw CallError("no call")
        if (media.isStarted && media.duplex) return true // no floor: the microphone is already sent
        media.requestedAt = System.currentTimeMillis()
        media.prepareTalk()
        media.floor.autoConfirm = hold
        // The state is read under the floor participant's lock: a Connect or grant being handled settles it first.
        return media.floor.request(preempt).also { sent ->
            if (!sent) event("call ${call.id}: no Floor Request: the floor is ${media.floor.state.value}")
        }
    }

    /** Accept a queued grant (TS 24.380 §6.2.4.9.12); false when none awaits acceptance. */
    suspend fun confirmFloor(call: Call? = active): Boolean = call?.media?.takeIf { it.isStarted }?.floor?.confirm() ?: false

    /** Ask for the queue position of our queued floor request (TS 24.380 §6.2.4.9.9); false when not queued. */
    suspend fun requestQueuePosition(call: Call? = active): Boolean =
        call?.media?.takeIf { it.isStarted }?.floor?.requestQueuePosition() ?: false

    suspend fun pttRelease(call: Call? = active) {
        if (call?.media?.let { it.isStarted && it.duplex } == true) return
        call?.media?.cancelPrepared()
        call?.media?.floor?.release()
    }

    internal suspend fun release(call: Call, reason: String) = lock.withLock {
        if (call.state == "released") return@withLock
        call.state = "released"
        call.releaseReason = reason
        // §6.2.8.1.17 (§10.1.1.2.3.1 to .3, §10.1.2.2.3.x): a priority group call released, established or not.
        moveGroup(call, "released (§6.2.8.1.17)") { PriorityTransitions.groupReleased(it) }
        // §6.2.8.1.18 (§11.1.3.1.1, §11.1.3.1.2): an emergency private call released, established or not.
        movePrivate(call, "released (§6.2.8.1.18)") { Step(PriorityTransitions.privateReleased(it)) }
        // §6.2.8.1.27 (§17.2.3, §17.2.4: released or left, by either side), with G.15 and G.18 for the ad hoc group's release.
        moveAdhoc(call, "released (§6.2.8.1.27)") { AdhocPriorityTransitions.released(it, call.adhocRelease) }
        call.refresher?.cancel()
        runCatching { call.media?.stop() }
        conference.released(call)
        _calls.value = _calls.value - call
        history += call
        while (history.size > 20) history.removeAt(0)
        event("call ${call.id}: $reason")
        listener?.changed(call)
        if (call.preEstablished) preSession.free(call) else preSession.afterCall()
    }

    /** [ServiceHandler.cskChanged]: the floor control of the MCPTT calls in progress re-keyed to the new CSK. */
    override fun cskChanged(service: McService, csk: KeyMessage) {
        if (service != McService.MCPTT) return
        for (call in _calls.value) {
            if (call.state == "released") continue
            val protection = call.media?.protection ?: continue
            try {
                if (protection.rekeyControl(csk)) event("call ${call.id}: floor control re-keyed to the CSK %08x".format(csk.csbId))
            } catch (e: Exception) {
                event("call ${call.id}: floor control not re-keyed: ${e.message}")
            }
        }
        preSession.cskChanged(csk)
    }

    override suspend fun flowLost() {
        preSession.flowLost()
        _calls.value.forEach { release(it, "connection lost") }
    }

    /** The user logs off: every call is left (BYE, or CANCEL while calling), as by hang-up. */
    override suspend fun logOff() {
        _calls.value.forEach { call -> runCatching { hangup(call) }.onFailure { release(call, "logged off") } }
        preSession.logOff()
        endGroupKeySubscriptions()
    }

    companion object {
        /** How long a protected group call waits for the group's GMK before giving up (as MCVideo). */
        const val GROUP_KEY_WAIT_MS = 10_000L
        /** How long a group call waits for the document of a group it has none of (<preconfigured-group-use-only>). */
        const val GROUP_DOCUMENT_WAIT_MS = 3_000L
        const val ALLOW = "INVITE, ACK, CANCEL, BYE, UPDATE, INFO, MESSAGE, NOTIFY, OPTIONS"
    }
}

/**
 * TS 24.379 §17.2.2.1.2 (and §17.2.2.2.2 over the pre-established session): the ad hoc group call invitations this
 * client refuses, each with a reject code and a clause 4.4.2 warning text (step 2)), as the Linux client.
 */
internal object AdhocRules {
    /**
     * Step 1) c): an invitation naming no ad hoc group (<mcptt-calling-group-id>), naming this user as the caller, or
     * carrying an indication an ad hoc group call does not have (<emergency-ind>, <alert-ind> "true", <imminentperil-ind>
     * "false"). The caller's MCPTT ID is only displayed (5) b) "may"): its absence is no reason.
     */
    fun invalid(info: McpttInfo, self: String): Boolean =
        info.callingGroupId.isNullOrEmpty() || info.callingUserId == self ||
            info.emergency == true || info.alert == true || info.imminentPeril == false

    fun invalidWarning(host: String) = "399 $host \"150 invalid combinations of data received in MIME body\""
    fun busy(host: String) = "399 $host \"103 maximum simultaneous MCPTT group calls reached\""
    fun securityWarning(host: String) = "399 $host \"100 function not allowed due to no security information for the preconfigured group\""

    /**
     * §6.2.8.1.24: an emergency ad hoc group call needs <allow-emergency-adhoc-group-call> "true", an imminent peril
     * one <allow-imminent-peril-adhoc-group-call> "true" in the user profile's <ruleset>; any other is not a priority call.
     */
    fun priorityAuthorised(priority: String, allows: (String) -> Boolean): Boolean = when (priority) {
        "emergency" -> allows("allow-emergency-adhoc-group-call")
        "imminent" -> allows("allow-imminent-peril-adhoc-group-call")
        else -> true
    }
}
