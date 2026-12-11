//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.media.AmrWb
import org.openmcx.client.media.AudioDevices
import org.openmcx.client.media.AudioSink
import org.openmcx.client.media.AudioSource
import org.openmcx.client.media.EncodedPicture
import org.openmcx.client.media.RtpPacket
import org.openmcx.client.media.SpeechCodecFactory
import org.openmcx.client.media.SpeechDecoder
import org.openmcx.client.media.SpeechEncoder
import org.openmcx.client.media.VideoCapture
import org.openmcx.client.media.VideoDevices
import org.openmcx.client.media.VideoFormat
import org.openmcx.client.media.VideoRenderer
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import kotlin.concurrent.thread

/** The media session against a fake MCVideo server on the loopback interface. */
class VideoMediaSessionTest {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val loopback = InetAddress.getLoopbackAddress()
    private val rendered = mutableListOf<List<ByteArray>>()
    private val resets = java.util.concurrent.atomic.AtomicInteger()

    @After fun tearDown() = scope.cancel()

    /** A camera that sends an IDR then P pictures every 20 ms, with a 3000-octet slice to force FU-A. */
    private val devices = object : VideoDevices {
        override fun capture(format: VideoFormat, output: (EncodedPicture) -> Unit): VideoCapture {
            var running = true
            thread {
                var n = 0
                while (running) {
                    val nals = if (n % 30 == 0) listOf(byteArrayOf(0x67, 1, 2), byteArrayOf(0x68, 3), ByteArray(3000) { (it + n).toByte() }.also { it[0] = 0x65 })
                    else listOf(ByteArray(400) { (it * n).toByte() }.also { it[0] = 0x41 })
                    output(EncodedPicture(nals, System.nanoTime() / 1000))
                    n++; Thread.sleep(20)
                }
            }
            return object : VideoCapture { override fun requestKeyFrame() {}; override fun close() { running = false } }
        }
        override fun renderer() = object : VideoRenderer {
            override fun render(nals: List<ByteArray>, presentationUs: Long): Boolean { synchronized(rendered) { rendered += nals }; return true }
            override fun reset() { resets.incrementAndGet() }
            override fun close() {}
        }
    }

    private val silence = object : AudioDevices {
        override fun source(duplex: Boolean) = object : AudioSource { override fun read(frame: ShortArray): Boolean { Thread.sleep(20); frame.fill(0); return true }; override fun close() {} }
        override fun sink() = object : AudioSink { override fun write(frame: ShortArray) {}; override fun close() {} }
    }
    private val codecs = object : SpeechCodecFactory {
        override fun encoder(mode: Int) = object : SpeechEncoder {
            override fun encode(pcm: ShortArray) = AmrWb.Frame(2, true, ByteArray((AmrWb.frameBits(2) + 7) / 8))
            override fun close() {}
        }
        override fun decoder() = object : SpeechDecoder { override fun decode(frame: AmrWb.Frame?) = ShortArray(AmrWb.FRAME_SAMPLES); override fun close() {} }
    }

    private fun receive(socket: DatagramSocket, timeoutMs: Int = 3000): Pair<ByteArray, InetSocketAddress>? {
        socket.soTimeout = timeoutMs
        val buffer = ByteArray(2048)
        val p = DatagramPacket(buffer, buffer.size)
        return try { socket.receive(p); buffer.copyOf(p.length) to (p.socketAddress as InetSocketAddress) } catch (e: SocketTimeoutException) { null }
    }

