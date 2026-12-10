//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcvideo

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import org.openmcx.client.client.ClientRules
import org.openmcx.client.sip.Dialog
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import org.openmcx.client.sip.UserAgent
import java.util.concurrent.ConcurrentHashMap

/**
 * The GKTP subscriptions of one service (TS 24.481 §6.3.13.2.1; TS 33.180 §5.7: the GMKs come by them) kept up from
 * service authorisation to log-off, for MCPTT and MCVideo alike:
 *
 * - [authorised]: the service was authorised (again). In a new SIP registration (a new flow after a lost one or a
 *   failed start-up, or a log-on) the subscriptions of the old one are void: they are ended in their dialogs (RFC 6665
 *   §4.1.2.3, their final NOTIFYs still answered) and every group is subscribed to anew. In the same registration (a
 *   renewed authorisation, a refused one retried) only the groups without a subscription are.
 * - A refused or failed initial SUBSCRIBE (no subscription made, RFC 6665 §4.1.2.1) is sent again after a growing
 *   delay: the start-up's (`recovery.first_retry_ms`, doubled up to `recovery.last_retry_ms`; no specification gives a
 *   value), or the Retry-After of a 500 or 503 (RFC 3261 §20.33, [ClientRules.authorisationRetryDelayMs]).
 * - A NOTIFY with Subscription-State terminated (RFC 6665 §4.1.3) is followed by a new subscription as its reason
 *   says ([resubscribeDelayMs]).
 * - Each subscription is refreshed in its dialog before it expires (RFC 6665 §4.1.2.2); a refused refresh ends it and
 *   a new initial SUBSCRIBE takes its place.
 *
 * [initial] makes the service's initial SUBSCRIBE for a group with the access token (null: it cannot be made, e.g. no
 * GMS-URI configured); [refreshHeaders] and [endHeaders] add the service's header fields to a re-SUBSCRIBE that
 * refreshes or ends one; [wanted] are the groups subscribed to at each authorisation.
 */
