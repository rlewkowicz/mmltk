#pragma once
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

/// Common facilities shared by systems, including container traits, checked arithmetic and resource
/// management.
namespace mmltk::common {
/// Mark a successful container match and expose its declared element type. Normalize outer
/// references and qualifiers before matching. Span elements retain their declared const
/// qualification.
template <class Element>
struct ContainerElement : std::true_type {
  /// Element type preserving qualifiers such as const on a span's elements.
  using value_type = Element;
};

/// Report false unless the inspected type is exactly an optional specialization.
template <class>
struct IsOptional : std::false_type {};

/// Recognize an optional and expose its contained value type.
template <class Value>
struct IsOptional<std::optional<Value>> : ContainerElement<Value> {};

/// Reject nonvector types and outer qualifiers that callers have not removed.
template <class>
struct IsVector : std::false_type {};

/// Match a vector with any allocator and expose its element type.
template <class Value, class Allocator>
struct IsVector<std::vector<Value, Allocator>> : ContainerElement<Value> {};

/// Report false for types other than an exact standard array specialization.
template <class>
struct IsArray : std::false_type {};

/// Expose the element type and fixed length of a standard array.
template <class Value, std::size_t Extent>
struct IsArray<std::array<Value, Extent>> : ContainerElement<Value> {
  /// Compile-time element count, including zero for an empty array.
  static constexpr std::size_t extent = Extent;
};

/// Require an exact span specialization regardless of the element type.
template <class>
struct IsSpan : std::false_type {};

/// Match fixed and dynamic spans while preserving the element's cv-qualification.
template <class Value, std::size_t Extent>
struct IsSpan<std::span<Value, Extent>> : ContainerElement<Value> {
  /// Declared element count or the dynamic extent sentinel for a runtime-sized span.
  static constexpr std::size_t extent = Extent;
};
}  // namespace mmltk::common
