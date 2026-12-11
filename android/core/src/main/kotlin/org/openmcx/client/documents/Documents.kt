//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.documents

import org.openmcx.client.body.Xml
import org.openmcx.client.body.children
import org.openmcx.client.body.descendants
import org.openmcx.client.body.text
import org.openmcx.client.http.HttpClient
import org.w3c.dom.Element
import org.openmcx.client.security.KeyClient
import kotlinx.serialization.json.*
import org.openmcx.client.mcdata.GroupFdPolicy
import org.openmcx.client.location.GroupAreas
import org.openmcx.client.location.ProfileRules

class DocumentError(message: String) : Exception(message)

/**
 * The MCPTT user profile document of TS 24.484 V19.4.0 clause 8.3 (namespace of 8.3.2.4), as the
 * OpenMCS CMS serves it. What the schema cannot express (client ID, …) is in the CMS's extension
 * namespace ([EXTENSION_NS]), which 8.3.2.1 item 12 permits.
 */
data class UserProfile(
    val mcpttId: String?,
    val clientId: String?,
    val groups: List<String>,
    /** Granted rights, by their TS 24.484 element names (`allow-private-call`, …). */
    val actions: Set<String>,
    val privateCallTargets: List<String>,
    /**
     * The functional aliases the user is authorised to activate (§8.3.2.1 item 10 g ii): the <uri-entry> of each
     * <entry> of <FunctionalAliasList> in the <anyExt> of <OnNetwork>.
     */
    val functionalAliases: List<String> = emptyList(),
    /**
     * §8.3.2.1 item 10 g i): the <uri-entry> of each <entry> of <RemoteGroupSelectionURIList> in the <anyExt> of
     * <OnNetwork>, the users whose selected group this user may change (TS 24.379 §10.1.4.2.1 step 1).
     */
    val remoteSelectionTargets: List<String> = emptyList(),
    /** §8.3.2.1 item 8 e) v): the <Priority> of <MCPTT-group-call> in <Common>, the user's group call priority. */
    val groupCallPriority: Int? = null,
    /**
     * §8.3.2.1 item 8 e) iv): <EmergencyAlert> of <MCPTT-group-call>: its <entry>'s "entry-info" ("DedicatedGroup",
     * "UseCurrentlySelectedGroup") and <uri-entry>, the group of an emergency alert (TS 24.379 §12.1.1.1 4) a)).
     */
    val emergencyAlertEntry: Pair<String, String?>? = null,
    /**
     * TS 24.484 §8.3.2.1 item 10 with TS 24.379 §9A.2.1.4, §9.2.1.7.2 and §9.2.1.2: the location criteria of the
     * functional aliases, the affiliation rules of the <MCPTTGroupInfo> entries and the manual de-affiliation locks
     * (none when the profile cannot be read for them: [locationRulesError]).
     */
    val locationRules: ProfileRules = ProfileRules(),
    val locationRulesError: String? = null,
    /**
     * TS 24.484 §8.3.2.3: the <entry> of <MCPTTGroupInitiation> of <EmergencyCall> of <MCPTT-group-call>, of the
     * <ImminentPerilCall> of <MCPTT-group-call>, and of <MCPTTPrivateRecipient> of <EmergencyCall> of <PrivateCall>
     * (TS 24.379 §6.2.8.1.8, §6.2.8.3.1.1); null when the profile has none.
     */
    val emergencyGroupEntry: ProfileEntry? = null,
    val imminentGroupEntry: ProfileEntry? = null,
    val emergencyPrivateEntry: ProfileEntry? = null,
    /**
     * The MCPTT rights alone: the elements of the MCPTT user profile namespace (and the OpenMCS extension), without the
     * MCData user profile's elements of the same name (TS 24.282 <allow-emergency-group-call>, <allow-imminent-peril-call>,
     * <allow-cancel-imminent-peril>, …) that a profile carrying both services also has. Null: [actions].
     */
    val mcpttActions: Set<String>? = null,
) {
    fun allows(action: String) = action in actions
    /** An MCPTT right (TS 24.484 §8.3.2.1), not granted by the MCData element of the same name. */
    fun allowsMcptt(action: String) = action in (mcpttActions ?: actions)

    companion object {
        const val NS = "urn:3gpp:mcptt:user-profile:1.0"
        const val MCDATA_NS = "urn:3gpp:ns:mcdata:user-profile:1.0"
        const val EXTENSION_NS = "urn:openmcx:ns:userProfile:1.0"
        const val COMMON_POLICY_NS = "urn:ietf:params:xml:ns:common-policy"

        private fun Element.kids(name: String, ns: String = NS) = children(name).filter { it.namespaceURI == ns }
        private fun Element.kid(name: String, ns: String = NS) = kids(name, ns).firstOrNull()
        private fun Element.uriEntry() = kid("uri-entry")?.text()?.trim()?.takeIf { it.isNotEmpty() }

        fun parse(text: String): UserProfile {
            val root = Xml.parse(text)
            if (root.localName != "mcptt-user-profile" || root.namespaceURI != NS) throw DocumentError("not a TS 24.484 user profile")
            val common = root.kids("Common")
            val extension = root.kid("profile-extension", EXTENSION_NS)
            return UserProfile(
                mcpttId = common.firstNotNullOfOrNull { it.kid("MCPTTUserID")?.uriEntry() }
                    ?: root.getAttribute("XUI-URI").takeIf { it.isNotEmpty() },
                clientId = extension?.kid("client-id", EXTENSION_NS)?.text()?.trim(),
                // <OnNetwork>/<MCPTTGroupInfo>/<entry>/<uri-entry>
                groups = root.kids("OnNetwork").flatMap { it.kids("MCPTTGroupInfo") }.flatMap { it.kids("entry") }.mapNotNull { it.uriEntry() },
                actions = rights(root),
                mcpttActions = rights(root, setOf(NS, EXTENSION_NS)),
                // <Common>/<PrivateCall>/<PrivateCallList>/<PrivateCallURI>/<uri-entry>
                privateCallTargets = common.flatMap { it.kids("PrivateCall") }.flatMap { it.kids("PrivateCallList") }
                    .flatMap { it.kids("PrivateCallURI") }.mapNotNull { it.uriEntry() },
                functionalAliases = root.kids("OnNetwork").flatMap { it.kids("anyExt") }.flatMap { it.kids("FunctionalAliasList") }
                    .flatMap { it.kids("entry") }.mapNotNull { it.uriEntry() },
                remoteSelectionTargets = root.kids("OnNetwork").flatMap { it.kids("anyExt") }.flatMap { it.kids("RemoteGroupSelectionURIList") }
                    .flatMap { it.kids("entry") }.mapNotNull { it.uriEntry() }.distinct(),
                groupCallPriority = common.flatMap { it.kids("MCPTT-group-call") }.firstNotNullOfOrNull { it.kid("Priority") }
                    ?.text()?.trim()?.toIntOrNull(),
                emergencyAlertEntry = common.flatMap { it.kids("MCPTT-group-call") }.flatMap { it.kids("EmergencyAlert") }
                    .flatMap { it.kids("entry") }.firstOrNull()?.let { it.getAttribute("entry-info").trim() to it.uriEntry() },
                emergencyGroupEntry = entryAt(common, "MCPTT-group-call", "EmergencyCall", "MCPTTGroupInitiation"),
                imminentGroupEntry = entryAt(common, "MCPTT-group-call", "ImminentPerilCall", "MCPTTGroupInitiation"),
                emergencyPrivateEntry = entryAt(common, "PrivateCall", "EmergencyCall", "MCPTTPrivateRecipient"),
            ).let { profile ->
                runCatching { ProfileRules.parse(text) }
                    .fold({ profile.copy(locationRules = it) }, { profile.copy(locationRulesError = it.message) })
            }
        }

        /** The first <entry> of the element at [path] under [from] (EntryType: "entry-info" and <uri-entry>). */
        private fun entryAt(from: List<Element>, vararg path: String): ProfileEntry? {
            var level = from
            for (name in path) level = level.flatMap { it.kids(name) }
            return level.flatMap { it.kids("entry") }.firstOrNull()
                ?.let { ProfileEntry(it.getAttribute("entry-info").trim(), listOfNotNull(it.uriEntry())) }
        }

        /**
         * 8.3.2.1 item 11: each right is a boolean element of the `<cp:ruleset>` actions, directly or in
         * their `<anyExt>`; the MCData rights are elements of the MCData user profile (10.3.2.3). A right
         * is granted when its element is true.
         */
        private fun rights(root: Element, namespaces: Set<String> = setOf(NS, MCDATA_NS, EXTENSION_NS)): Set<String> {
            val out = mutableSetOf<String>()
            fun collect(list: Element) {
                for (e in list.children()) {
                    if (e.localName == "anyExt" && e.namespaceURI == NS) { collect(e); continue }
                    if (e.namespaceURI !in namespaces) continue
                    if (e.text().trim() in setOf("true", "1")) out += e.localName
                }
            }
            root.kids("ruleset", COMMON_POLICY_NS).flatMap { it.kids("rule", COMMON_POLICY_NS) }
                .flatMap { it.kids("actions", COMMON_POLICY_NS) }.forEach(::collect)
            return out
        }
    }
}

