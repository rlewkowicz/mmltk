#pragma once
#include <array>
#include <cstddef>
#include <meta>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"

namespace mmltk::frameworks::reflection {
/// Retain Target's annotations in static storage for compile-time iteration in declaration
/// order.
template <std::meta::info Target>
[[nodiscard]] consteval auto reflected_annotations() {
  return std::define_static_array(std::meta::annotations_of(Target));
}

/// Extract the sole annotation as Annotation. Compilation fails for a missing, repeated or
/// incompatible annotation.
template <std::meta::info Target, class Annotation>
[[nodiscard]] consteval Annotation reflected_annotation() {
  constexpr auto annotations = reflected_annotations<Target>();
  static_assert(annotations.size() == 1U);
  return std::meta::extract<Annotation>(annotations[0]);
}

/// Count occurrences whose annotation type satisfies the predicate. The predicate takes a type
/// argument and no runtime arguments.
template <std::meta::info Target, class Predicate>
[[nodiscard]] consteval std::size_t reflected_annotation_count(
    [[maybe_unused]] Predicate predicate) {
  std::size_t count = 0U;
  template for (constexpr auto annotation : reflected_annotations<Target>()) {
    /// Unqualified type passed to the predicate even when the annotation object is const.
    using AnnotationType = std::remove_cvref_t<typename[:std::meta::type_of(annotation):]>;
    if (predicate.template operator()<AnnotationType>())
      ++count;
  }
  return count;
}

/// One enumerator declaration. Aliases retain separate entries in declaration order.
template <class Enum>
  requires std::is_enum_v<Enum>
struct EnumEntry final {
  /// Unqualified C++ identifier backed by static storage.
  std::string_view name;
  /// Declared value, which can differ from the entry's position.
  Enum value;
};

/// Convert enum reflections to ordinary values for use outside the reflection query.
struct EnumMaterializer final {
  /// Build one name and value pair per declaration supplied by Reflection, preserving order.
  template <class Enum, class Reflection>
    requires std::is_enum_v<Enum>
  [[nodiscard]] consteval auto operator()() const {
    std::array<EnumEntry<Enum>, Reflection::enumerators.size()> result{};
    std::size_t index = 0U;
    template for (constexpr auto enumerator : Reflection::enumerators) {
      result[index++] = {
        std::define_static_string(std::meta::identifier_of(enumerator)),
                 [:enumerator:],
      };
    }
    return result;
  }
};

/// Shared array instantiated when the enum owner publishes its registration overload.
template <class Enum>
  requires std::is_enum_v<Enum>
inline constexpr auto kReflectedEnumEntries = materialize<Enum>(EnumMaterializer{});

/// Place after the complete enum in its namespace. The overload exposes the array to consumers
/// through argument-dependent lookup.
#define MMLTK_REFLECT_ENUM(Type)                                                            \
  [[nodiscard]] consteval const auto& materialized_enum_entries(std::type_identity<Type>) { \
    return ::mmltk::frameworks::reflection::kReflectedEnumEntries<Type>;                    \
  }

/// Reject unregistered enum types when lookup finds no owner-provided overload.
template <class Enum>
  requires std::is_enum_v<Enum>
consteval void materialized_enum_entries(std::type_identity<Enum>) = delete;

/// Return the registered array by value, preserving sparse values and aliases.
template <class Enum>
  requires std::is_enum_v<Enum>
[[nodiscard]] consteval auto enum_entries() {
  return materialized_enum_entries(std::type_identity<Enum>{});
}

/// Check whether each value equals its zero-based declaration position before indexing storage
/// by enum value.
template <class Enum>
  requires std::is_enum_v<Enum>
[[nodiscard]] consteval bool enum_values_match_positions() {
  /// Common arithmetic type for comparing the underlying value with an array index.
  using Position = std::common_type_t<std::underlying_type_t<Enum>, std::size_t>;
  Position position{};
  for (const auto entry : enum_entries<Enum>())
    if (static_cast<Position>(entry.value) != position++)
      return false;
  return true;
}

/// Accept any declared value, including aliases. Unnamed values in gaps return false.
template <class Enum>
  requires std::is_enum_v<Enum>
[[nodiscard]] constexpr bool enum_contains(const Enum value) noexcept {
  for (const auto entry : enum_entries<Enum>()) {
    if (entry.value == value)
      return true;
  }
  return false;
}

/// Return the first declared identifier for value, or an empty view for an unnamed value.
template <class Enum>
  requires std::is_enum_v<Enum>
[[nodiscard]] constexpr std::string_view enum_name(const Enum value) noexcept {
  for (const auto entry : enum_entries<Enum>()) {
    if (entry.value == value)
      return entry.name;
  }
  return {};
}

/// Match a complete, case-sensitive C++ identifier, returning no value for an unknown name.
template <class Enum>
  requires std::is_enum_v<Enum>
[[nodiscard]] constexpr std::optional<Enum> try_enum_from_name(
    const std::string_view name) noexcept {
  for (const auto entry : enum_entries<Enum>()) {
    if (entry.name == name)
      return entry.value;
  }
  return std::nullopt;
}

/// Resolve an enumerator by exact identifier.
/// @throws std::runtime_error with the supplied text if name is unknown.
template <class Enum>
  requires std::is_enum_v<Enum>
[[nodiscard]] Enum enum_from_name(const std::string_view name) {
  if (const auto value = try_enum_from_name<Enum>(name))
    return *value;
  throw std::runtime_error("invalid reflected enum value: " + std::string(name));
}

/// Prefer the unqualified type identifier. Fall back to the compiler's display text for types
/// without an identifier.
template <class T>
[[nodiscard]] consteval std::string_view type_name() {
  if constexpr (std::meta::has_identifier(^^T)) {
    return std::meta::identifier_of(^^T);
  }
  return std::meta::display_string_of(^^T);
}

/// Return the compiler's display text for a reflected constant. Use materialized_member_name
/// when a field identifier is required.
template <auto Member>
[[nodiscard]] consteval std::string_view member_name() {
  return std::meta::display_string_of(std::meta::reflect_constant(Member));
}
}  // namespace mmltk::frameworks::reflection
