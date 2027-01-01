use super::client_records::{Intent, IntentField, Interaction, InteractionInput};
use super::{
    ProtocolError, decode_envelope, encode_envelope, validate_client_dynamic_value,
    validate_server_dynamic_value,
};
#[cfg(test)]
use crate::application_codec::IntoApplicationValue;
use crate::application_codec::{FromApplicationValue, Value};
#[cfg(test)]
use crate::generated::ClientRecord;
use crate::generated::{
    ApplicationSnapshot, BootstrapFields, EventDelivery, IntegrationSender, IntentReplyFields,
    MAX_INTENT_FIELDS, MAX_SNAPSHOT_COUNT, ServerRecordKind, SystemEventFields,
    SystemSnapshotFields, application_snapshots_unique, check_payload_version,
    encode_interaction_record, integration_receipt_valid,
};

/// Starting state for a browser connection. The model checks completeness before
/// installing any of the decoded snapshots.
#[derive(Debug, Clone, PartialEq)]
pub struct Bootstrap {
    /// Schema identity already matched against the generated browser bindings.
    pub schema_fingerprint: [u64; 2],
    /// Nonzero peer identity that releases queued output and stamps workspace input.
    pub input_epoch: u64,
    /// Typed snapshots in wire order, with at most one entry per system.
    pub snapshots: Vec<crate::generated::ApplicationSnapshot>,
}

/// Application failure carried by a valid reply or produced during typed reply decoding.
pub type ApplicationError = crate::generated::ApplicationErrorRecord;

/// A valid response whose endpoint is recovered from the pending request.
#[derive(Debug, Clone, PartialEq)]
pub struct IntentReply {
    /// Nonzero key used to settle one pending intent.
    pub correlation: u64,
    /// A non-null result awaiting endpoint-specific decoding or a decoded application error.
    pub result: Result<Value, ApplicationError>,
}

/// A typed notification and the metadata the transport uses to queue it.
#[derive(Debug, Clone, PartialEq)]
pub struct SystemEvent {
    /// Queue policy checked against the generated event declaration.
    pub delivery: EventDelivery,
    /// Revision compared when a latest-state event of the same kind is already pending.
    pub state_revision: u64,
    /// Typed payload selected by the system and event IDs.
    pub event: crate::generated::ApplicationEvent,
}

/// A decoded server message ready for dispatch to the browser's transport handlers.
#[derive(Debug, Clone, PartialEq)]
pub enum ServerRecord {
    /// Initialize application state for a connected peer.
    Bootstrap(
        /// Initial state for the input peer and presentation model.
        Bootstrap,
    ),
    /// Offer a response for correlation with a pending intent.
    IntentReply(
        /// Outcome passed to the pending request handler.
        IntentReply,
    ),
    /// Deliver an update independently of request settlement.
    SystemEvent(
        /// Notification retained according to its delivery policy.
        SystemEvent,
    ),
    /// Report a rejected interaction without consuming a pending intent.
    InteractionRejected(
        /// Nonzero endpoint and failure for the application to route.
        crate::generated::InteractionRejected,
    ),
    /// Forward a control message to the installed integration driver.
    IntegrationControl(
        /// Receipt checked against the server's permitted commands and field bounds.
        crate::generated::IntegrationControl,
    ),
}

