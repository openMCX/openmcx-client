//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.yield
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.Icsi
import org.openmcx.client.http.FileHttpClient
import org.openmcx.client.http.HttpResponse
import org.openmcx.client.sip.Headers
import org.openmcx.client.sip.SipRequest
import org.openmcx.client.sip.SipResponse
import java.io.File
import java.util.UUID

class FdServiceTest {
    @get:Rule val tmp = TemporaryFolder()

    private val base = "https://http-proxy:8443/content"
    private val log = mutableListOf<String>()

    /** The MCData server side of the client: records requests, answers with [answer]. */
    private inner class FakePeer(override val userId: String = "sip:alice@mcx.test") : FdPeer {
        override val clientId = "urn:uuid:00000000-0000-0000-0000-00000000000a"
        override var psi: String? = "sip:mcdata@mcx.test"
        val sent = mutableListOf<List<Part>>()
        var answer: (List<Part>) -> SipResponse = { SipResponse(202, "Accepted") }
        var token = "t1"
        var refreshes = 0
        var policies = mapOf<String, GroupFdPolicy>()
        override suspend fun send(parts: List<Part>): SipResponse { sent += parts; log += "sip"; return answer(parts) }
        val headers = mutableListOf<List<Pair<String, String>>>()
        override suspend fun send(parts: List<Part>, headers: List<Pair<String, String>>): SipResponse { this.headers += headers; return send(parts) }
        override fun token() = token
        override suspend fun refreshToken() { refreshes++; token = "t${refreshes + 1}" }
        override fun groupPolicy(group: String) = policies[group]
        override fun event(text: String) {}
        var alias: String? = null
        override fun aliasInUse() = alias
        var availability: Long? = null
        var profileServer: String? = null
        override fun contentServer() = profileServer
        override fun defaultFileAvailability() = availability
        var refusal: String? = null
        override suspend fun transmission(target: String, group: Boolean, size: Long) { refusal?.let { throw SdsError(it) } }
    }

    /** The media storage function behind the proxy, on disk. */
    private inner class FakeFiles : FileHttpClient {
        val stored = mutableMapOf<String, File>()
        val tokens = mutableListOf<String?>()
        var uploads = 0
        var downloads = 0
        var status: Int? = null
        var unauthorised = 0
        override suspend fun upload(url: String, headers: Map<String, String>, info: ByteArray, file: File,
                                    filename: String, progress: (Long) -> Unit): HttpResponse {
            uploads++; log += "upload"; tokens += headers["Authorization"]
            if (unauthorised-- > 0) return HttpResponse(401, emptyMap(), ByteArray(0))
            status?.let { return HttpResponse(it, emptyMap(), "{\"error\":\"file exceeds the configured maximum\"}".toByteArray()) }
            assertEquals("$base/mcdata/files", url)
            val id = UUID.randomUUID().toString().replace("-", "")
            val copy = tmp.newFile().also { file.copyTo(it, overwrite = true) }
            val location = "$base/mcdata/files/$id/$filename"
            stored[location] = copy
            progress(file.length())
            return HttpResponse(201, mapOf("Location" to listOf(location)), ByteArray(0))
        }
        override suspend fun download(url: String, headers: Map<String, String>, destination: File, maxBytes: Long?,
                                      progress: (Long) -> Unit): HttpResponse {
            downloads++; tokens += headers["Authorization"]; yield()
            if (unauthorised-- > 0) return HttpResponse(401, emptyMap(), ByteArray(0))
            val file = stored[url] ?: return HttpResponse(404, emptyMap(), ByteArray(0))
            destination.parentFile.mkdirs()
            file.copyTo(destination, overwrite = true)
            progress(file.length())
            return HttpResponse(200, emptyMap(), ByteArray(0))
        }
    }

    private fun service(scope: CoroutineScope, peer: FdPeer, files: FileHttpClient, config: FdConfig = FdConfig(contentServer = base, tdu2Seconds = 5),
                        persistence: FdPersistence = FdPersistence.None) =
        FdService(scope, peer, config, files, tmp.newFolder(), persistence, clock = { 1_790_000_000 })

    private fun staged(text: String = "hello attachment", name: String = "photo.jpg"): Pair<File, FileMetadata> {
        val file = tmp.newFile().apply { writeText(text) }
        return file to FileMetadata(name, "image/jpeg", file.length(), FdService.sha256(file))
    }

