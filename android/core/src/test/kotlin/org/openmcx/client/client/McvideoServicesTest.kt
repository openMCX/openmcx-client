//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.McService
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.client.McvideoLab.Companion.A
import org.openmcx.client.client.McvideoLab.Companion.ALICE
import org.openmcx.client.client.McvideoLab.Companion.BOB
import org.openmcx.client.client.McvideoLab.Companion.CAROL
import org.openmcx.client.mcptt.CallError
import org.openmcx.client.mcptt.FunctionalAliasPidf
import org.openmcx.client.mcvideo.McvideoAuthorisation
import org.openmcx.client.mcvideo.McvideoAuthorisationTest
import org.openmcx.client.mcvideo.McvideoInfo
import org.openmcx.client.mcvideo.VideoRegroup

/**
 * The MCVideo procedures by MESSAGE: the binding of a functional alias with groups (TS 24.281 §20.4.2.1) and the remote
 * change of the selected group (§9.2.4).
 */
class McvideoServicesTest {
    private val alias = "sip:control-room.alias@mcx.test"
    private val b = "sip:video-b@mcx.test"

    private fun bindings(lab: McvideoLab) = lab.sent("MESSAGE").filter { lab.info(it)?.requestType == "fa-group-binding-req" }

    /** The server makes [alias] active for alice (§20.2.1.3). */
    private suspend fun activate(lab: McvideoLab) {
        lab.client.aliasRequest("activate", listOf(alias), McService.MCVIDEO)
        val subscribe = lab.sent("SUBSCRIBE").last { lab.info(it)?.reqType != null }
        lab.core.notify(subscribe, "presence", "active;expires=3600", FunctionalAliasPidf.CONTENT_TYPE,
            "<?xml version=\"1.0\"?><presence xmlns=\"urn:ietf:params:xml:ns:pidf\" xmlns:fa=\"urn:3gpp:ns:mcvideoPresInfoFA:1.0\" " +
                "entity=\"$ALICE\"><tuple id=\"urn:uuid:1\"><status><fa:functionalAlias functionalAliasID=\"$alias\" status=\"activated\"/>" +
                "</status></tuple></presence>")
        lab.waitFor("active") { alias in lab.client.aliasesOf(McService.MCVIDEO).value.active }
    }

    /**
     * §20.4.2.1.2 1) to 6): a MESSAGE to the PSI with the MCVideo ICSI and tags, <request-type> "fa-group-binding-req",
     * <binding-ind> "true", the alias in <binding-fa-uri> and the groups in the resource list; §20.4.2.1.3: <binding-ind>
     * "false" and <unbinding-fa-uri>. The answer is the outcome.
     */
    @Test
    fun aliasBoundAndUnbound() = runBlocking {
        val lab = McvideoLab(mapOf("allow-functional-alias-binding-with-group" to true))
        activate(lab)
        assertEquals(200, lab.video.bindAlias(true, alias, listOf(A, b)).status)
        val request = bindings(lab).single()
        assertEquals("sip:mcvideo@mcx.test", request.uri)
        assertEquals(Icsi.MCVIDEO, request.headers["P-Preferred-Service"])
        assertTrue(request.headers.all("Accept-Contact").any { it == "*;+g.3gpp.mcvideo;require;explicit" })
        assertTrue(request.headers.all("Accept-Contact").any { "g.3gpp.icsi-ref" in it && it.endsWith(";require;explicit") })
        val info = lab.info(request)!!
        assertEquals(true, info.binding)
        assertEquals(alias, info.bindingAlias)
        assertNull(info.unbindingAlias)
        assertEquals("urn:uuid:1", info.clientId)
        assertEquals(listOf(A, b), ResourceLists.parse(lab.part(request, ResourceLists.CONTENT_TYPE)!!))
        lab.video.bindAlias(false, alias, listOf(b))
        val unbind = lab.info(bindings(lab).last())!!
        assertEquals(false, unbind.binding)
        assertEquals(alias, unbind.unbindingAlias)
        assertNull(unbind.bindingAlias)
        // A 4xx is the refusal, with the server's reason.
        lab.answer = { if (it.method == "MESSAGE") VideoAnswer(403, "178 functional alias already bound") else VideoAnswer() }
        val refused = runCatching { lab.video.bindAlias(true, alias, listOf(A)) }.exceptionOrNull() as CallError
        assertEquals(403, refused.status)
        assertTrue("178" in refused.message!!)
        lab.stop()
    }

