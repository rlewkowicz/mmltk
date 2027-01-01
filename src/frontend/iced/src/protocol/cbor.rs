use std::fmt;

use crate::application_codec::{Value, ValueViolation, check_application_value};
#[cfg(test)]
use crate::generated::{MAX_ERROR_DETAIL_BYTES, MAX_SNAPSHOT_COUNT};
use crate::generated::{
    MAX_INTENT_VALUE_BYTES, MAX_INTENT_VALUE_DEPTH, MAX_INTENT_VALUE_ITEMS, MAX_OUTPUT_VALUE_BYTES,
    MAX_OUTPUT_VALUE_ITEMS, MAX_RECORD_WIRE_BYTES, ReflectedRecordPath, ServerRecordKind,
};

/// Limits shared by every branch of the structural scan for one CBOR item.
#[derive(Clone, Copy)]
struct CompleteItemBudget {
    /// Total headers allowed across the tree, including each map key.
    max_items: usize,
    /// Deepest value allowed when the root starts at depth zero.
    max_depth: usize,
}

/// Use the record byte ceiling as the item ceiling because each header takes
/// at least one byte. Generated field limits can narrow individual branches.
const PROTOCOL_ITEM_BUDGET: CompleteItemBudget = CompleteItemBudget {
    max_items: MAX_RECORD_WIRE_BYTES,
    max_depth: MAX_INTENT_VALUE_DEPTH,
};

/// Owned named record before version and payload checks.
#[derive(Debug, Clone, PartialEq)]
pub struct Envelope {
    /// Text discriminator used to select a generated record reader.
    pub kind: String,
    /// Decoded CBOR item retained for the selected reader.
    pub payload: Value,
}

/// Failure to frame, encode or validate a browser protocol message.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProtocolError(
    /// Diagnostic owned by the error after the input or scratch buffer is released.
    pub String,
);

impl fmt::Display for ProtocolError {
    /// Write the diagnostic verbatim so callers can supply the transport context.
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str(&self.0)
    }
}

impl std::error::Error for ProtocolError {}

/// Collect fields into an owned object in iteration order. Duplicate keys are
/// retained for the protocol validator to report.
pub fn object<K: Into<String>>(fields: impl IntoIterator<Item = (K, Value)>) -> Value {
    Value::Object(
        fields
            .into_iter()
            .map(|(key, value)| (key.into(), value))
            .collect(),
    )
}

/// Decode one unframed workspace metadata item. The packet must be nonempty,
/// fit `maximum` bytes and contain no trailing data. Scalar and nesting checks
/// apply before the caller projects the result into the generated metadata type.
#[cfg(any(target_arch = "wasm32", test))]
pub(crate) fn decode_graphics_value(bytes: &[u8], maximum: usize) -> Result<Value, ProtocolError> {
    if bytes.is_empty() || bytes.len() > maximum {
        return Err(ProtocolError("invalid graphics metadata extent".into()));
    }
    let mut cursor = 0;
    let value = decode_value(bytes, &mut cursor, MAX_INTENT_VALUE_DEPTH, 0)?;
    if cursor != bytes.len() {
        return Err(ProtocolError("trailing graphics metadata bytes".into()));
    }
    // The admitted packet bounds every leaf and collection. decode_value has
    // already checked nesting, canonical scalars, UTF-8 and map key uniqueness.
    Ok(value)
}

/// Count retained allocations in a decoded metadata tree. Each string, key,
/// byte buffer and collection with nonzero capacity contributes one.
#[cfg(any(target_arch = "wasm32", test))]
pub(crate) fn graphics_value_allocations(value: &Value) -> usize {
    match value {
        Value::Text(text) => usize::from(text.capacity() != 0),
        Value::Bytes(bytes) => usize::from(bytes.capacity() != 0),
        Value::Array(items) => {
            usize::from(items.capacity() != 0)
                + items.iter().map(graphics_value_allocations).sum::<usize>()
        }
        Value::Object(fields) => {
            usize::from(fields.capacity() != 0)
                + fields
                    .iter()
                    .map(|(key, child)| {
                        usize::from(key.capacity() != 0) + graphics_value_allocations(child)
                    })
                    .sum::<usize>()
        }
        Value::Null | Value::Bool(_) | Value::Signed(_) | Value::Unsigned(_) | Value::Float(_) => 0,
    }
}

/// Return a two-entry CBOR map with `kind` first and `payload` second.
/// Measure before allocating and reject overflow, excessive payload nesting,
/// non-finite floats and oversized records. The caller supplies a valid kind.
pub fn encode_envelope(kind: &str, payload: &Value) -> Result<Vec<u8>, ProtocolError> {
    let size = checked_size(1, checked_size(5, head_len(kind.len() as u64))?)?;
    let size = checked_size(size, kind.len())?;
    let size = checked_size(size, 8)?;
    let size = checked_size(size, encoded_len(payload)?)?;
    check_record_size(size)?;
    let mut output = Vec::with_capacity(size);
    head(5, 2, &mut output);
    encode_text_item("kind", &mut output);
    encode_text_item(kind, &mut output);
    encode_text_item("payload", &mut output);
    encode_value(payload, &mut output)?;
    Ok(output)
}

/// Reject a complete encoded record larger than the generated byte ceiling.
fn check_record_size(size: usize) -> Result<(), ProtocolError> {
    if size > MAX_RECORD_WIRE_BYTES {
        return Err(ProtocolError(
            "CBOR envelope exceeds protocol byte limit".into(),
        ));
    }
    Ok(())
}

