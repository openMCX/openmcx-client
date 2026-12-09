//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.map
import org.openmcx.client.security.GroupKeys
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.KmsDocuments
import kotlinx.coroutines.launch
import kotlinx.coroutines.selects.select
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.body.McService
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.body.descendants
import org.openmcx.client.body.text
import org.openmcx.client.client.Icsi
import org.openmcx.client.client.McxClient
import org.openmcx.client.client.ServiceHandler
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.Commencement
import org.openmcx.client.mcptt.SdpNegotiationError
import org.openmcx.client.media.AudioDevices
import org.openmcx.client.media.SpeechCodecFactory
import org.openmcx.client.media.VideoDevices
import org.openmcx.client.mcptt.AdhocPriorityStates
import org.openmcx.client.mcptt.AdhocPriorityTransitions
import org.openmcx.client.mcptt.GroupCallRules
import org.openmcx.client.mcptt.GroupPriorityStates
import org.openmcx.client.mcptt.GroupPriorityStore
import org.openmcx.client.mcptt.Mea
import org.openmcx.client.mcptt.Meg
import org.openmcx.client.mcptt.Megc
import org.openmcx.client.mcptt.Mepc
import org.openmcx.client.mcptt.Mig
import org.openmcx.client.mcptt.Mpea
import org.openmcx.client.mcptt.PriorityTransitions
import org.openmcx.client.mcptt.PrivatePriorityStates
import org.openmcx.client.mcptt.Step
import org.openmcx.client.media.VideoFormat
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.InviteAccept
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.ServerTransaction
import org.openmcx.client.sip.SipRequest
import java.net.InetAddress
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

/** One MCVideo call (private or group) and its media. */
class VideoCall internal constructor(
    val id: Int,
    val outgoing: Boolean,
    /** The other party's MCVideo ID (private), or who called the group. */
    @Volatile var peer: String?,
    val transmissionControl: Boolean,
    /** The group of a group call (an ad hoc call's once the server names it); null for a private call. */
    @Volatile var groupId: String? = null,
    /** `private`, `prearranged`, `chat` or `adhoc` (the session-type). */
    val sessionType: String = "private",
) {
    val isGroup get() = groupId != null || sessionType == McvideoService.ADHOC
    val isAdhoc get() = sessionType == McvideoService.ADHOC
    /** An ad hoc call (§22.2.2.1.1): the MCVideo IDs to call (step 11) or the participant criteria (step 12). */
    internal var adhocTargets: List<String> = emptyList()
    @Volatile var adhocCriteria: String? = null
    /**
     * An end-to-end protected ad hoc group call (§22.2.2.1.1 2xx step 3, §22.2.2.1.2 step 8): the preconfigured group
     * named in <preconfigured-group-id>, whose GMK keys its media (TS 33.180 §5.7, §7.3); null in the clear.
     */
    @Volatile var securityGroup: String? = null
    /** A re-join (§22.2.5.1.1, §9.2.1.2.4.1): the session identity the INVITE goes to. */
    internal var rejoinUri: String? = null
    /** A call with the MCVideo server itself: a push to it or a pull of a recording from it. */
    val withServer get() = sessionType == McvideoService.PUSH_TO_SERVER || sessionType == McvideoService.PULL_FROM_SERVER
    /** An ambient viewing call (§15): `remote-init` or `local-init`; null for any other call. */
    @Volatile var ambientType: String? = null
    /** Our part in an ambient viewing call: `viewing` or `viewed-to`. */
    @Volatile var ambientRole: String? = null
    /** Whether we may release the call: an ambient viewing call only with the release capability (§15.2.1.3, annex D.3). */
    @Volatile var mayRelease: Boolean = true
    /** The Alert-Info "<file:///dev/null>" of an ambient viewing call's INVITE (§15.2.1.2 step 8): no indication of its progress. */
    @Volatile internal var nullAlert: Boolean = false
    /**
     * An ambient viewing call not shown: the viewed-to user is given no indication of its establishment or its release
     * (§15.2.1.1 200 (OK) 3), §15.2.1.2 steps 8, 9 and NOTE 4, §15.2.1.3 and §15.2.1.4 2)), even of one that user asked for.
     */
    val hidden get() = ambientType != null && (ambientRole == "viewed-to" || nullAlert)
    /** A hidden call the user knows nothing of: the viewed-to user's of a remotely initiated ambient viewing call. */
    val concealed get() = ambientType == "remote-init" && ambientRole == "viewed-to"
    /** The KMS the PCK is keyed to (TS 24.281 §6.2.8.3.9) and where it came from: user-profile, initial-configuration, kms-redirect. */
    @Volatile var kmsUri: String? = null
    @Volatile var kmsSource: String? = null
    /** The KMS a redirected call is keyed to (TS 33.180 §5.2.8.2.5), and the KMS Redirect Response received. */
    internal var targetKms: String? = null
    @Volatile var krr: KmsRedirect? = null
    /** The PCK-ID of a protected one-to-one call (TS 33.180 7.4), once selected. */
    @Volatile var pckId: Long? = null
    /** Where the server saved the video of a push to it (§13.2.3.2.3). */
    @Volatile var pushUrl: String? = null
    /** `normal`, `emergency` or `imminent` (peril): as requested, or as the server last announced (§6.2.8). */
    @Volatile var priority: String = "normal"
    /** The user asked for the priority (not the MCVideo emergency state alone, §9.2.1.2.1.1 1)); and for an emergency alert with it. */
    internal var priorityAsked: Boolean = false
    internal var alertAsked: Boolean = false
    /** The annex G states of a private call (MVEPC, MVEPP, MVPEA) and of an ad hoc group call (MVEAG, MVEAGC, MVIAG, MVIAGC). */
    @Volatile var privateStates = PrivatePriorityStates()
    @Volatile var adhocStates = AdhocPriorityStates()
    /** How an ad hoc group call ends, for §6.2.8.1.25. */
    @Volatile internal var ending = AdhocPriorityTransitions.Release.LEFT
    /** The last emergency cancellation sent in the call named another user's alert (§6.2.8.1.13). */
    @Volatile internal var originatedBySent: Boolean = false
    /** The group whose annex G states the call moves: a prearranged or chat group call's. */
    internal val priorityGroup get() = groupId.takeIf { sessionType == "prearranged" || sessionType == "chat" }
    /** The session's focus URI (the dialog's remote Contact), where the conference subscription goes. */
    @Volatile var sessionUri: String? = null
    /** Functional aliases (TS 24.281 §20): the alias the caller presented, and the alias that was called. */
    @Volatile var callingAlias: String? = null
    @Volatile var calledAlias: String? = null
    /** A private call to a functional alias, before the server names who holds it (§10.2.2.2.1, 300). */
    internal var toAlias: Boolean = false
    /** The user asked to transmit with the call setup: an implicit transmission request (§6.4, TS 24.581 §14.2.5). */
    internal var implicitAsked: Boolean = false
    /** The 200 (OK)'s "mc_granted" granted the implicit request (TS 24.581 §12.1.2.2 NOTE 3). */
    @Volatile var grantedBySdp: Boolean = false
    /** TS 24.581 §14.3.3, §14.4: the negotiated maximum transmission and reception priorities (null: the default). */
    @Volatile var negotiatedPriority: Int? = null
    @Volatile var negotiatedReceptionPriority: Int? = null
    /** Group calls: who is in the call, MC ID to endpoint status, from the conference event package (§9.2.3). */
    @Volatile var participants: Map<String, String> = emptyMap()
    /** RFC 4575 §4.6: the version of the last conference notification applied. */
    @Volatile var conferenceVersion: Long? = null
    /** The conference subscription: its Call-ID (NOTIFYs may beat its 200) and, once answered, its dialog. */
    @Volatile internal var conferenceCallId: String? = null
    @Volatile internal var conference: Dialog? = null
    @Volatile var state: String = "setup" // setup, ringing, established, released
    @Volatile var dialog: Dialog? = null
    /** The call is over the pre-established session (§15.2.2, §22.2.2.2): it has no dialog of its own. */
    @Volatile var preEstablished: Boolean = false
        internal set
    @Volatile var media: VideoMediaSession? = null
    @Volatile var releaseReason: String? = null
    @Volatile var invite: SipRequest? = null
    internal var incoming: ServerTransaction? = null
    internal val answered = CompletableDeferred<Boolean>()
    internal var refresher: Job? = null
    @Volatile var sessionExpires = 0
    val startedAt = System.currentTimeMillis()
    /** Transmission control events, newest last. */
    val events: MutableList<String> = CopyOnWriteArrayList()
    /** The o= of this client's SDP in the call: one session ID, the version incremented per offer or answer (RFC 3264 §8). */
    internal val origin = org.openmcx.client.mcptt.McpttSdp.Origin()
}

interface VideoCallListener {
    fun incoming(call: VideoCall) {}
    fun changed(call: VideoCall) {}
    /** Another member's emergency alert, raised ([alert].active) or cancelled (§11.2). */
    fun alert(alert: VideoAlert) {}
    /** This user's own emergency alert (MVEA) or a group's emergency or imminent peril state changed. */
    fun priorityStates() {}
}

/**
 * TS 24.281 §22.2.7.1: a notification of an ad hoc group call redirection: [partner], the migrating user's partner
 * MCVideo ID, and [primary], their primary MCVideo ID, in the ad hoc group [group] (§6.3.3.1.25); [inCall] while this
 * client is in that group's call.
 */
data class AdhocRedirection(val group: String?, val partner: String?, val primary: String?, val inCall: Boolean,
                            val at: Long = System.currentTimeMillis())

/** An emergency alert (§11.2) raised by [user] on [group], with where they were. */
data class VideoAlert(val user: String, val group: String?, val active: Boolean, val location: EmergencyLocation?,
                      val at: Long = System.currentTimeMillis())

/**
 * The MCVideo client's calls: private calls (TS 24.281 §10.2) with or without transmission
 * control, and prearranged group calls (§9.2.1), always with transmission control (TS 24.581),
 * originating and terminating, with session refresh by UPDATE. The signalling is the MCPTT
 * calls' with the MCVideo ICSI, feature tag, PSI and mcvideo-info.
 */
