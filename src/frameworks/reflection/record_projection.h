#pragma once
#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <meta>
#include <optional>
#include <string_view>
#include <type_traits>
#include "reflection_metadata.h"
#include "reflected_field_policy.h"

namespace mmltk::frameworks::reflection {
/// Bind each eligible direct field of type Member to a distinct enumerator. Compilation
/// requires a dense zero-based enum in declaration order, one matching annotation per selected
/// field and exactly one field per enumerator.
/// @param eligible Test a member pointer to decide whether it must carry the annotation.
/// @param project Extract the enum from an annotation, defaulting to the annotation itself.
/// @return Bindings in field declaration order, independent of enumerator order.
template <class Record, class Member, class Annotation, class Eligible,
          class Project = std::identity>
[[nodiscard]] consteval auto enum_member_bindings(Eligible eligible, Project project = {}) {
  /// Enum type selected by the projection, even when it returns a reference.
  using Kind = std::remove_cvref_t<std::invoke_result_t<Project, const Annotation&>>;

  /// Pair an annotation's key with direct access to the field that carries it.
  struct Binding {
    /// Enumerator used for selection at runtime or as a visitor template argument.
    Kind kind;
    /// Pointer applied to the caller's record without storing an instance.
    Member Record::* member;
  };

  constexpr auto kinds = enum_entries<Kind>();
  std::array<Binding, kinds.size()> bindings{};
  std::array<bool, kinds.size()> seen{};
  static_assert(enum_values_match_positions<Kind>(),
                "member bindings require a dense zero-based enum");
  std::size_t count{};
  visit_materialized_members<Record>([&]<class Field>(const auto&) {
    bool bound = false;
    Field::VisitAnnotations([&]<class A>(const A& annotation) {
      if constexpr (std::same_as<A, Annotation>) {
        static_assert(std::same_as<typename Field::member_type, Member>);
        const auto kind = std::invoke(project, annotation);
        const auto index = static_cast<std::size_t>(kind);
        if (index >= seen.size() || bound || seen[index])
          throw "invalid or repeated enum member binding";
        seen[index] = true;
        bound = true;
        bindings[count++] = {kind, Field::pointer};
      }
    });
    if constexpr (std::same_as<typename Field::member_type, Member>) {
      if (bound != eligible(Field::pointer))
        throw "invalid enum member coverage";
    }
  });
  if (count != kinds.size())
    throw "missing enum value binding";
  return bindings;
}

/// Invoke the visitor in binding order with the enum value and member pointer as template
/// arguments.
template <const auto& Bindings, class Visitor>
constexpr void visit_enum_members(Visitor&& visitor) {
  template for (constexpr auto binding : Bindings) {
    visitor.template operator()<binding.kind, binding.member>();
  }
}

/// Return a pointer into record for the selected kind, preserving constness. An unrecognized
/// kind returns null.
template <const auto& Bindings, class Record, class Kind>
[[nodiscard]] constexpr auto find_enum_member(Record& record, Kind kind) {
  decltype(std::addressof(record.*Bindings.front().member)) result = nullptr;
  visit_enum_members<Bindings>([&]<auto Key, auto Member> {
    if (kind == Key)
      result = std::addressof(record.*Member);
  });
  return result;
}

/// Visit bases recursively before direct fields in declaration order. Pass the declaring record
/// and field declaration as template arguments and the materialized facts by reference.
template <class Record, class Visitor>
constexpr void visit_owned_record_fields(Visitor&& visitor) {
  visit_materialized_bases<Record>([&]<class Base>() { visit_owned_record_fields<Base>(visitor); });
  visit_materialized_members<Record>([&]<class Declaration>(const auto& fact) {
    visitor.template operator()<Record, Declaration>(fact);
  });
}

/// Follow visit_owned_record_fields order. The visitor takes the field declaration as its
/// sole template argument and receives the field's metadata by reference.
template <class Record, class Visitor>
constexpr void visit_record_fields(Visitor&& visitor) {
  visit_owned_record_fields<Record>([&]<class, class Declaration>(const auto& fact) {
    visitor.template operator()<Declaration>(fact);
  });
}

namespace detail {
/// Return the first exclusion index or the number of exclusions if absent. Compare reflected
/// pointers so a same-named sibling cannot exclude an inherited field.
template <class Field, auto... Members>
[[nodiscard]] consteval std::size_t record_exclusion() {
  constexpr std::array<bool, sizeof...(Members)> excluded{
    (std::meta::reflect_constant(Members) == std::meta::reflect_constant(Field::pointer))...};
  for (std::size_t i = 0; i < excluded.size(); ++i)
    if (excluded[i])
      return i;
  return excluded.size();
}

/// Require a pointer for every field, exactly one match per exclusion and equality convertible
/// to bool for all remaining fields.
template <class Record, auto... Members>
[[nodiscard]] consteval bool record_comparable_except() {
  std::array<std::size_t, sizeof...(Members)> matches{};
  bool valid = true;
  visit_record_fields<Record>([&]<class Field>(const auto&) {
    if constexpr (!requires { Field::pointer; }) {
      valid = false;
    } else {
      constexpr auto index = record_exclusion<Field, Members...>();
      if constexpr (index < sizeof...(Members))
        ++matches[index];
      else
        valid = valid && requires(const Record& a, const Record& b) {
          static_cast<bool>(a.*Field::pointer == b.*Field::pointer);
        };
    }
  });
  // A duplicate exclusion can never claim a field already claimed by the first.
  return valid && std::ranges::all_of(matches, [](auto count) { return count == 1; });
}
}  // namespace detail

/// Define a shared selection for native equality and generated comparisons. Each exclusion must
/// identify one distinct field of the flattened record.
template <class Record, auto... Members>
  requires requires { materialized_field_policies(std::type_identity<Record>{}); } &&
           (detail::record_comparable_except<Record, Members...>())
struct RecordComparison final {
  /// Type whose inherited and direct members participate in the selection.
  using record_type = Record;