#[cfg(test)]
pub(super) fn decode_compact_interaction(
    bytes: &[u8],
) -> Result<Option<crate::generated::Interaction>, ProtocolError> {
    if bytes.first() != Some(&0x82) {
        return Ok(None);
    }
    check_record_size(bytes.len())?;
    let mut cursor = 1;
    let mut argument = |major: u8| {
        let head = take(bytes, &mut cursor, 1)?[0];
        if head >> 5 != major {
            return Err(ProtocolError("invalid compact interaction field".into()));
        }
        length(head & 31, bytes, &mut cursor)
    };
    let endpoint_id = crate::generated::interaction_endpoint(argument(0)?)
        .ok_or_else(|| ProtocolError("unknown interaction opcode".into()))?;
    let size = argument(2)?;
    let data = take(bytes, &mut cursor, size)?;
    if cursor != bytes.len() || data.len() > MAX_INTENT_VALUE_BYTES {
        return Err(ProtocolError("invalid compact interaction".into()));
    }
    // Native endpoints own their schemas. Capture requires one bounded CBOR item.
    let mut cursor = 0;
    let value = decode_value(data, &mut cursor, MAX_INTENT_VALUE_DEPTH, 0)?;
    if cursor != data.len() {
        return Err(ProtocolError("trailing compact interaction bytes".into()));
    }
    validate_client_dynamic_value(&value)?;
    Ok(Some(crate::generated::Interaction {
        endpoint_id,
        value: crate::application_codec::ByteBuffer(data.to_vec()),
    }))
}

/// Read one complete named envelope. Reject malformed framing, unsupported
/// values and budget violations before typed decoding.
pub fn decode_envelope(bytes: &[u8]) -> Result<Envelope, ProtocolError> {
    // Normalize compact records only for envelope inspection in tests.
    #[cfg(test)]
    if let Some(record) = decode_compact_interaction(bytes)? {
        return Ok(Envelope {
            kind: crate::generated::Interaction::CLIENT_KIND.into(),
            payload: record.client_value(),
        });
    }
    decode_named_envelope(bytes)
}

/// Preflight the bytes before allocating the value tree, then require exactly
/// `kind` followed by `payload`. Reject malformed CBOR or any remaining bytes.
pub(super) fn decode_named_envelope(bytes: &[u8]) -> Result<Envelope, ProtocolError> {
    check_record_size(bytes.len())?;
    preflight_protocol_record(bytes)?;
    let mut cursor = 0;
    let value = decode_value(bytes, &mut cursor, MAX_INTENT_VALUE_DEPTH, 0)?;
    if cursor != bytes.len() {
        return Err(ProtocolError("trailing CBOR bytes".into()));
    }
    let Value::Object(mut fields) = value else {
        return Err(ProtocolError("envelope must be a map".into()));
    };
    if fields.len() != 2 || fields[0].0 != "kind" || fields[1].0 != "payload" {
        return Err(ProtocolError("envelope fields are invalid".into()));
    }
    let payload = fields.pop().expect("validated payload").1;
    let Value::Text(kind) = fields.pop().expect("validated kind").1 else {
        return Err(ProtocolError("envelope kind must be text".into()));
    };
    Ok(Envelope { kind, payload })
}

/// Require the length of the kind text to fit in its initial byte. Scan the
/// record with generated field limits or fallback bounds for an unknown kind.
/// The server decoder checks the version before rejecting an unknown kind.
fn preflight_protocol_record(bytes: &[u8]) -> Result<(), ProtocolError> {
    /// Two-entry map header followed by the encoded `kind` key.
    const KIND_PREFIX: &[u8] = &[0xa2, 0x64, b'k', b'i', b'n', b'd'];
    if !bytes.starts_with(KIND_PREFIX) {
        return Err(ProtocolError(
            "browser protocol envelope prefix is invalid".into(),
        ));
    }
    let kind_head = *bytes
        .get(KIND_PREFIX.len())
        .ok_or_else(|| ProtocolError("truncated browser protocol record kind".into()))?;
    let kind_length = usize::from(kind_head & 0x1f);
    if kind_head >> 5 != 3 || kind_length > 23 {
        return Err(ProtocolError(
            "browser protocol record kind is invalid".into(),
        ));
    }
    let kind = bytes
        .get(KIND_PREFIX.len() + 1..KIND_PREFIX.len() + 1 + kind_length)
        .ok_or_else(|| ProtocolError("truncated browser protocol record kind".into()))?;
    let root = ReflectedRecordPath::Envelope(ServerRecordKind::parse(kind));
    ciborium_walk_complete_item(bytes, PROTOCOL_ITEM_BUDGET, root)
}

/// Require exactly one item under `budget`, starting at the supplied reflected
/// path. An unread suffix fails even if the first item was well formed.
fn ciborium_walk_complete_item(
    bytes: &[u8],
    budget: CompleteItemBudget,
    path: ReflectedRecordPath,
) -> Result<(), ProtocolError> {
    let mut decoder = ciborium_ll::Decoder::from(bytes);
    let mut items = 0_usize;
    ciborium_walk_item(bytes, &mut decoder, budget, &mut items, 0, path)?;
    if decoder.offset() != bytes.len() {
        return Err(ProtocolError("trailing CBOR bytes".into()));
    }
    Ok(())
}