    private fun request(parts: List<Part>): SipRequest {
        val (type, body) = Multipart.encode(parts)
        val headers = Headers().add("Call-ID", "x@y").add("CSeq", "1 MESSAGE")
            .add("Accept-Contact", "*;+g.3gpp.mcdata.fd;require;explicit")
            .add("Accept-Contact", "*;+g.3gpp.icsi-ref=\"${Icsi.encoded(Icsi.MCDATA_FD)}\";require;explicit")
            .add("Content-Type", type)
        return SipRequest("MESSAGE", "sip:bob@mcx.test", headers, body)
    }

    private fun offer(url: String, metadata: FileMetadata, from: String = "sip:alice@mcx.test", group: String? = null,
                      id: UUID = UUID.randomUUID(), mandatory: Boolean = false) = request(listOf(
        Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingUserId = from, callingGroupId = group).encode().toByteArray()),
        Part(McdataService.SIGNALLING, FdSignalling(1_790_000_000, UUID.randomUUID(), id, url, metadata.encode(),
            completionRequested = true, mandatoryDownload = mandatory).encode())))

    private fun signalling(parts: List<Part>) = parts.single { it.mediaType == McdataService.SIGNALLING }.content
    private fun notices(peer: FakePeer) = peer.sent.map { signalling(it) }.filter { MessageType.of(it) == 6 }.map { FdNotification.decode(it).type }

    @Test fun uploadThenOneToOneOfferHasFdIcsiAndUrl() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged(name = "Ünïcode \"photo\".jpg")
        val sent = fd.send("sip:bob@mcx.test", false, file, metadata)
        assertEquals(FdState.SENT, sent.state)
        assertEquals(listOf("upload", "sip"), log)
        val parts = peer.sent.single()
        assertEquals("one-to-one-fd", McdataInfo.parse(parts.first { it.mediaType == McdataInfo.CONTENT_TYPE }.text).requestType)
        assertEquals(listOf("sip:bob@mcx.test"), ResourceLists.parse(parts.first { it.mediaType == ResourceLists.CONTENT_TYPE }.text))
        val request = FdSignalling.decode(signalling(parts))
        assertEquals(sent.url, request.fileUrl)
        assertTrue(request.fileUrl.endsWith("/_n_code__photo_.jpg"))
        assertTrue(request.completionRequested)
        val offered = FileMetadata.parse(request.metadata!!)
        assertEquals(metadata.size, offered.size); assertEquals(metadata.sha256, offered.sha256)
        assertEquals(sent.id, request.messageId.toString())
        assertEquals("Bearer t1", files.tokens.single())
    }

    @Test fun theFdRequestNamesTheFunctionalAliasInUse() = runTest {
        val peer = FakePeer().apply { alias = "sip:front-desk.fa@mcx.test" }; val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        fd.send("sip:bob@mcx.test", false, file, metadata)
        // TS 24.282 §10.2.4.2.1 1)b)ii) (§22): <functional-alias-URI> while the alias is active; the client ID.
        val info = McdataInfo.parse(peer.sent.single().first { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
        assertEquals("sip:front-desk.fa@mcx.test", info.functionalAlias)
        assertEquals(peer.clientId, info.clientId)
    }

    @Test fun aFileTheTransmissionControlRefusesIsNotUploaded() = runTest {
        val peer = FakePeer().apply { refusal = "FD larger than <max-data-size-fd-bytes> 100 (TS 24.282 §11.1 4))" }; val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        // TS 24.282 §10.2.1.1 1) -> §11.1: nothing uploaded, no FD request.
        assertTrue(runCatching { fd.send("sip:bob@mcx.test", false, file, metadata) }.exceptionOrNull() is FdError)
        assertEquals(0, files.uploads)
        assertTrue(peer.sent.isEmpty())
    }

    @Test fun groupOfferUsesGroupAndClientId() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        peer.policies = mapOf("sip:ops@mcx.test" to GroupFdPolicy(true, true, 1_000))
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        assertEquals(FdState.SENT, fd.send("sip:ops@mcx.test", true, file, metadata).state)
        val info = McdataInfo.parse(peer.sent.single().first { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
        assertEquals("group-fd", info.requestType); assertEquals("sip:ops@mcx.test", info.requestUri); assertEquals(peer.clientId, info.clientId)
        assertTrue(peer.sent.single().none { it.mediaType == ResourceLists.CONTENT_TYPE })
        // The group limit and switch apply before any upload.
        peer.policies = mapOf("sip:ops@mcx.test" to GroupFdPolicy(true, true, 4))
        assertTrue(runCatching { fd.send("sip:ops@mcx.test", true, file, metadata) }.exceptionOrNull() is FdError)
        peer.policies = mapOf("sip:ops@mcx.test" to GroupFdPolicy(false, true, null))
        assertTrue(runCatching { fd.send("sip:ops@mcx.test", true, file, metadata) }.exceptionOrNull() is FdError)
        assertEquals(1, files.uploads)
    }

    @Test fun refusedUploadAndRequestAreFailures() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        files.status = 413
        val refused = fd.send("sip:bob@mcx.test", false, file, metadata)
        assertEquals(FdState.FAILED, refused.state); assertTrue(refused.error!!.contains("413")); assertTrue(peer.sent.isEmpty())
        files.status = null
        peer.answer = { SipResponse(403, "Forbidden", Headers().add("Warning", "399 mcdata \"230 not authorised\"")) }
        val rejected = fd.send("sip:bob@mcx.test", false, file, metadata)
        assertEquals(FdState.FAILED, rejected.state); assertTrue(rejected.error!!.contains("230"))
    }

    /** TS 24.282 §10.2.2.1 p2 (D25): the media storage function of the MCData user profile, before the provisioned one. */
    @Test fun theContentServerOfTheUserProfile() = runTest {
        val peer = FakePeer().also { it.profileServer = "https://profile.example:8443/" }
        assertEquals("https://profile.example:8443", service(backgroundScope, peer, FakeFiles()).contentServer())
        peer.profileServer = null
        assertEquals(base, service(backgroundScope, peer, FakeFiles()).contentServer())
    }

    @Test fun discoveryCorrelatesResponse() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        lateinit var fd: FdService
        peer.answer = { parts ->
            if (McdataInfo.parse(parts.first().text).requestType == "msf-disc-req") backgroundScope.launch {
                fd.receive(request(listOf(Part(McdataInfo.CONTENT_TYPE,
                    McdataInfo(requestType = "msf-disc-res", controllerPsi = base).encode().toByteArray()))))
            }
            SipResponse(if (parts.size == 1) 200 else 202, "OK")
        }
        fd = service(backgroundScope, peer, files, FdConfig(contentServer = null))
        val (file, metadata) = staged()
        assertEquals(FdState.SENT, fd.send("sip:bob@mcx.test", false, file, metadata).state)
        assertEquals(base, fd.contentServer())
        assertEquals(2, peer.sent.size)
    }

    @Test fun offerRespondsBeforeDownloadStartsAndCompletes() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged("binary\u0000bytesÿ")
        val url = "$base/mcdata/files/abc/photo.jpg"; files.stored[url] = file
        val id = UUID.randomUUID()
        assertEquals(200, fd.receive(offer(url, metadata, from = "sip:alice@mcx.test", id = id)))
        assertEquals(FdState.OFFERED, fd.record(id.toString())!!.state)
        assertEquals(0, files.downloads)
        val done = fd.download(id.toString())
        assertEquals(FdState.COMPLETED, done.state)
        assertEquals(file.readBytes().toList(), File(done.localPath!!).readBytes().toList())
        assertEquals(listOf(FdNotificationType.ACCEPTED, FdNotificationType.COMPLETED), notices(peer))
        assertEquals(listOf("sip:alice@mcx.test"), ResourceLists.parse(peer.sent.last().first { it.mediaType == ResourceLists.CONTENT_TYPE }.text))
    }

    @Test fun duplicateOfferAndDoubleDownloadAreIdempotent() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val url = "$base/mcdata/files/abc/photo.jpg"; files.stored[url] = file
        val id = UUID.randomUUID()
        val request = offer(url, metadata, id = id)
        assertEquals(200, fd.receive(request)); assertEquals(200, fd.receive(request))
        assertEquals(1, fd.records.value.size)
        val results = listOf(async { fd.download(id.toString()) }, async { fd.download(id.toString()) }).awaitAll()
        assertTrue(results.all { it.state == FdState.COMPLETED })
        assertEquals(1, files.downloads)
        assertEquals(listOf(FdNotificationType.ACCEPTED, FdNotificationType.COMPLETED), notices(peer))
    }

    @Test fun completionRequiresMatchingBytesAndHash() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged("original")
        val url = "$base/mcdata/files/abc/photo.jpg"; files.stored[url] = tmp.newFile().apply { writeText("tampered") }
        val id = UUID.randomUUID()
        fd.receive(offer(url, metadata, id = id))
        val failed = fd.download(id.toString())
        assertEquals(FdState.FAILED, failed.state); assertTrue(failed.error!!.contains("hash"))
        assertNull(failed.localPath)
        assertEquals(listOf(FdNotificationType.ACCEPTED), notices(peer))
        // Retry once the right file is there: completion without a second ACCEPTED.
        files.stored[url] = file
        assertEquals(FdState.COMPLETED, fd.download(id.toString()).state)
        assertEquals(listOf(FdNotificationType.ACCEPTED, FdNotificationType.COMPLETED), notices(peer))
    }

    @Test fun expiredDeletedAndDeferredOffersUpdateState() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (_, metadata) = staged()
        val deferred = UUID.randomUUID(); val expired = UUID.randomUUID()
        fd.receive(offer("$base/mcdata/files/a/x", metadata, id = deferred))
        fd.receive(offer("$base/mcdata/files/b/x", metadata, id = expired))
        advanceTimeBy(5_001); runCurrent()
        assertEquals(FdState.DEFERRED, fd.record(deferred.toString())!!.state)
        assertEquals(listOf(FdNotificationType.DEFERRED, FdNotificationType.DEFERRED), notices(peer))
        val conversation = UUID.randomUUID()
        fd.receive(request(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(requestType = "notify").encode().toByteArray()),
            Part(McdataService.SIGNALLING, FdNetworkNotification(FdNetworkNotificationType.EXPIRED, 1, conversation, expired).encode()))))
        assertEquals(FdState.EXPIRED, fd.record(expired.toString())!!.state)
        assertFalse(fd.record(expired.toString())!!.downloadable)
        // A download of a file already removed is shown as expired too.
        assertEquals(FdState.EXPIRED, fd.download(deferred.toString()).state)
        // Rejection of a pending offer.
        val third = UUID.randomUUID()
        fd.receive(offer("$base/mcdata/files/c/x", metadata, id = third))
        assertEquals(FdState.REJECTED, fd.reject(third.toString()).state)
        assertEquals(FdNotificationType.REJECTED, notices(peer).last())
    }

    @Test fun mandatoryDownloadStartsAtOnce() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val url = "$base/mcdata/files/abc/photo.jpg"; files.stored[url] = file
        val id = UUID.randomUUID()
        fd.receive(offer(url, metadata, id = id, mandatory = true))
        runCurrent()
        assertEquals(FdState.COMPLETED, fd.record(id.toString())!!.state)
    }

    @Test fun groupNotificationsTrackEachRecipient() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val sent = fd.send("sip:ops@mcx.test", true, file, metadata)
        fun notice(type: FdNotificationType, from: String) = Part(McdataService.SIGNALLING,
            FdNotification(type, 1, UUID.fromString(sent.conversationId), UUID.fromString(sent.id), sender = from).encode())
        // One aggregated MESSAGE (TDC1), one body per notification.
        assertEquals(200, fd.receive(request(listOf(
            Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingGroupId = "sip:ops@mcx.test").encode().toByteArray()),
            notice(FdNotificationType.COMPLETED, "sip:bob@mcx.test"), notice(FdNotificationType.REJECTED, "sip:carol@mcx.test")))))
        assertEquals(mapOf("sip:bob@mcx.test" to FdNotificationType.COMPLETED, "sip:carol@mcx.test" to FdNotificationType.REJECTED),
            fd.record(sent.id)!!.notifications)
    }

    @Test fun everyNotificationIsKeptInOrder() = runTest {
        // TS 24.282 §12.2.1.2 2): a recipient's ACCEPTED and its COMPLETED right after, each told to the user.
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val sent = fd.send("sip:ops@mcx.test", true, file, metadata)
        fun notice(type: FdNotificationType, from: String) = request(listOf(Part(McdataService.SIGNALLING,
            FdNotification(type, 1, UUID.fromString(sent.conversationId), UUID.fromString(sent.id), sender = from).encode())))
        assertEquals(200, fd.receive(notice(FdNotificationType.ACCEPTED, "sip:bob@mcx.test")))
        assertEquals(200, fd.receive(notice(FdNotificationType.COMPLETED, "sip:bob@mcx.test")))
        assertEquals(200, fd.receive(notice(FdNotificationType.REJECTED, "sip:carol@mcx.test")))
        val record = fd.record(sent.id)!!
        assertEquals(listOf("sip:bob@mcx.test" to FdNotificationType.ACCEPTED, "sip:bob@mcx.test" to FdNotificationType.COMPLETED,
            "sip:carol@mcx.test" to FdNotificationType.REJECTED), record.notificationLog.map { it.from to it.type })
        assertEquals(mapOf("sip:bob@mcx.test" to FdNotificationType.COMPLETED, "sip:carol@mcx.test" to FdNotificationType.REJECTED),
            record.notifications)
        assertEquals(record, FdRecord.fromJson(record.toJson()))
    }

    @Test fun unauthorizedHttpRetriesOnce() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        files.unauthorised = 1
        assertEquals(FdState.SENT, fd.send("sip:bob@mcx.test", false, file, metadata).state)
        assertEquals(listOf("Bearer t1", "Bearer t2"), files.tokens); assertEquals(1, peer.refreshes)
        files.unauthorised = 2
        val failed = fd.send("sip:bob@mcx.test", false, file, metadata)
        assertEquals(FdState.FAILED, failed.state); assertTrue(failed.error!!.contains("401"))
        assertEquals(2, peer.refreshes)
    }

    @Test fun untrustedUrlNeverReceivesToken() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (_, metadata) = staged()
        for (url in listOf("https://evil.example/content/mcdata/files/a/x", "http://http-proxy:8443/content/mcdata/files/a/x",
                           "https://http-proxy:9443/content/mcdata/files/a/x", "https://http-proxy:8443/other/mcdata/files/a/x",
                           "https://user@http-proxy:8443/content/mcdata/files/a/x", "https://http-proxy:8443/content/mcdata/files/../../idms")) {
            val id = UUID.randomUUID()
            fd.receive(offer(url, metadata, id = id))
            val result = fd.download(id.toString())
            assertEquals(url, FdState.FAILED, result.state)
        }
        assertEquals(0, files.downloads)
        assertTrue(fd.trusted("https://HTTP-PROXY:8443/content/mcdata/files/a/x.jpg", base))
    }

    @Test fun malformedOffersAreRejectedAndForeignRequestsIgnored() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val fd = service(backgroundScope, peer, FakeFiles())
        val bad = request(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingUserId = "sip:alice@mcx.test").encode().toByteArray()),
            Part(McdataService.SIGNALLING, byteArrayOf(2, 0, 0))))
        assertEquals(400, fd.receive(bad))
        val sds = SipRequest("MESSAGE", "sip:bob@mcx.test", Headers().add("Accept-Contact", "*;+g.3gpp.mcdata.sds;require;explicit"))
        assertNull(fd.receive(sds))
        // An application's file is discarded, not offered.
        val app = request(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingUserId = "sip:alice@mcx.test").encode().toByteArray()),
            Part(McdataService.SIGNALLING, FdSignalling(1, UUID.randomUUID(), UUID.randomUUID(), "$base/mcdata/files/a/x",
                staged().second.encode(), applicationId = 7).encode())))
        assertEquals(200, fd.receive(app))
        assertTrue(fd.records.value.isEmpty())
        // The sender's own group offer, should it come back, is not offered to it.
        assertEquals(200, fd.receive(offer("$base/mcdata/files/a/x", staged().second, from = "sip:bob@mcx.test", group = "sip:ops@mcx.test")))
        assertTrue(fd.records.value.isEmpty())
    }

    @Test fun restartMarksUnfinishedTransfersInterrupted() = runTest {
        val saved = mutableMapOf<String, FdRecord>()
        val (_, metadata) = staged()
        fun rec(state: FdState) = FdRecord(UUID.randomUUID().toString(), UUID.randomUUID().toString(), FdDirection.INCOMING,
            "sip:alice@mcx.test", null, metadata, url = "$base/mcdata/files/a/x", state = state)
        listOf(rec(FdState.DOWNLOADING), rec(FdState.COMPLETED), rec(FdState.OFFERED)).forEach { saved[it.id] = it }
        val store = object : FdPersistence {
            override fun load() = saved.values.toList()
            override fun put(record: FdRecord) { saved[record.id] = record }
        }
        val fd = service(backgroundScope, FakePeer(), FakeFiles(), persistence = store)
        assertEquals(listOf(FdState.INTERRUPTED, FdState.COMPLETED, FdState.OFFERED), fd.records.value.map { it.state })
        assertEquals(FdState.INTERRUPTED, saved[fd.records.value.first().id]!!.state)
        assertTrue(fd.records.value.first().downloadable)
        // Records survive a JSON round trip.
        fd.records.value.forEach { assertEquals(it, FdRecord.fromJson(it.toJson())) }
    }

    @Test fun clearForgetsFilesAndOnlyOwnCopies() = runTest {
        val saved = mutableMapOf<String, FdRecord>()
        val own = tmp.newFolder()
        val inside = File(own, "received.jpg").apply { writeText("x") }
        val outside = tmp.newFile().apply { writeText("y") }
        val (_, metadata) = staged()
        fun rec(path: File) = FdRecord(UUID.randomUUID().toString(), UUID.randomUUID().toString(), FdDirection.INCOMING,
            "sip:alice@mcx.test", null, metadata, localPath = path.path, state = FdState.COMPLETED)
        listOf(rec(inside), rec(outside)).forEach { saved[it.id] = it }
        val store = object : FdPersistence {
            override fun load() = saved.values.toList()
            override fun put(record: FdRecord) { saved[record.id] = record }
            override fun remove(id: String) { saved.remove(id) }
        }
        val fd = FdService(backgroundScope, FakePeer(), FdConfig(contentServer = base), FakeFiles(), own, store, clock = { 1_790_000_000 })
        assertEquals(2, fd.records.value.size)
        fd.clear()
        assertTrue(fd.records.value.isEmpty() && saved.isEmpty())
        assertTrue(!inside.exists() && outside.exists()) // only the service's own copies are deleted
    }

    @Test fun namesAreSafeForHeadersAndPaths() {
        assertEquals("_etc_passwd", FdService.uploadName("../etc/passwd"))
        assertEquals("a__b_c.pdf", FdService.uploadName("a\r\nb\"c.pdf"))
        assertEquals("file", FdService.uploadName("日本"))
        assertEquals("_etc_passwd", FdService.localName("/etc/passwd"))
        assertEquals("日本.pdf", FdService.localName("日本.pdf"))
        assertEquals("file", FdService.localName(".."))
    }

    // Release and extension (TS 24.282 §6.2.2.4, §13.2.4.5, §13.2.6.3).

    @Test fun ownDistributionIsTerminatedAndTheServersAnswerRecorded() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val sent = fd.send("sip:bob@mcx.test", false, file, metadata)
        fd.terminate(sent.id, "cancel")
        val parts = peer.sent.last()
        val info = McdataInfo.parse(parts.single { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
        assertEquals("one-to-one-fd", info.requestType)
        assertEquals(peer.clientId, info.clientId)
        assertEquals(listOf("sip:bob@mcx.test"), ResourceLists.parse(parts.single { it.mediaType == ResourceLists.CONTENT_TYPE }.text))
        val termination = FdHttpTermination.decode(signalling(parts))
        assertEquals(TerminationType.REQUEST, termination.type)
        assertEquals(sent.url, termination.fileUrl)
        assertEquals(sent.id, termination.messageId.toString())
        // TS 24.282 §6.3.6.1: the server's answer.
        fd.receive(request(listOf(Part(McdataService.SIGNALLING, FdHttpTermination(UUID.fromString(sent.conversationId),
            UUID.fromString(sent.id), TerminationType.RESPONSE, releaseSucceeded = true).encode()))))
        assertEquals("terminated", fd.record(sent.id)!!.release)
    }

    @Test fun extensionRequestWithoutAStoredControllerPsiNamesTheMcdataPsi() = runTest {
        // TS 24.282 §13.2.4.5.2.2 3)a): <mcdata-controller-psi> is mandatory; no intent stored one, so the MCData PSI.
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val sent = fd.send("sip:bob@mcx.test", false, file, metadata)
        fd.terminate(sent.id, "extend")
        val info = McdataInfo.parse(peer.sent.last().single { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
        assertEquals("sip:mcdata@mcx.test", info.controllerPsi)
        assertEquals("one-to-one-fd", info.requestType)
        assertEquals(TerminationType.EXTENSION_REQUEST, FdHttpTermination.decode(signalling(peer.sent.last())).type)
        // An intent without <mcdata-controller-psi> leaves the fallback; other terminations carry no controller PSI.
        fd.receive(request(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(requestUri = "sip:alice@mcx.test").encode().toByteArray()),
            Part(McdataService.SIGNALLING, FdHttpTermination(UUID.fromString(sent.conversationId), UUID.fromString(sent.id),
                TerminationType.INTENT_TO_RELEASE).encode()))))
        fd.terminate(sent.id, "extend")
        assertEquals("sip:mcdata@mcx.test",
            McdataInfo.parse(peer.sent.last().single { it.mediaType == McdataInfo.CONTENT_TYPE }.text).controllerPsi)
        fd.terminate(sent.id, "cancel")
        assertEquals(null, McdataInfo.parse(peer.sent.last().single { it.mediaType == McdataInfo.CONTENT_TYPE }.text).controllerPsi)
    }

    @Test fun intentToReleaseThenExtensionRequestWithTheControllerPsi() = runTest {
        val peer = FakePeer(); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val sent = fd.send("sip:ops@mcx.test", true, file, metadata)
        fd.receive(request(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(controllerPsi = "sip:controller@mcx.test").encode().toByteArray()),
            Part(McdataService.SIGNALLING, FdHttpTermination(UUID.fromString(sent.conversationId), UUID.fromString(sent.id),
                TerminationType.INTENT_TO_RELEASE).encode()))))
        assertEquals("release pending", fd.record(sent.id)!!.release)
        fd.terminate(sent.id, "extend")
        val info = McdataInfo.parse(peer.sent.last().single { it.mediaType == McdataInfo.CONTENT_TYPE }.text)
        assertEquals("sip:controller@mcx.test", info.controllerPsi)
        assertEquals("group-fd", info.requestType)
        assertEquals(TerminationType.EXTENSION_REQUEST, FdHttpTermination.decode(signalling(peer.sent.last())).type)
        // The authorised user's intent to release carries the Reason (§13.2.6.3.2.1 step 3); its extension response the answer.
        fd.terminate(sent.id, "release-intent", reason = "quota")
        assertEquals(listOf("Reason" to "SIP;cause=200;text=\"quota\""), peer.headers.last())
        fd.terminate(sent.id, "extension-response", accept = false)
        assertEquals(false, FdHttpTermination.decode(signalling(peer.sent.last())).extensionAccepted)
    }

    @Test fun fdHttpTerminationCodec() {
        val m = FdHttpTermination(UUID.randomUUID(), UUID.randomUUID(), TerminationType.EXTENSION_RESPONSE, extensionAccepted = true,
            fileUrl = "https://x/f")
        assertEquals(m, FdHttpTermination.decode(m.encode()))
        assertEquals(0x0d, m.encode()[0].toInt())
    }

    @Test fun aNetworkNotificationGoesToTheApplicationItNamesOrToTheUser() = runTest {
        val fd = service(backgroundScope, FakePeer("sip:bob@mcx.test"), FakeFiles())
        val got = mutableListOf<String?>()
        fd.onNetworkNotification = { _, _, application -> got += application }
        fun notice(app: Int? = null, ext: ExtendedApplicationId? = null) = request(listOf(Part(McdataService.SIGNALLING,
            FdNetworkNotification(FdNetworkNotificationType.DELETED, 1, UUID.randomUUID(), UUID.randomUUID(), app, ext).encode())))
        // TS 24.282 §12.4.4 6): an Application ID or an Extended application ID; 7): neither.
        assertEquals(200, fd.receive(notice(app = 7)))
        assertEquals(200, fd.receive(notice(ext = ExtendedApplicationId.of("urn:app:map"))))
        assertEquals(200, fd.receive(notice()))
        assertEquals(listOf("application 7", "application urn:app:map", null), got)
    }

    @Test fun aFileForAKnownApplicationIsNotTheUsers() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val fd = service(backgroundScope, peer, FakeFiles())
        fd.applications.ids = setOf(7); fd.applications.extended = setOf("map")
        val shown = mutableListOf<FdRecord>()
        fd.onOffer = { shown += it }
        fun offer(app: Int?, ext: String?) = UUID.randomUUID().also { id -> runBlocking { fd.receive(request(listOf(
            Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingUserId = "sip:alice@mcx.test").encode().toByteArray()),
            Part(McdataService.SIGNALLING, FdSignalling(1, UUID.randomUUID(), id, "$base/mcdata/files/a/x", staged().second.encode(),
                applicationId = app, extendedApplicationId = ext?.let(ExtendedApplicationId::of)).encode())))) } }.toString()
        // TS 24.282 §10.2.1.2.3 2)b), 2A)b): unknown ones are discarded.
        offer(8, null); offer(null, "other")
        assertTrue(fd.records.value.isEmpty())
        // 2)c), 2A)c): known ones are offered to the application, not to the user; the record survives a restart.
        for (id in listOf(offer(7, null), offer(null, "map"))) {
            val record = fd.record(id)!!
            assertTrue(record.forApplication)
            assertEquals(record, FdRecord.fromJson(record.toJson()))
            fd.reject(id)
            val notice = FdNotification.decode(signalling(peer.sent.last()))
            assertEquals(record.applicationId to record.extendedApplicationId, notice.applicationId to notice.extendedApplicationId)
        }
        assertTrue(shown.isEmpty())
    }

    @Test fun anFdRequestCarriesItsConversationReplyAndApplication() = runTest {
        val peer = FakePeer(); val fd = service(backgroundScope, peer, FakeFiles())
        val (file, metadata) = staged()
        val ids = MessageIds(UUID.randomUUID(), UUID.randomUUID(), 7, ExtendedApplicationId.of("map"))
        val sent = fd.send("sip:bob@mcx.test", false, file, metadata, ids)
        // TS 24.282 §6.2.2.2 3), 5), 7).
        val request = FdSignalling.decode(signalling(peer.sent.single()))
        assertEquals(ids, MessageIds(request.conversationId, request.inReplyTo, request.applicationId, request.extendedApplicationId))
        assertEquals(sent, FdRecord.fromJson(sent.toJson()))
        // §6.2.2.4 3): its release names the application too.
        fd.terminate(sent.id, "cancel")
        val termination = FdHttpTermination.decode(signalling(peer.sent.last()))
        assertEquals(ids.conversationId, termination.conversationId)
        assertEquals(ids.applicationId to ids.extendedApplicationId, termination.applicationId to termination.extendedApplicationId)
    }

    @Test fun aStoppedTransmissionIsFoundByConversationMessageAndUrlTogether() = runTest {
        val peer = FakePeer(); val fd = service(backgroundScope, peer, FakeFiles())
        val (file, metadata) = staged()
        val sent = fd.send("sip:bob@mcx.test", false, file, metadata)
        suspend fun stopped(conversation: String, url: String?) = fd.receive(request(listOf(Part(McdataService.SIGNALLING, FdHttpTermination(
            UUID.fromString(conversation), UUID.fromString(sent.id), TerminationType.TRANSMISSION_STOPPED, fileUrl = url).encode())))
            .also { it.headers.add("Reason", "SIP;cause=200;text=\"quota\"") })
        // TS 24.282 §13.2.3.3.2.1 3).
        stopped(UUID.randomUUID().toString(), sent.url)
        stopped(sent.conversationId, sent.url + "x")
        assertNull(fd.record(sent.id)!!.release)
        stopped(sent.conversationId, sent.url)
        assertEquals("stopped", fd.record(sent.id)!!.release)
        assertEquals("SIP;cause=200;text=\"quota\"", fd.record(sent.id)!!.releaseReason)
    }

    @Test fun filesJoinTheConversationThreads() = runTest {
        val peer = FakePeer("sip:bob@mcx.test"); val files = FakeFiles()
        val fd = service(backgroundScope, peer, files)
        val (file, metadata) = staged()
        val sent = fd.send("sip:alice@mcx.test", false, file, metadata)
        val reply = UUID.randomUUID()
        fd.receive(request(listOf(Part(McdataInfo.CONTENT_TYPE, McdataInfo(callingUserId = "sip:alice@mcx.test").encode().toByteArray()),
            Part(McdataService.SIGNALLING, FdSignalling(1, UUID.fromString(sent.conversationId), reply, sent.url!!, metadata.encode(),
                inReplyTo = UUID.fromString(sent.id)).encode()))))
        assertEquals(sent.id, fd.record(reply.toString())!!.inReplyTo)
        // TS 24.282 §10.2.1.2.3 8)b), c): on acceptance.
        assertEquals(1, fd.threads.all().values.single().size)
        fd.download(reply.toString())
        assertEquals(listOf(UUID.fromString(sent.id), reply), fd.threads.all().values.single().map { it.messageId })
        assertEquals(sent.id, fd.threads.all().values.single().last().inReplyTo.toString())
    }

    @Test fun theFdRequestDescribesTheFileAndHowLongItIsAvailable() = runTest {
        val peer = FakePeer().apply { availability = 600 }
        val fd = service(backgroundScope, peer, FakeFiles())
        val (file, metadata) = staged()
        // TS 24.282 §6.2.2.2 11), §15.2.17; TS 24.484 §10.4.2.1 <default-file-availability>.
        val sent = fd.send("sip:bob@mcx.test", false, file, metadata.copy(modified = 1_780_000_000))
        val offered = FileMetadata.parse(FdSignalling.decode(signalling(peer.sent.last())).metadata!!)
        assertEquals(listOf<Any?>(1_780_000_000L, 1_790_000_600L, "photo.jpg"), listOf(offered.modified, offered.availableUntil, offered.description))
        assertEquals(sent, FdRecord.fromJson(sent.toJson()))
        peer.availability = null
        fd.send("sip:bob@mcx.test", false, file, metadata.copy(description = "the gate"))
        val plain = FileMetadata.parse(FdSignalling.decode(signalling(peer.sent.last())).metadata!!)
        assertEquals(listOf<Any?>(null, null, "the gate"), listOf(plain.modified, plain.availableUntil, plain.description))
    }
}