    @Test fun grantedTransmissionSendsVideoAndAudioWithTheGrantedSsrcs() = runBlocking {
        val server = listOf(DatagramSocket(0, loopback), DatagramSocket(0, loopback), DatagramSocket(0, loopback)) // audio, video, control
        val ports = VideoPorts.bind(loopback, 30000..30400)
        val local = LocalVideoMedia("127.0.0.1", ports.audio.localPort, ports.video.localPort, ports.control.localPort, 111, 222, 333)
        val session = VideoMediaSession(scope, ports, local, VideoFormat(320, 240, 15, 300_000), devices, codecs, silence, 2)
        val remote = RemoteVideoMedia("127.0.0.1", server[0].localPort, 96, false, server[1].localPort, 97, server[2].localPort, 4242, null)
        session.start(remote, 97)
        delay(100)
        session.control.request()
        val (request, from) = receive(server[2])!!
        val req = TransmissionMessage.decode(request)
        assertEquals(TxType.REQUEST, req.type); assertEquals(4242L, req.ssrc)
        assertEquals(ports.control.localPort, from.port) // symmetric: sent from the control socket
        val granted = TransmissionMessage(TxType.GRANTED, 111, fields = listOf(
            TxField.AUDIO_SSRC to TransmissionMessage.ssrcValue(0xaaaa), TxField.VIDEO_SSRC to TransmissionMessage.ssrcValue(0xbbbb))).encode()
        server[2].send(DatagramPacket(granted, granted.size, from))
        // Video: FU-A fragments of the IDR then pictures, all with the granted SSRC, reassembling cleanly.
        val depacketizer = H264Depacketizer()
        val pictures = mutableListOf<List<ByteArray>>()
        withTimeout(5000) {
            while (pictures.size < 5) {
                val (bytes, src) = receive(server[1])!!
                val rtp = RtpPacket.parse(bytes)!!
                assertEquals(0xbbbbL, rtp.ssrc); assertEquals(97, rtp.payloadType); assertEquals(ports.video.localPort, src.port)
                assertTrue(rtp.payload.size <= H264Rtp.MAX_PAYLOAD)
                pictures += depacketizer.push(rtp.sequence, rtp.timestamp, rtp.marker, rtp.payload)
            }
        }
        assertTrue(H264Rtp.isKeyFrame(pictures.first()))
        assertEquals(0, depacketizer.lost)
        val audio = RtpPacket.parse(receive(server[0])!!.first)!!
        assertEquals(0xaaaaL, audio.ssrc); assertEquals(96, audio.payloadType)
        withTimeout(2000) { while (session.stats.picturesSent.get() < 5) delay(10) } // counted once a picture is out
        // Release: the camera stops and a Transmission end request goes to the server (TS 24.581 §6.2.4.5.3).
        session.control.release()
        var released = false
        while (!released) released = TransmissionMessage.decode(receive(server[2])!!.first).type == TxType.END_REQUEST
        session.stop()
        server.forEach { it.close() }
    }

    /**
     * A camera that cannot start (none on the device) does not end the granted transmission: its audio goes out all the
     * same, and the release still sends the Transmission end request (TS 24.581 §6.2.4.5.3).
     */
    @Test fun grantedTransmissionWithoutACameraSendsAudio() = runBlocking {
        val server = listOf(DatagramSocket(0, loopback), DatagramSocket(0, loopback), DatagramSocket(0, loopback))
        val ports = VideoPorts.bind(loopback, 30000..30400)
        val local = LocalVideoMedia("127.0.0.1", ports.audio.localPort, ports.video.localPort, ports.control.localPort, 111, 222, 333)
        val noCamera = object : VideoDevices {
            override fun capture(format: VideoFormat, output: (EncodedPicture) -> Unit): VideoCapture = throw NoSuchElementException("no camera")
            override fun renderer() = devices.renderer()
        }
        val events = java.util.concurrent.CopyOnWriteArrayList<String>()
        val session = VideoMediaSession(scope, ports, local, VideoFormat(320, 240, 15, 300_000), noCamera, codecs, silence, 2) { events += it }
        session.start(RemoteVideoMedia("127.0.0.1", server[0].localPort, 96, false, server[1].localPort, 97, server[2].localPort, 4242, null), 97)
        delay(100)
        session.control.request()
        val (_, from) = receive(server[2])!!
        val granted = TransmissionMessage(TxType.GRANTED, 111, fields = listOf(
            TxField.AUDIO_SSRC to TransmissionMessage.ssrcValue(0xaaaa), TxField.VIDEO_SSRC to TransmissionMessage.ssrcValue(0xbbbb))).encode()
        server[2].send(DatagramPacket(granted, granted.size, from))
        val audio = RtpPacket.parse(receive(server[0])!!.first)!!
        assertEquals(0xaaaaL, audio.ssrc)
        assertEquals(TxState.HAS_PERMISSION, session.control.state.value)
        assertTrue(events.toString(), events.any { it.startsWith("camera failed") })
        assertEquals(null, receive(server[1], 300))
        session.control.release()
        var released = false
        while (!released) released = TransmissionMessage.decode(receive(server[2])!!.first).type == TxType.END_REQUEST
        session.stop()
        server.forEach { it.close() }
    }

