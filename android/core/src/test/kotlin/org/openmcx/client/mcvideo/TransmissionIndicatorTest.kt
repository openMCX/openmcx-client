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
import org.junit.Assert.assertNull
import org.junit.Test

/**
 * TS 24.581 §6.2.4.3.2 step 2b and §6.2.5.3.3 step 1b: the Transmission Request and Receive Media Request of a broadcast,
 * emergency or imminent peril call carry the Transmission Indicator field (§9.2.3.11) indicating the call type.
 */
class TransmissionIndicatorTest {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val sent = mutableListOf<TransmissionMessage>()
    @Volatile private var priority = "normal"
    private val participant = TransmissionParticipant(scope, 42, { synchronized(sent) { sent += it } }, object : TransmissionListener {},
        indicator = { TxIndicator.of(priority) })

    @After fun tearDown() = scope.cancel()

    private fun notification() = TransmissionMessage(TxType.MEDIA_TRANSMISSION_NOTIFICATION, 42, fields = listOf(
        TxField.TRANSMITTING_USER_ID to "sip:bob.mcvideo@mcx.test".toByteArray(), TxField.RECEPTION_MODE to TransmissionMessage.u16(1)))

    /** Table 9.2.3.11-2: B broadcast, D emergency, E imminent peril; a normal call has none (no field). */
    @Test fun indicatorBits() {
        assertEquals(0x1000, TxIndicator.of("emergency"))
        assertEquals(0x0800, TxIndicator.of("imminent"))
        assertEquals(0x4000, TxIndicator.of("normal", broadcast = true))
        assertEquals(0x5000, TxIndicator.of("emergency", broadcast = true))
        assertEquals(0, TxIndicator.of("normal"))
    }

    /** The field is two octets of the bit map, and decodes back; 0 leaves it out. */
    @Test fun codedAsTheField() {
        val request = TransmissionMessage.decode(TransmissionMessage.request(42, indicator = TxIndicator.EMERGENCY).encode())
        assertEquals(0x1000, request.indicator)
        val receive = TransmissionMessage.decode(TransmissionMessage.receiveMedia(42, 3, TxIndicator.IMMINENT_PERIL).encode())
        assertEquals(0x0800, receive.indicator)
        assertEquals(3, receive.field(TxField.RECEPTION_PRIORITY)!![0].toInt())
        assertNull(TransmissionMessage.decode(TransmissionMessage.request(42).encode()).indicator)
        assertNull(TransmissionMessage.decode(TransmissionMessage.receiveMedia(42).encode()).field(TxField.INDICATOR))
    }

    /** A normal call's requests have no indicator; once the call is an emergency call (an upgrade), they carry D. */
    @Test fun requestsFollowTheCallType() = runBlocking {
        participant.start()
        participant.request()
        assertNull(sent.last { it.type == TxType.REQUEST }.indicator)
        participant.release()
        participant.receive(TransmissionMessage(TxType.END_RESPONSE, 42))
        priority = "emergency"
        participant.request()
        assertEquals(TxIndicator.EMERGENCY, sent.last { it.type == TxType.REQUEST }.indicator)
        participant.receive(notification())
        assertEquals(TxIndicator.EMERGENCY, sent.last { it.type == TxType.RECEIVE_MEDIA_REQUEST }.indicator)
        priority = "imminent"
        participant.receive(notification())
        assertEquals(TxIndicator.IMMINENT_PERIL, sent.last { it.type == TxType.RECEIVE_MEDIA_REQUEST }.indicator)
    }

    /**
     * §6.2.5.3.3: the user asks to receive again after the server ended the reception (§6.2.5.5.5): a Receive Media
     * Request with the call's indicator; nothing to ask for while receiving, or without a transmission.
     */
    @Test fun userRequestsToReceiveAgain() = runBlocking {
        participant.start()
        assertEquals(false, participant.requestToReceive())
        priority = "emergency"
        participant.receive(notification())
        participant.receive(TransmissionMessage(TxType.RECEIVE_MEDIA_RESPONSE, 42, fields = listOf(TxField.RESULT to byteArrayOf(1, 0))))
        assertEquals(RxState.HAS_PERMISSION, participant.reception.value)
        val before = synchronized(sent) { sent.count { it.type == TxType.RECEIVE_MEDIA_REQUEST } }
        assertEquals(true, participant.requestToReceive())
        assertEquals(before, synchronized(sent) { sent.count { it.type == TxType.RECEIVE_MEDIA_REQUEST } })
        participant.receive(TransmissionMessage(TxType.RECEPTION_END_REQUEST, 42))
        assertEquals(RxState.TERMINATED, participant.reception.value)
        assertEquals(true, participant.requestToReceive())
        assertEquals(RxState.PENDING_REQUEST, participant.reception.value)
        assertEquals(TxIndicator.EMERGENCY, synchronized(sent) { sent.last { it.type == TxType.RECEIVE_MEDIA_REQUEST } }.indicator)
    }

    /** An implicit request's retransmission at T100's expiry (§6.2.4.4.3) carries the indicator too. */
    @Test fun implicitRequestRepeatedWithTheIndicator() = runBlocking {
        priority = "emergency"
        val quick = TransmissionParticipant(scope, 42, { synchronized(sent) { sent += it } }, object : TransmissionListener {},
            timers = TransmissionTimers(t100Ms = 50), indicator = { TxIndicator.of(priority) })
        quick.start(implicit = true)
        kotlinx.coroutines.delay(300)
        assertEquals(TxIndicator.EMERGENCY, synchronized(sent) { sent.first { it.type == TxType.REQUEST } }.indicator)
    }
}