#[cfg(test)]
fn protocol_payload(values: impl IntoIterator<Item = (&'static str, Value)>) -> Value {
    let mut fields = vec![(
        "protocol_version".into(),
        Value::Unsigned(crate::generated::BROWSER_PROTOCOL_VERSION),
    )];
    fields.extend(
        values
            .into_iter()
            .map(|(name, value)| (name.to_owned(), value)),
    );
    Value::Object(fields)
}

#[cfg(test)]
fn bootstrap_payload(
    input_epoch: u64,
    schema_fingerprint: [u64; 2],
    snapshots: Vec<Value>,
) -> Value {
    protocol_payload([
        ("input_epoch", Value::Unsigned(input_epoch)),
        (
            "schema_fingerprint",
            Value::Array(
                schema_fingerprint
                    .into_iter()
                    .map(Value::Unsigned)
                    .collect(),
            ),
        ),
        ("snapshots", Value::Array(snapshots)),
    ])
}

/// Reject too many fields, zero or repeated IDs, and invalid dynamic values.
/// Sort a bounded copy of the IDs so serialization preserves the caller's field order.
fn validate_fields(fields: &[IntentField]) -> Result<(), ProtocolError> {
    let invalid = || ProtocolError("intent fields are invalid".into());
    let mut scratch = [0; MAX_INTENT_FIELDS];
    let ids = scratch.get_mut(..fields.len()).ok_or_else(invalid)?;
    for (id, field) in ids.iter_mut().zip(fields) {
        *id = field.field_id;
    }
    ids.sort_unstable();
    if ids.first() == Some(&0) || ids.windows(2).any(|pair| pair[0] == pair[1]) {
        return Err(invalid());
    }
    for field in fields {
        validate_client_dynamic_value(&field.value)?;
    }
    Ok(())
}

impl Intent {
    /// Build a named intent envelope with the generated protocol version. Reject zero
    /// identities, invalid fields and encoding failures. Native dispatch checks the
    /// endpoint and materializes its typed arguments.
    pub fn encode(&self) -> Result<Vec<u8>, ProtocolError> {
        if self.correlation == 0 || self.endpoint_id == 0 {
            return Err(ProtocolError("intent identity is invalid".into()));
        }
        validate_fields(&self.fields)?;
        encode_envelope(Self::CLIENT_KIND, &self.client_value())
    }
}

impl Interaction {
    /// Frame the owned payload as an opcode and byte string in a fresh buffer.
    /// Reject an invalid endpoint, oversized payload or failed reservation. The
    /// native endpoint decodes the bytes against its compact request schema.
    pub fn encode(&self) -> Result<Vec<u8>, ProtocolError> {
        let mut bytes = Vec::new();
        encode_interaction_record(InteractionInput::Owned(self), &mut bytes)?;
        Ok(bytes)
    }
}

impl crate::generated::IntegrationControl {
    /// Require the current protocol and a receipt valid for the client sender.
    fn validate_client(&self) -> Result<(), ProtocolError> {
        if self.protocolversion != crate::generated::BROWSER_PROTOCOL_VERSION
            || !integration_receipt_valid(&self.receipt, IntegrationSender::Client)
        {
            return Err(ProtocolError("invalid integration receipt".into()));
        }
        Ok(())
    }

    /// Return a named control envelope after validating the outbound receipt.
    /// Propagate validation and CBOR encoding failures to the connection.
    pub fn encode(&self) -> Result<Vec<u8>, ProtocolError> {
        self.validate_client()?;
        encode_envelope(Self::CLIENT_KIND, &self.client_value())
    }
}

#[cfg(test)]
impl ClientRecord {
    pub(crate) fn decode(bytes: &[u8]) -> Result<Self, ProtocolError> {
        if let Some(record) = super::cbor::decode_compact_interaction(bytes)? {
            return Ok(Self::Interaction(record));
        }
        let envelope = super::cbor::decode_named_envelope(bytes)?;
        let record = Self::from_named(&envelope.kind, envelope.payload).map_err(ProtocolError)?;
        match &record {
            Self::Intent(intent) => {
                if crate::generated::decode_application_intent_endpoint(intent.endpoint_id)
                    .is_none()
                    || intent.encode()?.as_slice() != bytes
                {
                    return Err(ProtocolError("invalid intent payload".into()));
                }
            }
            Self::IntegrationControl(control) => control.validate_client()?,
            Self::Interaction(_) => unreachable!("compact interactions have no named decoder"),
        }
        Ok(record)
    }
}

/// Diagnostic passed to generated field splitters for missing required members.
const MISSING_FIELDS: &str = "record payload has missing fields";
/// Diagnostic for an incomplete reply or one carrying both possible outcomes.
const REPLY_OUTCOME: &str = "reply must carry exactly one result or error";

/// Consume one snapshot, check its nonzero system ID and dynamic value, then
/// attach the system ID to any error from the generated snapshot decoder.
fn decode_snapshot(value: Value) -> Result<ApplicationSnapshot, ProtocolError> {
    let SystemSnapshotFields { systemid, value } =
        SystemSnapshotFields::split(value, MISSING_FIELDS).map_err(ProtocolError)?;
    let system_id = systemid
        .integer_u64()
        .filter(|identity| *identity != 0)
        .ok_or_else(|| ProtocolError("snapshot system identity is invalid".into()))?;
    validate_server_dynamic_value(&value)?;
    crate::generated::decode_application_snapshot(system_id, value)
        .map_err(|error| ProtocolError(format!("Bootstrap system_id={system_id}: {error}")))
}

/// Decode one WebSocket message into an owned server record.
///
/// Reject malformed framing, incompatible versions, unknown records and invalid
/// payloads. Generated field readers and typed projections check the native
/// schema. A valid application failure travels inside its reply. Successful
/// reply values stay dynamic until the caller matches a pending endpoint.
pub fn decode_server(bytes: &[u8]) -> Result<ServerRecord, ProtocolError> {
    let envelope = decode_envelope(bytes)?;
    let Some(kind) = ServerRecordKind::parse(envelope.kind.as_bytes()) else {
        check_payload_version(&envelope.payload).map_err(ProtocolError)?;
        return Err(ProtocolError("unknown server record".into()));
    };
    match kind {
        ServerRecordKind::Bootstrap => {
            let BootstrapFields {
                schemafingerprint,
                inputepoch,
                snapshots,
            } = BootstrapFields::split(envelope.payload, MISSING_FIELDS).map_err(ProtocolError)?;
            let Value::Array(fingerprint) = schemafingerprint else {
                return Err(ProtocolError("schema fingerprint must be an array".into()));
            };
            let mut schema_fingerprint = [0; crate::generated::SCHEMA_FINGERPRINT.len()];
            for (index, word) in fingerprint.iter().enumerate() {
                let word = word
                    .integer_u64()
                    .ok_or_else(|| ProtocolError("schema fingerprint word is invalid".into()))?;
                if let Some(slot) = schema_fingerprint.get_mut(index) {
                    *slot = word;
                }
            }
            if fingerprint.len() != schema_fingerprint.len() {
                return Err(ProtocolError(
                    "schema fingerprint must contain two words".into(),
                ));
            }
            if schema_fingerprint != crate::generated::SCHEMA_FINGERPRINT {
                return Err(ProtocolError(
                    "application schema fingerprint mismatch".into(),
                ));
            }
            let Value::Array(snapshots) = snapshots else {
                return Err(ProtocolError("bootstrap snapshots must be an array".into()));
            };
            if snapshots.len() > MAX_SNAPSHOT_COUNT {
                return Err(ProtocolError("bootstrap snapshot capacity exceeded".into()));
            }
            let snapshots = snapshots
                .into_iter()
                .map(decode_snapshot)
                .collect::<Result<Vec<_>, _>>()?;
            if !application_snapshots_unique(&snapshots) {
                return Err(ProtocolError(
                    "bootstrap has duplicate system snapshots".into(),
                ));
            }
            Ok(ServerRecord::Bootstrap(Bootstrap {
                schema_fingerprint,
                input_epoch: inputepoch
                    .integer_u64()
                    .filter(|epoch| *epoch != 0)
                    .ok_or_else(|| ProtocolError("invalid input epoch".into()))?,
                snapshots,
            }))
        }
        ServerRecordKind::InteractionRejected => {
            check_payload_version(&envelope.payload).map_err(ProtocolError)?;
            let record =
                crate::generated::InteractionRejected::from_application_value(envelope.payload)
                    .map_err(ProtocolError)?;
            if record.endpointid == 0 {
                return Err(ProtocolError("invalid rejected endpoint".into()));
            }
            Ok(ServerRecord::InteractionRejected(record))
        }
        ServerRecordKind::IntegrationControl => {
            check_payload_version(&envelope.payload).map_err(ProtocolError)?;
            let record =
                crate::generated::IntegrationControl::from_application_value(envelope.payload)
                    .map_err(ProtocolError)?;
            if !integration_receipt_valid(&record.receipt, IntegrationSender::Server) {
                return Err(ProtocolError("invalid integration advance".into()));
            }
            Ok(ServerRecord::IntegrationControl(record))
        }

        ServerRecordKind::IntentReply => {
            let IntentReplyFields {
                correlation,
                result,
                error,
            } = IntentReplyFields::split(envelope.payload, REPLY_OUTCOME).map_err(ProtocolError)?;
            let outcome = match (result, error) {
                (Some(value), None) => Ok(value),
                (None, Some(error)) => Err(error),
                _ => return Err(ProtocolError(REPLY_OUTCOME.into())),
            };
            let correlation = correlation
                .integer_u64()
                .filter(|identity| *identity != 0)
                .ok_or_else(|| ProtocolError("reply correlation is invalid".into()))?;
            let result = match outcome {
                Err(error) => {
                    Err(ApplicationError::from_application_value(error).map_err(ProtocolError)?)
                }
                Ok(Value::Null) => return Err(ProtocolError("reply result is invalid".into())),
                Ok(value) => {
                    validate_server_dynamic_value(&value)?;
                    Ok(value)
                }
            };
            Ok(ServerRecord::IntentReply(IntentReply {
                correlation,
                result,
            }))
        }
        ServerRecordKind::SystemEvent => {
            let SystemEventFields {
                systemid,
                eventid,
                delivery,
                staterevision,
                value,
            } = SystemEventFields::split(envelope.payload, MISSING_FIELDS)
                .map_err(ProtocolError)?;
            let system_id = systemid
                .integer_u64()
                .filter(|identity| *identity != 0)
                .ok_or_else(|| ProtocolError("event system identity is invalid".into()))?;
            let event_id = eventid
                .integer_u64()
                .filter(|identity| *identity != 0)
                .ok_or_else(|| ProtocolError("event identity is invalid".into()))?;
            let state_revision = staterevision
                .integer_u64()
                .ok_or_else(|| ProtocolError("event state revision is invalid".into()))?;
            let delivery = EventDelivery::from_application_value(delivery)
                .map_err(|_| ProtocolError("event delivery is invalid".into()))?;
            let expected_delivery =
                crate::generated::application_event_delivery(system_id, event_id)
                    .ok_or_else(|| ProtocolError("event identity is invalid".into()))?;
            if expected_delivery != delivery {
                return Err(ProtocolError("event delivery does not match schema".into()));
            }
            validate_server_dynamic_value(&value)?;
            let event = crate::generated::decode_application_event(system_id, event_id, value)
                .map_err(|error| {
                    ProtocolError(format!(
                        "SystemEvent system_id={system_id} event_id={event_id} state_revision={state_revision}: {error}"
                    ))
                })?;
            Ok(ServerRecord::SystemEvent(SystemEvent {
                delivery,
                state_revision,
                event,
            }))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::protocol::object;

    #[test]
    fn server_decode_errors_identify_the_record_object_and_fixed_text_boundary() {
        for size in [0, 97] {
            let mut snapshot = crate::view_model::test_support::bootstrapped()
                .annotation
                .snapshot
                .unwrap();
            let annotation = crate::view_model::test_support::annotation_object(0);
            snapshot.ui.scene.objects = vec![annotation.clone(), annotation];
            snapshot.ui.scene.objects[1].name.bytes.0.fill(0);
            snapshot.ui.scene.objects[1].name.size = size;
            let bootstrap = bootstrap_payload(
                1,
                crate::generated::SCHEMA_FINGERPRINT,
                vec![object([
                    (
                        "system_id",
                        Value::Unsigned(crate::generated::SYSTEM_Annotation),
                    ),
                    ("value", snapshot.clone().into_application_transport_value()),
                ])],
            );
            let event = protocol_payload([
                (
                    "system_id",
                    Value::Unsigned(crate::generated::SYSTEM_Annotation),
                ),
                (
                    "event_id",
                    Value::Unsigned(crate::generated::EVENT_Annotation_AnnotationChanged),
                ),
                ("delivery", Value::Text("LatestState".into())),
                ("state_revision", Value::Unsigned(7)),
                (
                    "value",
                    crate::generated::AnnotationChanged { snapshot }
                        .into_application_transport_value(),
                ),
            ]);
            for (kind, payload) in [("Bootstrap", bootstrap), ("SystemEvent", event)] {
                let error = decode_server(&encode_envelope(kind, &payload).unwrap())
                    .unwrap_err()
                    .to_string();
                for expected in [
                    kind,
                    "system_id=",
                    "AnnotationSnapshot.ui",
                    "AnnotationSceneContent.objects",
                    "[1]",
                    "AnnotationObject.name",
                    &format!("AnnotationText.size={size}"),
                    "expected 1..=96",
                ] {
                    assert!(error.contains(expected), "{error}");
                }
            }
        }
    }

    #[test]
    fn full_scene_output_reaches_typed_server_decode_without_relaxing_input() {
        use crate::application_codec::IntoApplicationValue as _;
        let mut snapshot = crate::view_model::test_support::bootstrapped()
            .annotation
            .snapshot
            .unwrap();
        snapshot.ready = true;
        snapshot.revision = 1;
        snapshot.ui.scene.framewidth = 640;
        snapshot.ui.scene.frameheight = 480;
        snapshot.ui.scene.objects =
            vec![crate::view_model::test_support::annotation_object(0); 4096];
        snapshot.ui.scene.categories = vec![crate::generated::ClassName {
            value: "person".into(),
        }];
        snapshot.ui.scene.palette = vec![crate::generated::AnnotationColor {
            hue: 0.0,
            saturation: 1.0,
            value: 1.0,
        }];
        let value = snapshot.clone().into_application_transport_value();
        let bootstrap = bootstrap_payload(
            1,
            crate::generated::SCHEMA_FINGERPRINT,
            vec![object([
                (
                    "system_id",
                    Value::Unsigned(crate::generated::SYSTEM_Annotation),
                ),
                ("value", value.clone()),
            ])],
        );
        assert!(matches!(
            decode_server(&encode_envelope("Bootstrap", &bootstrap).unwrap()),
            Ok(ServerRecord::Bootstrap(_))
        ));
        let event = protocol_payload([
            (
                "system_id",
                Value::Unsigned(crate::generated::SYSTEM_Annotation),
            ),
            (
                "event_id",
                Value::Unsigned(crate::generated::EVENT_Annotation_AnnotationChanged),
            ),
            ("delivery", Value::Text("LatestState".into())),
            ("state_revision", Value::Unsigned(snapshot.revision)),
            (
                "value",
                crate::generated::AnnotationChanged { snapshot }.into_application_transport_value(),
            ),
        ]);
        assert!(matches!(
            decode_server(&encode_envelope("SystemEvent", &event).unwrap()),
            Ok(ServerRecord::SystemEvent(decoded)) if Some(decoded.state_revision) == event.field("state_revision").and_then(Value::integer_u64)
        ));
        let reply = protocol_payload([
            ("correlation", Value::Unsigned(1)),
            ("result", value.clone()),
        ]);
        assert!(matches!(
            decode_server(&encode_envelope("IntentReply", &reply).unwrap()),
            Ok(ServerRecord::IntentReply(_))
        ));
        assert!(
            Interaction {
                endpoint_id: 1,
                value: crate::application_codec::ByteBuffer(vec![
                    0;
                    crate::generated::MAX_INTENT_VALUE_BYTES
                        + 1
                ]),
            }
            .encode()
            .is_err()
        );
        assert!(
            Intent {
                correlation: 1,
                endpoint_id: 1,
                fields: vec![IntentField { field_id: 1, value }]
            }
            .encode()
            .is_err()
        );
        let oversized = protocol_payload([
            ("correlation", Value::Unsigned(1)),
            (
                "result",
                Value::Text("x".repeat(crate::generated::MAX_OUTPUT_VALUE_BYTES + 1)),
            ),
        ]);
        assert!(decode_server(&encode_envelope("IntentReply", &oversized).unwrap()).is_err());
    }

    #[test]
    fn bootstrap_rejects_mismatched_or_invalid_fingerprints() {
        let valid = encode_envelope(
            "Bootstrap",
            &bootstrap_payload(1, crate::generated::SCHEMA_FINGERPRINT, Vec::new()),
        )
        .expect("valid Bootstrap");
        assert!(matches!(
            decode_server(&valid),
            Ok(ServerRecord::Bootstrap(_))
        ));
        let mismatched = encode_envelope("Bootstrap", &bootstrap_payload(1, [1, 2], Vec::new()))
            .expect("mismatched Bootstrap");
        assert!(decode_server(&mismatched).is_err());
        let mut trailing = valid;
        trailing.push(0xf6);
        assert!(decode_server(&trailing).is_err());
        assert!(decode_server(&[0xbf]).is_err());
    }

    #[test]
    fn phase_nine_fingerprint_rejects_before_opaque_train_mask_semantics() {
        use crate::application_codec::IntoApplicationValue as _;
        const OLD_FINGERPRINT: [u64; 2] = [5665704887670380944, 6499206666294531679];
        assert_ne!(OLD_FINGERPRINT, crate::generated::SCHEMA_FINGERPRINT);
        let default = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .find(|default| default.system_id == crate::generated::SYSTEM_Settings)
            .unwrap();
        let crate::generated::ApplicationSnapshot::Settings(settings) = default.value else {
            panic!("settings default has wrong generated variant");
        };
        let mut invalid_settings = settings.into_application_transport_value();
        // Opaque native storage deliberately retains its named scalar envelope
        // inside positional transport. Corrupt its value without depending on
        // generated member positions or bypassing its private typed API.
        fn invalidate_opaque_mask(value: &mut Value) -> bool {
            match value {
                Value::Object(fields) => {
                    if let [(name, Value::Unsigned(storage))] = fields.as_mut_slice()
                        && name.as_str() == "mask"
                    {
                        *storage = u64::from(u16::MAX);
                        return true;
                    }
                    fields
                        .iter_mut()
                        .any(|(_, value)| invalidate_opaque_mask(value))
                }
                Value::Array(fields) => fields.iter_mut().any(invalidate_opaque_mask),
                _ => false,
            }
        }
        assert!(invalidate_opaque_mask(&mut invalid_settings));
        let encoded = |fingerprint: [u64; 2]| {
            encode_envelope(
                "Bootstrap",
                &bootstrap_payload(
                    1,
                    fingerprint,
                    vec![Value::Object(vec![
                        (
                            "system_id".into(),
                            Value::Unsigned(crate::generated::SYSTEM_Settings),
                        ),
                        ("value".into(), invalid_settings.clone()),
                    ])],
                ),
            )
            .unwrap()
        };
        let old_error = decode_server(&encoded(OLD_FINGERPRINT)).unwrap_err();
        assert!(old_error.0.contains("fingerprint mismatch"));
        let current_error =
            decode_server(&encoded(crate::generated::SCHEMA_FINGERPRINT)).unwrap_err();
        assert!(current_error.0.contains("above maximum"));
    }

    fn decode_hex(hex: &str) -> Vec<u8> {
        assert_eq!(hex.len() % 2, 0);
        hex.as_bytes()
            .chunks_exact(2)
            .map(|pair| {
                let digit = |value: u8| match value {
                    b'0'..=b'9' => value - b'0',
                    b'a'..=b'f' => value - b'a' + 10,
                    _ => panic!("invalid protocol fixture hex"),
                };
                digit(pair[0]) << 4 | digit(pair[1])
            })
            .collect()
    }

    fn client_fixtures() -> Vec<(&'static str, Vec<u8>)> {
        include_str!(env!("MMLTK_PROTOCOL_V17_CLIENT_FIXTURE_PATH"))
            .lines()
            .map(|line| {
                let (kind, hex) = line.split_once(' ').expect("client fixture");
                (kind, decode_hex(hex))
            })
            .collect()
    }

    fn native_server_fixtures() -> Vec<&'static [u8]> {
        let bytes = include_bytes!(env!("MMLTK_PROTOCOL_V17_SERVER_FIXTURE_PATH"));
        let mut records = Vec::new();
        let mut cursor = 0;
        while cursor < bytes.len() {
            let header: [u8; 4] = bytes[cursor..cursor + 4]
                .try_into()
                .expect("native fixture length");
            cursor += header.len();
            let size = u32::from_be_bytes(header) as usize;
            records.push(
                bytes
                    .get(cursor..cursor + size)
                    .expect("complete native fixture"),
            );
            cursor += size;
        }
        records
    }

    #[test]
    fn client_records_match_native_protocol_seventeen_fixtures() {
        let fixtures = client_fixtures();
        // Native interop checks exhaustive coverage against the reflected variant.
        for (kind, bytes) in &fixtures {
            let mut envelope = decode_envelope(bytes).unwrap_or_else(|e| panic!("{kind}: {e}"));
            let record = ClientRecord::decode(bytes).unwrap_or_else(|e| panic!("{kind}: {e}"));
            let encoded = match &record {
                ClientRecord::Intent(intent) => intent.encode(),
                ClientRecord::Interaction(interaction) => interaction.encode(),
                ClientRecord::IntegrationControl(control) => control.encode(),
            };
            assert_eq!(&encoded.unwrap(), bytes, "{kind}");
            if !matches!(record, ClientRecord::Interaction(_)) {
                *envelope.payload.field_mut("protocol_version").unwrap() = Value::Unsigned(0);
                let bad = encode_envelope(&envelope.kind, &envelope.payload).unwrap();
                assert!(ClientRecord::decode(&bad).is_err(), "{kind}");
            }
        }
        assert!(
            [
                "Intent:settings.Update",
                "Intent:file_dialog.Open",
                "Intent:file_dialog.Open.model_artifact",
                "Intent:file_dialog.Browse",
                "Interaction:explore.UpdateViewport",
                "Interaction:annotation.Input",
                "IntegrationControl",
                "Intent:live.EditPolicy.invalid-hue",
                "Intent:annotation.Edit.invalid-hue",
            ]
            .into_iter()
            .all(|kind| fixtures.iter().any(|record| record.0 == kind))
        );

        let dialog = fixtures
            .iter()
            .find(|(kind, _)| *kind == "Intent:file_dialog.Open")
            .expect("generated file-dialog intent");
        let envelope = decode_envelope(&dialog.1).expect("decode intent envelope");
        assert_eq!(envelope.kind, "Intent");
        assert_eq!(
            envelope
                .payload
                .field("correlation")
                .and_then(Value::integer_u64),
            Some(17)
        );
        let mut trailing = dialog.1.clone();
        trailing.push(0xf6);
        assert!(decode_envelope(&trailing).is_err());
        assert!(ClientRecord::decode(&trailing).is_err());

        let reject = |payload: Value| {
            let bytes = encode_envelope(Intent::CLIENT_KIND, &payload).unwrap();
            assert!(ClientRecord::decode(&bytes).is_err(), "{payload:?}");
        };
        let ClientRecord::Intent(intent) = ClientRecord::decode(&dialog.1).unwrap() else {
            panic!("expected dialog intent");
        };
        for (name, value) in [
            ("correlation", 0),
            ("endpoint_id", 0),
            ("endpoint_id", u64::MAX),
        ] {
            let mut payload = intent.client_value();
            *payload.field_mut(name).unwrap() = Value::Unsigned(value);
            reject(payload);
        }
        // Both the root and each nested field must match the native projection exactly.
        for nested in [false, true] {
            let malformed = |edit: fn(&mut Vec<(String, Value)>)| {
                let mut payload = intent.client_value();
                let target = if nested {
                    let Value::Array(fields) = payload.field_mut("fields").unwrap() else {
                        panic!("expected intent fields");
                    };
                    &mut fields[0]
                } else {
                    &mut payload
                };
                let Value::Object(members) = target else {
                    panic!("expected object");
                };
                edit(members);
                reject(payload);
            };
            malformed(|fields| fields.reverse());
            malformed(|fields| {
                fields.pop().unwrap();
            });
            malformed(|fields| fields.push(fields[0].clone()));
            malformed(|fields| fields.push(("extra".into(), Value::Null)));
        }
        let mut invalid = intent;
        invalid.fields.push(invalid.fields[0].clone());
        reject(invalid.client_value());
        invalid.fields[0].field_id = 0;
        reject(invalid.client_value());
        invalid.fields = (1..=MAX_INTENT_FIELDS + 1)
            .map(|id| IntentField {
                field_id: id as u64,
                value: Value::Null,
            })
            .collect();
        reject(invalid.client_value());
    }

    #[test]
    fn consumed_fields_keep_error_precedence_and_present_null() {
        let refuse = |kind, payload: Value| {
            decode_server(&encode_envelope(kind, &payload).unwrap())
                .unwrap_err()
                .0
        };
        assert_eq!(
            refuse("Bootstrap", object([("extra", Value::Null)])),
            "protocol version mismatch"
        );
        assert_eq!(
            refuse("Bootstrap", protocol_payload([("extra", Value::Null)])),
            "unknown record field extra"
        );
        assert_eq!(refuse("Bootstrap", protocol_payload([])), MISSING_FIELDS);
        let correlation = ("correlation", Value::Unsigned(1));
        assert_eq!(
            refuse("IntentReply", protocol_payload([correlation.clone()])),
            REPLY_OUTCOME
        );
        assert_eq!(
            refuse(
                "IntentReply",
                protocol_payload([correlation.clone(), ("result", Value::Null)])
            ),
            "reply result is invalid"
        );
        assert_eq!(
            refuse(
                "IntentReply",
                protocol_payload([
                    correlation.clone(),
                    ("result", Value::Null),
                    ("error", Value::Null)
                ])
            ),
            REPLY_OUTCOME
        );
        assert_eq!(
            refuse(
                "IntentReply",
                protocol_payload([correlation.clone(), correlation.clone()])
            ),
            "duplicate CBOR map key"
        );
        let mut reordered = protocol_payload([correlation, ("result", Value::Bytes(vec![1, 2]))]);
        reordered.object_mut().unwrap().reverse();
        let Ok(ServerRecord::IntentReply(reply)) =
            decode_server(&encode_envelope("IntentReply", &reordered).unwrap())
        else {
            panic!("reordered reply");
        };
        assert_eq!(reply.result, Ok(Value::Bytes(vec![1, 2])));
        let invalid = protocol_payload([
            (
                "system_id",
                Value::Unsigned(crate::generated::SYSTEM_Annotation),
            ),
            (
                "event_id",
                Value::Unsigned(crate::generated::EVENT_Annotation_AnnotationChanged),
            ),
            ("delivery", Value::Text("Transient".into())),
            ("state_revision", Value::Unsigned(3)),
            ("value", Value::Null),
        ]);
        assert_eq!(
            refuse("SystemEvent", invalid),
            "event delivery does not match schema"
        );
    }

    #[test]
    fn error_preflight_preserves_the_enclosing_record_limits_and_diagnostic_order() {
        use crate::generated::{
            MAX_ERROR_DETAIL_BYTES, MAX_INTENT_VALUE_BYTES, MAX_INTENT_VALUE_ITEMS,
        };

        let stale = |kind: &str, identity: &str, error| {
            let payload = object([
                ("protocol_version", Value::Unsigned(16)),
                (identity, Value::Unsigned(1)),
                ("error", error),
            ]);
            decode_server(&encode_envelope(kind, &payload).unwrap())
                .unwrap_err()
                .0
        };
        let reply = |error| stale("IntentReply", "correlation", error);
        let rejection = |error| stale("InteractionRejected", "endpoint_id", error);
        let version = "protocol version mismatch";
        let key = "browser protocol map key exceeds byte limit";
        let bytes = "browser protocol value exceeds byte limit";
        let array = "browser protocol array exceeds item limit";
        let map = "browser protocol map exceeds item limit";
        let extra = object([("extrafield", Value::Unsigned(1))]);
        for (error, strict) in [
            (extra.clone(), key),
            (Value::Text("wrong shape".into()), bytes),
            (object([("extra", Value::Text("unknown".into()))]), bytes),
            (
                object([("detail", Value::Array(vec![extra.clone()]))]),
                array,
            ),
            (
                object([("category", object([("unknown_category", Value::Null)]))]),
                map,
            ),
        ] {
            assert_eq!(reply(error.clone()), version);
            assert_eq!(rejection(error), strict);
        }
        for (field, limit) in [
            ("detail", MAX_ERROR_DETAIL_BYTES),
            ("category", "InvalidIntent".len()),
        ] {
            for (size, expected) in [(limit, version), (limit + 1, bytes)] {
                let error = object([(field, Value::Text("x".repeat(size)))]);
                assert_eq!(reply(error.clone()), expected);
                assert_eq!(rejection(error), expected);
            }
        }
        assert_eq!(
            reply(object([(
                "extra",
                Value::Bytes(vec![0; MAX_INTENT_VALUE_BYTES + 1])
            )])),
            bytes
        );
        assert_eq!(
            reply(object([(
                "extra",
                Value::Array(vec![Value::Null; MAX_INTENT_VALUE_ITEMS + 1])
            )])),
            array
        );
        assert_eq!(
            reply(object([("extra", Value::Null), ("extra", Value::Null)])),
            "duplicate CBOR map key"
        );
        let payload = protocol_payload([("correlation", Value::Unsigned(0)), ("error", extra)]);
        let encoded = encode_envelope("IntentReply", &payload).unwrap();
        assert_eq!(
            decode_server(&encoded).unwrap_err().0,
            "reply correlation is invalid"
        );
    }

    #[test]
    fn owned_and_borrowed_interactions_preserve_admission_order_and_scratch() {
        let mut record = Interaction {
            endpoint_id: 0,
            value: crate::application_codec::ByteBuffer(vec![
                0;
                crate::generated::MAX_INTENT_VALUE_BYTES
                    + 1
            ]),
        };
        let mut output = vec![7];
        assert_eq!(
            record.encode().unwrap_err().0,
            "interaction endpoint is invalid"
        );
        record.endpoint_id = u64::MAX;
        assert_eq!(
            record.encode().unwrap_err().0,
            "interaction byte capacity exceeded"
        );
        assert_eq!(
            encode_interaction_record(
                InteractionInput::Borrowed(record.endpoint_id, &record.value.0),
                &mut output
            )
            .unwrap_err()
            .0,
            "unknown interaction endpoint"
        );
        assert_eq!(output, [7]);
        record.value.0.pop();
        assert_eq!(
            record.encode().unwrap_err().0,
            "unknown interaction endpoint"
        );
        record.endpoint_id = crate::generated::ENDPOINT_Explore_UpdateViewport;
        encode_interaction_record(
            InteractionInput::Borrowed(record.endpoint_id, &record.value.0),
            &mut output,
        )
        .unwrap();
        assert_eq!(record.encode().unwrap(), output);
    }

    #[test]
    fn bootstrap_reply_and_event_decode_without_session_state() {
        let native = native_server_fixtures();
        let controls: Vec<_> = native
            .iter()
            .filter_map(|bytes| match decode_server(bytes).unwrap() {
                ServerRecord::IntegrationControl(record) => {
                    assert!(ClientRecord::decode(bytes).is_err());
                    Some(record)
                }
                _ => None,
            })
            .collect();
        assert!(controls.iter().all(|record| integration_receipt_valid(
            &record.receipt,
            IntegrationSender::Server
        ) && record.encode().is_err()));
        for kind in [
            crate::generated::IntegrationControlKind::VisibleReadHeld,
            crate::generated::IntegrationControlKind::GalleryReadCompletionHeld,
        ] {
            assert!(controls.iter().any(|record| record.receipt.kind == kind
                && record.receipt.readgeneration == 7
                && record.receipt.compiledindex == 0));
        }
        assert!(
            matches!(decode_server(native[7]).unwrap(), ServerRecord::IntegrationControl(record)
            if record.receipt.kind == crate::generated::IntegrationControlKind::Advance && record.receipt.sequence == 2)
        );
        let Ok(ServerRecord::Bootstrap(bootstrap)) = decode_server(native[0]) else {
            panic!("native Bootstrap");
        };
        assert_eq!(
            bootstrap.schema_fingerprint,
            crate::generated::SCHEMA_FINGERPRINT
        );
        assert_eq!(bootstrap.input_epoch, 1);
        let payload = decode_envelope(native[0]).unwrap().payload;
        let first = payload.field("snapshots").unwrap().array().unwrap()[0].clone();
        let partial = |epoch, snapshots| {
            let payload = bootstrap_payload(epoch, crate::generated::SCHEMA_FINGERPRINT, snapshots);
            decode_server(&encode_envelope("Bootstrap", &payload).unwrap())
        };
        let ServerRecord::Bootstrap(one) = partial(1, vec![first.clone()]).unwrap() else {
            panic!("partial bootstrap");
        };
        assert!(!crate::generated::application_bootstrap_complete(
            &one.snapshots
        ));
        assert_eq!(
            partial(0, vec![first.clone(), first.clone()])
                .unwrap_err()
                .0,
            "bootstrap has duplicate system snapshots"
        );
        assert_eq!(
            partial(
                0,
                vec![first.clone(), first, object([("extra", Value::Null)])]
            )
            .unwrap_err()
            .0,
            "unknown record field extra"
        );
        assert!(decode_server(&native[0][..native[0].len() - 1]).is_err());
        assert!(
            matches!(decode_server(native[4]).unwrap(), ServerRecord::InteractionRejected(record)
            if record.endpointid == crate::generated::ENDPOINT_Annotation_Input)
        );
        let limit = crate::generated::ReflectedRecordPath::ApplicationErrorRecord
            .map_child(b"detail")
            .max_leaf_bytes();
        let ServerRecord::InteractionRejected(present) = decode_server(native[6]).unwrap() else {
            panic!("native rejection")
        };
        assert_eq!(present.error.detail.len(), limit);
        let original = decode_envelope(native[5]).unwrap().payload;
        let Value::Object(original_fields) = original else {
            panic!("reflected record")
        };
        for mutation in 0..3 {
            let mut fields = original_fields.clone();
            match mutation {
                0 => {
                    fields.pop();
                }
                1 => {
                    fields[0].0 = "unknown".into();
                }
                _ => {
                    fields[0].0 = fields[1].0.clone();
                }
            }
            assert!(
                crate::generated::InteractionRejected::from_application_value(Value::Object(
                    fields
                ))
                .is_err()
            );
        }
        let mut zero_epoch = decode_envelope(native[0]).unwrap().payload;
        if let Value::Object(fields) = &mut zero_epoch {
            fields
                .iter_mut()
                .find(|(name, _)| name == "input_epoch")
                .unwrap()
                .1 = Value::Unsigned(0);
        }
        assert!(decode_server(&encode_envelope("Bootstrap", &zero_epoch).unwrap()).is_err());
        let ServerRecord::SystemEvent(changed) = decode_server(native.last().unwrap()).unwrap()
        else {
            panic!("native file-dialog event");
        };
        let crate::generated::ApplicationEvent::FileDialogFileDialogChanged(changed_page) =
            changed.event
        else {
            panic!("typed file-dialog page");
        };
        let listing = changed_page.snapshot;
        assert_eq!(changed.delivery, EventDelivery::LatestState);
        assert_eq!(changed.state_revision, listing.revision);
        assert_eq!((listing.generation, listing.revision), (1, 2));
        assert!(listing.active);
        let page = listing.page.expect("active dialog page");
        assert_eq!(
            (page.root.as_str(), page.location.as_str()),
            ("/tmp", "/tmp")
        );
        assert_eq!(page.entries.len(), 2);
        assert_eq!(
            (page.entries[0].name.as_str(), page.entries[0].directory),
            ("folder", true)
        );
        assert_eq!(
            (page.entries[1].name.as_str(), page.entries[1].directory),
            ("sample.txt", false)
        );
        for (index, selected) in [(1, false), (2, true)] {
            let ServerRecord::IntentReply(reply) =
                decode_server(native[index]).expect("decode native IntentReply")
            else {
                panic!("native IntentReply");
            };
            let typed_reply = crate::generated::decode_application_reply(
                crate::generated::ENDPOINT_FileDialog_Open,
                reply.result.expect("successful native reply"),
            )
            .expect("typed native reply");
            let crate::generated::ApplicationReply::FileDialogOpen(snapshot) = typed_reply else {
                panic!("typed file-dialog reply");
            };
            assert_eq!(listing.target, snapshot.target);
            let selection = snapshot.selection.expect("dialog result");
            assert_eq!(listing.target, selection.target);
            assert!(crate::generated::FILE_DIALOGS.iter().any(|dialog| {
                matches!(
                    &selection.target,
                    crate::generated::FileDialogTarget::SettingsFieldTarget(target)
                        if dialog.stable_field_id == target.stableid
                )
            }));
            match selection.result {
                crate::generated::FileDialogCancelledOrFileDialogSelectedVariant::
                    FileDialogSelected(value) => {
                        assert!(selected);
                        assert_eq!(value.path, "/tmp/protocol-v17-fixture");
                    }
                crate::generated::FileDialogCancelledOrFileDialogSelectedVariant::
                    FileDialogCancelled(_) => assert!(!selected),
            }
        }
        let ServerRecord::SystemEvent(event) =
            decode_server(native[3]).expect("decode native SystemEvent")
        else {
            panic!("native SystemEvent");
        };
        assert!(matches!(
            event.event,
            crate::generated::ApplicationEvent::SettingsSettingsChanged(_)
        ));

        let bootstrap = encode_envelope(
            "Bootstrap",
            &bootstrap_payload(
                1,
                crate::generated::SCHEMA_FINGERPRINT,
                vec![object([
                    ("system_id", Value::Unsigned(u64::MAX)),
                    ("value", Value::Object(Vec::new())),
                ])],
            ),
        )
        .expect("encode bootstrap");
        assert!(decode_server(&bootstrap).is_err());

        let reply = encode_envelope(
            "IntentReply",
            &protocol_payload([
                ("correlation", Value::Unsigned(17)),
                (
                    "error",
                    object([
                        ("category", Value::Text("Busy".into())),
                        ("detail", Value::Text("already active".into())),
                    ]),
                ),
            ]),
        )
        .expect("encode reply");
        let Ok(ServerRecord::IntentReply(reply)) = decode_server(&reply) else {
            panic!("intent reply");
        };
        assert_eq!(
            reply.result.expect_err("busy reply").category,
            crate::generated::ApplicationErrorCategory::Busy
        );

        let event = encode_envelope(
            "SystemEvent",
            &protocol_payload([
                ("system_id", Value::Unsigned(19)),
                ("event_id", Value::Unsigned(23)),
                ("delivery", Value::Text("Transient".into())),
                ("value", Value::Object(Vec::new())),
            ]),
        )
        .expect("encode event");
        assert!(decode_server(&event).is_err());
    }

    #[test]
    fn generated_selected_dialog_path_decoder_enforces_reflected_byte_bounds() {
        use crate::application_codec::FromApplicationValue as _;

        let path = crate::generated::REFLECTED_FIELD_FACTS
            .iter()
            .find(|fact| {
                fact.owner == "FileDialogSelected" && fact.min_bytes != 0 && fact.max_bytes != 0
            })
            .expect("reflected selected path fact");
        let decode = |value| crate::generated::FileDialogSelected::from_application_value(value);
        assert!(decode(Value::Object(Vec::new())).is_err());
        assert!(decode(Value::Object(vec![(path.name.into(), Value::Unsigned(1),)])).is_err());
        assert!(
            decode(Value::Object(vec![(
                path.name.into(),
                Value::Text(String::new()),
            )]))
            .is_err()
        );
        assert!(
            decode(Value::Object(vec![(
                path.name.into(),
                Value::Text("x".repeat(path.max_bytes + 1)),
            )]))
            .is_err()
        );
    }

    #[test]
    fn legacy_session_records_are_not_part_of_protocol_sixteen() {
        let legacy = encode_envelope(
            "HostReset",
            &protocol_payload([("legacy_payload", Value::Object(Vec::new()))]),
        )
        .expect("encode legacy record");
        assert!(decode_server(&legacy).is_err());
    }
}
