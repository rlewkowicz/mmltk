#pragma once
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include "common/types/container_shape.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/cbor_wire.h"

namespace mmltk::controller::browser::application_schema_detail {
/// Use the canonical enum materialization to test whether browser projection can enumerate a type.
using frameworks::reflection::materialized_enum_entries;
/// Use materialized field policies to recognize records at the application boundary.
using frameworks::reflection::materialized_field_policies;
/// Select the value shapes supported by a specific Rust projection.
enum class BoundaryProjection : std::uint8_t {
  /// Check values exchanged with live systems through the browser protocol.
  Runtime,
  /// Check values embedded in generated static catalog rows.
  Catalog,
};
/// Determine at compile time whether the entire reachable shape fits the chosen projection.
template <BoundaryProjection Projection, class Value>
[[nodiscard]] consteval bool boundary_projectable();

/// Check a value recursively against the runtime binding rules.
template <class Value>
[[nodiscard]] consteval bool runtime_boundary_projectable() {
  return boundary_projectable<BoundaryProjection::Runtime, Value>();
}

/// Default classification for types that cannot enumerate variant alternatives.
template <class>
struct Variant final {
  /// Absence of a variant specialization leaves alternative traversal disabled.
  static constexpr bool value = false;
};

/// Expose the complete declared alternative pack of a standard variant.
template <class... Value>
struct Variant<std::variant<Value...>> final {
  /// Mark this type as eligible for typed alternative traversal.
  static constexpr bool value = true;

