#pragma once
#include <cstdint>
#include <meta>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "stable_identity.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::controller::browser {
/// Materialize the composition member sequence once for consistent system traversal.
template <class Composition>
inline constexpr auto application_system_members = frameworks::reflection::materialize<Composition>(
    []<class, class Input>() consteval { return Input::members; });

/// Describe one non-owning system pointer, its stable route and any visual source capability.
template <class Composition, std::meta::info Member>
struct ReflectedSystem final {
  /// Declared pointer storage after removing qualifiers and references.
  using member_type = std::remove_cvref_t<typename[:std::meta::type_of(Member):]>;
  static_assert(std::is_pointer_v<member_type>,
                "ApplicationSystems members must be non-owning ordinary-system pointers");
  /// System instance type obtained by dereferencing the composition slot.
  using type = std::remove_pointer_t<member_type>;
  /// Reflection handle preserving the native slot declaration.
  static constexpr std::meta::info member = Member;
  /// Member pointer used to look up this system on an actual composition.
  static constexpr auto pointer = &[:Member:];
  /// Canonical slot name shared by route generation and schema validation.
  static constexpr std::string_view name = std::meta::identifier_of(Member);
  /// Nonzero system identity derived from the slot spelling.
  static constexpr std::uint64_t stable_id = application_stable_id(name);
  /// Detect the presence of a visual projection declaration on this system.
  static constexpr bool produces_visual_source = requires { typename type::visual_source; };
};

/// Find the reflected slot for a member pointer or fail compilation when it is outside the
/// composition.
template <class Composition, auto Member>
[[nodiscard]] consteval std::meta::info application_system_member() {
  constexpr std::meta::info target = std::meta::reflect_constant(Member);
  template for (constexpr auto cell : application_system_members<Composition>) {
    if constexpr (std::meta::reflect_constant(&[:cell:]) == target)
      return cell;
  }
  throw "event sink must name a reflected composition member";
}
/// Resolve a typed system descriptor directly from its composition member pointer.
template <class Composition, auto Member>
using ApplicationSystemCell =
    ReflectedSystem<Composition, application_system_member<Composition, Member>()>;

/// Read the stable identity of a member checked against an explicit composition.
template <class Composition, auto Member>
[[nodiscard]] consteval std::uint64_t application_system_stable_id() {
  return ApplicationSystemCell<Composition, Member>::stable_id;
}

/// Infer the composition from the member pointer and return its stable route.
template <auto Member>
[[nodiscard]] consteval std::uint64_t application_system_stable_id() {
  /// Declaring owner recovered from the member pointer type.
  using Composition = typename frameworks::reflection::MemberPointerOwner<
      std::remove_cvref_t<decltype(Member)>>::type;
  return application_system_stable_id<Composition, Member>();
}
}  // namespace mmltk::controller::browser
