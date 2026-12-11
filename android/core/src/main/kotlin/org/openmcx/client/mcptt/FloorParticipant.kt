//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock

/** The on-network floor participant's states (TS 24.380 §6.2.4), 'U: queued' (§6.2.4.9) and 'Releasing' included. */
enum class FloorState { START_STOP, NO_PERMISSION, PENDING_REQUEST, QUEUED, HAS_PERMISSION, PENDING_RELEASE,
    /** The call is being released or left (§6.2.4.8): no floor control message is sent or handled any more. */
    RELEASING }

/** What the floor participant tells the call about (media and the user). */
interface FloorListener {
    /** We may talk: send RTP with [mediaSsrc] for at most [durationSeconds]. */
    fun granted(mediaSsrc: Long, durationSeconds: Int?) {}
    /** Received RTP media starts to be rendered, or goes on being in another [state] (the "R: RTP Media" of §6.2.4.x). */
    fun rendering(state: FloorState) {}
    /** Stop sending media now (released, revoked or the call ended); returns once the last packet is out. */
    suspend fun stopTalking() {}
    /** Another participant talks; their RTP carries [mediaSsrc]. */
    fun taken(party: String?, mediaSsrc: Long?) {}
    fun idle() {}
    fun denied(cause: Int?, text: String?) {}
    fun revoked(cause: Int?) {}
    /** The floor request got no answer after every retransmission. */
    fun requestFailed() {}
    /** The request is queued (§6.2.4.4.9), or its place in the queue changed (§6.2.4.9.7): [position] 255 is "queued, position not told". */
    fun queued(position: Int?, priority: Int?) {}
    /** The floor is granted to our queued request and awaits the user's acceptance within T132 (§6.2.4.9.4). */
    fun queuedGrantOffered(seconds: Int) {}
    /** T132 ran out before the user accepted: the floor was given back (§6.2.4.9.13). */
    fun queuedGrantLapsed() {}
    /** The Floor Queue Position Request got no answer after every retransmission: the request was withdrawn (§6.2.4.9.11). */
    fun queueTimeout() {}
}

/**
 * The floor participant of one MCPTT call (TS 24.380 §6.2.4, on-network): requests, releases, acknowledgements and the
 * T100/T101 retransmissions, and, when the call negotiated queueing (`mc_queueing`, §14.2.2), the queued request
 * (§6.2.4.9): its position (T104/C104) and a queued grant the user accepts within T132.
 * [serverSsrc] is the SSRC our messages carry: the floor control server's `mc_floor_ssrc`, else our own (no multiplexing).
 */