  /// Invoke a type visitor once for each alternative in declaration order.
  template <class Visitor>
  static constexpr void Visit(Visitor&& visitor) {
    (visitor.template operator()<Value>(), ...);
  }
};
/// Identify optional storage and recover the represented value type.
template <class T>
using Optional = common::IsOptional<T>;
/// Detect fixed arrays and expose their compile-time extent.
template <class T>
using StaticArray = common::IsArray<T>;
/// Recognize inline vectors with a declared capacity in the projection rules.
using frameworks::reflection::IsInplaceVector;

/// Reject unsupported containers before attempting to select their element type.
template <class>
struct Sequence final : std::false_type {};

/// Expose owned vector, array and inline-vector elements with their applicable bounds.
template <class T>
  requires(common::IsVector<T>::value || StaticArray<T>::value || IsInplaceVector<T>::value)
struct Sequence<T> final : common::ContainerElement<typename T::value_type> {
  /// True when the container type fixes an extent or capacity.
  static constexpr bool bounded = StaticArray<T>::value || IsInplaceVector<T>::value;
  /// Array length or inline capacity, with zero for an ordinary growable vector.
  static constexpr std::size_t extent = [] {
    if constexpr (StaticArray<T>::value)
      return StaticArray<T>::extent;
    if constexpr (IsInplaceVector<T>::value)
      return IsInplaceVector<T>::capacity;
    return std::size_t{0};
  }();
};

/// Recognize owned byte containers for Rust projection. Borrowed spans have no binding.
template <class T>
struct ByteSequence final
    : std::bool_constant<Sequence<T>::value && frameworks::reflection::kByteSequence<T>> {
  /// Byte capacity inherited from the container, with zero denoting a dynamic buffer.
  static constexpr std::size_t extent = Sequence<T>::extent;
};

/// Accept unannotated types or require one printable ASCII policy, matching character storage and
/// an unsigned size able to hold its capacity.
template <class Type>
[[nodiscard]] consteval bool valid_fixed_text_shape() {
  /// Read fixed-text annotations and inspect the reflected storage fields.
  namespace reflection = frameworks::reflection;
  constexpr auto annotations = reflection::fixed_text_annotation_count<Type>();
  if constexpr (annotations == 0U) {
    return true;
  } else if constexpr (annotations != 1U) {
    return false;
  } else {
    constexpr auto policy = reflection::fixed_text_policy_of<Type>();
    if (policy.capacity == 0U ||
        policy.characters != reflection::FixedTextCharacterPolicy::PrintableAscii)
      return false;
    bool bytes = false;
    bool size = false;
    reflection::visit_record_fields<Type>([&]<class Declaration>(const auto& fact) {
      /// Member type checked against the required character array or unsigned count.
      using Field = typename Declaration::member_type;
      if (fact.member_name == "bytes") {
        if constexpr (ByteSequence<Field>::value && Sequence<Field>::value)
          bytes = ByteSequence<Field>::extent == policy.capacity &&
                  std::same_as<typename Sequence<Field>::value_type, char>;
      } else if (fact.member_name == "size") {
        if constexpr (std::unsigned_integral<Field>)
          size = std::numeric_limits<Field>::max() >= policy.capacity;
      }
    });
    return reflection::record_field_count<Type>() == 2U && bytes && size;
  }
}
/// Require a materialized native field policy for record traversal.
template <class Value>
concept ReflectedObject = requires { materialized_field_policies(std::type_identity<Value>{}); };
/// Require an enum whose reflected entries can be enumerated.
template <class Value>
concept ReflectedEnum =
    std::is_enum_v<Value> && requires { materialized_enum_entries(std::type_identity<Value>{}); };
/// Check the provider's typed rows, stable naming, row key function and validation interface.
template <class Provider>
concept ProjectableCatalogProvider = requires(const typename Provider::row_type& row) {
  { Provider::identity } -> std::convertible_to<std::string_view>;
  { Provider::rows } -> std::same_as<const std::span<const typename Provider::row_type>&>;
  { Provider::valid() } -> std::same_as<bool>;
  { Provider::row_key(row) } -> std::convertible_to<std::string_view>;
};

/// Recognize scalar, path, text, dynamic value and void forms supported at runtime.
template <class Value>
[[nodiscard]] consteval bool runtime_scalar_projectable() {
  /// Normalized candidate for a built-in runtime conversion.
  using Type = std::remove_cvref_t<Value>;
  return std::same_as<Type, void> || frameworks::reflection::kReflectedIntegerScalar<Type> ||
         std::same_as<Type, float> || std::same_as<Type, double> || std::same_as<Type, std::byte> ||
         std::same_as<Type, std::string> || std::same_as<Type, std::filesystem::path> ||
         std::same_as<Type, frameworks::serialization::wire::Value> ||
         std::same_as<Type, frameworks::serialization::wire::FlatValue>;
}

template <BoundaryProjection Projection, class Value>
[[nodiscard]] consteval bool boundary_projectable() {
  /// Underlying shape recursively tested against the runtime or catalog rules.
  using Type = std::remove_cvref_t<Value>;
  if constexpr (Optional<Type>::value) {
    return boundary_projectable<Projection, typename Optional<Type>::value_type>();
  } else if constexpr (ByteSequence<Type>::value) {
    return Projection == BoundaryProjection::Runtime;
  } else if constexpr (Sequence<Type>::value) {
    if constexpr (Projection == BoundaryProjection::Catalog) {
      if constexpr (!StaticArray<Type>::value) {
        return false;
      } else {
        return StaticArray<Type>::extent != 0U &&
               boundary_projectable<Projection, typename Sequence<Type>::value_type>();
      }
    } else {
      return boundary_projectable<Projection, typename Sequence<Type>::value_type>();
    }
  } else if constexpr (Variant<Type>::value) {
    if constexpr (Projection == BoundaryProjection::Catalog)
      return false;
    bool supported = true;
    Variant<Type>::Visit([&]<class Alternative>() {
      supported = supported && boundary_projectable<Projection, Alternative>();
    });
    return supported;
  } else if constexpr (std::is_enum_v<Type>) {
    return ReflectedEnum<Type>;
  } else if constexpr (ReflectedObject<Type> && !std::same_as<Type, std::string> &&
                       !std::same_as<Type, std::filesystem::path>) {
    bool supported = frameworks::reflection::unique_record_field_names<Type>() &&
                     (Projection == BoundaryProjection::Catalog || valid_fixed_text_shape<Type>());
    frameworks::reflection::visit_record_fields<Type>([&]<class Declaration>(const auto&) {
      /// Member storage checked recursively under the enclosing record's projection policy.
      using Field = typename Declaration::member_type;
      supported = supported && boundary_projectable<Projection, Field>();
    });
    return supported;
  } else if constexpr (Projection == BoundaryProjection::Catalog) {
    return std::same_as<Type, std::string_view> ||
           (runtime_scalar_projectable<Type>() && !std::same_as<Type, void> &&
            !std::same_as<Type, std::string> && !std::same_as<Type, std::filesystem::path> &&
            !std::same_as<Type, std::byte> &&
            !std::same_as<Type, frameworks::serialization::wire::Value> &&
            !std::same_as<Type, frameworks::serialization::wire::FlatValue>);
  } else {
    return runtime_scalar_projectable<Type>();
  }
}

/// Verify a complete value can be embedded in a generated Rust catalog.
template <class Value>
[[nodiscard]] consteval bool catalog_boundary_projectable() {
  return boundary_projectable<BoundaryProjection::Catalog, Value>();
}

/// Reject providers whose interface, declared invariants or row representation cannot support
/// static projection.
template <class Provider>
consteval void validate_catalog_provider() {
  static_assert(ProjectableCatalogProvider<Provider>,
                "catalog provider lacks the typed projection surface");
  if constexpr (ProjectableCatalogProvider<Provider>) {
    static_assert(Provider::valid(), "reflected catalog provider is invalid");
    /// Row type checked against the stricter static catalog rules.
    using Row = typename Provider::row_type;
    static_assert(ReflectedObject<Row>, "catalog provider row type must be reflected");
    static_assert(catalog_boundary_projectable<Row>(),
                  "catalog row contains a type unsupported by static Rust projection");
  }
}
}  // namespace mmltk::controller::browser::application_schema_detail
