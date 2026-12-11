//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcptt

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.async
import kotlinx.coroutines.launch
import org.openmcx.client.media.AmrWb
import org.openmcx.client.media.AudioDevices
import org.openmcx.client.media.AudioSink
import org.openmcx.client.media.AudioSource
import org.openmcx.client.media.JitterBuffer
import org.openmcx.client.media.RtpPacket
import org.openmcx.client.media.SpeechCodecFactory
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.concurrent.CopyOnWriteArrayList

/** A record of one talk burst's payloads, for the end-to-end speech checks. */
class TalkBurst(
    val direction: String, // "sent" or "received"
    val ssrc: Long,
    /** Wall-clock milliseconds: first packet sent or received. */
    @Volatile var startedAt: Long,
) {
    /** SHA-256 (first 8 octets, hex) of every AMR-WB RTP payload, in order. */
    val payloadHashes: MutableList<String> = CopyOnWriteArrayList()
    /** Sent: when the floor was requested and granted. Received: when the first frame was played out. */
    @Volatile var requestedAt: Long = 0
    @Volatile var grantedAt: Long = 0
    @Volatile var firstPlayoutAt: Long = 0
    @Volatile var concealed: Int = 0
    @Volatile var late: Int = 0
}

/** The UDP ports of one call: RTP, RTCP (advertised, silent) and floor control. */
class MediaPorts private constructor(val audio: DatagramSocket, val rtcp: DatagramSocket, val floor: DatagramSocket) {
    val audioPort get() = audio.localPort
    val floorPort get() = floor.localPort

    fun close() { audio.close(); rtcp.close(); floor.close() }

    companion object {
        private val random = SecureRandom()

        /** Bind audio on an even port P, RTCP on P+1 and floor on P+2, within [range]. */
        fun bind(address: InetAddress, range: IntRange): MediaPorts {
            val slots = (range.first..range.last - 2 step 4).map { it + (it and 1) }.shuffled(random)
            for (p in slots) {
                val sockets = mutableListOf<DatagramSocket>()
                try {
                    for (port in listOf(p, p + 1, p + 2)) sockets += DatagramSocket(InetSocketAddress(address, port))
                    return MediaPorts(sockets[0], sockets[1], sockets[2])
                } catch (e: java.net.BindException) {
                    sockets.forEach { it.close() }
                }
            }
            throw java.io.IOException("no free media ports in $range")
        }
    }
}

/**
 * The media plane of one MCPTT call: floor control on its UDP port, RTP speech on the
 * audio port, both symmetric (sent from the socket they are received on, as the server
 * requires). A talk burst runs while the floor participant holds permission.
 */
