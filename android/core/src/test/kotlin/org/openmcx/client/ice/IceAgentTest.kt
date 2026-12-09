//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.ice

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The ICE agent of the pre-established session ([IceAgent], RFC 8445) on a simulated network with a manual clock: as
 * the controlling agent against a fake participating function's agent written apart from it (the checks it answers and
 * sends, their credentials, the nomination), against a controlled [IceAgent] (the state machine, a role conflict, a NAT
 * giving peer-reflexive candidates), and alone (failure, early checks, refused checks, restart).
 */
class IceAgentTest {
    private var now = 0L
    private val clock = { now }

    private class Datagram(val from: StunAddress, val to: StunAddress, val packet: ByteArray)

    /**
     * The network: each endpoint is an address with a handler; [nat] maps a private address to the public one the
     * other side sees (the mapping kept per private address and port, RFC 4787 endpoint-independent), and the private
     * addresses cannot be reached from outside.
     */
    private inner class Network {
        val queue = ArrayDeque<Datagram>()
        val endpoints = HashMap<StunAddress, (StunAddress, ByteArray) -> Unit>()
        val nat = HashMap<StunAddress, StunAddress>()
        val sent = mutableListOf<Datagram>()
        val privateHosts = HashSet<String>()

        fun send(from: StunAddress, to: StunAddress, packet: ByteArray) { sent += Datagram(from, to, packet); queue += Datagram(from, to, packet) }

        fun pump() {
            while (queue.isNotEmpty()) {
                val d = queue.removeFirst()
                // A private address is unreachable from the public side.
                if (d.to.host in privateHosts && d.from.host !in privateHosts) continue
                val source = nat[d.from] ?: d.from
                val target = nat.entries.firstOrNull { it.value == d.to }?.key ?: d.to
                endpoints[target]?.invoke(source, d.packet)
            }
        }
    }

    private val net = Network()

    private fun address(host: String, port: Int) = StunAddress.ipv4(host, port)!!

    /** An [IceAgent] wired to the network on [sockets]. */
    private fun agent(controlling: Boolean, sockets: IceLocalSockets, seed: Long): IceAgent {
        lateinit var a: IceAgent
        val ports = mapOf(IceStream.AUDIO to listOf(sockets.rtpPort, sockets.rtcpPort), IceStream.CONTROL to listOf(sockets.controlPort))
        a = IceAgent(controlling, sockets, { stream, component, packet, to ->
            net.send(address(sockets.address, ports[stream]!![component - 1]), to, packet)
        }, clock, java.util.Random(seed))
        for ((stream, list) in ports) list.forEachIndexed { i, port ->
            if (port != 0) net.endpoints[address(sockets.address, port)] = { from, packet -> a.receive(stream, i + 1, packet, from) }
        }
        return a
    }

    private fun run(ms: Long, vararg agents: IceAgent, extra: () -> Unit = {}) {
        val end = now + ms
        while (now < end) {
            net.pump(); agents.forEach { it.tick() }; extra(); net.pump()
            now += 5
        }
    }