/** An <entry> of the user profile (TS 24.484 §8.3.2.3 EntryType): its "entry-info" and <uri-entry> values. */
data class ProfileEntry(val entryInfo: String, val uris: List<String> = emptyList())

/**
 * A group document (TS 24.481 §7.2), the parts this client uses. Phase 2: [type] "chat" for a chat group
 * (<on-network-invite-members> "false", §7.2.4.2, or the OpenMCS configuration extension's type, which also has
 * "group-broadcast" and "user-broadcast"), else "prearranged"; [preconfiguredUseOnly]; the members' <user-priority>
 * (§7.2.2); [temporaryConstituents] of a temporary group's <on-network-temporary> and the temporary groups
 * [regroupedInto] of a constituent's <on-network-regrouped> (§7.2.4.2, §6.3.14).
 */
data class GroupDocument(val uri: String, val members: List<String>, val services: Set<String>, val protectMedia: Boolean,
                         val fd: GroupFdPolicy? = null,
                         /** TS 24.481 §7.2.4.2, §7.2.8: the group's permitted and mandatory geographic areas (TS 24.379 §9.2.1.7.3). */
                         val areas: GroupAreas = GroupAreas(), val type: String = "prearranged", val preconfiguredUseOnly: Boolean = false,
                         val userPriorities: Map<String, Int> = emptyMap(), val temporaryConstituents: List<String> = emptyList(),
                         val regroupedInto: List<String> = emptyList()) {
    val chat get() = type == "chat"
    val mcptt get() = services.any { it.endsWith("icsi.mcptt") }
    val mcdata get() = services.any { it.endsWith("icsi.mcdata") }

    companion object {
        fun parse(text: String): GroupDocument {
            val root = Xml.parse(text)
            val service = root.descendants("list-service").firstOrNull() ?: throw DocumentError("no list-service")
            val configuration = service.descendants("configuration")
                .firstOrNull { it.namespaceURI == "urn:openmcx:ns:groupConfiguration:1.0" }
                ?.let { runCatching { Json.parseToJsonElement(it.text()).jsonObject }.getOrNull() }
            val extension = configuration?.get("mcdata") as? JsonObject
            val invite = service.descendants("on-network-invite-members").firstOrNull()?.text()
            val type = (configuration?.get("type") as? JsonPrimitive)?.contentOrNull?.takeIf { it.isNotEmpty() }
                ?: if (invite == "false") "chat" else "prearranged"
            val fd = extension?.let {
                GroupFdPolicy(it["allow_fd"]?.jsonPrimitive?.booleanOrNull ?: false,
                    it["fd_supported"]?.jsonPrimitive?.booleanOrNull ?: false,
                    it["max_fd_bytes"]?.let { n -> n.jsonPrimitive.longOrNull ?: throw DocumentError("invalid group FD limit") })
            }
            return GroupDocument(
                uri = service.getAttribute("uri"),
                members = service.descendants("entry").map { it.getAttribute("uri") },
                services = service.descendants("service").map { it.getAttribute("enabler") }.toSet(),
                protectMedia = service.descendants("protect-media").firstOrNull()?.text() == "true",
                fd = fd,
                type = type,
                preconfiguredUseOnly = service.descendants("preconfigured-group-use-only").firstOrNull()?.text() == "true",
                userPriorities = service.descendants("entry").mapNotNull { e ->
                    e.descendants("user-priority").firstOrNull()?.text()?.toIntOrNull()?.let { e.getAttribute("uri") to it }
                }.toMap(),
                temporaryConstituents = service.descendants("on-network-temporary")
                    .flatMap { it.descendants("constituent-MCPTT-group-ID") }.map { it.text() },
                regroupedInto = service.descendants("on-network-regrouped").map { it.getAttribute("temporary-MCPTT-group-ID") }
                    .filter { it.isNotEmpty() },
                areas = runCatching { GroupAreas.parse(text) }.getOrDefault(GroupAreas()),
            )
        }
    }
}

