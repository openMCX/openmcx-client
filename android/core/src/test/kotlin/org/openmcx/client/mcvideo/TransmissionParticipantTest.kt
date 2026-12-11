//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** Push, pull and remote transmission in the transmission participant. */
class TransmissionParticipantTest {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val sent = mutableListOf<TransmissionMessage>()
    private val events = mutableListOf<String>()
    private val listener = object : TransmissionListener {
        override fun granted(audioSsrc: Long?, videoSsrc: Long?, durationSeconds: Int?) { events += "granted $videoSsrc" }
        override suspend fun stopTransmitting() { events += "stop" }
        override fun revoked(cause: Int?) { events += "revoked $cause" }
        override fun remoteResult(start: Boolean, done: Boolean?) { events += "remote ${if (start) "start" else "stop"} $done" }
        override fun taken(user: String?) { events += "taken $user" }
        override fun idle() { events += "idle" }
        override fun endNotified(user: String?) { events += "end notified $user" }
        override fun reception(receiving: Boolean, rejectCause: Int?) { events += "reception $receiving $rejectCause" }
    }
    private val participant = TransmissionParticipant(scope, 42, { synchronized(sent) { sent += it } }, listener)
    private fun notification(mode: Int) = TransmissionMessage(TxType.MEDIA_TRANSMISSION_NOTIFICATION, 42, fields = listOf(
        TxField.TRANSMITTING_USER_ID to "sip:bob.mcvideo@mcx.test".toByteArray(),
        TxField.AUDIO_SSRC to TransmissionMessage.ssrcValue(0x11), TxField.VIDEO_SSRC to TransmissionMessage.ssrcValue(0x22),
        TxField.RECEPTION_MODE to TransmissionMessage.u16(mode)))
    private fun granted() = TransmissionMessage(TxType.GRANTED, 42, fields = listOf(TxField.VIDEO_SSRC to TransmissionMessage.ssrcValue(7)))

    @After fun tearDown() = scope.cancel()

    /** The sender of a push waits for the grant of its implicit request without sending one. */
    @Test fun implicitRequestIsGrantedWithoutARequest() = runBlocking {
        participant.start(implicit = true)
        assertEquals(TxState.PENDING_REQUEST, participant.state.value)
        participant.receive(granted())
        assertEquals(TxState.HAS_PERMISSION, participant.state.value)
        assertEquals(listOf("granted 7"), events)
        assertTrue(sent.none { it.type == TxType.REQUEST })
    }

    /** Another user starts our transmission (unasked grant), then ends it (revoke, cause 5). */
    @Test fun remoteStartAndStop() = runBlocking {
        participant.start()
        participant.receive(granted())
        assertEquals(TxState.HAS_PERMISSION, participant.state.value)
        participant.receive(TransmissionMessage(TxType.REVOKED, 42, fields = listOf(TxField.REJECT_CAUSE to TransmissionMessage.u16(5))))
        assertEquals(listOf("granted 7", "stop", "revoked 5"), events)
        assertEquals(TxState.PENDING_RELEASE, participant.state.value)
    }

    @Test fun remoteRequestAndItsResult() = runBlocking {
        participant.start()
        participant.remote("sip:bob.mcvideo@mcx.test", start = true)
        assertEquals(TxType.REMOTE_REQUEST, sent.last().type)
        assertEquals("sip:bob.mcvideo@mcx.test", sent.last().userId)
        participant.receive(TransmissionMessage(TxType.REMOTE_RESPONSE, 42, fields = listOf(TxField.RESULT to byteArrayOf(0, 0))))
        participant.receive(TransmissionMessage(TxType.REMOTE_CANCEL_RESPONSE, 42, fields = listOf(TxField.RESULT to byteArrayOf(1, 0))))
        assertEquals(listOf("remote start false", "remote stop true"), events)
    }

    /**
     * Media Transmission Notification with Reception Mode '0' (TS 24.581 §6.2.5.3.2 step 5): the transmitter and its
     * SSRCs are known and the reception starts at once, without a Receive Media Request; Idle clears them.
     */
    @Test fun automaticReceptionStartsAtOnce() = runBlocking {
        participant.start()
        participant.receive(notification(0))
        assertEquals("sip:bob.mcvideo@mcx.test", participant.transmitter)
        assertEquals(0x11L, participant.transmitterAudioSsrc); assertEquals(0x22L, participant.transmitterVideoSsrc)
        assertTrue(participant.receiving)
        assertTrue(sent.none { it.type == TxType.RECEIVE_MEDIA_REQUEST })
        assertEquals(listOf("taken sip:bob.mcvideo@mcx.test", "reception true null"), events)
        assertEquals(TxState.NO_PERMISSION, participant.state.value)
        participant.receive(TransmissionMessage(TxType.IDLE, 42))
        assertEquals(null, participant.transmitter); assertEquals(null, participant.transmitterVideoSsrc)
        assertFalse(participant.receiving)
        // The permission to receive stays (Idle is no reception control message, §6.2.5): the last packets may still come.
        assertEquals(RxState.HAS_PERMISSION, participant.reception.value)
    }