/// Advance the decoder over one subtree, charging each header to `items`.
/// Use the original key bytes to select each child path. Reject excessive
/// depth, oversized leaves or containers, and unsupported or truncated items
/// without building a value tree.
fn ciborium_walk_item(
    bytes: &[u8],
    decoder: &mut ciborium_ll::Decoder<&[u8]>,
    budget: CompleteItemBudget,
    items: &mut usize,
    depth: usize,
    path: ReflectedRecordPath,
) -> Result<(), ProtocolError> {
    use ciborium_ll::{Header, simple};

    if depth > budget.max_depth {
        return Err(ProtocolError("CBOR nesting limit".into()));
    }
    if *items >= budget.max_items {
        return Err(ProtocolError("CBOR item limit".into()));
    }
    *items += 1;
    let header = decoder
        .pull()
        .map_err(|error| ProtocolError(format!("invalid CBOR item: {error:?}")))?;
    match header {
        Header::Positive(_) | Header::Negative(_) => Ok(()),
        Header::Float(value) if value.is_finite() => Ok(()),
        Header::Simple(simple::FALSE | simple::TRUE | simple::NULL) => Ok(()),
        Header::Bytes(Some(length)) => {
            if length > path.max_leaf_bytes() {
                return Err(ProtocolError(
                    "browser protocol value exceeds byte limit".into(),
                ));
            }
            let mut segments = decoder.bytes(Some(length));
            while let Some(mut segment) = segments
                .pull()
                .map_err(|error| ProtocolError(format!("invalid CBOR bytes: {error:?}")))?
            {
                let mut scratch = [0_u8; 256];
                while segment
                    .pull(&mut scratch)
                    .map_err(|error| ProtocolError(format!("truncated CBOR bytes: {error:?}")))?
                    .is_some()
                {}
            }
            Ok(())
        }
        Header::Text(Some(length)) => {
            if length > path.max_leaf_bytes() {
                return Err(ProtocolError(
                    "browser protocol value exceeds byte limit".into(),
                ));
            }
            consume_ciborium_text(decoder, length, "text")?;
            Ok(())
        }
        Header::Array(Some(count)) => {
            if count > path.max_collection_items() {
                return Err(ProtocolError(
                    "browser protocol array exceeds item limit".into(),
                ));
            }
            let child_path = path.array_child();
            for _ in 0..count {
                ciborium_walk_item(bytes, decoder, budget, items, depth + 1, child_path)?;
            }
            Ok(())
        }
        Header::Map(Some(count)) => {
            if count > path.max_collection_items() {
                return Err(ProtocolError(
                    "browser protocol map exceeds item limit".into(),
                ));
            }
            for _ in 0..count {
                if *items >= budget.max_items {
                    return Err(ProtocolError("CBOR item limit".into()));
                }
                *items += 1;
                let key_header = decoder
                    .pull()
                    .map_err(|error| ProtocolError(format!("invalid CBOR map key: {error:?}")))?;
                let Header::Text(Some(length)) = key_header else {
                    return Err(ProtocolError("CBOR map key is not definite text".into()));
                };
                if length > path.max_key_bytes() {
                    return Err(ProtocolError(
                        "browser protocol map key exceeds byte limit".into(),
                    ));
                }
                let key_offset = decoder.offset();
                consume_ciborium_text(decoder, length, "map key")?;
                let key_end = key_offset
                    .checked_add(length)
                    .ok_or_else(|| ProtocolError("CBOR map key length overflow".into()))?;
                let key = bytes
                    .get(key_offset..key_end)
                    .ok_or_else(|| ProtocolError("truncated CBOR map key".into()))?;
                ciborium_walk_item(
                    bytes,
                    decoder,
                    budget,
                    items,
                    depth + 1,
                    path.map_child(key),
                )?;
            }
            Ok(())
        }
        Header::Float(_)
        | Header::Simple(_)
        | Header::Bytes(None)
        | Header::Text(None)
        | Header::Array(None)
        | Header::Map(None)
        | Header::Tag(_)
        | Header::Break => Err(ProtocolError("unsupported CBOR item".into())),
    }
}

/// Consume `length` bytes of definite text in bounded chunks, checking UTF-8.
/// Use `context` to distinguish a bad key from a bad text value.
fn consume_ciborium_text(
    decoder: &mut ciborium_ll::Decoder<&[u8]>,
    length: usize,
    context: &str,
) -> Result<(), ProtocolError> {
    let mut segments = decoder.text(Some(length));
    while let Some(mut segment) = segments
        .pull()
        .map_err(|error| ProtocolError(format!("invalid CBOR {context}: {error:?}")))?
    {
        let mut scratch = [0_u8; 256];
        while segment
            .pull(&mut scratch)
            .map_err(|error| ProtocolError(format!("truncated CBOR {context}: {error:?}")))?
            .is_some()
        {}
    }
    Ok(())
}