  /// Pass the declaration and facts of each retained field to the visitor in record order.
  template <class Visitor>
  static constexpr void visit(Visitor&& visitor) {
    visit_record_fields<Record>([&]<class Field>(const auto& fact) {
      if constexpr (detail::record_exclusion<Field, Members...>() == sizeof...(Members))
        visitor.template operator()<Field>(fact);
    });
  }

  /// Compare retained fields in order, skipping further equality operations after the first
  /// mismatch.
  [[nodiscard]] static constexpr bool equal(const Record& left, const Record& right) {
    bool same = true;
    visit([&]<class Field>(const auto&) {
      if (same)
        same = static_cast<bool>(left.*Field::pointer == right.*Field::pointer);
    });
    return same;
  }
};

/// Compare two instances with the specified member pointers omitted. With no exclusions, every
/// reflected field participates.
template <auto... Members, class Record>
  requires requires { typename RecordComparison<Record, Members...>; }
[[nodiscard]] constexpr bool record_equal_except(const Record& left, const Record& right) {
  return RecordComparison<Record, Members...>::equal(left, right);
}

/// Count all fields visited across base classes and the record itself, including repeated
/// names.
template <class Record>
[[nodiscard]] consteval std::size_t record_field_count() {
  std::size_t count = 0U;
  visit_record_fields<Record>([&]<class>(const auto&) { ++count; });
  return count;
}

/// List native identifiers in flattened visit order so each position identifies the
/// corresponding field.
template <class Record>
[[nodiscard]] consteval auto record_field_names() {
  std::array<std::string_view, record_field_count<Record>()> names{};
  std::size_t index = 0U;
  visit_record_fields<Record>([&]<class>(const auto& fact) { names[index++] = fact.member_name; });
  return names;
}

/// Index keys for binary search while preserving each key's position in the original sequence.
template <class Key, std::size_t Count>
class OrdinalIndex final {
  /// Keep the input position attached to a key as the index is sorted.
  struct Entry {
    /// Copy used for ordering and exact lookup. A view still borrows its backing storage.
    Key key;
    /// Zero-based input position before sorting.
    std::size_t ordinal;
  };

  /// Fixed storage ordered by key, with duplicate entries retained for validation.
  std::array<Entry, Count> entries_{};

public:
  /// Build the sorted index at compile time. Call unique separately when collisions are
  /// invalid.
  consteval explicit OrdinalIndex(const std::array<Key, Count>& keys) {
    for (std::size_t i = 0; i < keys.size(); ++i)
      entries_[i] = {keys[i], i};
    std::ranges::sort(entries_, {}, &Entry::key);
  }

