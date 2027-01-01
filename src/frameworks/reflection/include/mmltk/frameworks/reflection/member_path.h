#pragma once
#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::frameworks::reflection {
namespace detail {
/// Reject an empty chain because it selects no member of Value.
template <class Value>
[[nodiscard]] consteval bool member_chain_is_applicable() {
  return false;
}

/// Check each step against the preceding result as an lvalue. Stop at the first invalid
/// invocation without instantiating subsequent steps.
template <class Value, auto Member, auto... Rest>
[[nodiscard]] consteval bool member_chain_is_applicable() {
  if constexpr (!std::is_invocable_v<decltype(Member), Value&>) {
    return false;
  } else if constexpr (sizeof...(Rest) == 0U) {
    return true;
  } else {
    /// Result of the current step, preserving qualifiers for the next invocation.
    using Next = decltype(std::invoke(Member, std::declval<Value&>()));
    return member_chain_is_applicable<Next, Rest...>();
  }
}
}  // namespace detail

/// Identify one step by the declaring type and its native field name.
struct ReflectedMemberSegment final {
  /// Reflected name of the member pointer's owner, which may be a base class.
  std::string_view owner;
  /// Identifier borrowed from the owner's materialized field metadata.
  std::string_view member;
  /// Compare both names to distinguish inherited fields declared in differently named bases.
  constexpr bool operator==(const ReflectedMemberSegment&) const noexcept = default;
};
class ReflectedMemberPath;

/// Compare field selections using the root type name and every declaring owner and field along
/// the path. Repeated leaf names can be distinguished by their ancestors.
class ReflectedMemberIdentity final {
public:
  /// Maximum number of selections, excluding the root, that fit in one identity.
  static constexpr std::size_t kMaximumDepth = 8U;
  /// Construct an invalid identity to represent an absent selection.
  constexpr ReflectedMemberIdentity() noexcept = default;

  /// Build an identity at compile time. Empty, oversized and inapplicable chains are
  /// ill-formed. An unresolved segment makes the result invalid.
  template <class Root, auto... Members>
  [[nodiscard]] static consteval ReflectedMemberIdentity from_path() {
    /// Use the same root for const and mutable references to a record.
    using CanonicalRoot = std::remove_cvref_t<Root>;
    static_assert(sizeof...(Members) != 0U && sizeof...(Members) <= kMaximumDepth,
                  "reflected member path exceeds its fixed identity capacity");
    if constexpr (sizeof...(Members) != 0U && sizeof...(Members) <= kMaximumDepth) {
      static_assert(detail::member_chain_is_applicable<CanonicalRoot, Members...>(),
                    "reflected member path cannot be applied to its root type");
    }
    ReflectedMemberIdentity result;
    result.root_ = reflected_type_name<CanonicalRoot>();
    ((result.segments_[result.depth_++] = segment<Members>()), ...);
    return result;
  }

  /// Require a named root and a nonempty path with both names present at every step.
  [[nodiscard]] constexpr bool valid() const noexcept {
    if (root_.empty() || depth_ == 0U || depth_ > segments_.size())
      return false;
    for (std::size_t index = 0U; index < depth_; ++index)
      if (segments_[index].owner.empty() || segments_[index].member.empty())
        return false;
    return true;
  }

  /// Return the terminal field spelling, or an empty view for an absent or unresolved leaf.
  [[nodiscard]] constexpr std::string_view name() const noexcept {
    return depth_ == 0U ? std::string_view{} : segments_[depth_ - 1U].member;
  }

  /// Check the root, depth and active segments in order. Unused capacity takes no part.
  [[nodiscard]] constexpr bool operator==(const ReflectedMemberIdentity& other) const noexcept {
    if (root_ != other.root_ || depth_ != other.depth_)
      return false;
    for (std::size_t index = 0U; index < depth_; ++index) {
      if (segments_[index] != other.segments_[index])
        return false;
    }
    return true;
  }

private:
  friend class ReflectedMemberPath;

  /// Use the same reflected type spelling for the root and each declaring owner.
  template <class T>
  [[nodiscard]] static consteval std::string_view reflected_type_name() {
    return type_name<T>();
  }

  /// Resolve a data member pointer against its owner's materialized declarations. Leave the
  /// segment empty when no declaration matches.
  template <auto Member>
  [[nodiscard]] static consteval ReflectedMemberSegment segment() {
    ReflectedMemberSegment result{};
    if constexpr (std::is_member_object_pointer_v<decltype(Member)>) {
      /// Class encoded in the member pointer, even when accessed through a derived record.
      using Owner = typename MemberPointerOwner<std::remove_cvref_t<decltype(Member)>>::type;
      if constexpr (requires { materialized_field_policies(std::type_identity<Owner>{}); }) {
        visit_materialized_members<Owner>([&]<class Declaration>(const auto& fact) {
          if constexpr (std::same_as<std::remove_cvref_t<decltype(Declaration::pointer)>,
                                     std::remove_cvref_t<decltype(Member)>>) {
            if (Declaration::pointer == Member)
              result = {reflected_type_name<Owner>(), fact.member_name};
          }
        });
      }
    }
    return result;
  }