    @Test fun receptionIsAcceptedAndVideoDecodedFromTheKeyPicture() = runBlocking {
        val server = listOf(DatagramSocket(0, loopback), DatagramSocket(0, loopback), DatagramSocket(0, loopback))
        val ports = VideoPorts.bind(loopback, 30000..30400)
        val local = LocalVideoMedia("127.0.0.1", ports.audio.localPort, ports.video.localPort, ports.control.localPort, 111, 222, 333)
        val session = VideoMediaSession(scope, ports, local, VideoFormat(320, 240, 15, 300_000), devices, codecs, silence, 2)
        session.start(RemoteVideoMedia("127.0.0.1", server[0].localPort, 96, false, server[1].localPort, 97, server[2].localPort, 4242, null), 97)
        delay(100)
        val control = InetSocketAddress(loopback, ports.control.localPort)
        fun sendControl(m: TransmissionMessage) { val b = m.encode(); server[2].send(DatagramPacket(b, b.size, control)) }
        sendControl(TransmissionMessage(TxType.TAKEN, 111, fields = listOf(TxField.TRANSMITTING_USER_ID to "sip:bob.mcvideo@mcx.test".toByteArray())))
        sendControl(TransmissionMessage(TxType.MEDIA_RECEPTION_NOTIFICATION, 111, fields = listOf(TxField.USER_ID to "sip:bob.mcvideo@mcx.test".toByteArray())))
        assertEquals(TxType.RECEIVE_MEDIA_REQUEST, TransmissionMessage.decode(receive(server[2])!!.first).type)
        sendControl(TransmissionMessage(TxType.RECEIVE_MEDIA_RESPONSE, 111))
        // A message for someone else's SSRC is ignored.
        sendControl(TransmissionMessage(TxType.IDLE, 999))
        // The response is handled on the control port's own coroutine: video before it is discarded (TS 24.581 §6.2.5.1).
        withTimeout(2000) { while (!session.control.receiving) delay(10) }
        // Video joining mid-stream: a P picture first (skipped), then an IDR and more.
        val video = InetSocketAddress(loopback, ports.video.localPort)
        var seq = 1
        fun sendPicture(nals: List<ByteArray>, ts: Long) = H264Rtp.packetize(nals).forEach { p ->
            val b = RtpPacket(97, seq++, ts, 0xcccc, p.bytes, p.marker).encode(); server[1].send(DatagramPacket(b, b.size, video))
        }
        sendPicture(listOf(byteArrayOf(0x41, 9, 9)), 1000)
        sendPicture(listOf(byteArrayOf(0x67, 1), byteArrayOf(0x68, 2), ByteArray(2500) { 7 }.also { it[0] = 0x65 }), 7000)
        sendPicture(listOf(byteArrayOf(0x41, 5, 5)), 13000)
        withTimeout(3000) { while (session.stats.picturesReceived.get() < 2) delay(20) }
        assertEquals(1, session.stats.skippedBeforeKey.get())
        assertEquals("sip:bob.mcvideo@mcx.test", session.control.transmitter)
        assertTrue(session.control.receiving)
        assertEquals(TxState.NO_PERMISSION, session.control.state.value)
        assertEquals(2, session.stats.received.size)
        session.stop()
        server.forEach { it.close() }
    }

