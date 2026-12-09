//
// OpenMCX Licence Information : AGPL-3.0-or-later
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
 * ("ID,ID,..."), participant criteria ("criteria=<criteria>"), an ad hoc group already created ("group=<ad hoc group>"),
 * or the ad hoc group of an ad hoc group emergency alert, [alert]: "alert=<ad hoc group>" ("alert": the ongoing one,
 * [McdataService.adhocTarget]).
 */
data class AdhocTarget(val participants: List<String> = emptyList(), val criteria: String? = null, val group: String? = null,
                       val alert: Boolean = false) {
    /** The resource list of the participants, when they are listed (§9.2.2.2.1 step 3A a ii). */
    fun resourceLists(): List<Part> = if (participants.isEmpty()) emptyList()
        else listOf(Part(ResourceLists.CONTENT_TYPE, ResourceLists.encode(participants).toByteArray()))

    /**
     * The mcdata-info of the request: the criteria (§24.2.2.1.1 step 5) or the ad hoc group already created; following an
     * ad hoc group emergency alert (§24.2.2.1.1 5)e)ii), 6)f)ii), §9.2.2.2.1 3A, §24.2.2.2.1 10)) the alert's group with
     * <adhoc-grp-emg-alert-grp-ind> "true".
     */
    fun info(base: McdataInfo) = base.copy(participantCriteria = criteria, requestUri = group, adhocAlertGroup = if (alert) true else null)

    /**
     * Whether a REFER within the pre-established session can name it (§24.2.2.2.1 8), 9), 10): the users, the criteria or
     * the group of an alert); another ad hoc group already created goes on demand (as the Linux client).
     */
    val overSession: Boolean get() = group == null || alert

    val label: String get() = group ?: criteria?.let { "criteria $it" } ?: participants.joinToString(",")

    companion object {
        const val PREFIX = "adhoc="
        const val ALERT = "alert"

        fun parse(spec: String): AdhocTarget = when {
            spec.startsWith("criteria=") -> AdhocTarget(criteria = spec.removePrefix("criteria=").takeIf { it.isNotBlank() })
            spec == ALERT -> AdhocTarget(alert = true)
            spec.startsWith("$ALERT=") -> AdhocTarget(group = spec.removePrefix("$ALERT=").takeIf { it.isNotBlank() }, alert = true)
            spec.startsWith("group=") -> AdhocTarget(group = spec.removePrefix("group=").takeIf { it.isNotBlank() })
            else -> AdhocTarget(spec.split(',').map { it.trim() }.filter { it.isNotEmpty() })
        }.also { if (it.participants.isEmpty() && it.criteria == null && it.group == null && !it.alert)
            throw SdsError("an ad hoc group needs MCData IDs, criteria=<criteria>, group=<ad hoc group> or alert[=<ad hoc group>]") }

        /** The ad hoc target of [target] when it is written `adhoc=...`, else null. */
        fun of(target: String): AdhocTarget? = if (target.startsWith(PREFIX)) parse(target.removePrefix(PREFIX)) else null

        /** TS 24.282 §24.2.2.1.1, on a SIP 2xx response, step 4: the ad hoc group the 2xx names in <mcdata-calling-group-id>. */
        fun groupOf(response: SipResponse): String? = infoOf(response)?.callingGroupId

        /** TS 24.282 §24.2.2.1.1, on a SIP 2xx response, step 3: the <preconfigured-group-id> of a protected ad hoc group. */
        fun preconfiguredOf(response: SipResponse): String? = infoOf(response)?.preconfiguredGroup

        private fun infoOf(response: SipResponse): McdataInfo? = runCatching {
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

/** The ad hoc group communications a user may start (the server's last word, §24.3.2.1.1 step 7: warning 238). */
internal object AdhocRequest {
    /** The request types of the media plane for an ad hoc target (TS 24.282 §24.2.2.1.1, the server's §24.3.2.1.1). */
    fun mediaRequestType(requestType: String) = if (requestType.endsWith("-fd")) "adhoc-group-fd-session" else "adhoc-group-sds-session"
}

/** The outcome of an ad hoc group determination (TS 24.282 §24.2.7.2): the 200 (OK)'s ad hoc group, preconfigured group and criteria. */
data class AdhocDetermination(val status: Int, val group: String?, val preconfiguredGroup: String?, val criteria: String?)

/**
 * TS 24.282 §24.2.7.2: the SIP MESSAGE request for ad hoc group determination: 1) built as §6.2.4.1, 2) mcdata-info with
 * request type "ad-hoc-group-determination" (the client ID, as the Linux client) and the functional alias in use, 3) the
 * users to invite in a resource list (a) or the criteria in <comn-participants-criteria> (b). On the 200 (OK) the ad hoc
 * group identity, the preconfigured group (kept: [McdataProtection.adhocLearned]) and the criteria are stored.
 */
suspend fun McdataService.determineAdhoc(to: AdhocTarget): AdhocDetermination {
    if (to.group != null || to.alert) throw SdsError("an ad hoc group determination names users or criteria")
    val alias = mcxClient.aliasesOf(McService.MCDATA).value.let { a -> a.inUse?.takeIf { it in a.active } }
    val info = McdataInfo(requestType = "ad-hoc-group-determination", clientId = mcxClient.config.clientId, functionalAlias = alias,
        participantCriteria = to.criteria)
    val parts = mutableListOf(Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray()))
    parts += to.resourceLists()
    val response = mcxClient.ua.send(determinationMessage(parts))
    if (!response.isSuccess) {
        val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
        mcxClient.event("mcdata: ad hoc group determination for ${to.label}: ${response.status}$warning")
        throw SdsError("ad hoc group determination: ${response.status} ${response.reason}$warning", response.status)
    }
    val answer = runCatching {
        Multipart.parse(response.contentType, response.body).firstOrNull { it.mediaType == McdataInfo.CONTENT_TYPE }?.let { McdataInfo.parse(it.text) }
    }.getOrNull()
    val group = answer?.callingGroupId
    mcxClient.mcdataProtection?.adhocLearned(group, answer?.preconfiguredGroup)
    return AdhocDetermination(response.status, group, answer?.preconfiguredGroup, answer?.participantCriteria).also {
        lastDetermination = it
        mcxClient.event("mcdata: ad hoc group determined for ${to.label}: $group${it.preconfiguredGroup?.let { p -> " (preconfigured group $p)" } ?: ""}")
    }
}

/**
 * TS 24.282 §9.2.2.2.1 step 3A: an ad hoc group standalone SDS over the signalling plane: mcdata-info with request type
 * "ad-hoc-group-sds", the client ID and the criteria or the ad hoc group, and the participants in a resource list;
 * the ad hoc group the 2xx names is kept with the sent message, signed when payloads are authenticated. Step 3A does not
 * have the service configuration's <allow-adhoc-group-data-comn-support> checked, as §24.2.2.1.1 has for an ad hoc group
 * session: over the signalling plane the server decides.
 *
 * End-to-end security (§24.1, TS 33.180 §8.4, [McdataAdhocSecurity]): a client that protects its payloads and is
 * configured with preconfigured groups for ad hoc groups determines the ad hoc group first (§24.2.7.2) when the SDS names
 * users or criteria, and sends it to the ad hoc group then; 3A) a) iv) A): the <preconfigured-group-id> stored for the
 * ad hoc group goes with it, and its payload is protected under that group's GMK. Such a client sends no ad hoc group
 * payload in the clear; without the configuration (and nothing learned of the group) it goes in the clear, as before.
 */
suspend fun McdataService.sendAdhoc(to: AdhocTarget, text: String, disposition: DispositionRequest? = null,
                                    conversationId: UUID = UUID.randomUUID(), inReplyTo: UUID? = null,
                                    payloadType: Int = PayloadType.TEXT, applicationId: Int? = null,
                                    extendedApplicationId: ExtendedApplicationId? = null): SentSds {
    var target = adhocTarget(to)
    val data = DataPayload(listOf(Payload(payloadType, text.toByteArray(Charsets.UTF_8))))
    // §9.2.1.1 2)b): above the service configuration's <max-payload-size-sds-cplane-bytes> (the provisioning's until it is
    // read), over the media plane.
    if (data.size > (mcxClient.mcdataTxLimits?.maxPayloadSizeSdsCplane ?: clientConfig.maxPayloadSizeSdsCplaneBytes.toLong())) {
        val media = media ?: throw SdsError("payload of ${data.size} octets is above the signalling-plane limit")
        return media.sendStandalone(AdhocTarget.PREFIX + target.spec(), text, false, disposition, conversationId, inReplyTo,
            payloadType = payloadType, applicationId = applicationId, extendedApplicationId = extendedApplicationId)
    }
    val signalling = SdsSignalling(System.currentTimeMillis() / 1000, conversationId, UUID.randomUUID(), inReplyTo, applicationId,
        disposition, extendedApplicationId)
    val protection = mcxClient.mcdataProtection
    val protects = protection?.protectsPayload == true
    if (McdataAdhocSecurity.determinesFirst(protects, protection?.adhocSecurityGroups.orEmpty().isNotEmpty(), target)) {
        val determined = determineAdhoc(target)
        target = AdhocTarget(group = determined.group ?: throw SdsError("ad hoc group determination: no ad hoc group identity in the response"))
    }
    // 3A) a) iv) A): "if a stored preconfigured MCData group ID is available according to clause 24.2.7.2".
    val keyGroup = protection?.adhocKnownGroup(target.group)
    if (protects && keyGroup == null && protection?.adhocSecurityGroups.orEmpty().isNotEmpty())
        throw SdsError("no preconfigured group for the end-to-end security of the ad hoc group")
    val alias = mcxClient.aliasesOf(McService.MCDATA).value.let { a -> a.inUse?.takeIf { it in a.active } }
    val info = target.info(McdataInfo(requestType = "ad-hoc-group-sds", clientId = mcxClient.config.clientId, functionalAlias = alias,
        preconfiguredGroup = keyGroup))
    val parts = mutableListOf(Part(McdataInfo.CONTENT_TYPE, info.encode().toByteArray()))
    parts += target.resourceLists()
    parts += Part(McdataService.SIGNALLING, signalling.encode())
    var payload = data.encode()
    // TS 24.282 §6.6.3.2 with §24.1: the payload under the GMK of the ad hoc group's preconfigured group.
    var dppk: Long? = null
    if (protects && keyGroup != null) {
        val key = try { protection!!.adhocGmk(keyGroup) } catch (e: org.openmcx.client.security.KeyError) { throw SdsError("payload protection: ${e.message}") }
        payload = protection.seal(payload, key); dppk = key.csbId
    }
    parts += Part(McdataService.PAYLOAD, protection?.sign(payload) ?: payload)
    val response = mcxClient.ua.send(message(parts))
    if (!response.isSuccess) {
        val warning = response.headers["Warning"]?.let { " ($it)" } ?: ""
        throw SdsError("${response.status} ${response.reason}$warning", response.status)
    }
    val group = AdhocTarget.groupOf(response)
    // The 2xx names the preconfigured group of a protected ad hoc group (the server's answer to §9.2.2.2.1 3A)).
    AdhocTarget.preconfiguredOf(response)?.let { protection?.adhocLearned(group, it) }
    val sent = SentSds(signalling.messageId, conversationId, group ?: AdhocTarget.PREFIX + target.spec(), true, text, disposition,
        response.status, plane = "signalling", inReplyTo = inReplyTo, dppkId = dppk, keyGroup = keyGroup)
    recordSent(sent)
    mcxClient.event("mcdata: sent ad hoc group SDS ${sent.messageId} to ${target.label}${group?.let { " (ad hoc group $it)" } ?: ""}: ${response.status}")
    return sent
}

/** The `adhoc=` spec of a target, as [AdhocTarget.parse] reads it. */
fun AdhocTarget.spec(): String = if (alert) group?.let { "${AdhocTarget.ALERT}=$it" } ?: AdhocTarget.ALERT else group?.let { "group=$it" } ?: criteria?.let { "criteria=$it" } ?: participants.joinToString(",")

/**
 * TS 24.282 §24.2.2.1.1 NOTE 1: [target], with the ad hoc group of the ongoing ad hoc group emergency alert where it names
 * none; an [SdsError] when no such alert is known.
 */
fun McdataService.adhocTarget(target: AdhocTarget): AdhocTarget = if (!target.alert || target.group != null) target
    else target.copy(group = adhocAlertGroup() ?: throw SdsError("no ad hoc group emergency alert is ongoing"))

/** The same for a target as it is written ([AdhocTarget.PREFIX]); any other target as it is. */
internal fun McdataService.adhocTarget(target: String): String =
    AdhocTarget.of(target)?.let { AdhocTarget.PREFIX + adhocTarget(it).spec() } ?: target
