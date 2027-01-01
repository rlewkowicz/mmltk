use std::borrow::Cow;

/// Ordered name and value pairs retained for duplicate checking during conversion.
pub type Object = Vec<(String, Value)>;

/// The only dynamic representation permitted across the native application
/// boundary. Byte strings remain bytes rather than being expanded into text
/// or numeric values.
#[derive(Debug, Clone)]
pub enum Value {
    /// Represents absence when encoding optional values.
    Null,
    /// A logical value with no numeric coercion.
    Bool(
        /// Truth value carried by this scalar.
        bool,
    ),
    /// A signed application integer.
    Signed(
        /// Exact signed payload up to 64 bits.
        i64,
    ),
    /// A nonnegative integer with its unsigned representation preserved.
    Unsigned(
        /// Exact unsigned payload up to 64 bits.
        u64,
    ),
    /// An application floating-point scalar subject to finite-value validation.
    Float(
        /// Double-precision payload before any destination narrowing.
        f64,
    ),
    /// An owned Unicode string.
    Text(
        /// UTF-8 storage moved into the application value.
        String,
    ),
    /// An opaque binary string kept distinct from a value sequence.
    Bytes(
        /// Raw bytes in their original order.
        Vec<u8>,
    ),
    /// A sequence of independently typed values.
    Array(
        /// Owned elements in wire order.
        Vec<Value>,
    ),
    /// A collection of named application fields.
    Object(
        /// Field pairs retained in input order.
        Object,
    ),
}

impl PartialEq for Value {
    /// Compare matching variants structurally, including object field order and integer signedness.
    fn eq(&self, other: &Self) -> bool {
        if let (Some(left), Some(right)) = (self.array(), other.array()) {
            return left == right;
        }
        if let (Some(left), Some(right)) = (self.object(), other.object()) {
            return left == right;
        }
        match (self, other) {
            (Self::Null, Self::Null) => true,
            (Self::Bool(left), Self::Bool(right)) => left == right,
            (Self::Signed(left), Self::Signed(right)) => left == right,
            (Self::Unsigned(left), Self::Unsigned(right)) => left == right,
            (Self::Float(left), Self::Float(right)) => left == right,
            (Self::Text(left), Self::Text(right)) => left == right,
            (Self::Bytes(left), Self::Bytes(right)) => left == right,
            _ => false,
        }
    }
}

/// Generate an accessor borrowing the payload only for a matching variant.
macro_rules! borrowed_value_accessor {
    ($name:ident, $variant:ident, $output:ty) => {
        pub fn $name(&self) -> Option<&$output> {
            match self {
                Self::$variant(value) => Some(value),
                _ => None,
            }
        }
    };
}

/// Generate an accessor copying the scalar only for a matching variant.
macro_rules! copied_value_accessor {
    ($name:ident, $variant:ident, $output:ty) => {
        pub fn $name(&self) -> Option<$output> {
            match self {
                Self::$variant(value) => Some(*value),
                _ => None,
            }
        }
    };
}

impl Value {
    /// Borrow the ordered field pairs when this value is an object.
    pub fn object(&self) -> Option<&[(String, Value)]> {
        match self {
            Self::Object(value) => Some(value),
            _ => None,
        }
    }

    /// Borrow mutable object entries without allowing the field count to change.
    pub fn object_mut(&mut self) -> Option<&mut [(String, Value)]> {
        match self {
            Self::Object(value) => Some(value.as_mut_slice()),
            _ => None,
        }
    }

    /// Borrow the elements of an array value as a slice.
    pub fn array(&self) -> Option<&[Value]> {
        match self {
            Self::Array(value) => Some(value),
            _ => None,
        }
    }

    /// Access array elements in place while preserving the length.
    pub fn array_mut(&mut self) -> Option<&mut [Value]> {
        match self {
            Self::Array(value) => Some(value.as_mut_slice()),
            _ => None,
        }
    }

    //// Borrow a text payload without interpreting binary strings.
    borrowed_value_accessor!(text, Text, str);
    //// Borrow an opaque byte string without converting array elements.
    borrowed_value_accessor!(bytes, Bytes, [u8]);
    //// Return the payload only for the unsigned integer variant.
    copied_value_accessor!(unsigned, Unsigned, u64);
    //// Return the payload only for the signed integer variant.
    copied_value_accessor!(signed, Signed, i64);
    //// Extract a boolean without coercing other scalar types.
    copied_value_accessor!(boolean, Bool, bool);

