//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import org.openmcx.client.body.Affiliation
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.http.HttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.idms.Tokens
import org.openmcx.client.mcvideo.LocalVideoMedia
import org.openmcx.client.mcvideo.McvideoAuthorisationTest
import org.openmcx.client.mcvideo.McvideoInfo
import org.openmcx.client.mcvideo.McvideoSdp
import org.openmcx.client.mcvideo.McvideoService
import org.openmcx.client.media.AmrWb
import org.openmcx.client.media.AudioDevices
import org.openmcx.client.media.AudioSink
import org.openmcx.client.media.AudioSource
import org.openmcx.client.media.EncodedPicture
import org.openmcx.client.media.SpeechCodecFactory
import org.openmcx.client.media.SpeechDecoder
import org.openmcx.client.media.SpeechEncoder
import org.openmcx.client.media.VideoCapture
import org.openmcx.client.media.VideoDevices
import org.openmcx.client.media.VideoFormat
import org.openmcx.client.media.VideoRenderer
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.util.concurrent.CopyOnWriteArrayList

/** The core's answer to one of the client's requests: the status, a Warning text and an mcvideo-info body. */
internal data class VideoAnswer(val status: Int = 200, val warning: String? = null, val info: McvideoInfo? = null,
                                val headers: List<Pair<String, String>> = emptyList())

/**
 * An MCVideo client on a [FakeSipCore] that sets its calls up: an INVITE is answered with the SDP of an MCVideo server,
 * or as [answer] says. [rights] are the MCVideo user profile's, for alice.
 */
