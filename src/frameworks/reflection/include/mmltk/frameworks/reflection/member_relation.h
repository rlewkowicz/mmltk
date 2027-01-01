#pragma once
#include <array>
#include <concepts>
#include <cstddef>
#include <type_traits>
#include <utility>
#include "mmltk/frameworks/reflection/member_path.h"

namespace mmltk::frameworks::reflection {
/// Default rule for copying a field without changing its value type.
struct ExactMemberTransform final {
  /// Allow differences in cv-qualification and reference category only.
  template <class Source, class Destination>
  [[nodiscard]] static consteval bool accepts() {
    return std::same_as<std::remove_cvref_t<Source>, std::remove_cvref_t<Destination>>;
  }

  /// Assign source to destination after checking the types. A throwing assignment terminates
  /// the process.
  template <class Destination, class Source>
  static constexpr void apply(Destination& destination, const Source& source) noexcept {
    static_assert(accepts<Source, Destination>());
    destination = source;
  }
};

/// Pair typed accessors with a policy that checks compatibility and performs the assignment.
template <auto Source, auto Destination, class Transform = ExactMemberTransform>
struct MemberRelationEntry final {
  /// Accessor read from the source record during projection.
  static constexpr auto source = Source;
  /// Writable target whose identity counts toward destination coverage.
  static constexpr auto destination = Destination;
  /// Policy providing the compile-time accepts check and the apply operation.
  using transform = Transform;
};

/// Supply a destination from a constant without creating an editable source identity.
template <auto Value, auto Destination>
struct ConstantMemberRelationEntry final {
  /// Fixed input whose unqualified type must match the target field.
  static constexpr auto value = Value;
  /// Writable target checked alongside the targets of ordinary member entries.
  static constexpr auto destination = Destination;
};

/// Describe a projection as an ordered set of typed assignments. Derive ExpectedCount from the
/// owning schema and verify coverage of the required destinations there.
template <class Source, class Destination, std::size_t ExpectedCount, class... Entries>
struct StaticMemberRelation {
  /// Root used to validate paths read by the relation.
  using source_type = Source;
  /// Root used to resolve and distinguish all write targets.
  using destination_type = Destination;
  /// Actual number of assignments, including constants, before comparison with ExpectedCount.
  static constexpr std::size_t member_count = sizeof...(Entries);

  /// Invoke the visitor once per entry in declaration order, passing the entry type as its
  /// template argument.
  template <class Visitor>
  static constexpr void VisitMembers(Visitor&& visitor) {
    (visitor.template operator()<Entries>(), ...);
  }

  /// Check the expected count, accessor applicability, valid identities and type compatibility.
  /// Reject duplicate sources and duplicate destinations independently.
  [[nodiscard]] static consteval bool valid() {
    if constexpr (sizeof...(Entries) != ExpectedCount)
      return false;
    std::array<ReflectedMemberIdentity, sizeof...(Entries)> sources{};
    std::array<ReflectedMemberIdentity, sizeof...(Entries)> destinations{};
    std::size_t index = 0U;
    bool compatible = true;
    VisitMembers([&]<class Entry>() {
      if constexpr (requires { Entry::value; }) {
        if constexpr (accessor_is_applicable<Destination, Entry::destination>()) {
          destinations[index] = accessor_member_identity<Destination, Entry::destination>();
          compatible =
              compatible &&
              ExactMemberTransform::template accepts<
                  decltype(Entry::value), accessor_value_t<Destination, Entry::destination>>() &&
              destinations[index].valid();
        } else
          compatible = false;
      } else if constexpr (accessor_is_applicable<Source, Entry::source>() &&
                           accessor_is_applicable<Destination, Entry::destination>()) {
        /// Unqualified input type that the transform must accept.
        using SourceValue = accessor_value_t<Source, Entry::source>;
        /// Required output type from the destination accessor.
        using DestinationValue = accessor_value_t<Destination, Entry::destination>;
        sources[index] = accessor_member_identity<Source, Entry::source>();
        destinations[index] = accessor_member_identity<Destination, Entry::destination>();
        compatible = compatible &&
                     Entry::transform::template accepts<SourceValue, DestinationValue>() &&
                     sources[index].valid() && destinations[index].valid();
      } else {
        compatible = false;
      }
      ++index;
    });
    if (!compatible)
      return false;
    for (std::size_t left = 0U; left < sources.size(); ++left) {
      for (std::size_t right = left + 1U; right < sources.size(); ++right) {
        if ((sources[left].valid() && sources[left] == sources[right]) ||
            destinations[left] == destinations[right])
          return false;
      }
    }
    return true;
  }

  /// Apply entries in order to the supplied destination. Validate the relation separately
  /// before use. If a transform propagates an exception, earlier writes remain in place.
  template <class SourceValue, class DestinationValue>
  static constexpr void Project(const SourceValue& source, DestinationValue& destination) {
    VisitMembers([&]<class Entry>() {
      if constexpr (requires { Entry::value; })
        access<DestinationValue, Entry::destination>(destination) = Entry::value;
      else
        Entry::transform::apply(access<DestinationValue, Entry::destination>(destination),
                                access<const SourceValue, Entry::source>(source));
    });
  }
};

/// Specialize for a catalog whose selected row supplies settings with per-field overrides.
template <class Provider>
struct catalog_provider_relation;
/// Detect source, destination and override state types before instantiating a provider's
/// relation checks.
template <class Provider>
concept HasCatalogProviderRelation = requires {
  typename catalog_provider_relation<Provider>::source_type;
  typename catalog_provider_relation<Provider>::destination_type;
  typename catalog_provider_relation<Provider>::override_state_type;
};
}  // namespace mmltk::frameworks::reflection