internal class GroupKeySubscriber(
    private val scope: CoroutineScope,
    private val ua: UserAgent,
    private val initial: (group: String, token: String) -> SipRequest?,
    private val refreshHeaders: (SipRequest) -> Unit,
    private val endHeaders: (SipRequest) -> Unit,
    private val token: () -> String?,
    private val wanted: () -> Collection<String>,
    private val event: (String) -> Unit,
    private val firstRetryMs: Long,
    private val lastRetryMs: Long,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    val subscriptions = GroupKeySubscriptions(clock)

    /** A new subscription for a group is due at [at] (clock milliseconds); [backoffMs] the delay that led to it. */
    private class Retry(val at: Long, val backoffMs: Long)
    private val retries = ConcurrentHashMap<String, Retry>()
    /** Groups subscribed to on demand ([obtain]: an ad hoc call's, a regroup's, a broadcast group's), kept up as well. */
    private val onDemand = ConcurrentHashMap.newKeySet<String>()
    /** The SIP registration the subscriptions belong to ([authorised]); null before the first and after [end]. */
    @Volatile private var registration: Int? = null
    @Volatile private var active = false
    private var keeper: Job? = null
    private val wake = Channel<Unit>(Channel.CONFLATED)

    /** The service was authorised in [registration] (a count of the client's SIP registrations). */
    suspend fun authorised(registration: Int) {
        active = true
        val previous = this.registration
        val void = if (previous != registration) subscriptions.retire() else emptyList()
        if (previous != registration) {
            retries.clear()
            this.registration = registration
        }
        if (previous != null && previous != registration) event("group key subscriptions renewed for a new registration")
        startKeeper()
        withContext(NonCancellable) {
            for (group in (wanted() + onDemand).distinct()) if (group !in subscriptions.groupsSubscribed()) subscribe(group)
            for (dialog in void) end(dialog, "of the previous registration ")
        }
    }

    /** The service is no longer authorised: no refresh or new subscription until it is again. */
    fun notAuthorised() {
        active = false
        retries.clear()
        keeper?.cancel(); keeper = null
    }

    /** [group]'s GMK is needed and not held: subscribed to now unless it is already. */
    suspend fun obtain(group: String) {
        onDemand += group
        if (group in subscriptions.groupsSubscribed()) return
        retries.remove(group)
        withContext(NonCancellable) { subscribe(group) }
    }

    /**
     * The NOTIFY of the subscription with [callId] says Subscription-State [state] terminated: it has ended (RFC 6665
     * §4.1.3); a new one follows as its reason says, unless the subscription was one this client ended.
     */
    fun terminated(callId: String, state: String) {
        val group = subscriptions.group(callId)
        val ours = !subscriptions.isRetired(callId)
        subscriptions.ended(callId)
        if (group == null || !ours || !active) return
        val delay = resubscribeDelayMs(state, firstRetryMs)
        if (delay == null) { event("group key subscription for $group terminated ($state): not subscribed again"); return }
        event("group key subscription for $group terminated ($state): subscribing again in ${delay / 1000} s")
        schedule(group, delay, firstRetryMs)
    }

    /**
     * End every subscription in its dialog (RFC 6665 §4.1.2.3, Expires 0): the log-off, before the SIP de-REGISTER
     * (TS 24.229 §5.1.1.6.1). The renewal stops first; the final NOTIFYs are still answered 200.
     */
    suspend fun end() {
        active = false
        retries.clear(); onDemand.clear()
        registration = null
        keeper?.cancelAndJoin(); keeper = null
        for (dialog in subscriptions.retire()) end(dialog, "")
    }

    private suspend fun end(dialog: Dialog, which: String) {
        val group = subscriptions.group(dialog.callId)
        val request = GroupKeySubscriptions.unsubscribe(ua, dialog)
        endHeaders(request)
        val response = runCatching { ua.send(request, dialog) }.getOrNull()
        event("group key subscription ${which}for $group ended: ${response?.status}")
        // Refused (e.g. 481, the notifier no longer has it): no final NOTIFY comes.
        if (response == null || !response.isSuccess) subscriptions.ended(dialog.callId)
    }

    /** TS 24.481 §6.3.13.2.1: the initial SUBSCRIBE for [group]; refused or failed, it is sent again later. */
    private suspend fun subscribe(group: String) {
        val token = token() ?: run { schedule(group, null, null); return }
        val subscribe = initial(group, token) ?: return
        val inRegistration = registration
        subscriptions.sent(subscribe.callId, group)
        val response = runCatching { ua.send(subscribe) }.getOrNull()
        val expires = response?.headers?.get("Expires")?.let { ", $it s" } ?: ""
        event("group key subscription for $group: ${response?.status}$expires")
        if (response == null || !response.isSuccess) {
            val voided = subscriptions.isRetired(subscribe.callId)
            subscriptions.ended(subscribe.callId)
            if (!voided && inRegistration == registration) schedule(group, response, null)
            return
        }
        val dialog = runCatching { Dialog.fromResponse(ua.lastSent[subscribe.callId] ?: subscribe, response) }.getOrNull() ?: return
        // Accepted after its registration was replaced or the log-off: ended at once.
        if (subscriptions.isRetired(subscribe.callId) || inRegistration != registration) { end(dialog, "of the previous registration "); return }
        retries.remove(group)
        subscriptions.accepted(dialog, GroupKeySubscriptions.granted(response))
        wake.trySend(Unit)
    }

    /** A new subscription for [group] after a refusal ([refusal], its Retry-After) or after [delayMs]. */
    private fun schedule(group: String, refusal: SipResponse?, delayMs: Long?) {
        if (!active) return
        val backoff = retries[group]?.backoffMs?.let { (it * 2).coerceAtMost(lastRetryMs) } ?: firstRetryMs
        val delay = delayMs ?: ClientRules.authorisationRetryDelayMs(refusal?.status, refusal?.headers?.get("Retry-After"), backoff)
        schedule(group, delay, backoff)
        event("group key subscription for $group: subscribing again in ${delay / 1000} s")
    }

    private fun schedule(group: String, delayMs: Long, backoffMs: Long) {
        retries[group] = Retry(clock() + delayMs, backoffMs)
        wake.trySend(Unit)
    }

    private fun startKeeper() {
        if (keeper?.isActive == true) return
        keeper = scope.launch { keep() }
    }

    /** The refreshes (RFC 6665 §4.1.2.2) and the new subscriptions ([retries]) when due; woken when either changes. */
    private suspend fun keep() {
        while (true) {
            val next = listOfNotNull(subscriptions.nextRefresh(), retries.values.minOfOrNull { it.at }).minOrNull()
            if (next == null) wake.receive()
            else withTimeoutOrNull((next - clock()).coerceAtLeast(1)) { wake.receive() }
            for ((dialog, group) in subscriptions.due()) withContext(NonCancellable) { refresh(dialog, group) }
            val now = clock()
            for ((group, retry) in retries.entries.toList()) {
                if (retry.at > now || !active) continue
                if (group in subscriptions.groupsSubscribed()) { retries.remove(group); continue }
                withContext(NonCancellable) { subscribe(group) }
            }
        }
    }

    /**
     * TS 24.481 §6.3.13.2.1: the re-SUBSCRIBE in [dialog]. A refused or failed refresh ends that subscription (RFC 6665
     * §4.1.2.2); a new initial SUBSCRIBE takes its place.
     */
    private suspend fun refresh(dialog: Dialog, group: String) {
        val request = GroupKeySubscriptions.refresh(ua, dialog, group)
        refreshHeaders(request)
        val response = runCatching { ua.send(request, dialog) }.getOrNull()
        event("group key subscription for $group refreshed: ${response?.status}")
        if (response != null && response.isSuccess) {
            subscriptions.accepted(dialog, GroupKeySubscriptions.granted(response))
            return
        }
        subscriptions.ended(dialog.callId)
        subscribe(group)
    }

    companion object {
        /**
         * RFC 6665 §4.1.3, by the reason of a terminated Subscription-State: "deactivated" ("SHOULD retry immediately")
         * and "timeout" ("MAY re-subscribe immediately") at once; "probation" ("SHOULD retry at some later time") and
         * "giveup" after the "retry-after" seconds, without one after [laterMs]; "rejected", "noresource" and
         * "invariant" ("SHOULD NOT attempt to re-subscribe") never (null): the group is subscribed to again only when
         * its GMK is next needed or at the next service authorisation. No reason or an unknown one: "MAY attempt to
         * re-subscribe at any time (unless a "retry-after" parameter is present ...)": after it, else after [laterMs].
         */
        fun resubscribeDelayMs(state: String, laterMs: Long): Long? {
            val params = state.split(';').drop(1).associate { p ->
                p.substringBefore('=').trim().lowercase() to p.substringAfter('=', "").trim().trim('"')
            }
            val retryAfter = params["retry-after"]?.toLongOrNull()?.coerceIn(0, 86_400)?.times(1000)
            return when (params["reason"]?.lowercase()) {
                "deactivated", "timeout" -> retryAfter ?: 0
                "rejected", "noresource", "invariant" -> null
                else -> retryAfter ?: laterMs
            }
        }
    }
}
