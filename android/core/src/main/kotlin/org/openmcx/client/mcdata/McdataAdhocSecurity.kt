//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

/**
 * End-to-end security of MCData ad hoc group communications (TS 24.282 V19.7.0 §24.1, §24.2.2.1.1, §24.2.2.1.2,
 * §24.2.7.2 and §9.2.2.2.1 3A), TS 33.180 V19.4.0 §5.7 and §8.4): an ad hoc group has no GMK of its own; its payloads are
 * protected under the GMK of the preconfigured group the MCData server names in <preconfigured-group-id>. Pure rules, so
 * that each has its unit test (a port of the Linux client's client_rules mcdata_adhoc_*); [McdataProtection] keeps the
 * groups learned and the services do the keying.
 */
object McdataAdhocSecurity {
    /** A <preconfigured-group-id> as a group: trimmed, and only a SIP URI (anything else names no group). */
    fun group(value: String?): String? = value?.trim()?.takeIf { it.startsWith("sip:") || it.startsWith("sips:") }

    /**
     * §24.1 and §24.2.2.1.1 with TS 33.180 §8.4: the preconfigured group whose GMK protects what this client sends to an
     * ad hoc group: [known], the one the ad hoc group was given (a determination, a 2xx, a communication received on it),
     * else the first of [configured] (`mcdata.adhoc_security_groups`): a standalone SDS and a file over the media plane
     * are protected before their INVITE, so a new ad hoc group is expected to get that one, which the 2xx must name
     * ([agreed]). Null: the communication is not end-to-end protected.
     */
    fun keyGroup(known: String?, configured: List<String>): String? = group(known) ?: configured.firstNotNullOfOrNull(::group)

    /**
     * §24.2.2.1.1, on the 2xx, step 3 ("if the <preconfigured-group-id> element received [...], shall use the security
     * related information from the group configuration associated with the received preconfigured group identity"): the
     * payload prepared agrees with the 2xx: under the GMK of the group it names, or in the clear when it names none.
     * Otherwise nothing is sent: a clear payload to a protected ad hoc group, or one its recipients have no key for.
     */
    fun agreed(expected: String?, answered: String?): Boolean = group(expected) == group(answered)

    /**
     * §9.2.2.2.1 3A) a) iv) A) with §24.2.7.2: an ad hoc group standalone SDS of a client that protects its payloads and
     * is configured with preconfigured groups for ad hoc groups, to users or criteria (no ad hoc group yet), is preceded
     * by the ad hoc group determination, which gives the ad hoc group identity and its preconfigured group. An SDS to an
     * ad hoc group already known (or an alert's) goes at once.
     */
    fun determinesFirst(protects: Boolean, configured: Boolean, target: AdhocTarget): Boolean =
        protects && configured && target.group == null && !target.alert

    /**
     * TS 24.282 §6.6.3.2 with TS 33.180 §8.4 and §24.2.2.1.2 step 6: the group whose GMK opens a protected payload received
     * on [callingGroup]: the <preconfigured-group-id> named for an ad hoc group, else the group itself.
     */
    fun payloadKeyGroup(callingGroup: String?, preconfigured: String?): String? = group(preconfigured) ?: callingGroup

    /**
     * §24.1 at the recipient (§24.2.2.1.2 step 6): a payload in the clear on an ad hoc group whose communications name a
     * preconfigured group is not rendered, as one that cannot be opened.
     */
    fun clearRefused(protects: Boolean, keyGroup: String?, payloadProtected: Boolean): Boolean =
        protects && group(keyGroup) != null && !payloadProtected

    /** The bound of the ad hoc groups whose preconfigured group is kept (the Linux client's). */
    const val MAX_KNOWN = 64
}