    /// Accept either integer representation when the value fits a signed 64-bit result.
    pub fn integer_i64(&self) -> Option<i64> {
        self.signed()
            .or_else(|| self.unsigned().and_then(|value| i64::try_from(value).ok()))
    }

    /// Accept either integer representation when the value fits an unsigned 64-bit result.
    pub fn integer_u64(&self) -> Option<u64> {
        self.unsigned()
            .or_else(|| self.signed().and_then(|value| u64::try_from(value).ok()))
    }

    /// Project an integer or float to double precision, potentially rounding large integers.
    pub fn number(&self) -> Option<f64> {
        match self {
            Self::Float(value) => Some(*value),
            Self::Signed(value) => Some(*value as f64),
            Self::Unsigned(value) => Some(*value as f64),
            _ => None,
        }
    }

    /// Borrow the first named field, returning no value for missing keys or nonobjects.
    pub fn field(&self, name: &str) -> Option<&Value> {
        self.object()?
            .iter()
            .find_map(|(key, value)| (key == name).then_some(value))
    }

    /// Borrow the first matching field mutably without inserting a missing key.
    pub fn field_mut(&mut self, name: &str) -> Option<&mut Value> {
        self.object_mut()?
            .iter_mut()
            .find_map(|(key, value)| (key == name).then_some(value))
    }
}

/// Consuming conversion from a typed value to its application representation.
pub trait IntoApplicationValue: Sized {
    /// Encode the value using the ordinary application schema.
    fn into_application_value(self) -> Value;

    /// Encode for transport, using the ordinary representation unless overridden.
    fn into_application_transport_value(self) -> Value {
        self.into_application_value()
    }
}

/// Fallible conversion of an owned application payload to a typed result.
pub trait FromApplicationValue: Sized {
    /// Validate and consume an ordinary application value or return a conversion error.
    fn from_application_value(value: Value) -> Result<Self, String>;

    /// Decode a transport value using the ordinary conversion unless specialized.
    fn from_application_transport_value(value: Value) -> Result<Self, String> {
        Self::from_application_value(value)
    }
}

/// Fixed-length binary payload represented on the wire as one byte string.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ByteArray<const N: usize>(
    /// Exactly N bytes retained inline.
    pub [u8; N],
);

/// Variable-length binary payload that bypasses per-element value encoding.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ByteBuffer(
    /// Owned bytes transferable to the wire representation.
    pub Vec<u8>,
);

/// Consume an object after rejecting repeated field names.
pub(crate) fn object(value: Value) -> Result<Vec<(String, Value)>, String> {
    let Value::Object(fields) = value else {
        return Err("object expected".into());
    };
    for (index, (name, _)) in fields.iter().enumerate() {
        if fields[..index].iter().any(|(prior, _)| prior == name) {
            return Err(format!("duplicate field {name}"));
        }
    }
    Ok(fields)
}

/// Consume each named field once. Unknown keys survive until the caller's
/// error boundary, but any duplicate must precede member conversion.
pub(crate) fn split_fields<const N: usize>(
    value: Value,
    ordinal: impl Fn(&str) -> Option<usize>,
) -> Result<([Option<Value>; N], Option<String>), String> {
    let Value::Object(fields) = value else {
        return Err("object expected".into());
    };
    let mut slots = [const { None }; N];
    let mut unknown = Vec::new();
    for (name, value) in fields {
        if let Some(index) = ordinal(&name) {
            if slots[index].replace(value).is_some() {
                return Err(format!("duplicate field {name}"));
            }
        } else if unknown.contains(&name) {
            return Err(format!("duplicate field {name}"));
        } else {
            unknown.push(name);
        }
    }
    Ok((slots, unknown.into_iter().next()))
}

/// A schema-agreed reflected object has exactly one slot per declared field,
/// including null optionals. Consume slots without name allocation or searches.
pub(crate) fn transport_fields(
    value: Value,
    count: usize,
) -> Result<std::vec::IntoIter<Value>, String> {
    let Value::Array(fields) = value else {
        return Err("positional object expected".into());
    };
    if fields.len() != count {
        return Err("positional object field count mismatch".into());
    }
    Ok(fields.into_iter())
}

