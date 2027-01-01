#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

/// Define host-side field annotations and validation shared by native input boundaries.
namespace mmltk::frameworks::reflection {
/// Shared encoded length limit for a name in a reflected record.
inline constexpr std::size_t kMaximumNameBytes = 256U;
/// Upper bound for stored path bytes, independent of filesystem lookup.
inline constexpr std::size_t kMaximumPathBytes = 4096U;
/// Limit the number of CPU identifiers supplied by a request.
inline constexpr std::size_t kMaximumCpuIdentifiers = 4096U;

/// Check a CPU selection for negative or repeated entries without reordering the input.
/// An empty selection passes. Availability on the current host is checked separately.
[[nodiscard]] inline bool unique_nonnegative_identifiers(const std::span<const int> identifiers) {
  if (std::ranges::any_of(identifiers, [](const int identifier) { return identifier < 0; })) {
    return false;
  }
  std::vector<int> ordered(identifiers.begin(), identifiers.end());
  std::ranges::sort(ordered);
  return std::ranges::adjacent_find(ordered) == ordered.end();
}

/// Default classification for field annotations. Concrete bounds opt into their own category.
struct Annotation {
  /// A lower numeric bound can be read from the annotation.
  static constexpr bool is_minimum = false;
  /// An upper numeric bound can be read from the annotation.
  static constexpr bool is_maximum = false;
  /// Floating-point validation must reject infinities and NaNs.
  static constexpr bool is_finite = false;
  /// The annotation constrains the shortest accepted encoding.
  static constexpr bool is_min_bytes = false;
  /// The annotation limits encoded bytes.
  static constexpr bool is_max_bytes = false;
  /// The annotation limits the number of entries.
  static constexpr bool is_max_items = false;
  /// Compare the stateless base subobjects of two annotations.
  constexpr bool operator==(const Annotation&) const noexcept = default;
};

/// Identify an output supplied for a concrete run. Composed settings own their output policy.
struct RuntimeDestination : Annotation {};

/// Typed inclusive floor for a numeric field.
template <class Value>
struct Minimum : Annotation {
  /// Original bound before conversion to the shared numeric representation.
  Value value;
  /// Select the lower-bound projection during reflection.
  static constexpr bool is_minimum = true;

  /// Preserve the type of the supplied minimum for schema generation.
  constexpr explicit Minimum(const Value input) noexcept : value(input) {}
};

/// Typed inclusive ceiling for a numeric field.
template <class Value>
struct Maximum : Annotation {
  /// Upper bound in the annotation's original numeric type.
  Value value;
  /// Select the upper-bound projection during reflection.
  static constexpr bool is_maximum = true;

  /// Retain the supplied maximum for compile-time projection.
  constexpr explicit Maximum(const Value input) noexcept : value(input) {}
};

/// Require a finite floating-point value even when no range is specified.
struct Finite : Annotation {
  /// Enable the nonfinite check before numeric comparisons.
  static constexpr bool is_finite = true;
};

/// Specify a lower limit on the number of bytes in a value.
struct MinBytes : Annotation {
  /// Shortest acceptable representation, in bytes.
  std::size_t value;
  /// Select the minimum-length projection.
  static constexpr bool is_min_bytes = true;

  /// Record the minimum length without inspecting a runtime value.
  constexpr explicit MinBytes(const std::size_t input) noexcept : value(input) {}
};

/// Bound encoded storage for a value or each string in a text sequence.
struct MaxBytes : Annotation {
  /// Maximum bytes allowed for one encoded value.
  std::size_t value;
  /// Select the byte-budget projection.
  static constexpr bool is_max_bytes = true;

  /// Store a byte limit for reflection and ingress validation.
  constexpr explicit MaxBytes(const std::size_t input) noexcept : value(input) {}
};

/// Bound collection length independently of element size.
struct MaxItems : Annotation {
  /// Maximum number of elements in one collection.
  std::size_t value;
  /// Select the item-count projection.
  static constexpr bool is_max_items = true;

  /// Store the declared item budget for the consuming schema.
  constexpr explicit MaxItems(const std::size_t input) noexcept : value(input) {}
};

/// Character sets recognized by fixed-capacity text fields.
enum class FixedTextCharacterPolicy : unsigned char {
  /// Bytes from space through tilde, including both endpoints.
  PrintableAscii,
};

/// Admit only nonempty strings within a fixed byte and character budget.
struct FixedText : Annotation {
  /// Largest permitted string length in bytes.
  std::size_t capacity;
  /// Restriction applied to every byte after the size check.
  FixedTextCharacterPolicy characters;