  /// Type spelling that anchors otherwise identical sequences to their starting record.
  std::string_view root_{};
  /// Inline storage in traversal order, starting with the field selected on the root.
  std::array<ReflectedMemberSegment, kMaximumDepth> segments_{};
  /// Length of the occupied prefix, including unresolved segments.
  std::size_t depth_ = 0U;
};

/// Compose a nonempty chain of accessors at compile time. The same chain supports value access
/// and reflected identity checks.
template <auto Member, auto... Rest>
struct MemberPathAccessor final {
  /// Final step exposed for policies that need the leaf member pointer.
  static constexpr auto terminal_member = [] {
    constexpr auto path = std::tuple{Member, Rest...};
    return std::get<sizeof...(Rest)>(path);
  }();

  /// Resolve this chain relative to Root, retaining the declaring types of inherited members.
  template <class Root>
  [[nodiscard]] static consteval ReflectedMemberIdentity identity() {
    return ReflectedMemberIdentity::from_path<Root, Member, Rest...>();
  }

  /// Check invocability from Value without requiring reflected metadata.
  template <class Value>
  [[nodiscard]] static consteval bool applicable() {
    return detail::member_chain_is_applicable<Value, Member, Rest...>();
  }

  /// Forward value through the chain, preserving the final result's reference category. The
  /// caller must keep referenced subobjects alive.
  template <class Value>
    requires(MemberPathAccessor::template applicable<Value>())
  [[nodiscard]] constexpr decltype(auto) operator()(Value&& value) const noexcept {
    if constexpr (sizeof...(Rest) == 0U) {
      return std::invoke(Member, std::forward<Value>(value));
    } else {
      return MemberPathAccessor<Rest...>{}(std::invoke(Member, std::forward<Value>(value)));
    }
  }
};

/// Stateless accessor value for use as a template argument in descriptors and relations.
template <auto... Members>
inline constexpr MemberPathAccessor<Members...> member_path{};

namespace detail {
/// Remove the selector's last step and append the relative path. Check that the parent has type
/// Destination and the result applies to Root.
template <class Root, class Destination, auto... Selector, auto... Relative>
[[nodiscard]] consteval auto rebase_member_path_impl(MemberPathAccessor<Selector...>,
                                                     MemberPathAccessor<Relative...>) {
  static_assert(sizeof...(Selector) != 0U, "a provider selector cannot be empty");
  static_assert(sizeof...(Relative) != 0U, "a provider-relative destination cannot be empty");
  constexpr auto selector = std::tuple{Selector...};
  return [&]<std::size_t... Index>(std::index_sequence<Index...>) {
    if constexpr (sizeof...(Index) == 0U) {
      static_assert(std::same_as<std::remove_cvref_t<Root>, std::remove_cvref_t<Destination>>,
                    "the provider selector parent must have the relation destination type");
    } else {
      /// Nonempty prefix reaching the record containing the selector.
      using ParentAccessor = MemberPathAccessor<std::get<Index>(selector)...>;
      static_assert(
          std::same_as<std::remove_cvref_t<decltype(ParentAccessor{}(std::declval<Root&>()))>,
                       std::remove_cvref_t<Destination>>,
          "the provider selector parent must have the relation destination type");
    }
    /// Candidate path checked against Root after replacing the selector leaf.
    using Rebased = MemberPathAccessor<std::get<Index>(selector)..., Relative...>;
    static_assert(Rebased::template applicable<std::remove_cvref_t<Root>>(),
                  "the rebased provider destination must apply to its canonical root");
    return Rebased{};
  }(std::make_index_sequence<sizeof...(Selector) - 1U>{});
}
}  // namespace detail

/// Resolve a provider field relative to the record containing its selector. Both paths must be
/// nonempty.
/// @param selector Path from Root to the field choosing a catalog row.
/// @param relative Path from Destination to a field managed by the provider.
/// @return Accessor from Root to that field, including any nesting above Destination.
template <class Root, class Destination, auto... Selector, auto... Relative>
[[nodiscard]] consteval auto rebase_member_path(MemberPathAccessor<Selector...> selector,
                                                MemberPathAccessor<Relative...> relative) {
  return detail::rebase_member_path_impl<std::remove_cvref_t<Root>,
                                         std::remove_cvref_t<Destination>>(selector, relative);
}