    /** §20.4.2.1.2 and §20.4.2.1.3: without <allow-functional-alias-binding-with-group> "true" nothing is sent; nor for an alias not active. */
    @Test
    fun aliasBindingNotAllowed() = runBlocking {
        val lab = McvideoLab()
        activate(lab)
        for (bind in listOf(true, false))
            assertTrue(runCatching { lab.video.bindAlias(bind, alias, listOf(A)) }.exceptionOrNull() is McvideoAuthorisation.NotAuthorised)
        assertTrue(bindings(lab).isEmpty())
        lab.stop()
        val inactive = McvideoLab(mapOf("allow-functional-alias-binding-with-group" to true))
        assertTrue(runCatching { inactive.video.bindAlias(true, alias, listOf(A)) }.exceptionOrNull() is CallError)
        assertTrue(bindings(inactive).isEmpty())
        inactive.stop()
    }

    private fun selections(lab: McvideoLab) = lab.sent("MESSAGE").filter { lab.info(it)?.requestType == "group-selection-change-request" }
    private fun responses(lab: McvideoLab) = lab.sent("MESSAGE").filter { lab.info(it)?.responseType == "group-selection-change-response" }

    /**
     * §9.2.4.2.1: the MESSAGE with the group in <mcvideo-request-uri> and the target in the resource list; the target's
     * response gives the outcome. Step 1: a user not in <RemoteGroupSelectionURIList>; nothing is sent.
     */
    @Test
    fun groupSelectionRequested() = runBlocking {
        val lab = McvideoLab(profile = McvideoAuthorisationTest.profile(ALICE, emptyMap(), remoteSelection = listOf(BOB)))
        assertTrue(runCatching { lab.video.groupSelection.changeSelectedGroup(CAROL, A) }.exceptionOrNull() is CallError)
        assertTrue(selections(lab).isEmpty())
        assertEquals(200, lab.video.groupSelection.changeSelectedGroup(BOB, A).status)
        val request = selections(lab).single()
        assertEquals("sip:mcvideo@mcx.test", request.uri)
        assertEquals(Icsi.MCVIDEO, request.headers["P-Preferred-Service"])
        assertEquals(A, lab.info(request)!!.requestUri)
        assertEquals(listOf(BOB), ResourceLists.parse(lab.part(request, ResourceLists.CONTENT_TYPE)!!))
        assertEquals(200, lab.message(McvideoInfo(callingUserId = BOB, callingGroupId = A, responseType = "group-selection-change-response",
            groupChangeOutcome = "success")))
        lab.waitFor("outcome") { lab.video.groupSelection.state.value.outcome?.outcome == "success" }
        assertEquals(A, lab.video.groupSelection.state.value.outcome?.target)
        lab.stop()
    }

    /** §9.2.4.2.1 step 1A: no request for a group with <preconfigured-group-use-only> "true". */
    @Test
    fun groupSelectionOfAPreconfiguredGroup() = runBlocking {
        val lab = McvideoLab(profile = McvideoAuthorisationTest.profile(ALICE, emptyMap(), remoteSelection = listOf(BOB)),
            groupDocument = McvideoAuthorisationTest.groupDocument(A, listOf(ALICE), listOf(ALICE))
                .replace("<cp:ruleset>", "<gi:preconfigured-group-use-only>true</gi:preconfigured-group-use-only><cp:ruleset>"))
        assertTrue(runCatching { lab.video.groupSelection.changeSelectedGroup(BOB, A) }.exceptionOrNull() is CallError)
        assertTrue(selections(lab).isEmpty())
        lab.stop()
    }

    /**
     * §9.2.1.2.1.1 and §9.2.2.2.1.1 (the first paragraph): a prearranged or chat group call on a group whose document has
     * <preconfigured-group-use-only> "true" is refused to the user, and no INVITE is sent.
     */
    @Test
    fun noCallOnAPreconfiguredGroup() = runBlocking {
        val lab = McvideoLab(groupDocument = McvideoAuthorisationTest.groupDocument(A, listOf(ALICE), listOf(ALICE))
            .replace("<cp:ruleset>", "<gi:preconfigured-group-use-only>true</gi:preconfigured-group-use-only><cp:ruleset>"))
        for (call in listOf<suspend () -> Unit>({ lab.video.groupCall(A) }, { lab.video.joinChat(A) })) {
            val e = runCatching { call() }.exceptionOrNull()
            assertTrue("$e", e is CallError && e.message!!.contains("calls are not allowed on the preconfigured group"))
        }
        assertTrue(lab.sent("INVITE").isEmpty())
        assertNull(lab.video.active)
        lab.stop()
    }