/**
 * The service configuration documents (TS 24.484 §8.4, §9.4, §10.4) as the clients read them: the Resource-Priority
 * values by level (`emergency`, `imminent`, `normal`), each `<namespace>.<priority>` of RFC 8101 (mcpttp or mcpttq,
 * 0 to 15). MCData's are in the `<anyExt>` of `<on-network>` (§10.4.2.1 item 4).
 */
object ServiceConfig {
    /**
     * TS 24.379 §17.2.2.1.1 p1, §17.2.2.2.1 p1 (TS 24.484 §8.4.2.1): <on-network>/<anyExt>/<adhoc-group-call>/
     * <allow-adhoc-group-call-support> "true" in the service configuration [text]: ad hoc group calls are allowed.
     */
    fun adhocSupport(text: String): Boolean = runCatching {
        Xml.parse(text).descendants("adhoc-group-call").any { call ->
            call.descendants("allow-adhoc-group-call-support").any { it.text().let { v -> v == "true" || v == "1" } }
        }
    }.getOrDefault(false)

    /**
     * TS 24.282 §24.2.2.1.1 p1 (TS 24.484 §10.4.2.1): <on-network>/<anyExt>/<adhoc-group-data-comn>/
     * <allow-adhoc-group-data-comn-support> "true" in the MCData service configuration [text]; absent: not supported.
     */
    fun mcdataAdhocSupport(text: String): Boolean = Xml.parse(text).descendants("adhoc-group-data-comn").any { comn ->
        comn.descendants("allow-adhoc-group-data-comn-support").any { it.text().trim() in setOf("true", "1") }
    }

