//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.ice

import java.security.SecureRandom

// ICE for the MCPTT pre-established session (TS 24.379 §4.9, §8.2.1 steps 1 and 9; RFC 8445): a full agent with host
// candidates on the session's own UDP sockets (speech RTP and RTCP, the media plane control port), one check list per
// media section with the same credentials, the connectivity checks of RFC 8445 §7 over STUN ([Stun]) and regular
// nomination (§8.1.1, the only one RFC 8445 keeps), driven from the caller's poll loop. A port of the OpenMCS agent
// (openmcs-server src/media/ice.cpp) that the Linux client's pre-established session runs, with its values: Ta 20 ms;
// a check retransmitted after 100 ms, doubling, seven transmissions and a last wait of 1.6 s; keep-alives (Binding
// indications, §11) every 15 s; the controlling agent nominates once no higher-priority pair is left to check, or 1 s
// after every component has a valid pair; a controlled agent whose peer never nominates completes on its best valid
// pairs 10 s after its checks ended.
//
// The caller owns the sockets: it passes received STUN packets ([Stun.isStun], RFC 7983) to [receive], transmits what
// the sender gives it, and calls [tick] on its loop; the state moves to COMPLETED or FAILED in [tick] only.
//
// Not implemented, as the Linux client: server-reflexive and relayed candidates (§5.1.1.2: no STUN or TURN server is
// provisioned), so only host candidates on the address the session uses for MCPTT service (TS 24.379 §8.2.1 NOTE 1:
// "only gathered on interfaces that the MCPTT UE uses to obtain MCPTT service"); behind a NAT the peer learns the
// phone's mapped address as a peer-reflexive candidate (§7.3.1.3) and this agent its own (§7.2.5.3.1). Consent
// freshness (RFC 7675) is not run: keep-alives only, as the Linux client. The "ice2" option is not claimed.
//
// Specifications: RFC 8445, RFC 8839, RFC 8489, RFC 7983, TS 24.379 V19.7.0 (Rel-19).

/** The media sections ICE runs on: the speech (components 1 RTP and 2 RTCP) and the media plane control channel (1). */
enum class IceStream { AUDIO, CONTROL }

/** RFC 8445 §6.1.3, §8.1.3: candidates ready (before start), checks running, every component nominated, or failed. */
enum class IceState { GATHERED, CHECKING, COMPLETED, FAILED }

/** RFC 8839 §5.1: one "a=candidate" line. */
data class IceCandidate(
    val foundation: String,
    val component: Int,
    val transport: String,
    val priority: Long,
    val address: String,
    val port: Int,
    val type: String,
    val relatedAddress: String? = null,
    val relatedPort: Int? = null,
)

/** RFC 8839 §5.1, §5.3 to §5.6: the ICE attributes of a pre-established session's SDP (one set of credentials). */
data class IceDescription(
    val ufrag: String,
    val pwd: String,
    val lite: Boolean = false,
    val options: List<String> = emptyList(),
    val audio: List<IceCandidate> = emptyList(),
    val control: List<IceCandidate> = emptyList(),
)

/** The local sockets the agent gathers its host candidates on: one address, RTP, RTCP, control (0: none). */
data class IceLocalSockets(val address: String, val rtpPort: Int, val rtcpPort: Int, val controlPort: Int = 0)

/** Transmits a STUN packet of a stream's component from its socket. */
fun interface IceSender { fun send(stream: IceStream, component: Int, packet: ByteArray, to: StunAddress) }

