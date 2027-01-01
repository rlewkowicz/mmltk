#pragma once
#include <array>
#include <concepts>
#include <cstddef>
#include <expected>
#include <meta>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include "frameworks/reflection/record_projection.h"
#include "cbor_wire.h"
#include "reflected_cbor_detail.h"

/// Convert declared native types to and from their external CBOR and JSON representations.
namespace mmltk::frameworks::serialization {
/// Use a fixed writer to append multiple items to the same caller-owned output span.
using FixedCborEncoder = implementation::FixedCborEncoder;

// CLEANUP-IGNORE: This public template is the single stable facade over the private reflected-CBOR implementation.
/// Append a named item directly to fixed storage. On false, discard the partial item and
/// inspect the writer's error code.
template <class T>
[[nodiscard]] bool encode_fixed(FixedCborEncoder& writer, const T& value) {
  return implementation::encode_fixed(writer, value);
}

/// Encode a named value into a reusable byte buffer. Projection and measurement must succeed
/// before the destination is cleared.
template <class T>
[[nodiscard]] std::expected<void, wire::EncodeError> encode(const T& value,
                                                            wire::ByteBuffer& destination,
                                                            const wire::Limits limits) {
  return implementation::encode(value, destination, limits);
}

/// Write a named item to caller storage and return the used byte count. The entire span must
/// fit limits.max_bytes. Discard partial output on failure.
template <class T>
[[nodiscard]] std::expected<std::size_t, wire::EncodeError> encode(
    const T& value, const std::span<std::byte> destination, const wire::Limits limits) {
  return implementation::encode(value, destination, limits);
}

/// Measure the named projection under the wire limits without allocating an intermediate
/// value tree.
template <class T>
[[nodiscard]] std::expected<std::size_t, wire::EncodeError> measure(const T& value,
                                                                    const wire::Limits limits) {
  return implementation::measure(value, limits);
}

/// Measure the positional transport projection of the supplied value under the wire limits.
template <class T>
[[nodiscard]] std::expected<std::size_t, wire::EncodeError> measure_transport(
    const T& value, const wire::Limits limits) {
  return implementation::measure<implementation::detail::ObjectLayout::Positional>(value, limits);
}

/// Connect a dynamic transport slot to a typed payload for one synchronous encode.
using BorrowedTransportValue = implementation::detail::BorrowedValue;

/// Bind input to the exact address of field. Keep both objects alive and unmoved until
/// transport encoding finishes.
template <class T>
[[nodiscard]] BorrowedTransportValue borrow_transport_value(const wire::Value& field,
                                                            const T& input) {
  return {
    &field, &input,
    [](const void* object, implementation::detail::Projection& encoder, std::size_t depth) {
      return implementation::detail::project_value<implementation::detail::ObjectLayout::Positional,
                                                   false>(*static_cast<const T*>(object), &encoder,
                                                          depth);
    }};
}

/// Stream positional output into unpublished scratch, substituting borrowed fields under
/// their declared budgets. An error or exception clears partial bytes and retains capacity.
template <class T>
[[nodiscard]] std::expected<void, wire::EncodeError> encode_transport(
    const T& value, wire::ByteBuffer& destination, wire::Limits limits,
    std::span<const BorrowedTransportValue> fields = {}) {
  destination.clear();

  /// Discard any incomplete transport message when leaving the encoding scope.
  struct UnpublishedBytes {
    /// Borrow the caller's reusable scratch buffer.
    wire::ByteBuffer& bytes;
    /// Allow the encoded bytes to survive scope exit only after the writer finishes.
    bool complete = false;

    /// Clear unfinished output on an error return or during exception unwinding.
    ~UnpublishedBytes() {
      if (!complete)
        bytes.clear();
    }
  } scratch{destination};

  implementation::detail::Projection writer(destination, limits, fields);
  auto projected =
      implementation::detail::project_value<implementation::detail::ObjectLayout::Positional,
                                            false>(value, &writer, 0U);
  if (!projected)
    return std::unexpected(std::move(projected.error()));
  auto size = writer.finish();
  if (!size)
    return std::unexpected(std::move(size.error()));
  scratch.complete = true;
  return {};
}

/// Decode one complete named CBOR item from borrowed segments. Enforce allocation limits and
/// field constraints and reject trailing bytes.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode(const wire::ByteSegments bytes,
                                                         const wire::Limits limits) {
  // CLEANUP-IGNORE: Public decode forwards once to the implementation that owns allocation policy and validation.
  return implementation::decode<T>(bytes, limits);
}

