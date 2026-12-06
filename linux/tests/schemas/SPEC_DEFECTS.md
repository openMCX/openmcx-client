# Spec defects found in the XML schemas

These are defects of the Rel-19 schema text: TS 24.379 V19.7.0 annex F and clauses 7.4.1.2.2, 9.3.1.2, 9A.3.1.2 and
17.5.2, TS 24.281 V19.6.0 annex F (F.1.2, F.3.2, F.4.2, F.6.2), TS 24.481 V19.3.0, and the IETF/W3C/OMA schemas they
build on. They were found while vendoring the schemas
into `mcvc/schemas/` and validating the UE's bodies against them (`mcvc/xsd.py`).

The vendored `.xsd` files are verbatim. A correction is applied only when the schema cannot compile without it. It
lives in `corrections.toml` and is applied when the schema set is loaded. Defects that do not stop the schema from
compiling are recorded here and not corrected.

## Corrected (the schema does not compile as printed)

| ID | Clause | Defect | Correction |
|---|---|---|---|
| XSD-1 | TS 24.379 V19.7.0 F.5.2 | The global element `<mcptt-floor-request>` has `minOccurs="1" maxOccurs="2"`. XML Schema 1.0 part 1 3.3.2 does not allow occurrence attributes on a top-level element declaration, so the schema does not compile. | Both attributes are removed. They constrain nothing on a global declaration. |
| XSD-2 | TS 24.379 V19.7.0 17.5.2 | The element `<functional-alias>` has `use="optional"`. `use` is an attribute of `<xs:attribute>`, not of `<xs:element>`, so the schema does not compile. | `use` is removed. The element stays optional through the `##other` wildcard of the RFC 4826 `<entry>`. |
| XSD-7 | TS 24.281 V19.6.0 F.1.2 | The schema imports `urn:3gpp:ns:mcvideoGKTP:1.0` (prefix `mvgktp`) and types `<MKFC-GKTPs>` as `mvgktp:singleTypeGKTPsType`. No specification defines that namespace: the GKTP schema is TS 24.481 7.7.4.2, `urn:3gpp:ns:mcpttGKTP:1.0`, which TS 24.379 F.1.2 imports for the same element. The type cannot be resolved, so the schema does not compile. TS 37.579-5 V19.1.0 annex D.1 NOTE 3 makes the same assumption. | The `mvgktp` prefix and the import are bound to `urn:3gpp:ns:mcpttGKTP:1.0`. |

## Not corrected: the core makes the UE violate a schema

| ID | Clause | Defect | Handling |
|---|---|---|---|
| XSD-3 | TS 24.379 V19.7.0 9.3.1.2 5), 9A.3.1.2 5); RFC 3863 4.4 | The `"id"` attribute of the PIDF `<tuple>` must be set to the MCPTT client ID. Clause 3.1 defines that ID as a UUID URN (RFC 9562), e.g. `urn:uuid:...`. RFC 3863 4.4 types `tuple/@id` as `xs:ID`, an NCName, which has no colons. Every conformant PIDF body is therefore schema-invalid. | The validator recognises this one error (`mcvc/xsd.py` `SPEC_INDUCED`). A body whose only errors are of this kind gets a `pass` row whose note names XSD-3. It is not counted as a UE fault. |
| XSD-4 | TS 24.379 V19.7.0 F.3.2, F.3.3 3)i), 4)a) | F.3.3 calls `<GeographicalAreaChange>` "an optional element" of `<TriggeringCriteria>` (and so of `<EmergencyTriggeringCriteria>`, the same type), but the F.3.2 `TriggeringCriteriaType` declares it without `minOccurs="0"`. A location reporting configuration with no area trigger, which the semantics allow, is schema-invalid. TS 24.281 F.3.3 and TS 24.282 D.4.3 use the same "optional" wording. Found by the OpenMCX client's schema unit tests. | Not corrected. The UE sends a location reporting `<Configuration>` too: the configuration of another user's location reporting (TS 24.379 13.3.2.2, suite P.12.11 step 2). A UE body without an area trigger gets a schema remark (GAPS.md G-XSD), not a failure: mcptt-real-grp-20261201 P.12.11, frame 506, `TriggeringCriteria` and `EmergencyTriggeringCriteria` "not complete. Tag 'mcpttloc:GeographicalAreaChange' expected". The remark is the spec's, not a UE fault; `mcvc/xsd.py` does not yet recognise it as it does XSD-3. Bodies the server sends are not judged. |

## Not corrected: a pattern no value can match

| ID | Clause | Defect | Handling |
|---|---|---|---|
| XSD-6 | TS 24.379 V19.7.0 F.3.2 | Three patterns use `^` and `$` as anchors: `BearingAndSpeedFormat` (`^[A-Fa-f0-9]{14}$`), `t5GTrackingAreaIdentityFormat` (`(^[A-Fa-f0-9]{4}$)\|(^[A-Fa-f0-9]{6}$)`) and `t5GMbsfsaAreaIdentityFormat` (`^[A-Fa-f0-9]{6}$`). An XML Schema regular expression is anchored implicitly and has no anchor metacharacters (XML Schema 1.0 part 2 appendix F), so `^` and `$` are literal characters and no real value matches: every `<EnterSpecific5GTrackingArea>` / `<ExitSpecific5GTrackingArea>`, 5G MBSFSA id and `<CL_BearingAndSpeed>` is schema-invalid. Found by suite P.12.11 step 8 (mcptt-real-n1-20261202, frame 554: `EnterSpecific5GTrackingArea` "00A1B2"). | Not corrected (the schema compiles). The XSD row's remark on such a value is the spec's, not a UE fault; `mcvc/xsd.py` does not yet recognise it. |

