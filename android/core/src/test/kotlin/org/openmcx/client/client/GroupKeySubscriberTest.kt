//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.mcvideo.GroupKeySubscriber
import org.openmcx.client.mcvideo.GroupKeySubscriptions
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.SipFlow
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.UaIdentity
import org.openmcx.client.sip.UserAgent
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger

/**
 * The GKTP subscriptions kept up (TS 24.481 §6.3.13.2.1, TS 33.180 §5.7) through a user agent on a SIP core: a refused
 * SUBSCRIBE is sent again, a new registration subscribes anew and ends the old dialogs, and a terminated NOTIFY is
 * followed as its reason says (RFC 6665 §4.1.3).
 */
class GroupKeySubscriberTest {
    private val group = "sip:operations@mcx.test"
    private val events = CopyOnWriteArrayList<String>()

    private fun initial(core: FakeSipCore) = core.requests.filter {
        it.method == "SUBSCRIBE" && it.headers["Event"] == GroupKeySubscriptions.EVENT && it.to.tag == null
    }

    private fun ends(core: FakeSipCore) = core.requests.filter {
        it.method == "SUBSCRIBE" && it.headers["Event"] == GroupKeySubscriptions.EVENT && it.headers["Expires"] == "0"
    }

    /** Accepted [count] times so far (the 2xx of an initial SUBSCRIBE). */
    private fun accepted(count: Int, of: String = group) = events.count { it.startsWith("group key subscription for $of: 200") } >= count

    private fun waitFor(what: String, seconds: Int = 10, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + seconds * 1000L
        while (!condition()) {
            if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what; events $events")
            Thread.sleep(20)
        }
    }

    /** [refusals] initial SUBSCRIBEs are answered [refusal] (with [retryAfter]), the others 200. */
    private fun withSubscriber(refusals: Int = 0, refusal: Int = 403, retryAfter: String? = null, wanted: List<String> = listOf(group),
                               test: suspend (GroupKeySubscriber, FakeSipCore) -> Unit) = runBlocking {
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
        val ua = UserAgent(scope, UaIdentity("sip:alice@mcx.test", "alice", "s", "mcx.test", "urn:uuid:1"))
        val refused = AtomicInteger()
        val refuse = { r: SipRequest -> r.method == "SUBSCRIBE" && r.to.tag == null && refused.incrementAndGet() <= refusals }
        val core = FakeSipCore(statusFor = { if (refuse(it)) refusal else null },
            headersFor = { r -> if (retryAfter != null && r.method == "SUBSCRIBE" && r.to.tag == null && refused.get() <= refusals) listOf("Retry-After" to retryAfter) else emptyList() })
        ua.flow = SipFlow(scope, core, { ua.receive(it) }).also { it.start() }
        lateinit var subscriber: GroupKeySubscriber
        subscriber = GroupKeySubscriber(scope, ua,
            initial = { g, token ->
                val request = ua.newRequest("SUBSCRIBE", "sip:gms-proxy@mcx.test", NameAddr("sip:gms-proxy@mcx.test"))
                request.headers.add("Contact", "<${ua.contactUri()}>").add("Event", GroupKeySubscriptions.EVENT)
                    .add("Expires", GroupKeySubscriptions.EXPIRES_SECONDS.toString()).add("X-Group", g).add("X-Token", token)
                request
            },
            refreshHeaders = { }, endHeaders = { }, token = { "AT" }, wanted = { wanted }, event = { events += it },
            firstRetryMs = 200, lastRetryMs = 800)
        ua.onRequest = { tx ->
            val state = tx.request.headers["Subscription-State"] ?: ""
            tx.respond(200)
            if (state.startsWith("terminated")) subscriber.terminated(tx.request.callId, state)
        }
        try { test(subscriber, core) } finally { core.close(); scope.cancel() }
    }

    @Test fun aRefusedSubscribeIsSentAgainUntilAccepted() = withSubscriber(refusals = 2) { subscriber, core ->
        subscriber.authorised(1)
        waitFor("the third SUBSCRIBE accepted") { accepted(1) }
        val sent = initial(core)
        assertEquals(3, sent.size)
        assertTrue(sent.all { it.headers["X-Group"] == group && it.headers["X-Token"] == "AT" })
        // A growing delay: 200 ms, then 400 ms.
        assertTrue(events.count { it.contains("subscribing again") } == 2)
        Thread.sleep(600)
        assertEquals(3, initial(core).size)
    }

    @Test fun theRetryAfterOfA503GivesTheDelay() = withSubscriber(refusals = 1, refusal = 503, retryAfter = "1") { subscriber, core ->
        val started = System.currentTimeMillis()
        subscriber.authorised(1)
        waitFor("accepted after the Retry-After") { accepted(1) }
        assertEquals(2, initial(core).size)
        assertTrue(System.currentTimeMillis() - started >= 950)
    }