internal class McvideoLab(rights: Map<String, Boolean> = emptyMap(), profile: String = McvideoAuthorisationTest.profile(ALICE, rights),
                          private val priorities: Map<String, String> = mapOf("emergency" to "mcpttp.15", "imminent" to "mcpttp.14", "normal" to "mcpttp.4"),
                          private val groups: List<String> = emptyList(),
                          var groupDocument: String = McvideoAuthorisationTest.groupDocument(A, listOf(ALICE), listOf(ALICE)),
                          preEstablished: Boolean = false) {
    @Volatile var answer: (SipRequest) -> VideoAnswer = { VideoAnswer() }
    private val given = java.util.concurrent.ConcurrentHashMap<SipRequest, VideoAnswer>()
    private fun answerTo(request: SipRequest) = given.getOrPut(request) { answer(request) }
    private val cores = CopyOnWriteArrayList<FakeSipCore>()
    val log = EventLog()

    private val http = object : HttpClient {
        override suspend fun request(method: String, url: String, headers: Map<String, String>, body: ByteArray?) = when {
            url.endsWith("mcvideo-user-profile-1.xml") -> HttpResponse(200, emptyMap(), profile.toByteArray())
            "byGroupID" in url -> HttpResponse(200, emptyMap(), groupDocument.toByteArray())
            "mcvideo.service-config" in url -> HttpResponse(200, emptyMap(), ("<service-configuration-info><on-network><anyExt><adhoc-group-call>" +
                "<allow-adhoc-group-call-support>true</allow-adhoc-group-call-support></adhoc-group-call></anyExt></on-network></service-configuration-info>").toByteArray())
            else -> HttpResponse(404, emptyMap(), ByteArray(0))
        }
    }

    val client = McxClient(CoroutineScope(SupervisorJob() + Dispatchers.Default), config(groups, preEstablished), http, log = log, connector = { _, _ ->
        FakeSipCore(statusFor = { r -> answerTo(r).status.takeIf { it != 200 } },
            headersFor = { r -> listOfNotNull(("Contact" to "<sip:session@127.0.0.1:5061;transport=tls>").takeIf { r.method == "INVITE" },
                answerTo(r).warning?.let { "Warning" to "399 mcx.test \"$it\"" }) + answerTo(r).headers },
            bodyFor = { r -> body(r, answerTo(r)) }, refusalBodyFor = { r -> body(r, answerTo(r)) },
            // §8.2.1.3: the affiliation a PUBLISH asks for is confirmed by the next NOTIFY.
            afterOk = { r, core -> affiliation(r)?.let { wanted ->
                core.notify(core.requests.first { it.method == "SUBSCRIBE" && it.uri == r.uri && it.headers["Event"] == "presence" }, "presence",
                    "active;expires=3600", Affiliation.CONTENT_TYPE, "<?xml version=\"1.0\"?><presence xmlns=\"${Affiliation.PIDF}\" " +
                        "xmlns:v=\"urn:3gpp:ns:mcvideoPresInfo:1.0\" entity=\"$ALICE\"><tuple id=\"urn:uuid:1\"><status>" +
                        wanted.joinToString("") { "<v:affiliation group=\"$it\" status=\"affiliated\"/>" } + "</status></tuple></presence>")
            } }).also { cores += it } })
    val core get() = cores[0]
    val video: McvideoService

    /** The groups of an MCVideo affiliation PUBLISH (§8.2.1.2); null for another request. */
    fun affiliation(request: SipRequest): Set<String>? =
        if (request.method != "PUBLISH" || "mcvideo@" !in request.uri || request.headers["Event"] != "presence") null
        else part(request, Affiliation.CONTENT_TYPE)?.let { runCatching { Affiliation.parseAll(it)["urn:uuid:1"].orEmpty().keys }.getOrNull() }

    init {
        client.tokens = Tokens(accessToken = "AT", idToken = "ID", expiresAt = System.currentTimeMillis() / 1000 + 3600,
            mcpttId = "sip:alice.mcptt@mcx.test", mcdataId = null, mcvideoId = ALICE, sipUri = null, clientId = null, refreshToken = "RT", nonce = "n")
        client.serviceProtection = mapOf("mcptt" to (false to false), "mcvideo" to (false to false))
        client.serviceResourcePriorities = mapOf("mcvideo" to priorities)
        client.start()
        waitFor("ready") { client.status.value.phase == "ready" && client.status.value.mcvideo.authorised }
        video = McvideoService(client, devices, codecs, silence)
        client.handlers.add(0, video)
        waitFor("profile") { video.profile != null }
    }

    fun waitFor(what: String, seconds: Int = 10, condition: () -> Boolean) {
        val end = System.currentTimeMillis() + seconds * 1000L
        while (!condition()) {
            if (System.currentTimeMillis() > end) throw AssertionError("timed out: $what; events: " + log.last(15).joinToString(" | "))
            Thread.sleep(20)
        }
    }

    /** The client's requests of [method] to the MCVideo server (the PSI, or the call's focus). */
    fun sent(method: String) = core.requests.filter { it.method == method && ("mcvideo@mcx.test" in it.uri || "session@" in it.uri) }
    fun info(request: SipRequest) = part(request, McvideoInfo.CONTENT_TYPE)?.let { McvideoInfo.parse(it) }
    fun part(request: SipRequest, type: String) = Multipart.parse(request.contentType, request.body).firstOrNull { it.mediaType == type }?.text

    private fun body(request: SipRequest, answer: VideoAnswer): Pair<String, ByteArray>? {
        val parts = mutableListOf<Part>()
        if (request.method == "INVITE" && answer.status == 200) part(request, "application/sdp")?.let { offer ->
            val remote = McvideoSdp.remote(offer)
            parts += Part("application/sdp", McvideoSdp.answer(remote, media(McvideoSdp.answerDirection(remote.direction)).copy(protected = remote.protected)).toByteArray())
        }
        answer.info?.let { parts += Part(McvideoInfo.CONTENT_TYPE, it.encode().toByteArray()) }
        return if (parts.isEmpty()) null else Multipart.encode(parts)
    }

    fun media(direction: String = "sendrecv") = LocalVideoMedia("127.0.0.1", 30000, 30002, 30004, 71, 72, 73, direction = direction)

    /** A MESSAGE from the MCVideo server; returns the client's answer. */
    fun message(info: McvideoInfo): Int {
        core.message(McvideoInfo.CONTENT_TYPE, info.encode(), from = "sip:mcvideo@mcx.test")
        return core.answer().status
    }

    /** An INVITE from the MCVideo server; the answers are to be read with [FakeSipCore.answer]. */
    fun invite(callId: String, info: McvideoInfo, extra: List<Pair<String, String>> = emptyList(), direction: String = "sendrecv"): SipRequest {
        val (type, body) = Multipart.encode(listOf(Part("application/sdp", McvideoSdp.offer(media(direction)).toByteArray()),
            Part(McvideoInfo.CONTENT_TYPE, info.encode().toByteArray())))
        val headers = Headers().add("Via", "SIP/2.0/TLS 127.0.0.1:5061;branch=z9hG4bK$callId").add("Max-Forwards", "70")
            .add("From", "<sip:mcvideo@mcx.test>;tag=server").add("To", "<sip:alice@mcx.test>").add("Call-ID", callId).add("CSeq", "1 INVITE")
            .add("Contact", "<sip:session@127.0.0.1:5061;transport=tls>").add("Session-Expires", "1800").add("Content-Type", type)
        extra.forEach { (name, value) -> headers.add(name, value) }
        return SipRequest("INVITE", core.contact(), headers, body).also { core.send(it) }
    }

    private var inDialog = 100

    /** A request (INFO, re-INVITE) in the dialog of the client's call [callId], with [info]; returns the final answer's status. */
    fun inDialog(method: String, callId: String, info: McvideoInfo): Int = inDialog(method, callId,
        listOfNotNull(Part("application/sdp", McvideoSdp.offer(media()).toByteArray()).takeIf { method == "INVITE" },
            Part(McvideoInfo.CONTENT_TYPE, info.encode().toByteArray()))).status

    fun inDialog(method: String, callId: String, parts: List<Part>, reason: String? = null): SipResponse {
        val n = inDialog++
        val (type, body) = if (parts.isEmpty()) null to ByteArray(0) else Multipart.encode(parts)
        val headers = Headers().add("Via", "SIP/2.0/TLS 127.0.0.1:5061;branch=z9hG4bKin$n").add("Max-Forwards", "70")
            .add("From", "<sip:mcvideo@mcx.test>;tag=core").add("To", "<sip:alice@mcx.test>;tag=client").add("Call-ID", callId).add("CSeq", "$n $method")
            .add("Contact", "<sip:session@127.0.0.1:5061;transport=tls>")
        type?.let { headers.add("Content-Type", it) }
        reason?.let { headers.add("Reason", it) }
        if (method == "INFO") headers.add("Info-Package", "g.3gpp.mcvideo-info")
        core.answers.clear()
        core.send(SipRequest(method, core.contact(), headers, body))
        while (true) core.answer().let { if (it.status >= 200) return it }
    }

    fun stop() = client.stop()

    companion object {
        const val ALICE = "sip:alice.mcvideo@mcx.test"
        const val BOB = "sip:bob.mcvideo@mcx.test"
        const val CAROL = "sip:carol.mcvideo@mcx.test"
        const val A = "sip:video-a@mcx.test"

        fun config(groups: List<String> = emptyList(), preEstablished: Boolean = false) = ClientConfig.parse("""{
            "name": "client-a", "domain": "mcx.test", "client_id": "urn:uuid:1",
            "sip": {"public_user_id": "sip:alice@mcx.test", "private_user_id": "alice", "password": "s",
                    "proxy": "sip-core", "proxy_port": 5061, "transport": "TLS", "register_expires": 3600},
            "idms": {"issuer": "https://idms", "client_id": "mcx-client", "redirect_uri": "http://127.0.0.1:8904/callback"},
            "cms": "https://cms", "gms": "https://gms",
            "mcptt": {"user_id": "sip:alice.mcptt@mcx.test", "psi": "sip:mcptt@mcx.test", "groups": [],
                      "answer_mode": "automatic", "session_expires": 1800, "manual_answer_timeout": 20,
                      "subscribe_configuration": false, "subscribe_group_documents": false},
            "mcvideo": {"user_id": "$ALICE", "psi": "sip:mcvideo@mcx.test", "groups": [${groups.joinToString { "\"$it\"" }}]${if (preEstablished) ", \"pre_established\": true" else ""}},
            "media": {"port_range": [20000, 20400], "amr_wb_mode": 2}}""")

        private val devices = object : VideoDevices {
            override fun capture(format: VideoFormat, output: (EncodedPicture) -> Unit) = object : VideoCapture {
                override fun requestKeyFrame() {}; override fun close() {} }
            override fun renderer() = object : VideoRenderer {
                override fun render(nals: List<ByteArray>, presentationUs: Long) = true; override fun close() {} }
        }
        private val silence = object : AudioDevices {
            override fun source(duplex: Boolean) = object : AudioSource { override fun read(frame: ShortArray) = false; override fun close() {} }
            override fun sink() = object : AudioSink { override fun write(frame: ShortArray) {}; override fun close() {} }
        }
        private val codecs = object : SpeechCodecFactory {
            override fun encoder(mode: Int) = object : SpeechEncoder {
                override fun encode(pcm: ShortArray) = AmrWb.Frame(2, true, ByteArray((AmrWb.frameBits(2) + 7) / 8)); override fun close() {} }
            override fun decoder() = object : SpeechDecoder { override fun decode(frame: AmrWb.Frame?) = ShortArray(AmrWb.FRAME_SAMPLES); override fun close() {} }
        }
    }
}