    /** The same transmitter's next transmission (same SSRC, RTP time back to an earlier value) starts a new stream. */
    @Test fun aNewTransmissionWithTheSameSsrcStartsAfresh() = runBlocking {
        val server = listOf(DatagramSocket(0, loopback), DatagramSocket(0, loopback), DatagramSocket(0, loopback))
        val ports = VideoPorts.bind(loopback, 30000..30400)
        val local = LocalVideoMedia("127.0.0.1", ports.audio.localPort, ports.video.localPort, ports.control.localPort, 111, 222, 333)
        val session = VideoMediaSession(scope, ports, local, VideoFormat(320, 240, 15, 300_000), devices, codecs, silence, 2)
        session.start(RemoteVideoMedia("127.0.0.1", server[0].localPort, 96, false, server[1].localPort, 97, server[2].localPort, 4242, null), 97)
        delay(100)
        val video = InetSocketAddress(loopback, ports.video.localPort)
        var seq = 1
        fun sendPicture(nals: List<ByteArray>, ts: Long) = H264Rtp.packetize(nals).forEach { p ->
            val b = RtpPacket(97, seq++, ts, 0xcccc, p.bytes, p.marker).encode(); server[1].send(DatagramPacket(b, b.size, video))
        }
        // The server announces the transmission, received automatically (§6.2.5.3.2 step 5): without it the video is discarded.
        session.control.receive(TransmissionMessage(TxType.MEDIA_TRANSMISSION_NOTIFICATION, 111, fields = listOf(
            TxField.TRANSMITTING_USER_ID to "sip:bob.mcvideo@mcx.test".toByteArray(), TxField.RECEPTION_MODE to TransmissionMessage.u16(0))))
        val key = listOf(byteArrayOf(0x67, 1), byteArrayOf(0x68, 2), ByteArray(600) { 7 }.also { it[0] = 0x65 })
        // The first transmission: a key picture and a P picture, 10 s into the stream.
        sendPicture(key, 900_000); sendPicture(listOf(byteArrayOf(0x41, 5, 5)), 903_000)
        withTimeout(3000) { while (session.stats.picturesReceived.get() < 2) delay(20) }
        val before = resets.get()
        // The next one starts 9 s earlier in RTP time: its P picture before a key picture is not decoded.
        sendPicture(listOf(byteArrayOf(0x41, 6, 6)), 93_000)
        sendPicture(key, 96_000); sendPicture(listOf(byteArrayOf(0x41, 7, 7)), 99_000)
        withTimeout(3000) { while (session.stats.picturesReceived.get() < 4) delay(20) }
        assertEquals(1, session.stats.skippedBeforeKey.get())
        assertEquals(before + 1, resets.get())
        session.stop()
        server.forEach { it.close() }
    }

    /** RTP time keeps increasing from one transmission to the next (the receiver would otherwise see the next start in the past). */
    @Test fun theNextTransmissionContinuesTheRtpTime() = runBlocking {
        val server = listOf(DatagramSocket(0, loopback), DatagramSocket(0, loopback), DatagramSocket(0, loopback))
        val ports = VideoPorts.bind(loopback, 30000..30400)
        val local = LocalVideoMedia("127.0.0.1", ports.audio.localPort, ports.video.localPort, ports.control.localPort, 111, 222, 333)
        val session = VideoMediaSession(scope, ports, local, VideoFormat(320, 240, 15, 300_000), devices, codecs, silence, 2)
        session.start(RemoteVideoMedia("127.0.0.1", server[0].localPort, 96, false, server[1].localPort, 97, server[2].localPort, 4242, null), 97)
        delay(100)
        val granted = TransmissionMessage(TxType.GRANTED, 111, fields = listOf(
            TxField.AUDIO_SSRC to TransmissionMessage.ssrcValue(0xaaaa), TxField.VIDEO_SSRC to TransmissionMessage.ssrcValue(0xbbbb))).encode()
        /** One transmission of about [ms]: the RTP times of its video packets, in order. */
        suspend fun transmission(ms: Long): List<Long> {
            session.control.request()
            var request: Pair<ByteArray, InetSocketAddress>
            do { request = receive(server[2])!! } while (TransmissionMessage.decode(request.first).type != TxType.REQUEST)
            server[2].send(DatagramPacket(granted, granted.size, request.second))
            val times = mutableListOf<Long>()
            val end = System.currentTimeMillis() + ms
            while (System.currentTimeMillis() < end) receive(server[1], 500)?.let { times += RtpPacket.parse(it.first)!!.timestamp }
            session.control.release()
            // The server answers the end request (TS 24.581 §6.2.4.6.4); Idle follows: no transmitter until the next.
            var release: Pair<ByteArray, InetSocketAddress>
            do { release = receive(server[2])!! } while (TransmissionMessage.decode(release.first).type != TxType.END_REQUEST)
            val response = TransmissionMessage(TxType.END_RESPONSE, 111).encode()
            server[2].send(DatagramPacket(response, response.size, release.second))
            val idle = TransmissionMessage(TxType.IDLE, 111).encode()
            server[2].send(DatagramPacket(idle, idle.size, release.second))
            withTimeout(3000) { while (session.control.state.value != TxState.NO_PERMISSION) delay(10) }
            delay(300)
            while (receive(server[1], 100) != null) Unit // what was still on its way
            return times
        }
        val first = transmission(1500)
        val second = transmission(500)
        assertTrue(first.size > 10 && second.isNotEmpty())
        // Unsigned 32-bit RTP times, compared as a step (wrap-around safe).
        assertTrue("second starts at ${second.first()}, first ended at ${first.last()}", (second.first() - first.last()).toInt() > 0)
        session.stop()
        server.forEach { it.close() }
    }

