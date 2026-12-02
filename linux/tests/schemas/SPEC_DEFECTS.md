# Spec defects found in the XML schemas

These are defects of the Rel-19 schema text: TS 24.379 V19.7.0 annex F and clauses 7.4.1.2.2, 9.3.1.2, 9A.3.1.2 and
17.5.2, TS 24.481 V19.3.0, and the IETF/W3C/OMA schemas they build on. They were found while vendoring the schemas
into `mcvc/schemas/` and validating the UE's bodies against them (`mcvc/xsd.py`).

The vendored `.xsd` files are verbatim. A correction is applied only when the schema cannot compile without it. It
lives in `corrections.toml` and is applied when the schema set is loaded. Defects that do not stop the schema from
compiling are recorded here and not corrected.

## Corrected (the schema does not compile as printed)

| ID | Clause | Defect | Correction |
|---|---|---|---|
| XSD-1 | TS 24.379 V19.7.0 F.5.2 | The global element `<mcptt-floor-request>` has `minOccurs="1" maxOccurs="2"`. XML Schema 1.0 part 1 3.3.2 does not allow occurrence attributes on a top-level element declaration, so the schema does not compile. | Both attributes are removed. They constrain nothing on a global declaration. |
| XSD-2 | TS 24.379 V19.7.0 17.5.2 | The element `<functional-alias>` has `use="optional"`. `use` is an attribute of `<xs:attribute>`, not of `<xs:element>`, so the schema does not compile. | `use` is removed. The element stays optional through the `##other` wildcard of the RFC 4826 `<entry>`. |

## Not corrected: the core makes the UE violate a schema

| ID | Clause | Defect | Handling |
|---|---|---|---|
| XSD-3 | TS 24.379 V19.7.0 9.3.1.2 5), 9A.3.1.2 5); RFC 3863 4.4 | The `"id"` attribute of the PIDF `<tuple>` must be set to the MCPTT client ID. Clause 3.1 defines that ID as a UUID URN (RFC 9562), e.g. `urn:uuid:...`. RFC 3863 4.4 types `tuple/@id` as `xs:ID`, an NCName, which has no colons. Every conformant PIDF body is therefore schema-invalid. | The validator recognises this one error (`mcvc/xsd.py` `SPEC_INDUCED`). A body whose only errors are of this kind gets a `pass` row whose note names XSD-3. It is not counted as a UE fault. |

## Noted, no correction needed

| ID | Clause | Observation |
|---|---|---|
| N-1 | TS 24.379 V19.7.0 F.3.2 | The element is printed as `name=" RRC_INACTIVE_PersistencePeriod"`, with a leading space (the ETSI PDF has it too). `name` is an `xs:NCName`, whose whitespace facet is "collapse", so processors read it as `RRC_INACTIVE_PersistencePeriod` and the schema compiles. It is a cosmetic defect. |
| N-2 | TS 24.379 V19.7.0 F.1.2, F.3.2 | Three `<xs:import>`s have no `schemaLocation`: F.1.2 imports xmlenc and `urn:3gpp:ns:mcpttGKTP:1.0`, and F.3.2 imports xmlenc. XML Schema 1.0 4.2.3 makes `schemaLocation` an optional hint, so this is valid. The suite resolves the namespaces through `MANIFEST.toml`: xmlenc is the W3C `xenc-schema.xsd`, and mcpttGKTP is TS 24.481 7.7.4.2. The spec could name these documents. |
| N-3 | TS 24.379 V19.7.0 F.7.2 | The second part `<xs:include>`s `mcxcommonregroup.xsd`, a name the spec gives only in prose to the first part. The suite stores the first part under that name, so the include resolves as the spec intends. The first part, as printed in TS 24.379, uses the MCVideo prefix `mcvideorgrp`, which is cosmetic. |
| N-4 | TS 24.379 V19.7.0 F.4.3 | The prose names the children of `<command-list>` `<affiliate-command>` and `<de-affiliate-command>`. Those are the schema's type names: F.4.2 declares the elements `<affiliate>` and `<de-affiliate>`. The schema is followed. |
| N-5 | TS 24.379 V19.7.0 F.6.2; W3C xenc-schema | They import xmldsig by an `http://www.w3.org/...` `schemaLocation`. The suite maps the URL to the vendored copy and never fetches it. |
| N-6 | TS 24.481 V19.3.0 7.2.4.2, 7.3.3 | The PDF breaks two attribute values across lines (`...-required-\nmembers`, `...creation-\nresponseType`). This is an extraction artefact, not a spec defect. `tools/xsd-vendor.py` joins such breaks inside attribute values and changes nothing else. |