/// Append a CBOR item to `output` using definite lengths and minimal scalar widths.
/// Callers own size and depth checks. A non-finite float can leave a partial item.
pub fn encode_value(value: &Value, output: &mut Vec<u8>) -> Result<(), ProtocolError> {
    match value {
        Value::Null => output.push(0xf6),
        Value::Bool(false) => output.push(0xf4),
        Value::Bool(true) => output.push(0xf5),
        Value::Signed(value) => {
            if *value >= 0 {
                head(0, *value as u64, output);
            } else {
                head(1, value.unsigned_abs() - 1, output);
            }
        }
        Value::Unsigned(value) => head(0, *value, output),
        Value::Float(value) => {
            let (head, bits, size) = float_encoding(*value)?;
            output.push(head);
            output.extend_from_slice(&bits.to_be_bytes()[8 - size..]);
        }
        Value::Text(text) => {
            head(3, text.len() as u64, output);
            output.extend(text.as_bytes());
        }
        Value::Bytes(bytes) => {
            head(2, bytes.len() as u64, output);
            output.extend(bytes);
        }
        Value::Array(values) => {
            encode_value_array(values, output)?;
        }
        Value::Object(fields) => {
            encode_value_object(fields, output)?;
        }
    }
    Ok(())
}

/// Check the dynamic part of one outgoing intent field against the input limits.
pub(crate) fn validate_client_dynamic_value(value: &Value) -> Result<(), ProtocolError> {
    validate_dynamic_value(
        value,
        MAX_INTENT_VALUE_BYTES,
        MAX_INTENT_VALUE_ITEMS,
        MAX_INTENT_VALUE_DEPTH,
    )
}

/// Apply the output limits to a snapshot, event or successful reply value
/// before its typed projection.
pub(crate) fn validate_server_dynamic_value(value: &Value) -> Result<(), ProtocolError> {
    validate_dynamic_value(
        value,
        MAX_OUTPUT_VALUE_BYTES,
        MAX_OUTPUT_VALUE_ITEMS,
        MAX_INTENT_VALUE_DEPTH,
    )
}

/// Translate the first recursive value violation into a protocol diagnostic.
/// Byte limits apply per key or leaf and item limits per collection. Check
/// duplicate keys even for objects constructed directly in Rust.
fn validate_dynamic_value(
    value: &Value,
    max_bytes: usize,
    max_items: usize,
    max_depth: usize,
) -> Result<(), ProtocolError> {
    check_application_value(value, max_bytes, max_items, max_depth, true).map_err(|error| {
        ProtocolError(
            match error {
                ValueViolation::Depth => "dynamic value exceeds nesting limit",
                ValueViolation::Text => "dynamic text exceeds byte limit",
                ValueViolation::Bytes => "dynamic bytes exceed byte limit",
                ValueViolation::Array => "dynamic array exceeds item limit",
                ValueViolation::Object => "dynamic object exceeds item limit",
                ValueViolation::Key => "dynamic object key exceeds byte limit",
                ValueViolation::Duplicate => "dynamic object has duplicate key",
                ValueViolation::NonFinite => "dynamic value has non-finite float",
            }
            .into(),
        )
    })
}

/// Emit the array count and append elements in order, stopping at the first error.
fn encode_value_array(values: &[Value], output: &mut Vec<u8>) -> Result<(), ProtocolError> {
    head(4, values.len() as u64, output);
    for value in values {
        encode_value(value, output)?;
    }
    Ok(())
}

/// Write a definite map in caller order, measuring each text key in UTF-8 bytes.
/// A child encoding failure leaves the preceding fields in `output`.
fn encode_value_object(
    fields: &[(String, Value)],
    output: &mut Vec<u8>,
) -> Result<(), ProtocolError> {
    head(5, fields.len() as u64, output);
    for (key, value) in fields {
        head(3, key.len() as u64, output);
        output.extend(key.as_bytes());
        encode_value(value, output)?;
    }
    Ok(())
}

/// Compute the exact encoded byte count of one value without allocating a buffer.
/// Reject excessive nesting, non-finite floats and size overflow. Callers compare
/// the result with their own byte budget.
pub fn encoded_len(value: &Value) -> Result<usize, ProtocolError> {
    measure_value(value, MAX_INTENT_VALUE_DEPTH, 0)
}

/// Add headers, map keys and child sizes with checked arithmetic. Count the
/// root at depth zero and reject descendants beyond `max_depth`.
fn measure_value(value: &Value, max_depth: usize, depth: usize) -> Result<usize, ProtocolError> {
    if depth > max_depth {
        return Err(ProtocolError("CBOR nesting limit".into()));
    }
    match value {
        Value::Null | Value::Bool(_) => Ok(1),
        Value::Signed(value) if *value >= 0 => Ok(head_len(*value as u64)),
        Value::Signed(value) => Ok(head_len(value.unsigned_abs() - 1)),
        Value::Unsigned(value) => Ok(head_len(*value)),
        Value::Float(value) => float_encoding(*value).map(|(_, _, size)| 1 + size),
        Value::Text(value) => checked_size(head_len(value.len() as u64), value.len()),
        Value::Bytes(value) => checked_size(head_len(value.len() as u64), value.len()),
        Value::Array(values) => values
            .iter()
            .try_fold(head_len(values.len() as u64), |size, value| {
                checked_size(size, measure_value(value, max_depth, depth + 1)?)
            }),
        Value::Object(fields) => {
            fields
                .iter()
                .try_fold(head_len(fields.len() as u64), |size, (key, value)| {
                    let size = checked_size(size, head_len(key.len() as u64))?;
                    let size = checked_size(size, key.len())?;
                    checked_size(size, measure_value(value, max_depth, depth + 1)?)
                })
        }
    }
}

