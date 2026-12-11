//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import org.openmcx.client.body.McService
import org.openmcx.client.body.Multipart
import org.openmcx.client.body.Part
import org.openmcx.client.body.ResourceLists
import org.openmcx.client.sip.SipResponse
import java.util.UUID

/**
 * The target of an ad hoc group communication (TS 24.282 §24.2.2.1.1, §9.2.2.2.1 step 3A), written as the reference
 * client's `adhoc=<spec>`: the MCData IDs (and functional aliases, §9.2.2.2.1 step 3A b ii) of its participants
 * ("ID,ID,..."), participant criteria ("criteria=<criteria>"), or an ad hoc group already created ("group=<ad hoc group>").
 */
data class AdhocTarget(val participants: List<String> = emptyList(), val criteria: String? = null, val group: String? = null) {
    /** The resource list of the participants, when they are listed (§9.2.2.2.1 step 3A a ii). */
    fun resourceLists(): List<Part> = if (participants.isEmpty()) emptyList()
        else listOf(Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(participants).toByteArray()))

    /** The mcdata-info of the request: the criteria (§24.2.2.1.1 step 5) or the ad hoc group already created. */
    fun info(base: McdataInfo) = base.copy(participantCriteria = criteria, requestUri = group)

    val label: String get() = group ?: criteria?.let { "criteria $it" } ?: participants.joinToString(",")

    companion object {
        const val PREFIX = "adhoc="

        fun parse(spec: String): AdhocTarget = when {
            spec.startsWith("criteria=") -> AdhocTarget(criteria = spec.removePrefix("criteria=").takeIf { it.isNotBlank() })
            spec.startsWith("group=") -> AdhocTarget(group = spec.removePrefix("group=").takeIf { it.isNotBlank() })
            else -> AdhocTarget(spec.split(',').map { it.trim() }.filter { it.isNotEmpty() })
        }.also { if (it.participants.isEmpty() && it.criteria == null && it.group == null)
            throw SdsError("an ad hoc group needs MCData IDs, criteria=<criteria> or group=<ad hoc group>") }

        /** The ad hoc target of [target] when it is written `adhoc=...`, else null. */
        fun of(target: String): AdhocTarget? = if (target.startsWith(PREFIX)) parse(target.removePrefix(PREFIX)) else null

        /** TS 24.282 §24.2.2.1.1, on a SIP 2xx response, step 4: the ad hoc group the 2xx names in <mcdata-calling-group-id>. */
        fun groupOf(response: SipResponse): String? = infoOf(response)?.callingGroupId

        /** The mcdata-info of a response (its <mcdata-calling-group-id>, and step 3: its <preconfigured-group-id>), or null. */
        fun infoOf(response: SipResponse): McdataInfo? = runCatching {
            Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }
                ?.let { McdataInfo.parse(it.text) }
        }.getOrNull()
    }
}

/**
 * A one-to-one communication over the media plane to a functional alias, written `fa=<alias>` (TS 24.282 §22, with
 * §9.2.3.2.3, §9.2.4.2.3 and §10.2.5.2.3 for the alias in use): the INVITE names the alias in its resource list with
 * <call-to-functional-alias-ind>; a 300 (Multiple Choices) names the MCData ID to invite instead, the alias then
 * called (as the signalling plane's §9.2.2.2.1 and IP connectivity's §20.2.1).
 */
object AliasTarget {
    const val PREFIX = "fa="
    fun of(target: String): String? = target.takeIf { it.startsWith(PREFIX) }?.removePrefix(PREFIX)?.takeIf { it.isNotBlank() }

    /** After a 300: the MCData ID of <mcdata-request-uri>, or null. */
    fun selected(response: SipResponse): String? = runCatching {
        Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }
            ?.let { McdataInfo.parse(it.text).requestUri }
    }.getOrNull()

    /** The parts of the INVITE again, to [selected], naming the [alias] called. */
    fun redirected(parts: List<Part>, selected: String, alias: String): List<Part> = parts.map { part ->
        when (part.mediaType) {
            ResourceLists.CONTENT_TYPE -> Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(listOf(selected)).toByteArray())
            McdataInfo.CONTENT_TYPE -> Part(McdataInfo.CONTENT_TYPE,
                McdataInfo.parse(part.text).copy(callToFunctionalAlias = null, calledFunctionalAlias = alias).encode().toByteArray())
            else -> part
        }
    }
}

/**
 * The end-to-end security of ad hoc group data communications (TS 24.282 V19.7.0 §24.1, §24.2.2.1.1, §24.2.2.1.2,
 * §24.2.7.2 with TS 33.180 V19.4.0 §8.4): an ad hoc group has no GMK of its own; its payloads are protected under
 * the GMK of the preconfigured group the controlling function names in <preconfigured-group-id>. Pure functions, as the
 * Linux client's client_rules.hpp (`mcdata_adhoc_*`), so that each rule has its unit test.
 */