/// Remove the first named field by swapping with the last, reporting missing keys.
pub(crate) fn take_field(fields: &mut Vec<(String, Value)>, name: &str) -> Result<Value, String> {
    let index = fields
        .iter()
        .position(|(candidate, _)| candidate == name)
        .ok_or_else(|| format!("missing field {name}"))?;
    Ok(fields.swap_remove(index).1)
}

/// First structural or scalar violation encountered while checking an application value.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ValueViolation {
    /// A child exceeds the remaining nesting budget.
    Depth,
    /// UTF-8 text exceeds the byte limit.
    Text,
    /// A binary string exceeds the byte limit.
    Bytes,
    /// A sequence exceeds the item limit.
    Array,
    /// The object has too many fields.
    Object,
    /// An object field name exceeds the byte limit.
    Key,
    /// A checked object repeats a field name.
    Duplicate,
    /// A floating-point scalar is infinite or NaN.
    NonFinite,
}

/// Generated field policies use zero for an unbounded dimension. Protocol
/// callers additionally check duplicate keys in directly constructed values.
pub(crate) fn check_application_value(
    value: &Value,
    max_bytes: usize,
    max_items: usize,
    max_depth: usize,
    check_duplicates: bool,
) -> Result<(), ValueViolation> {
    let descend = |child| {
        check_application_value(
            child,
            max_bytes,
            max_items,
            max_depth.checked_sub(1).ok_or(ValueViolation::Depth)?,
            check_duplicates,
        )
    };
    let too_long = |length| max_bytes != 0 && length > max_bytes;
    let too_many = |count| max_items != 0 && count > max_items;
    match value {
        Value::Text(text) if too_long(text.len()) => Err(ValueViolation::Text),
        Value::Bytes(bytes) if too_long(bytes.len()) => Err(ValueViolation::Bytes),
        Value::Array(values) if too_many(values.len()) => Err(ValueViolation::Array),
        Value::Object(fields) if too_many(fields.len()) => Err(ValueViolation::Object),
        Value::Array(values) => values.iter().try_for_each(descend),
        Value::Object(fields) => {
            for (index, (name, child)) in fields.iter().enumerate() {
                if too_long(name.len()) {
                    return Err(ValueViolation::Key);
                }
                if check_duplicates && fields[..index].iter().any(|(prior, _)| prior == name) {
                    return Err(ValueViolation::Duplicate);
                }
                descend(child)?;
            }
            Ok(())
        }
        Value::Float(value) if !value.is_finite() => Err(ValueViolation::NonFinite),
        _ => Ok(()),
    }
}

impl IntoApplicationValue for Value {
    /// Forward an already encoded application value unchanged.
    fn into_application_value(self) -> Value {
        self
    }
}

impl FromApplicationValue for Value {
    /// Accept any existing dynamic value without further conversion.
    fn from_application_value(value: Value) -> Result<Self, String> {
        Ok(value)
    }
}

impl IntoApplicationValue for () {
    /// Represent unit as an object with no fields.
    fn into_application_value(self) -> Value {
        Value::Object(Vec::new())
    }
}

impl FromApplicationValue for () {
    /// Require an empty object to decode a unit result.
    fn from_application_value(value: Value) -> Result<Self, String> {
        if matches!(value, Value::Object(ref fields) if fields.is_empty()) {
            Ok(())
        } else {
            Err("empty object expected".into())
        }
    }
}

impl IntoApplicationValue for bool {
    /// Encode a boolean as a logical scalar.
    fn into_application_value(self) -> Value {
        Value::Bool(self)
    }
}

impl FromApplicationValue for bool {
    /// Require a logical scalar when decoding a boolean.
    fn from_application_value(value: Value) -> Result<Self, String> {
        if let Value::Bool(value) = value {
            Ok(value)
        } else {
            Err("bool expected".into())
        }
    }
}