    /**
     * TS 24.581 §6.2.5.1, §6.2.5.5.2, §6.2.5.5.5 step 4, §6.2.5.3.5: with transmission control, audio and video are received
     * in 'U: has permission to receive' only, and discarded before the notification and after the reception's end.
     */
    @Test fun mediaOutsideThePermissionToReceiveIsDiscarded() = runBlocking {
        val (server, ports, session) = receiver(transmissionControl = true)
        val (video, audio) = streams(server, ports)
        video(); audio()
        delay(300)
        assertEquals(0, session.stats.picturesReceived.get()); assertEquals(0, session.stats.audioReceived.get())
        session.control.receive(TransmissionMessage(TxType.MEDIA_TRANSMISSION_NOTIFICATION, 111, fields = listOf(
            TxField.TRANSMITTING_USER_ID to "sip:bob.mcvideo@mcx.test".toByteArray(), TxField.RECEPTION_MODE to TransmissionMessage.u16(0))))
        video(); audio()
        withTimeout(3000) { while (session.stats.picturesReceived.get() < 1 || session.stats.audioReceived.get() < 1) delay(10) }
        session.control.receive(TransmissionMessage(TxType.RECEPTION_END_REQUEST, 111))
        video(); audio()
        delay(300)
        assertEquals(1, session.stats.picturesReceived.get()); assertEquals(1, session.stats.audioReceived.get())
        session.stop()
        server.forEach { it.close() }
    }

    /** A call without transmission control has no reception control either: its video is taken as it comes. */
    @Test fun mediaWithoutTransmissionControlIsReceived() = runBlocking {
        val (server, ports, session) = receiver(transmissionControl = false)
        val (video, _) = streams(server, ports)
        video()
        withTimeout(3000) { while (session.stats.picturesReceived.get() < 1) delay(10) }
        session.stop()
        server.forEach { it.close() }
    }

    private suspend fun receiver(transmissionControl: Boolean): Triple<List<DatagramSocket>, VideoPorts, VideoMediaSession> {
        val server = List(3) { DatagramSocket(0, loopback) }
        val ports = VideoPorts.bind(loopback, 30000..30400)
        val local = LocalVideoMedia("127.0.0.1", ports.audio.localPort, ports.video.localPort, ports.control.localPort, 111, 222, 333)
        val session = VideoMediaSession(scope, ports, local, VideoFormat(320, 240, 15, 300_000), devices, codecs, silence, 2)
        session.start(RemoteVideoMedia("127.0.0.1", server[0].localPort, 96, false, server[1].localPort, 97,
            if (transmissionControl) server[2].localPort else null, if (transmissionControl) 4242 else null, null), 97)
        delay(100)
        return Triple(server, ports, session)
    }

    /** Senders of one key picture and of one speech packet to [ports]. */
    private fun streams(server: List<DatagramSocket>, ports: VideoPorts): Pair<() -> Unit, () -> Unit> {
        var seq = 1
        fun send(from: DatagramSocket, to: DatagramSocket, rtp: RtpPacket) {
            val b = rtp.encode(); from.send(DatagramPacket(b, b.size, InetSocketAddress(loopback, to.localPort)))
        }
        return Pair({
            val ts = 3000L * seq
            H264Rtp.packetize(listOf(byteArrayOf(0x67, 1), byteArrayOf(0x68, 2), ByteArray(600) { 7 }.also { it[0] = 0x65 }))
                .forEach { send(server[1], ports.video, RtpPacket(97, seq++, ts, 0xcccc, it.bytes, it.marker)) }
        }, {
            val frame = AmrWb.Frame(2, true, ByteArray((AmrWb.frameBits(2) + 7) / 8))
            send(server[0], ports.audio, RtpPacket(96, seq, 320L * seq, 0xdddd, AmrWb.pack(listOf(frame), false))); seq++
        })
    }
}