/// Convert a parsed value into an existing destination. A span must be writable and match the
/// input length. Its prefix may change before an element fails.
template <class T>
[[nodiscard]] std::expected<void, wire::DecodeError> decode_into(T& destination,
                                                                 const wire::Value& value) {
  return implementation::decode_into(destination, value);
}
/// Borrow input values by flattened field ordinal until decoding returns. Capture rejects an
/// out-of-range or repeated ordinal and preserves the first match.
template <class T>
using RecordMatches = implementation::detail::RecordMatches<T>;

/// Decode captured fields in declaration order and enforce required fields, duplicate
/// detection and member constraints.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode_record_matches(
    const RecordMatches<T>& matches) {
  return implementation::detail::decode_matches<T>(matches);
}

/// Materialize an owned named value for persistence or a request. Ordinary maps omit absent
/// optionals.
template <class T>
[[nodiscard]] std::expected<wire::Value, wire::EncodeError> reflected_value(const T& value) {
  return implementation::reflected_value(value);
}

/// Build a schema-agreed transport value. Ordinary records use positional arrays with null
/// for absent fields. Variants and opaque storage keep named envelopes.
template <class T>
[[nodiscard]] std::expected<wire::Value, wire::EncodeError> reflected_transport_value(
    const T& value) {
  return implementation::detail::to_value<implementation::detail::ObjectLayout::Positional>(value);
}

/// Describe a native type's representation in compact interaction payloads.
using CompactShape = implementation::compact_detail::Shape;
/// Select the compact shape recursively at compile time, including nested payloads.
template <class T>
inline constexpr CompactShape compact_shape = implementation::compact_detail::shape<T>;

/// Return a fixed buffer bound for a supported compact type. Unsupported shapes fail
/// compilation.
template <class T>
[[nodiscard]] consteval std::size_t compact_maximum_cbor_bytes() {
  return implementation::compact_detail::maximum_bytes<T>();
}

/// Write one compact item. On false, discard partial output caused by invalid input or
/// insufficient space.
template <class T>
[[nodiscard]] bool encode_compact(FixedCborEncoder& writer, const T& value) {
  return implementation::compact_detail::encode(writer, value);
}

/// Consume a nested compact item at the supplied depth. The caller checks for trailing bytes
/// after the enclosing item.
template <class T>
[[nodiscard]] bool decode_compact_item(T& value, wire::Reader& reader, const std::size_t depth) {
  return implementation::compact_detail::decode(reader, value, depth);
}

/// Decode exactly one compact item. Reject trailing input and treat the destination as
/// incomplete on failure.
template <class T>
[[nodiscard]] bool decode_compact_into(T& value, wire::ByteSegments bytes, wire::Limits limits) {
  wire::Reader reader(bytes, limits);
  return implementation::compact_detail::decode(reader, value, 0U) && reader.finish().has_value();
}

/// Share named variant keys with generated writers and borrowed readers. Require the chosen
/// alternative to belong to the variant.
template <class Variant, class Alternative>
struct ReflectedVariantEnvelope final {
  static_assert(
      []<class... T>(std::type_identity<std::variant<T...>>) {
        return (std::same_as<Alternative, T> || ...);
      }(std::type_identity<Variant>{}),
      "borrowed alternative must belong to its canonical variant");
  /// Identify the first map entry containing the discriminator.
  static constexpr auto kind_key = wire::VariantEnvelope::kind_key;
  /// Name the second entry that holds the selected alternative's data.
  static constexpr auto payload_key = wire::VariantEnvelope::payload_key;
  /// Require exactly the declared number of envelope pairs.
  static constexpr auto field_count = wire::VariantEnvelope::field_count;
  /// Match the canonical reflected spelling of this alternative.
  static constexpr std::string_view kind =
      implementation::detail::static_variant_name<Alternative>();

  /// Check the root envelope and discriminator in order. On success the reader points at the
  /// unread payload.
  [[nodiscard]] static bool Read(wire::Reader& reader) {
    auto count = reader.begin_object_item(0U);
    return count && *count == field_count && reader.expect_text_item(1U, kind_key) &&
           reader.expect_text_item(1U, kind) && reader.expect_text_item(1U, payload_key);
  }
};

