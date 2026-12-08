//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.schema

import org.w3c.dom.ls.LSInput
import org.xml.sax.ErrorHandler
import org.xml.sax.SAXParseException
import java.io.File
import java.io.StringReader
import javax.xml.XMLConstants
import javax.xml.transform.stream.StreamSource
import javax.xml.validation.Schema
import javax.xml.validation.SchemaFactory

/**
 * The XML schemas of linux/tests/schemas (their sources, pins and licences: its MANIFEST.toml), read where they are and
 * not copied (tools/gradle-docker.sh mounts them in the build container); test_xml_schemas.cpp uses the same files.
 * One schema set imports every namespace below, so an element that an <xs:any processContents="lax"> lets in (the
 * <anyExt> of annex F) is checked whenever its namespace is known. Nothing is fetched. The corrections are those of
 * corrections.toml; the defects that need none are in SPEC_DEFECTS.md, [defect].
 */
object Schemas {
    private val directory = File("../../linux/tests/schemas")

    /** The files by target namespace. */
    private val files = linkedMapOf(
        "http://www.w3.org/XML/1998/namespace" to "w3c/xml.xsd",
        "http://www.w3.org/2000/09/xmldsig#" to "w3c/xmldsig-core-schema.xsd",
        "http://www.w3.org/2001/04/xmlenc#" to "w3c/xenc-schema.xsd",
        "urn:3gpp:ns:mcpttGKTP:1.0" to "24.481/7.7.4.2.xsd",
        "urn:3gpp:ns:mcvideoInfo:1.0" to "24.281/F.1.2.xsd",
        "urn:3gpp:ns:mcvideoLocationInfo:1.0" to "24.281/F.3.2.xsd",
        "urn:3gpp:ns:mcdataInfo:1.0" to "24.282/D.1.2.xsd",
        "urn:3gpp:ns:mcdataLocationInfo:1.0" to "24.282/D.4.2.xsd",
        "urn:3gpp:ns:affiliationCommand:1.0" to "24.379/F.4.2.xsd", // TS 24.281 F.4.2 is the same (SPEC_DEFECTS.md N-7)
        "urn:3gpp:mcsSettings:1.0" to "24.379/7.4.1.2.2.xsd",
        "urn:ietf:params:xml:ns:resource-lists" to "ietf/rfc4826-resource-lists.xsd",
        "urn:ietf:params:xml:ns:simple-filter" to "ietf/rfc4661-simple-filter.xsd",
        "urn:ietf:params:xml:ns:pidf" to "ietf/rfc3863-pidf.xsd",
        "urn:oma:params:xml:ns:poc:poc-settings" to "ietf/rfc4354-poc-settings.xsd",
    )

    private class Correction(val id: String, val file: String, val old: String, val new: String)

    private val corrections: List<Correction> by lazy {
        File(directory, "corrections.toml").readText().split("[[correction]]").drop(1).map { table ->
            fun value(key: String) = Regex("(?m)^$key = \"([^\"]*)\"").find(table)!!.groupValues[1]
            fun literal(key: String) = Regex("(?ms)^$key = '''(.*?)'''").find(table)!!.groupValues[1]
            Correction(value("id"), value("file"), literal("old"), literal("new"))
        }
    }

    private fun text(file: String): String =
        corrections.filter { it.file == file }.fold(File(directory, file).readText()) { text, c ->
            check(text.split(c.old).size == 2) { "${c.id}: its text occurs once in $file" }
            text.replace(c.old, c.new)
        }

    private class Input(private var publicId: String?, private var systemId: String?, private val content: String) : LSInput {
        override fun getCharacterStream() = StringReader(content)
        override fun getPublicId() = publicId
        override fun getSystemId() = systemId
        override fun getByteStream() = null
        override fun getStringData() = null
        override fun getBaseURI() = null
        override fun getEncoding() = null
        override fun getCertifiedText() = false
        override fun setCharacterStream(value: java.io.Reader?) {}
        override fun setByteStream(value: java.io.InputStream?) {}
        override fun setStringData(value: String?) {}
        override fun setSystemId(value: String?) { systemId = value }
        override fun setPublicId(value: String?) { publicId = value }
        override fun setBaseURI(value: String?) {}
        override fun setEncoding(value: String?) {}
        override fun setCertifiedText(value: Boolean) {}
    }

