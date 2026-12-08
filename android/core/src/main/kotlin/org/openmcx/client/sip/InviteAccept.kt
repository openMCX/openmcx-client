//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.sip

/**
 * TS 24.229 clause 5.1.3.1: "Upon generating an initial INVITE request, the UE shall include the Accept header field
 * with "application/sdp", the MIME type associated with the 3GPP IM CN subsystem XML body (see subclause 7.6.1) and any
 * other MIME type the UE is willing and capable to accept": here the multipart bodies of the MC services' answers and
 * the service's own info body. The pre-established session INVITE keeps its own Accept (McpttPreSession).
 */
object InviteAccept {
    const val IMS_XML = "application/3gpp-ims+xml"

    /** The Accept header field value of an initial INVITE of the service whose info body is [infoType]. */
    fun of(infoType: String) = "application/sdp, $IMS_XML, multipart/mixed, $infoType"
}