## Not corrected: the schema and the semantics name an element differently

| ID | Clause | Defect | Handling |
|---|---|---|---|
| XSD-5 | TS 24.379 V19.7.0 F.3.2, F.3.3 | The F.3.2 schema declares the adaptive trigger, an `<anyExt>` element of `TriggeringCriteriaType`, as `<AddaptiveTrigger>` (type `tAdaptiveTriggerType`). The F.3.3 semantics call it `<AdaptiveTrigger>` (F.3.3 p2 3)m) with its sub-elements I)-VIII), and 4)a) for `<EmergencyTriggeringCriteria>`). A sender following the semantics writes an element the schema does not declare, which the `<anyExt>` wildcard accepts, so neither spelling is a schema error, but the two ends may not understand each other. | Not corrected. A receiver should accept both. The OpenMCX Android client accepts both (LocationInfo.kt); the Linux client has no adaptive trigger. The suite sends neither in its location configurations. |

## Noted, no correction needed

| ID | Clause | Observation |
|---|---|---|
| N-1 | TS 24.379 V19.7.0 F.3.2 | The element is printed as `name=" RRC_INACTIVE_PersistencePeriod"`, with a leading space (the ETSI PDF has it too). `name` is an `xs:NCName`, whose whitespace facet is "collapse", so processors read it as `RRC_INACTIVE_PersistencePeriod` and the schema compiles. It is a cosmetic defect. |
| N-2 | TS 24.379 V19.7.0 F.1.2, F.3.2 | Three `<xs:import>`s have no `schemaLocation`: F.1.2 imports xmlenc and `urn:3gpp:ns:mcpttGKTP:1.0`, and F.3.2 imports xmlenc. XML Schema 1.0 4.2.3 makes `schemaLocation` an optional hint, so this is valid. The suite resolves the namespaces through `MANIFEST.toml`: xmlenc is the W3C `xenc-schema.xsd`, and mcpttGKTP is TS 24.481 7.7.4.2. The spec could name these documents. |
| N-3 | TS 24.379 V19.7.0 F.7.2 | The second part `<xs:include>`s `mcxcommonregroup.xsd`, a name the spec gives only in prose to the first part. The suite stores the first part under that name, so the include resolves as the spec intends. The first part, as printed in TS 24.379, uses the MCVideo prefix `mcvideorgrp`, which is cosmetic. |
| N-4 | TS 24.379 V19.7.0 F.4.3 | The prose names the children of `<command-list>` `<affiliate-command>` and `<de-affiliate-command>`. Those are the schema's type names: F.4.2 declares the elements `<affiliate>` and `<de-affiliate>`. The schema is followed. |
| N-5 | TS 24.379 V19.7.0 F.6.2; W3C xenc-schema | They import xmldsig by an `http://www.w3.org/...` `schemaLocation`. The suite maps the URL to the vendored copy and never fetches it. |
| N-6 | TS 24.481 V19.3.0 7.2.4.2, 7.3.3 | The PDF breaks two attribute values across lines (`...-required-\nmembers`, `...creation-\nresponseType`). This is an extraction artefact, not a spec defect. `tools/xsd-vendor.py` joins such breaks inside attribute values and changes nothing else. |
| N-7 | TS 24.281 V19.6.0 F.4.2 | The schema is TS 24.379 F.4.2 with the prefix `mcvideoaff` for `mcpttaff`, in the same namespace `urn:3gpp:ns:affiliationCommand:1.0` (TS 37.579-5 annex D.1 NOTE 4). Loading both would declare every component twice. The suite pins the TS 24.281 file and loads the TS 24.379 one (`MANIFEST.toml` `same_as`; `tests/test_xsd.py` checks that they differ only in prefix and line wraps). |
| N-8 | TS 24.281 V19.6.0 F.6.2 | It shares the namespace `urn:3gpp:ns:preconfiguredRegroup:1.0` with TS 24.379 F.7.2 (TS 37.579-5 annex D.1 NOTE 6) and `<xs:include>`s `mcxcommonregroup.xsd`, the common part TS 24.379 F.7.2 prints. The suite includes the TS 24.379 copy (`MANIFEST.toml` `includes`) and loads both main files into the one namespace. |
| N-9 | TS 24.281 V19.6.0 F.3.2 | The MCVideo location schema repeats the TS 24.379 F.3.2 defects: the leading space of `" RRC_INACTIVE_PersistencePeriod"` (N-1), `<GeographicalAreaChange>` mandatory though F.3.3 calls it optional (XSD-4), and the three `^...$` patterns no value matches (XSD-6). They are handled the same way. XSD-4 shows on the real server: mcvideo-real-baseline2-20261203 S.2.1, frame 661, the client's location reporting `<Configuration>` for another user (TS 24.281 18.2.2) has no area trigger, "Tag 'mcvideoloc:GeographicalAreaChange' expected": a remark that is the spec's, not a UE fault. |
