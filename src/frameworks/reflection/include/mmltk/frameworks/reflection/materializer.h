#pragma once
#include <array>
#include <meta>
#include <type_traits>

namespace mmltk::frameworks::reflection {
struct FieldPolicyMaterializer;

/// Select the declarations a record policy can inspect at compile time.
enum class MaterializerQuery {
  /// Default field and base selection. Request it by omitting the policy's query member.
  NonstaticDataMembers,
  /// Explicit opt-in for policies that need declarations such as member functions.
  AllMembers,
};

/// Compile-time inputs and checks shared by reflection policies, record traversal and
/// accessors.
namespace detail {
/// Test whether any annotation on Owner marks its representation as private to a relation.
template <class Owner>
[[nodiscard]] consteval bool opaque_relation_storage_owner() {
  bool opaque = false;
  template for (constexpr auto annotation :
                std::define_static_array(std::meta::annotations_of(^^Owner))) {
    /// Inspect the marker on the annotation type without constructing a policy object.
    using Annotation = std::remove_cvref_t<typename[:std::meta::type_of(annotation):]>;
    if constexpr (requires { Annotation::is_opaque_relation_storage; })
      opaque = opaque || Annotation::is_opaque_relation_storage;
  }
  return opaque;
}

/// Provide an enum policy with declarations before conversion to names and values.
template <class Owner>
struct EnumMaterializationInput final {
  /// Reflections in source order, including enumerators that share a value.
  inline static constexpr auto enumerators =
      std::define_static_array(std::meta::enumerators_of(^^Owner));
};

/// Allow policies to inspect the complete member list of a record with ordinary storage.
template <class Owner>
  requires(!opaque_relation_storage_owner<Owner>())
struct AllMemberMaterializationInput final {
  /// Direct declarations, including nonpublic members, for the policy to filter.
  inline static constexpr auto members = std::define_static_array(
      std::meta::members_of(^^Owner, std::meta::access_context::unchecked()));
};

/// Keep direct fields and base classes separate so the policy controls inheritance traversal.
template <class Owner>
  requires(!opaque_relation_storage_owner<Owner>())
struct FieldMaterializationInput final {
  /// Nonstatic data members in declaration order, including private fields.
  inline static constexpr auto members = std::define_static_array(
      std::meta::nonstatic_data_members_of(^^Owner, std::meta::access_context::unchecked()));
  /// Direct base specifiers for recovering base types and their order.
  inline static constexpr auto bases = std::define_static_array(
      std::meta::bases_of(^^Owner, std::meta::access_context::unchecked()));
};

/// Restrict raw access to an opaque record's declarations to FieldPolicyMaterializer.
template <class Owner>
  requires(opaque_relation_storage_owner<Owner>())
class OpaqueFieldMaterializationInput final {
  friend struct ::mmltk::frameworks::reflection::FieldPolicyMaterializer;
  /// Private input for deriving constraints and checking defaults without publishing pointers.
  inline static constexpr auto members = std::define_static_array(
      std::meta::nonstatic_data_members_of(^^Owner, std::meta::access_context::unchecked()));
  /// Inheritance information retained for structural checks on opaque storage.
  inline static constexpr auto bases = std::define_static_array(
      std::meta::bases_of(^^Owner, std::meta::access_context::unchecked()));
};
}  // namespace detail

/// Invoke policy with Owner and its reflection input, returning the policy's result. Enums
/// supply enumerators. Records supply fields and bases unless the policy explicitly requests
/// AllMembers. Opaque relation storage has a separate entry point.
template <class Owner, class Policy>
  requires(!detail::opaque_relation_storage_owner<Owner>())
[[nodiscard]] consteval auto materialize(Policy policy) {
  if constexpr (std::is_enum_v<Owner>) {
    return policy.template operator()<Owner, detail::EnumMaterializationInput<Owner>>();
  } else {
    if constexpr (requires { Policy::query; }) {
      static_assert(Policy::query == MaterializerQuery::AllMembers);
      return policy.template operator()<Owner, detail::AllMemberMaterializationInput<Owner>>();
    } else {
      return policy.template operator()<Owner, detail::FieldMaterializationInput<Owner>>();
    }
  }
}

/// Materialize metadata for an owner marked as opaque. Only the field policy can inspect its
/// raw members, keeping access to stored values with the relation.
template <class Owner, class Policy>
  requires std::is_same_v<std::remove_cvref_t<Policy>, FieldPolicyMaterializer>
[[nodiscard]] consteval auto materialize_opaque_field_policy(Policy policy) {
  static_assert(detail::opaque_relation_storage_owner<Owner>());
  return policy.template operator()<Owner, detail::OpaqueFieldMaterializationInput<Owner>>();
}
}  // namespace mmltk::frameworks::reflection