/// Choose the shortest width that round-trips a finite float exactly.
/// Return the CBOR initial byte, right-aligned bits and payload width in bytes.
fn float_encoding(value: f64) -> Result<(u8, u64, usize), ProtocolError> {
    if !value.is_finite() {
        return Err(ProtocolError("non-finite float".into()));
    }
    let single = value as f32;
    if f64::from(single) != value {
        return Ok((0xfb, value.to_bits(), 8));
    }
    let half = f32_to_half(single);
    if half_to_f32(half) == single {
        Ok((0xf9, u64::from(half), 2))
    } else {
        Ok((0xfa, u64::from(single.to_bits()), 4))
    }
}

/// Add two encoded byte counts or report overflow before reserving storage.
fn checked_size(left: usize, right: usize) -> Result<usize, ProtocolError> {
    left.checked_add(right)
        .ok_or_else(|| ProtocolError("CBOR size overflow".into()))
}

/// Return the additional information bits and number of following bytes
/// needed for the shortest unsigned CBOR argument.
fn head_encoding(value: u64) -> (u8, usize) {
    match value {
        0..=23 => (value as u8, 0),
        24..=0xff => (24, 1),
        0x100..=0xffff => (25, 2),
        0x1_0000..=0xffff_ffff => (26, 4),
        _ => (27, 8),
    }
}

/// Count the initial byte and any argument bytes for an integer or length.
pub(crate) fn head_len(value: u64) -> usize {
    1 + head_encoding(value).1
}

/// Append a definite text header and the original UTF-8 bytes.
pub(crate) fn encode_text_item(value: &str, output: &mut Vec<u8>) {
    head(3, value.len() as u64, output);
    output.extend_from_slice(value.as_bytes());
}

/// Combine the three-bit major type with the shortest argument encoding,
/// then append any extra argument bytes in big-endian order.
pub(crate) fn head(major: u8, value: u64, output: &mut Vec<u8>) {
    let (additional, size) = head_encoding(value);
    output.push((major << 5) | additional);
    output.extend_from_slice(&value.to_be_bytes()[8 - size..]);
}

/// Read one owned value at `cursor`, leaving any suffix to the caller.
///
/// Require minimal scalar widths, definite lengths, valid UTF-8 and unique
/// text keys. Reject excess depth, overflow and unsupported or truncated
/// items. Check a duplicate key before reading its value. A failed read can
/// advance the cursor through part of the item.
fn decode_value(
    bytes: &[u8],
    cursor: &mut usize,
    max_depth: usize,
    depth: usize,
) -> Result<Value, ProtocolError> {
    if depth > max_depth {
        return Err(ProtocolError("CBOR nesting limit".into()));
    }
    let first = *bytes
        .get(*cursor)
        .ok_or_else(|| ProtocolError("truncated CBOR".into()))?;
    *cursor += 1;
    let major = first >> 5;
    if major == 7 {
        return match first & 31 {
            20 => Ok(Value::Bool(false)),
            21 => Ok(Value::Bool(true)),
            22 => Ok(Value::Null),
            25 => float(f64::from(half_to_f32(u16::from_be_bytes(
                take(bytes, cursor, 2)?.try_into().expect("fixed half"),
            )))),
            26 => {
                let value = f32::from_bits(u32::from_be_bytes(
                    take(bytes, cursor, 4)?.try_into().expect("fixed float"),
                ));
                if half_to_f32(f32_to_half(value)) == value {
                    return Err(ProtocolError("nonminimal CBOR float".into()));
                }
                float(f64::from(value))
            }
            27 => {
                let value = f64::from_bits(u64::from_be_bytes(
                    take(bytes, cursor, 8)?.try_into().expect("fixed float"),
                ));
                if f64::from(value as f32) == value {
                    return Err(ProtocolError("nonminimal CBOR float".into()));
                }
                float(value)
            }
            _ => Err(ProtocolError("unsupported CBOR simple value".into())),
        };
    }
    let value = length(first & 31, bytes, cursor)?;
    match major {
        0 => Ok(Value::Unsigned(value)),
        1 if value <= i64::MAX as u64 => Ok(Value::Signed(-1_i64 - value as i64)),
        1 => Err(ProtocolError("negative integer overflow".into())),
        2 => Ok(Value::Bytes(take(bytes, cursor, value)?.to_vec())),
        3 => Ok(Value::Text(
            std::str::from_utf8(take(bytes, cursor, value)?)
                .map_err(|_| ProtocolError("invalid UTF-8 text".into()))?
                .into(),
        )),
        4 => {
            let count = usize::try_from(value)
                .map_err(|_| ProtocolError("CBOR item count overflow".into()))?;
            if count > bytes.len().saturating_sub(*cursor) {
                return Err(ProtocolError("truncated CBOR array".into()));
            }
            let mut values = Vec::with_capacity(count);
            for _ in 0..count {
                values.push(decode_value(bytes, cursor, max_depth, depth + 1)?);
            }
            Ok(Value::Array(values))
        }
        5 => {
            let count = usize::try_from(value)
                .map_err(|_| ProtocolError("CBOR item count overflow".into()))?;
            if count > bytes.len().saturating_sub(*cursor) / 2 {
                return Err(ProtocolError("truncated CBOR map".into()));
            }
            let mut fields = Vec::with_capacity(count);
            for _ in 0..count {
                let Value::Text(key) = decode_value(bytes, cursor, max_depth, depth + 1)? else {
                    return Err(ProtocolError("CBOR map key is not text".into()));
                };
                if fields.iter().any(|(known, _)| known == &key) {
                    return Err(ProtocolError("duplicate CBOR map key".into()));
                }
                fields.push((key, decode_value(bytes, cursor, max_depth, depth + 1)?));
            }
            Ok(Value::Object(fields))
        }
        _ => Err(ProtocolError("unsupported CBOR major type".into())),
    }
}

