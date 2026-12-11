//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import org.openmcx.client.client.ClientConfig
import org.openmcx.client.security.GroupKeys
import org.openmcx.client.security.KeyClient
import org.openmcx.client.security.KeyMessage
import org.openmcx.client.security.KeyProperties
import org.openmcx.client.security.KmsDocuments
import org.openmcx.client.security.Mikey
import org.openmcx.client.security.WireProfile
import java.util.Base64
import kotlin.random.Random

/** Two users keyed by the OpenMCS KMS (the keytool vectors), with real MIKEY-SAKKE, for tests of protected communications. */
internal class ProtectionFixture(private val adhocGroups: List<String> = emptyList()) {
    private val v = Json.parseToJsonElement(javaClass.getResource("/keytool-vectors.json")!!.readText()).jsonObject
    private fun s(k: String) = v[k]!!.jsonPrimitive.content
    private val now = v["ntp"]!!.jsonPrimitive.long
    private val profile = v["profile"]!!.jsonObject.let {
        WireProfile(it["message_type"]!!.jsonPrimitive.int, it["algorithm"]!!.jsonPrimitive.int,
            it["key_parameters_iei"]!!.jsonPrimitive.int, it["encrypted_payload_iei"]!!.jsonPrimitive.int)
    }
    private val kms = KmsDocuments.parseInit(s("init_xml"), s("init_user"), s("kms_uri"), s("init_request"), now)
    val kmsUri get() = kms.kmsUri
    val aliceId = "sip:alice.mcvideo@mcx.test"
    val bobId = "sip:bob.mcvideo@mcx.test"
    private val gmks = GroupKeys()

    val alice = client("alice", aliceId)
    val bob = client("bob", bobId)

    private fun client(name: String, user: String): McdataProtection {
        val own = KmsDocuments.parseKeyProv(s("${name}_keyprov_xml"), kms, user, s("${name}_keyprov_request"), now)
        val keys = object : PayloadKeys {
            override suspend fun makePck(recipient: String): Pair<KeyMessage, String> {
                val key = Mikey.newKey(1, now)
                return key to Base64.getEncoder().encodeToString(Mikey.create(kms, own, recipient, key))
            }
            override val ownKmsUri get() = kms.kmsUri
            override fun knowsKms(uri: String) = uri == kms.kmsUri
            override suspend fun makePckAt(recipient: String, recipientKms: String, mislabelled: String?) = makePck(recipient)
            override suspend fun acceptPck(expected: String, encoded: String) = Mikey.open(kms, own, expected, KeyClient.decode(encoded), now, profile)
            override suspend fun authenticate(original: ByteArray) = throw UnsupportedOperationException()
            override suspend fun openAuthenticated(sender: String, message: ByteArray) = throw UnsupportedOperationException()
        }
        return McdataProtection(ClientConfig.Mcdata(user, "sip:mcdata@mcx.test", emptyList(), 1000, 10, protectPayload = true, adhocSecurityGroups = adhocGroups),
            profile, { keys }, { gmks })
    }

    /** A GMK of [group], held by both users. */
    fun addGmk(group: String) {
        val unix = System.currentTimeMillis() / 1000
        gmks.add(group, KeyMessage(Random.nextBytes(16), Random.nextBytes(16), 0x0123456L, unix + Mikey.NTP_EPOCH,
            KeyProperties(0, 1, unix - 60, unix + 3600, "", listOf(group))))
    }
}
