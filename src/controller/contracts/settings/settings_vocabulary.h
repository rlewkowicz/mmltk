#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include <array>
#include <concepts>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include "mmltk/frameworks/reflection/member_path.h"
#include "common/types/container_shape.h"
#include "frameworks/reflection/record_projection.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

/// Define the common field classification used for publication, mutation and settings capacity
/// accounting.
namespace mmltk::controller::contracts::settings_vocabulary {
/// Recognize optional storage before projecting presence or contained values.
template <class T>
using is_optional = common::IsOptional<T>;
/// Identify resizable collections treated as individual settings values.
template <class T>
using is_vector = common::IsVector<T>;
/// Identify fixed-size collections treated as individual settings values.
template <class T>
using is_array = common::IsArray<T>;
/// Recognize values persisted as a unit, including records that require dedicated mutation
/// commands.
template <class T>
inline constexpr bool is_leaf_v = [] {
  /// Unqualified storage type used to classify terminal values.
  using U = std::remove_cvref_t<T>;
  return std::same_as<U, backend::media::live::LiveDetectionPolicy> ||
         std::same_as<U, mmltk::backend::models::rfdetr::TrainLaneConfiguration> ||
         std::is_arithmetic_v<U> || std::is_enum_v<U> || std::same_as<U, std::string> ||
         std::same_as<U, std::string_view> || std::same_as<U, std::filesystem::path> ||
         is_optional<U>::value || is_vector<U>::value || is_array<U>::value;
}();
/// Expose optional deployment and calibration records as a presence toggle plus their individual
/// fields. Treat stored aggregates that lack edit permission separately from browser mutation
/// targets.
template <class T>
inline constexpr bool editable_optional_record_v = [] {
  if constexpr (is_optional<T>::value) {
    /// Underlying optional payload checked for structured editing support.
    using Record = typename is_optional<T>::value_type;
    return std::same_as<Record, backend::models::rfdetr::DeploymentBuild> ||
           std::same_as<Record, backend::models::rfdetr::DeploymentCalibration>;
  } else
    return false;
}();
/// Project an editable optional record as a Boolean presence setting.
template <class T>
using settings_leaf_type = std::conditional_t<editable_optional_record_v<T>, bool, T>;
/// Identify storage types that support ordinary scalar, optional or flat collection edits.
template <class T>
inline constexpr bool is_mutable_leaf_v = [] {
  /// Storage type after removing references and qualifiers for edit admission.
  using U = std::remove_cvref_t<T>;
  if constexpr (editable_optional_record_v<U>)
    return true;
  else if constexpr (is_optional<U>::value) {
    return is_mutable_leaf_v<typename is_optional<U>::value_type>;
  } else if constexpr (is_vector<U>::value || is_array<U>::value) {
    /// Collection element type checked against the supported flat value types.
    using Element = typename U::value_type;
    return std::is_arithmetic_v<Element> || std::is_enum_v<Element> ||
           std::same_as<Element, std::string> || std::same_as<Element, std::filesystem::path>;
  } else {
    return std::is_arithmetic_v<U> || std::is_enum_v<U> || std::same_as<U, std::string> ||
           std::same_as<U, std::filesystem::path>;
  }
}();
/// Detect one ownership marker and reject duplicate occurrences during compilation.
template <class Declaration, class Marker>
inline constexpr bool has_annotation_v = [] {
  std::size_t count = 0U;
  Declaration::VisitAnnotations([&]<class Annotation>(const Annotation&) {
    count += std::same_as<std::remove_cvref_t<Annotation>, Marker> ? 1U : 0U;
  });
  if (count > 1U)
    throw "settings declaration has duplicate ownership annotations";
  return count == 1U;
}();
/// Identify fields reserved for durable storage metadata.
template <class Declaration>
inline constexpr bool is_persistence_metadata_v =
    has_annotation_v<Declaration, reflection::PersistenceMetadata>;
/// Allow supported leaf edits only outside persistence metadata and runtime-owned destinations.
template <class Declaration, class T>
inline constexpr bool is_mutable_member_v =
    is_mutable_leaf_v<T> && !is_persistence_metadata_v<Declaration> &&
    !has_annotation_v<Declaration, mmltk::frameworks::reflection::RuntimeDestination>;
/// Determines how a settings field participates in traversal and mutation.
enum class FieldKind {
  /// Descend into the members of a structured record.
  Branch,
  /// Publish a single value at the current path.
  Leaf,
  /// Publish a Boolean toggle and traverse the optional record's members.
  Presence,
  /// Keep relation-owned storage outside ordinary leaf traversal.
  Opaque
};

/// Helpers for reaching settings through optional and nested ancestors.
namespace detail {
/// Walk declarations without storage. Missing optionals stop reads, lend temporary defaults or
/// materialize during edits.
template <bool Defaults, class Child, class Visitor, class... Values>
constexpr void descend(Visitor&& visitor, Values&... values) {
  if constexpr (sizeof...(Values) == 0U)
    visitor();
  else if constexpr (editable_optional_record_v<Child>) {
    auto& value = (values, ...);
    if (value)
      visitor(*value);
    else if constexpr (Defaults)
      visitor(typename Child::value_type{});
    else if constexpr (!std::is_const_v<std::remove_reference_t<decltype(value)>>)
      visitor(value.emplace());
  } else
    visitor(values...);
}

/// Invoke the visitor once the containing object has been reached.
template <class Object, class Visitor>
constexpr void with_parent(Object& object, Visitor& visitor) {
  visitor(object);
}

/// Follow the remaining parent members, respecting optional presence and constness.
template <class Object, class Visitor, class Parent, class... Rest>
constexpr void with_parent(Object& object, Visitor& visitor, std::type_identity<Parent>,
                           std::type_identity<Rest>... rest) {
  descend<false, typename Parent::member_type>(
      [&](auto& child) { with_parent(child, visitor, rest...); }, object.*Parent::pointer);
}
}  // namespace detail

/// Compile-time description of a setting within its full ancestry.
template <class Root, class Owner, class Declaration, class... Parents>
struct Field final {
  /// Aggregate from which the field path starts.
  using root_type = Root;
  /// Record declaring the member, including inherited fields.
  using owner_type = Owner;
  /// Reflected member supplying the pointer and policy annotations.
  using declaration = Declaration;
  /// Concrete type held by the native object.
  using storage_type = typename Declaration::member_type;
  /// Type exposed to consumers after projecting optional presence.
  using value_type = settings_leaf_type<storage_type>;
  /// Traversal role determined from the native storage shape.
  static constexpr FieldKind kind = frameworks::reflection::kOpaqueRelationStorage<storage_type>
                                        ? FieldKind::Opaque
                                    : editable_optional_record_v<storage_type> ? FieldKind::Presence
                                    : is_leaf_v<storage_type>                  ? FieldKind::Leaf
                                                                               : FieldKind::Branch;
  /// Whether the field contributes one entry to the public leaf index.
  static constexpr bool leaf = kind == FieldKind::Leaf || kind == FieldKind::Presence;
  /// Whether ordinary settings commands may write this location.
  static constexpr bool editable = leaf && is_mutable_member_v<Declaration, storage_type>;
  /// Build a typed accessor for a different member under the same ancestors.
  template <auto Member>
  static constexpr auto sibling = frameworks::reflection::member_path<Parents::pointer..., Member>;
  /// Full member path from the root to this declaration.
  static constexpr auto accessor = sibling<Declaration::pointer>;
  /// Static textual spelling of the complete accessor.
  static constexpr std::string_view path = std::define_static_string(
      frameworks::reflection::reflected_member_path<Root, accessor>().view());