/// Copy scalar fields and borrow the selected byte string from a record or reader. Keep the
/// source bytes alive and stable while using the view.
template <class Record, auto BytesMember>
class BorrowedByteRecord final {
  /// Own the decoded fields other than the selected payload.
  Record record_{};
  /// Refer to the payload bytes across at most two input segments.
  wire::ByteSegments bytes_{};

public:
  /// Return a reference to the stored scalar or the borrowed segments selected by the member
  /// pointer.
  template <auto Member>
  [[nodiscard]] const auto& Get() const noexcept {
    if constexpr (std::meta::reflect_constant(Member) == std::meta::reflect_constant(BytesMember))
      return bytes_;
    else
      return record_.*Member;
  }

  /// Start with a value-initialized record and empty input views.
  BorrowedByteRecord() = default;

  /// Copy the other fields and borrow the source record's byte buffer.
  explicit BorrowedByteRecord(const Record& record) {
    implementation::detail::visit_members<Record>([&]<class Declaration>(const auto&) {
      if constexpr (std::meta::reflect_constant(Declaration::pointer) ==
                    std::meta::reflect_constant(BytesMember))
        bytes_.first = record.*BytesMember;
      else
        record_.*Declaration::pointer = record.*Declaration::pointer;
    });
  }

  /// Use the supplied segments as the payload while copying other fields from the record.
  BorrowedByteRecord(const Record& record, const wire::ByteSegments bytes)
      : BorrowedByteRecord(record) {
    bytes_ = bytes;
  }

  /// Bound the positional record with room for the supplied payload capacity and its
  /// byte-string header.
  [[nodiscard]] static constexpr std::size_t EncodedCapacity(const std::size_t payload_capacity) {
    /// Use checked CBOR size arithmetic while visiting the direct fields.
    namespace d = implementation::detail;
    std::size_t capacity = wire::head_size(reflection::record_field_count<Record>());
    d::visit_members<Record>([&]<class Declaration>(const auto&) {
      if constexpr (std::meta::reflect_constant(Declaration::pointer) ==
                    std::meta::reflect_constant(BytesMember)) {
        capacity = d::cbor_size_add(
            capacity, d::cbor_size_add(wire::head_size(payload_capacity), payload_capacity));
      } else {
        capacity = d::cbor_size_add(
            capacity, compact_maximum_cbor_bytes<typename Declaration::member_type>());
      }
    });
    return capacity;
  }

  /// Write the compact record in declaration order. Reject split payloads and enforce the
  /// declared byte range before copying.
  [[nodiscard]] bool EncodeCompact(FixedCborEncoder& writer) const {
    /// Apply the authoritative bounds for the byte field and constraints for the other
    /// members.
    namespace d = implementation::detail;
    bool valid = writer.array(reflection::record_field_count<Record>());
    d::visit_members<Record>([&]<class Declaration>(const auto&) {
      if constexpr (std::meta::reflect_constant(Declaration::pointer) ==
                    std::meta::reflect_constant(BytesMember)) {
        // Encoding receives one contiguous retained payload.
        constexpr auto policy = d::serialized_member_policy<Declaration>();
        valid = valid && bytes_.second.empty() && bytes_.size() <= policy.maximum_bytes &&
                bytes_.size() >= policy.minimum_bytes && writer.bytes(bytes_.first);
      } else {
        valid = valid && d::member_constraints_accept<Declaration>(record_.*Declaration::pointer) &&
                encode_compact(writer, record_.*Declaration::pointer);
      }
    });
    return valid;
  }

  /// Consume a complete positional array, borrowing the byte field from the reader. Only use
  /// the result on success.
  [[nodiscard]] bool DecodeCompact(wire::Reader& reader) {
    /// Check the byte range and each decoded member against its reflected declaration.
    namespace d = implementation::detail;
    auto count = reader.begin_array_item(0U);
    if (!count || *count != reflection::record_field_count<Record>())
      return false;
    bool valid = true;
    d::visit_members<Record>([&]<class Declaration>(const auto&) {
      if (!valid)
        return;
      if constexpr (std::meta::reflect_constant(Declaration::pointer) ==
                    std::meta::reflect_constant(BytesMember)) {
        auto bytes = reader.borrow_bytes_item(1U);
        constexpr auto policy = d::serialized_member_policy<Declaration>();
        valid =
            bytes && bytes->size() <= policy.maximum_bytes && bytes->size() >= policy.minimum_bytes;
        if (valid)
          bytes_ = *bytes;
      } else {
        valid = decode_compact_item(record_.*Declaration::pointer, reader, 1U) &&
                d::member_constraints_accept<Declaration>(record_.*Declaration::pointer);
      }
    });
    return valid && reader.finish().has_value();
  }