    @Test fun noRetryOnceNotAuthorised() = withSubscriber(refusals = 1) { subscriber, core ->
        subscriber.authorised(1)
        subscriber.notAuthorised()
        Thread.sleep(600)
        assertEquals(1, initial(core).size)
        // Authorised again in the same registration: the group without a subscription is subscribed to.
        subscriber.authorised(1)
        waitFor("subscribed") { accepted(1) }
        assertEquals(2, initial(core).size)
    }

    @Test fun aNewRegistrationSubscribesAnewAndEndsTheOldDialogs() = withSubscriber { subscriber, core ->
        subscriber.authorised(1)
        waitFor("subscribed") { accepted(1) }
        val first = initial(core).single()
        // A renewed authorisation in the same registration: the subscription is kept.
        subscriber.authorised(1)
        Thread.sleep(300)
        assertEquals(1, initial(core).size)
        // A new registration (the old flow lost, a failed start-up): subscribed anew, the old one ended in its dialog.
        subscriber.authorised(2)
        waitFor("a new SUBSCRIBE and the old one's end") { initial(core).size == 2 && ends(core).isNotEmpty() }
        assertEquals(first.callId, ends(core).single().callId)
        val second = initial(core)[1]
        assertTrue(second.callId != first.callId)
        assertEquals(setOf(group), subscriber.subscriptions.groupsSubscribed())
        // The old subscription's final NOTIFY is answered and starts no new subscription.
        core.notify(first, GroupKeySubscriptions.EVENT, "terminated;reason=timeout", null, null)
        assertEquals(200, core.answer().status)
        Thread.sleep(400)
        assertEquals(2, initial(core).size)
        assertNull(subscriber.subscriptions.group(first.callId))
    }

    @Test fun aTerminatedNotifyIsFollowedAsItsReasonSays() = withSubscriber { subscriber, core ->
        subscriber.authorised(1)
        waitFor("subscribed") { accepted(1) }
        // deactivated: "SHOULD retry immediately".
        core.notify(initial(core).single(), GroupKeySubscriptions.EVENT, "terminated;reason=deactivated", null, null)
        assertEquals(200, core.answer().status)
        waitFor("subscribed again") { accepted(2) }
        // rejected: "SHOULD NOT attempt to re-subscribe".
        core.notify(initial(core)[1], GroupKeySubscriptions.EVENT, "terminated;reason=rejected", null, null)
        assertEquals(200, core.answer().status)
        Thread.sleep(500)
        assertEquals(2, initial(core).size)
        assertTrue(subscriber.subscriptions.groupsSubscribed().isEmpty())
        // Its GMK needed again (a call on the group): subscribed to on demand.
        subscriber.obtain(group)
        assertEquals(3, initial(core).size)
    }

    @Test fun logOffEndsTheSubscriptionsAndStopsTheRetries() = withSubscriber(refusals = 1, wanted = listOf(group, "sip:fire@mcx.test")) { subscriber, core ->
        subscriber.authorised(1)
        waitFor("operations refused, fire accepted") { accepted(1, "sip:fire@mcx.test") }
        subscriber.end()
        assertEquals(1, ends(core).size)
        Thread.sleep(500)
        assertEquals(2, initial(core).size)
        // Logged on again: a new registration, every group subscribed to.
        subscriber.authorised(2)
        waitFor("both subscribed") { accepted(1) && accepted(2, "sip:fire@mcx.test") }
        assertEquals(4, initial(core).size)
    }

    @Test fun theReasonsOfATermination() {
        val later = 2_000L
        assertEquals(0L, GroupKeySubscriber.resubscribeDelayMs("terminated;reason=deactivated", later))
        assertEquals(0L, GroupKeySubscriber.resubscribeDelayMs("terminated;reason=timeout", later))
        assertEquals(30_000L, GroupKeySubscriber.resubscribeDelayMs("terminated;reason=probation;retry-after=30", later))
        assertEquals(later, GroupKeySubscriber.resubscribeDelayMs("terminated;reason=probation", later))
        assertEquals(later, GroupKeySubscriber.resubscribeDelayMs("terminated;reason=giveup", later))
        assertNull(GroupKeySubscriber.resubscribeDelayMs("terminated;reason=rejected", later))
        assertNull(GroupKeySubscriber.resubscribeDelayMs("terminated; reason=noresource", later))
        assertNull(GroupKeySubscriber.resubscribeDelayMs("terminated;reason=invariant", later))
        assertEquals(later, GroupKeySubscriber.resubscribeDelayMs("terminated", later))
        assertEquals(5_000L, GroupKeySubscriber.resubscribeDelayMs("terminated;retry-after=5", later))
        assertEquals(later, GroupKeySubscriber.resubscribeDelayMs("terminated;reason=whatever", later))
    }
}