    /**
     * A participating function's controlled agent written apart from [IceAgent], as small as it can be: it answers the
     * checks it authenticates (success with XOR-MAPPED-ADDRESS, MESSAGE-INTEGRITY under its password, FINGERPRINT),
     * sends a triggered check back to each source, and records what the controlling agent nominated.
     */
    private inner class FakeServerAgent(val host: String, val ports: List<Int>) {
        val ufrag = "srvU"; val pwd = "server-password-0123456789"
        lateinit var peer: IceDescription
        val nominated = HashSet<StunAddress>()          // the local (server) address a USE-CANDIDATE check reached
        val answered = mutableListOf<StunMessage>()
        val responsesToOurChecks = mutableListOf<StunMessage>()
        val errors = mutableListOf<Int>()
        var answer = true

        fun description() = IceDescription(ufrag, pwd,
            audio = listOf(IceCandidate("S1", 1, "UDP", 2130706431, host, ports[0], "host"), IceCandidate("S1", 2, "UDP", 2130706430, host, ports[1], "host")),
            control = listOf(IceCandidate("S1", 1, "UDP", 2130706431, host, ports[2], "host")))

        init {
            for (port in ports) {
                val me = address(host, port)
                net.endpoints[me] = { from, packet -> receive(me, from, packet) }
            }
        }

        fun receive(me: StunAddress, from: StunAddress, packet: ByteArray) {
            val m = Stun.decode(packet) ?: throw AssertionError("an undecodable STUN packet")
            assertTrue("FINGERPRINT on every message", m.hasFingerprint)
            when (m.type) {
                StunClass.REQUEST -> {
                    if (!answer) return
                    assertEquals("$ufrag:${peer.ufrag}", m.username)
                    assertTrue("signed with the server's password", Stun.checkIntegrity(packet, m, pwd))
                    assertNotNull("ICE-CONTROLLING", m.iceControlling)
                    assertNotNull(m.priority)
                    answered += m
                    if (m.useCandidate) nominated += me
                    net.send(me, from, StunBuilder(StunClass.SUCCESS, m.transaction).xorMapped(from).finish(pwd))
                    // RFC 8445 §7.3.1.4: the triggered check, controlled.
                    net.send(me, from, StunBuilder(StunClass.REQUEST, ByteArray(12) { 7 }).username("${peer.ufrag}:$ufrag")
                        .priority(IceAgent.candidatePriority(110, 1)).iceControlled(42).finish(peer.pwd))
                }
                StunClass.SUCCESS -> { assertTrue("signed with the client's password", Stun.checkIntegrity(packet, m, peer.pwd)); responsesToOurChecks += m }
                StunClass.ERROR -> errors += m.errorCode ?: 0
                StunClass.INDICATION -> {}
            }
        }
    }

    private val clientSockets = IceLocalSockets("10.0.0.2", 40000, 40001, 40002)

    @Test fun theControllingAgentCompletesAgainstAFakeServerAgent() {
        val client = agent(true, clientSockets, 1)
        val server = FakeServerAgent("10.0.0.9", listOf(50000, 50001, 50002))
        server.peer = client.local
        // RFC 8839: credentials of ice-char, 8 and 24 long; one host candidate per component, one foundation.
        assertEquals(8, client.local.ufrag.length)
        assertEquals(24, client.local.pwd.length)
        assertEquals(listOf(40000, 40001), client.local.audio.map { it.port })
        assertEquals(listOf(40002), client.local.control.map { it.port })
        assertEquals(1, (client.local.audio + client.local.control).map { it.foundation }.toSet().size)
        assertEquals(IceAgent.candidatePriority(126, 1), client.local.audio[0].priority)
        assertEquals(IceState.GATHERED, client.state)
        client.start(server.description())
        assertEquals(IceState.CHECKING, client.state)
        run(3000, client)
        assertEquals(IceState.COMPLETED, client.state)
        // RFC 8445 §8.1.1: every component nominated with USE-CANDIDATE (regular nomination: after a check without it).
        assertEquals(setOf(address("10.0.0.9", 50000), address("10.0.0.9", 50001), address("10.0.0.9", 50002)), server.nominated)
        assertTrue(server.answered.any { !it.useCandidate })
        // The fake's checks were answered: MESSAGE-INTEGRITY under the client's password, XOR-MAPPED-ADDRESS its source.
        assertTrue(server.responsesToOurChecks.size >= 3)
        assertTrue(server.responsesToOurChecks.all { it.xorMapped?.host == "10.0.0.9" })
        assertEquals(address("10.0.0.9", 50000), client.selected(IceStream.AUDIO, 1))
        assertEquals(address("10.0.0.9", 50001), client.selected(IceStream.AUDIO, 2))
        assertEquals(address("10.0.0.9", 50002), client.selected(IceStream.CONTROL, 1))
        assertFalse(client.needsUpdatedOffer())
        // RFC 8445 §11: keep-alives (Binding indications) on the selected pairs every 15 s.
        val before = net.sent.size
        run(15_100, client)
        val indications = net.sent.drop(before).mapNotNull { Stun.decode(it.packet) }.filter { it.type == StunClass.INDICATION }
        assertEquals(3, indications.size)
        assertTrue(server.errors.isEmpty())
    }