class FloorParticipant(
    private val scope: CoroutineScope,
    private val serverSsrc: Long,
    private val send: suspend (FloorMessage) -> Unit,
    private val listener: FloorListener,
    private val priority: Int? = null,
    private val t100Ms: Long = 1000, private val c100: Int = 3,
    private val t101Ms: Long = 1000, private val c101: Int = 3,
    private val t104Ms: Long = 1000, private val c104: Int = 3,
    private val t132Ms: Long = 2000,
    /**
     * The Floor Indicator of our Floor Request and Floor Release (TS 24.380 §6.2.4.3.5 1 b), table 8.2.3.15-2): the call
     * type bit and bit F with negotiated queueing ([org.openmcx.client.client.ClientRules.floorIndicator]); asked at
     * each message, as the call's emergency or imminent peril state can change.
     */
    private val indicator: () -> Int = { FloorIndicator.NORMAL },
) {
    private val lock = Mutex()
    private val _state = MutableStateFlow(FloorState.START_STOP)
    val state: StateFlow<FloorState> = _state
    private var timer: Job? = null
    /** T104 (Floor Queue Position Request) or T132 (Queued granted user action), while 'U: queued'. */
    private var queueTimer: Job? = null
    private var lastSequence: Int? = null
    /** The request in progress is the user's with pre-emptive floor priority (§6.2.4.4.11 7.). */
    private var preemptive = false

    /** The talker's media SSRC while someone else has the floor, or ours while we do. */
    @Volatile var currentMediaSsrc: Long? = null
        private set
    @Volatile var talker: String? = null
        private set
    /** The sender followed in 'U: pending Release' (§6.2.4.6.6): the first one heard there. */
    @Volatile private var followed: Long? = null

    /**
     * Whether RTP media received from [ssrc] is rendered (the "R: RTP Media" of §6.2.4.x): not while this client talks;
     * the talker's once a Floor Taken named it; in 'U: pending Release' whoever sends it (§6.2.4.6.6 1.: no Floor Taken
     * has named a talker since this client had the floor), the first sender heard, so that two are not interleaved.
     */
    fun renders(ssrc: Long): Boolean {
        if (_state.value == FloorState.HAS_PERMISSION) return false
        currentMediaSsrc?.let { return it == ssrc }
        if (_state.value != FloorState.PENDING_RELEASE) return true
        return (followed ?: ssrc.also { followed = it }) == ssrc
    }

    private val _queuePosition = MutableStateFlow<Int?>(null)
    /** Our place in the floor request queue while 'U: queued' (§8.2.3.5; 255: queued, position not told). */
    val queuePosition: StateFlow<Int?> = _queuePosition
    private val _offered = MutableStateFlow(false)
    /** A queued grant awaits the user's acceptance: T132 runs (§6.2.4.9.4). */
    val offered: StateFlow<Boolean> = _offered
    private var offer: Pair<Long, Int?>? = null

    /**
     * Accept a queued grant at once: the user still holds PTT, which is the user's indication to send media
     * (§6.2.4.9.12). Without it (a request made without holding PTT), the grant waits for [confirm].
     */
    @Volatile var autoConfirm: Boolean = true

    /**
     * TS 24.379 §6.4: the INVITE that set up the call was an implicit request to grant the floor to this client (the
     * listened-to user of a remotely initiated ambient listening call, §11.1.6.2.1.2): a Floor Granted in 'U: has no
     * permission' is taken as the grant of a request ('U: has permission', TS 24.380 §6.2.4.4.2), not ignored.
     */
    @Volatile var grantExpected: Boolean = false

    /** The call is established: floor messages may flow (§6.2.4.2). */
    suspend fun start() = lock.withLock { if (_state.value == FloorState.START_STOP) _state.value = FloorState.NO_PERMISSION }

    /**
     * TS 24.380 §6.2.4.2.2 step 4: the call was set up with an implicit floor request that the answer accepted
     * ("mc_implicit_request", §14.3.5): T101 starts with C101 at 1 and the participant enters 'U: pending Request', as
     * if its Floor Request had been sent; at T101's expiry the Floor Request goes (§6.2.4.4.3), up to C101.
     *
     * With [grantedSsrc] (the 200 (OK)'s "mc_granted" to our offer's, §14.2.4, §14.3.4) the floor is granted by the
     * answer itself: 'U: has permission' as on a Floor Granted (§6.2.4.4.2), with that RTP SSRC; a Floor Granted that
     * follows (the NOTE of §14.2.4) is then a repeat, acknowledged and not a second grant.
     */
    suspend fun startImplicit(grantedSsrc: Long?) = lock.withLock {
        if (_state.value != FloorState.START_STOP) return@withLock
        if (grantedSsrc != null) {
            _state.value = FloorState.HAS_PERMISSION
            currentMediaSsrc = grantedSsrc; talker = null
            listener.granted(grantedSsrc, null)
            return@withLock
        }
        _state.value = FloorState.PENDING_REQUEST
        preemptive = false
        timer?.cancel()
        timer = scope.launch {
            delay(t101Ms)
            repeat(c101 - 1) {
                send(FloorMessage.request(serverSsrc, priority, indicator()))
                delay(t101Ms)
            }
            lock.withLock {
                if (_state.value == FloorState.PENDING_REQUEST) { _state.value = FloorState.NO_PERMISSION; listener.requestFailed() }
            }
        }
    }

    /**
     * The user pressed PTT; with [preemptive], to pre-empt whoever talks (a request with pre-emptive floor priority: the
     * negotiated "mc_priority", which every request carries): the Floor Taken of another then leaves it pending
     * (§6.2.4.4.11 7.). False when no Floor Request is sent: only 'U: has no permission' sends one (§6.2.4.3.4); with
     * the permission, a request pending or queued there is nothing to request.
     */
    suspend fun request(preemptive: Boolean = false): Boolean = lock.withLock {
        if (_state.value != FloorState.NO_PERMISSION) return@withLock false
        this.preemptive = preemptive
        _state.value = FloorState.PENDING_REQUEST
        retransmit(FloorMessage.request(serverSsrc, priority, indicator()), t101Ms, c101) {
            // T101 expired C101 times (§6.2.4.4.4).
            if (_state.value == FloorState.PENDING_REQUEST) { _state.value = FloorState.NO_PERMISSION; listener.requestFailed() }
        }
        true
    }

    /** The user released PTT (or cancelled a pending request, or left the queue). */
    suspend fun release() = lock.withLock {
        when (_state.value) {
            FloorState.HAS_PERMISSION, FloorState.PENDING_REQUEST -> {
                if (_state.value == FloorState.HAS_PERMISSION) {
                    listener.stopTalking()
                    // The last speech packet and the Floor Release go on different ports: give the packet a head start
                    // so that the server has relayed it before it takes the floor back.
                    delay(RELEASE_AFTER_SPEECH_MS)
                }
                startRelease()
            }
            // §6.2.4.9.6: leave the queue: Floor Release, T100; T104 and T132 stop.
            FloorState.QUEUED -> { leaveQueue(); startRelease() }
            else -> Unit
        }
    }

    /**
     * The user asks for the queue position (§6.2.4.9.9): only while queued and before a grant (T132 not running).
     * Returns false when there is no queued request to ask about.
     */
    suspend fun requestQueuePosition(): Boolean = lock.withLock {
        if (_state.value != FloorState.QUEUED || _offered.value) return@withLock false
        queueTimer?.cancel()
        queueTimer = scope.launch {
            repeat(c104) {
                send(FloorMessage.queuePositionRequest(serverSsrc))
                delay(t104Ms)
            }
            lock.withLock {
                // T104 expired C104 times (§6.2.4.9.11): tell the user, withdraw the request.
                if (_state.value == FloorState.QUEUED && !_offered.value) {
                    listener.queueTimeout()
                    queueTimer = null // this job: leaveQueue must not cancel it before the release is sent
                    leaveQueue()
                    startRelease()
                }
            }
        }
        true
    }

    /** The user accepts the queued grant (§6.2.4.9.12). Returns false when no grant awaits acceptance. */
    suspend fun confirm(): Boolean = lock.withLock { confirmLocked() }

    private fun confirmLocked(): Boolean {
        if (_state.value != FloorState.QUEUED || !_offered.value) return false
        val (ssrc, duration) = offer ?: return false
        leaveQueue()
        _state.value = FloorState.HAS_PERMISSION
        currentMediaSsrc = ssrc; talker = null
        listener.granted(ssrc, duration)
        return true
    }

    /** Stop T104 and T132 and forget the queue position and any offered grant. */
    private fun leaveQueue() {
        queueTimer?.cancel(); queueTimer = null
        _queuePosition.value = null
        _offered.value = false
        offer = null
    }

    private suspend fun startRelease(dualFloor: Boolean = false) {
        currentMediaSsrc = null; followed = null // no longer ours, and no talker known (§6.2.4.6.6)
        _state.value = FloorState.PENDING_RELEASE
        val bits = indicator().let { if (dualFloor) it or FloorIndicator.DUAL_FLOOR else it }
        // The first one goes at once, not from the timer's job: a hang-up that follows stops T100 ([releaseCall]) and
        // must not take back the Floor Release of the user's own release.
        val release = FloorMessage.release(serverSsrc, indicator = bits)
        sendOnce(release)
        retransmit(release, t100Ms, c100, sentFirst = true) {
            // T100 expired C100 times: consider the floor released (§6.2.4.6.3).
            if (_state.value == FloorState.PENDING_RELEASE) _state.value = FloorState.NO_PERMISSION
        }
    }

    /**
     * TS 24.380 §6.2.4.7.2 (in any state, 'MCPTT call release - 1'): the call is going to be released or left: 1. no
     * more floor control messages, all timers stopped; 2. the media stops; 3. 'Releasing', until [stop] (§6.2.4.8.2).
     * A user who hangs up while talking has first released the floor: that one Floor Release is sent, not repeated.
     */
    suspend fun releaseCall() = lock.withLock {
        if (_state.value == FloorState.START_STOP || _state.value == FloorState.RELEASING) return@withLock
        timer?.cancel(); timer = null
        leaveQueue()
        val talking = _state.value == FloorState.HAS_PERMISSION
        try {
            if (talking) {
                listener.stopTalking()
                delay(RELEASE_AFTER_SPEECH_MS) // as [release]
                sendOnce(FloorMessage.release(serverSsrc, indicator = indicator()))
            }
        } finally {
            _state.value = FloorState.RELEASING
        }
    }

    /** The call ended (§6.2.4.8.2): stop everything, 'Start-stop'. */
    suspend fun stop() = lock.withLock {
        timer?.cancel()
        leaveQueue()
        if (_state.value == FloorState.HAS_PERMISSION) listener.stopTalking()
        _state.value = FloorState.START_STOP
    }

    /** A floor control message from the floor control server. */
    suspend fun receive(message: FloorMessage) = lock.withLock {
        if (_state.value == FloorState.START_STOP || _state.value == FloorState.RELEASING) return@withLock
        if (message.ackRequired) send(FloorMessage.ack(serverSsrc, message.type))
        when (message.type) {
            FloorType.GRANTED -> when (_state.value) {
                FloorState.PENDING_REQUEST -> {
                    timer?.cancel()
                    _state.value = FloorState.HAS_PERMISSION
                    currentMediaSsrc = message.mediaSsrc; talker = null
                    listener.granted(message.mediaSsrc ?: 0, message.durationSeconds)
                }
                // §6.2.4.9.4: a grant to our queued request: T104 stops, T132 starts, we stay queued until the user
                // accepts. The server repeats Floor Granted until our media arrives (T20): a repeat does not restart T132.
                FloorState.QUEUED -> if (!_offered.value) {
                    queueTimer?.cancel()
                    _queuePosition.value = null
                    _offered.value = true
                    offer = (message.mediaSsrc ?: 0) to message.durationSeconds
                    queueTimer = scope.launch {
                        delay(t132Ms)
                        lock.withLock {
                            // §6.2.4.9.13: T132 expired: Floor Release, 'U: has no permission'.
                            if (_state.value == FloorState.QUEUED && _offered.value) {
                                queueTimer = null // this job: leaveQueue must not cancel it before the release is sent
                                leaveQueue()
                                send(FloorMessage.release(serverSsrc, indicator = indicator()))
                                _state.value = FloorState.NO_PERMISSION
                                listener.queuedGrantLapsed()
                            }
                        }
                    }
                    listener.queuedGrantOffered(((t132Ms + 999) / 1000).toInt())
                    if (autoConfirm) confirmLocked()
                }
                FloorState.HAS_PERMISSION -> Unit // a retransmitted grant: already acknowledged
                FloorState.NO_PERMISSION -> if (grantExpected) {
                    _state.value = FloorState.HAS_PERMISSION
                    currentMediaSsrc = message.mediaSsrc; talker = null
                    listener.granted(message.mediaSsrc ?: 0, message.durationSeconds)
                }
                // A grant that crossed our release: release again (§6.2.4.6).
                FloorState.PENDING_RELEASE -> Unit
                else -> Unit
            }
            FloorType.DENY -> when (_state.value) {
                FloorState.PENDING_REQUEST -> {
                    timer?.cancel()
                    _state.value = FloorState.NO_PERMISSION
                    listener.denied(message.rejectCause, message.rejectText)
                }
                // §6.2.4.9.5: the queued request is denied: T104 stops.
                FloorState.QUEUED -> {
                    leaveQueue()
                    _state.value = FloorState.NO_PERMISSION
                    listener.denied(message.rejectCause, message.rejectText)
                }
                else -> Unit
            }
            FloorType.QUEUE_POSITION_INFO -> when (_state.value) {
                // §6.2.4.4.9: the request is queued: T101 stops, 'U: queued'.
                FloorState.PENDING_REQUEST -> {
                    timer?.cancel()
                    _state.value = FloorState.QUEUED
                    _queuePosition.value = message.queuePosition
                    listener.queued(message.queuePosition, message.queuePriority)
                }
                // §6.2.4.9.7: the position, as asked or as it changed: T104 stops.
                FloorState.QUEUED -> {
                    if (!_offered.value) {
                        queueTimer?.cancel(); queueTimer = null
                        _queuePosition.value = message.queuePosition
                        listener.queued(message.queuePosition, message.queuePriority)
                    }
                }
                else -> Unit
            }
            FloorType.TAKEN -> if (fresh(message)) {
                when (_state.value) {
                    // §6.2.4.4.11 7.: requested with pre-emptive floor priority, another took the floor: the request stays
                    // pending, T101 running; otherwise T101 stops, 'U: has no permission'.
                    FloorState.PENDING_REQUEST -> if (!preemptive) { timer?.cancel(); _state.value = FloorState.NO_PERMISSION }
                    FloorState.PENDING_RELEASE -> { timer?.cancel(); _state.value = FloorState.NO_PERMISSION }
                    FloorState.HAS_PERMISSION -> { listener.stopTalking(); _state.value = FloorState.NO_PERMISSION }
                    // §6.2.4.9.3: someone else talks; the request stays queued.
                    else -> Unit
                }
                currentMediaSsrc = message.mediaSsrc; talker = message.grantedParty
                listener.taken(message.grantedParty, message.mediaSsrc)
            }
            FloorType.IDLE -> if (fresh(message)) {
                when (_state.value) {
                    FloorState.PENDING_RELEASE -> { timer?.cancel(); _state.value = FloorState.NO_PERMISSION }
                    FloorState.HAS_PERMISSION -> { listener.stopTalking(); _state.value = FloorState.NO_PERMISSION }
                    // §6.2.4.9.8: the floor is idle: T104 stops, 'U: has no permission'.
                    FloorState.QUEUED -> { leaveQueue(); _state.value = FloorState.NO_PERMISSION }
                    else -> Unit
                }
                if (_state.value != FloorState.PENDING_REQUEST) { currentMediaSsrc = null; talker = null; listener.idle() }
            }
            // §6.2.4.5.4: the permission is revoked (pre-empted by a higher priority request, §4.1.1.4, or the talk time
            // ran out): 1-2 the user is told with the reason, 3 the media stops, 4-5 the Floor Release with the G-bit
            // (Dual floor) of the Floor Revoke, 6-7 T100 and 'U: pending Release'.
            FloorType.REVOKE -> if (_state.value == FloorState.HAS_PERMISSION) {
                listener.stopTalking()
                listener.revoked(message.rejectCause)
                startRelease(dualFloor = (message.floorIndicator ?: 0) and FloorIndicator.DUAL_FLOOR != 0)
            }
            FloorType.ACK -> Unit
        }
    }

    /** Idle and Taken carry a sequence number; drop ones older than the last seen (§6.2.4.3). */
    private fun fresh(message: FloorMessage): Boolean {
        val seq = message.sequence ?: return true
        val last = lastSequence
        if (last != null && ((seq - last) and 0xffff) >= 0x8000 && seq != last) return false
        lastSequence = seq
        return true
    }

    /** Send [message] now; one that the socket refuses is lost, as on the network. */
    private suspend fun sendOnce(message: FloorMessage) { try { send(message) } catch (e: java.io.IOException) { } }

    private fun retransmit(message: FloorMessage, periodMs: Long, limit: Int, sentFirst: Boolean = false, expired: suspend () -> Unit) {
        timer?.cancel()
        timer = scope.launch {
            repeat(limit) {
                if (it > 0 || !sentFirst) send(message)
                delay(periodMs)
            }
            lock.withLock { expired() }
        }
    }

    companion object {
        /** Two speech frames: the time between the last packet and the Floor Release (see [release]). */
        const val RELEASE_AFTER_SPEECH_MS = 40L
    }
}