    /** With Reception Mode '1' the user accepts with a Receive Media Request (§6.2.5.3.3), automatic here; the answer starts it. */
    @Test fun manualReceptionAsksForTheMedia() = runBlocking {
        participant.start()
        participant.receive(notification(1))
        assertEquals("sip:bob.mcvideo@mcx.test", participant.transmitter)
        assertFalse(participant.receiving)
        assertEquals(TxType.RECEIVE_MEDIA_REQUEST, sent.single().type)
        participant.receive(TransmissionMessage(TxType.RECEIVE_MEDIA_RESPONSE, 42))
        assertTrue(participant.receiving)
        assertEquals(listOf("taken sip:bob.mcvideo@mcx.test", "reception true null"), events)
    }

    /** The notification acknowledged when asked (§6.2.5.3.2 step 1), and our own transmission state left as it is. */
    @Test fun notificationIsAcknowledgedAndKeepsTheTransmissionState() = runBlocking {
        participant.start()
        participant.request()
        participant.receive(notification(0).copy(ackRequired = true))
        val ack = sent.first { it.type == TxType.ACK }
        assertEquals(6, ack.field(TxField.MESSAGE_TYPE)!![0].toInt())
        assertEquals(TxState.PENDING_REQUEST, participant.state.value)
    }

    private fun message(type: TxType, vararg fields: Pair<Int, ByteArray>) = TransmissionMessage(type, 42, ackRequired = true, fields = fields.toList())
    private fun acks() = sent.filter { it.type == TxType.ACK }

    /** A repeated Transmission Granted is acknowledged when asked; it is not a second grant and the state is kept. */
    @Test fun repeatedGrantIsAcknowledgedAndKeepsTheState() = runBlocking {
        participant.start(); participant.request()
        participant.receive(granted())
        assertTrue(acks().isEmpty())
        participant.receive(granted().copy(ackRequired = true))
        assertEquals(1, acks().size)
        assertEquals(TxState.HAS_PERMISSION, participant.state.value)
        assertEquals(listOf("granted 7"), events)
    }

    /** §6.2.4.1: a message without a procedure in the transmission state is discarded: no ack, no event, no change. */
    @Test fun outOfStateTransmissionMessagesAreDiscarded() = runBlocking {
        participant.start()
        for (type in listOf(TxType.REJECTED, TxType.REVOKED, TxType.QUEUE_POSITION_INFO, TxType.CANCEL_REQUEST_NOTIFY, TxType.END_REQUEST, TxType.END_RESPONSE))
            participant.receive(message(type))
        assertEquals(TxState.NO_PERMISSION, participant.state.value)
        // 'U: pending end of transmission': a late grant is discarded too.
        participant.request(); participant.receive(granted()); participant.release()
        events.clear()
        participant.receive(granted().copy(ackRequired = true))
        assertEquals(TxState.PENDING_RELEASE, participant.state.value)
        assertTrue("$sent", acks().isEmpty())
        assertTrue("$events", events.isEmpty())
    }

    /** §6.2.5.1: likewise the reception control messages, in 'U: reception controller' without an instance and in 'terminated'. */
    @Test fun outOfStateReceptionMessagesAreDiscarded() = runBlocking {
        val types = listOf(TxType.RECEIVE_MEDIA_RESPONSE, TxType.RECEPTION_END_REQUEST, TxType.RECEPTION_END_RESPONSE, TxType.RECEPTION_OVERRIDE_NOTIFICATION)
        participant.start()
        types.forEach { participant.receive(message(it)) }
        assertEquals(RxState.IDLE, participant.reception.value)
        assertTrue("$sent", sent.isEmpty()); assertTrue("$events", events.isEmpty())
        // 'U: has permission to receive': a Receive Media Response has no procedure and changes nothing.
        participant.receive(notification(0)); events.clear()
        participant.receive(message(TxType.RECEIVE_MEDIA_RESPONSE, TxField.REJECT_CAUSE to TransmissionMessage.u16(1)))
        assertTrue(participant.receiving); assertEquals(RxState.HAS_PERMISSION, participant.reception.value)
        // The server ends it: acknowledged, answered, 'terminated'; its repetition is discarded.
        participant.receive(message(TxType.RECEPTION_END_REQUEST))
        assertEquals(listOf(TxType.ACK, TxType.RECEPTION_END_RESPONSE), sent.map { it.type })
        types.forEach { participant.receive(message(it)) }
        assertEquals(2, sent.size)
        assertEquals(RxState.TERMINATED, participant.reception.value)
    }