/// Generate widening encoders and range-checked decoders for unsigned integer types.
macro_rules! unsigned_value {
    ($($type:ty),*) => {
        $(
            impl IntoApplicationValue for $type {
                //// Encode the integer as an unsigned 64-bit application value.
                fn into_application_value(self) -> Value {
                    Value::Unsigned(self as u64)
                }
            }

            impl FromApplicationValue for $type {
                //// Accept either integer representation if nonnegative and within the target
                //// unsigned range.
                fn from_application_value(value: Value) -> Result<Self, String> {
                    let value = value
                        .integer_u64()
                        .ok_or_else(|| "unsigned integer expected".to_owned())?;
                    <$type>::try_from(value).map_err(|_| "unsigned integer overflow".into())
                }
            }
        )*
    };
}
unsigned_value!(u8, u16, u32, u64, usize);

/// Generate sign-preserving encoders and checked decoders for signed integer types.
macro_rules! signed_value {
    ($($type:ty),*) => {
        $(
            impl IntoApplicationValue for $type {
                //// Preserve the sign when encoding a 64-bit application integer.
                fn into_application_value(self) -> Value {
                    Value::Signed(self as i64)
                }
            }

            impl FromApplicationValue for $type {
                //// Accept either integer representation when it fits the target signed range.
                fn from_application_value(value: Value) -> Result<Self, String> {
                    let value = value
                        .integer_i64()
                        .ok_or_else(|| "signed integer expected".to_owned())?;
                    <$type>::try_from(value).map_err(|_| "signed integer overflow".into())
                }
            }
        )*
    };
}
signed_value!(i8, i16, i32, i64, isize);

impl IntoApplicationValue for f32 {
    /// Widen a single-precision value to the double-precision float representation.
    fn into_application_value(self) -> Value {
        Value::Float(self as f64)
    }
}

impl FromApplicationValue for f32 {
    /// Narrow a float to single precision and reject overflow of a finite input.
    fn from_application_value(value: Value) -> Result<Self, String> {
        let Value::Float(value) = value else {
            return Err("float expected".into());
        };
        let converted = value as f32;
        if !converted.is_finite() && value.is_finite() {
            Err("f32 overflow".into())
        } else {
            Ok(converted)
        }
    }
}

impl IntoApplicationValue for f64 {
    /// Wrap a double-precision scalar without changing its precision.
    fn into_application_value(self) -> Value {
        Value::Float(self)
    }
}

impl FromApplicationValue for f64 {
    /// Require a floating-point payload and return it without integer conversion.
    fn from_application_value(value: Value) -> Result<Self, String> {
        if let Value::Float(value) = value {
            Ok(value)
        } else {
            Err("float expected".into())
        }
    }
}

impl IntoApplicationValue for String {
    /// Move the string into an application text value.
    fn into_application_value(self) -> Value {
        Value::Text(self)
    }
}

impl FromApplicationValue for String {
    /// Take ownership of a text payload, rejecting nontext variants.
    fn from_application_value(value: Value) -> Result<Self, String> {
        if let Value::Text(value) = value {
            Ok(value)
        } else {
            Err("text expected".into())
        }
    }
}

impl IntoApplicationValue for Cow<'static, str> {
    /// Convert borrowed or owned text to the owned application representation.
    fn into_application_value(self) -> Value {
        Value::Text(self.into_owned())
    }
}

impl FromApplicationValue for Cow<'static, str> {
    /// Wrap a decoded text payload as owned copy-on-write storage.
    fn from_application_value(value: Value) -> Result<Self, String> {
        if let Value::Text(value) = value {
            Ok(Cow::Owned(value))
        } else {
            Err("text expected".into())
        }
    }
}

/// Encode each input in iteration order and collect the results into one array.
fn encode_sequence<T>(values: impl IntoIterator<Item = T>, encode: fn(T) -> Value) -> Value {
    Value::Array(values.into_iter().map(encode).collect())
}

/// Consume an array and identify the index of the first failing element.
fn decode_sequence<T>(
    value: Value,
    decode: fn(Value) -> Result<T, String>,
) -> Result<Vec<T>, String> {
    let Value::Array(values) = value else {
        return Err("array expected".into());
    };
    values
        .into_iter()
        .enumerate()
        .map(|(index, value)| decode(value).map_err(|error| format!("[{index}]: {error}")))
        .collect()
}

impl<T: IntoApplicationValue> IntoApplicationValue for Vec<T> {
    /// Consume the vector and encode elements with the ordinary schema.
    fn into_application_value(self) -> Value {
        encode_sequence(self, T::into_application_value)
    }

