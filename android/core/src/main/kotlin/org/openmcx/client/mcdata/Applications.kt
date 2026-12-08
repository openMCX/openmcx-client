//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.mcdata


/** The application an Application ID and an Extended application ID name, for the log; null: the user (neither). */
internal fun applicationName(applicationId: Int?, extendedApplicationId: ExtendedApplicationId?): String? =
    listOfNotNull(applicationId?.let { "application $it" }, extendedApplicationId?.let { "application ${it.data}" })
        .joinToString(", ").ifEmpty { null }