object AdhocDataSecurity {
    /** The preconfigured group a received <preconfigured-group-id> names: a SIP URI, white space trimmed; else null. */
    fun keyGroup(received: String?): String? = received?.trim()?.takeIf { it.startsWith("sip:") || it.startsWith("sips:") }

    /**
     * §24.1 and §24.2.2.1.1 with TS 33.180 §8.4: the preconfigured group whose GMK this client protects the payload of
     * an ad hoc group data communication it sends with. [known]: the preconfigured group of the ad hoc group the
     * communication names, as a determination (§24.2.7.2), a 2xx or a communication received on that group gave it
     * (null: none, or a new ad hoc group); [configured]: `mcdata.adhoc_security_groups`. A file over the media plane is
     * protected before its INVITE (the SDP offer describes what is transferred), so the client expects the first
     * configured group for a new ad hoc group and checks the 2xx against it ([agreed]). Null: not end-to-end protected.
     */
    fun expectedKeyGroup(known: String?, configured: List<String>): String? =
        keyGroup(known) ?: configured.firstNotNullOfOrNull(::keyGroup)

    /**
     * §24.2.2.1.1, on the 2xx, step 3 ("if the <preconfigured-group-id> element received [...], shall use the security
     * related information from the group configuration associated with the received preconfigured group identity"):
     * whether what this client prepared agrees with the 2xx: protected under the GMK of the <preconfigured-group-id> it
     * names, or in the clear when it names none. Otherwise the communication ends: what was prepared is not sent (a
     * payload in the clear to a protected ad hoc group, or one its recipients were given no key for).
     */
    fun agreed(expected: String?, answered: String?): Boolean = keyGroup(expected) == keyGroup(answered)

    /**
     * §9.2.2.2.1 3A) a) iv) A) with §24.2.7.2: an ad hoc group standalone SDS of a client that protects its payloads
     * and is configured with preconfigured groups for ad hoc groups, to users or criteria (no ad hoc group yet): the
     * ad hoc group determination comes first, which gives the ad hoc group identity and the preconfigured group to
     * protect the payload with. An SDS to an ad hoc group identity is sent at once.
     */
    fun determinesFirst(protects: Boolean, configured: Boolean, target: AdhocTarget): Boolean =
        protects && configured && target.group == null

    /**
     * §6.6.3.2 with TS 33.180 §8.4: the group whose GMK opens a protected payload received on a group: the
     * <preconfigured-group-id> the request names for an ad hoc group (§24.2.2.1.2 step 6), else the group.
     */
    fun payloadKeyGroup(callingGroup: String?, preconfigured: String?): String? = keyGroup(preconfigured) ?: callingGroup
}

/** What an ad hoc group determination (TS 24.282 §24.2.7.2) answered: the 200 (OK)'s ad hoc group, preconfigured group and criteria. */
data class AdhocDetermination(val status: Int, val group: String? = null, val preconfiguredGroup: String? = null,
                              val criteria: String? = null)

/** The ad hoc group communications a user may start (the server's last word, §24.3.2.1.1 step 7: warning 238). */
internal object AdhocRequest {
    /** The request types of the media plane for an ad hoc target (TS 24.282 §24.2.2.1.1, the server's §24.3.2.1.1). */
    fun mediaRequestType(requestType: String) = if (requestType.endsWith("-fd")) "adhoc-group-fd-session" else "adhoc-group-sds-session"
}

/**
 * TS 24.282 §24.2.7.2: the ad hoc group determination: a SIP MESSAGE with request type "ad-hoc-group-determination",
 * the functional alias in use, and the users in a resource list or the criteria; on the 200 (OK) "shall store" the ad
 * hoc group identity, the preconfigured MCData group ID and the criteria (kept in [McdataService.adhocDetermined];
 * the preconfigured group also for what is sent to the group later, [McdataProtection.adhocLearned]). The request
 * carries the client ID and the MCData ICSI as the Linux client's (mcdata_adhoc_determine).
 */
suspend fun McdataService.determineAdhoc(target: AdhocTarget): AdhocDetermination {
    if (target.group != null) throw SdsError("an ad hoc group determination names users or criteria")
    val alias = mcxClient.aliasesOf(McService.MCDATA).value.let { a -> a.inUse?.takeIf { it in a.active } }
    val info = target.info(McdataInfo(requestType = "ad-hoc-group-determination", clientId = mcxClient.config.clientId, functionalAlias = alias))
    val parts = listOf(Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray())) + target.resourceLists()
    val response = transact(determination(parts))
    if (!response.isSuccess) {
        adhocDetermined.value = AdhocDetermination(response.status)
        val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
        throw SdsError("ad hoc group determination: ${response.status} ${response.reason}$warning", response.status)
    }
    val answer = AdhocTarget.infoOf(response)
    val keyGroup = mcxClient.mcdataProtection?.adhocLearned(answer?.callingGroupId, answer?.preconfiguredGroupId)
        ?: AdhocDataSecurity.keyGroup(answer?.preconfiguredGroupId)
    return AdhocDetermination(response.status, answer?.callingGroupId, keyGroup, answer?.participantCriteria).also {
        adhocDetermined.value = it
        mcxClient.event("mcdata: ad hoc group determination for ${target.label}: ${response.status}, ad hoc group ${it.group}" +
            (it.preconfiguredGroup?.let { g -> ", preconfigured group $g" } ?: ""))
    }
}