    private class Errors : ErrorHandler {
        val messages = mutableListOf<String>()
        override fun warning(e: SAXParseException) {}
        override fun error(e: SAXParseException) { messages += e.message.orEmpty() }
        override fun fatalError(e: SAXParseException) = throw e
    }

    private val schema: Schema by lazy {
        check(directory.isDirectory) { "no ${directory.absoluteFile.normalize()}: the schema tests need the whole repository" }
        val factory = SchemaFactory.newInstance(XMLConstants.W3C_XML_SCHEMA_NS_URI)
        // An import by its namespace, whatever its schemaLocation; a DTD (of the W3C schemas) as an empty one.
        factory.setResourceResolver { type, namespace, publicId, systemId, _ ->
            val file = files[namespace].takeIf { type == XMLConstants.W3C_XML_SCHEMA_NS_URI }
            check(file != null || type != XMLConstants.W3C_XML_SCHEMA_NS_URI) { "no schema of $namespace" }
            Input(publicId, file?.let { "mem:/$it" } ?: systemId, file?.let { text(it) }.orEmpty())
        }
        val errors = Errors()
        factory.errorHandler = errors
        val driver = files.keys.joinToString("", "<xs:schema xmlns:xs=\"${XMLConstants.W3C_XML_SCHEMA_NS_URI}\" targetNamespace=\"urn:openmcx:driver\">",
            "</xs:schema>") { "<xs:import namespace=\"$it\" schemaLocation=\"mem:/${files[it]}\"/>" }
        factory.newSchema(StreamSource(StringReader(driver), "mem:/driver.xsd")).also { check(errors.messages.isEmpty()) { "${errors.messages}" } }
    }

    /** The schema errors of [xml], the spec's own ([defect]) left out. */
    fun errors(xml: String): List<String> = rawErrors(xml).filter { defect(it) == null }

    fun rawErrors(xml: String): List<String> {
        val errors = Errors()
        schema.newValidator().apply { errorHandler = errors }.validate(StreamSource(StringReader(xml)))
        return errors.messages
    }

    /**
     * The defect of SPEC_DEFECTS.md an error is, or null:
     * XSD-3: the PIDF <tuple> "id", an xs:ID, is the MC service client ID, a UUID URN;
     * XSD-4: <GeographicalAreaChange> mandatory in the schema, optional in its semantics (N-9 for TS 24.281);
     * XSD-6: the patterns with "^" and "$", which no value matches;
     * and, not in SPEC_DEFECTS.md, "TriggerId": the <SaId> and <MbsfnAreaId> of a report have the types of the triggers
     * <EnterSpecificMbmsSa> and <EnterSpecificMbsfnArea>, whose "TriggerId" is mandatory, though they name no trigger.
     */
    fun defect(error: String): String? = when {
        Regex("'urn:uuid:[^']*' is not a valid value for 'NCName'").containsMatchIn(error) ||
            Regex("The value 'urn:uuid:[^']*' of attribute 'id' on element 'tuple'").containsMatchIn(error) -> "XSD-3"
        Regex("The content of element '(Emergency)?TriggeringCriteria' is not complete. One of .*GeographicalAreaChange\\}?' is expected").containsMatchIn(error) -> "XSD-4"
        Regex("pattern '.*\\^\\[A-Fa-f0-9].*\\$.*'").containsMatchIn(error) ||
            error.startsWith("cvc-type.3.1.3") && error.contains("element 'BearingAndSpeed'") -> "XSD-6"
        Regex("Attribute 'TriggerId' must appear on element '(SaId|MbsfnAreaId)'").containsMatchIn(error) -> "TriggerId"
        else -> null
    }
}