class IceAgent(
    controlling: Boolean,
    private val sockets: IceLocalSockets,
    private val sender: IceSender,
    private val clock: () -> Long = { System.nanoTime() / 1_000_000 },
    private val random: java.util.Random = SecureRandom(),
) {
    private class Candidate(val foundation: String, val component: Int, val priority: Long, val address: StunAddress, val host: Boolean)
    private enum class PairState { FROZEN, WAITING, IN_PROGRESS, SUCCEEDED, FAILED }
    private class Pair(val local: Int, val remote: Int, val foundation: String, var priority: ULong, var state: PairState,
                       var nominateOnSuccess: Boolean = false)
    private class Valid(val local: Int, val remote: Int, val checked: Int, var priority: ULong, var nominated: Boolean = false)
    private data class Triggered(val pair: Int, val useCandidate: Boolean)
    private class Stream(val id: IceStream, val ports: List<Int>) {
        val components get() = ports.size
        val local = mutableListOf<Candidate>()
        val remote = mutableListOf<Candidate>()
        val pairs = mutableListOf<Pair>()
        val valid = mutableListOf<Valid>()
        val triggered = ArrayDeque<Triggered>()
        var complete = false; var failed = false; var nominating = false
        var allValidSince: Long? = null; var checksEndedAt: Long? = null
        var nextKeepAlive = 0L
        var peerReflexiveCount = 0
    }
    private class Transaction(val id: ByteArray, val stream: Int, val pair: Int, val useCandidate: Boolean, val controlling: Boolean,
                              val packet: ByteArray, var sent: Int = 0, var rto: Long = INITIAL_RTO, var next: Long = 0)
    private class Early(val stream: Int, val component: Int, val source: StunAddress, val priority: Long, val useCandidate: Boolean)

    /** The agent's role (RFC 8445 §6.1.1: the offerer is controlling); it switches on a role conflict (§7.3.1.1). */
    @Volatile var controlling: Boolean = controlling
        private set
    @Volatile var state: IceState = IceState.GATHERED
        private set
    val local: IceDescription
    private var remoteUfrag = ""
    private var remotePwd = ""
    private var started = false
    private val tieBreaker = random.nextLong()
    private val streams = mutableListOf<Stream>()
    private val transactions = mutableListOf<Transaction>()
    private val early = mutableListOf<Early>()
    private var nextCheck = 0L
    private var nextStream = 0
    private var outcome: IceState? = null

    init {
        val base = StunAddress.ipv4(sockets.address, 0) ?: throw IllegalArgumentException("ICE: an IPv4 address is required")
        require(sockets.rtpPort in 1..65535 && sockets.rtcpPort in 1..65535) { "ICE: the RTP and RTCP ports are required" }
        val audio = mutableListOf<IceCandidate>(); val control = mutableListOf<IceCandidate>()
        fun add(id: IceStream, ports: List<Int>, described: MutableList<IceCandidate>) {
            val s = Stream(id, ports)
            for (component in 1..ports.size) {
                val c = Candidate(foundationOf("host", base), component, candidatePriority(HOST_PREFERENCE, component),
                    StunAddress(base.ip, ports[component - 1]), true)
                s.local += c
                described += IceCandidate(c.foundation, component, "UDP", c.priority, sockets.address, ports[component - 1], "host")
            }
            streams += s
        }
        add(IceStream.AUDIO, listOf(sockets.rtpPort, sockets.rtcpPort), audio)
        if (sockets.controlPort != 0) add(IceStream.CONTROL, listOf(sockets.controlPort), control)
        // RFC 8445 §5.3: at least 24 bits of randomness in the ufrag and 128 in the password (RFC 8839 §5.4: ice-char).
        local = IceDescription(randomIceChars(UFRAG_LENGTH), randomIceChars(PWD_LENGTH), audio = audio, control = control)
    }

    private fun randomIceChars(n: Int) = String(CharArray(n) { ICE_CHARS[random.nextInt(64)] })

    /** RFC 8445 §5.1.1.3: one foundation per type, base address and transport (a hash, eight hex digits: ice-char). */
    private fun foundationOf(type: String, base: StunAddress): String {
        var hash = 2166136261L // FNV-1a
        for (o in type.toByteArray() + base.ip) hash = ((hash xor (o.toLong() and 0xff)) * 16777619L) and 0xffffffffL
        return "%08x".format(hash)
    }

    private fun priorityOf(s: Stream, local: Int, remote: Int): ULong {
        val mine = s.local[local].priority; val theirs = s.remote[remote].priority
        return if (controlling) pairPriority(mine, theirs) else pairPriority(theirs, mine)
    }

    private fun recomputePriorities() {
        for (s in streams) {
            s.pairs.forEach { it.priority = priorityOf(s, it.local, it.remote) }
            s.valid.forEach { it.priority = priorityOf(s, it.local, it.remote) }
        }
    }

    private fun hostOf(s: Stream, component: Int) = s.local.indexOfFirst { it.host && it.component == component }
    private fun findPair(s: Stream, local: Int, remote: Int): Int? = s.pairs.indexOfFirst { it.local == local && it.remote == remote }.takeIf { it >= 0 }

    private fun addPair(s: Stream, local: Int, remote: Int, state: PairState): Int {
        s.pairs += Pair(local, remote, s.local[local].foundation + ":" + s.remote[remote].foundation, priorityOf(s, local, remote), state)
        return s.pairs.size - 1
    }

    /**
     * RFC 8445 §6.1.2.2 to §6.1.2.6: the peer's numeric UDP candidates of each stream (of this agent's address family)
     * paired with the host candidates of their component, duplicates pruned, at most 100 pairs; the first check list's
     * pair of each foundation with the lowest component (then the highest priority) Waiting, the others Frozen.
     */
    private fun formCheckLists(remote: IceDescription) {
        streams.forEach { it.remote.clear() }
        for (s in streams) {
            val candidates = if (s.id == IceStream.AUDIO) remote.audio else remote.control
            for (c in candidates) {
                val address = StunAddress.ipv4(c.address, c.port) ?: continue
                if (c.type !in setOf("host", "srflx", "prflx", "relay") || !c.transport.equals("UDP", true) ||
                    c.component !in 1..s.components || c.port == 0) continue
                if (s.remote.any { it.component == c.component && it.address == address }) continue
                s.remote += Candidate(c.foundation, c.component, c.priority, address, true)
            }
            for (component in 1..s.components)
                if (s.remote.none { it.component == component })
                    throw IllegalArgumentException("ICE: the peer gives no IPv4 UDP candidate for component $component of ${s.id}")
        }
        for (s in streams) for (r in s.remote.indices) {
            if (s.pairs.size == MAXIMUM_PAIRS) break
            addPair(s, hostOf(s, s.remote[r].component), r, PairState.FROZEN)
        }
        val first = streams.first()
        val seen = mutableSetOf<String>()
        first.pairs.indices.sortedWith(compareBy<Int> { first.local[first.pairs[it].local].component }.thenByDescending { first.pairs[it].priority })
            .forEach { if (seen.add(first.pairs[it].foundation)) first.pairs[it].state = PairState.WAITING }
    }

    /**
     * RFC 8445 §7.2.4 (§7.1.1): a Binding request for a pair: USERNAME the peer's ufrag first, PRIORITY of a
     * peer-reflexive candidate, the role and its tie-breaker, USE-CANDIDATE when nominating; signed with the peer's
     * password (MESSAGE-INTEGRITY) and FINGERPRINT.
     */
    private fun sendCheck(streamIndex: Int, pairIndex: Int, useCandidate: Boolean) {
        val s = streams[streamIndex]
        val pair = s.pairs[pairIndex]
        val localCandidate = s.local[pair.local]
        val id = ByteArray(12).also(random::nextBytes)
        val nominate = useCandidate && controlling
        val b = StunBuilder(StunClass.REQUEST, id).username("$remoteUfrag:${local.ufrag}")
            .priority(candidatePriority(PEER_REFLEXIVE_PREFERENCE, localCandidate.component))
        if (controlling) b.iceControlling(tieBreaker) else b.iceControlled(tieBreaker)
        if (nominate) b.useCandidate()
        val t = Transaction(id, streamIndex, pairIndex, nominate, controlling, b.finish(remotePwd))
        pair.state = PairState.IN_PROGRESS
        transmit(s, localCandidate.component, t.packet, s.remote[pair.remote].address)
        t.sent = 1
        t.next = clock() + t.rto
        transactions += t
    }

    private fun transmit(s: Stream, component: Int, packet: ByteArray, to: StunAddress) {
        // A lost transmission: the retransmissions (or the peer's checks) recover.
        runCatching { sender.send(s.id, component, packet, to) }
    }

    /** RFC 8445 §6.1.4.2: a triggered check, else the best Waiting pair, else a Frozen pair whose foundation is idle. */
    private fun checkOnce(streamIndex: Int): Boolean {
        val s = streams[streamIndex]
        if (s.complete || s.failed) return false
        while (s.triggered.isNotEmpty()) {
            val next = s.triggered.removeFirst()
            val st = s.pairs[next.pair].state
            if (st == PairState.IN_PROGRESS || (st == PairState.SUCCEEDED && !next.useCandidate)) continue
            sendCheck(streamIndex, next.pair, next.useCandidate)
            return true
        }
        var best = s.pairs.indices.filter { s.pairs[it].state == PairState.WAITING }.maxByOrNull { s.pairs[it].priority }
        if (best == null) best = s.pairs.indices.filter { s.pairs[it].state == PairState.FROZEN && !foundationActive(s.pairs[it].foundation) }
            .maxByOrNull { s.pairs[it].priority }
        if (best == null) return false
        sendCheck(streamIndex, best, false)
        return true
    }

    private fun foundationActive(f: String) = streams.any { s -> s.pairs.any { it.foundation == f && (it.state == PairState.WAITING || it.state == PairState.IN_PROGRESS) } }

    /** RFC 8445 §7.2.5.3.3: a check that succeeded unfreezes the pairs of its foundation. */
    private fun unfreeze(f: String) = streams.forEach { s -> s.pairs.forEach { if (it.state == PairState.FROZEN && it.foundation == f) it.state = PairState.WAITING } }

    private fun enqueue(s: Stream, pair: Int, useCandidate: Boolean = false) {
        if (s.triggered.any { it.pair == pair && it.useCandidate == useCandidate }) return
        s.triggered.addLast(Triggered(pair, useCandidate))
    }

    /** RFC 8445 §7.2.5: the response to one of this agent's checks. */
    private fun onResponse(m: StunMessage, packet: ByteArray, streamId: IceStream, component: Int, source: StunAddress) {
        val index = transactions.indexOfFirst { it.id.contentEquals(m.transaction) }
        if (index < 0) return
        // §7.2.5.1: success responses (and an error with integrity) carry the peer's MESSAGE-INTEGRITY.
        if ((m.type == StunClass.SUCCESS || m.hasIntegrity) && !Stun.checkIntegrity(packet, m, remotePwd)) return
        val t = transactions.removeAt(index)
        val s = streams[t.stream]
        val pair = s.pairs[t.pair]
        // §7.2.5.2.1: the response must come from where the request went, on the socket it left.
        if (s.id != streamId || s.local[pair.local].component != component || s.remote[pair.remote].address != source) {
            pair.state = PairState.FAILED; update(s); return
        }
        if (m.type == StunClass.ERROR) {
            // §7.2.5.1: a 487 (Role Conflict) switches the role, unless it already changed, and retries.
            if (m.errorCode == 487) {
                if (t.controlling == controlling) switchRole()
                pair.state = PairState.WAITING
                enqueue(s, t.pair, t.useCandidate && controlling)
            } else {
                pair.state = PairState.FAILED
                if (t.useCandidate) nominationFailed(s, t.pair)
            }
            update(s); return
        }
        val mapped = m.xorMapped ?: run { pair.state = PairState.FAILED; update(s); return }
        // §7.2.5.3.1: a mapped address that is no local candidate is a peer-reflexive local candidate.
        var localIndex = s.local.indexOfLast { it.component == component && it.address == mapped }
        if (localIndex < 0) {
            s.local += Candidate(foundationOf("prflx", mapped), component, candidatePriority(PEER_REFLEXIVE_PREFERENCE, component), mapped, false)
            localIndex = s.local.size - 1
        }
        pair.state = PairState.SUCCEEDED
        // §7.2.5.3.2: the valid pair.
        val valid = s.valid.firstOrNull { it.local == localIndex && it.remote == pair.remote }
            ?: Valid(localIndex, pair.remote, t.pair, priorityOf(s, localIndex, pair.remote)).also { s.valid += it }
        unfreeze(pair.foundation)
        // §8.1.1 (this controlling agent's check with USE-CANDIDATE), §7.3.1.5 (a controlled agent's check of a nominated pair).
        if (t.useCandidate || (!controlling && pair.nominateOnSuccess)) valid.nominated = true
        update(s)
    }

    /** RFC 8445 §7.3.1.1: the role conflict of a received check; true when it is answered 487. */
    private fun roleConflict(m: StunMessage): Boolean {
        val theirsControlling = m.iceControlling; val theirsControlled = m.iceControlled
        if (controlling && theirsControlling != null) {
            if (java.lang.Long.compareUnsigned(tieBreaker, theirsControlling) >= 0) return true
            switchRole()
        } else if (!controlling && theirsControlled != null) {
            if (java.lang.Long.compareUnsigned(tieBreaker, theirsControlled) >= 0) switchRole() else return true
        }
        return false
    }

    private fun switchRole() { controlling = !controlling; recomputePriorities() }

    /**
     * RFC 8445 §7.3 with RFC 8489 §9.1.3 and §6.3.1: a Binding request of the peer: authenticated with this agent's
     * credentials (else 400 or 401), comprehension-required attributes known (else 420), its role conflict resolved
     * (487), answered from the socket it reached with XOR-MAPPED-ADDRESS, MESSAGE-INTEGRITY and FINGERPRINT; then the
     * triggered check of its pair (§7.3.1.4) and the nomination it carries (§7.3.1.5).
     */
    private fun onRequest(m: StunMessage, packet: ByteArray, streamIndex: Int, component: Int, source: StunAddress) {
        val s = streams[streamIndex]
        fun reply(b: StunBuilder, signed: Boolean) = transmit(s, component, b.finish(if (signed) local.pwd else null), source)
        if (m.username == null || !m.hasIntegrity || m.priority == null) {
            reply(StunBuilder(StunClass.ERROR, m.transaction).error(400, "Bad Request"), false); return
        }
        if (!m.username.startsWith(local.ufrag + ":") || !Stun.checkIntegrity(packet, m, local.pwd)) {
            reply(StunBuilder(StunClass.ERROR, m.transaction).error(401, "Unauthorized"), false); return
        }
        if (m.unknownRequired.isNotEmpty()) {
            reply(StunBuilder(StunClass.ERROR, m.transaction).error(420, "Unknown Attribute").unknownAttributes(m.unknownRequired), true); return
        }
        if (roleConflict(m)) { reply(StunBuilder(StunClass.ERROR, m.transaction).error(487, "Role Conflict"), true); return }
        reply(StunBuilder(StunClass.SUCCESS, m.transaction).xorMapped(source), true)
        requestsAnswered++
        if (!started) { early += Early(streamIndex, component, source, m.priority, m.useCandidate); return }
        triggeredByRequest(streamIndex, component, source, m.priority, m.useCandidate)
    }

    private fun triggeredByRequest(streamIndex: Int, component: Int, source: StunAddress, priority: Long, useCandidate: Boolean) {
        val s = streams[streamIndex]
        if (s.complete || s.failed) return
        // §7.3.1.3: a source that is no remote candidate is a peer-reflexive remote candidate.
        var remoteIndex = s.remote.indexOfLast { it.component == component && it.address == source }
        if (remoteIndex < 0) {
            s.remote += Candidate("prflx" + (++s.peerReflexiveCount), component, priority, source, false)
            remoteIndex = s.remote.size - 1
        }
        val localIndex = hostOf(s, component)
        var pairIndex = findPair(s, localIndex, remoteIndex)
        if (pairIndex == null) {
            if (s.pairs.size == MAXIMUM_PAIRS) return
            pairIndex = addPair(s, localIndex, remoteIndex, PairState.WAITING)
            enqueue(s, pairIndex)
        } else {
            val pair = s.pairs[pairIndex]
            if (pair.state == PairState.FROZEN || pair.state == PairState.WAITING || pair.state == PairState.FAILED) {
                pair.state = PairState.WAITING
                enqueue(s, pairIndex)
            }
        }
        if (useCandidate && !controlling) {
            var marked = false
            for (v in s.valid) if (v.checked == pairIndex) { v.nominated = true; marked = true }
            if (!marked) s.pairs[pairIndex].nominateOnSuccess = true
        }
        update(s)
    }

    // RFC 8445 §8.1.1 to §8.1.3: nomination by the controlling agent, the completion and the failure of a stream.

    private fun bestValid(s: Stream, component: Int, nominated: Boolean): Int? = s.valid.indices
        .filter { s.local[s.valid[it].local].component == component && (!nominated || s.valid[it].nominated) }
        .maxByOrNull { s.valid[it].priority }

    private fun unchecked(st: PairState) = st == PairState.FROZEN || st == PairState.WAITING || st == PairState.IN_PROGRESS
    private fun pending(s: Stream) = s.triggered.isNotEmpty() || s.pairs.any { unchecked(it.state) }
    private fun inFlight(streamIndex: Int) = transactions.any { it.stream == streamIndex }

    private fun update(s: Stream) {
        if (s.complete || s.failed) return
        val streamIndex = streams.indexOf(s)
        val now = clock()
        val allNominated = (1..s.components).all { bestValid(s, it, true) != null }
        val allValid = (1..s.components).all { bestValid(s, it, false) != null }
        if (allNominated) { complete(s); return }
        val checksPending = pending(s) || inFlight(streamIndex)
        if (checksPending) s.checksEndedAt = null else if (s.checksEndedAt == null) s.checksEndedAt = now
        if (!allValid) {
            s.allValidSince = null
            if (!checksPending) fail(s)
            return
        }
        val since = s.allValidSince ?: now.also { s.allValidSince = it }
        if (controlling && !s.nominating) {
            // §8.1.1: nominate once no pair above the best valid one of a component is still to be checked.
            val higherPending = (1..s.components).any { component ->
                val best = s.valid[bestValid(s, component, false)!!].priority
                s.pairs.any { s.local[it.local].component == component && it.priority > best && unchecked(it.state) }
            }
            if (!higherPending || now - since >= NOMINATION_DELAY) {
                s.nominating = true
                for (component in 1..s.components) enqueue(s, s.valid[bestValid(s, component, false)!!].checked, true)
            }
        } else if (controlling && s.nominating && !checksPending) {
            s.nominating = false // a nomination check failed: nominate again from what is valid
        } else if (!controlling && s.checksEndedAt != null && now - s.checksEndedAt!! >= NOMINATION_WAIT) {
            for (component in 1..s.components) s.valid[bestValid(s, component, false)!!].nominated = true
            complete(s)
        }
    }

    /** §8.1.1: a nomination check that failed takes its valid pairs out; the next update nominates from the others. */
    private fun nominationFailed(s: Stream, pair: Int) { s.valid.removeAll { it.checked == pair } }

    private fun complete(s: Stream) {
        s.complete = true
        s.triggered.clear()
        s.pairs.forEach { if (it.state == PairState.FROZEN || it.state == PairState.WAITING) it.state = PairState.FAILED }
        val index = streams.indexOf(s)
        transactions.removeAll { it.stream == index }
        s.nextKeepAlive = clock() + KEEP_ALIVE
        updateState()
    }

    private fun fail(s: Stream) { s.failed = true; updateState() }

    /** §8.1.3: complete when every stream did, failed when one failed; taken into [state] by [tick] only. */
    private fun updateState() {
        if (streams.any { it.failed }) { outcome = IceState.FAILED; return }
        if (streams.all { it.complete }) outcome = IceState.COMPLETED
    }

    /** RFC 8489 §6.2.1: the retransmissions; a transaction without a response after the last fails its pair. */
    private fun retransmit(now: Long) {
        val iterator = transactions.iterator()
        val due = mutableListOf<Transaction>()
        while (iterator.hasNext()) {
            val t = iterator.next()
            if (now < t.next) continue
            val s = streams[t.stream]
            if (t.sent >= TRANSMISSIONS) {
                iterator.remove()
                s.pairs[t.pair].state = PairState.FAILED
                if (t.useCandidate) nominationFailed(s, t.pair)
                continue
            }
            due += t
        }
        for (t in due) {
            val s = streams[t.stream]
            val pair = s.pairs[t.pair]
            transmit(s, s.local[pair.local].component, t.packet, s.remote[pair.remote].address)
            t.sent++
            t.rto *= 2
            t.next = now + if (t.sent == TRANSMISSIONS) LAST_WAIT else t.rto
        }
    }

    /** RFC 8445 §11 (RFC 6263): a Binding indication on each nominated pair of a completed stream. */
    private fun keepAlive(now: Long) {
        for (s in streams) {
            if (!s.complete || now < s.nextKeepAlive) continue
            s.nextKeepAlive = now + KEEP_ALIVE
            for (component in 1..s.components) {
                val best = bestValid(s, component, true) ?: continue
                transmit(s, component, StunBuilder(StunClass.INDICATION, ByteArray(12).also(random::nextBytes)).finish(null as ByteArray?),
                    s.remote[s.valid[best].remote].address)
            }
        }
    }

    /** The checks received from the peer and answered (a success response), for the status and the tests. */
    @Volatile var requestsAnswered = 0
        private set

    /** RFC 8445 §6.1.2 and §6.1.4: the check lists, the checks received early, then the first check. */
    @Synchronized fun start(remote: IceDescription) {
        check(state == IceState.GATHERED) { "ICE: the checks have already started" }
        require(!(remote.lite && !controlling)) { "ICE: a lite peer needs this agent controlling (RFC 8445 §6.1.1)" }
        formCheckLists(remote)
        remoteUfrag = remote.ufrag
        remotePwd = remote.pwd
        started = true
        state = IceState.CHECKING
        for (e in early) triggeredByRequest(e.stream, e.component, e.source, e.priority, e.useCandidate)
        early.clear()
        nextCheck = clock()
        tickLocked()
    }

    /** RFC 8445 §7: a STUN packet received on a stream's component socket; returns whether the agent took it. */
    @Synchronized fun receive(stream: IceStream, component: Int, packet: ByteArray, source: StunAddress): Boolean {
        val streamIndex = streams.indexOfFirst { it.id == stream }
        if (streamIndex < 0 || component !in 1..streams[streamIndex].components || !Stun.isStun(packet)) return false
        val m = Stun.decode(packet) ?: return false
        when (m.type) {
            StunClass.REQUEST -> onRequest(m, packet, streamIndex, component, source)
            StunClass.SUCCESS, StunClass.ERROR -> onResponse(m, packet, stream, component, source)
            StunClass.INDICATION -> {} // §11: a keep-alive
        }
        return true
    }

    /** The retransmissions, paced checks, nomination and keep-alives due by now; the state's only change point. */
    @Synchronized fun tick() = tickLocked()

    private fun tickLocked() {
        val now = clock()
        retransmit(now)
        if (started && now >= nextCheck) {
            // §6.1.4.2: one check every Ta, the check lists in turn.
            for (tried in streams.indices) {
                val index = (nextStream + tried) % streams.size
                if (checkOnce(index)) { nextStream = index + 1; break }
            }
            nextCheck = now + TA
        }
        if (started) streams.forEach { update(it) }
        keepAlive(now)
        outcome?.let { state = it }
    }

    /** RFC 8445 §8.1.1: the peer address of a component's nominated pair, once its stream completed. */
    @Synchronized fun selected(stream: IceStream, component: Int): StunAddress? {
        val s = streams.firstOrNull { it.id == stream } ?: return null
        if (!s.complete || component !in 1..s.components) return null
        val best = bestValid(s, component, true) ?: return null
        return s.remote[s.valid[best].remote].address
    }

    /**
     * RFC 8445 §8.1.2 (TS 24.379 §8.2.1 NOTE 2): whether a nominated pair's local candidate is not the default
     * candidate of the SDP (a peer-reflexive one behind a NAT), so that the controlling agent may send an updated offer.
     */
    @Synchronized fun needsUpdatedOffer(): Boolean = streams.any { s ->
        s.complete && (1..s.components).any { c -> bestValid(s, c, true)?.let { !s.local[s.valid[it].local].host } == true }
    }

    /** The local address of a component's nominated pair (the host candidate, or the peer-reflexive one a NAT gave). */
    @Synchronized fun selectedLocal(stream: IceStream, component: Int): StunAddress? {
        val s = streams.firstOrNull { it.id == stream } ?: return null
        if (!s.complete) return null
        return bestValid(s, component, true)?.let { s.local[s.valid[it].local].address }
    }

    companion object {
        private const val ICE_CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
        const val UFRAG_LENGTH = 8
        const val PWD_LENGTH = 24
        /** RFC 8445 §5.1.2.2: the recommended type preferences; §5.1.2.1: the local preference of a component's only host candidate. */
        const val HOST_PREFERENCE = 126L
        const val PEER_REFLEXIVE_PREFERENCE = 110L
        const val LOCAL_PREFERENCE = 65535L
        const val TA = 20L
        const val INITIAL_RTO = 100L
        const val LAST_WAIT = 1600L
        const val TRANSMISSIONS = 7
        const val KEEP_ALIVE = 15_000L
        const val NOMINATION_WAIT = 10_000L
        const val NOMINATION_DELAY = 1_000L
        const val MAXIMUM_PAIRS = 100

        /** RFC 8445 §5.1.2.1. */
        fun candidatePriority(typePreference: Long, component: Int): Long =
            (typePreference shl 24) or (LOCAL_PREFERENCE shl 8) or (256L - component)

        /** RFC 8445 §6.1.2.3: G the controlling agent's candidate priority, D the controlled agent's (an unsigned 64-bit value). */
        fun pairPriority(controlling: Long, controlled: Long): ULong {
            val low = minOf(controlling, controlled).toULong(); val high = maxOf(controlling, controlled).toULong()
            return (low shl 32) + 2uL * high + if (controlling > controlled) 1uL else 0uL
        }
    }
}
