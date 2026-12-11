//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.client

import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.openmcx.client.body.Affiliation
import org.openmcx.client.body.McService
import org.openmcx.client.client.McvideoLab.Companion.A
import org.openmcx.client.client.McvideoLab.Companion.ALICE
import org.openmcx.client.location.Point
import org.openmcx.client.location.encodeLatitude
import org.openmcx.client.location.encodeLongitude

/** TS 24.281 §8.2.1.7: the rules based affiliation of MCVideo, by the user profile's rules and the groups' areas. */
class McvideoLocationRulesTest {
    private val b = "sip:video-b@mcx.test"
    private var lab: McvideoLab? = null
    @After fun stop() { lab?.stop() }

    private fun area(p: String = "") = listOf(45.0005 to 9.999, 45.0005 to 10.001, 45.0013 to 10.001, 45.0013 to 9.999).joinToString("", "<${p}PolygonArea>", "</${p}PolygonArea>") {
        (lat, lon) -> "<${p}Corner><${p}Longitude>${encodeLongitude(lon)}</${p}Longitude><${p}Latitude>${encodeLatitude(lat)}</${p}Latitude></${p}Corner>" }
    private val inside = Point.at(45.0009, 10.0)
    private val outside = Point.at(45.0018, 10.0)

    private fun profile(rules: String) = "<mcvideo-user-profile xmlns=\"urn:3gpp:ns:mcvideo:user-profile:1.0\" XUI-URI=\"$ALICE\" user-profile-index=\"1\">" +
        "<Common index=\"1\"><MCVideoUserID><uri-entry>$ALICE</uri-entry></MCVideoUserID></Common><OnNetwork index=\"1\">$rules</OnNetwork></mcvideo-user-profile>"

    private fun group(extra: String) = "<group xmlns=\"urn:oma:xml:poc:list-service\" xmlns:gi=\"urn:3gpp:ns:mcpttGroupInfo:1.0\"><list-service uri=\"$A\">$extra</list-service></group>"

    private fun McvideoLab.affiliated(group: String) = Affiliation.counts(client.status.value.mcvideo.affiliations[group])

    /** §8.2.1.7.2 and §8.2.1.2: a rule affiliates on entering its area; the user's de-affiliation is suppressed while it holds. */
    @Test fun profileRules() = runBlocking {
        val lab = McvideoLab(profile = profile("<MCVideoGroupInfo><MCVideo-Group-ID><uri-entry>$b</uri-entry></MCVideo-Group-ID><anyExt>" +
            "<RulesForAffiliation><ListOfLocationCriteria><EnterSpecificArea>${area()}</EnterSpecificArea></ListOfLocationCriteria></RulesForAffiliation>" +
            "<manual-deaffiliation-not-allowed-if-affiliation-rules-are-met>true</manual-deaffiliation-not-allowed-if-affiliation-rules-are-met>" +
            "</anyExt></MCVideoGroupInfo>"), groups = listOf(A)).also { lab = it }
        val rules = lab.client.locationRules
        lab.waitFor("rules loaded") { rules.state.value[McService.MCVIDEO]?.loaded == true }
        rules.position(outside)
        Thread.sleep(200)
        assertTrue(!lab.affiliated(b))
        rules.position(inside)
        lab.waitFor("rule affiliation") { lab.affiliated(b) && b in rules.state.value[McService.MCVIDEO]!!.ruleAffiliated }
        val refusal = runCatching { rules.userAffiliation(McService.MCVIDEO, b, affiliate = false) }.exceptionOrNull()
        assertTrue("$refusal", refusal?.message?.contains("not allowed") == true)
        assertTrue(lab.affiliated(b))
    }

    /** §8.2.1.7.3: outside a group's mandatory area the client de-affiliates, and may not affiliate; back in it, it is affiliated again. */
    @Test fun mandatoryArea() = runBlocking {
        val lab = McvideoLab(profile = profile(""), groups = listOf(A),
            groupDocument = group("<gi:mandatory-geographic-area>${area("gi:")}</gi:mandatory-geographic-area>")).also { lab = it }
        val rules = lab.client.locationRules
        lab.waitFor("affiliated, rules loaded") { lab.affiliated(A) && rules.state.value[McService.MCVIDEO]?.loaded == true }
        rules.position(inside)
        Thread.sleep(200)
        assertTrue(lab.affiliated(A))
        rules.position(outside)
        lab.waitFor("left") { !lab.affiliated(A) && A in rules.state.value[McService.MCVIDEO]!!.areaLeft }
        val refusal = runCatching { rules.userAffiliation(McService.MCVIDEO, A, affiliate = true) }.exceptionOrNull()
        assertEquals("outside the geographic area of $A", refusal?.message)
        rules.position(inside)
        lab.waitFor("back") { lab.affiliated(A) }
    }
}