    @Test fun checksBeforeTheAnswerAreAnsweredAndTriggerChecksAtStart() {
        val client = agent(true, clientSockets, 2)
        val server = FakeServerAgent("10.0.0.9", listOf(50000, 50001, 50002))
        server.peer = client.local
        // RFC 8445 §7.3: the participating function (the answerer) checks before its answer reaches the client.
        net.send(address("10.0.0.9", 50002), address("10.0.0.2", 40002), StunBuilder(StunClass.REQUEST, ByteArray(12) { 3 })
            .username("${client.local.ufrag}:${server.ufrag}").priority(1).iceControlled(5).finish(client.local.pwd))
        net.pump()
        assertEquals(1, server.responsesToOurChecks.size)
        assertEquals(address("10.0.0.9", 50002), server.responsesToOurChecks[0].xorMapped)
        assertEquals(1, client.requestsAnswered)
        client.start(server.description())
        run(3000, client)
        assertEquals(IceState.COMPLETED, client.state)
    }

    /** RFC 8445 §7.3 with RFC 8489 §9.1.3: a check without credentials is 400, with wrong ones 401, unsigned. */
    @Test fun checksWithBadCredentialsAreRefused() {
        val client = agent(true, clientSockets, 3)
        val server = FakeServerAgent("10.0.0.9", listOf(50000, 50001, 50002))
        server.peer = client.local
        val from = address("10.0.0.9", 50000); val to = address("10.0.0.2", 40000)
        net.send(from, to, StunBuilder(StunClass.REQUEST, ByteArray(12) { 1 }).priority(1).finish(null as String?))
        net.send(from, to, StunBuilder(StunClass.REQUEST, ByteArray(12) { 2 }).username("other:x").priority(1).finish(client.local.pwd))
        net.send(from, to, StunBuilder(StunClass.REQUEST, ByteArray(12) { 3 }).username("${client.local.ufrag}:x").priority(1).finish("not-the-password-at-all"))
        net.pump()
        assertEquals(listOf(400, 401, 401), server.errors)
        assertEquals(0, client.requestsAnswered)
    }

    @Test fun twoAgentsComplete() {
        val client = agent(true, clientSockets, 4)
        val server = agent(false, IceLocalSockets("10.0.0.9", 50000, 50001, 50002), 5)
        server.start(client.local)
        client.start(server.local)
        run(3000, client, server)
        assertEquals(IceState.COMPLETED, client.state)
        assertEquals(IceState.COMPLETED, server.state)
        assertEquals(address("10.0.0.2", 40000), server.selected(IceStream.AUDIO, 1))
        assertEquals(address("10.0.0.2", 40002), server.selected(IceStream.CONTROL, 1))
        assertTrue(client.controlling)
        assertFalse(server.controlling)
    }

    /** RFC 8445 §7.3.1.1: both agents controlling (a peer that also offered): one switches, both complete. */
    @Test fun aRoleConflictIsRepaired() {
        val client = agent(true, clientSockets, 6)
        val server = agent(true, IceLocalSockets("10.0.0.9", 50000, 50001, 50002), 7)
        server.start(client.local)
        client.start(server.local)
        run(5000, client, server)
        assertEquals(IceState.COMPLETED, client.state)
        assertEquals(IceState.COMPLETED, server.state)
        assertTrue("exactly one agent stays controlling", client.controlling != server.controlling)
    }