class McvideoService(
    internal val client: McxClient,
    private val video: VideoDevices,
    private val codecs: SpeechCodecFactory,
    private val audio: AudioDevices,
) : ServiceHandler {
    internal val config = client.config.mcvideo!!
    internal val ua = client.ua
    internal val scope = client.scope
    private val lock = Mutex()
    internal val ids = AtomicInteger()
    internal val _calls = MutableStateFlow<List<VideoCall>>(emptyList())
    val calls: StateFlow<List<VideoCall>> = _calls
    val history: MutableList<VideoCall> = CopyOnWriteArrayList()
    var listener: VideoCallListener? = null
    @Volatile var answerMode: String = config.answerMode
    private val format get() = VideoFormat(config.width, config.height, config.frameRate, config.bitrate)

    val active: VideoCall? get() = _calls.value.firstOrNull { it.state != "released" }
    private val _alerts = MutableStateFlow<Map<String, VideoAlert>>(emptyMap())
    /** Active emergency alerts of other members, by their MCVideo ID. */
    val alerts: StateFlow<Map<String, VideoAlert>> = _alerts
    private val _redirections = MutableStateFlow<List<AdhocRedirection>>(emptyList())
    /** The ad hoc group call redirections notified (§22.2.7.1 1)), the latest last. */
    val redirections: StateFlow<List<AdhocRedirection>> = _redirections
    private val _recordings = MutableStateFlow<List<String>>(emptyList())
    /** URLs of this user's pushes to the server, newest last: videos to pull again. */
    val recordings: StateFlow<List<String>> = _recordings
    /** The Call-IDs of the conference subscriptions ended with their calls, whose last NOTIFY may still come. */
    private val endedConferences: MutableSet<String> = java.util.Collections.synchronizedSet(LinkedHashSet())
    /**
     * The group session this user last left and may re-join (TS 24.281 §22.2.5.1.1 for an ad hoc group session left
     * by §22.2.4.1.1, or removed from it; one released for everyone, §22.2.3.1.1, has ended): (session URI, group, type).
     */
    @Volatile var rejoinable: Triple<String, String?, String>? = null
        private set
    /**
     * The annex G states of the groups (MVEG, MVEGC, MVIG, MVIGC), this user's alert on each (MVEA) and the MCVideo
     * emergency state; the app gives the MCVideo EmergencyAlerts' store, so that the ad hoc alert (AH-MEA) moves it too.
     */
    @Volatile var groupStore = GroupPriorityStore()
    /** The groups on which this user's own emergency alert is up: "MVEA 3", or "MVEA 4" until its cancellation is confirmed. */
    val alerting: StateFlow<Set<String>> get() = groupStore.alerting
    /**
     * Annex G.1: the MCVideo emergency state, set by this client's own alert (§11.2.1.1 7)) or emergency call (§6.2.8.1.1,
     * §6.2.8.3.2, §6.2.8.1.19). An own alert the server only reports (in [alerting]: one kept by the server across a
     * restart of the app) does not set it, so entering an emergency alert area raises the alert again (§11.2.1.5 1)a)ii)).
     */
    val inEmergencyState: Boolean get() = groupStore.emergencyState.value
    /** The groups the MCVideo emergency state comes from (this user's alert or emergency call there), else this user; none when it is clear. */
    fun emergencyGroups(): Set<String> = if (!inEmergencyState) emptySet() else groupStore.all.value
        .filterValues { it.states.mea != Mea.NO_ALERT || it.states.megc != Megc.CAPABLE }.keys.ifEmpty { setOf(config.userId) }

    /** The MCVideo user profile (TS 24.484 §9.3), read once the service is authorised. */
    @Volatile var profile: McvideoProfile? = null
        private set
    /**
     * TS 24.581 §14.2.3 and §14.2.6: the configured transmission and reception priority: provisioned (`mcvideo.priority`),
     * else the MCVideo user profile's <Priority> (TS 24.484 §9.3.2.1 item 8 e) v)); 0 is the default priority.
     */
    val configuredPriority: Int get() = config.priority ?: profile?.priority ?: 0

    /** The selected group, and its remote change (TS 24.281 §9.2.4). */
    val groupSelection = McvideoGroupSelection(client, this)

    /** The pre-established session (TS 24.281 §8); none unless provisioned and asked for. */
    val preSession = McvideoPreSession(this)

    /** The regroups using a preconfigured group the server notified (TS 24.281 §21.2.1.3, §21.2.1.4). */
    val regroups = McvideoRegroups({ config.psi }, ::event)

    /** Each group's GMKs (TS 33.180 5.7), their CSB-IDs the GMK-IDs; from the GKTP subscriptions. */
    private val groupKeys = GroupKeys()
    val groupKeyIds: Map<String, Long> get() = groupKeys.ids
    /** The GKTP subscriptions: their groups by Call-ID, and their dialogs. */
    private val keySubscriptions = GroupKeySubscriptions()

    init {
        // TS 24.484 §9.3.1A: the MCVideo user profile, of the profile index in use, once authorised.
        scope.launch {
            client.status.map { it.mcvideo.authorised }.distinctUntilChanged().collect { authorised -> if (authorised) readProfile() }
        }
        // TS 24.281 4.7.1: once authorised, subscribe to each group's GMK at the MCVideo server; each subscription is
        // refreshed in its dialog before it expires (TS 24.481 §6.3.13.2.1 re-SUBSCRIBE, RFC 6665 §4.1.2.2).
        if (client.config.security?.protectMedia == true) scope.launch {
            client.status.map { it.mcvideo.authorised }.distinctUntilChanged().collect { authorised ->
                keyRefresh?.cancel()
                if (!authorised) { keyRefresh = null; return@collect }
                // A round of SUBSCRIBEs is not cut short, so each accepted subscription has its dialog to end it with.
                keyRefresh = scope.launch { withContext(NonCancellable) { subscribeGroupKeys() }; refreshGroupKeys() }
            }
        }
    }
    private var keyRefresh: Job? = null

    /** Read the MCVideo user profile (TS 24.484 §9.3.1A); one of another user is not taken. */
    suspend fun readProfile(): McvideoProfile? {
        val index = client.config.mcptt?.profileIndex ?: 1
        return runCatching { McvideoProfile.parse(client.cmsDocument(McvideoProfile.path(org.openmcx.client.security.KeyClient.xcapSegment(config.userId), index))) }
            .mapCatching { if (it.userId != null && it.userId != config.userId) throw IllegalStateException("profile of ${it.userId}") else it }
            .onSuccess { profile = it; event("user profile: priority ${it.priority}, private call KMSs ${it.privateCallKms}") }
            .onFailure { event("user profile: ${it.message}") }
            .getOrNull()
    }

    /** The last request the MCVideo user profile refused (TS 24.281 §6.2.8.1.6 to §6.2.8.3.1), for the user. */
    @Volatile var lastRefusal: String? = null
        private set

    /**
     * Authorise a priority request by the MCVideo user profile ([McvideoAuthorisation]); an unauthorised one is
     * refused here and never sent. A request made before the profile is read (one right after the service
     * authorisation) reads it first; without a profile the request is unauthorised ("In all other cases").
     */
    private suspend fun authorise(check: suspend McvideoAuthorisation.(McvideoProfile) -> Unit) {
        val known = profile ?: readProfile() ?: throw McvideoAuthorisation.NotAuthorised("mcvideo-user-profile", "the request",
            "no MCVideo user profile").also { lastRefusal = it.message; event(it.message ?: "not authorised") }
        try { McvideoAuthorisation.check(known) } catch (e: McvideoAuthorisation.NotAuthorised) {
            lastRefusal = e.message
            event(e.message ?: "not authorised")
            throw e
        }
    }

    /** TS 24.281 §6.2.8.1.6 2) b): the targeted group's document allows this user's emergency alert (TS 24.481 §7.2.2). */
    private suspend fun groupAllowsAlert(group: String): Boolean {
        val token = client.tokens?.accessToken ?: return false
        return McvideoAuthorisation.groupAllows(client.documents.groupText(group, token), "mcvideo-allow-emergency-alert", listOf(config.userId))
    }

    /** §6.2.8.1.8 1): an emergency or imminent peril group call request on [group]. */
    private suspend fun authoriseGroupPriority(group: String?, priority: String, adhoc: Boolean) = when (priority) {
        // §6.2.8.1.22: an ad hoc group call's rights; it targets no preconfigured group.
        "emergency" -> if (adhoc) authorise { requireRight(it, "allow-emergency-adhoc-group-call", "emergency ad hoc group call") }
            else authorise {
                requireRight(it, "allow-emergency-group-call", "emergency group call")
                requireTarget(it, McvideoProfile.EMERGENCY_GROUP_INITIATION, group, "emergency group call")
            }
        "imminent" -> if (adhoc) authorise { requireRight(it, "allow-imminent-peril-adhoc-group-call", "imminent peril ad hoc group call") }
            else authorise {
                requireRight(it, "allow-imminent-peril-call", "imminent peril group call")
                requireTarget(it, McvideoProfile.IMMINENT_GROUP_INITIATION, group, "imminent peril group call")
            }
        else -> Unit
    }

    /** §6.2.8.1.27: an ad hoc group emergency alert ([cancel]: its cancellation), for the alert handler. */
    suspend fun authoriseAdhocAlert(cancel: Boolean) = authorise {
        if (cancel) requireRight(it, "allow-cancel-adhoc-group-emergency-alert", "ad hoc group emergency alert cancellation")
        else requireRight(it, "allow-activate-adhoc-group-emergency-alert", "ad hoc group emergency alert")
    }

    private suspend fun subscribeGroupKeys() {
        val token = client.tokens?.accessToken ?: return
        // §22.1: the preconfigured groups of ad hoc calls too, so that their GMKs are held when a call names one.
        for (group in org.openmcx.client.mcptt.AdhocSecurity.keyGroups(config.groups + config.chatGroups, config.adhocSecurityGroups))
            subscribeGroupKey(group, token)
    }

    /**
     * The GMK of [group], the preconfigured group an ad hoc call names (§22.2.2.1.1 2xx step 3, §22.2.2.1.2 step 8):
     * subscribed to now unless it is already (TS 24.481 §6.3.13.2.1), then awaited.
     */
    internal suspend fun adhocGroupKey(group: String): KeyMessage {
        if (groupKeys.active(group) == null && group !in keySubscriptions.groupsSubscribed())
            client.tokens?.accessToken?.let { token -> kotlinx.coroutines.withContext(kotlinx.coroutines.NonCancellable) { subscribeGroupKey(group, token) } }
        return awaitGroupKey(group)
    }

    /** TS 24.481 §6.3.13.2.1: the initial SIP SUBSCRIBE request for [group]'s <GKTPs>. */
    private suspend fun subscribeGroupKey(group: String, token: String) {
        val request = ua.newRequest("SUBSCRIBE", config.psi, NameAddr(config.psi))
        commonHeaders(request)
        request.headers.add("Event", GroupKeySubscriptions.EVENT).add("Accept", GroupKeySubscriptions.ACCEPT)
            .add("Expires", GroupKeySubscriptions.EXPIRES_SECONDS.toString())
        val (contentType, body) = Multipart.encode(listOf(
            Part(McvideoInfo.CONTENT_TYPE, McvideoInfo(accessToken = token, requestUri = group, clientId = client.config.clientId).encode().toByteArray()),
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

    /**
     * RFC 6665 §4.1.2.2: each GKTP subscription is refreshed in its dialog when its refresh is due
     * (GroupKeySubscriptions.accepted); a refresh is not cut short, so the dialog's state stays whole for log-off.
     */
    private suspend fun refreshGroupKeys() {
        while (true) {
            val next = keySubscriptions.nextRefresh() ?: return
            delay((next - System.currentTimeMillis()).coerceAtLeast(0))
            for ((dialog, group) in keySubscriptions.due())
                withContext(NonCancellable) { refreshGroupKey(dialog, group) }
        }
    }

    /**
     * TS 24.481 §6.3.13.2.1: the SIP re-SUBSCRIBE request for [group] in [dialog], with the g.3gpp.icsi-ref media
     * feature tag in Contact. A refused or failed refresh ends that subscription (RFC 6665 §4.1.2.2); a new initial
     * SUBSCRIBE takes its place.
     */
    private suspend fun refreshGroupKey(dialog: Dialog, group: String) {
        val request = GroupKeySubscriptions.refresh(ua, dialog, group)
        request.headers.add("Contact", client.contactFor(McService.MCVIDEO))
        val response = runCatching { ua.send(request, dialog) }.getOrNull()
        event("group key subscription for $group refreshed: ${response?.status}")
        if (response != null && response.isSuccess) {
            keySubscriptions.accepted(dialog, GroupKeySubscriptions.granted(response))
            return
        }
        keySubscriptions.ended(dialog.callId)
        client.tokens?.accessToken?.let { subscribeGroupKey(group, it) }
    }

    /**
     * End every GKTP subscription in its dialog (RFC 6665 §4.1.2.3, SUBSCRIBE with Expires 0): before the SIP
     * de-REGISTER the UE releases all dialogs that use the contact address (TS 24.229 §5.1.1.6.1). The renewal stops first.
     */
    private suspend fun endGroupKeySubscriptions() {
        keyRefresh?.cancelAndJoin()
        keyRefresh = null
        for (dialog in keySubscriptions.takeDialogs()) {
            val group = keySubscriptions.group(dialog.callId)
            val request = GroupKeySubscriptions.unsubscribe(ua, dialog)
            commonHeaders(request)
            val response = runCatching { ua.send(request, dialog) }.getOrNull()
            event("group key subscription for $group ended: ${response?.status}")
        }
    }

    /** A GKTP NOTIFY (xcap-diff): open the group's GMK, authenticated as from the GMS. */
    private suspend fun keyNotify(group: String, tx: ServerTransaction) {
        val request = tx.request
        if (request.headers["Subscription-State"]?.startsWith("terminated") == true) {
            tx.respond(200); keySubscriptions.ended(request.callId); return
        }
        val security = client.config.security
        val keys = client.videoKeys
        val gms = security?.gmsUri; val root = security?.xcapRoot
        if (keys == null || gms == null || root == null || request.contentType?.startsWith("application/xcap-diff+xml") != true) { tx.respond(400); return }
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
     * A new GMK of [group] received during calls keyed with it (TS 33.180 §5.7.1, §5.7.2; TS 24.581 §13.3.3): each such
     * call (a group call on [group], or an ad hoc call whose preconfigured group it is) holds it too, sends under it
     * from its Activation time and opens media under it at once ([CallProtection.Group.addGroupKey]), as the Linux
     * client's MCVideo group key notification (mcvideo/service.cpp).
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

    /**
     * The group's active GMK, waiting a little for it: the GMS sends it after start-up (TS 33.180 5.7), and a call placed
     * just then, a chat group joined at once for instance, would otherwise fail; a GMK held but not yet active (its
     * Activation Time a moment ahead of this clock) becomes active meanwhile.
     */
    private suspend fun awaitGroupKey(group: String): KeyMessage =
        groupKeys.active(group) ?: kotlinx.coroutines.withTimeoutOrNull(GROUP_KEY_WAIT_MS) {
            event("waiting for the group key for $group")
            while (groupKeys.active(group) == null) kotlinx.coroutines.delay(100)
            groupKeys.active(group)
        } ?: throw CallError("no group key for $group yet")

    internal fun event(text: String) = client.event("mcvideo: $text")
    internal fun changed(call: VideoCall) { _calls.value = _calls.value.toList(); listener?.changed(call) }

    internal fun commonHeaders(request: SipRequest, initialInvite: Boolean = false) {
        request.headers.add("Contact", if (initialInvite) client.sessionContact(McService.MCVIDEO) else client.contactFor(McService.MCVIDEO))
            .add("Allow", ALLOW)
            .add("Supported", "timer")
            .add("Accept-Contact", "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCVIDEO)}\";require;explicit")
            .add("Accept-Contact", "*;+g.3gpp.mcvideo;require;explicit")
            .add("P-Preferred-Service", Icsi.MCVIDEO)
    }

    internal fun bindMedia(transmissionControl: Boolean, implicitRequest: Boolean = false, direction: String = "sendrecv"): Pair<VideoPorts, LocalVideoMedia> {
        val flow = ua.flow ?: throw CallError("not connected")
        val address = flow.connection.localHost
        val ports = VideoPorts.bind(InetAddress.getByName(address), client.config.media.portRange)
        return ports to LocalVideoMedia(address, ports.audio.localPort, ports.video.localPort,
            if (transmissionControl) ports.control.localPort else null,
            McvideoSdp.newSsrc(), McvideoSdp.newSsrc(), McvideoSdp.newSsrc(), implicitRequest && transmissionControl, direction = direction,
            // TS 24.581 §14.2.2, §14.2.3, §14.2.6 (and §14.5 for later offers): queueing and the configured priorities.
            priority = TransmissionPriority.offered(configuredPriority).takeIf { transmissionControl },
            receptionPriority = TransmissionPriority.offered(configuredPriority).takeIf { transmissionControl },
            queueing = config.queueing && transmissionControl)
    }


    /** Debug builds: corrupt the next PCK offered, to see the called side refuse it (488, warning 136). */
    @Volatile var tamperNextPck = false

    private fun tamper(encoded: String): String {
        val bytes = java.util.Base64.getDecoder().decode(encoded)
        bytes[bytes.size - 70] = (bytes[bytes.size - 70].toInt() xor 1).toByte()
        return java.util.Base64.getEncoder().encodeToString(bytes)
    }

    internal val protectedMedia get() = client.config.security?.protectMedia == true
    private val protectedFloor get() = client.config.security?.protectFloor == true

    /** The call's packet keys: transmission control under the CSK, a one-to-one call's media under its [pck]. */
    internal fun protection(pck: KeyMessage?, localInitiator: Boolean, gmk: KeyMessage? = null, call: VideoCall? = null): CallProtection? {
        val csk = client.videoCsk.takeIf { protectedFloor }
        if (protectedFloor && csk == null) throw CallError("no MCVideo CSK for protected transmission control")
        return when {
            pck != null -> CallProtection.privateCall(csk, pck, localInitiator)
            // The sender of received group media: the transmitter, or any participant.
            // An ad hoc call (§22.1): also its initiator and the MCVideo IDs called.
            gmk != null && call?.isAdhoc == true -> CallProtection.Group(csk, gmk, config.userId) {
                org.openmcx.client.mcptt.AdhocSecurity.senders(call.media?.control?.transmitter, call.peer.takeIf { !call.outgoing },
                    call.adhocTargets + call.participants.keys, emptyList(), config.userId)
            }
            gmk != null -> CallProtection.Group(csk, gmk, config.userId) {
                listOfNotNull(call?.media?.control?.transmitter) + (call?.participants?.keys ?: emptySet())
            }
            csk != null -> CallProtection(csk, null, null)
            else -> null
        }
    }

    internal fun newMedia(call: VideoCall, ports: VideoPorts, local: LocalVideoMedia) = VideoMediaSession(scope, ports, local, format,
        video, codecs, audio, client.config.media.amrWbMode) { event("call ${call.id}: $it") }.also { media ->
        media.ownUser = config.userId
        // TS 24.581 §6.2.4.3.2 step 2b, §6.2.5.3.3 step 1b: an emergency or imminent peril call's requests say so, as
        // the call is when each is made (upgraded or cancelled since).
        media.indicator = { TxIndicator.of(call.priority) }
        media.events = object : TransmissionListener {
            override fun granted(audioSsrc: Long?, videoSsrc: Long?, durationSeconds: Int?) = note(call, "granted${durationSeconds?.let { " ${it}s" } ?: ""}")
            override suspend fun stopTransmitting() = note(call, "stop transmitting")
            override fun taken(user: String?) = note(call, "taken by $user")
            override fun idle() = note(call, "idle")
            override fun rejected(cause: Int?, text: String?) = note(call, "rejected cause $cause")
            override fun revoked(cause: Int?) = note(call, "revoked cause $cause")
            override fun requestFailed() = note(call, "request failed")
            override fun reception(receiving: Boolean, rejectCause: Int?) = note(call, if (receiving) "receiving" else "reception refused $rejectCause")
            override fun receptionOverridden() = note(call, "reception overridden")
            override fun remoteResult(start: Boolean, done: Boolean?) = note(call, "remote ${if (start) "start" else "stop"} ${if (done == true) "done" else "not done"}")
            override fun queued(position: Int?) = note(call, "queued${position?.let { " at $it" } ?: ""}")
            override fun timeout(what: String) = note(call, what)
            override fun ended(byServer: Boolean) = note(call, if (byServer) "ended by the server" else "transmission ended")
            override fun endNotified(user: String?) = note(call, "transmission of $user ended")
        }
    }

    private fun note(call: VideoCall, text: String) { call.events += text; event("call ${call.id} $text"); changed(call) }

    // Originating calls (§10.2.2.2.1).

    /** A private call; with [emergency], an emergency private call (§6.2.8.3), with [alert] an emergency alert too (§6.2.8.3.2 3)). */
    suspend fun privateCall(target: String, commencement: Commencement = Commencement.AUTOMATIC, transmissionControl: Boolean = true,
                            emergency: Boolean = false, implicit: Boolean = false, alert: Boolean = false): VideoCall {
        if (alert && !emergency) throw CallError("an emergency alert goes with an emergency call")
        // §6.2.8.3.1.1: an emergency private call only when authorised.
        if (emergency) authorise {
            requireRight(it, "allow-emergency-private-call", "emergency private call")
            requireTarget(it, McvideoProfile.EMERGENCY_PRIVATE_RECIPIENT, target, "emergency private call")
        }
        return originate(VideoCall(ids.incrementAndGet(), true, target, transmissionControl).also {
            if (emergency) it.priority = "emergency"; it.priorityAsked = emergency; it.alertAsked = alert; it.implicitAsked = implicit }, commencement)
    }

    /**
     * A private call to a functional alias (TS 24.281 §10.2.2.2.1 with §20): the request names the alias with
     * <call-to-functional-alias-ind>; the server answers 300 with the MCVideo ID it selected, which is then called with
     * the alias as <called-functional-alias-URI>.
     */
    suspend fun privateCallToAlias(alias: String, commencement: Commencement = Commencement.AUTOMATIC, transmissionControl: Boolean = true): VideoCall {
        val redirect = try {
            return originate(VideoCall(ids.incrementAndGet(), true, alias, transmissionControl).also { it.toAlias = true }, commencement)
        } catch (e: AliasRedirect) { e }
        return originate(VideoCall(ids.incrementAndGet(), true, redirect.selected, transmissionControl).also {
            it.calledAlias = redirect.alias ?: alias }, commencement)
    }

    /** The server's 300 to a call to a functional alias: the MCVideo ID it selected. */
    private class AliasRedirect(val selected: String, val alias: String?) : Exception("redirected to $selected")

    /**
     * A prearranged group call (§9.2.1.2.1): the server invites the group's affiliated members. With
     * [priority] `emergency` or `imminent`, an emergency or imminent peril group call (§6.2.8.1); with [alert], the
     * emergency call raises the user's emergency alert too (§6.2.8.1.1 2)).
     */
    suspend fun groupCall(group: String = groupSelection.selected ?: throw CallError("no MCVideo group"), priority: String = "normal",
                          implicit: Boolean = false, alert: Boolean = false): VideoCall {
        if (alert && priority != "emergency") throw CallError("an emergency alert goes with an emergency call")
        requireCallsAllowed(group)
        val used = priorityOf(group, priority, adhoc = false)
        return originate(VideoCall(ids.incrementAndGet(), true, null, true, group, "prearranged").also {
            it.priority = used; it.priorityAsked = used == priority; it.alertAsked = alert; it.implicitAsked = implicit }, null)
    }

    /**
     * TS 24.281 §9.2.1.2.1.1 and §9.2.2.2.1.1 (the first paragraph): a group whose document has
     * <preconfigured-group-use-only> "true" is not called: the user is told (1)) and nothing is sent (2)). A group this
     * client has no document of yet (one affiliated to after the start-up) has it read now (TS 24.481 §6.3.14); a document
     * that cannot be read leaves the decision to the server, as for MCPTT.
     */
    private suspend fun requireCallsAllowed(group: String) {
        if (group !in client.groupDocuments)
            withTimeoutOrNull(GROUP_DOCUMENT_WAIT_MS) { runCatching { client.refreshGroupDocument(group) } }
        if (!GroupCallRules.callsAllowed(client.groupDocuments[group]?.preconfiguredUseOnly))
            throw CallError("calls are not allowed on the preconfigured group $group")
    }

    /**
     * The priority of a group call the user originates with [asked], authorised (§6.2.8.1.8, §6.2.8.1.22): while the
     * MCVideo emergency state is set, an emergency call when the user is authorised to make one (§9.2.1.2.1.1 1),
     * §9.2.2.2.1.1, §22.2.2.1.1 15)).
     */
    private suspend fun priorityOf(group: String?, asked: String, adhoc: Boolean): String {
        if (asked != "emergency" && inEmergencyState)
            try { authoriseGroupPriority(group, "emergency", adhoc); return "emergency" } catch (_: McvideoAuthorisation.NotAuthorised) {}
        authoriseGroupPriority(group, asked, adhoc)
        return asked
    }

    /**
     * Join a chat group's call (§9.2.2.2.1): nobody is invited; the server creates the group's
     * session or adds us to it, affiliating us implicitly. Others join the same way. [priority] and [alert] as [groupCall]'s.
     */
    suspend fun joinChat(group: String = config.chatGroups.firstOrNull() ?: throw CallError("no MCVideo chat group"),
                         priority: String = "normal", alert: Boolean = false): VideoCall {
        if (alert && priority != "emergency") throw CallError("an emergency alert goes with an emergency call")
        requireCallsAllowed(group)
        val used = priorityOf(group, priority, adhoc = false)
        return originate(VideoCall(ids.incrementAndGet(), true, null, true, group, "chat").also {
            it.priority = used; it.priorityAsked = used == priority; it.alertAsked = alert }, null)
    }

    /**
     * An ad hoc group call (TS 24.281 §22.2.2.1.1) to [targets] (step 11) or to the users [criteria] select (step 12);
     * with [priority] `emergency` (§6.2.8.1.19) or `imminent` (§6.2.8.1.23). The server names the ad hoc group in its 2xx.
     */
    suspend fun adhocCall(targets: List<String> = emptyList(), criteria: String? = null, priority: String = "normal",
                          implicit: Boolean = false): VideoCall {
        if (targets.isEmpty() && criteria.isNullOrBlank()) throw CallError("an ad hoc call needs MCVideo IDs or criteria")
        val used = priorityOf(null, priority, adhoc = true)
        return originate(VideoCall(ids.incrementAndGet(), true, null, true, null, ADHOC).also {
            it.adhocTargets = targets; it.adhocCriteria = criteria; it.priority = used; it.priorityAsked = used == priority; it.implicitAsked = implicit }, null)
    }

    /**
     * Re-join the group session this user last left (TS 24.281 §22.2.5.1.1 for an ad hoc group session: the INVITE of
     * §22.2.2.1.1 to the session identity, naming the ad hoc group; §9.2.1.2.4.1 for a prearranged or chat group).
     */
    suspend fun rejoin(): VideoCall {
        val (uri, group, type) = rejoinable ?: throw CallError("no group session to re-join")
        return originate(VideoCall(ids.incrementAndGet(), true, null, true, group, type).also { it.rejoinUri = uri }, null)
    }

    /**
     * TS 24.281 §9.2.5.2.1: cancel the in-progress imminent peril state of [group] on which there is no call: a MESSAGE
     * to the MCVideo PSI with the group, <imminentperil-ind> "false", the client ID and the alias in use (step 5); the
     * state "MVIG 3: cancel-pending" (step 7) until a 2xx ("MVIG 1: no-imminent-peril") or a failure ("MVIG 2: in-progress").
     * With a call on the group, the cancellation is that call's re-INVITE (§9.2.1.2.1.5).
     */
    suspend fun cancelImminent(group: String = groupSelection.selected ?: throw CallError("no MCVideo group")): String {
        active?.takeIf { it.groupId == group && it.state == "established" }?.let { setPriority(emergency = false, enabled = false, call = it); return "MVIG 1: no-imminent-peril" }
        // Step 1 (§6.2.8.1.10): unauthorised, nothing is sent.
        authorise { requireRight(it, "allow-cancel-imminent-peril", "in-progress imminent peril group state cancellation") }
        val request = ua.newRequest("MESSAGE", config.psi, NameAddr(config.psi))
        request.headers.add("Accept-Contact", "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCVIDEO)}\";require;explicit")
            .add("Accept-Contact", "*;+g.3gpp.mcvideo;require;explicit").add("P-Preferred-Service", Icsi.MCVIDEO)
        val info = McvideoInfo(requestUri = group, imminentPeril = false, clientId = client.config.clientId,
            functionalAlias = client.aliasesOf(McService.MCVIDEO).value.inUse)
        request.headers.add("Content-Type", McvideoInfo.CONTENT_TYPE)
        moveGroup(group, "imminent peril cancel sent (§9.2.5.2.1 7))") { Step(PriorityTransitions.imminentCancelRequested(it)) }
        fun answered(status: Int) = moveGroup(group, "imminent peril cancel answered $status (§9.2.5.2.1)") {
            Step(PriorityTransitions.imminentCancelAnswered(it, status, inCall = false)) }
        val response = try { ua.send(SipRequest(request.method, request.uri, request.headers, info.encode().toByteArray())) }
            catch (e: Exception) { answered(408); throw e }
        answered(response.status)
        event("imminent peril of $group cancelled without a call: ${response.status}")
        if (!response.isSuccess) throw CallError("${response.status} ${response.reason}${response.headers["Warning"]?.let { " ($it)" } ?: ""}", response.status)
        return McvideoPriority.names(groupStore.of(group).mig.text)
    }

    /**
     * TS 24.281 §20.4.2.1.2 (§20.4.2.1.3 with [bind] false): bind [alias], active for this user, with [groups], or end the
     * binding. Without the user profile's <allow-functional-alias-binding-with-group> "true" the user is told and nothing
     * is sent. A MESSAGE to the MCVideo PSI: the mcvideo-info with <request-type> "fa-group-binding-req", <binding-ind>, the
     * alias in <binding-fa-uri> or <unbinding-fa-uri> and the client ID, the groups in a resource list. Its final answer
     * is the outcome, for the user.
     */
    suspend fun bindAlias(bind: Boolean, alias: String, groups: List<String>): org.openmcx.client.client.ProcedureResult {
        require(groups.isNotEmpty()) { "no group to bind the functional alias with" }
        val what = "functional alias group ${if (bind) "binding" else "unbinding"}"
        authorise { requireRight(it, "allow-functional-alias-binding-with-group", what) }
        if (bind && alias !in client.aliasesOf(McService.MCVIDEO).value.active) throw CallError("$alias is not active for this user")
        val info = McvideoInfo(clientId = client.config.clientId, requestType = "fa-group-binding-req", binding = bind,
            bindingAlias = alias.takeIf { bind }, unbindingAlias = alias.takeIf { !bind })
        val response = sendMessage(listOf(Part(McvideoInfo.CONTENT_TYPE, info.encode().toByteArray()),
            Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(groups).toByteArray())))
        val warning = response.headers["Warning"]
        event("$what of $alias with $groups: ${response.status}${warning?.let { " ($it)" } ?: ""}")
        if (!response.isSuccess) throw CallError("${response.status} ${response.reason}${warning?.let { " ($it)" } ?: ""}", response.status)
        return org.openmcx.client.client.ProcedureResult("$what of $alias", response.status, warning)
    }

    /** A MESSAGE to the MCVideo PSI with the MCVideo ICSI and feature tags. */
    internal suspend fun sendMessage(parts: List<Part>): org.openmcx.client.sip.SipResponse {
        val request = ua.newRequest("MESSAGE", config.psi, NameAddr(config.psi))
        request.headers.add("Accept-Contact", "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCVIDEO)}\";require;explicit")
            .add("Accept-Contact", "*;+g.3gpp.mcvideo;require;explicit").add("P-Preferred-Service", Icsi.MCVIDEO)
        val (contentType, body) = Multipart.encode(parts)
        request.headers.add("Content-Type", contentType)
        return ua.send(SipRequest(request.method, request.uri, request.headers, body))
    }

    /**
     * §22.2.2.1.1: whether the MCVideo service configuration document allows ad hoc group calls: an
     * <allow-adhoc-group-call-support> "true" in the <adhoc-group-call> of the <anyExt> of <on-network> (absent: not).
     */
    private suspend fun adhocSupported(): Boolean {
        val text = runCatching { client.cmsDocument("org.3gpp.mcvideo.service-config/global/service-config.xml") }.getOrElse {
            event("service configuration: ${it.message}"); return false }
        return adhocSupport(text)
    }

    // Service settings (TS 24.281 §7.2.3) and group dynamic data (§8.2.1.6).

    /** The entity-tag of the settings-only publication (RFC 3903), apart from the service authorisation's. */
    @Volatile private var settingsEtag: String? = null
    /** The outcome of the last settings-only PUBLISH: its status. */
    @Volatile var settingsStatus: Int? = null
        private set

    /**
     * TS 24.281 §7.2.3 with §7.2.1A: a SIP PUBLISH for the MCVideo service settings only, to the MCVideo PSI with the
     * MCVideo ICSI, Event poc-settings, Expires 4294967295 (or 0 with [remove], which logs the client off the service,
     * §7.2.1A NOTE 3); the mcvideo-info with this user's MCVideo ID and the client ID (steps 2, 3), the poc-settings with
     * the answer mode, the selected user profile index and <multiplex-support> (step 4). Protection (steps 2 and 5) is
     * the signalling filter's. A modification names the publication in SIP-If-Match; a 412 publishes anew (RFC 3903 §5).
     */
    suspend fun publishSettings(remove: Boolean = false): Int {
        suspend fun send(etag: String?): org.openmcx.client.sip.SipResponse {
            val request = ua.newRequest("PUBLISH", config.psi, NameAddr(config.psi))
            request.headers.add("P-Preferred-Service", Icsi.MCVIDEO).add("Event", "poc-settings")
                .add("Expires", if (remove) "0" else "4294967295")
            etag?.let { request.headers.add("SIP-If-Match", it) }
            val (contentType, body) = Multipart.encode(listOf(
                Part(McvideoInfo.CONTENT_TYPE, McvideoInfo(requestUri = config.userId, clientId = client.config.clientId).encode().toByteArray()),
                Part(org.openmcx.client.body.PocSettings.CONTENT_TYPE,
                    org.openmcx.client.body.PocSettings.encode(client.config.clientId, if (answerMode == "manual") "manual" else "automatic").toByteArray())))
            request.headers.add("Content-Type", contentType)
            return ua.send(SipRequest(request.method, request.uri, request.headers, body))
        }
        var response = send(settingsEtag)
        if (response.status == 412 && settingsEtag != null && !remove) { settingsEtag = null; response = send(null) }
        settingsStatus = response.status
        if (response.isSuccess) settingsEtag = if (remove) null else response.headers["SIP-ETag"] ?: settingsEtag
        event("service settings ${if (remove) "removed" else "published"}: ${response.status}")
        if (!response.isSuccess) throw CallError("${response.status} ${response.reason}${response.headers["Warning"]?.let { " ($it)" } ?: ""}", response.status)
        return response.status
    }

    /** Per-group dynamic data (§8.2.1.6), by group, from the NOTIFYs. */
    val groupDynamicData: MutableMap<String, GroupDynamicData.State> = java.util.concurrent.ConcurrentHashMap()
    private val gddDialogs = java.util.concurrent.ConcurrentHashMap<String, Dialog>()
    private val gddCallIds = java.util.concurrent.ConcurrentHashMap<String, String>()

    /**
     * TS 24.281 §8.2.1.6: subscribe to [group]'s dynamic data: SUBSCRIBE (Event presence) to the MCVideo PSI (step 1)
     * with an mcvideo-info naming the group (step 2), the MCVideo ICSI (step 3), Expires 4294967295 (step 4) or 0 to
     * fetch the current state only (step 5), Accept application/pidf+xml (step 6) and the simple-filter of the group
     * (step 7, §8.3.2.2) with the [items] asked for.
     */
    suspend fun subscribeGdd(group: String, fetch: Boolean = false, items: Collection<GroupDynamicData.Item> = emptyList()): Int {
        if (gddDialogs.containsKey(group)) throw CallError("already subscribed to $group")
        val request = ua.newRequest("SUBSCRIBE", config.psi, NameAddr(config.psi))
        request.headers.add("Contact", client.contactFor(McService.MCVIDEO)).add("P-Preferred-Service", Icsi.MCVIDEO)
            .add("Event", GroupDynamicData.EVENT).add("Accept", GroupDynamicData.PIDF_TYPE).add("Expires", if (fetch) "0" else "4294967295")
        val (contentType, body) = Multipart.encode(listOf(
            Part(McvideoInfo.CONTENT_TYPE, McvideoInfo(requestUri = group, clientId = client.config.clientId).encode().toByteArray()),
            Part(GroupDynamicData.FILTER_TYPE, GroupDynamicData.filter(group, "gdd-" + java.util.UUID.randomUUID().toString().take(8), items).toByteArray())))
        request.headers.add("Content-Type", contentType)
        val subscribe = SipRequest(request.method, request.uri, request.headers, body)
        gddCallIds[subscribe.callId] = group // a NOTIFY may beat the 200
        val response = runCatching { ua.send(subscribe) }.getOrNull()
        event("group dynamic data of $group${if (fetch) " (fetch)" else ""}: ${response?.status}")
        if (response == null || !response.isSuccess) { gddCallIds.remove(subscribe.callId); throw CallError("group dynamic data subscription: ${response?.status}") }
        if (!fetch) Dialog.fromResponse(ua.lastSent[subscribe.callId] ?: subscribe, response).let { gddDialogs[group] = it }
        return response.status
    }

    /** §8.2.1.6: re-subscribe ([resubscribe], Expires 4294967295) or de-subscribe (Expires 0) in the subscription's dialog. */
    suspend fun refreshGdd(group: String, resubscribe: Boolean): Int? {
        val dialog = gddDialogs[group] ?: throw CallError("no group dynamic data subscription to $group")
        val request = ua.inDialog(dialog, "SUBSCRIBE")
        request.headers.add("Contact", client.contactFor(McService.MCVIDEO)).add("Event", GroupDynamicData.EVENT)
            .add("Accept", GroupDynamicData.PIDF_TYPE).add("Expires", if (resubscribe) "4294967295" else "0")
        if (!resubscribe) gddDialogs.remove(group)
        val response = runCatching { ua.send(request, dialog) }.getOrNull()
        event("group dynamic data of $group ${if (resubscribe) "re-subscribed" else "de-subscribed"}: ${response?.status}")
        return response?.status
    }

    /** §8.2.1.6, last paragraph: the per-group dynamic data of a NOTIFY's application/pidf+xml (§8.3.1). */
    private fun gddNotify(group: String, request: SipRequest) {
        if (request.headers["Subscription-State"]?.startsWith("terminated") == true) { gddDialogs.remove(group); gddCallIds.remove(request.callId) }
        val part = Multipart.parse(request.contentType, request.body).firstOrNull { it.mediaType == GroupDynamicData.PIDF_TYPE } ?: return
        runCatching { GroupDynamicData.parse(part.text) }
            .onSuccess { state ->
                if (state.group != null && state.group != group) { event("group dynamic data of another group ${state.group}"); return }
                groupDynamicData[group] = state
                event("group dynamic data of $group: status ${state.status}, ${state.members.size} members, call ${state.callOngoing}")
            }
            .onFailure { event("group dynamic data of $group unread: ${it.message}") }
    }

    // Video push and pull (§12.2, §13.2): private calls in which one side sends without asking.

    /** Push this phone's camera to [target] (§13.2.2.1): it transmits at once (implicit request); they only watch. */
    suspend fun push(target: String): VideoCall =
        originate(VideoCall(ids.incrementAndGet(), true, target, true, sessionType = PUSH), Commencement.AUTOMATIC)

    /** Pull [target]'s camera (§12.2.2.1): they transmit at once (their answer's implicit request); this phone watches. */
    suspend fun pull(target: String): VideoCall =
        originate(VideoCall(ids.incrementAndGet(), true, target, true, sessionType = PULL), Commencement.AUTOMATIC)

    /** Push to the MCVideo server (§13.2.2.4), which records it and sends its URL ([VideoCall.pushUrl]). */
    suspend fun pushToServer(): VideoCall =
        originate(VideoCall(ids.incrementAndGet(), true, config.psi, true, sessionType = PUSH_TO_SERVER), Commencement.AUTOMATIC)

    /** Pull a recording from the MCVideo server (§12.2.2.4), played as it was recorded. */
    suspend fun pullFromServer(url: String): VideoCall =
        originate(VideoCall(ids.incrementAndGet(), true, config.psi, true, sessionType = PULL_FROM_SERVER).also { it.pushUrl = url },
            Commencement.AUTOMATIC)

    /**
     * An ambient viewing call (§15.2.1.1): [local] false views [target]'s camera without them doing anything (remote-init),
     * true asks [target] to view ours (local-init). Always automatic commencement (Priv-Answer-Mode: Auto); the viewed-to
     * side transmits by implicit request. Only with the user profile's right for the type of the call.
     */
    suspend fun ambient(target: String, local: Boolean = false): VideoCall {
        authorise {
            if (local) requireRight(it, "allow-request-locally-initiated-ambient-viewing", "locally initiated ambient viewing call")
            else requireRight(it, "allow-request-remote-initiated-ambient-viewing", "remotely initiated ambient viewing call")
        }
        return originate(VideoCall(ids.incrementAndGet(), true, target, true, sessionType = AMBIENT).also {
            it.ambientType = if (local) "local-init" else "remote-init"
            it.ambientRole = if (local) "viewed-to" else "viewing"
            it.mayRelease = false // until the 200 (OK) carries the release capability
        }, Commencement.FORCED)
    }

    /** Ask the server to start ([start]) or end another participant's transmission in the call (TS 24.581 §9.2.22–9.2.25). */
    suspend fun remoteTransmission(user: String, start: Boolean, call: VideoCall? = active) {
        val media = call?.media?.takeIf { it.isStarted } ?: throw CallError("no established video call")
        if (!call.transmissionControl) throw CallError("the call has no transmission control")
        media.control.remote(user, start)
    }

    /** Debug builds: name the next PCK's receiver KMS as this URI, to see the server's KMS Redirect Response. */
    @Volatile var mislabelNextPckKms: String? = null

    /** A 488 with a KMS Redirect Response (TS 33.180 §5.2.8.2.5): the receiver KMS chosen, to key the call again to. */
    private class KmsRedirected(val kms: String) : Exception("KMS redirect to $kms")

    /**
     * Originate [call]; on a KMS Redirect Response to its PCK (TS 33.180 §5.2.8.2.5), once, the same call again with the
     * PCK keyed to the first receiver KMS listed that this client holds the certificate of.
     */
    private suspend fun originate(call: VideoCall, commencement: Commencement?): VideoCall = try {
        originateOnce(call, commencement)
    } catch (e: KmsRedirected) {
        originateOnce(VideoCall(ids.incrementAndGet(), true, call.peer, call.transmissionControl, null, call.sessionType).also {
            it.priority = call.priority; it.priorityAsked = call.priorityAsked; it.alertAsked = call.alertAsked
            it.ambientType = call.ambientType; it.ambientRole = call.ambientRole
            it.mayRelease = call.mayRelease; it.implicitAsked = call.implicitAsked; it.pushUrl = call.pushUrl
            it.calledAlias = call.calledAlias; it.targetKms = e.kms; it.krr = call.krr
        }, commencement)
    }

    private suspend fun originateOnce(call: VideoCall, commencement: Commencement?): VideoCall {
        // The user knows nothing of a concealed ambient viewing call: a call of their own ends it (the server
        // releases it too, with call-request-initiated-by-viewed-to-client, §15.4.3).
        active?.takeIf { it.concealed }?.let { release(it, "call-request-initiated-by-viewed-to-client") }
        if (active != null) throw CallError("already in a video call")
        val transmissionControl = call.transmissionControl
        val target = call.peer
        // §10.2.2.2.1 step 11, §15.2.1.1 with TS 33.180 7.4: a protected one-to-one call's media under a PCK we
        // generate for the called MCVideo ID, offered in a=key-mgmt. The media of calls with the server itself stay
        // clear.
        // A call to an alias is keyed once the server names the user who holds it (the 300, then the call to them).
        // §22.2.2.1.1: an ad hoc group call needs <allow-adhoc-group-call-support> "true" in the service configuration.
        if (call.isAdhoc && call.rejoinUri == null && !adhocSupported()) throw CallError("ad hoc group calls are not allowed (service configuration)")
        val pck = if (protectedMedia && !call.isGroup && !call.withServer && !call.toAlias) {
            val keys = client.videoKeys ?: throw CallError("no MCVideo keys for a protected call")
            val who = target ?: throw CallError("no one to call")
            // §10.2.2.2.1 step 8 d) with §6.2.8.3.9: keyed to the KMS of the called user: the user profile's
            // <PrivateCallKMSURI> for them, else this client's own KMS; after a KMS Redirect Response, the receiver KMS
            // chosen (TS 33.180 §5.2.8.2.5).
            val (kms, source) = call.targetKms?.let { it to "kms-redirect" }
                ?: profile?.privateCallKms?.get(who)?.takeIf { it.isNotBlank() }?.let { it to "user-profile" }
                ?: (keys.ownKmsUri to "initial-configuration")
            call.kmsUri = kms; call.kmsSource = source
            if (!keys.knowsKms(kms)) throw CallError("no KMS certificate for the KMS URI of $who: $kms")
            keys.makePck(who, kms, mislabelled = mislabelNextPckKms.also { mislabelNextPckKms = null })
        } else null
        // TS 24.581 §13.3.2 2.: a call with the MCVideo server itself (recording, playback) has its transmission control under
        // the CSK too; its media stay in the clear (no PCK, no GMK).
        // A protected group or chat call's media under the group's GMK (TS 33.180 7.3).
        // An ad hoc call's GMK is the one of the preconfigured group the 2xx names (§22.2.2.1.1 2xx step 3): its offer
        // is protected ([adhocProtected]) and keyed then; transmission control under the CSK when floor control is
        // protected (TS 33.180 §9.4.2).
        val gmk = if (protectedMedia && call.isGroup && !call.isAdhoc) awaitGroupKey(call.groupId ?: throw CallError("no group")) else null
        val adhocProtected = protectedMedia && call.isAdhoc
        val protection = protection(pck?.first, localInitiator = true, gmk = gmk, call = call)
        // §15.2.2.1, §22.2.2.2.1, §22.2.5.2.1: an ambient viewing or ad hoc group call goes over a free pre-established session.
        val over = preSession.usable && (call.ambientType != null || call.isAdhoc)
        if (over) preSession.begin(call)
        _calls.value = _calls.value + call
        val (ports, bound) = (if (over) preSession.media() else bindMedia(transmissionControl)).let { (p, l) -> p to l.copy(
            // §15.2.1.1 steps 12 and 13 with §6.4: an ambient viewing offer carries "mc_implicit_request" either way: this
            // client's own request (local-init) or one to grant the viewed-to user (remote-init).
            implicitRequest = (call.sessionType == PUSH || call.sessionType == PUSH_TO_SERVER || call.ambientType != null || call.implicitAsked).let { it && transmissionControl },
            direction = when (call.ambientRole) { "viewing" -> "recvonly"; "viewed-to" -> "sendonly"; else -> "sendrecv" }) }
            .let { (p, l) -> p to l.copy(implicitForPeer = call.ambientType == "remote-init" && l.implicitRequest) }
        // A test of the called side's check (debug builds): one flipped bit in the I_MESSAGE's signature.
        val offered = pck?.second?.let { if (tamperNextPck) { tamperNextPck = false; tamper(it) } else it }
        val keyed = if (pck != null) bound.copy(protected = true, keyMgmt = offered) else if (gmk != null || adhocProtected) bound.copy(protected = true) else bound
        // TS 24.581 §14.2.4: "mc_granted" in the initial offer only, with this client's own implicit request
        // (mcvideo.offer_granted); §14.5: never in a later offer (the media keep the offer without it).
        val local = keyed.copy(granted = config.offerGranted && keyed.ownImplicitRequest && !over)
        val media = newMedia(call, ports, keyed)
        media.keepPorts = over
        media.protection = protection
        pck?.let { call.pckId = it.first.csbId; event("call ${call.id}: PCK %08x for $target".format(it.first.csbId)) }
        call.media = media
        var referred = false
        try {
            // §22.2.5.1.1 and §9.2.1.2.4.1: a re-join goes to the session identity; otherwise to the MCVideo PSI.
            val requestUri = call.rejoinUri ?: config.psi
            val request = ua.newRequest("INVITE", requestUri, NameAddr(requestUri))
            commonHeaders(request, initialInvite = true)
            request.headers.add("Session-Expires", "1800").add("Min-SE", "90")
                .add("Accept", InviteAccept.of(McvideoInfo.CONTENT_TYPE))
            when (commencement) {
                Commencement.AUTOMATIC -> request.headers.add("Answer-Mode", "Auto")
                Commencement.MANUAL -> request.headers.add("Answer-Mode", "Manual")
                Commencement.FORCED -> request.headers.add("Priv-Answer-Mode", "Auto")
                null -> Unit
            }
            // §20: the alias this user presents (the reference client's mcvideo-fa use), the call to an alias, and the
            // alias called once the server selected its MCVideo ID.
            val presented = client.aliasesOf(McService.MCVIDEO).value.inUse.takeIf { !call.withServer }
            call.callingAlias = presented
            if (call.toAlias) call.calledAlias = target
            val aliasCalled = call.calledAlias.takeIf { !call.toAlias }
            // §6.2.8.1.9 1): no imminent peril request while the group's emergency state is in progress; the call goes at its priority.
            if (call.priority == "imminent" && call.priorityGroup?.let { McvideoPriority.imminentIndicated(groupStore.of(it)) } == false) {
                event("call ${call.id}: ${call.groupId} is in its emergency state: no imminent peril request")
                call.priority = "normal"
            }
            val resource = callResourcePriority(call)
            // §6.2.8.1.1 2), 3), §6.2.8.3.2 3), 4): the <alert-ind> of an emergency call, and the report of its alert.
            val (alertInd, alertReport) = if (call.priority == "emergency" && !call.isAdhoc) callAlert(call, call.alertAsked) else null to null
            val info = priorityInfo(if (call.isAdhoc) McvideoInfo(sessionType = ADHOC, requestUri = call.groupId, clientId = client.config.clientId,
                    // §22.2.2.1.1 steps 10 b), 12: the ad hoc group when known (a re-join), the criteria when asked.
                    functionalAlias = presented, participantCriteria = call.adhocCriteria,
                    // §22.2.2.1.1 step 10 d) iii): end-to-end security for a protected ad hoc call.
                    endToEndSecurity = org.openmcx.client.mcptt.AdhocSecurity.requested(adhocProtected))
                else if (call.isGroup) McvideoInfo(sessionType = call.sessionType, requestUri = call.groupId, clientId = client.config.clientId,
                    functionalAlias = presented)
                else McvideoInfo(sessionType = call.sessionType, callingUserId = config.userId, clientId = client.config.clientId,
                    videoPullUrl = if (call.sessionType == PULL_FROM_SERVER) call.pushUrl else null, ambientViewingType = call.ambientType,
                    functionalAlias = presented, callToFunctionalAlias = if (call.toAlias) true else null, calledFunctionalAlias = aliasCalled), call.priority, alertInd)
            resource?.let { request.headers.add("Resource-Priority", it) }
            val parts = mutableListOf(Part("application/sdp", McvideoSdp.offer(local, call.origin).toByteArray()), Part(McvideoInfo.CONTENT_TYPE, info.encode().toByteArray()))
            // A call with the server names nobody (§13.2.2.4, §12.2.2.4).
            if (!call.isGroup && !call.withServer) parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(listOfNotNull(target)).toByteArray())
            // §22.2.2.1.1 step 11: the MCVideo users to call (RFC 5366).
            if (call.isAdhoc && call.adhocTargets.isNotEmpty()) parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(call.adhocTargets).toByteArray())
            alertReport?.let { parts += Part(EmergencyLocation.CONTENT_TYPE, it.toByteArray()) }
            val (contentType, body) = Multipart.encode(parts)
            request.headers.add("Content-Type", contentType)
            if (call.priority != "normal") requested(call, emergency = call.priority == "emergency", alert = alertInd == true)
            val invite = SipRequest(request.method, request.uri, request.headers, body)
            if (!over) call.invite = invite
            event("call ${call.id}: " + if (call.isAdhoc) "ad hoc group video call${call.rejoinUri?.let { " re-joining $it" } ?: ""} to ${call.adhocTargets.ifEmpty { listOfNotNull(call.adhocCriteria) }}"
                else if (call.isGroup) "${call.sessionType} group video call on ${call.groupId}"
                else if (call.ambientType != null) "${call.ambientType} ambient viewing call to $target"
                else "private video call to $target${if (transmissionControl) "" else " without transmission control"}")
            val response = if (over) preSession.refer(call, info, local, resource) else ua.send(invite, provisional = { r ->
                if (r.status == 180 || r.status == 183) { call.state = "ringing"; changed(call) }
            })
            val sent = ua.lastSent[invite.callId] ?: invite
            if (!over) call.invite = sent
            // §22.2.2.2.1, §6.2.8.1.24: over the session the server's re-INVITE grants an ad hoc call's priority, not the REFER's 2xx.
            if (!over || !response.isSuccess) answered(call, response.status, response.headers["Warning"], alertInd == true)
            if (call.toAlias && response.status == 300) {
                val redirect = Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }
                    ?.let { McvideoInfo.parse(it.text) }
                val selected = redirect?.requestUri ?: throw CallError("functional alias redirect without an MCVideo ID")
                event("call ${call.id}: functional alias ${redirect.calledFunctionalAlias ?: target} is $selected")
                throw AliasRedirect(selected, redirect.calledFunctionalAlias)
            }
            // TS 33.180 §5.2.8.2.5: a KMS Redirect Response to our PCK: key it again to a receiver KMS we know, once.
            if (response.status == 488 && call.pckId != null && call.targetKms == null) KmsRedirect.of(response.contentType, response.body)?.let { krr ->
                call.krr = krr
                val chosen = krr.choose { client.videoKeys?.knowsKms(it) == true }
                event("call ${call.id}: KMS Redirect Response from ${krr.creator}: receiver KMSs ${krr.receiverList}, chosen $chosen")
                throw if (chosen != null) KmsRedirected(chosen) else CallError("KMS Redirect Response: no acceptable receiver KMS", 488)
            }
            if (!response.isSuccess) {
                val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
                // 480 after ringing, without a decline (warning 110), is the callee's no-answer timeout: report it as one.
                val unanswered = response.status == 480 && call.state == "ringing" && "110" !in warning
                throw CallError("${response.status} ${response.reason}$warning${if (unanswered) " (not answered)" else ""}",
                    if (unanswered) 408 else response.status)
            }
            call.sessionUri = response.headers["Contact"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() }
            if (over) {
                referred = true
                if (call.state == "released") throw CallError("released")
            } else {
                val dialog = Dialog.fromResponse(sent, response)
                call.dialog = dialog
                ua.ack(dialog, sent)
            }
            // A call over the session has the session's media (TS 24.281 §6.3.2.1.4).
            val remote = if (over) preSession.remote ?: throw CallError("the pre-established session ended")
                else McvideoSdp.remote(Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == "application/sdp" }?.text
                    ?: throw CallError("200 without SDP"))
            // §22.2.2.1.1, on the 2xx: the ad hoc group's identity in <mcvideo-calling-group-id>; and the priority state
            // the server confirms (§6.2.8.1.20).
            val answeredInfo = Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }
                ?.let { runCatching { McvideoInfo.parse(it.text) }.getOrNull() }
            answeredInfo?.let { answered ->
                    if (call.isAdhoc) answered.callingGroupId?.let { call.groupId = it }
                }
            // §22.2.2.1.1 2xx step 3: a protected ad hoc call's media under the GMK of the <preconfigured-group-id>;
            // without it, or without that GMK, the call cannot be keyed and ends.
            if (adhocProtected) when (val keying = org.openmcx.client.mcptt.AdhocSecurity.keying(remote.protected, answeredInfo?.preconfiguredGroupId)) {
                is org.openmcx.client.mcptt.AdhocSecurity.Keying.Group -> {
                    call.securityGroup = keying.group
                    val key = try { adhocGroupKey(keying.group) } catch (e: CallError) { throw CallError("no GMK of the ad hoc call's preconfigured group ${keying.group}") }
                    media.protection = protection(null, localInitiator = true, gmk = key, call = call)
                    event("call ${call.id}: ad hoc call keyed with the GMK %08x of ${keying.group}".format(key.csbId))
                }
                is org.openmcx.client.mcptt.AdhocSecurity.Keying.Refused -> throw CallError(keying.reason)
                org.openmcx.client.mcptt.AdhocSecurity.Keying.Clear -> Unit
            }
            if (remote.transmissionControl != transmissionControl) throw CallError("transmission control not negotiated as offered")
            if (remote.protected != local.protected) throw CallError("media protection not negotiated as offered")
            // TS 24.581 §12.1.2.2 NOTE 3: "mc_granted" in the answer to our offer with it grants the implicit request;
            // §14.4: in an answer to an offer without it, discarded.
            call.grantedBySdp = local.granted && remote.granted && remote.implicitRequest
            call.negotiatedPriority = TransmissionPriority.negotiated(false, local.priority, remote.priority)
            call.negotiatedReceptionPriority = TransmissionPriority.negotiated(false, local.receptionPriority, remote.receptionPriority)
            startMedia(call, media, remote, McvideoSdp.VIDEO_PT)
            if (call.grantedBySdp) note(call, "granted in the 200 (OK)")
            if (call.ambientType != null) call.mayRelease = releaseCapability(response.headers.values("Feature-Caps"))
            call.state = "established"
            call.sessionExpires = response.headers["Session-Expires"]?.substringBefore(';')?.trim()?.toIntOrNull() ?: 0
            val refresher = response.headers["Session-Expires"]?.substringAfter("refresher=", "")?.substringBefore(';')?.trim()
            if (call.sessionExpires > 0 && refresher != "uas") startRefresh(call)
            event("call ${call.id}: established")
            changed(call)
            if (call.isGroup) scope.launch { subscribeConference(call) }
            return call
        } catch (e: Exception) {
            // The server has the call over the session, this client not: it is left (§6.2.5.2).
            if (referred) scope.launch { preSession.leave(call) }
            release(call, e.message ?: "failed")
            throw e
        }
    }

    // Terminating calls (§10.2.2.2.2).

    private fun isMcvideo(request: SipRequest) =
        request.headers["P-Asserted-Service"]?.trim() == Icsi.MCVIDEO ||
            request.headers.values("Accept-Contact").any { it.contains(Icsi.encoded(Icsi.MCVIDEO)) } ||
            request.contentType?.let { ct -> Multipart.parse(ct, request.body).any { it.mediaType == McvideoInfo.CONTENT_TYPE } } == true

    override suspend fun handle(tx: ServerTransaction): Boolean {
        val request = tx.request
        if (preSession.handle(tx)) return true
        if (request.method == "MESSAGE" && isMcvideo(request) && (groupSelection.handle(tx) || regroups.handle(tx) || receiveRedirection(tx) || receiveAlert(tx))) return true
        if (request.method == "NOTIFY" && request.headers["Event"]?.substringBefore(';')?.trim() == "xcap-diff") {
            val group = keySubscriptions.group(request.callId) ?: return false
            keyNotify(group, tx)
            return true
        }
        if (request.method == "NOTIFY" && request.headers["Event"]?.substringBefore(';')?.trim() == GroupDynamicData.EVENT) {
            val group = gddCallIds[request.callId] ?: return false
            tx.respond(200)
            gddNotify(group, request)
            return true
        }
        if (request.method == "NOTIFY" && request.headers["Event"]?.substringBefore(';')?.trim() == "conference") {
            // RFC 6665 §4.1.2.3: the NOTIFY that ends a subscription we ended with the call is answered too.
            if (request.callId in endedConferences) { tx.respond(200); return true }
            val call = _calls.value.firstOrNull { it.conferenceCallId == request.callId } ?: return false
            tx.respond(200)
            conferenceNotify(call, request)
            return true
        }
        val call = _calls.value.firstOrNull { it.dialog?.callId == request.callId || it.invite?.callId == request.callId }
        if (call == null && (request.method != "INVITE" || !isMcvideo(request))) return false
        when (request.method) {
            "INVITE" -> if (call == null) incoming(tx) else reinvite(call, tx)
            "UPDATE" -> tx.respond(200, extra = sessionTimerHeaders(request))
            "BYE" -> {
                tx.respond(200)
                event("call ${call!!.id}: released by the server")
                // §15.4.3: the viewing user of an ambient viewing call is told why.
                val reason = Multipart.parse(request.contentType, request.body).firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }
                    ?.let { runCatching { McvideoInfo.parse(it.text).releaseReason }.getOrNull() }
                call.ending = AdhocPriorityTransitions.Release.BY_SERVER
                release(call, reason ?: request.headers["Reason"] ?: "released by the server")
            }
            "INFO" -> {
                tx.respond(200)
                // The server announces a changed call state (emergency, imminent peril) in the call (§6.2.8.1), or,
                // in the g.3gpp.mcvideo-info package, where it saved a push to it (§13.2.3.2.3).
                val info = Multipart.parse(request.contentType, request.body).firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }
                    ?.let { runCatching { McvideoInfo.parse(it.text) }.getOrNull() }
                if (info?.videoPushUrl != null && call!!.sessionType == PUSH_TO_SERVER) {
                    call.pushUrl = info.videoPushUrl
                    _recordings.value = (_recordings.value + info.videoPushUrl).distinct().takeLast(20)
                    note(call, "recorded at ${info.videoPushUrl}")
                } else info?.let {
                    // §6.2.8.1.13: the INFO of a priority group call settles a pending alert, and an imminent peril request
                    // the group's emergency state took over; §6.2.8.3.7: a private call's pending alert.
                    moveCallGroup(call!!, "INFO (§6.2.8.1.13)") { s ->
                        Step(PriorityTransitions.groupInfo(s, it.emergency, it.imminentPeril, it.alert, call.originatedBySent)) }
                    movePrivate(call, "INFO (§6.2.8.3.7)") { s -> Step(PriorityTransitions.privateInfo(s, it.alert)) }
                    notePriority(call, it)
                }
            }
            "MESSAGE", "NOTIFY" -> tx.respond(200)
            else -> return false
        }
        return true
    }

    private suspend fun incoming(tx: ServerTransaction) {
        val request = tx.request
        val parts = Multipart.parse(request.contentType, request.body)
        val info = parts.firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }?.let { McvideoInfo.parse(it.text) }
        val sdp = parts.firstOrNull { it.mediaType == "application/sdp" }?.text
        if (info == null || sdp == null) { tx.respond(400, "Bad Request"); return }
        val sessionType = info.sessionType ?: "private"
        if (sessionType !in setOf("private", "prearranged", "chat", ADHOC, PUSH, PULL, AMBIENT)) { tx.respond(488); event("$sessionType video calls are not supported"); return }
        if (active != null) {
            val (status, warning) = busyRefusal(sessionType, profile?.allows("allow-failure-restriction") == true)
            tx.respond(status, extra = listOfNotNull(warning?.let { "Warning" to "399 ${ua.sentBy} \"$it\"" }))
            return
        }
        val remote = try { McvideoSdp.remote(sdp) } catch (e: SdpNegotiationError) { event("offer refused: ${e.message}"); tx.respond(488); return }
        // One-to-one calls (private, push, pull, ambient viewing) name no group, even with a request URI in the info.
        val group = if (sessionType in ONE_TO_ONE) null else info.callingGroupId ?: info.requestUri
        val call = VideoCall(ids.incrementAndGet(), false, info.callingUserId, remote.transmissionControl, group, sessionType)
        call.callingAlias = info.functionalAlias
        call.calledAlias = info.calledFunctionalAlias
        if (sessionType == AMBIENT) {
            // §15.2.1.2 steps 7 and 10: the type and our role; we may release only with the release capability.
            call.ambientType = info.ambientViewingType ?: "remote-init"
            call.ambientRole = if (call.ambientType == "remote-init") "viewed-to" else "viewing"
            call.mayRelease = releaseCapability(request.headers.values("Feature-Caps"))
            // Step 8: no indication of the progress of the call.
            call.nullAlert = request.headers["Alert-Info"]?.trim() == "<file:///dev/null>"
        }
        // §10.2.2.2.2 with TS 33.180 7.4: a protected one-to-one offer carries the caller's PCK, which must
        // authenticate as from the calling MCVideo ID; otherwise 488 with warning 136.
        var pck: KeyMessage? = null
        var gmk: KeyMessage? = null
        if (remote.protected) {
            if (group != null && sessionType != ADHOC) {
                gmk = runCatching { awaitGroupKey(group) }.getOrNull()
                if (gmk == null) { tx.respond(488); event("protected call on $group without its group key"); return }
            } else if (sessionType == ADHOC) {
                // §22.2.2.1.2 step 8: the GMK of the preconfigured group named in <preconfigured-group-id> (TS 33.180
                // §5.7); a protected ad hoc call without it cannot be keyed (488, as the Linux client).
                when (val keying = org.openmcx.client.mcptt.AdhocSecurity.keying(true, info.preconfiguredGroupId)) {
                    is org.openmcx.client.mcptt.AdhocSecurity.Keying.Group -> {
                        gmk = runCatching { adhocGroupKey(keying.group) }.getOrNull()
                        if (gmk == null) { tx.respond(488); event("protected ad hoc call on $group: no GMK of ${keying.group}"); return }
                        call.securityGroup = keying.group
                    }
                    is org.openmcx.client.mcptt.AdhocSecurity.Keying.Refused -> { tx.respond(488); event("protected ad hoc call on $group: ${keying.reason}"); return }
                    org.openmcx.client.mcptt.AdhocSecurity.Keying.Clear -> Unit
                }
            } else try {
                val keys = client.videoKeys ?: throw CallError("no MCVideo keys")
                pck = keys.acceptPck(info.callingUserId ?: throw CallError("no caller"), remote.keyMgmt ?: throw CallError("protected call without a PCK"))
            } catch (e: Exception) {
                event("call from ${info.callingUserId}: PCK refused: ${e.message}")
                tx.respond(488, extra = listOf("Warning" to "399 ${ua.sentBy} \"136 authentication of the MIKEY-SAKE I_MESSAGE failed\""))
                return
            }
        }
        notePriority(call, info)
        noteAlert(call, info)
        call.incoming = tx
        call.invite = request
        _calls.value = _calls.value + call
        event("call ${call.id}: incoming ${if (group != null) "$sessionType group video call on $group from"
            else if (call.ambientType != null) "${call.ambientType} ambient viewing call from" else "private video call from"} ${info.callingUserId}")
        val manual = when {
            call.ambientType != null -> false // §15.2.1.2 step 6: always answered automatically
            // RFC 5373 §2: the token before any parameter ("Auto;require").
            answerModeToken(request.headers["Priv-Answer-Mode"]) == "auto" -> false
            // §10.2.2.2.2 8) c): "Manual" as for Answer-Mode "Manual".
            answerModeToken(request.headers["Priv-Answer-Mode"]) == "manual" && sessionType in ONE_TO_ONE -> true
            answerModeToken(request.headers["Answer-Mode"]) == "manual" -> true
            // §9.2.1.2.1.2 7), 8) and §22.2.2.1.2 10), 11): a group or ad hoc group call's Answer-Mode decides its
            // commencement mode; "Auto" with the service setting manual is answered automatically, this client allowing
            // it (7) b), 10) b)), as "Manual" with the setting automatic is answered manually (8) b), 11) b)). The
            // server's Answer-Mode is the setting this client published (TS 24.281 §7.2.3).
            answerModeToken(request.headers["Answer-Mode"]) == "auto" -> sessionType in ONE_TO_ONE && answerMode == "manual"
            else -> answerMode == "manual"
        }
        if (!call.hidden) listener?.incoming(call)
        if (manual) {
            tx.respond(180, extra = listOf("Require" to "timer", "Contact" to client.sessionContact(McService.MCVIDEO)))
            call.state = "ringing"
            changed(call)
            val decision = withTimeoutOrNull(MANUAL_ANSWER_MS) {
                select<Boolean?> { call.answered.onAwait { it }; tx.cancelled.onAwait { null } }
            }
            when (decision) {
                true -> Unit
                false -> {
                    tx.respond(480, extra = listOf("Warning" to "399 ${ua.sentBy} \"110 user declined the call invitation\""))
                    release(call, "declined"); return
                }
                null -> { if (!tx.finalSent) tx.respond(480); release(call, if (tx.cancelled.isCompleted) "cancelled" else "not answered"); return }
            }
        }
        // A pulled user transmits at once: its answer requests the transmission implicitly (§12.2.2.2 step 1); so does
        // the viewed-to user of a remotely initiated ambient viewing call (§15.2.1.1 step 13).
        // TS 24.281 §15.2.1.2 step 7: an ambient viewing call's media go one way, from the viewed-to user to the viewing
        // user (§15.2.1.1: the originator's offer is "recvonly" or "sendonly" by its role, RFC 3264 §6.1).
        val direction = McvideoSdp.answerDirection(remote.direction, receiveOnly = sessionType == PUSH || call.ambientRole == "viewing",
            sendOnly = call.ambientRole == "viewed-to")
        // RFC 3891 with §6.2.3.1.1 6): an INVITE replacing the pre-established session is answered with the session's media.
        val replaces = request.headers["Replaces"]
        val replaced = replaces?.let { preSession.handOver(it) }
        val (ports, local) = try {
            replaced?.let { (p, l) -> p to l.copy(implicitRequest = (sessionType == PULL || call.concealed) && remote.transmissionControl,
                direction = direction, protected = remote.protected) }
                ?: bindMedia(remote.transmissionControl, implicitRequest = sessionType == PULL || call.concealed,
                direction = direction).let { (p, l) -> p to l.copy(protected = remote.protected) }
        } catch (e: Exception) {
            tx.respond(480); release(call, "no media ports"); return
        }
        val media = newMedia(call, ports, local)
        media.protection = try {
            // An ad hoc group call: the preconfigured group's GMK when protected, transmission control under the CSK.
            protection(pck, localInitiator = false, gmk = gmk, call = call)
        } catch (e: CallError) {
            tx.respond(480); ports.close(); release(call, e.message ?: "no keys")
            if (replaced != null) preSession.replacedBy(replaces)
            return
        }
        pck?.let { call.pckId = it.csbId; event("call ${call.id}: PCK %08x from ${info.callingUserId}".format(it.csbId)) }
        call.media = media
        val offered = request.headers["Session-Expires"]?.substringBefore(';')?.trim()?.toIntOrNull() ?: 90
        call.sessionExpires = offered
        val response = tx.response(200, body = McvideoSdp.answer(remote, local, call.origin).toByteArray(), contentType = "application/sdp", extra = listOf(
            "Contact" to client.sessionContact(McService.MCVIDEO), "Require" to "timer", "Supported" to "timer",
            "Session-Expires" to "$offered;refresher=uas", "Allow" to ALLOW))
        call.dialog = Dialog.fromRequest(request, tx.localTag)
        call.sessionUri = request.headers["Contact"]?.let { runCatching { NameAddr.parse(it).uri }.getOrNull() }
        // TS 24.581 §14.3.3: as answerer the offered maxima are returned, and so negotiated.
        call.negotiatedPriority = TransmissionPriority.negotiated(true, null, remote.priority)
        call.negotiatedReceptionPriority = TransmissionPriority.negotiated(true, null, remote.receptionPriority)
        // The session's media: its transmission control streams go on (RFC 3711 section 3.4).
        if (replaced != null) preSession.mediaStarts(media)
        startMedia(call, media, remote, remote.videoPayloadType)
        tx.send(response)
        call.state = "established"
        startRefresh(call)
        event("call ${call.id}: answered")
        changed(call)
        // §6.2.3.1.1 9): the session replaced is released.
        if (replaced != null) scope.launch { preSession.replacedBy(replaces) }
        if (call.isGroup) scope.launch { subscribeConference(call) }
    }

    /** SUBSCRIBE to the session's conference event package (§9.2.3.1): who is in the group call. */
    private suspend fun subscribeConference(call: VideoCall) {
        val uri = call.sessionUri ?: run { event("call ${call.id}: no session URI to subscribe to"); return }
        val request = ua.newRequest("SUBSCRIBE", uri, NameAddr(uri))
        commonHeaders(request)
        request.headers.add("Event", "conference").add("Accept", ConferenceInfo.CONTENT_TYPE).add("Expires", "4294967295")
            .add("Content-Type", McvideoInfo.CONTENT_TYPE)
        val info = McvideoInfo(requestUri = call.groupId, clientId = client.config.clientId)
        val subscribe = SipRequest(request.method, request.uri, request.headers, info.encode().toByteArray())
        call.conferenceCallId = subscribe.callId
        val response = runCatching { ua.send(subscribe) }.getOrNull()
        event("call ${call.id}: conference subscription ${response?.status}")
        if (response == null || !response.isSuccess) { call.conferenceCallId = null; return }
        call.conference = Dialog.fromResponse(ua.lastSent[subscribe.callId] ?: subscribe, response)
    }

    /** RFC 6665 §4.1.2.2: refresh the conference subscription in its dialog; the NOTIFY after it has the full state. */
    private suspend fun refreshConference(call: VideoCall) {
        val dialog = call.conference ?: return
        val request = ua.inDialog(dialog, "SUBSCRIBE")
        request.headers.add("Contact", client.contactFor(McService.MCVIDEO)).add("Event", "conference")
            .add("Accept", ConferenceInfo.CONTENT_TYPE).add("Expires", "4294967295")
            .add("Content-Type", McvideoInfo.CONTENT_TYPE)
        val refresh = SipRequest(request.method, request.uri, request.headers,
            McvideoInfo(requestUri = call.groupId, clientId = client.config.clientId).encode().toByteArray())
        event("call ${call.id}: conference subscription refreshed ${runCatching { ua.send(refresh, dialog) }.getOrNull()?.status}")
    }

    /** A conference NOTIFY (RFC 4575): update the call's participants. */
    private fun conferenceNotify(call: VideoCall, request: SipRequest) {
        for (part in Multipart.parse(request.contentType, request.body)) {
            if (part.mediaType != ConferenceInfo.CONTENT_TYPE) continue
            val info = runCatching { ConferenceInfo.parse(part.text) }.getOrElse { event("call ${call.id}: bad conference-info: ${it.message}"); continue }
            if (!info.follows(call.conferenceVersion)) {
                // RFC 4575 §4.6: a partial notification after a gap; the subscription refreshed brings the full state.
                if (!info.full && !info.deleted && (call.conferenceVersion ?: -1) < info.version) scope.launch { refreshConference(call) }
                continue
            }
            call.conferenceVersion = info.version
            call.participants = info.applyTo(call.participants)
        }
        if (request.headers["Subscription-State"]?.startsWith("terminated") == true) { call.conference = null; call.conferenceCallId = null }
        event("call ${call.id}: participants ${call.participants.keys}")
        changed(call)
    }

    private suspend fun reinvite(call: VideoCall, tx: ServerTransaction) {
        val media = call.media ?: run { tx.respond(491); return }
        val parts = Multipart.parse(tx.request.contentType, tx.request.body)
        parts.firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }?.let { runCatching { McvideoInfo.parse(it.text) }.getOrNull() }
            ?.let { notePriority(call, it); noteAlert(call, it) }
        val sdp = parts.firstOrNull { it.mediaType == "application/sdp" }?.text
        val remote = sdp?.let { runCatching { McvideoSdp.remote(it) }.getOrNull() }
        val answer = remote?.let { McvideoSdp.answer(it, media.local.copy(keyMgmt = null, granted = false), call.origin) }
        tx.respond(200, body = answer?.toByteArray() ?: ByteArray(0), contentType = answer?.let { "application/sdp" },
            extra = sessionTimerHeaders(tx.request))
    }

    // Emergency alerts (§11.2).

    /** §6.2.9.1 2) c): the alert's Emergency report as the location configuration asks for it (LocationClient). */
    @Volatile var emergencyReport: (() -> String?)? = null
    /** §6.2.9.1 2) d): where this UE is, for the alert of an emergency call. */
    @Volatile var alertLocation: (() -> EmergencyLocation?)? = null

    /** The cancellations awaiting the server's receipt (§11.2.1.2), by group: the other user whose alert it names, or "" for this user's. */
    private val alertCancels = java.util.concurrent.ConcurrentHashMap<String, String>()

    /**
     * §11.2.1.1 4) a) i): the group of an emergency alert the user profile's <EmergencyAlert> sets: its "DedicatedGroup",
     * or its "UseCurrentlySelectedGroup" entry when no group is [selected]; null when the selected group is the target.
     */
    fun alertTarget(selected: String?): String? {
        val found = profile?.targets?.get(McvideoProfile.GROUP_EMERGENCY_ALERT) ?: return null
        return found.uri?.takeIf { found.entryInfo == "DedicatedGroup" || (found.entryInfo == "UseCurrentlySelectedGroup" && selected == null) }
    }

    /**
     * Raise ([on], with where this UE is) or cancel this user's emergency alert on [group]: a MESSAGE
     * to the MCVideo PSI (§11.2.1.1); the server tells the group's other affiliated members. A cancellation ends with the
     * server's receipt (§11.2.1.2); with [cancelEmergency] it asks for the group's emergency state to end too (5)).
     */
    suspend fun sendAlert(group: String = groupSelection.selected ?: throw CallError("no MCVideo group"), on: Boolean,
                          location: EmergencyLocation? = null, originatedBy: String? = null, cancelEmergency: Boolean = false) {
        require(!cancelEmergency || !on) { "only a cancellation cancels the group's emergency state" }
        require(originatedBy == null || !on) { "only a cancellation names another user's alert" }
        // §11.2.1.1 5), 6): the <Report> with the location information configured for the emergency alert trigger, else the
        // coordinate; the alert needs the one or the other.
        val report = if (on) emergencyReport?.invoke() ?: location?.encode()
            ?: throw CallError("an emergency alert needs this phone's location") else null
        // §11.2.1.1 p1 1), 2): no alert on a group whose document says <preconfigured-group-use-only>: the user is told
        // and nothing is sent (the cancellation has no such condition). A document not read leaves it to the server.
        if (on && (client.groupDocuments[group] ?: runCatching { client.refreshGroupDocument(group) }.getOrNull())?.preconfiguredUseOnly == true)
            throw CallError("emergency alerts are not allowed on the preconfigured group $group")
        // §6.2.8.1.6 (11.2.1.1 "if this is an authorised request"): the alert and its cancellation.
        authorise {
            if (on) {
                requireRight(it, "allow-activate-emergency-alert", "emergency alert")
                requireTarget(it, McvideoProfile.GROUP_EMERGENCY_ALERT, group, "emergency alert", ::groupAllowsAlert)
            } else requireRight(it, "allow-cancel-emergency-alert", "emergency alert cancellation")
        }
        // §11.2.1.2 5): the emergency state's cancellation only when authorised (§6.2.8.1.7); the alert's goes without it.
        val emergencyInd = if (cancelEmergency && try {
                authorise { requireRight(it, "allow-cancel-group-emergency", "in-progress emergency group state cancellation") }; true
            } catch (_: McvideoAuthorisation.NotAuthorised) { false }) false else null
        val request = ua.newRequest("MESSAGE", config.psi, NameAddr(config.psi))
        request.headers.add("Accept-Contact", "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCVIDEO)}\";require;explicit")
            .add("Accept-Contact", "*;+g.3gpp.mcvideo;require;explicit")
            .add("P-Preferred-Service", Icsi.MCVIDEO)
        // An authorised user cancels another member's alert by naming its originator (§11.2.1.2).
        // §11.2.1.1 4) d), §11.2.1.2 4) d): the active functional alias the user uses, if any.
        val alias = client.aliasesOf(McService.MCVIDEO).value.let { s -> s.inUse?.takeIf { it in s.active } }
        val info = McvideoInfo(requestUri = group, clientId = client.config.clientId, emergency = emergencyInd, alert = on,
            originatedBy = originatedBy, functionalAlias = alias)
        val parts = mutableListOf(Part(McvideoInfo.CONTENT_TYPE, info.encode().toByteArray()))
        if (report != null) parts += Part(EmergencyLocation.CONTENT_TYPE, report.toByteArray())
        val (contentType, body) = Multipart.encode(parts)
        request.headers.add("Content-Type", contentType)
        if (!on) alertCancels[group] = originatedBy ?: ""
        // §11.2.1.1 7), 8): the MCVideo emergency state set, "MVEA 2"; §11.2.1.2 7): "MVEA 4" for this user's own alert.
        if (originatedBy == null) moveGroup(group, if (on) "alert sent (§11.2.1.1)" else "alert cancel sent (§11.2.1.2)") {
            if (on) PriorityTransitions.alertRequested(it) else McvideoPriority.alertCancelRequested(it) }
        // §11.2.1.1: 2xx "MVEA 3", 4xx to 6xx "MVEA 1"; §11.2.1.2: 4xx to 6xx back to "MVEA 3", its 2xx changes nothing.
        fun answered(status: Int, alert: Boolean?) {
            if (!on && status >= 300) alertCancels.remove(group)
            if (originatedBy == null && (on || status >= 300)) moveGroup(group, "alert ${if (on) "" else "cancel "}answered $status") {
                if (on) Step(PriorityTransitions.alertAnswered(it, status)) else McvideoPriority.alertCancelRefused(it, alert) }
        }
        val response = try { ua.send(SipRequest(request.method, request.uri, request.headers, body)) }
            catch (e: Exception) { answered(408, null); throw e }
        answered(response.status, infoOf(response)?.alert)
        if (!response.isSuccess) {
            val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
            throw CallError("${response.status} ${response.reason}$warning", response.status)
        }
        event("emergency alert on $group ${if (on) "raised at ${location?.latitude}, ${location?.longitude}" else "cancel sent"}: ${response.status}")
    }

    /**
     * Another member's alert or its cancellation, or a group's emergency or imminent peril state notification, from the
     * server (§11.2.1.3, §9.2.5.2.2); false when [tx] is neither.
     */
    /**
     * TS 24.281 §22.2.7.1: a "SIP MESSAGE request with notification of ad hoc group call redirection" (§6.2.0.1: <anyExt>
     * with <forwarding-reason> "migrated", §6.3.3.1.25): the user notified (step 1) and the MESSAGE answered 200 (OK)
     * (step 2). False for any other MESSAGE.
     */
    private suspend fun receiveRedirection(tx: ServerTransaction): Boolean {
        val info = Multipart.parse(tx.request.contentType, tx.request.body).firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }
            ?.let { runCatching { McvideoInfo.parse(it.text) }.getOrNull() } ?: return false
        if (info.forwardingReason != "migrated") return false
        tx.respond(200)
        val group = info.callingGroupId
        val inCall = active?.let { it.isAdhoc && group != null && it.groupId == group } == true
        _redirections.value = (_redirections.value + AdhocRedirection(group, info.partnerId, info.primaryId, inCall)).takeLast(20)
        event("ad hoc group call ${group ?: ""} redirected: ${info.primaryId} migrated, now ${info.partnerId}")
        active?.takeIf { inCall }?.let { note(it, "redirected: ${info.primaryId} now ${info.partnerId}") }
        return true
    }

    private suspend fun receiveAlert(tx: ServerTransaction): Boolean {
        val request = tx.request
        val parts = Multipart.parse(request.contentType, request.body)
        val info = parts.firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }?.let { runCatching { McvideoInfo.parse(it.text) }.getOrNull() }
        if (info == null) return false
        val group = info.callingGroupId ?: info.requestUri
        if (info.alertReceived == true && info.alert != null) { receiveReceipt(tx, info, group); return true }
        val notice = group != null && (info.emergency != null || info.imminentPeril != null)
        if (info.alert == null && !notice) return false
        // §11.2.1.3 3) to 6) and §9.2.5.2.2: the group's emergency or imminent peril state, or its cancellation, with or
        // without an alert; answered 200 (OK) (steps 7, 8).
        fun groupNotified() {
            if (!notice) return
            info.emergency?.let { event("emergency ${if (it) "in progress" else "cancelled"} on $group by ${info.callingUserId}") }
            info.imminentPeril?.let { event("imminent peril ${if (it) "in progress" else "cancelled"} on $group by ${info.callingUserId}") }
            moveGroup(group!!, "notified (§11.2.1.3)", info.callingUserId) { McvideoPriority.notified(it, info.emergency, info.imminentPeril) }
        }
        val on = info.alert ?: run { tx.respond(200); groupNotified(); return true }
        // The alert's originator: named in originated-by when an authorised user cancelled someone else's.
        val user = info.originatedBy ?: info.callingUserId ?: run { tx.respond(400, "Bad Request"); return true }
        val location = parts.firstOrNull { it.mediaType == EmergencyLocation.CONTENT_TYPE }?.let { runCatching { EmergencyLocation.parse(it.text) }.getOrNull() }
        tx.respond(200)
        groupNotified()
        if (user == config.userId) {
            // About our own alert: it is active, or someone authorised has cancelled it. A cancellation ends the emergency
            // state (annex G.1); an alert only reported does not set it.
            if (group != null) moveGroup(group, if (on) "alert reported" else "alert cancelled (§11.2.1.3 2) b))") {
                if (on) Step(it.copy(mea = Mea.INITIATED)) else McvideoPriority.notified(it, null, null, ownAlertCancelled = true) }
            event("own emergency alert on $group ${if (on) "active" else "cancelled by ${info.callingUserId}"}")
            return true
        }
        val alert = VideoAlert(user, info.callingGroupId, on, location)
        _alerts.value = if (on) _alerts.value + (user to alert) else _alerts.value - user
        event("emergency alert from $user on ${info.callingGroupId}: ${if (on) "raised at ${location?.latitude}, ${location?.longitude}" else "cancelled"}")
        listener?.alert(alert)
        return true
    }

    /**
     * §11.2.1.2: the server's receipt (<alert-ind-rcvd> "true") of this client's alert or of a cancellation; one that names
     * another client of the user is not this client's: 403, as the Linux client.
     */
    private suspend fun receiveReceipt(tx: ServerTransaction, info: McvideoInfo, group: String?) {
        if (info.clientId != client.config.clientId) {
            event("emergency alert receipt for client ${info.clientId} refused")
            tx.respond(403)
            return
        }
        tx.respond(200)
        if (group == null) return
        val cancelOf = alertCancels.remove(group)
        val other = cancelOf?.takeIf { it.isNotEmpty() } ?: info.originatedBy?.takeIf { it != config.userId }
        // The receipt of an alert being raised reports it up.
        moveGroup(group, "alert receipt (§11.2.1.2)") {
            if (cancelOf == null && other == null && info.alert == true) Step(it.copy(mea = Mea.INITIATED))
            else McvideoPriority.alertReceipt(it, info.alert, info.emergency, originatedBySent = other != null)
        }
        event("${if (other != null) "emergency alert of $other" else "own emergency alert"} on $group ${if (info.alert == true) "active" else "cancelled"}")
        if (other != null && info.alert == false) dropAlert(other, group)
    }

    /** [user]'s alert on [group] is over: it leaves the list. */
    private fun dropAlert(user: String, group: String?) {
        if (user !in _alerts.value) return
        _alerts.value = _alerts.value - user
        listener?.alert(VideoAlert(user, group, false, null))
    }

    // Emergency and imminent peril (§6.2.8).

    private fun infoOf(response: org.openmcx.client.sip.SipResponse): McvideoInfo? =
        runCatching { Multipart.parse(response.contentType, response.body) }.getOrNull()
            ?.firstOrNull { it.mediaType == McvideoInfo.CONTENT_TYPE }?.let { runCatching { McvideoInfo.parse(it.text) }.getOrNull() }

    /** Move [group]'s annex G states, the MCVideo emergency state with them, and say so; [by] the user an indication named. */
    private fun moveGroup(group: String, why: String, by: String? = null, change: (GroupPriorityStates) -> Step<GroupPriorityStates>) {
        val (before, after) = groupStore.step(group, by, change)
        if (before == after) return
        event("$group $why: ${McvideoPriority.names(GroupPriorityStore.changes(before, after))}")
        listener?.priorityStates()
    }

    /** [moveGroup] for the group of [call]: a prearranged or chat group call's; no states for another call. */
    private fun moveCallGroup(call: VideoCall, why: String, by: String? = null, change: (GroupPriorityStates) -> Step<GroupPriorityStates>) {
        call.priorityGroup?.let { moveGroup(it, "in call ${call.id} $why", by, change) }
    }

    /** Move a private call's annex G states (none for another call), the MCVideo emergency state with them. */
    private fun movePrivate(call: VideoCall, why: String, change: (PrivatePriorityStates) -> Step<PrivatePriorityStates>) {
        if (call.sessionType != "private") return
        val (before, step) = synchronized(call) { call.privateStates.let { it to change(it) }.also { call.privateStates = it.second.states } }
        step.mes?.let { groupStore.applyEmergencyState(it) }
        val after = step.states
        if (before != after) event("call ${call.id}: $why: " + McvideoPriority.names(listOfNotNull(after.mepc.takeIf { it != before.mepc },
            after.mepp.takeIf { it != before.mepp }, after.mpea.takeIf { it != before.mpea }).joinToString(", ")))
    }

    /** Move an ad hoc group call's annex G states (none for another call), the MCVideo emergency state with them. */
    internal fun moveAdhoc(call: VideoCall, why: String, change: (AdhocPriorityStates) -> Step<AdhocPriorityStates>) {
        if (!call.isAdhoc) return
        val (before, step) = synchronized(call) { call.adhocStates.let { it to change(it) }.also { call.adhocStates = it.second.states } }
        step.mes?.let { groupStore.applyEmergencyState(it) }
        if (before != step.states) event("call ${call.id}: $why: ${McvideoPriority.names(AdhocPriorityStates.changes(before, step.states))}")
    }

    /** The states of a priority call or upgrade request of [call] as it goes: [alert], it carries <alert-ind> "true". */
    private fun requested(call: VideoCall, emergency: Boolean, alert: Boolean) {
        if (emergency) {
            moveCallGroup(call, "emergency requested (§6.2.8.1.1)") { PriorityTransitions.emergencyRequested(it, alert) }
            movePrivate(call, "emergency requested (§6.2.8.3.2)") { PriorityTransitions.privateRequested(it, alert) }
            moveAdhoc(call, "emergency requested (§6.2.8.1.19)") { AdhocPriorityTransitions.emergencyRequested(it) }
        } else {
            moveCallGroup(call, "imminent peril requested (§6.2.8.1.9)") { Step(McvideoPriority.imminentRequested(it)) }
            moveAdhoc(call, "imminent peril requested (§6.2.8.1.23)") { Step(AdhocPriorityTransitions.imminentRequested(it)) }
        }
    }

    /** The answer to it: a 2xx (§6.2.8.1.4, §6.2.8.3.4, §6.2.8.1.20) or a 4xx to 6xx (§6.2.8.1.5, §6.2.8.3.5, §6.2.8.1.21). */
    private fun answered(call: VideoCall, status: Int, warning: String?, alert: Boolean) {
        if (status in 200..299) {
            moveCallGroup(call, "granted (§6.2.8.1.4)") { Step(PriorityTransitions.groupGranted(it, warning)) }
            movePrivate(call, "granted (§6.2.8.3.4)") { Step(PriorityTransitions.privateGranted(it, warning)) }
            moveAdhoc(call, "granted (§6.2.8.1.20)") { Step(AdhocPriorityTransitions.granted(it)) }
        } else if (status >= 400) {
            moveCallGroup(call, "refused $status (§6.2.8.1.5)") { Step(PriorityTransitions.groupRefused(it, alert)) }
            movePrivate(call, "refused $status (§6.2.8.3.5)") { Step(PriorityTransitions.privateRefused(it, alert)) }
            moveAdhoc(call, "refused $status (§6.2.8.1.21)") { Step(AdhocPriorityTransitions.refused(it)) }
        }
    }

    /**
     * The <alert-ind> of an emergency request of [call] (a group or private call's), null to leave it out, and the location
     * report of an alert: "true" when the user [asked] for an emergency alert, is authorised (§6.2.8.1.6, §6.2.8.3.1.3) and
     * has none up; "false" when none was asked for and none is up. One not authorised, or without a location, is not sent.
     */
    private suspend fun callAlert(call: VideoCall, asked: Boolean): Pair<Boolean?, String?> {
        val group = call.priorityGroup
        val up = if (group != null) groupStore.of(group).mea != Mea.NO_ALERT else call.privateStates.mpea != Mpea.NO_ALERT
        if (!asked) return (if (up) null else false) to null
        if (up) { event("call ${call.id}: the emergency alert is up already"); return null to null }
        try {
            authorise {
                requireRight(it, "allow-activate-emergency-alert", "emergency alert")
                if (group != null) requireTarget(it, McvideoProfile.GROUP_EMERGENCY_ALERT, group, "emergency alert", ::groupAllowsAlert)
                else requireTarget(it, McvideoProfile.PRIVATE_EMERGENCY_ALERT, call.peer, "emergency alert")
            }
        } catch (_: McvideoAuthorisation.NotAuthorised) { return null to null }
        val report = emergencyReport?.invoke() ?: alertLocation?.invoke()?.encode()
        if (report == null) { event("call ${call.id}: no location for the emergency alert: not sent"); return null to null }
        return true to report
    }

    /** Annex G.1: the user ends the MCVideo emergency state outside a call, as the Linux client; not while an alert is outstanding. */
    fun clearEmergencyState() {
        groupStore.applyEmergencyState(false)
        if (inEmergencyState) throw CallError("the emergency alert is still up: cancel it")
        event("MCVideo emergency state cleared")
    }

    private fun priorityInfo(info: McvideoInfo, priority: String, alert: Boolean?) = when {
        // §6.2.8.1.19 step 2 and §6.2.8.1.23 1) a): an ad hoc group call's <adhoc-emergency-ind> or <imminentperil-ind>.
        info.sessionType == ADHOC && priority == "emergency" -> info.copy(adhocEmergency = true)
        info.sessionType == ADHOC && priority == "imminent" -> info.copy(imminentPeril = true)
        priority == "emergency" -> info.copy(emergency = true, alert = alert)
        priority == "imminent" -> info.copy(imminentPeril = true)
        else -> info
    }

    // TS 24.281 §6.2.8.1.15: from the MCVideo service configuration document.
    private fun resourcePriority(priority: String): String? = client.serviceResourcePriorities["mcvideo"]?.get(priority)?.takeIf { it.isNotBlank() }
        ?: if (priority != "normal") throw CallError("no Resource-Priority provisioned for $priority") else null

    /**
     * The Resource-Priority of [call]'s INVITE (§6.2.8.1.2, §6.2.8.1.12, §6.2.8.3.3): its own priority's, else that of its
     * group: emergency with "MVEG 2", imminent peril with "MVIG 2" or "MVIG 4" (§9.2.1.2.1.1 12), 13)). A priority the
     * user did not ask for is left out when none is provisioned.
     */
    private fun callResourcePriority(call: VideoCall): String? {
        val states = call.priorityGroup?.let { groupStore.of(it) }
        val priority = when {
            call.priority != "normal" -> call.priority
            states?.meg == Meg.IN_PROGRESS -> "emergency"
            states?.mig == Mig.IN_PROGRESS || states?.mig == Mig.CONFIRM_PENDING -> "imminent"
            else -> "normal"
        }
        if (priority == call.priority && call.priorityAsked) return resourcePriority(priority)
        return runCatching { resourcePriority(priority) }.getOrNull() ?: resourcePriority("normal")
    }

    /**
     * The alert in a request of a call. With <emergency-ind> "true" and <alert-ind> "true" (§9.2.1.2.1.2, §9.2.1.2.1.6 1) b),
     * §10.2.2.2.2, §10.2.2.2.3 1)), the caller's alert is shown.
     *
     * An emergency cancellation in a re-INVITE that cancels an alert with it (<emergency-ind> "false", <alert-ind>
     * "false"): TS 24.281 as TS 24.379 clauses 10.1.1.2.1.6 3) b) ii) B) and 10.1.2.2.1.2 3) b) ii) B), with
     * <originated-by> this user's ID our own alert is over ("MVEA 1: no-alert"); naming another user, that user's alert
     * leaves the list; without <originated-by>, the canceller's own does. The server sends no separate MESSAGE to a joined
     * member then (TS 24.379 clause 12.1.3.2 2) d)).
     */
    internal fun noteAlert(call: VideoCall, info: McvideoInfo) {
        val user = info.originatedBy ?: info.callingUserId ?: return
        val group = info.callingGroupId ?: call.groupId
        if (info.emergency == true && info.alert == true && user != config.userId && user !in _alerts.value) {
            val alert = VideoAlert(user, group, true, null)
            _alerts.value = _alerts.value + (user to alert)
            event("emergency alert from $user in call ${call.id}")
            listener?.alert(alert)
        }
        if (info.emergency != false || info.alert != false) return
        if (info.originatedBy == config.userId) {
            if (group == null || call.sessionType == "private" || groupStore.of(group).mea == Mea.NO_ALERT) return
            moveGroup(group, "alert cancelled by ${info.callingUserId} (§9.2.1.2.1.6 3) b))") { McvideoPriority.notified(it, null, null, ownAlertCancelled = true) }
            event("own emergency alert on $group cancelled by ${info.callingUserId}")
        } else if (user in _alerts.value) {
            event("emergency alert from $user on $group: cancelled by ${info.callingUserId}")
            dropAlert(user, group)
        }
    }

    /** Follow the call state in a request from the server: its emergency and imminent peril indications, and the annex G states they set. */
    internal fun notePriority(call: VideoCall, info: McvideoInfo) {
        // §9.2.1.2.1.2, §9.2.1.2.1.6 and §9.2.2.2.1.2, .6: a prearranged or chat group call's indications; this user's alert
        // cancelled with the emergency is [noteAlert]'s.
        if (info.emergency != null || info.imminentPeril != null) moveCallGroup(call, "indicated (§9.2.1.2.1.6)", info.callingUserId) {
            Step(PriorityTransitions.callIndicated(it, info.emergency, info.imminentPeril)) }
        // §10.2.2.2.2, §10.2.2.2.3: a private call's; 2) a) iii) B) <originated-by> this user "MVPEA 1".
        if (info.emergency != null) movePrivate(call, "indicated (§10.2.2.2.3)") {
            Step(PriorityTransitions.privateIndicated(it, info.emergency, ownAlertNamed = info.originatedBy == config.userId)) }
        // §22.2.2.1.2, §22.2.2.2.1 4), 5): an ad hoc group call's.
        if (info.adhocEmergency != null || info.imminentPeril != null) moveAdhoc(call, "indicated (§22.2.2.1.2)") {
            Step(AdhocPriorityTransitions.indicated(it, info.adhocEmergency, info.imminentPeril)) }
        val next = when {
            // §22.2.2.2.1 steps 4 and 5: an ad hoc group call's indications.
            info.adhocEmergency == true -> "emergency"
            info.adhocEmergency == false && call.isAdhoc && call.priority == "emergency" -> "normal"
            info.emergency == true -> "emergency"
            info.imminentPeril == true -> "imminent"
            info.emergency == false || info.imminentPeril == false -> "normal"
            else -> return
        }
        if (next != call.priority) {
            call.priority = next
            call.events += "priority $next"
            event("call ${call.id}: now $next")
            changed(call)
        }
    }

    /**
     * Raise or cancel the emergency (or imminent peril) state of the call in progress by re-INVITE
     * in its dialog (§6.2.8.1.4, §6.2.8.1.9, §6.2.8.3): the server tells the other participants. With [alert], an
     * emergency raises the user's emergency alert too (§6.2.8.1.1 2), §6.2.8.3.2 3)), and its cancellation cancels it
     * (§6.2.8.1.3, §6.2.8.3.6, last case); [cancelAlertOf] cancels another user's.
     */
    suspend fun setPriority(emergency: Boolean, enabled: Boolean, call: VideoCall? = active, cancelAlertOf: String? = null, alert: Boolean = false) {
        call ?: throw CallError("no video call")
        require(!alert || (emergency && cancelAlertOf == null && !call.isAdhoc)) { "only a group or private call's emergency goes with this user's alert" }
        require(cancelAlertOf == null || (emergency && !enabled)) { "only an emergency cancellation cancels another user's alert" }
        require(cancelAlertOf != config.userId) { "the alert to cancel is another user's" }
        if (call.preEstablished) throw CallError("the priority of a call over the pre-established session is set when it is originated")
        val dialog = call.dialog ?: throw CallError("the call is not established")
        val media = call.media ?: throw CallError("no media")
        val wanted = if (!enabled) "normal" else if (emergency) "emergency" else "imminent"
        // The user's authorisation (§6.2.8.1.7, §6.2.8.1.8, §6.2.8.1.10, §6.2.8.1.22 for a group call, §6.2.8.3.1 for a
        // private call); unauthorised, no re-INVITE (§9.2.1.2.1.4 1) b) "shall skip the remaining steps").
        authorise {
            when {
                !call.isGroup -> {
                    if (!emergency) throw CallError("a private call has no imminent peril state")
                    requireRight(it, if (enabled) "allow-emergency-private-call" else "allow-cancel-private-emergency-call",
                        if (enabled) "emergency private call" else "emergency private call cancellation")
                    if (enabled) requireTarget(it, McvideoProfile.EMERGENCY_PRIVATE_RECIPIENT, call.peer, "emergency private call")
                }
                enabled && call.isAdhoc -> requireRight(it, if (emergency) "allow-emergency-adhoc-group-call" else "allow-imminent-peril-adhoc-group-call",
                    if (emergency) "emergency ad hoc group call" else "imminent peril ad hoc group call")
                emergency -> {
                    requireRight(it, if (enabled) "allow-emergency-group-call" else "allow-cancel-group-emergency",
                        if (enabled) "emergency group call" else "in-progress emergency group state cancellation")
                    if (enabled) requireTarget(it, McvideoProfile.EMERGENCY_GROUP_INITIATION, call.groupId, "emergency group call")
                }
                else -> {
                    requireRight(it, if (enabled) "allow-imminent-peril-call" else "allow-cancel-imminent-peril",
                        if (enabled) "imminent peril group call" else "imminent peril group call cancellation")
                    if (enabled) requireTarget(it, McvideoProfile.IMMINENT_GROUP_INITIATION, call.groupId, "imminent peril group call")
                }
            }
            if (cancelAlertOf != null) requireRight(it, "allow-cancel-emergency-alert", "emergency alert cancellation")
        }
        val group = call.priorityGroup
        if (!emergency && enabled && group != null && !McvideoPriority.imminentIndicated(groupStore.of(group)))
            throw CallError("no imminent peril request: ${McvideoPriority.names("${groupStore.of(group).meg}, ${groupStore.of(group).migc}")} (§6.2.8.1.9)")
        val resource = resourcePriority(if (enabled) wanted else "normal")
        val (alertInd, alertReport) = if (emergency && enabled && !call.isAdhoc) callAlert(call, alert) else false to null
        // §6.2.8.1.3, §6.2.8.3.6, last case: the own alert is cancelled with the emergency when it is up and the user is
        // authorised; otherwise the user is told and the emergency alone is cancelled.
        val up = if (group != null) groupStore.of(group).mea != Mea.NO_ALERT else call.privateStates.mpea != Mpea.NO_ALERT
        val cancelAlert = alert && !enabled && up && try {
            authorise { requireRight(it, "allow-cancel-emergency-alert", "emergency alert cancellation") }; true
        } catch (_: McvideoAuthorisation.NotAuthorised) { false }
        var info = if (call.isGroup) McvideoInfo(sessionType = call.sessionType, requestUri = call.groupId, clientId = client.config.clientId)
        else McvideoInfo(sessionType = "private", callingUserId = config.userId, clientId = client.config.clientId)
        info = when {
            emergency && enabled -> info.copy(emergency = true, alert = alertInd)
            emergency && cancelAlert -> info.copy(emergency = false, alert = false)
            // §6.2.8.1.14 step 3 and §6.2.8.3.8 step 3: cancelling another user's emergency alert with the emergency:
            // <alert-ind> "false" and <originated-by> that user.
            emergency && cancelAlertOf != null -> info.copy(emergency = false, alert = false, originatedBy = cancelAlertOf)
            emergency -> info.copy(emergency = false)
            enabled -> info.copy(imminentPeril = true)
            else -> info.copy(imminentPeril = false)
        }
        val parts = mutableListOf(Part("application/sdp", McvideoSdp.offer(media.local.copy(keyMgmt = null, granted = false), call.origin).toByteArray()), Part(McvideoInfo.CONTENT_TYPE, info.encode().toByteArray()))
        if (!call.isGroup) parts += Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(listOfNotNull(call.peer)).toByteArray())
        alertReport?.let { parts += Part(EmergencyLocation.CONTENT_TYPE, it.toByteArray()) }
        val request = ua.inDialog(dialog, "INVITE")
        commonHeaders(request)
        resource?.let { request.headers.add("Resource-Priority", it) }
        val (contentType, body) = Multipart.encode(parts)
        request.headers.add("Content-Type", contentType)
        val reinvite = SipRequest(request.method, request.uri, request.headers, body)
        // The states as the request goes, and those before it for a refused cancellation.
        val meaBefore = group?.let { groupStore.of(it).mea } ?: Mea.NO_ALERT
        val mpeaBefore = call.privateStates.mpea
        val other = cancelAlertOf != null
        when {
            enabled -> if (!call.isAdhoc) requested(call, emergency, alertInd == true && alertReport != null)
            emergency -> {
                call.originatedBySent = other
                moveCallGroup(call, "emergency cancel requested (${if (other) "§6.2.8.1.14" else "§6.2.8.1.3"})") {
                    // With another user's alert too: the user's own emergency call cancelled clears the MCVideo emergency
                    // state as the first case of §6.2.8.1.3 (annex G.1, cancelled by its initiator).
                    PriorityTransitions.emergencyCancelRequested(it, cancelAlert, own = it.megc == Megc.GRANTED) }
                movePrivate(call, "emergency cancel requested (${if (other) "§6.2.8.3.8" else "§6.2.8.3.6"})") {
                    McvideoPriority.privateCancelRequested(it, alert, cancelAlert, own = it.mepc == Mepc.GRANTED) }
            }
            else -> moveCallGroup(call, "imminent peril cancel requested (§6.2.8.1.11)") { Step(PriorityTransitions.imminentCancelRequested(it)) }
        }
        fun settle(status: Int, warning: String?, answer: McvideoInfo?) = when {
            call.isAdhoc -> if (status in 200..299) moveAdhoc(call, "changed by re-INVITE") {
                Step(AdhocPriorityTransitions.indicated(it, if (emergency) enabled else null, if (emergency) null else enabled)) } else Unit
            enabled -> answered(call, status, warning, alertReport != null)
            emergency -> {
                moveCallGroup(call, "emergency cancel answered $status (§9.2.1.2.1.4)") {
                    PriorityTransitions.emergencyCancelAnswered(it, status, warning, other, answer?.alert, meaBefore) }
                movePrivate(call, "emergency cancel answered $status (§10.2.2.2.4)") {
                    Step(PriorityTransitions.privateCancelAnswered(it, status, warning, other, answer != null, answer?.emergency, answer?.alert, mpeaBefore)) }
            }
            else -> moveCallGroup(call, "imminent peril cancel answered $status (§9.2.1.2.1.5)") {
                Step(PriorityTransitions.imminentCancelAnswered(it, status, imminent = answer?.imminentPeril)) }
        }
        val response = try { ua.send(reinvite, dialog) } catch (e: Exception) { settle(408, null, null); throw e }
        if (response.isSuccess) ua.ack(dialog, ua.lastSent[reinvite.callId] ?: reinvite)
        settle(response.status, response.headers["Warning"], infoOf(response))
        if (!response.isSuccess) {
            val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
            throw CallError("${response.status} ${response.reason}$warning", response.status)
        }
        // §6.2.8.1.4 2) with warning 149: the imminent peril request is settled by the server's INFO (§6.2.8.1.13).
        if (enabled && !emergency && PriorityTransitions.infoPending(response.headers["Warning"])) {
            event("call ${call.id}: imminent peril request awaiting the server's INFO")
            return
        }
        if (cancelAlertOf != null) { _alerts.value = _alerts.value - cancelAlertOf; call.events += "cancelled the alert of $cancelAlertOf" }
        call.priority = wanted
        call.events += "priority $wanted"
        event("call ${call.id}: $wanted")
        changed(call)
    }

    internal fun sessionTimerHeaders(request: SipRequest): List<Pair<String, String>> {
        val se = request.headers["Session-Expires"] ?: return listOf("Contact" to client.contactFor(McService.MCVIDEO))
        return listOf("Contact" to client.contactFor(McService.MCVIDEO), "Require" to "timer", "Supported" to "timer", "Session-Expires" to se)
    }

    private fun startRefresh(call: VideoCall) {
        if (call.sessionExpires <= 0) return
        call.refresher?.cancel()
        call.refresher = scope.launch {
            while (call.state == "established") {
                delay(call.sessionExpires * 500L)
                val dialog = call.dialog ?: return@launch
                if (call.state != "established") return@launch
                val update = ua.inDialog(dialog, "UPDATE")
                update.headers.add("Contact", client.contactFor(McService.MCVIDEO)).add("Supported", "timer")
                    .add("Session-Expires", "${call.sessionExpires};refresher=uac")
                val response = runCatching { ua.send(update, dialog) }.getOrNull()
                event("call ${call.id}: session refresh ${response?.status}")
                if (response == null || response.status == 481 || response.status == 408) { release(call, "session refresh failed"); return@launch }
            }
        }
    }

    /**
     * Start [call]'s media: the request priorities (TS 24.581 §6.2.4.3.2 step 2a, §6.2.5.3.3 step 1a) from the configured
     * priority capped by the negotiated ones, the timers of §11.1.1 and §11.2.1, and the grant of the 200 (OK).
     */
    internal fun startMedia(call: VideoCall, media: VideoMediaSession, remote: RemoteVideoMedia, payloadType: Int) {
        if (call.preEstablished) preSession.mediaStarts(media)
        media.start(remote, payloadType, TransmissionPriority.request(configuredPriority, call.negotiatedPriority),
            TransmissionPriority.request(configuredPriority, call.negotiatedReceptionPriority), config.timers, call.grantedBySdp)
    }

    // User actions.

    /** TS 24.581 §6.2.4.9.3: ask for our queue position while queued; false when not queued. */
    suspend fun queuePosition(call: VideoCall? = active): Boolean =
        call?.media?.takeIf { it.isStarted }?.control?.queuePositionRequest() ?: throw CallError("no established video call")

    /**
     * TS 24.581 §6.2.5.3.3: the user asks to receive the current transmission (again after the server ended its reception);
     * false when there is no transmission to receive ([TransmissionParticipant.requestToReceive]).
     */
    suspend fun receive(call: VideoCall? = active): Boolean =
        call?.media?.takeIf { it.isStarted }?.control?.requestToReceive() ?: throw CallError("no established video call")

    /** TS 24.581 §6.2.5.5.3: stop receiving the current transmission; false when not receiving. */
    suspend fun endReception(call: VideoCall? = active): Boolean =
        call?.media?.takeIf { it.isStarted }?.control?.endReception() ?: throw CallError("no established video call")

    fun answer(): Boolean = _calls.value.firstOrNull { it.state == "ringing" && !it.outgoing }?.answered?.complete(true) ?: false
    fun reject(): Boolean = _calls.value.firstOrNull { it.state == "ringing" && !it.outgoing }?.answered?.complete(false) ?: false

    /** Ask to transmit (TS 24.581 §6.2.4.3). */
    suspend fun transmit(call: VideoCall? = active) {
        val media = call?.media ?: throw CallError("no video call")
        if (!media.isStarted) throw CallError("the call is not established")
        media.control.request()
    }

    suspend fun stopTransmit(call: VideoCall? = active) { call?.media?.takeIf { it.isStarted }?.control?.release() }

    /**
     * Leave the call (BYE); [releaseForAll] in an ad hoc group call releases it for every participant (§22.2.3.1.1,
     * the BYE's Reason "SIP;cause=200;text=\"User requested release\""); leaving it alone (§22.2.4.1.1) lets it be
     * re-joined (§22.2.5.1.1), as a prearranged or chat group session (§9.2.1.2.4.1).
     */
    suspend fun hangup(call: VideoCall? = active, releaseForAll: Boolean = false) {
        call ?: throw CallError("no video call")
        // §15.2.1.3 step 1: an ambient viewing call is released only with the release capability.
        if (!call.mayRelease && call.state == "established") throw CallError("this ambient viewing call may not be released here")
        val dialog = call.dialog
        when {
            dialog != null || call.preEstablished && call.state == "established" -> {
                call.media?.takeIf { it.isStarted }?.let { m -> if (m.control.state.value == TxState.HAS_PERMISSION) m.control.release() }
                if (releaseForAll && call.isAdhoc) {
                    moveAdhoc(call, "release requested (annex G)") { Step(AdhocPriorityTransitions.releaseRequested(it)) }
                    call.ending = AdhocPriorityTransitions.Release.BY_INITIATOR
                }
                val reason = "SIP;cause=200;text=\"User requested release\"".takeIf { releaseForAll && call.isAdhoc }
                // §15.2.2.3, §22.2.3.2.1, §22.2.4.2.1: a call over the session is left by REFER, the session kept.
                if (dialog == null) preSession.leave(call, reason)
                else {
                    val bye = ua.inDialog(dialog, "BYE")
                    reason?.let { bye.headers.add("Reason", it) }
                    runCatching { withTimeoutOrNull(5_000) { ua.send(bye, dialog) } }
                }
                val session = call.sessionUri
                rejoinable = when {
                    session != null && call.isGroup && !(releaseForAll && call.isAdhoc) && call.sessionType != PULL_FROM_SERVER ->
                        Triple(session, call.groupId, call.sessionType)
                    rejoinable?.first == session -> null
                    else -> rejoinable
                }
                release(call, if (releaseForAll && call.isAdhoc) "released for everyone" else "released")
            }
            call.outgoing && call.invite != null -> { ua.cancel(call.invite!!); release(call, "cancelled") }
            call.incoming != null -> call.answered.complete(false)
            else -> release(call, "released")
        }
    }

    internal suspend fun release(call: VideoCall, reason: String) = lock.withLock {
        if (call.state == "released") return@withLock
        call.state = "released"
        call.releaseReason = reason
        // §6.2.8.1.17, §6.2.8.1.18, §6.2.8.1.25: a request still pending is over. The clause leaves a granted group call
        // ("MVEGC 3", "MVIGC 3"); out of the call the client can make one again: "MVEGC 1", "MVIGC 1" (annex G.4, G.8).
        moveCallGroup(call, "released (§6.2.8.1.17)") { Step(PriorityTransitions.groupReleased(it)) }
        movePrivate(call, "released (§6.2.8.1.18)") { Step(PriorityTransitions.privateReleased(it)) }
        moveAdhoc(call, "released (§6.2.8.1.25)") { AdhocPriorityTransitions.released(it, call.ending) }
        // In the history as soon as it is no longer active, so the last call is always there to look at.
        history += call
        while (history.size > 20) history.removeAt(0)
        call.refresher?.cancel()
        runCatching { call.media?.stop() }
        call.conferenceCallId?.let { endedConferences += it; while (endedConferences.size > 50) endedConferences.remove(endedConferences.first()) }
        call.conferenceCallId = null
        call.conference?.let { d ->
            // End the conference subscription (Expires 0); the server may have ended it with the session already.
            call.conference = null
            scope.launch {
                val unsubscribe = ua.inDialog(d, "SUBSCRIBE")
                commonHeaders(unsubscribe)
                // RFC 6665 §7.2 with TS 37.579-1 table 5.5.2.14-1: the Accept of the subscription on its end too.
                unsubscribe.headers.add("Event", "conference").add("Accept", ConferenceInfo.CONTENT_TYPE).add("Expires", "0")
                    .add("Content-Type", McvideoInfo.CONTENT_TYPE)
                // TS 24.281 §9.2.3.2: the mcvideo-info body of the subscription (the group and the client ID) on its end too.
                val end = SipRequest(unsubscribe.method, unsubscribe.uri, unsubscribe.headers,
                    McvideoInfo(requestUri = call.groupId, clientId = client.config.clientId).encode().toByteArray())
                val answer = runCatching { withTimeoutOrNull(3_000) { ua.send(end, d) } }.getOrNull()
                event("call ${call.id}: conference subscription ended ${answer?.status}")
            }
        }
        _calls.value = _calls.value - call
        event("call ${call.id}: $reason")
        listener?.changed(call)
        if (call.preEstablished) preSession.free(call)
        preSession.afterCall()
    }

    /** [ServiceHandler.cskChanged]: the transmission control of the MCVideo calls in progress re-keyed to the new CSK. */
    override fun cskChanged(service: McService, csk: KeyMessage) {
        if (service != McService.MCVIDEO) return
        for (call in _calls.value) {
            if (call.state == "released") continue
            val protection = call.media?.protection ?: continue
            try {
                if (protection.rekeyControl(csk)) event("call ${call.id}: transmission control re-keyed to the CSK %08x".format(csk.csbId))
            } catch (e: Exception) {
                event("call ${call.id}: transmission control not re-keyed: ${e.message}")
            }
        }
        preSession.cskChanged(csk)
    }

    override suspend fun flowLost() { preSession.flowLost(); _calls.value.forEach { release(it, "connection lost") } }

    /**
     * The user logs off: every call is left (BYE, or CANCEL while calling); an ambient viewing call too. Then the GKTP
     * subscriptions end, as all dialogs are released before the SIP de-REGISTER (TS 24.229 §5.1.1.6.1).
     */
    override suspend fun logOff() {
        _calls.value.forEach { call -> runCatching { hangup(call) }.onFailure { release(call, "logged off") } }
        preSession.logOff()
        for (group in gddDialogs.keys.toList()) runCatching { refreshGdd(group, resubscribe = false) }
        settingsEtag = null
        endGroupKeySubscriptions()
    }

    companion object {
        /** How long a protected group call waits for the group's GMK before giving up. */
        const val GROUP_KEY_WAIT_MS = 10_000L
        /** How long a group call waits for the document of a group it has none of (<preconfigured-group-use-only>). */
        const val GROUP_DOCUMENT_WAIT_MS = 3_000L
        const val ALLOW = "INVITE, ACK, CANCEL, BYE, UPDATE, INFO, MESSAGE, NOTIFY, OPTIONS"
        const val MANUAL_ANSWER_MS = 20_000L
        const val PUSH = "one-to-one video push"
        const val PULL = "one-to-one video pull"
        const val PUSH_TO_SERVER = "one-to-server video push"
        const val PULL_FROM_SERVER = "one-from-server video pull"
        const val AMBIENT = "ambient-viewing"
        const val ADHOC = "adhoc"
        val ONE_TO_ONE = setOf("private", PUSH, PULL, AMBIENT)
        /** Annex D.3: the release capability of an ambient viewing call, in Feature-Caps. */
        const val AMBIENT_RELEASE = "g.3gpp.mcvideo.ambient-viewing-call-release"

        /**
         * The answer of a client busy in another call to an invitation of [sessionType] (§9.2.1.2.1.2, §10.2.2.2.2, §15.2.1.2
         * and §22.2.2.1.2 step 2)): 486 (Busy Here) with the warning text of §4.4.2; or 480 without one when the user may
         * restrict the reason for the failure ([failureRestricted]: <allow-failure-restriction>, TS 24.484).
         */
        fun busyRefusal(sessionType: String, failureRestricted: Boolean): Pair<Int, String?> = when {
            failureRestricted -> 480 to null
            sessionType in ONE_TO_ONE -> 486 to "124 maximum number of private calls reached"
            else -> 486 to "103 maximum simultaneous MCVideo group calls reached"
        }

        fun releaseCapability(featureCaps: List<String>) = featureCaps.any { AMBIENT_RELEASE in it }

        /** §22.2.2.1.1: <on-network>/<anyExt>/<adhoc-group-call>/<allow-adhoc-group-call-support> "true" in [serviceConfig]. */
        fun adhocSupport(serviceConfig: String): Boolean = runCatching {
            val root = org.openmcx.client.body.Xml.parse(serviceConfig)
            root.descendants("adhoc-group-call").any { call ->
                call.descendants("allow-adhoc-group-call-support").any { it.text().let { v -> v == "true" || v == "1" } }
            }
        }.getOrDefault(false)

        /**
         * RFC 5373 §2: the Answer-Mode and Priv-Answer-Mode value is the token before any parameter ("Auto;require" is
         * "Auto"), compared without regard to case.
         */
        fun answerModeToken(value: String?): String? = value?.substringBefore(';')?.trim()?.lowercase()?.takeIf { it.isNotEmpty() }
    }
}