    /// Consume the vector using each element's transport representation.
    fn into_application_transport_value(self) -> Value {
        encode_sequence(self, T::into_application_transport_value)
    }
}

impl<T: FromApplicationValue> FromApplicationValue for Vec<T> {
    /// Decode an array into a vector with indexed application conversion errors.
    fn from_application_value(value: Value) -> Result<Self, String> {
        decode_sequence(value, T::from_application_value)
    }

    /// Decode array elements as transport values and preserve their order.
    fn from_application_transport_value(value: Value) -> Result<Self, String> {
        decode_sequence(value, T::from_application_transport_value)
    }
}

impl<T: IntoApplicationValue, const N: usize> IntoApplicationValue for [T; N] {
    /// Encode a fixed array in index order with ordinary element conversions.
    fn into_application_value(self) -> Value {
        encode_sequence(self, T::into_application_value)
    }

    /// Encode fixed-array elements using their transport conversions.
    fn into_application_transport_value(self) -> Value {
        encode_sequence(self, T::into_application_transport_value)
    }
}

/// Convert an array element by element and require exactly N results.
fn decode_array<T, const N: usize>(
    value: Value,
    decode: fn(Value) -> Result<T, String>,
) -> Result<[T; N], String> {
    decode_sequence(value, decode)?
        .try_into()
        .map_err(|_| format!("array must contain {N} items"))
}

impl<T: FromApplicationValue, const N: usize> FromApplicationValue for [T; N] {
    /// Decode N ordinary application elements into fixed storage.
    fn from_application_value(value: Value) -> Result<Self, String> {
        decode_array(value, T::from_application_value)
    }

    /// Decode N transport elements into fixed storage.
    fn from_application_transport_value(value: Value) -> Result<Self, String> {
        decode_array(value, T::from_application_transport_value)
    }
}

impl<const N: usize> IntoApplicationValue for ByteArray<N> {
    /// Copy the inline bytes into a single application byte string.
    fn into_application_value(self) -> Value {
        Value::Bytes(self.0.to_vec())
    }
}

impl<const N: usize> FromApplicationValue for ByteArray<N> {
    /// Require a binary string of exactly N bytes.
    fn from_application_value(value: Value) -> Result<Self, String> {
        let Value::Bytes(bytes) = value else {
            return Err("bytes expected".into());
        };
        Ok(Self(bytes.try_into().map_err(|_| {
            format!("byte array must contain {N} items")
        })?))
    }
}

impl IntoApplicationValue for ByteBuffer {
    /// Move the buffer into a byte string without per-byte conversion.
    fn into_application_value(self) -> Value {
        Value::Bytes(self.0)
    }
}

impl FromApplicationValue for ByteBuffer {
    /// Take ownership of a binary payload, rejecting text and value arrays.
    fn from_application_value(value: Value) -> Result<Self, String> {
        if let Value::Bytes(bytes) = value {
            Ok(Self(bytes))
        } else {
            Err("bytes expected".into())
        }
    }
}

impl<T: IntoApplicationValue> IntoApplicationValue for Option<T> {
    /// Represent absence as null and encode a present value normally.
    fn into_application_value(self) -> Value {
        self.map_or(Value::Null, T::into_application_value)
    }

    /// Use null for absence and the transport schema for a present value.
    fn into_application_transport_value(self) -> Value {
        self.map_or(Value::Null, T::into_application_transport_value)
    }
}

/// Return absence for null and apply the supplied decoder to any other input.
fn decode_optional<T>(
    value: Value,
    decode: fn(Value) -> Result<T, String>,
) -> Result<Option<T>, String> {
    if matches!(value, Value::Null) {
        Ok(None)
    } else {
        decode(value).map(Some)
    }
}

impl<T: FromApplicationValue> FromApplicationValue for Option<T> {
    /// Decode a nullable value with the ordinary application schema.
    fn from_application_value(value: Value) -> Result<Self, String> {
        decode_optional(value, T::from_application_value)
    }