  /// Read the named variant for this record, requiring every direct field exactly once and
  /// borrowing the bounded payload. Reject trailing input.
  template <class Variant>
  [[nodiscard]] bool Decode(wire::Reader& reader) {
    /// Audit the named record and visit its direct members to resolve incoming keys.
    namespace d = implementation::detail;
    d::audit_object<Record>();
    static_assert(
        [] consteval {
          bool direct = true;
          d::visit_bases<Record>([&]<class>() { direct = false; });
          return direct;
        }(),
        "borrowed byte records require direct reflected fields");
    static_assert(
        std::same_as<std::remove_cvref_t<decltype(record_.*BytesMember)>, wire::ByteBuffer>,
        "borrowed byte projection requires a declaration-bounded byte buffer");
    constexpr auto names = reflection::record_field_names<Record>();
    if (!ReflectedVariantEnvelope<Variant, Record>::Read(reader))
      return false;
    auto count = reader.begin_object_item(1U);
    if (!count || *count != names.size())
      return false;
    std::array<bool, names.size()> seen{};
    for (std::size_t field = 0U; field < *count; ++field) {
      auto key = reader.read_text_choice(2U, names);
      if (!key || seen[*key])
        return false;
      seen[*key] = true;
      bool valid = false;
      std::size_t index = 0U;
      d::visit_members<Record>([&]<class Declaration>(const auto&) {
        if (index++ != *key)
          return;
        if constexpr (std::meta::reflect_constant(Declaration::pointer) ==
                      std::meta::reflect_constant(BytesMember)) {
          auto bytes = reader.borrow_bytes_item(2U);
          constexpr auto policy = d::serialized_member_policy<Declaration>();
          if (bytes && bytes->size() <= policy.maximum_bytes &&
              bytes->size() >= policy.minimum_bytes &&
              (policy.maximum_items == 0U || bytes->size() <= policy.maximum_items)) {
            bytes_ = *bytes;
            valid = true;
          }
        } else {
          /// Require a compact scalar codec for every member other than the byte buffer.
          using Field = typename Declaration::member_type;
          static_assert(compact_shape<Field> == CompactShape::Scalar,
                        "borrowed byte record fields must be scalar or the selected byte field");
          valid = decode_compact_item(record_.*Declaration::pointer, reader, 2U) &&
                  d::member_constraints_accept<Declaration>(record_.*Declaration::pointer);
        }
      });
      if (!valid)
        return false;
    }
    return reader.finish().has_value();
  }
};
/// Identify containers encoded as one binary string instead of an array of elements.
template <class T>
inline constexpr bool reflected_byte_sequence = implementation::reflected_byte_sequence<T>;

/// Bound the named CBOR representation at compile time. Dynamic members require
/// declaration-owned limits.
template <class T>
[[nodiscard]] consteval std::size_t reflected_maximum_cbor_bytes() {
  return implementation::reflected_maximum_cbor_bytes<T>();
}

/// Add the caller's aggregate budget for complete encoded wire::Value payloads, including
/// headers and descendants, to the remaining structural bound.
template <class T>
[[nodiscard]] constexpr std::size_t reflected_structural_cbor_bytes(
    const std::size_t payload_budget = 0U) {
  constexpr auto structural = implementation::detail::maximum_cbor_bytes<
      T, implementation::detail::DynamicValueBound::ExternallyBudgeted>();
  return implementation::detail::cbor_size_add(structural, payload_budget);
}

/// Validate the record and count flattened fields, including optional slots.
template <class T>
[[nodiscard]] consteval std::size_t reflected_cbor_member_count() {
  implementation::detail::audit_object<T>();
  return reflection::record_field_count<T>();
}

/// Return the reflected type name used by schema emitters as an owned string.
template <class T>
[[nodiscard]] std::string reflected_schema_type_name() {
  return implementation::reflected_schema_type_name<T>();
}
}  // namespace mmltk::frameworks::serialization