  /// Check for equal adjacent keys after sorting. Empty indexes are unique.
  [[nodiscard]] consteval bool unique() const {
    return std::ranges::adjacent_find(entries_, {}, &Entry::key) == entries_.end();
  }

  /// Look up the original ordinal in logarithmic time. Return no value on a miss. The choice
  /// among duplicate keys is unspecified.
  [[nodiscard]] constexpr std::optional<std::size_t> find(Key key) const noexcept {
    const auto found = std::ranges::lower_bound(entries_, key, {}, &Entry::key);
    if (found == entries_.end() || found->key != key)
      return std::nullopt;
    return found->ordinal;
  }
};

/// Size a lookup table for one key per field, including fields declared in bases.
template <class Record, class Key>
using RecordFieldIndex = OrdinalIndex<Key, record_field_count<Record>()>;

/// Map native field names to the same ordinals used by record traversal.
template <class Record>
inline constexpr RecordFieldIndex<Record, std::string_view> kRecordNameIndex{
  record_field_names<Record>()};

/// Detect name collisions across the whole record, including inherited fields.
template <class Record>
[[nodiscard]] consteval bool unique_record_field_names() {
  return kRecordNameIndex<Record>.unique();
}

namespace detail {
/// Accumulate enough information to distinguish a missing field from an ambiguous one.
struct RecordFieldMatch final {
  /// Reflection of the last matching declaration type, or of void when absent.
  std::meta::info declaration = ^^void;
  /// Number of fields sharing the requested native identifier across all owners.
  std::size_t count = 0U;
};

/// Find fields of Record by the native spelling of Member. Matching ignores the member's
/// declaring record and type.
template <class Record, auto Member>
[[nodiscard]] consteval RecordFieldMatch record_field_match() {
  constexpr auto name = materialized_member_name<Member>();
  RecordFieldMatch result{};
  visit_record_fields<Record>([&]<class Field>(const auto& fact) {
    if (fact.member_name == name) {
      result.declaration = ^^Field;
      ++result.count;
    }
  });
  return result;
}
}  // namespace detail

/// Resolve a sibling field by native name. An absent field yields void and multiple matches
/// fail the constraint.
template <class Record, auto Member>
  requires(detail::record_field_match<Record, Member>().count <= 1U)
using matching_record_field_t =
    typename[:detail::record_field_match<Record, Member>().declaration:];

/// Require unique destination names and one source field of the same native name and
/// materialized value type for each destination field. Extra source fields are allowed.
template <class Destination, class Source>
[[nodiscard]] consteval bool record_projection_valid() {
  bool valid = unique_record_field_names<Destination>();
  visit_record_fields<Destination>([&]<class Target>(const auto&) {
    valid = valid && requires {
      matching_record_field_t<Source, Target::pointer>::pointer;
      requires std::same_as<typename Target::member_type,
                            typename matching_record_field_t<Source, Target::pointer>::member_type>;
    };
  });
  return valid;
}

/// Visit matched pairs in destination order. The visitor receives destination and source
/// declaration types as template arguments and their respective metadata as arguments.
template <class Destination, class Source, class Visitor>
  requires(record_projection_valid<Destination, Source>())
constexpr void visit_record_projection(Visitor&& visitor) {
  visit_record_fields<Destination>([&]<class Target>(const auto& target) {
    /// Unique source declaration selected by the current target's native name.
    using Field = matching_record_field_t<Source, Target::pointer>;
    visitor.template operator()<Target, Field>(target,
                                               materialized_member_declaration<Field::pointer>());
  });
}

/// Value-initialize a destination and copy each selected source field into it. Assignment
/// failures propagate to the caller.
template <class Destination, class Source>
  requires(record_projection_valid<Destination, Source>())
[[nodiscard]] constexpr Destination project_record(const Source& source) {
  Destination result{};
  visit_record_projection<Destination, Source>(
      [&]<class Target, class Field>(const auto&, const auto&) {
        result.*Target::pointer = source.*Field::pointer;
      });
  return result;
}
}  // namespace mmltk::frameworks::reflection