/**
 * TS 24.282 §9.2.2.2.1 step 3A: an ad hoc group standalone SDS over the signalling plane: mcdata-info with request type
 * "ad-hoc-group-sds", the client ID and the criteria or the ad hoc group, and the participants in a resource list;
 * the ad hoc group the 2xx names is kept with the sent message.
 *
 * End-to-end security (§24.1, TS 33.180 §8.4): with `protect_payload` and `adhoc_security_groups` an SDS to users or
 * criteria is preceded by the ad hoc group determination (§24.2.7.2) and goes to the determined ad hoc group; the
 * request names the stored preconfigured group (§9.2.2.2.1 3A) a) iv) A), written <preconfigured-group-id>, the element
 * of annex D.1) and its payload is protected under that group's GMK. Such a client sends no ad hoc group payload in
 * the clear: without a preconfigured group for the ad hoc group nothing is sent. Without the configuration the
 * payload goes in the clear (the Linux client's choice), signed when payloads are authenticated.
 */
suspend fun McdataService.sendAdhoc(target: AdhocTarget, text: String, disposition: DispositionRequest? = null,
                                    conversationId: UUID = UUID.randomUUID()): SentSds {
    val data = DataPayload(listOf(Payload.text(text)))
    if (data.size > clientConfig.maxPayloadSizeSdsCplaneBytes) {
        val media = media ?: throw SdsError("payload of ${data.size} octets is above the signalling-plane limit")
        return media.sendStandalone(AdhocTarget.PREFIX + target.spec(), text, false, disposition, conversationId)
    }
    val protection = mcxClient.mcdataProtection
    val secured = protection != null && protection.protectsPayload && protection.adhocSecurityGroups.isNotEmpty()
    if (AdhocDataSecurity.determinesFirst(protection?.protectsPayload == true, protection?.adhocSecurityGroups?.isNotEmpty() == true, target)) {
        val group = determineAdhoc(target).group ?: throw SdsError("ad hoc group determination: no ad hoc group identity in the response")
        return sendAdhoc(AdhocTarget(group = group), text, disposition, conversationId)
    }
    val keyGroup = protection?.adhocSecurityOf(target.group)
    if (secured && keyGroup == null) throw SdsError("no preconfigured group for the end-to-end security of the ad hoc group")
    val signalling = SdsSignalling(System.currentTimeMillis() / 1000, conversationId, UUID.randomUUID(), disposition = disposition)
    val alias = mcxClient.aliasesOf(McService.MCDATA).value.let { a -> a.inUse?.takeIf { it in a.active } }
    val info = target.info(McdataInfo(requestType = "ad-hoc-group-sds", clientId = mcxClient.config.clientId, functionalAlias = alias,
        preconfiguredGroupId = keyGroup))
    val parts = mutableListOf(Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray()))
    parts += target.resourceLists()
    parts += Part(McdataService.SIGNALLING, signalling.encode())
    var payload = data.encode()
    var dppk: Long? = null
    if (protection != null && protection.protectsPayload && keyGroup != null) {
        try {
            val key = protection.adhocGmkFor(keyGroup)
            payload = protection.seal(payload, key)
            dppk = key.csbId
        } catch (e: org.openmcx.client.security.KeyError) { throw SdsError("payload protection: ${e.message}") }
    }
    parts += Part(McdataService.PAYLOAD, protection?.sign(payload) ?: payload)
    val response = transact(message(parts))
    if (!response.isSuccess) {
        val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
        throw SdsError("${response.status} ${response.reason}$warning", response.status)
    }
    val answer = AdhocTarget.infoOf(response)
    val group = answer?.callingGroupId
    if (AdhocDataSecurity.keyGroup(answer?.preconfiguredGroupId) != null) protection?.adhocLearned(group, answer?.preconfiguredGroupId)
    val sent = SentSds(signalling.messageId, conversationId, group ?: AdhocTarget.PREFIX + target.spec(), true, text, disposition,
        response.status, dppkId = dppk, plane = "signalling", keyGroup = keyGroup)
    recordSent(sent)
    mcxClient.event("mcdata: sent ad hoc group SDS ${sent.messageId} to ${target.label}${group?.let { " (ad hoc group $it)" } ?: ""}" +
        "${keyGroup?.let { " under the GMK of $it" } ?: ""}: ${response.status}")
    return sent
}

/** The `adhoc=` spec of a target, as [AdhocTarget.parse] reads it. */
fun AdhocTarget.spec(): String = group?.let { "group=$it" } ?: criteria?.let { "criteria=$it" } ?: participants.joinToString(",")