    private val levels = mapOf("emergency" to "emergency-resource-priority",
        "imminent" to "imminent-peril-resource-priority", "normal" to "normal-resource-priority")

    /**
     * TS 24.484 §8.4.2.1: `<floor-control-queue>` in `<on-network>` of the MCPTT service configuration: the floor control
     * server queues floor requests, so the client offers `mc_queueing` (TS 24.380 §14.2.2).
     */
    fun floorQueue(text: String): Boolean {
        val root = Xml.parse(text)
        if (root.localName != "service-configuration-info" || root.namespaceURI?.endsWith("ServiceConfig:1.0") != true)
            throw DocumentError("not a service configuration document")
        return root.descendants("floor-control-queue").any()
    }

    /**
     * TS 24.379 §6.6.2.3.1 and §6.6.3.3.1 (TS 24.281 the same, TS 24.282 §6.5.2.3.1 and §6.5.3.3.1): the
     * `<confidentiality-protection>` and `<integrity-protection>` of `<signalling-protection>` in `<on-network>`;
     * protection is enabled when the element is "true" or absent (TS 24.484 §8.4.2.7 NOTE 4, default "true"). Returns
     * (confidentiality, integrity).
     */
    fun signallingProtection(text: String): Pair<Boolean, Boolean> {
        val root = Xml.parse(text)
        if (root.localName != "service-configuration-info" || root.namespaceURI?.endsWith("ServiceConfig:1.0") != true)
            throw DocumentError("not a service configuration document")
        val signalling = root.descendants("on-network").firstOrNull()?.descendants("signalling-protection")?.firstOrNull()
        fun enabled(name: String): Boolean {
            val value = signalling?.descendants(name)?.firstOrNull()?.text()?.trim() ?: return true
            return when (value) {
                "true", "1" -> true
                "false", "0" -> false
                else -> throw DocumentError("<$name> is not a boolean: $value")
            }
        }
        return enabled("confidentiality-protection") to enabled("integrity-protection")
    }

    fun resourcePriorities(text: String): Map<String, String> {
        val root = Xml.parse(text)
        if (root.localName != "service-configuration-info" || root.namespaceURI?.endsWith("ServiceConfig:1.0") != true)
            throw DocumentError("not a service configuration document")
        return levels.mapValues { (_, element) ->
            val value = root.descendants(element).firstOrNull() ?: throw DocumentError("no <$element>")
            val space = value.descendants("resource-priority-namespace").firstOrNull()?.text()?.trim()
            val level = value.descendants("resource-priority-priority").firstOrNull()?.text()?.trim()
            if ((space != "mcpttp" && space != "mcpttq") || level == null || !Regex("0|[1-9]|1[0-5]").matches(level))
                throw DocumentError("<$element> is not an RFC 8101 value: $space.$level")
            "$space.$level"
        }
    }
}