/// Wrap a decoded float only if it is finite.
fn float(value: f64) -> Result<Value, ProtocolError> {
    value
        .is_finite()
        .then_some(Value::Float(value))
        .ok_or_else(|| ProtocolError("non-finite float".into()))
}

/// Expand a binary16 bit pattern to `f32`, including signed zero and subnormals.
fn half_to_f32(bits: u16) -> f32 {
    let sign = u32::from(bits & 0x8000) << 16;
    let exponent = u32::from((bits >> 10) & 0x1f);
    let fraction = u32::from(bits & 0x03ff);
    let raw = match exponent {
        0 if fraction == 0 => sign,
        0 => {
            let mut fraction = fraction;
            let mut exponent = -14_i32;
            while fraction & 0x400 == 0 {
                fraction <<= 1;
                exponent -= 1;
            }
            sign | (u32::try_from(exponent + 127).expect("half exponent") << 23)
                | ((fraction & 0x3ff) << 13)
        }
        31 => sign | 0x7f80_0000 | (fraction << 13),
        _ => sign | ((exponent + 112) << 23) | (fraction << 13),
    };
    f32::from_bits(raw)
}

/// Produce candidate binary16 bits for a width check. Callers expand them
/// again to determine whether the original value is exactly representable.
fn f32_to_half(value: f32) -> u16 {
    let bits = value.to_bits();
    let sign = u16::try_from((bits >> 16) & 0x8000).expect("half sign");
    let exponent = i32::try_from((bits >> 23) & 0xff).expect("f32 exponent") - 127 + 15;
    let fraction = bits & 0x7f_ffff;
    if exponent <= 0 {
        if exponent < -10 {
            return sign;
        }
        let mantissa = (fraction | 0x80_0000) >> u32::try_from(13 - exponent).expect("half shift");
        return sign | u16::try_from((mantissa + 1) >> 1).expect("half fraction");
    }
    if exponent >= 31 {
        return sign | 0x7c00;
    }
    sign | (u16::try_from(exponent).expect("half exponent") << 10)
        | u16::try_from((fraction + 0x1000) >> 13).expect("half fraction")
}

/// Decode an unsigned argument from the initial byte's low bits and any
/// following bytes at `cursor`. Reject reserved, indefinite or overlong forms.
fn length(additional: u8, bytes: &[u8], cursor: &mut usize) -> Result<u64, ProtocolError> {
    let width = match additional {
        0..=23 => return Ok(additional as u64),
        24 => 1,
        25 => 2,
        26 => 4,
        27 => 8,
        _ => return Err(ProtocolError("indefinite CBOR is forbidden".into())),
    };
    let raw = take(bytes, cursor, width)?;
    let mut value = 0;
    for byte in raw {
        value = (value << 8) | u64::from(*byte);
    }
    if head_encoding(value).0 != additional {
        return Err(ProtocolError("nonminimal CBOR integer".into()));
    }
    Ok(value)
}

