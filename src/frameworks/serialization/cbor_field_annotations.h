#pragma once
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <system_error>
#include "frameworks/reflection/field_policy.h"

namespace mmltk::frameworks::serialization {
/// Include a typed default in the schema fingerprint. The member must be constructible
/// from Value. Required fields still have to appear in a named CBOR record.
template <auto Value>
struct DefaultValue final {
  /// Constant retained in its original type for schema projection.
  static constexpr auto value = Value;
};

/// Distinguish schema defaults from other annotations that also carry a value.
template <class>
inline constexpr bool is_default_value_annotation = false;

/// Recognize the default independently of the constant's type.
template <auto Value>
inline constexpr bool is_default_value_annotation<DefaultValue<Value>> = true;

/// Require a minimum element count on a present sequence other than a byte string.
/// The count must be positive and fit the declared maximum and any fixed capacity.
struct MinItems final : mmltk::frameworks::reflection::Annotation {
  /// Inclusive lower bound in elements.
  std::size_t value;

  /// Retain the requested count for validation against the annotated member.
  constexpr explicit MinItems(const std::size_t input) noexcept : value(input) {}

  /// Compare the required counts of two sequence constraints.
  constexpr bool operator==(const MinItems&) const noexcept = default;
};

/// Require a string field to spell a positive 64-bit unsigned integer in canonical decimal form.
struct CanonicalNonzeroUint64 final : mmltk::frameworks::reflection::Annotation {
  /// All instances impose the same spelling rule.
  constexpr bool operator==(const CanonicalNonzeroUint64&) const noexcept = default;
};

/// Require a present string field to match one nonempty literal byte for byte.
template <std::size_t Size>
struct ExactString final : mmltk::frameworks::reflection::Annotation {
  /// Owned copy including the literal's trailing null.
  char value[Size]{};

  /// Copy the entire array during constant evaluation, preserving embedded nulls.
  consteval ExactString(const char (&source)[Size]) {
    for (std::size_t index = 0U; index < Size; ++index)
      value[index] = source[index];
  }

  /// Borrow the comparison bytes, excluding only the last array element.
  [[nodiscard]] constexpr std::string_view view() const noexcept { return {value, Size - 1U}; }

  /// Compare the full stored arrays, including the terminator.
  constexpr bool operator==(const ExactString&) const noexcept = default;
};

/// Deduce the storage extent from the literal, including its terminator.
template <std::size_t Size>
ExactString(const char (&)[Size]) -> ExactString<Size>;

/// Identify annotations that prescribe a single allowed string.
template <class>
inline constexpr bool is_exact_string_annotation = false;

/// Recognize literal constraints of every storage extent.
template <std::size_t Size>
inline constexpr bool is_exact_string_annotation<ExactString<Size>> = true;

/// Accept only decimal digits spelling a value from one through the maximum uint64_t.
/// Reject leading zeros, signs, whitespace, overflow and any trailing characters.
[[nodiscard]] constexpr bool is_canonical_nonzero_uint64(const std::string_view value) noexcept {
  if (value.empty() || value.front() == '0')
    return false;
  std::uint64_t parsed = 0U;
  const auto [cursor, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
  return error == std::errc{} && cursor == value.data() + value.size() && parsed != 0U;
}
}  // namespace mmltk::frameworks::serialization