/**
 * XCAP retrieval (RFC 4825 §7.3) of the profile and group documents, with the access token (TS 24.481 §6.3.3).
 * [cms] and [gms] are the `<CMS-XCAP-root-URI>` and `<GMS-XCAP-root-URI>` (TS 24.484 §7.2.2.7 items 7 and 8), used as
 * given.
 */
class DocumentClient(private val http: HttpClient, private val cms: String, private val gms: String) {
    private val etags = mutableMapOf<String, Pair<String, String>>() // url -> (etag, body)

    private fun enc(s: String) = KeyClient.xcapSegment(s)

    private suspend fun fetch(url: String, token: String): String {
        val headers = mutableMapOf("Authorization" to "Bearer $token")
        etags[url]?.let { headers["If-None-Match"] = it.first }
        val r = http.get(url, headers)
        return when (r.status) {
            200 -> r.text.also { body -> r.header("ETag")?.let { etags[url] = it to body } }
            304 -> etags[url]!!.second
            else -> throw DocumentError("GET $url: HTTP ${r.status}")
        }
    }

    /** TS 24.484 §8.3.1A: the user's MCPTT user profile document, mcptt-user-profile-<index>.xml. */
    suspend fun userProfile(mcpttId: String, index: Int, token: String): UserProfile =
        UserProfile.parse(fetch("$cms/org.3gpp.mcptt.user-profile/users/${enc(mcpttId)}/mcptt-user-profile-$index.xml", token))

    /** A CMS document by its path under the XCAP root (the MCVideo user profile, TS 24.484 §9.3.1A). */
    suspend fun cmsDocument(path: String, token: String): String = fetch("$cms/$path", token)
    /**
     * TS 24.484 §10.3.1A and §9.3.1A: the user's MCData or MCVideo user profile document ([service] `mcdata` or
     * `mcvideo`), <service>-user-profile-<index>.xml, as text.
     */
    suspend fun serviceProfile(service: String, userId: String, index: Int, token: String): String =
        fetch("$cms/org.3gpp.$service.user-profile/users/${enc(userId)}/$service-user-profile-$index.xml", token)

    /** TS 24.484 §8.4.2.8 (§9.4.2.8, §10.4.2.8): the service configuration document of `mcptt`, `mcvideo` or `mcdata`. */
    suspend fun serviceConfiguration(service: String, token: String): String =
        fetch("$cms/org.3gpp.$service.service-config/global/service-config.xml", token)

    suspend fun serviceResourcePriorities(service: String, token: String): Map<String, String> =
        ServiceConfig.resourcePriorities(serviceConfiguration(service, token))

    /** TS 24.484 §8.2.1: the MCPTT UE configuration document of the user [mcpttId] on the UE [ueId] (read as text). */
    suspend fun ueConfiguration(mcpttId: String, ueId: String, token: String): String =
        fetch("$cms/org.3gpp.mcptt.ue-config/users/${enc(mcpttId)}/${enc(ueId)}", token)

    suspend fun group(groupId: String, token: String): GroupDocument = GroupDocument.parse(groupText(groupId, token))

    /** The group document of [groupId] as text (TS 24.481 §6.3.3; read for the MCData enhanced status, TS 24.282 §14.2.1). */
    suspend fun groupText(groupId: String, token: String): String =
        fetch("$gms/org.openmobilealliance.groups/global/byGroupID/${enc(groupId)}", token)

    /**
     * A group management request of TS 24.481 §6.3 (temporary group formation §6.3.14.2, tear down §6.3.15.2) to the
     * user's own tree of the GMS, `org.openmobilealliance.groups/users/<XUI>/<document>`, with the access token.
     */
    suspend fun gmsUserRequest(method: String, user: String, document: String, token: String, contentType: String? = null,
                               body: ByteArray? = null) = http.request(method,
        "$gms/org.openmobilealliance.groups/users/${enc(user)}/${enc(document)}",
        mapOf("Authorization" to "Bearer $token") + (contentType?.let { mapOf("Content-Type" to it) } ?: emptyMap()), body)
}