class MediaSession(
    private val scope: CoroutineScope,
    private val ports: MediaPorts,
    val local: LocalMedia,
    private val codecs: SpeechCodecFactory,
    private val audio: AudioDevices,
    private val amrMode: Int,
    private val onEvent: (String) -> Unit = {},
) : FloorListener {
    @Volatile private var remote: RemoteMedia? = null
    lateinit var floor: FloorParticipant
        private set
    val isStarted: Boolean get() = this::floor.isInitialized
    private val jobs = mutableListOf<Job>()
    private var talking: Job? = null
    private var playout: Job? = null
    /** The speech encoder, kept for the call: making one takes a phone up to a few hundred milliseconds. */
    private var encoder: org.openmcx.client.media.SpeechEncoder? = null
    private val encoderLock = Any()
    /** The microphone, opened when PTT is pressed so that speech is sent from the grant on (see [prepareTalk]). */
    @Volatile private var preparing: kotlinx.coroutines.Deferred<AudioSource?>? = null
    private val jitter = JitterBuffer()
    private var sink: AudioSink? = null
    private var decoder: org.openmcx.client.media.SpeechDecoder? = null
    private var sequence = SecureRandom().nextInt(0xffff)
    private var timestamp = SecureRandom().nextInt().toLong() and 0xffffffffL
    private var receivingSsrc: Long? = null
    @Volatile private var playingBurst: TalkBurst? = null
    /**
     * The call's protection (TS 33.180 7.4, 7.5, 9.4): SRTP for speech under the PCK or GMK, SRTCP for floor control
     * under the CSK. A packet it refuses to protect is not sent, one it cannot authenticate is dropped; never clear.
     */
    @Volatile var protection: org.openmcx.client.mcvideo.CallProtection? = null

    val bursts: MutableList<TalkBurst> = CopyOnWriteArrayList()
    /** When the user last pressed PTT, for the access time (TS 22.179 KPI 1). */
    @Volatile var requestedAt: Long = 0
    /**
     * A call over a pre-established session (TS 24.379 §8, TS 24.380 §9.2.2): its ports are the session's and stay
     * open when the call ends ([stop]); the session's call control messages ("MCPC") on the control channel go to
     * the session's one reader of the control channel, which hands this call's floor control to [floorPacket]
     * (TS 24.380 §4.1.2.1).
     */
    @Volatile var keepPorts = false
    @Volatile var externalFloor = false
    /**
     * RFC 7983 with RFC 8445 §7: the STUN packets (ICE checks and keep-alives) of the speech socket, for the
     * pre-established session's ICE agent during a call over it; without one they are dropped.
     */
    @Volatile var stunSink: ((ByteArray, InetSocketAddress) -> Unit)? = null
    @Volatile private var stopped = false

    /** Listener for the call's own floor events (the UI and the service). */
    var floorEvents: FloorListener? = null
    /**
     * A call without floor control (TS 24.379 §11.1.2): both parties speak at once, like a telephone call. The
     * microphone is sent from the start to the end of the call, unless [muted]; no floor message is exchanged.
     */
    val duplex: Boolean get() = remote?.floorControl == false
    /** Duplex calls: the microphone is not sent (the RTP timestamps still advance). */
    @Volatile var muted = false

    /**
     * Start once the SDP negotiation is done (the call is established). [implicit]: our implicit floor request was
     * accepted (TS 24.380 §6.2.4.2.2 step 4), with [grantedSsrc] when the answer granted the floor ("mc_granted").
     * [indicator] gives the Floor Indicator of our floor messages (§6.2.4.3.5). The floor participant is started before
     * the floor port is read, so that the messages that arrived before the 200 (OK) (held by the socket, step 2) are
     * received in its state.
     */
    /**
     * Start receiving the media of [remote], and its floor control; without floor control, speak at once unless
     * [speakLater] (an answerer speaks once its answer is sent: [speakWithoutFloor]).
     */
    fun start(remote: RemoteMedia, priority: Int? = remote.floorPriority, implicit: Boolean = false, grantedSsrc: Long? = null,
              indicator: () -> Int = { FloorIndicator.NORMAL }, speakLater: Boolean = false) {
        this.remote = remote
        floor = FloorParticipant(scope, remote.floorSsrc ?: local.floorSsrc, ::sendFloor, this, priority, indicator = indicator)
        jobs += scope.launch(Dispatchers.IO) { receiveAudio() }
        if (!remote.floorControl) {
            if (!speakLater) speakWithoutFloor()
            return
        }
        jobs += scope.launch(Dispatchers.IO) {
            if (implicit) floor.startImplicit(grantedSsrc) else floor.start()
            if (!externalFloor) receiveFloor()
        }
    }

    /** A call without floor control: speak, with the SSRC our SDP announced (TS 24.379 §11.1.2). */
    fun speakWithoutFloor() {
        val r = remote ?: return
        if (stopped || r.floorControl || talking != null) return
        talking = scope.launch(Dispatchers.IO) { talk(r, local.audioSsrc, null) }
    }

    private suspend fun sendFloor(message: FloorMessage) {
        val r = remote ?: return
        val clear = message.encode()
        val data = protection?.let { it.protectControl(clear) ?: return onEvent("floor → $message not sent: no usable floor key") } ?: clear
        onEvent("floor → ${message}")
        kotlinx.coroutines.withContext(Dispatchers.IO) {
            ports.floor.send(DatagramPacket(data, data.size, InetSocketAddress(r.address, r.floorPort)))
        }
    }

    /** A floor control packet of this call, already opened, from the pre-established session's reader. */
    suspend fun floorPacket(clear: ByteArray) {
        if (stopped || !this::floor.isInitialized) return
        val message = try { FloorMessage.decode(clear) } catch (e: FloorCodecError) { onEvent("floor: bad packet: ${e.message}"); return }
        onEvent("floor ← $message")
        floor.receive(message)
    }

    private suspend fun receiveFloor() {
        val buffer = ByteArray(1500)
        while (scope.isActive) {
            val packet = DatagramPacket(buffer, buffer.size)
            // A floor socket handed over from a pre-established session (TS 24.379 §6.2.3.1.1 6)) keeps its read timeout
            // (McpttPreSession.SOCKET_TIMEOUT_MS): a quiet floor channel is no reason to stop reading it.
            try { ports.floor.receive(packet) } catch (e: java.net.SocketTimeoutException) { if (stopped) return else continue }
            catch (e: Exception) { return }
            val raw = buffer.copyOf(packet.length)
            if (org.openmcx.client.mcvideo.CallProtection.isStun(raw)) continue
            val clear = protection?.let { it.unprotectControl(raw) ?: run { onEvent("floor: packet failed authentication, dropped"); null } } ?: raw
            if (clear == null) continue
            val message = try { FloorMessage.decode(clear) } catch (e: FloorCodecError) {
                onEvent("floor: bad packet: ${e.message}"); continue
            }
            onEvent("floor ← $message")
            floor.receive(message)
        }
    }

    private suspend fun receiveAudio() {
        val buffer = ByteArray(1500)
        while (scope.isActive) {
            val packet = DatagramPacket(buffer, buffer.size)
            try { ports.audio.receive(packet) } catch (e: java.net.SocketTimeoutException) { if (stopped) return else continue } catch (e: Exception) { return }
            if (stopped) return
            if (org.openmcx.client.mcvideo.CallProtection.isStun(buffer, packet.length)) {
                stunSink?.let { sink -> runCatching { sink(buffer.copyOf(packet.length), packet.socketAddress as InetSocketAddress) } }
                continue
            }
            audioPacket(buffer, packet.length)
        }
    }

    private var burst: TalkBurst? = null
    private val audioLock = Any()

    /**
     * A speech packet of this call read by another reader of its speech socket: the pre-established session's, which
     * reads it until the call's media start ([McpttPreSession]) and may hold the first packet when they do.
     */
    fun audioPacket(data: ByteArray) {
        if (stopped || !isStarted) return
        audioPacket(data, data.size)
    }

    private fun audioPacket(buffer: ByteArray, length: Int): Unit = synchronized(audioLock) {
        val received = protection?.let { it.unprotectRtp(buffer.copyOf(length)) ?: return }
        val rtp = (if (received != null) RtpPacket.parse(received, received.size) else RtpPacket.parse(buffer, length)) ?: return
        if (!duplex && !floor.renders(rtp.ssrc)) return
        val current = burst?.takeIf { it.ssrc == rtp.ssrc } ?: TalkBurst("received", rtp.ssrc, System.currentTimeMillis()).also {
            bursts += it
            burst = it
            receivingSsrc = rtp.ssrc
            jitter.reset()
        }
        // Playout stops after a second without speech; it starts again with the next packet.
        startPlayout(current)
        current.payloadHashes += hash(rtp.payload)
        val frames = try { AmrWb.unpack(rtp.payload, remote?.octetAligned == true) } catch (e: IllegalArgumentException) { return }
        jitter.push(rtp.timestamp, frames, System.currentTimeMillis())
        reportRendering()
    }

    /** The floor participant state the rendering of the current talk burst was last reported in. */
    @Volatile private var rendering: FloorState? = null

    /**
     * TS 24.380 §6.2.4.3.4, §6.2.4.4.7, §6.2.4.6.6 ("shall request the MCPTT client to start rendering the received RTP
     * media packets"): reported once per talk burst and again in each floor participant state it goes on in.
     */
    private fun reportRendering() {
        if (duplex) return
        val state = floor.state.value
        if (state == rendering || state == FloorState.START_STOP || state == FloorState.HAS_PERMISSION || state == FloorState.RELEASING) return
        rendering = state
        floorEvents?.rendering(state)
    }

    private fun startPlayout(burst: TalkBurst) {
        playingBurst = burst
        if (playout?.isActive == true) return
        playout = scope.launch(Dispatchers.IO) {
            val out = audio.sink().also { sink = it }
            val dec = codecs.decoder().also { decoder = it }
            var idle = 0
            try {
                var next = System.nanoTime()
                while (isActive && idle < 50) { // stop after 1 s without frames
                    val frame = when (val p = jitter.pull()) {
                        is JitterBuffer.Pull.Frame -> { idle = 0; dec.decode(p.frame) }
                        JitterBuffer.Pull.Lost -> { idle = 0; dec.decode(null) }
                        JitterBuffer.Pull.Silence -> { idle++; null }
                    }
                    if (frame != null) {
                        playingBurst?.let { b -> if (b.firstPlayoutAt == 0L) b.firstPlayoutAt = System.currentTimeMillis() }
                        out.write(frame)
                    }
                    playingBurst?.let { b -> b.concealed = jitter.concealed; b.late = jitter.late }
                    next += 20_000_000L
                    delay(((next - System.nanoTime()) / 1_000_000).coerceAtLeast(0))
                }
            } finally {
                out.close(); dec.close(); sink = null; decoder = null
            }
        }
    }

    private fun speechEncoder(): org.openmcx.client.media.SpeechEncoder =
        synchronized(encoderLock) { encoder ?: codecs.encoder(AmrWb.sendMode(amrMode, remote?.modeSet ?: emptyList())).also { encoder = it } }

    /**
     * PTT pressed: open the microphone (and the encoder) while the floor is requested, so that sending starts when it
     * is granted rather than after the phone has set them up (up to some 400 ms, cut from the start of what is said).
     * The recorder buffers only a few frames, so nothing said long before the grant is sent.
     */
    fun prepareTalk() {
        if (!isStarted || duplex || preparing != null) return
        preparing = scope.async(Dispatchers.IO) { runCatching { speechEncoder(); audio.source(duplex = false) }.getOrNull() }
    }

    /** The floor was not granted after all (released, denied, failed): close the microphone opened for it. */
    fun cancelPrepared() {
        val p = preparing ?: return
        preparing = null
        scope.launch { runCatching { p.await()?.close() } }
    }

    private suspend fun takeSource(): AudioSource {
        val p = preparing
        preparing = null
        return p?.await() ?: audio.source(duplex = duplex)
    }

    // FloorListener: the participant's decisions drive the media.

    override fun granted(mediaSsrc: Long, durationSeconds: Int?) {
        rendering = null
        floorEvents?.granted(mediaSsrc, durationSeconds)
        val r = remote ?: return
        talking?.cancel()
        talking = scope.launch(Dispatchers.IO) { talk(r, mediaSsrc, durationSeconds) }
    }

    private suspend fun talk(r: RemoteMedia, ssrc: Long, durationSeconds: Int?) {
        val grantedAt = System.currentTimeMillis()
        val burst = TalkBurst("sent", ssrc, 0).also { it.requestedAt = requestedAt; it.grantedAt = grantedAt; bursts += it }
        val source = takeSource()
        val encoder = speechEncoder()
        val target = InetSocketAddress(r.address, r.audioPort)
        val pcm = ShortArray(AmrWb.FRAME_SAMPLES)
        val limit = durationSeconds?.let { System.currentTimeMillis() + it * 1000L }
        var first = true
        try {
            while (currentCoroutineContext().isActive && (duplex || floor.state.value == FloorState.HAS_PERMISSION)) {
                if (!source.read(pcm)) break
                if (!currentCoroutineContext().isActive) break
                if (limit != null && System.currentTimeMillis() >= limit) break
                if (muted) { timestamp = (timestamp + AmrWb.FRAME_SAMPLES) and 0xffffffffL; first = true; continue }
                val frame = encoder.encode(pcm)
                if (frame.ft == AmrWb.FT_NO_DATA) continue
                val payload = AmrWb.pack(listOf(frame), r.octetAligned)
                val clear = RtpPacket(r.payloadType, sequence, timestamp, ssrc, payload, marker = first).encode()
                val packet = protection.let { if (it == null) clear else it.protectRtp(clear) }
                if (packet != null) ports.audio.send(DatagramPacket(packet, packet.size, target))
                if (first) burst.startedAt = System.currentTimeMillis()
                burst.payloadHashes += hash(payload)
                sequence = (sequence + 1) and 0xffff
                timestamp = (timestamp + AmrWb.FRAME_SAMPLES) and 0xffffffffL
                first = false
            }
        } finally {
            source.close()
        }
        // The source ended (a file) or the granted time is up: release the floor, from outside
        // this job, since releasing waits for the job to end.
        if (!duplex && floor.state.value == FloorState.HAS_PERMISSION) scope.launch { floor.release() }
    }

    override suspend fun stopTalking() {
        val job = talking
        if (job != null && job != currentCoroutineContext()[Job]) job.cancelAndJoin()
        floorEvents?.stopTalking()
    }
    override fun taken(party: String?, mediaSsrc: Long?) { rendering = null; floorEvents?.taken(party, mediaSsrc) }
    override fun idle() { rendering = null; floorEvents?.idle() }
    override fun denied(cause: Int?, text: String?) { cancelPrepared(); floorEvents?.denied(cause, text) }
    override fun revoked(cause: Int?) { cancelPrepared(); floorEvents?.revoked(cause) }
    override fun requestFailed() { cancelPrepared(); floorEvents?.requestFailed() }
    override fun queued(position: Int?, priority: Int?) { floorEvents?.queued(position, priority) }
    override fun queuedGrantOffered(seconds: Int) { floorEvents?.queuedGrantOffered(seconds) }
    override fun queuedGrantLapsed() { cancelPrepared(); floorEvents?.queuedGrantLapsed() }
    override fun queueTimeout() { cancelPrepared(); floorEvents?.queueTimeout() }

    /** TS 24.380 §6.2.4.7.2: the call is about to be released (BYE) or left (REFER "BYE"): its floor control ends now. */
    suspend fun releaseCall() { if (this::floor.isInitialized) floor.releaseCall() }

    suspend fun stop() {
        stopped = true
        if (this::floor.isInitialized) floor.stop()
        cancelPrepared()
        talking?.cancelAndJoin()
        synchronized(encoderLock) { encoder?.close(); encoder = null }
        playout?.cancel()
        jobs.forEach { it.cancel() }
        if (!keepPorts) ports.close()
    }

    private fun hash(payload: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(payload).take(8).joinToString("") { "%02x".format(it) }
}