  /// Return false for empty, oversized or disallowed text and unknown character policies.
  [[nodiscard]] constexpr bool accepts(const std::string_view value) const noexcept {
    if (value.empty() || value.size() > capacity)
      return false;
    switch (characters) {
      case FixedTextCharacterPolicy::PrintableAscii:
        return std::ranges::all_of(
            value, [](const unsigned char item) { return item >= 0x20U && item < 0x7fU; });
    }
    return false;
  }
};

/// Describe the field's role to a UI. Validation constraints are declared separately.
enum class PresentationKind : unsigned char {
  /// Use the ordinary presentation for the member type.
  Default,
  /// A named configuration selectable as a preset.
  Preset,
  /// A filesystem location.
  Path,
  /// An optimizer step size such as the encoder learning rate.
  LearningRate,
  /// A decay or retention coefficient such as exponential moving average decay.
  Decay,
  /// A norm value such as a gradient clipping threshold.
  Norm,
  /// A normalized quantity in the closed interval from zero to one.
  UnitInterval,
};

/// Carry a presentation hint entirely in the annotation type.
template <PresentationKind Kind>
struct Presentation : Annotation {
  /// Hint consumed by native projections of the field.
  static constexpr PresentationKind kind = Kind;
};

/// Associate a field with the native owner of its selectable rows.
template <class Provider>
struct CatalogProvider : Annotation {
  /// Provider used to derive the catalog row schema.
  using provider_type = Provider;
};

/// Indicate whether an annotation supplies a typed catalog.
template <class>
inline constexpr bool is_catalog_provider_annotation = false;

/// Enable catalog projection for every concrete provider specialization.
template <class Provider>
inline constexpr bool is_catalog_provider_annotation<CatalogProvider<Provider>> = true;

/// Distinguish field policy failures without carrying formatted UI text.
enum class Violation : unsigned char {
  /// The value failed a rule without a more specific category.
  InvalidValue,
  /// A finite field received NaN or infinity.
  NonFinite,
  /// The number is strictly smaller than the declared minimum.
  BelowMinimum,
  /// The number exceeds the declared maximum.
  AboveMaximum,
  /// The encoded representation is shorter than required.
  TooFewBytes,
  /// The encoded representation exceeds its byte budget.
  TooManyBytes,
  /// The number of entries exceeds the collection limit.
  TooManyItems,
};

/// Pair an offending field with a machine-readable reason for rejection.
struct ValidationError {
  /// Borrowed name whose storage must remain valid while the error is inspected.
  std::string_view field;
  /// Failed constraint selected by the validator.
  Violation violation;
};

/// Limits projected once from native member annotations for shared use by
/// parsers, schema generation, mutation and persistence.
struct FieldConstraint {
  /// Require finite floating-point values before checking bounds.
  bool finite = false;
  /// Distinguish an explicit lower bound of zero from an absent bound.
  bool has_minimum = false;
  /// Activate the upper bound even when its value is zero.
  bool has_maximum = false;
  /// Inclusive floor consulted only when has_minimum is set.
  long double minimum = 0.0L;
  /// Inclusive ceiling consulted only when has_maximum is set.
  long double maximum = 0.0L;
  /// Minimum length of an encoded value. Zero admits empty text.
  std::size_t minimum_bytes = 0U;
  /// Inclusive byte budget, with zero indicating no upper limit.
  std::size_t maximum_bytes = 0U;
  /// Inclusive element budget, with zero indicating no item limit.
  std::size_t maximum_items = 0U;
  /// Compare all flags and stored limits, including inactive numeric bounds.
  constexpr bool operator==(const FieldConstraint&) const noexcept = default;
};

/// Test finite-value requirements and active inclusive bounds after numeric promotion.
template <class Number>
[[nodiscard]] constexpr bool satisfies(const Number value,
                                       const FieldConstraint& constraint) noexcept {
  if constexpr (std::is_floating_point_v<Number>) {
    if (constraint.finite && !std::isfinite(value))
      return false;
  }
  const long double numeric = static_cast<long double>(value);
  return (!constraint.has_minimum || numeric >= constraint.minimum) &&
         (!constraint.has_maximum || numeric <= constraint.maximum);
}

/// Report the first failed check in order of finiteness, lower bound and upper bound.
/// A NaN is unordered, so a finite constraint is needed to diagnose it.
/// @return No value when none of these checks identifies a violation.
template <class Number>
[[nodiscard]] constexpr std::optional<Violation> numeric_violation(
    const Number value, const FieldConstraint& constraint) noexcept {
  if constexpr (std::is_floating_point_v<Number>) {
    if (constraint.finite && !std::isfinite(value))
      return Violation::NonFinite;
  }
  const long double numeric = static_cast<long double>(value);
  if (constraint.has_minimum && numeric < constraint.minimum)
    return Violation::BelowMinimum;
  if (constraint.has_maximum && numeric > constraint.maximum)
    return Violation::AboveMaximum;
  return std::nullopt;
}

/// Compare a byte length against a literal maximum. A zero maximum admits only empty text.
[[nodiscard]] constexpr bool bounded_text(const std::string_view value,
                                          const std::size_t maximum) noexcept {
  return value.size() <= maximum;
}

/// Check the native path byte length without resolving or accessing the filesystem.
[[nodiscard]] inline bool satisfies(const std::filesystem::path& value,
                                    const FieldConstraint& constraint) noexcept {
  return value.native().size() >= constraint.minimum_bytes &&
         (constraint.maximum_bytes == 0U || value.native().size() <= constraint.maximum_bytes);
}

/// Check the encoded byte count. Character validity is a separate policy.
[[nodiscard]] constexpr bool satisfies(const std::string_view value,
                                       const FieldConstraint& constraint) noexcept {
  return value.size() >= constraint.minimum_bytes &&
         (constraint.maximum_bytes == 0U || value.size() <= constraint.maximum_bytes);
}

/// Check only the size of a collection. A zero item budget leaves the count unrestricted.
template <class Container>
[[nodiscard]] constexpr bool satisfies_item_count(const Container& value,
                                                  const FieldConstraint& constraint) noexcept {
  return constraint.maximum_items == 0U || value.size() <= constraint.maximum_items;
}
}  // namespace mmltk::frameworks::reflection