  /// Visit enclosing declarations in order from root toward the owning record.
  template <class Visitor>
  static constexpr void VisitAncestors(Visitor&& visitor) {
    (visitor.template operator()<Parents>(), ...);
  }

  /// Visit a reachable value or presence flag. Mutable access installs missing ancestors and
  /// applies toggle changes.
  template <class Object, class Visitor>
  static constexpr bool access(Object& object, Visitor&& visitor) {
    bool visited = false;
    auto apply = [&](auto& parent) {
      auto& value = parent.*Declaration::pointer;
      if constexpr (kind == FieldKind::Presence) {
        bool present = value.has_value();
        visitor(present);
        if constexpr (!std::is_const_v<Object>) {
          if (present && !value)
            value.emplace();
          else if (!present)
            value.reset();
        }
      } else
        visitor(value);
      visited = true;
    };
    detail::with_parent(object, apply, std::type_identity<Parents>{}...);
    return visited;
  }
};

/// Walk owned fields with optional defaults, expanding nested records and skipping opaque
/// internals.
template <class Root, class Type = Root, class... Parents, class Visitor, class... Values>
  requires(sizeof...(Values) <= 1U && (std::same_as<Type, Values> && ...))
constexpr void visit_fields(Visitor&& visitor, const Values&... defaults) {
  if constexpr (!frameworks::reflection::kOpaqueRelationStorage<Type>) {
    frameworks::reflection::visit_owned_record_fields<Type>([&]<class Owner, class Declaration>(
                                                                const auto& policy) {
      /// Field descriptor carrying the current member's full ancestry.
      using Context = Field<Root, Owner, Declaration, Parents...>;
      /// Child storage type used to choose optional descent behavior.
      using Storage = typename Context::storage_type;
      visitor.template operator()<Context>(policy, (defaults.*Declaration::pointer)...);
      if constexpr (Context::kind == FieldKind::Branch || Context::kind == FieldKind::Presence) {
        detail::descend<true, Storage>(
            [&](const auto&... child) {
              visit_fields<Root, frameworks::reflection::OptionalValueT<Storage>, Parents...,
                           Declaration>(visitor, child...);
            },
            (defaults.*Declaration::pointer)...);
      }
    });
  }
}

/// Count all projected leaves or only editable ones at compile time.
template <bool MutableOnly, class Root>
[[nodiscard]] consteval std::size_t count_leaves() {
  std::size_t count = 0;
  visit_fields<Root>([&]<class Context>(const auto&) {
    count += MutableOnly ? Context::editable : Context::leaf;
  });
  return count;
}

/// Return the number of published values including presence controls.
template <class T>
[[nodiscard]] consteval std::size_t leaf_count() {
  return count_leaves<false, T>();
}

/// Return the number of ordinary edit destinations for capacity planning.
template <class T>
[[nodiscard]] consteval std::size_t mutable_leaf_count() {
  return count_leaves<true, T>();
}
/// Compile-time leaf contexts in traversal order for dispatch without a runtime setter table.
template <class Root>
inline constexpr auto kLeafDeclarations = [] consteval {
  std::array<std::meta::info, leaf_count<Root>()> declarations{};
  std::size_t ordinal = 0;
  visit_fields<Root>([&]<class Context>(const auto&) {
    if constexpr (Context::leaf)
      declarations[ordinal++] = ^^Context;
  });
  return declarations;
}();
/// Recover the field context at a compile-time leaf ordinal.
template <class Root, std::size_t Ordinal>
using LeafAt = typename[:kLeafDeclarations<Root>[Ordinal]:];
/// Map static reflected paths to their traversal ordinals.
template <class Root>
inline constexpr auto kPathIndex = [] consteval {
  std::array<std::string_view, leaf_count<Root>()> paths{};
  std::size_t ordinal = 0;
  visit_fields<Root>([&]<class Context>(const auto&) {
    if constexpr (Context::leaf)
      paths[ordinal++] = Context::path;
  });
  return frameworks::reflection::OrdinalIndex<std::string_view, paths.size()>(paths);
}();

/// Dispatch an ordinal within the half-open range, returning the visitor's result or false if
/// absent.
template <class Root, std::size_t First = 0, std::size_t Last = leaf_count<Root>(), class Visitor>
constexpr bool visit_ordinal(std::size_t ordinal, Visitor&& visitor) {
  if constexpr (First == Last)
    return false;
  else if constexpr (First + 1U == Last)
    return ordinal == First && visitor.template operator()<LeafAt<Root, First>>();
  else {
    constexpr auto middle = First + (Last - First) / 2U;
    if (ordinal < middle)
      return visit_ordinal<Root, First, middle>(ordinal, visitor);
    return visit_ordinal<Root, middle, Last>(ordinal, visitor);
  }
}

/// Borrow views before and after the first dot, using an empty tail when none remains.
[[nodiscard]] constexpr std::pair<std::string_view, std::string_view> split_path(
    const std::string_view path) noexcept {
  const std::size_t separator = path.find('.');
  return separator == std::string_view::npos
             ? std::pair{path, std::string_view{}}
             : std::pair{path.substr(0U, separator), path.substr(separator + 1U)};
}

/// Find a unique settings ordinal, accepting one final dot as an empty tail.
template <class Root>
[[nodiscard]] constexpr std::optional<std::size_t> resolve_path(std::string_view path) noexcept {
  static_assert(kPathIndex<Root>.unique(), "settings paths must be unambiguous");
  if (path.ends_with('.'))
    path.remove_suffix(1U);
  return kPathIndex<Root>.find(path);
}

/// Visit a borrowed field or temporary presence flag. Reject unknown paths, absent read ancestors
/// and prohibited writes.
template <class T, class Leaf>
[[nodiscard]] constexpr bool visit_path(T& object, std::string_view path, Leaf&& leaf) {
  /// Underlying settings type shared by const and mutable lookups.
  using Root = std::remove_const_t<T>;
  const auto ordinal = resolve_path<Root>(path);
  return ordinal && visit_ordinal<Root>(*ordinal, [&]<class Context> {
           if constexpr (!std::is_const_v<T> && !Context::editable)
             return false;
           else
             return Context::access(object, [&](auto& value) {
               leaf(frameworks::reflection::materialized_member_name<
                        Context::declaration::pointer>(),
                    value);
             });
         });
}

/// Read an exact enum type at a path or return no value on absence or type mismatch.
template <class Enum, class T>
  requires std::is_enum_v<Enum>
[[nodiscard]] constexpr std::optional<Enum> read_enum(const T& object, std::string_view path) {
  std::optional<Enum> result;
  if (!visit_path(object, path, [&](auto, const auto& value) {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(value)>, Enum>)
          result = value;
      }))
    return {};
  return result;
}
}  // namespace mmltk::controller::contracts::settings_vocabulary