    /// Decode a nullable transport payload using the contained type's transport conversion.
    fn from_application_transport_value(value: Value) -> Result<Self, String> {
        decode_optional(value, T::from_application_transport_value)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn object_extraction_rejects_duplicate_and_missing_fields() {
        assert!(
            object(Value::Object(vec![
                ("value".into(), Value::Null),
                ("value".into(), Value::Null),
            ]))
            .is_err()
        );
        let mut fields =
            object(Value::Object(vec![("value".into(), Value::Bool(true))])).expect("object");
        assert_eq!(take_field(&mut fields, "value"), Ok(Value::Bool(true)));
        assert!(take_field(&mut fields, "missing").is_err());
        let split = |value| {
            split_fields::<2>(value, |key| match key {
                "a" => Some(0),
                "b" => Some(1),
                _ => None,
            })
        };
        let value = Value::Object(vec![
            ("other".into(), Value::Null),
            ("b".into(), Value::Null),
        ]);
        let (fields, unknown) = split(value).unwrap();
        assert_eq!(fields, [None, Some(Value::Null)]);
        assert_eq!(unknown.as_deref(), Some("other"));
        for key in ["a", "unknown"] {
            let pair = (key.to_owned(), Value::Null);
            assert_eq!(
                split(Value::Object(vec![pair.clone(), pair])).unwrap_err(),
                format!("duplicate field {key}")
            );
        }
        assert!(transport_fields(Value::Object(Vec::new()), 0).is_err());
        assert!(transport_fields(Value::Array(vec![Value::Null]), 2).is_err());
    }

    #[test]
    fn named_slots_check_duplicates_before_fields_and_unknowns_last() {
        use crate::generated::SettingsUpdateRequest;
        let mut fields = vec![
            ("updates".into(), Value::Array(Vec::new())),
            ("live_membership_version".into(), Value::Unsigned(9)),
        ];
        let decode = |values| SettingsUpdateRequest::from_application_value(Value::Object(values));
        let request = decode(fields.clone()).unwrap();
        assert_eq!(request.liveslot, None);
        assert_eq!(request.trainingmodelcount, None);
        let positional = request.clone().into_application_transport_value();
        assert_eq!(
            SettingsUpdateRequest::from_application_transport_value(positional).unwrap(),
            request
        );
        fields.push(("other".into(), Value::Null));
        assert_eq!(decode(fields.clone()).unwrap_err(), "unknown object field");
        fields[1].1 = Value::Null;
        assert!(
            decode(fields.clone())
                .unwrap_err()
                .contains("SettingsUpdateRequest.live_membership_version")
        );
        fields.push(fields[0].clone());
        assert_eq!(decode(fields).unwrap_err(), "duplicate field updates");
    }

    #[test]
    fn primitive_collection_and_optional_codecs_round_trip() {
        let value = vec![Some(7_u16), None].into_application_value();
        assert_eq!(
            Vec::<Option<u16>>::from_application_value(value),
            Ok(vec![Some(7), None])
        );
        assert!(u8::from_application_value(Value::Unsigned(256)).is_err());
        assert!(f32::from_application_value(Value::Float(f64::MAX)).is_err());
    }

    #[test]
    fn bounded_values_reject_depth_size_and_non_finite_floats() {
        use ValueViolation::*;
        let text = Value::Array(vec![Value::Text("ok".into())]);
        assert_eq!(check_application_value(&text, 2, 1, 1, false), Ok(()));
        assert_eq!(check_application_value(&text, 0, 0, 1, false), Ok(()));
        assert_eq!(check_application_value(&text, 0, 0, 0, false), Err(Depth));
        assert_eq!(
            check_application_value(&Value::Text("long".into()), 2, 0, 1, false),
            Err(Text)
        );
        assert_eq!(
            check_application_value(&Value::Float(f64::NAN), 0, 0, 1, false),
            Err(NonFinite)
        );
        let keys = Value::Object(vec![("x".into(), Value::Null), ("x".into(), Value::Null)]);
        assert_eq!(check_application_value(&keys, 0, 0, 1, false), Ok(()));
        assert_eq!(
            check_application_value(&keys, 0, 0, 1, true),
            Err(Duplicate)
        );
        assert_eq!(check_application_value(&keys, 0, 1, 1, true), Err(Object));
        let nested = Value::Array(vec![Value::Object(vec![("big".into(), Value::Null)])]);
        assert_eq!(check_application_value(&nested, 2, 0, 2, false), Err(Key));
    }
}