    /** §6.2.4.7.2, §6.2.5.3.5: the call's release ends the reception too, and later messages are discarded unacknowledged. */
    @Test fun stopEndsTheReception() = runBlocking {
        participant.start()
        participant.receive(notification(0))
        participant.stop()
        assertEquals(RxState.IDLE, participant.reception.value); assertFalse(participant.receiving)
        participant.receive(notification(0).copy(ackRequired = true))
        assertTrue(sent.isEmpty()); assertFalse(participant.receiving)
    }

    /** §9.2.31: the ack has the Source '0', the Message Name (§9.2.3.18) and the Message Type (§9.2.3.10) acknowledged. */
    @Test fun ackNamesTheMessage() = runBlocking {
        participant.start()
        participant.receive(notification(0).copy(ackRequired = true))
        participant.receive(message(TxType.RECEPTION_END_REQUEST))
        fun ack(name: Int, type: Int) = listOf(10 to listOf(0, 0), 16 to listOf('M'.code, 'C'.code, 'V'.code, name, 0, 0), 12 to listOf(type, 0))
        assertEquals(listOf(ack('1'.code, 6), ack('2'.code, 2)), acks().map { m ->
            TransmissionMessage.decode(m.encode()).fields.map { (id, v) -> id to v.map { it.toInt() } } })
    }

    /** §6.2.4.5.5 step 4b: revoked with cause #7, the transmission is queued: media stopped, Queue Position Request with T102. */
    @Test fun revokeThatQueuesTheTransmission() = runBlocking {
        participant.start(); participant.request(); participant.receive(granted())
        participant.receive(message(TxType.REVOKED, TxField.REJECT_CAUSE to TransmissionMessage.u16(7)))
        assertEquals(TxState.QUEUED, participant.state.value)
        assertEquals(listOf("granted 7", "stop", "revoked 7"), events)
        assertEquals(listOf(TxType.REQUEST, TxType.ACK, TxType.QUEUE_POSITION_REQUEST), sent.map { it.type })
        participant.receive(message(TxType.QUEUE_POSITION_INFO, TxField.QUEUE_INFO to byteArrayOf(1, 0)))
        assertEquals(1, participant.queuePosition)
        participant.receive(granted())
        assertEquals(TxState.HAS_PERMISSION, participant.state.value)
    }

    /** §6.2.4.5.7 step 4 with §9.2.21: the Transmission end response names this user and the SSRCs it transmitted with. */
    @Test fun endResponseNamesTheTransmission() = runBlocking {
        val own = TransmissionParticipant(scope, 42, { sent += it }, listener, ownUser = "sip:alice@mcx.test", ownAudioSsrc = 5, ownVideoSsrc = 6)
        own.start(); own.receive(granted()) // Video SSRC 7, no Audio SSRC
        own.receive(message(TxType.END_REQUEST))
        val response = TransmissionMessage.decode(sent.last().encode())
        assertEquals(TxType.END_RESPONSE, response.type)
        assertEquals("sip:alice@mcx.test", response.transmittingUser)
        assertEquals(5L, response.audioSsrc); assertEquals(7L, response.videoSsrc)
    }

    /** §6.2.5.3.4: a Transmission end notify tells the user whose transmission ended and keeps the states. */
    @Test fun transmissionEndNotify() = runBlocking {
        participant.start(); participant.receive(notification(0)); events.clear()
        participant.receive(message(TxType.END_NOTIFY, TxField.TRANSMITTING_USER_ID to "sip:bob.mcvideo@mcx.test".toByteArray()))
        assertEquals(listOf("end notified sip:bob.mcvideo@mcx.test"), events)
        assertEquals(14, acks().single().field(TxField.MESSAGE_TYPE)!![0].toInt())
        assertEquals(TxState.NO_PERMISSION, participant.state.value); assertEquals(RxState.HAS_PERMISSION, participant.reception.value)
    }

    /** §9.2.15.1: the Result field decides a Receive Media Response; without it a Reject Cause means rejected. */
    @Test fun receiveMediaResponseIsJudgedByItsResult() = runBlocking {
        participant.start()
        suspend fun respond(vararg fields: Pair<Int, ByteArray>): String {
            participant.receive(notification(1)); events.clear()
            participant.receive(message(TxType.RECEIVE_MEDIA_RESPONSE, *fields))
            return "${participant.reception.value} ${events.single()}"
        }
        val cause = TxField.REJECT_CAUSE to TransmissionMessage.u16(255)
        assertEquals("TERMINATED reception false null", respond(TxField.RESULT to byteArrayOf(0, 0)))
        assertEquals("TERMINATED reception false 255", respond(TxField.RESULT to byteArrayOf(0, 0), cause))
        assertEquals("HAS_PERMISSION reception true null", respond(TxField.RESULT to byteArrayOf(1, 0), cause))
        assertEquals("TERMINATED reception false 255", respond(cause))
        assertEquals("HAS_PERMISSION reception true null", respond())
    }
}
