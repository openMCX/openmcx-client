//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.msrp

import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit

/**
 * A passive endpoint (the MCData server's role): records what arrives, answers SENDs 200 unless [refuse]. [connect]
 * makes it the active endpoint instead (the server's "a=setup:active", RFC 6135): it connects to the client's listening
 * endpoint and binds the connection with an empty SEND.
 */
internal class PassiveEndpoint(val refuse: (MsrpMessage) -> Int? = { null }) : AutoCloseable {
    val server = ServerSocket(0, 1, InetAddress.getLoopbackAddress())
    val uri = MsrpUri("127.0.0.1", server.localPort, "srv")
    val received = LinkedBlockingQueue<MsrpMessage>()
    @Volatile var socket: Socket? = null
    @Volatile var clientUri: MsrpUri? = null
    /** Connections accepted; one after another, the pre-established session's listener (TS 24.582 §12.1). */
    @Volatile var accepted = 0
    private val thread = Thread { while (serve()) {} }.also { it.isDaemon = true; it.start() }

    private fun serve(): Boolean {
        val s = runCatching { server.accept() }.getOrNull() ?: return false
        socket = s
        accepted++
        serve(s)
        return true
    }

    /**
     * The active endpoint: connect to [client] (its port on loopback), bind with an empty SEND whose To-Path is [toPath]
     * (the client's session unless a test names another) unless [bind] is false, then serve the connection.
     */
    fun connect(client: MsrpUri, toPath: MsrpUri = client, bind: Boolean = true, ssl: javax.net.ssl.SSLContext? = null): Socket {
        val plain = Socket(InetAddress.getLoopbackAddress(), client.port)
        if (ssl != null) {
            // msrps (RFC 4975 §14): this endpoint the TLS client, presenting the certificate of [ssl]. The handshake waits
            // for the client to accept the connection, which may be after this call returns: it goes on in a thread.
            Thread {
                val s = (ssl.socketFactory.createSocket(plain, client.host, client.port, true) as javax.net.ssl.SSLSocket)
                    .apply { useClientMode = true; runCatching { startHandshake() } }
                socket = s
                clientUri = client
                if (bind) runCatching { send(MsrpMessage(MsrpMessage.newIdent(), method = "SEND", toPath = listOf(toPath), fromPath = listOf(uri),
                    messageId = MsrpMessage.newIdent())) }
                serve(s)
            }.also { it.isDaemon = true; it.start() }
            return plain
        }
        val s = plain
        socket = s
        clientUri = client
        if (bind) send(MsrpMessage(MsrpMessage.newIdent(), method = "SEND", toPath = listOf(toPath), fromPath = listOf(uri),
            messageId = MsrpMessage.newIdent()))
        Thread { serve(s) }.also { it.isDaemon = true; it.start() }
        return s
    }

    private fun serve(s: Socket) {
        val decoder = MsrpDecoder()
        val buffer = ByteArray(8192)
        while (true) {
            val n = runCatching { s.getInputStream().read(buffer) }.getOrDefault(-1)
            if (n < 0) break
            for (m in decoder.feed(buffer, n)) {
                // The client's URI before the message is handed over: a test reads it as soon as next() returns.
                if (m.method == "SEND" && clientUri == null) clientUri = m.fromPath.first()
                received.put(m)
                if (m.method == "SEND") {
                    val status = refuse(m) ?: 200
                    if (m.failureReport != "no") send(m.response(status, if (status == 200) "OK" else "Refused", uri))
                }
            }
        }
    }

    @Synchronized fun send(m: MsrpMessage) { socket!!.getOutputStream().apply { write(m.encode()); flush() } }
    fun next(): MsrpMessage = received.poll(5, TimeUnit.SECONDS) ?: throw AssertionError("nothing received")
    override fun close() { runCatching { socket?.close() }; server.close() }
}