/// Borrow `length` bytes starting at `cursor`. Advance only if the range
/// fits the platform index type and lies entirely within `bytes`.
fn take<'a>(bytes: &'a [u8], cursor: &mut usize, length: u64) -> Result<&'a [u8], ProtocolError> {
    let length =
        usize::try_from(length).map_err(|_| ProtocolError("CBOR length overflow".into()))?;
    let end = cursor
        .checked_add(length)
        .ok_or_else(|| ProtocolError("CBOR length overflow".into()))?;
    let result = bytes
        .get(*cursor..end)
        .ok_or_else(|| ProtocolError("truncated CBOR".into()))?;
    *cursor = end;
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn accepts_ciborium_reader<R: ciborium_io::Read>(_reader: R) {}

    #[test]
    fn envelope_round_trip_preserves_large_bytes() {
        let payload = object([
            (
                "bytes",
                Value::Bytes((0..4096).map(|value| value as u8).collect()),
            ),
            ("value", Value::Signed(-7)),
        ]);
        let encoded = encode_envelope("Bootstrap", &payload).expect("encode");
        assert_eq!(
            decode_envelope(&encoded).expect("decode"),
            Envelope {
                kind: "Bootstrap".into(),
                payload
            }
        );
    }

    #[test]
    fn rejects_duplicate_and_malformed_fields() {
        accepts_ciborium_reader(&[0xa0][..]);
        assert!(
            decode_envelope(&[
                0xa2, 0x64, b'k', b'i', b'n', b'd', 0x61, b'x', 0x64, b'k', b'i', b'n', b'd', 0x61,
                b'y'
            ])
            .is_err()
        );
        assert!(decode_envelope(&[0xbf]).is_err());
        assert!(
            decode_envelope(&[
                0xa2, 0x67, b'p', b'a', b'y', b'l', b'o', b'a', b'd', 0xf6, 0x64, b'k', b'i', b'n',
                b'd', 0x61, b'x'
            ])
            .is_err()
        );
    }

    #[test]
    fn graphics_decode_enforces_wire_bounds_and_canonical_values() {
        let limit = crate::generated::WORKSPACE_METADATA_BYTE_CAPACITY;
        let decode = |bytes: &[u8]| decode_graphics_value(bytes, limit);
        let mut packet = Vec::with_capacity(limit + 1);
        let payload_len = limit - head_len(limit as u64);
        head(2, payload_len as u64, &mut packet);
        let header_len = packet.len();
        packet.resize(header_len + payload_len, 0x5a);
        assert_eq!(packet.len(), limit);
        let Value::Bytes(decoded) = decode(&packet).unwrap() else {
            panic!("expected the complete graphics byte string");
        };
        assert_eq!(decoded.as_slice(), &packet[header_len..]);
        packet.push(0);
        assert_eq!(
            decode(&packet).unwrap_err().0,
            "invalid graphics metadata extent"
        );

        let mut nested = vec![0x81; MAX_INTENT_VALUE_DEPTH];
        nested.push(0xf6);
        assert!(decode(&nested).is_ok());
        nested[MAX_INTENT_VALUE_DEPTH] = 0x81;
        nested.push(0xf6);
        assert_eq!(decode(&nested).unwrap_err().0, "CBOR nesting limit");

        for (bytes, error) in [
            (&[][..], "invalid graphics metadata extent"),
            (&[0x81, 0x82, 0xf6], "truncated CBOR array"),
            (&[0x81, 0xa1, 0x61, b'k'], "truncated CBOR"),
            (&[0x81, 0x42, 0], "truncated CBOR"),
            (&[0x81, 0x61, 0xff], "invalid UTF-8 text"),
            (
                &[0x81, 0xa2, 0x61, b'x', 0, 0x61, b'x', 0xff],
                "duplicate CBOR map key",
            ),
            (&[0x81, 0x18, 0x01], "nonminimal CBOR integer"),
            (&[0x81, 0xfa, 0x3f, 0x80, 0, 0], "nonminimal CBOR float"),
            (&[0x81, 0xf9, 0x7c, 0], "non-finite float"),
            (&[0x81, 0xf9, 0x7e, 0], "non-finite float"),
            (&[0x81, 0xf6, 0], "trailing graphics metadata bytes"),
        ] {
            assert_eq!(decode(bytes).unwrap_err().0, error, "{bytes:x?}");
        }
    }

    #[test]
    fn owned_map_keys_preserve_error_precedence_and_cursor() {
        for (bytes, message, expected_cursor) in [
            (&[0xa1, 0x01, 0xff][..], "CBOR map key is not text", 2),
            (&[0xa1, 0x61, 0xff, 0xff][..], "invalid UTF-8 text", 3),
            (
                &[0xa1, 0x81, 0xff, 0xff][..],
                "unsupported CBOR simple value",
                3,
            ),
            (
                &[0xa2, 0x61, b'x', 0x00, 0x61, b'x', 0xff][..],
                "duplicate CBOR map key",
                6,
            ),
        ] {
            let mut cursor = 0;
            let error = decode_value(bytes, &mut cursor, MAX_INTENT_VALUE_DEPTH, 0).unwrap_err();
            assert_eq!(error.0, message);
            assert_eq!(cursor, expected_cursor);
        }
        for size in [0, 31, 65535, 65536, 65537] {
            let key = "x".repeat(size);
            let source = Value::Object(vec![(key, Value::Text("owned value".into()))]);
            let mut encoded = Vec::new();
            encode_value(&source, &mut encoded).unwrap();
            let mut cursor = 0;
            let decoded = decode_value(&encoded, &mut cursor, MAX_INTENT_VALUE_DEPTH, 0).unwrap();
            assert_eq!(cursor, encoded.len());
            encoded.fill(0);
            assert_eq!(decoded, source);
        }
    }

    #[test]
    fn numeric_widths_agree_with_canonical_heads_and_exact_subnormals() {
        for (value, width) in [
            (23, 1),
            (24, 2),
            (255, 2),
            (256, 3),
            (65535, 3),
            (65536, 5),
            (u64::from(u32::MAX), 5),
            (1_u64 << 32, 9),
            (u64::MAX, 9),
        ] {
            let mut bytes = Vec::new();
            head(0, value, &mut bytes);
            assert_eq!(bytes.len(), width);
            assert_eq!(encoded_len(&Value::Unsigned(value)).unwrap(), width);
        }
        for (value, expected) in [
            (0.0, [0xf9, 0x00, 0x00]),
            (-0.0, [0xf9, 0x80, 0x00]),
            (2_f64.powi(-24), [0xf9, 0x00, 0x01]),
            (-2_f64.powi(-15), [0xf9, 0x82, 0x00]),
        ] {
            let mut bytes = Vec::new();
            encode_value(&Value::Float(value), &mut bytes).unwrap();
            assert_eq!(bytes, expected);
            assert_eq!(encoded_len(&Value::Float(value)).unwrap(), expected.len());
        }
        for (value, size) in [(2_f64.powi(-25), 5), (f64::from_bits(1), 9)] {
            let mut bytes = Vec::new();
            encode_value(&Value::Float(value), &mut bytes).unwrap();
            assert_eq!(bytes.len(), size);
            assert_eq!(encoded_len(&Value::Float(value)).unwrap(), size);
        }
    }

    #[test]
    fn rejects_nonminimal_float_width() {
        // 1.0 is exactly representable as half precision, so a float32
        // payload is outside the protocol's shortest-lossless dialect.
        let mut cursor = 0;
        assert!(
            decode_value(
                &[0xfa, 0x3f, 0x80, 0x00, 0x00],
                &mut cursor,
                MAX_INTENT_VALUE_DEPTH,
                0,
            )
            .is_err()
        );
    }

    #[test]
    fn integer_destination_interpretation_is_checked() {
        assert_eq!(Value::Unsigned(5).integer_i64(), Some(5));
        assert_eq!(Value::Signed(5).integer_u64(), Some(5));
        assert_eq!(Value::Signed(-1).integer_u64(), None);
        assert_eq!(Value::Unsigned(u64::MAX).integer_i64(), None);
    }

    #[test]
    fn protocol_fourteen_preflight_routes_reflected_field_limits() {
        let oversized_snapshot = object([
            ("system_id", Value::Unsigned(1)),
            ("value", Value::Text("x".repeat(MAX_OUTPUT_VALUE_BYTES + 1))),
        ]);
        let payload = object([
            (
                "protocol_version",
                Value::Unsigned(crate::generated::BROWSER_PROTOCOL_VERSION),
            ),
            (
                "schema_fingerprint",
                Value::Array(vec![Value::Unsigned(1), Value::Unsigned(2)]),
            ),
            ("snapshots", Value::Array(vec![oversized_snapshot])),
        ]);
        let encoded = encode_envelope("Bootstrap", &payload).expect("trusted snapshot fixture");
        assert!(preflight_protocol_record(&encoded).is_err());

        let snapshot = object([("system_id", Value::Unsigned(1)), ("value", Value::Null)]);
        let payload = object([
            (
                "protocol_version",
                Value::Unsigned(crate::generated::BROWSER_PROTOCOL_VERSION),
            ),
            (
                "schema_fingerprint",
                Value::Array(vec![Value::Unsigned(1), Value::Unsigned(2)]),
            ),
            (
                "snapshots",
                Value::Array(vec![snapshot; MAX_SNAPSHOT_COUNT + 1]),
            ),
        ]);
        let encoded = encode_envelope("Bootstrap", &payload).expect("trusted snapshot fixture");
        assert!(preflight_protocol_record(&encoded).is_err());

        let error = object([
            ("category", Value::Text("Failed".into())),
            (
                "detail",
                Value::Text("x".repeat(MAX_ERROR_DETAIL_BYTES + 1)),
            ),
        ]);
        let payload = object([
            (
                "protocol_version",
                Value::Unsigned(crate::generated::BROWSER_PROTOCOL_VERSION),
            ),
            ("correlation", Value::Unsigned(1)),
            ("result", Value::Null),
            ("error", error),
        ]);
        let encoded = encode_envelope("IntentReply", &payload).expect("trusted reply fixture");
        assert!(preflight_protocol_record(&encoded).is_err());
    }

    #[test]
    fn preflight_checks_advertised_shapes_before_reading_payloads() {
        let oversized = |kind: &str, key: &str, major, count| {
            let mut bytes = encode_envelope(kind, &object([(key, Value::Null)])).unwrap();
            assert_eq!(bytes.pop(), Some(0xf6));
            head(major, count, &mut bytes);
            preflight_protocol_record(&bytes).unwrap_err().0
        };
        assert_eq!(
            oversized("Bootstrap", "schema_fingerprint", 4, 3),
            "browser protocol array exceeds item limit"
        );
        assert_eq!(
            oversized("Bootstrap", "snapshots", 4, 33),
            "browser protocol array exceeds item limit"
        );
        for (kind, key, cap) in [
            ("SystemEvent", "value", MAX_OUTPUT_VALUE_BYTES),
            ("IntentReply", "result", MAX_OUTPUT_VALUE_BYTES),
            ("Unknown", "value", MAX_INTENT_VALUE_BYTES),
            ("Intent", "value", MAX_INTENT_VALUE_BYTES),
            ("SystemEvent", "other", MAX_INTENT_VALUE_BYTES),
        ] {
            assert_eq!(
                oversized(kind, key, 2, cap as u64 + 1),
                "browser protocol value exceeds byte limit"
            );
        }
        let nested = object([(
            "result",
            Value::Array(vec![object([("nested", Value::Null)])]),
        )]);
        let mut bytes = encode_envelope("IntentReply", &nested).unwrap();
        bytes.pop();
        head(5, 1, &mut bytes);
        head(3, MAX_OUTPUT_VALUE_BYTES as u64 + 1, &mut bytes);
        assert_eq!(
            preflight_protocol_record(&bytes).unwrap_err().0,
            "browser protocol map key exceeds byte limit"
        );
    }

    #[test]
    fn output_scene_collections_use_output_limits_without_relaxing_intents() {
        let scene = Value::Array(vec![Value::Unsigned(1); 4096]);
        assert!(validate_client_dynamic_value(&scene).is_err());
        let payload = object([
            (
                "protocol_version",
                Value::Unsigned(crate::generated::BROWSER_PROTOCOL_VERSION),
            ),
            ("system_id", Value::Unsigned(1)),
            ("event_id", Value::Unsigned(2)),
            ("delivery", Value::Text("LatestState".into())),
            ("state_revision", Value::Unsigned(7)),
            ("value", scene),
        ]);
        let encoded = encode_envelope("SystemEvent", &payload).unwrap();
        assert!(decode_envelope(&encoded).is_ok());
    }
}
