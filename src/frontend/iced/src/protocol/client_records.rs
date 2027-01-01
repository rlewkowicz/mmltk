use crate::application_codec::Value;

/// Generated request whose correlation identifies the pending operation.
pub use crate::generated::Intent;
/// Generated request member paired with its stable field ID.
pub use crate::generated::IntentField;
/// Generated endpoint and owned compact payload retained for later transmission.
pub use crate::generated::Interaction;

/// An outgoing interaction with a queue decision that stays local to the browser.
#[derive(Debug, Clone, PartialEq)]
pub struct ScheduledInteraction {
    /// Allow this arrival to replace the queue tail when both target the same endpoint.
    pub replaceable: bool,
    /// Generated request retained until the connection can send it.
    pub record: Interaction,
}

impl ScheduledInteraction {
    /// Encode only the request and propagate any framing error to the sender.
    pub fn encode(&self) -> Result<Vec<u8>, super::ProtocolError> {
        self.record.encode()
    }
}

/// Positional CBOR for a compact request. Generated implementations supply field order
/// and alternative indices from the native schema.
pub trait Compact {
    /// Append one item to `bytes`. On failure the buffer may contain a partial item.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError>;
}

/// Make room for `additional` bytes without changing the length. Reject overflow,
/// a resulting length above `limit`, or a failed allocation.
pub(crate) fn reserve(
    bytes: &mut Vec<u8>,
    additional: usize,
    limit: usize,
) -> Result<(), super::ProtocolError> {
    if bytes
        .len()
        .checked_add(additional)
        .is_none_or(|length| length > limit)
    {
        return Err(super::ProtocolError(
            "compact encoding exceeds byte capacity".into(),
        ));
    }
    bytes
        .try_reserve(additional)
        .map_err(|_| super::ProtocolError("compact encoding allocation failed".into()))
}

/// Append the shortest CBOR header for `major` and its unsigned argument `value`.
/// The payload budget must have room for a full nine-byte header even for a small value.
pub fn compact_head(
    major: u8,
    value: u64,
    bytes: &mut Vec<u8>,
) -> Result<(), super::ProtocolError> {
    reserve(bytes, 9, crate::generated::MAX_INTENT_VALUE_BYTES)?;
    super::cbor::head(major, value, bytes);
    Ok(())
}

/// Implement compact encoding for unsigned primitives that fit in a CBOR integer.
macro_rules! unsigned {
    ($($ty:ty),*) => { $(impl Compact for $ty {
        /// Write the magnitude with the shortest unsigned header.
        fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> { compact_head(0, *self as u64, bytes) }
    })* };
}
unsigned!(u8, u16, u32, u64, usize);

/// Implement compact encoding for signed primitives through the full `i64` range.
macro_rules! signed {
    ($($ty:ty),*) => { $(impl Compact for $ty {
        /// Encode a negative value as its magnitude minus one, including the minimum integer.
        fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
            let value = *self as i64;
            if value < 0 { compact_head(1, value.unsigned_abs() - 1, bytes) }
            else { compact_head(0, value as u64, bytes) }
        }
    })* };
}
signed!(i8, i16, i32, i64, isize);

impl Compact for bool {
    /// Append one CBOR true or false byte if the payload budget permits.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
        reserve(bytes, 1, crate::generated::MAX_INTENT_VALUE_BYTES)?;
        bytes.push(if *self { 0xf5 } else { 0xf4 });
        Ok(())
    }
}

impl Compact for f32 {
    /// Widen exactly so both Rust float types use the same width selection.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
        (*self as f64).compact(bytes)
    }
}

impl Compact for f64 {
    /// Reserve the largest float representation and append the shortest exact finite one.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
        reserve(bytes, 9, crate::generated::MAX_INTENT_VALUE_BYTES)?;
        super::cbor::encode_value(&Value::Float(*self), bytes)
    }
}

impl<T: Compact> Compact for Option<T> {
    /// Encode absence as null and a present value directly in the same slot.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
        match self {
            Some(value) => value.compact(bytes),
            None => {
                reserve(bytes, 1, crate::generated::MAX_INTENT_VALUE_BYTES)?;
                bytes.push(0xf6);
                Ok(())
            }
        }
    }
}

impl<T: Compact> Compact for [T] {
    /// Prefix the element count, then append each item in order until the first error.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
        compact_head(4, self.len() as u64, bytes)?;
        for item in self {
            item.compact(bytes)?;
        }
        Ok(())
    }
}

impl<T: Compact> Compact for Vec<T> {
    /// Borrow the elements for slice encoding without copying the vector.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
        self.as_slice().compact(bytes)
    }
}

impl<T: Compact, const N: usize> Compact for [T; N] {
    /// Include the fixed element count so the native reader can check the array length.
    fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), super::ProtocolError> {
        self.as_slice().compact(bytes)
    }
}

/// Return a newly allocated compact payload. Discard any partial encoding on error.
pub fn compact_bytes(value: &impl Compact) -> Result<Vec<u8>, super::ProtocolError> {
    let mut bytes = Vec::new();
    value.compact(&mut bytes)?;
    Ok(bytes)
}

/// Select the payload storage borrowed by the generated interaction encoder.
pub(crate) enum InteractionInput<'a> {
    /// Frame a queued request whose storage belongs to the record.
    Owned(
        /// Borrow the endpoint and payload together for this encoding.
        &'a Interaction,
    ),
    /// Frame a freshly encoded request directly from reusable storage.
    Borrowed(
        /// Stable endpoint ID used to look up the compact opcode.
        u64,
        /// Positional payload bytes before the byte string header is added.
        &'a [u8],
    ),
}

/// Replace `scratch` with the compact payload and `output` with the framed interaction.
/// The generated encoder maps `endpoint` to its opcode. Send `output` only on
/// success. An invalid endpoint, failed reservation or encoding error can leave
/// stale output or a partial item.
pub fn encode_compact_interaction(
    endpoint: u64,
    value: &impl Compact,
    scratch: &mut Vec<u8>,
    output: &mut Vec<u8>,
) -> Result<(), super::ProtocolError> {
    scratch.clear();
    value.compact(scratch)?;
    crate::generated::encode_interaction_record(
        InteractionInput::Borrowed(endpoint, scratch),
        output,
    )
}