    /**
     * Behind a NAT (the phone's private address mapped to a public one): the participating function learns the phone's
     * mapped address as a peer-reflexive candidate and selects it; the phone's nominated local candidate is
     * peer-reflexive (RFC 8445 §7.2.5.3.1), so it is not the SDP's default (§8.1.2).
     */
    @Test fun throughANatThePeerSelectsTheMappedAddress() {
        net.privateHosts += "192.168.1.20"
        for (port in listOf(40000, 40001, 40002)) net.nat[address("192.168.1.20", port)] = address("203.0.113.5", port + 1000)
        val client = agent(true, IceLocalSockets("192.168.1.20", 40000, 40001, 40002), 8)
        val server = agent(false, IceLocalSockets("10.0.0.9", 50000, 50001, 50002), 9)
        server.start(client.local)
        client.start(server.local)
        run(5000, client, server)
        assertEquals(IceState.COMPLETED, client.state)
        assertEquals(IceState.COMPLETED, server.state)
        assertEquals(address("203.0.113.5", 41000), server.selected(IceStream.AUDIO, 1))
        assertEquals(address("203.0.113.5", 41001), server.selected(IceStream.AUDIO, 2))
        assertEquals(address("203.0.113.5", 41002), server.selected(IceStream.CONTROL, 1))
        assertEquals(address("10.0.0.9", 50000), client.selected(IceStream.AUDIO, 1))
        assertEquals(address("203.0.113.5", 41000), client.selectedLocal(IceStream.AUDIO, 1))
        assertTrue(client.needsUpdatedOffer())
    }

    /** RFC 8489 §6.2.1 with RFC 8445 §8.1.3: a peer that never answers: seven transmissions per check, then failed. */
    @Test fun aSilentPeerFails() {
        val client = agent(true, clientSockets, 10)
        val server = FakeServerAgent("10.0.0.9", listOf(50000, 50001, 50002))
        server.peer = client.local
        server.answer = false
        client.start(server.description())
        run(5000, client)
        assertEquals(IceState.CHECKING, client.state)
        // The pairs share one foundation: the frozen ones are checked once the first has failed (§6.1.4.2).
        run(30_000, client)
        assertEquals(IceState.FAILED, client.state)
        val checks = net.sent.mapNotNull { Stun.decode(it.packet) }.filter { it.type == StunClass.REQUEST }
        val perTransaction = checks.groupBy { it.transaction.toList() }.values.map { it.size }
        assertTrue(perTransaction.size >= 2)
        assertTrue("seven transmissions of each check: $perTransaction", perTransaction.all { it == IceAgent.TRANSMISSIONS })
        assertNull(client.selected(IceStream.AUDIO, 1))
    }

    /** RFC 8445 §9: a restart is a new agent with new credentials; the old agent's credentials no longer authenticate. */
    @Test fun aRestartedAgentHasNewCredentials() {
        val first = agent(true, clientSockets, 11)
        val second = agent(true, clientSockets, 12)
        assertTrue(first.local.ufrag != second.local.ufrag && first.local.pwd != second.local.pwd)
        val server = FakeServerAgent("10.0.0.9", listOf(50000, 50001, 50002))
        server.peer = second.local
        second.start(server.description())
        run(3000, second)
        assertEquals(IceState.COMPLETED, second.state)
    }

    @Test fun anAgentNeedsAnIpv4AddressAndItsPorts() {
        assertTrue(runCatching { IceAgent(true, IceLocalSockets("fe80::1", 1, 2, 3), { _, _, _, _ -> }) }.isFailure)
        assertTrue(runCatching { IceAgent(true, IceLocalSockets("10.0.0.1", 0, 2, 3), { _, _, _, _ -> }) }.isFailure)
        val noControl = IceAgent(true, IceLocalSockets("10.0.0.1", 4000, 4001), { _, _, _, _ -> })
        assertTrue(noControl.local.control.isEmpty())
    }

    @Test fun pairPrioritiesAreUnsigned() {
        // RFC 8445 §6.1.2.3: 2^32*MIN(G,D) + 2*MAX(G,D) + (G>D?1:0), with priorities up to 2^31 - 1 (§5.1.2.1): above 2^63.
        val high = 0x7fffffffL
        assertEquals((high.toULong() shl 32) + 2uL * high.toULong(), IceAgent.pairPriority(high, high))
        assertTrue(IceAgent.pairPriority(high, high) > IceAgent.pairPriority(1, 2))
        assertEquals(IceAgent.pairPriority(high, high - 1), IceAgent.pairPriority(high - 1, high) + 1uL)
    }
}