    /**
     * §22.2.7.1: the notification of an ad hoc group call redirection (<forwarding-reason> "migrated", §6.3.3.1.25) is
     * answered 200 (OK) (step 2) and the user told of it (step 1).
     */
    @Test
    fun adhocRedirectionNotified() = runBlocking {
        val lab = McvideoLab()
        lab.core.answers.clear()
        assertEquals(200, lab.message(McvideoInfo(requestUri = ALICE, callingGroupId = "sip:adhoc-1@mcx.test",
            partnerId = "sip:bob.mcvideo@partner.test", primaryId = BOB, forwardingReason = "migrated")))
        lab.waitFor("redirection") { lab.video.redirections.value.isNotEmpty() }
        val r = lab.video.redirections.value.single()
        assertEquals("sip:adhoc-1@mcx.test", r.group)
        assertEquals("sip:bob.mcvideo@partner.test", r.partner)
        assertEquals(BOB, r.primary)
        assertEquals(false, r.inCall)
        lab.stop()
    }

    /**
     * TS 24.281 §21.2.1.3: the server's notice of a regroup using a preconfigured group is answered 200 (2)), the regroup
     * stored with its groups (3)) and kept until §21.2.1.4's removal; a notice from anyone but the server is refused.
     */
    @Test
    fun regroupNoticeStored() = runBlocking {
        val lab = McvideoLab()
        lab.core.answers.clear()
        fun regroup(action: String, from: String = "sip:mcvideo@mcx.test"): Int {
            val (type, body) = org.openmcx.client.body.Multipart.encode(listOf(
                org.openmcx.client.body.Part(McvideoInfo.CONTENT_TYPE, McvideoInfo(requestUri = ALICE).encode().toByteArray()),
                org.openmcx.client.body.Part(VideoRegroup.CONTENT_TYPE, ("<?xml version=\"1.0\"?><mcvideoregroup xmlns=\"${VideoRegroup.NAMESPACE}\">" +
                    "<mcvideoregroup-Params><preconfig-group-id><preconfigured-group>sip:video-regroup@mcx.test</preconfigured-group></preconfig-group-id>" +
                    "<mcvideo-regroup-uri><mcvideo-regroup-uri>sip:video-rg1@mcx.test</mcvideo-regroup-uri></mcvideo-regroup-uri>" +
                    "<groups-for-regroup><group>$A</group><group>sip:b@mcx.test</group></groups-for-regroup>" +
                    "<regroup-action>$action</regroup-action></mcvideoregroup-Params></mcvideoregroup>").toByteArray())))
            lab.core.message(type, String(body), from = from)
            return lab.core.answer().status
        }
        assertEquals(200, regroup("create"))
        val stored = lab.video.regroups.regroups.value["sip:video-rg1@mcx.test"]!!
        assertEquals("sip:video-regroup@mcx.test", stored.preconfigured)
        assertEquals(listOf(A, "sip:b@mcx.test"), stored.groups)
        assertEquals(403, regroup("remove", from = "sip:mallory@mcx.test"))
        assertTrue(lab.video.regroups.regroups.value.isNotEmpty())
        assertEquals(200, regroup("remove"))
        assertTrue(lab.video.regroups.regroups.value.isEmpty())
        lab.stop()
    }

    /**
     * §9.2.4.2.2: 1) with <affiliation-required> the affiliation first, 2) the group selected, 3) the response "success" to
     * the requester; the next group call goes to it. A group this client cannot select: "fail", the selected group kept.
     */
    @Test
    fun groupSelectionChanged() = runBlocking {
        val lab = McvideoLab(groups = listOf(A))
        assertEquals(A, lab.video.groupSelection.selected)
        assertEquals(200, lab.message(McvideoInfo(callingUserId = BOB, callingGroupId = b, requestType = "group-selection-change-request",
            affiliationRequired = true)))
        lab.waitFor("response", 20) { responses(lab).isNotEmpty() }
        assertTrue(lab.core.requests.mapNotNull { lab.affiliation(it) }.last().containsAll(setOf(A, b)))
        val response = responses(lab).single()
        assertEquals(b, lab.info(response)!!.requestUri)
        assertEquals("success", lab.info(response)!!.groupChangeOutcome)
        assertEquals(listOf(BOB), ResourceLists.parse(lab.part(response, ResourceLists.CONTENT_TYPE)!!))
        assertEquals(b, lab.video.groupSelection.selected)
        assertEquals(b, lab.video.groupCall().groupId)
        lab.video.hangup()
        assertEquals(200, lab.message(McvideoInfo(callingUserId = BOB, callingGroupId = "sip:unknown@mcx.test", requestType = "group-selection-change-request")))
        lab.waitFor("second response") { responses(lab).size == 2 }
        assertEquals("fail", lab.info(responses(lab).last())!!.groupChangeOutcome)
        assertEquals(b, lab.video.groupSelection.selected)
        // Without a calling user it is refused (the answers to the affiliation NOTIFYs set aside).
        lab.core.answers.clear()
        assertEquals(403, lab.message(McvideoInfo(callingGroupId = A, requestType = "group-selection-change-request")))
        lab.stop()
    }
}