/// Apply Access to request, preserving references. An exception escaping Access terminates
/// the process.
template <class Request, auto Access>
  requires std::is_invocable_v<decltype(Access), Request&>
[[nodiscard]] constexpr decltype(auto) access(Request& request) noexcept {
  return std::invoke(Access, request);
}

/// Value type used for compatibility checks after removing cv-qualification and references.
template <class Request, auto Access>
using accessor_value_t =
    std::remove_cvref_t<decltype(access<Request, Access>(std::declval<Request&>()))>;

/// Read constraints from a direct member or the final member of a path. Accessors without a
/// terminal member yield default constraints.
template <auto Access>
[[nodiscard]] consteval FieldConstraint accessor_policy() {
  /// Unqualified type used to detect a terminal member pointer.
  using AccessType = std::remove_cvref_t<decltype(Access)>;
  if constexpr (std::is_member_object_pointer_v<AccessType>) {
    return policy_of_member<Access>();
  } else if constexpr (requires { AccessType::terminal_member; }) {
    return policy_of_member<AccessType::terminal_member>();
  } else {
    return {};
  }
}

/// Use the accessor's applicability check when present, falling back to invocability on a root
/// lvalue. This does not require a valid identity.
template <class Root, auto Access>
[[nodiscard]] consteval bool accessor_is_applicable() {
  /// Unqualified accessor type used to detect custom applicability checks.
  using AccessType = std::remove_cvref_t<decltype(Access)>;
  if constexpr (std::is_member_object_pointer_v<AccessType>) {
    return detail::member_chain_is_applicable<Root, Access>();
  } else if constexpr (requires { AccessType::template applicable<Root>(); }) {
    return AccessType::template applicable<Root>();
  } else {
    return std::is_invocable_v<AccessType, Root&>;
  }
}

/// Resolve a direct member or an accessor's own identity for Request. Inapplicable access fails
/// compilation. A callable without identity support yields an invalid identity.
template <class Request, auto Access>
[[nodiscard]] consteval ReflectedMemberIdentity accessor_member_identity() {
  static_assert(accessor_is_applicable<Request, Access>(),
                "reflected member accessor cannot be applied to its root type");
  /// Type that may provide an identity for the complete path.
  using AccessType = std::remove_cvref_t<decltype(Access)>;
  if constexpr (std::is_member_object_pointer_v<AccessType>) {
    return ReflectedMemberIdentity::from_path<Request, Access>();
  } else if constexpr (requires { AccessType::template identity<Request>(); }) {
    return AccessType::template identity<Request>();
  } else {
    return {};
  }
}

/// Own the dotted sequence of native member names used for settings paths. Type names are
/// omitted, so paths from different roots can share the same text.
class ReflectedMemberPath final {
public:
  /// Shared path byte budget, including separators.
  static constexpr std::size_t kMaximumBytes = kMaximumPathBytes;

  /// Borrow the occupied bytes. The view remains valid only while this path's storage lives.
  [[nodiscard]] constexpr std::string_view view() const noexcept { return {text_.data(), size_}; }

  /// Compare the stored representation, including its byte length.
  [[nodiscard]] constexpr bool operator==(const ReflectedMemberPath&) const noexcept = default;

private:
  template <class Root, auto Access>
  friend consteval ReflectedMemberPath reflected_member_path();

  /// Join valid segments with dots in traversal order. Invalid identities and text exceeding
  /// the byte budget fail constant evaluation.
  [[nodiscard]] static consteval ReflectedMemberPath from_identity(
      const ReflectedMemberIdentity identity) {
    if (!identity.valid())
      throw "cannot materialize an empty reflected member path";
    ReflectedMemberPath result;
    for (std::size_t index = 0U; index < identity.depth_; ++index) {
      const auto member = identity.segments_[index].member;
      const std::size_t separator = index == 0U ? 0U : 1U;
      if (result.size_ + separator + member.size() > result.text_.size())
        throw "reflected member path exceeds its fixed text capacity";
      if (separator != 0U)
        result.text_[result.size_++] = '.';
      for (const char value : member)
        result.text_[result.size_++] = value;
    }
    return result;
  }

  /// Start with an empty buffer for construction from a checked identity.
  constexpr ReflectedMemberPath() noexcept = default;
  /// Inline character storage. A path at full capacity has no trailing null.
  std::array<char, kMaximumBytes> text_{};
  /// Number of encoded bytes available through view, including dots.
  std::size_t size_ = 0U;
};

/// Materialize a bounded dotted path from a reflected accessor at compile time. Retain the
/// returned object while using its view.
template <class Root, auto Access>
[[nodiscard]] consteval ReflectedMemberPath reflected_member_path() {
  return ReflectedMemberPath::from_identity(accessor_member_identity<Root, Access>());
}
}  // namespace mmltk::frameworks::reflection
