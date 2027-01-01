#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <inplace_vector>
#include <iterator>
#include <limits>
#include <memory>
#include <meta>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include "common/types/container_shape.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "cbor_field_annotations.h"
#include "cbor_wire.h"

namespace mmltk::frameworks::reflection {
/// Treat a recursive CBOR value as a leaf when deriving field policy.
template <>
struct LeafPolicy<mmltk::frameworks::serialization::wire::Value> {
  /// Accept byte and item budgets for the complete dynamic subtree.
  static constexpr bool bounded_dynamic = true;
};

/// Keep the scalar or scalar array inside a flat value out of record reflection.
template <>
struct LeafPolicy<mmltk::frameworks::serialization::wire::FlatValue> {
  /// Permit declaration bounds on text, byte strings and scalar counts.
  static constexpr bool bounded_dynamic = true;
};
}  // namespace mmltk::frameworks::reflection

/// Implement CBOR projection, size bounds and reconstruction for reflected types.
namespace mmltk::frameworks::serialization::implementation {
/// Use the flattened field count for positional arrays and fixed slot storage.
using mmltk::frameworks::reflection::record_field_count;
class FixedCborEncoder;

/// Apply the native field policy while traversing records, variants and sequences.
namespace detail {
/// Detect the field metadata supplied by a type's reflection materializer.
using mmltk::frameworks::reflection::materialized_field_policies;
/// Inspect the declared payload when the enclosing field permits absence.
using mmltk::frameworks::reflection::OptionalValueT;
/// Strip access qualifiers before selecting a codec for a borrowed value.
using mmltk::frameworks::reflection::RemoveCvRef;
/// Require the normalized type to expose materialized field policies.
template <class T>
concept HasDeclarations =
    requires { materialized_field_policies(std::type_identity<RemoveCvRef<T>>{}); };
/// Obtain fixed extents for array length checks and storage bounds.
using mmltk::common::IsArray;
/// Identify the value type to decode after a non-null optional item.
using mmltk::common::IsOptional;
/// Recover a borrowed sequence's extent and element mutability.
using mmltk::common::IsSpan;
/// Identify resizable sequences that can reserve space before decoding.
using mmltk::common::IsVector;
/// Read the inline capacity used to reject oversized sequences.
using mmltk::frameworks::reflection::IsInplaceVector;
/// Select null handling and omission of absent named fields.
template <class T>
inline constexpr bool kIsOptional = IsOptional<RemoveCvRef<T>>::value;
/// Select dynamic storage for a decoded sequence.
template <class T>
inline constexpr bool kIsVector = IsVector<RemoveCvRef<T>>::value;
/// Require the input length to equal the destination's static array extent.
template <class T>
inline constexpr bool kIsArray = IsArray<RemoveCvRef<T>>::value;
/// Identify views whose storage must come from the caller.
template <class T>
inline constexpr bool kIsSpan = IsSpan<RemoveCvRef<T>>::value;
/// Select storage with a variable length and a fixed upper bound.
template <class T>
inline constexpr bool kIsInplaceVector = IsInplaceVector<RemoveCvRef<T>>::value;
/// Identify sequences that can hold their own decoded elements.
template <class T>
inline constexpr bool kIsOwnedSequence = kIsVector<T> || kIsArray<T> || kIsInplaceVector<T>;
/// Include borrowed views when traversing input for encoding.
template <class T>
inline constexpr bool kIsSequence = kIsOwnedSequence<T> || kIsSpan<T>;
/// Get the contained type for recursion through a sequence or optional.
template <class T>
using NestedValueT = typename std::conditional_t<
    kIsOptional<T>, IsOptional<RemoveCvRef<T>>,
    std::conditional_t<kIsSpan<T>, IsSpan<RemoveCvRef<T>>, RemoveCvRef<T>>>::value_type;
/// Obtain one element type after verifying that the container supports traversal.
template <class T>
  requires kIsSequence<T>
using SequenceElementT = NestedValueT<T>;

/// Exclude unrelated classes from tagged alternative dispatch.
template <class T>
struct IsVariant : std::false_type {};

/// Recognize a standard variant before considering record reflection.
template <class... T>
struct IsVariant<std::variant<T...>> : std::true_type {};
/// Select alternative dispatch even for a const or borrowed variant.
template <class T>
inline constexpr bool kIsVariant = IsVariant<RemoveCvRef<T>>::value;

/// Terminate the uniqueness check once no alternatives remain.
template <class... Types>
struct UniqueTypes : std::true_type {};

/// Compare the first alternative with the tail before checking the remaining pairs.
template <class First, class... Rest>
struct UniqueTypes<First, Rest...>
    : std::bool_constant<(!(std::is_same_v<First, Rest> || ...) && UniqueTypes<Rest...>::value)> {};
/// Require each variant payload type to identify exactly one alternative.
template <class T>
inline constexpr bool kUniqueVariantAlternatives =
    []<class... Alternatives>(std::type_identity<std::variant<Alternatives...>>) {
      return UniqueTypes<Alternatives...>::value;
    }(std::type_identity<RemoveCvRef<T>>{});
/// Use the shared byte policy to distinguish a byte string from an array of integers.
template <class T>
inline constexpr bool kByteSequence = mmltk::frameworks::reflection::kByteSequence<T>;
/// Distinguish the scalar alternatives of a flat value from its array alternative.
template <class T>
inline constexpr bool kFlatScalar =
    std::is_same_v<RemoveCvRef<T>, std::string> ||
    std::is_same_v<RemoveCvRef<T>, wire::ByteBuffer> ||
    std::is_same_v<RemoveCvRef<T>, std::monostate> || std::is_same_v<RemoveCvRef<T>, bool> ||
    std::is_same_v<RemoveCvRef<T>, std::int64_t> || std::is_same_v<RemoveCvRef<T>, std::uint64_t> ||
    std::is_same_v<RemoveCvRef<T>, double>;

/// Preserve the low eight bits when copying a native byte into wire storage.
template <class Byte>
[[nodiscard]] constexpr std::byte to_wire_byte(const Byte value) noexcept {
  if constexpr (std::is_same_v<RemoveCvRef<Byte>, std::byte>) {
    return value;
  } else {
    return static_cast<std::byte>(static_cast<unsigned char>(value));
  }
}

/// Convert an octet to the destination sequence's declared byte type.
template <class Byte>
[[nodiscard]] constexpr Byte from_wire_byte(const std::byte value) noexcept {
  if constexpr (std::is_same_v<RemoveCvRef<Byte>, std::byte>) {
    return value;
  } else {
    return static_cast<Byte>(std::to_integer<std::uint8_t>(value));
  }
}

/// Create an encoding failure at offset zero before any field path is attached.
[[nodiscard]] wire::EncodeError encode_error(wire::ErrorCode code);
/// Start a decoding failure with an empty path for callers to qualify.
[[nodiscard]] wire::DecodeError decode_error(wire::ErrorCode code);
/// Prepend an enclosing member name to a dotted error path.
void prepend_path(wire::Error& error, std::string_view component);

/// Read the canonical field declarations for the record at compile time.
template <class T>
[[nodiscard]] consteval decltype(auto) declarations() {
  return mmltk::frameworks::reflection::field_declarations<T>();
}

/// Invoke the visitor with each materialized base type for recursive checks.
template <class T, class Visitor>
constexpr void visit_bases(Visitor&& visitor) {
  mmltk::frameworks::reflection::visit_materialized_bases<T>(std::forward<Visitor>(visitor));
}

/// Present each local member's declaration type and metadata to the visitor.
template <class T, class Visitor>
constexpr void visit_members(Visitor&& visitor) {
  mmltk::frameworks::reflection::visit_materialized_members<T>(std::forward<Visitor>(visitor));
}

/// Obtain the declaration-ordered spelling table for named enum encoding.
template <class T>
[[nodiscard]] consteval auto enumerators() {
  return mmltk::frameworks::reflection::enum_entries<T>();
}
/// Check whether a codec exists for the type and any nested container alternatives.
template <class T>
[[nodiscard]] consteval bool supported_type();
/// Use the reflected type name as the discriminator in a named variant.
template <class T>
[[nodiscard]] consteval std::string_view static_variant_name();

/// Reject distinct alternatives that would share the same discriminator text.
template <class Variant>
[[nodiscard]] consteval bool unique_variant_names() {
  return []<class... Alternatives>(std::type_identity<std::variant<Alternatives...>>) consteval {
    constexpr std::array<std::string_view, sizeof...(Alternatives)> names{
      static_variant_name<Alternatives>()...};
    for (std::size_t left = 0U; left < names.size(); ++left) {
      for (std::size_t right = left + 1U; right < names.size(); ++right) {
        if (names[left] == names[right]) {
          return false;
        }
      }
    }
    return true;
  }(std::type_identity<RemoveCvRef<Variant>>{});
}
/// Select default-constructible records after excluding types with dedicated codecs.
template <class T>
inline constexpr bool kReflectedObject = [] consteval {
  /// Inspect the underlying class independently of how it was passed to the encoder.
  using U = RemoveCvRef<T>;
  if constexpr (!std::is_class_v<U> || std::is_same_v<U, wire::Value> ||
                std::is_same_v<U, wire::FlatValue> || std::is_same_v<U, std::string> ||
                std::is_same_v<U, std::filesystem::path> || kIsOptional<U> || kIsSequence<U> ||
                kIsVariant<U>) {
    return false;
  } else {
    return std::is_default_constructible_v<U> && HasDeclarations<U>;
  }
}();
/// Recognize text, paths and byte strings whose limits are measured in bytes.
template <class T>
inline constexpr bool kByteBoundedMember =
    std::is_same_v<OptionalValueT<T>, std::string> ||
    std::is_same_v<OptionalValueT<T>, std::filesystem::path> || kByteSequence<OptionalValueT<T>>;
/// Require a byte ceiling for variable storage and for text elements within sequences.
template <class T>
inline constexpr bool kNeedsByteLimit =
    (kByteBoundedMember<T> && !kIsArray<OptionalValueT<T>>) ||
    mmltk::frameworks::reflection::kTextSequence<OptionalValueT<T>>;
/// Identify sequences whose length counts elements instead of encoded bytes.
template <class T>
inline constexpr bool kItemBoundedMember =
    !kByteSequence<OptionalValueT<T>> && kIsSequence<OptionalValueT<T>>;

/// Use the canonical member policy or the constraint supplied by opaque storage.
template <class Declaration>
[[nodiscard]] consteval mmltk::frameworks::reflection::FieldConstraint serialized_member_policy() {
  if constexpr (requires { Declaration::pointer; }) {
    return mmltk::frameworks::reflection::policy_of_member<Declaration::pointer>();
  } else {
    return Declaration::constraint;
  }
}

/// Check whether a directly addressable member has only materialized policy annotations.
template <class Declaration>
[[nodiscard]] consteval bool has_materialized_policy_only_annotations() {
  if constexpr (requires { Declaration::pointer; })
    return mmltk::frameworks::reflection::has_materialized_policy_only_annotations<
        Declaration::pointer>();
  return true;
}

/// Read annotation validity from the original member or its opaque declaration.
template <class Declaration>
[[nodiscard]] consteval bool serialized_policy_annotations_are_valid() {
  if constexpr (requires { Declaration::pointer; }) {
    return mmltk::frameworks::reflection::materialized_policy_annotations_are_valid<
        Declaration::pointer>();
  } else {
    return Declaration::annotations_valid;
  }
}

/// Check bound compatibility, annotation multiplicity and required limits at compile time.
/// Dynamic fields may inherit the message budget or declare both maxima together.
template <class Declaration>
[[nodiscard]] consteval bool valid_member_annotations() {
  /// Retain the member's actual wrapper when checking default construction and bounds.
  using MemberType = typename Declaration::member_type;
  constexpr auto application_policy = serialized_member_policy<Declaration>();
  constexpr bool has_byte_minimum = application_policy.minimum_bytes != 0U;
  constexpr bool has_byte_maximum = application_policy.maximum_bytes != 0U;
  std::size_t item_minima = 0U;
  constexpr bool has_item_maximum = application_policy.maximum_items != 0U;
  std::size_t canonical_nonzero_uint64_markers = 0U;
  std::size_t exact_string_constraints = 0U;
  bool valid = serialized_policy_annotations_are_valid<Declaration>();
  std::size_t minimum_bytes = application_policy.minimum_bytes;
  std::size_t maximum_bytes = application_policy.maximum_bytes;
  std::size_t minimum_items = 0U;
  std::size_t maximum_items = application_policy.maximum_items;
  Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
    /// Classify the annotation independently of the visitor's reference type.
    using A = RemoveCvRef<Annotation>;
    if constexpr (mmltk::frameworks::reflection::kPolicyAnnotation<A>) {
      // Field policy owns minimum, maximum, finite, byte/item
      // maxima, and presentation parsing.
      (void)annotation;
    } else if constexpr (std::is_same_v<A, MinItems>) {
      ++item_minima;
      minimum_items = annotation.value;
      valid = valid &&
              (kItemBoundedMember<MemberType> ||
               std::is_same_v<OptionalValueT<MemberType>, wire::Value> ||
               std::is_same_v<OptionalValueT<MemberType>, wire::FlatValue>) &&
              annotation.value > 0U;
      if constexpr (kIsArray<OptionalValueT<MemberType>>) {
        valid = valid && annotation.value <= IsArray<OptionalValueT<MemberType>>::extent;
      } else if constexpr (kIsInplaceVector<OptionalValueT<MemberType>>) {
        valid = valid && annotation.value <= IsInplaceVector<OptionalValueT<MemberType>>::capacity;
      }
    } else if constexpr (std::is_same_v<A, CanonicalNonzeroUint64>) {
      ++canonical_nonzero_uint64_markers;
      valid = valid && std::is_same_v<OptionalValueT<MemberType>, std::string>;
    } else if constexpr (is_exact_string_annotation<A>) {
      ++exact_string_constraints;
      valid = valid && std::is_same_v<OptionalValueT<MemberType>, std::string> &&
              !annotation.view().empty();
    } else if constexpr (is_default_value_annotation<A>) {
      valid = valid && std::is_constructible_v<MemberType, decltype(A::value)>;
    } else {
      // Boundary-specific annotations are audited by their
      // owning projection.
      (void)annotation;
    }
  });
  valid = valid && item_minima <= 1U && canonical_nonzero_uint64_markers <= 1U &&
          exact_string_constraints <= 1U;
  valid = valid && (!has_byte_minimum || !has_byte_maximum || minimum_bytes <= maximum_bytes);
  valid = valid && (item_minima == 0U || !has_item_maximum || minimum_items <= maximum_items);
  if constexpr (kNeedsByteLimit<MemberType>) {
    valid = valid && has_byte_maximum;
  }
  if constexpr (kItemBoundedMember<MemberType> &&
                (kIsVector<OptionalValueT<MemberType>> || kIsSpan<OptionalValueT<MemberType>>)) {
    valid = valid && has_item_maximum;
  }
  if constexpr (std::is_same_v<OptionalValueT<MemberType>, wire::Value> ||
                std::is_same_v<OptionalValueT<MemberType>, wire::FlatValue>) {
    // Dynamic CBOR is bounded by the enclosing message unless this
    // declaration opts into a narrower, recursive field budget. A
    // partial budget would describe an unenforceable contract, so both
    // dimensions travel together.
    valid =
        valid && !has_byte_minimum && item_minima == 0U && (has_byte_maximum == has_item_maximum);
  }
  return valid;
}

/// Accept absent optionals. For present fields enforce shared constraints, CBOR-specific
/// restrictions and any recursive dynamic budget.
template <class Declaration, class Value>
[[nodiscard]] bool member_constraints_accept(const Value& member_value) {
  if constexpr (kIsOptional<Value>) {
    if (!member_value) {
      return true;
    }
    return member_constraints_accept<Declaration>(*member_value);
  } else {
    constexpr auto policy = serialized_member_policy<Declaration>();
    bool valid = mmltk::frameworks::reflection::field_value_satisfies(member_value, policy);
    // CLEANUP-IGNORE: Runtime constraint evaluation consumes the compile-time policy but owns dynamic CBOR budgets.
    std::size_t dynamic_max_bytes = policy.maximum_bytes;
    std::size_t dynamic_max_items = policy.maximum_items;
    Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
      /// Identify additional wire checks after applying the materialized policy once.
      using A = RemoveCvRef<Annotation>;
      if constexpr (mmltk::frameworks::reflection::kPolicyAnnotation<A>) {
        // The materialized policy above is the one
        // parser/schema/CBOR source for shared bounds. Do not
        // reapply it by annotation.
        (void)annotation;
      } else if constexpr (std::is_same_v<A, MinItems>) {
        if constexpr (std::is_same_v<RemoveCvRef<Value>, wire::Value> ||
                      std::is_same_v<RemoveCvRef<Value>, wire::FlatValue>) {
          valid = false;
        } else {
          valid = valid && member_value.size() >= annotation.value;
        }
      } else if constexpr (std::is_same_v<A, CanonicalNonzeroUint64>) {
        valid = valid && is_canonical_nonzero_uint64(member_value);
      } else if constexpr (is_exact_string_annotation<A>) {
        valid = valid && member_value == annotation.view();
      }
    });
    if constexpr (std::is_same_v<RemoveCvRef<Value>, wire::Value> ||
                  std::is_same_v<RemoveCvRef<Value>, wire::FlatValue>) {
      if (dynamic_max_bytes != 0U || dynamic_max_items != 0U) {
        valid = valid && wire::dynamic_value_within_limits(
                             member_value, {.max_bytes = dynamic_max_bytes,
                                            .max_items = dynamic_max_items,
                                            .max_depth = wire::kMaximumNestingDepth});
      }
    }
    return valid;
  }
}
/// Accept type-level annotations here and let each field validate its own constraints.
template <class T>
[[nodiscard]] consteval bool valid_type_annotations();

/// Check members, bases and alternatives recursively. Reject references and excessive depth
/// and stop at an already active type.
template <class T, std::size_t Depth = 0U, class... Active>
[[nodiscard]] consteval bool valid_type_graph() {
  /// Use the same type identity for recursion detection across cv-qualified accesses.
  using U = RemoveCvRef<T>;
  if constexpr (!valid_type_annotations<U>()) {
    return false;
  } else if constexpr (Depth > wire::kMaximumNestingDepth || std::is_reference_v<T>) {
    return false;
  } else if constexpr ((std::is_same_v<U, Active> || ...)) {
    // Recursion is valid only after a bounded sequence/optional edge; all
    // direct by-value cycles are already ill-formed C++ object layouts.
    return true;
  } else if constexpr (kIsOptional<U> || kIsSequence<U>) {
    return valid_type_graph<NestedValueT<U>, Depth + 1U, Active..., U>();
  } else if constexpr (kIsVariant<U>) {
    return []<class... Alternatives>(std::type_identity<std::variant<Alternatives...>>) consteval {
      return (valid_type_graph<Alternatives, Depth + 1U, Active..., U>() && ...);
    }(std::type_identity<U>{});
  } else if constexpr (kReflectedObject<U>) {
    if constexpr (!std::is_default_constructible_v<U>) {
      return false;
    }
    bool valid = true;
    visit_bases<U>(
        [&]<class Base>() { valid = valid && valid_type_graph<Base, Depth + 1U, Active..., U>(); });
    visit_members<U>([&]<class Declaration>(const auto&) {
      /// Descend into the member's declared type after validating its annotations.
      using Member = typename Declaration::member_type;
      valid = valid && valid_member_annotations<Declaration>() &&
              valid_type_graph<Member, Depth + 1U, Active..., U>();
    });
    return valid;
  }
  return supported_type<U>();
}

template <class T>
[[nodiscard]] consteval bool valid_type_annotations() {
  return true;
}

/// Fail compilation for an invalid record graph, ambiguous field names or missing codecs.
template <class T>
consteval void audit_object() {
  static_assert(kReflectedObject<T>,
                "Reflected CBOR objects must be default-constructible reflected classes.");
  static_assert(reflection::unique_record_field_names<T>(),
                "Reflected CBOR member identifiers, including inherited members, must be unique.");
  static_assert(valid_type_graph<T>(),
                "Reflected CBOR type graph or annotation contract is invalid.");
  visit_members<T>([]<class Declaration>(const auto&) {
    /// Check each direct field's declared type independently to localize diagnostics.
    using Member = typename Declaration::member_type;
    static_assert(supported_type<Member>(), "Reflected CBOR member has no supported codec.");
    static_assert(valid_type_graph<Member>(), "Reflected CBOR member type graph is invalid.");
    static_assert(valid_member_annotations<Declaration>(),
                  "Reflected CBOR member annotations are invalid.");
  });
}

template <class T>
[[nodiscard]] consteval bool supported_type() {
  /// Select a codec by value type before examining any container payload.
  using U = RemoveCvRef<T>;
  if constexpr (std::is_same_v<U, wire::Value> || std::is_same_v<U, wire::FlatValue> ||
                std::is_same_v<U, std::monostate> || std::is_same_v<U, bool> ||
                std::is_same_v<U, std::byte> || std::is_enum_v<U> || std::is_integral_v<U> ||
                (std::is_floating_point_v<U> && sizeof(U) <= sizeof(double)) ||
                std::is_same_v<U, std::string> || std::is_same_v<U, std::filesystem::path> ||
                kByteSequence<U>) {
    return true;
  } else if constexpr (kIsOptional<U> || kIsSequence<U>) {
    return supported_type<NestedValueT<U>>();
  } else if constexpr (kIsVariant<U>) {
    return kUniqueVariantAlternatives<U> && unique_variant_names<U>() &&
           []<class... Alternatives>(std::type_identity<std::variant<Alternatives...>>) consteval {
             return (supported_type<Alternatives>() && ...);
           }(std::type_identity<U>{});
  } else if constexpr (kReflectedObject<U>) {
    return true;
  }
  return false;
}

template <class T>
[[nodiscard]] consteval std::string_view static_variant_name() {
  return mmltk::frameworks::reflection::type_name<T>();
}
/// Choose how ordinary records represent their field identities.
enum class ObjectLayout {
  /// Write member names as map keys and omit absent optional members.
  Named,
  /// Write an array in flattened declaration order with null for missing optionals.
  Positional
};
/// Return an owned value when materializing or an empty success token when streaming.
template <bool Materialize>
using ProjectedValue = std::conditional_t<Materialize, wire::Value, std::monostate>;
class Projection;
/// Propagate a projection error without retaining an intermediate value.
using ProjectedItem = std::expected<std::monostate, wire::EncodeError>;

/// Substitute a borrowed typed payload for a specific dynamic transport field.
struct BorrowedValue final {
  /// Identify the dynamic slot by address, including an engaged optional's contained value.
  const wire::Value* field{};
  /// Refer to the caller's typed payload for the duration of projection.
  const void* input{};
  /// Project the erased input with its original type at the supplied nesting depth.
  ProjectedItem (*project)(const void*, Projection&, std::size_t){};
};

/// Measure or write a projection and resolve borrowed transport fields by address.
class Projection final : public wire::ProjectionEncoder {
public:
  /// Count the encoded bytes under the given wire limits.
  explicit Projection(wire::Limits limits) : ProjectionEncoder(limits) {}

  /// Stream bytes into caller storage while borrowing a table of field substitutions.
  Projection(wire::ByteBuffer& bytes, wire::Limits limits, std::span<const BorrowedValue> fields)
      : ProjectionEncoder(bytes, limits), fields_(fields) {}

  /// Return the first entry matching the exact field address, or null if none matches.
  [[nodiscard]] const BorrowedValue* borrowed(const wire::Value& field) const noexcept {
    const auto found = std::ranges::find(fields_, &field, &BorrowedValue::field);
    return found == fields_.end() ? nullptr : std::addressof(*found);
  }

  /// Resolve an engaged field only. A missing optional has no substitution.
  [[nodiscard]] const BorrowedValue* borrowed(
      const std::optional<wire::Value>& field) const noexcept {
    return field ? borrowed(*field) : nullptr;
  }

private:
  /// Keep a non-owning view of substitutions for the current traversal.
  std::span<const BorrowedValue> fields_{};
};
/// Traverse a value once for materialization, measurement or output. Streaming callers must
/// finish the encoder to observe deferred wire errors.
template <ObjectLayout Layout, bool Materialize, class T>
[[nodiscard]] std::expected<ProjectedValue<Materialize>, wire::EncodeError> project_value(
    const T& value, Projection* counter, std::size_t depth);

/// Own text when building a value tree or pass the scalar directly to the encoder.
template <bool Materialize, class T>
[[nodiscard]] ProjectedValue<Materialize> project_scalar(const T& value, Projection* counter,
                                                         std::size_t depth) {
  if constexpr (Materialize) {
    if constexpr (std::same_as<T, std::string_view>)
      return wire::Value(std::string(value));
    else
      return wire::Value(value);
  } else {
    counter->scalar(value, depth);
    return {};
  }
}

/// Count or stream a generic Linux path with repeated separators collapsed, without
/// allocating a string.
void project_path(wire::ProjectionEncoder& counter, const std::filesystem::path& value,
                  std::size_t depth);
/// Build a complete owned value tree from the root in the requested object layout.
template <ObjectLayout Layout = ObjectLayout::Named, class T>
[[nodiscard]] std::expected<wire::Value, wire::EncodeError> to_value(const T& value);
/// Reconstruct an owned native result from a borrowed named value tree.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> from_value(const wire::Value& value);

/// Confine privileged access to private relation storage to the CBOR codec.
struct OpaqueCborFacade final {
  /// Validate and project private members as a named map even inside positional transport.
  template <bool Materialize, class T>
  [[nodiscard]] static std::expected<ProjectedValue<Materialize>, wire::EncodeError> EncodeObject(
      const T& value, Projection* counter, std::size_t depth);
  /// Decode private members in declaration order, rejecting missing, reordered or extra
  /// names.
  template <class T>
  [[nodiscard]] static std::expected<T, wire::DecodeError> DecodeObject(const wire::Value& value);
  /// Read private members directly from the input and enforce the policy of each field.
  template <class T>
  [[nodiscard]] static std::expected<T, wire::DecodeError> DecodeProjectedObject(
      wire::Reader& reader, std::size_t depth);
  /// Append a named map of private fields to a fixed writer, stopping at the first failure.
  template <class T>
  [[nodiscard]] static bool EncodeFixedObject(FixedCborEncoder& writer, const T& value);
};

/// Return Overflow if the wire integer cannot be represented in the requested signedness and
/// width.
template <class Integer>
[[nodiscard]] std::expected<Integer, wire::DecodeError> decode_integer_scalar(const auto source) {
  static_assert(std::is_integral_v<Integer> && !std::is_same_v<Integer, bool>);
  /// Preserve source signedness so range checks precede narrowing.
  using Source = RemoveCvRef<decltype(source)>;
  if constexpr (std::is_signed_v<Integer>) {
    std::int64_t decoded = 0;
    if constexpr (std::is_same_v<Source, std::int64_t>) {
      decoded = source;
    } else {
      static_assert(std::is_same_v<Source, std::uint64_t>);
      if (source > static_cast<std::uint64_t>(std::numeric_limits<Integer>::max())) {
        return std::unexpected(decode_error(wire::ErrorCode::Overflow));
      }
      decoded = static_cast<std::int64_t>(source);
    }
    if (decoded < static_cast<std::int64_t>(std::numeric_limits<Integer>::min()) ||
        decoded > static_cast<std::int64_t>(std::numeric_limits<Integer>::max())) {
      return std::unexpected(decode_error(wire::ErrorCode::Overflow));
    }
    return static_cast<Integer>(decoded);
  } else {
    std::uint64_t decoded = 0U;
    if constexpr (std::is_same_v<Source, std::uint64_t>) {
      decoded = source;
    } else {
      static_assert(std::is_same_v<Source, std::int64_t>);
      if (source < 0) {
        return std::unexpected(decode_error(wire::ErrorCode::Overflow));
      }
      decoded = static_cast<std::uint64_t>(source);
    }
    if (decoded > static_cast<std::uint64_t>(std::numeric_limits<Integer>::max())) {
      return std::unexpected(decode_error(wire::ErrorCode::Overflow));
    }
    return static_cast<Integer>(decoded);
  }
}

/// Accept only finite conversions that preserve the numeric value exactly.
template <class Float>
[[nodiscard]] std::expected<Float, wire::DecodeError> decode_float_scalar(const auto source) {
  static_assert(std::is_floating_point_v<Float>);
  /// Choose a round-trip comparison for floating input and a wide comparison for integers.
  using Source = RemoveCvRef<decltype(source)>;
  const Float converted = static_cast<Float>(source);
  if (!std::isfinite(converted)) {
    return std::unexpected(decode_error(wire::ErrorCode::Overflow));
  }
  if constexpr (std::is_floating_point_v<Source>) {
    if (static_cast<Source>(converted) != source) {
      return std::unexpected(decode_error(wire::ErrorCode::Overflow));
    }
  } else if (static_cast<long double>(converted) != static_cast<long double>(source)) {
    // The Linux GCC target has a lossless long-double representation of
    // every protocol integer. Compare there rather than converting an
    // out-of-range floating value back to an integer.
    return std::unexpected(decode_error(wire::ErrorCode::Overflow));
  }
  return converted;
}

/// Assign a successfully decoded value or fill an exact-size mutable span. Earlier span
/// elements remain written if a later conversion fails.
template <class T>
[[nodiscard]] std::expected<void, wire::DecodeError> from_value_into(T& destination,
                                                                     const wire::Value& value) {
  /// Distinguish caller storage from destinations that can be replaced as a whole.
  using U = RemoveCvRef<T>;
  if constexpr (kIsSpan<U>) {
    /// Preserve element constness to reject writes through read-only views.
    using Element = typename IsSpan<U>::value_type;
    if constexpr (std::is_const_v<Element>) {
      return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
    } else if constexpr (kByteSequence<U>) {
      const auto* bytes = std::get_if<wire::ByteBuffer>(&value.storage);
      if (bytes == nullptr || bytes->size() != destination.size()) {
        return std::unexpected(decode_error(wire::ErrorCode::Overflow));
      }
      std::transform(bytes->begin(), bytes->end(), destination.begin(), [](const std::byte byte) {
        return from_wire_byte<std::remove_const_t<Element>>(byte);
      });
      return {};
    } else {
      const auto* array = std::get_if<wire::Value::Array>(&value.storage);
      if (array == nullptr || array->size() != destination.size()) {
        return std::unexpected(decode_error(wire::ErrorCode::Overflow));
      }
      for (std::size_t index = 0U; index < array->size(); ++index) {
        auto decoded = from_value<std::remove_const_t<Element>>((*array)[index]);
        if (!decoded) {
          return std::unexpected(decoded.error());
        }
        destination[index] = std::move(*decoded);
      }
      return {};
    }
  } else {
    auto decoded = from_value<U>(value);
    if (!decoded) {
      return std::unexpected(decoded.error());
    }
    destination = std::move(*decoded);
    return {};
  }
}

/// Decode flat members under their declared byte and item budgets and handle explicit null
/// for optional storage.
template <class Declaration, class T>
[[nodiscard]] std::expected<void, wire::DecodeError> from_member_value_into(
    T& destination, const wire::Value& value) {
  /// Preserve the optional wrapper for reset or emplacement.
  using U = RemoveCvRef<T>;
  /// Determine whether the field requires a bounded flat conversion.
  using MemberValue = OptionalValueT<U>;
  if constexpr (std::is_same_v<MemberValue, wire::FlatValue>) {
    constexpr auto policy = serialized_member_policy<Declaration>();
    static_assert(policy.maximum_bytes != 0U && policy.maximum_items != 0U);
    if constexpr (kIsOptional<U>) {
      if (std::holds_alternative<std::monostate>(value.storage)) {
        destination.reset();
        return {};
      }
    }
    auto decoded = wire::FlatValue::from_value(value, {.max_bytes = policy.maximum_bytes,
                                                       .max_items = policy.maximum_items,
                                                       .max_depth = wire::kMaximumNestingDepth});
    if (!decoded) {
      return std::unexpected(decoded.error());
    }
    if constexpr (kIsOptional<U>) {
      destination.emplace(std::move(*decoded));
    } else {
      destination = std::move(*decoded);
    }
    return {};
  } else {
    return from_value_into(destination, value);
  }
}

/// Visit ordinary fields in flattened order, skipping absent optionals only for named maps.
template <ObjectLayout Layout, class T, class Visitor>
  requires(!reflection::kOpaqueRelationStorage<RemoveCvRef<T>>)
constexpr void visit_object_fields(T& value, Visitor&& visitor) {
  reflection::visit_record_fields<RemoveCvRef<T>>([&]<class Declaration>(const auto& fact) {
    if constexpr (requires { Declaration::pointer; }) {
      auto& member = value.*Declaration::pointer;
      if constexpr (Layout == ObjectLayout::Named && kIsOptional<RemoveCvRef<decltype(member)>>) {
        if (!member.has_value())
          return;
      }
      visitor.template operator()<Declaration>(fact, member);
    }
  });
}

/// Count emitted key-value pairs before writing the definite-length map header.
template <class T>
[[nodiscard]] std::size_t reflected_object_present_count(const T& value) {
  if constexpr (reflection::kOpaqueRelationStorage<T>) {
    return declarations<T>().size();
  } else {
    std::size_t count = 0U;
    visit_object_fields<ObjectLayout::Named>(value,
                                             [&]<class>(const auto&, const auto&) { ++count; });
    return count;
  }
}

/// Validate each field and project it into the current object. Retain the first failing
/// member's path and stop emitting fields.
template <ObjectLayout Layout, bool Materialize, class T, class Fields>
  requires(!mmltk::frameworks::reflection::kOpaqueRelationStorage<T>)
void append_reflected_object_fields(const T& value, Fields& object,
                                    std::optional<wire::EncodeError>& failure, Projection* counter,
                                    const std::size_t depth) {
  visit_object_fields<Layout>(value, [&]<class Declaration>(const auto& fact, const auto& member) {
    if (failure)
      return;
    /// Identify dynamic slots eligible for direct positional substitution.
    using MemberType = RemoveCvRef<decltype(member)>;
    if constexpr (!Materialize && Layout == ObjectLayout::Positional &&
                  std::same_as<OptionalValueT<MemberType>, wire::Value>) {
      if (const auto* field = counter->borrowed(member)) {
        constexpr auto policy = serialized_member_policy<Declaration>();
        auto encoded = counter->bounded_field(
            policy.maximum_bytes, policy.maximum_items, depth + 1U,
            [&] { return field->project(field->input, *counter, depth + 1U); });
        if (!encoded) {
          failure = std::move(encoded.error());
          prepend_path(*failure, fact.member_name);
        }
        return;
      }
    }
    if (!member_constraints_accept<Declaration>(member)) {
      failure = encode_error(wire::ErrorCode::LimitExceeded);
      prepend_path(*failure, fact.member_name);
    } else {
      if constexpr (!Materialize && Layout == ObjectLayout::Named)
        counter->scalar(fact.member_name, depth + 1U);
      auto encoded = project_value<Layout, Materialize>(member, counter, depth + 1U);
      if (!encoded) {
        failure = encoded.error();
        prepend_path(*failure, fact.member_name);
      } else if constexpr (Materialize) {
        if constexpr (Layout == ObjectLayout::Named)
          object.emplace_back(std::string(fact.member_name), std::move(*encoded));
        else
          object.push_back(std::move(*encoded));
      }
    }
  });
}

/// Audit the record and project its fields using the chosen layout or the opaque storage
/// codec.
template <ObjectLayout Layout, bool Materialize, class T>
[[nodiscard]] std::expected<ProjectedValue<Materialize>, wire::EncodeError> encode_object(
    const T& value, Projection* counter, const std::size_t depth) {
  audit_object<T>();
  if constexpr (mmltk::frameworks::reflection::kOpaqueRelationStorage<T>) {
    return OpaqueCborFacade::EncodeObject<Materialize>(value, counter, depth);
  } else {
    /// Collect key-value pairs for named records or ordered elements for positional records.
    using Fields =
        std::conditional_t<Layout == ObjectLayout::Named, wire::Value::Object, wire::Value::Array>;
    std::conditional_t<Materialize, Fields, std::monostate> object;
    const std::size_t count = Layout == ObjectLayout::Named ? reflected_object_present_count(value)
                                                            : record_field_count<T>();
    if constexpr (Materialize)
      object.reserve(count);
    else if constexpr (Layout == ObjectLayout::Named)
      counter->object(count, depth);
    else
      counter->array(count, depth);
    std::optional<wire::EncodeError> failure;
    append_reflected_object_fields<Layout, Materialize>(value, object, failure, counter, depth);
    if (failure)
      return std::unexpected(std::move(*failure));
    return ProjectedValue<Materialize>(std::move(object));
  }
}

/// Retain borrowed field matches in declaration order for one concrete record type.
template <class Record>
  requires(kReflectedObject<Record> && !reflection::kOpaqueRelationStorage<Record>)
class RecordMatches final {
  /// Track the first value and whether another input claimed its ordinal.
  struct Slot {
    /// Borrow the first matching value, or remain null when the field is absent.
    const wire::Value* value = nullptr;
    /// Preserve a collision for reporting in declaration order.
    bool duplicate = false;
  };

  /// Reserve exactly one slot for each flattened member, including inherited members.
  std::array<Slot, record_field_count<Record>()> slots_{};

public:
  /// Borrow a value until decoding ends. Return false for an invalid ordinal or a repeat,
  /// keeping the original value on a repeat.
  [[nodiscard]] bool capture(std::size_t ordinal, const wire::Value& value) noexcept {
    if (ordinal >= slots_.size())
      return false;
    auto& slot = slots_[ordinal];
    if (slot.value) {
      slot.duplicate = true;
      return false;
    }
    slot.value = &value;
    return true;
  }

  /// Inspect a slot by a known in-range ordinal without copying the input.
  [[nodiscard]] const Slot& operator[](std::size_t ordinal) const noexcept {
    return slots_[ordinal];
  }
};

/// Borrow recognized values and return the first unknown key, deferring errors until declared
/// fields have been checked.
template <class T>
[[nodiscard]] const std::string* gather_named_fields(const wire::Value::Object& object,
                                                     RecordMatches<T>& matches) {
  const std::string* unknown = nullptr;
  for (const auto& [name, value] : object) {
    if (const auto ordinal = reflection::kRecordNameIndex<T>.find(name))
      (void)matches.capture(*ordinal, value);
    else if (!unknown)
      unknown = &name;
  }
  return unknown;
}

/// Consume matched slots in declaration order. Leave absent optionals at their initial values
/// and report the first failed conversion or constraint.
template <class T>
  requires(!reflection::kOpaqueRelationStorage<T>)
void decode_reflected_object_fields(T& result, const RecordMatches<T>& matches, std::size_t& index,
                                    std::optional<wire::DecodeError>& failure) {
  reflection::visit_record_fields<T>([&]<class Declaration>(const auto& fact) {
    if constexpr (requires { Declaration::pointer; }) {
      if (!failure) {
        constexpr auto member = Declaration::pointer;
        const std::string_view name = fact.member_name;
        const auto& source = matches[index++];
        if (source.value != nullptr) {
          if (source.duplicate) {
            failure = decode_error(wire::ErrorCode::DuplicateKey);
            prepend_path(*failure, name);
            return;
          }
          auto decoded = from_member_value_into<Declaration>(result.*member, *source.value);
          if (!decoded) {
            failure = decoded.error();
            prepend_path(*failure, name);
          } else if (!member_constraints_accept<Declaration>(result.*member)) {
            failure = decode_error(wire::ErrorCode::LimitExceeded);
            prepend_path(*failure, name);
          }
        } else if constexpr (!kIsOptional<RemoveCvRef<decltype(result.*member)>>) {
          failure = decode_error(wire::ErrorCode::UnknownKey);
          prepend_path(*failure, name);
        }
      }
    }
  });
}

/// Preserve an earlier decode error or reject the first unconsumed key in an ordered map.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> finish_decoded_object(
    T result, const wire::Value::Object& object, const std::size_t source_index,
    std::optional<wire::DecodeError> failure) {
  if (failure)
    return std::unexpected(std::move(*failure));
  if (source_index != object.size()) {
    auto error = decode_error(wire::ErrorCode::UnknownKey);
    prepend_path(error, object[source_index].first);
    return std::unexpected(std::move(error));
  }
  return result;
}

/// Construct a record from captured fields, giving declared-field errors priority over any
/// unknown key.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode_matches(
    const RecordMatches<T>& matches, const std::string* unknown = nullptr) {
  audit_object<T>();
  T result{};
  std::optional<wire::DecodeError> failure;
  std::size_t index = 0U;
  decode_reflected_object_fields(result, matches, index, failure);
  if (failure)
    return std::unexpected(std::move(*failure));
  if (unknown != nullptr) {
    auto error = decode_error(wire::ErrorCode::UnknownKey);
    prepend_path(error, *unknown);
    return std::unexpected(std::move(error));
  }
  return result;
}

/// Dispatch to ordered opaque decoding or match ordinary map entries by name.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode_object(const wire::Value& value) {
  if constexpr (mmltk::frameworks::reflection::kOpaqueRelationStorage<T>) {
    audit_object<T>();
    return OpaqueCborFacade::DecodeObject<T>(value);
  } else {
    // CLEANUP-IGNORE: The common object-kind guard precedes different ordinary reflected and opaque-relation decoding algorithms.
    const auto* object = std::get_if<wire::Value::Object>(&value.storage);
    if (object == nullptr)
      return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
    RecordMatches<T> matches{};
    const auto* unknown = gather_named_fields<T>(*object, matches);
    return decode_matches<T>(matches, unknown);
  }
}

template <bool Materialize, class T>
[[nodiscard]] std::expected<ProjectedValue<Materialize>, wire::EncodeError>
OpaqueCborFacade::EncodeObject(const T& value, Projection* counter, const std::size_t depth) {
  static_assert(mmltk::frameworks::reflection::kOpaqueRelationStorage<T>);
  std::conditional_t<Materialize, wire::Value::Object, std::monostate> object;
  if constexpr (Materialize)
    object.reserve(declarations<T>().size());
  else
    counter->object(declarations<T>().size(), depth);
  std::optional<wire::EncodeError> failure;
  mmltk::frameworks::reflection::detail::OpaqueRelationStorageAccess::VisitMember(
      value, [&]<std::meta::info Member>(const auto& member_value) {
        if (failure)
          return;
        constexpr auto policy = mmltk::frameworks::reflection::policy_of<Member>();
        const std::string_view name = std::define_static_string(std::meta::identifier_of(Member));
        if (!mmltk::frameworks::reflection::field_value_satisfies(member_value, policy)) {
          failure = encode_error(wire::ErrorCode::LimitExceeded);
          prepend_path(*failure, name);
          return;
        }
        if constexpr (!Materialize)
          counter->scalar(name, depth + 1U);
        // Opaque relation storage retains its named representation in both layouts.
        auto encoded =
            project_value<ObjectLayout::Named, Materialize>(member_value, counter, depth + 1U);
        if (!encoded) {
          failure = encoded.error();
          prepend_path(*failure, name);
          return;
        }
        if constexpr (Materialize)
          object.emplace_back(std::string(name), std::move(*encoded));
      });
  if (failure)
    return std::unexpected(std::move(*failure));
  return ProjectedValue<Materialize>(std::move(object));
}

template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> OpaqueCborFacade::DecodeObject(
    const wire::Value& value) {
  static_assert(mmltk::frameworks::reflection::kOpaqueRelationStorage<T>);
  // CLEANUP-IGNORE: The common object-kind guard precedes different ordinary reflected and opaque-relation decoding algorithms.
  const auto* object = std::get_if<wire::Value::Object>(&value.storage);
  if (object == nullptr)
    return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
  T result{};
  std::size_t source_index = 0U;
  std::optional<wire::DecodeError> failure;
  mmltk::frameworks::reflection::detail::OpaqueRelationStorageAccess::VisitMember(
      result, [&]<std::meta::info Member>(auto& member_value) {
        if (failure)
          return;
        const auto name = std::define_static_string(std::meta::identifier_of(Member));
        if (source_index >= object->size() || (*object)[source_index].first != name) {
          failure = decode_error(wire::ErrorCode::UnknownKey);
          prepend_path(*failure, name);
          return;
        }
        auto decoded = from_value_into(member_value, (*object)[source_index].second);
        if (!decoded) {
          failure = decoded.error();
          prepend_path(*failure, name);
          return;
        }
        constexpr auto policy = mmltk::frameworks::reflection::policy_of<Member>();
        if (!mmltk::frameworks::reflection::field_value_satisfies(member_value, policy)) {
          failure = decode_error(wire::ErrorCode::LimitExceeded);
          prepend_path(*failure, name);
          return;
        }
        ++source_index;
      });
  return finish_decoded_object(std::move(result), *object, source_index, std::move(failure));
}

/// Write the named discriminator before the payload and apply the chosen layout within the
/// selected alternative.
template <ObjectLayout Layout, bool Materialize, class Variant>
[[nodiscard]] std::expected<ProjectedValue<Materialize>, wire::EncodeError> encode_variant(
    const Variant& value, Projection* counter, const std::size_t depth) {
  return std::visit(
      [&](const auto& alternative)
          -> std::expected<ProjectedValue<Materialize>, wire::EncodeError> {
        /// Recover the active payload type for the discriminator spelling.
        using Alternative = RemoveCvRef<decltype(alternative)>;
        if constexpr (!Materialize) {
          counter->object(wire::VariantEnvelope::field_count, depth);
          counter->scalar(wire::VariantEnvelope::kind_key, depth + 1U);
          counter->scalar(static_variant_name<Alternative>(), depth + 1U);
          counter->scalar(wire::VariantEnvelope::payload_key, depth + 1U);
        }
        auto encoded = project_value<Layout, Materialize>(alternative, counter, depth + 1U);
        if (!encoded) {
          prepend_path(encoded.error(), wire::VariantEnvelope::payload_key);
          return std::unexpected(std::move(encoded.error()));
        }
        if constexpr (Materialize) {
          wire::Value::Object object;
          object.reserve(wire::VariantEnvelope::field_count);
          object.emplace_back(wire::VariantEnvelope::kind_key,
                              wire::Value(std::string(static_variant_name<Alternative>())));
          object.emplace_back(wire::VariantEnvelope::payload_key, std::move(*encoded));
          return wire::Value(std::move(object));
        } else
          return std::monostate{};
      },
      value);
}

/// Return no match for an unknown discriminator and preserve a matched payload's own decode
/// error.
template <class Variant, class Decode>
  requires kIsVariant<Variant>
[[nodiscard]] std::optional<std::expected<Variant, wire::DecodeError>> decode_variant_payload(
    const std::string_view kind, Decode&& decode) {
  template for (constexpr auto type : std::define_static_array(
                    std::meta::template_arguments_of(std::meta::dealias(^^Variant)))) {
    /// Recover the concrete type to invoke the decoder when its discriminator matches.
    using Alternative = typename[:type:];
    if (kind == static_variant_name<Alternative>()) {
      return decode.template operator()<Alternative>().transform([](Alternative&& payload) {
        return Variant(std::in_place_type<Alternative>, std::move(payload));
      });
    }
  }
  return std::nullopt;
}

/// Require the two envelope keys in order and qualify failures with the discriminator or
/// payload key.
template <class Variant>
[[nodiscard]] std::expected<Variant, wire::DecodeError> decode_variant(const wire::Value& value) {
  const auto kind_error = [](wire::ErrorCode code) {
    auto error = decode_error(code);
    prepend_path(error, wire::VariantEnvelope::kind_key);
    return std::unexpected(std::move(error));
  };
  const auto* object = std::get_if<wire::Value::Object>(&value.storage);
  if (object == nullptr || object->size() != wire::VariantEnvelope::field_count ||
      (*object)[0].first != wire::VariantEnvelope::kind_key ||
      (*object)[1].first != wire::VariantEnvelope::payload_key) {
    return kind_error(wire::ErrorCode::TypeMismatch);
  }
  const auto* kind = std::get_if<std::string>(&(*object)[0].second.storage);
  if (kind == nullptr)
    return kind_error(wire::ErrorCode::TypeMismatch);
  auto match = decode_variant_payload<Variant>(
      *kind, [&]<class Alternative>() { return from_value<Alternative>((*object)[1].second); });
  if (!match)
    return kind_error(wire::ErrorCode::UnknownKey);
  if (!match->has_value())
    prepend_path(match->error(), wire::VariantEnvelope::payload_key);
  return std::move(*match);
}

template <ObjectLayout Layout, bool Materialize, class T>
[[nodiscard]] std::expected<ProjectedValue<Materialize>, wire::EncodeError> project_value(
    const T& value, Projection* counter, const std::size_t depth) {
  /// Dispatch on the underlying type while reading the original value by reference.
  using U = RemoveCvRef<T>;
  static_assert(supported_type<U>(), "Attempted to encode an unsupported reflected CBOR type.");
  if constexpr (std::is_same_v<U, wire::Value>) {
    if constexpr (Materialize)
      return value;
    else {
      counter->value(value, depth);
      return std::monostate{};
    }
  } else if constexpr (std::is_same_v<U, wire::FlatValue>) {
    return value.visit([&]<class FlatLeaf>(const FlatLeaf& leaf) -> ProjectedValue<Materialize> {
      /// Separate a flat scalar from an array requiring one nested visit per element.
      using Leaf = RemoveCvRef<FlatLeaf>;
      if constexpr (kFlatScalar<Leaf>) {
        return project_scalar<Materialize>(leaf, counter, depth);
      } else {
        std::conditional_t<Materialize, wire::Value::Array, std::monostate> encoded;
        if constexpr (Materialize)
          encoded.reserve(leaf.size());
        else
          counter->array(leaf.size(), depth);
        for (const auto& scalar : leaf) {
          auto item = std::visit(
              [&](const auto& component) {
                return project_scalar<Materialize>(component, counter, depth + 1U);
              },
              scalar);
          if constexpr (Materialize)
            encoded.push_back(std::move(item));
        }
        return ProjectedValue<Materialize>(std::move(encoded));
      }
    });
  } else if constexpr (std::is_same_v<U, std::monostate> || std::is_same_v<U, bool>) {
    return project_scalar<Materialize>(value, counter, depth);
  } else if constexpr (std::is_same_v<U, std::byte>) {
    return project_scalar<Materialize>(
        static_cast<std::uint64_t>(std::to_integer<unsigned char>(value)), counter, depth);
  } else if constexpr (std::is_integral_v<U> && std::is_signed_v<U>) {
    return project_scalar<Materialize>(static_cast<std::int64_t>(value), counter, depth);
  } else if constexpr (std::is_integral_v<U>) {
    return project_scalar<Materialize>(static_cast<std::uint64_t>(value), counter, depth);
  } else if constexpr (std::is_floating_point_v<U>) {
    if (!std::isfinite(value))
      return std::unexpected(encode_error(wire::ErrorCode::InvalidFloat));
    const double encoded = static_cast<double>(value);
    if (static_cast<U>(encoded) != value)
      return std::unexpected(encode_error(wire::ErrorCode::Overflow));
    return project_scalar<Materialize>(encoded, counter, depth);
  } else if constexpr (std::is_same_v<U, std::string>) {
    return project_scalar<Materialize>(value, counter, depth);
  } else if constexpr (std::is_same_v<U, std::filesystem::path>) {
    if constexpr (Materialize)
      return wire::Value(value.generic_string());
    else {
      project_path(*counter, value, depth);
      return std::monostate{};
    }
  } else if constexpr (std::is_enum_v<U>) {
    for (const auto& enumerator : enumerators<U>()) {
      if (value == enumerator.value)
        return project_scalar<Materialize>(enumerator.name, counter, depth);
    }
    return std::unexpected(encode_error(wire::ErrorCode::Overflow));
  } else if constexpr (kByteSequence<U>) {
    if constexpr (Materialize) {
      wire::ByteBuffer bytes;
      bytes.reserve(value.size());
      std::transform(value.begin(), value.end(), std::back_inserter(bytes),
                     [](const auto byte) { return to_wire_byte(byte); });
      return wire::Value(std::move(bytes));
    } else {
      counter->scalar(std::as_bytes(std::span(value)), depth);
      return std::monostate{};
    }
  } else if constexpr (kIsOptional<U>) {
    if (value)
      return project_value<Layout, Materialize>(*value, counter, depth);
    return project_scalar<Materialize>(std::monostate{}, counter, depth);
  } else if constexpr (kIsVariant<U>) {
    static_assert(kUniqueVariantAlternatives<U>,
                  "Reflected CBOR variant alternatives require unique type identifiers.");
    return encode_variant<Layout, Materialize>(value, counter, depth);
  } else if constexpr (kIsSequence<U>) {
    std::conditional_t<Materialize, wire::Value::Array, std::monostate> array;
    if constexpr (Materialize)
      array.reserve(value.size());
    else
      counter->array(value.size(), depth);
    for (const auto& element : value) {
      auto encoded = project_value<Layout, Materialize>(element, counter, depth + 1U);
      if (!encoded)
        return std::unexpected(encoded.error());
      if constexpr (Materialize)
        array.push_back(std::move(*encoded));
    }
    return ProjectedValue<Materialize>(std::move(array));
  } else {
    return encode_object<Layout, Materialize>(value, counter, depth);
  }
}

template <ObjectLayout Layout, class T>
[[nodiscard]] std::expected<wire::Value, wire::EncodeError> to_value(const T& value) {
  return project_value<Layout, true>(value, nullptr, 0U);
}

// The fixed browser result and contract both need a conservative
// encoded-byte bound, but neither may grow a second CBOR vocabulary.  Keep
// this projection beside to_value(): it follows the same reflected type graph
// and the wire::head_size rule shared by Writer and CountingEncoder.
/// Add encoded byte counts, throwing on overflow to prevent undersized storage.
[[nodiscard]] constexpr std::size_t cbor_size_add(const std::size_t left, const std::size_t right) {
  if (left > std::numeric_limits<std::size_t>::max() - right) {
    throw "reflected CBOR byte bound overflow";
  }
  return left + right;
}

/// Check the product of a sequence count and its element bound before reserving space.
[[nodiscard]] constexpr std::size_t cbor_size_multiply(const std::size_t left,
                                                       const std::size_t right) {
  if (left != 0U && right > std::numeric_limits<std::size_t>::max() / left) {
    throw "reflected CBOR byte bound overflow";
  }
  return left * right;
}

/// Include the definite-length text header in a UTF-8 byte budget.
[[nodiscard]] consteval std::size_t cbor_text_size(const std::size_t bytes) {
  return cbor_size_add(wire::head_size(bytes), bytes);
}

/// Account for a byte string's length header and binary payload.
[[nodiscard]] consteval std::size_t cbor_byte_string_size(const std::size_t bytes) {
  return cbor_size_add(wire::head_size(bytes), bytes);
}

/// Choose the larger of two mutually exclusive encoding budgets.
[[nodiscard]] consteval std::size_t cbor_maximum(const std::size_t left, const std::size_t right) {
  return left < right ? right : left;
}

/// Read a required positive field limit at compile time or fail with the supplied diagnostic.
template <class Declaration, std::size_t mmltk::frameworks::reflection::FieldConstraint::* Bound>
[[nodiscard]] consteval std::size_t required_member_bound(const char* error) {
  constexpr auto policy = serialized_member_policy<Declaration>();
  constexpr std::size_t result = policy.*Bound;
  if (result == 0U)
    throw error;
  return result;
}

/// Require the declaration to bound a text, binary or dynamic payload in bytes.
template <class Declaration>
[[nodiscard]] consteval std::size_t maximum_member_bytes() {
  return required_member_bound<Declaration,
                               &mmltk::frameworks::reflection::FieldConstraint::maximum_bytes>(
      "reflected CBOR text or dynamic value requires one positive byte bound");
}

/// Require a positive element ceiling before deriving a dynamic container's worst case.
template <class Declaration>
[[nodiscard]] consteval std::size_t maximum_member_items() {
  return required_member_bound<Declaration,
                               &mmltk::frameworks::reflection::FieldConstraint::maximum_items>(
      "reflected CBOR sequence or dynamic value requires one positive item bound");
}

/// Clamp the declared item limit to the storage capacity, using capacity when no limit is
/// set.
template <class Declaration>
[[nodiscard]] consteval std::size_t maximum_member_items_or_capacity(const std::size_t capacity) {
  constexpr std::size_t declared = serialized_member_policy<Declaration>().maximum_items;
  return declared == 0U || declared > capacity ? capacity : declared;
}
/// Choose who accounts for complete recursive wire values in an encoded size bound.
enum class DynamicValueBound {
  /// Derive the dynamic payload cost from the field's byte and item limits.
  Full,
  /// Leave recursive payloads to a separate aggregate budget while counting other fields.
  ExternallyBudgeted
};
/// Bound the named encoding of a complete type at compile time. Variable-size leaves need an
/// enclosing declaration that supplies their limits.
template <class T, DynamicValueBound Mode = DynamicValueBound::Full>
[[nodiscard]] consteval std::size_t maximum_cbor_bytes();

/// Bound a dynamic subtree by the largest legal scalar, array or string-keyed map down to the
/// nesting ceiling.
[[nodiscard]] consteval std::size_t maximum_dynamic_cbor_bytes(const std::size_t maximum_bytes,
                                                               const std::size_t maximum_items,
                                                               const std::size_t depth) {
  const std::size_t scalar = cbor_maximum(
      9U, cbor_maximum(cbor_text_size(maximum_bytes), cbor_byte_string_size(maximum_bytes)));
  if (depth == wire::kMaximumNestingDepth) {
    return cbor_maximum(scalar, wire::head_size(0U));
  }
  const std::size_t child = maximum_dynamic_cbor_bytes(maximum_bytes, maximum_items, depth + 1U);
  const std::size_t array =
      cbor_size_add(wire::head_size(maximum_items), cbor_size_multiply(maximum_items, child));
  const std::size_t object_member = cbor_size_add(cbor_text_size(maximum_bytes), child);
  const std::size_t object = cbor_size_add(wire::head_size(maximum_items),
                                           cbor_size_multiply(maximum_items, object_member));
  return cbor_maximum(scalar, cbor_maximum(array, object));
}

/// Bound a flat value by its largest scalar or a single array of such scalars.
[[nodiscard]] consteval std::size_t maximum_flat_dynamic_cbor_bytes(
    const std::size_t maximum_bytes, const std::size_t maximum_items) {
  const std::size_t scalar = cbor_maximum(
      9U, cbor_maximum(cbor_text_size(maximum_bytes), cbor_byte_string_size(maximum_bytes)));
  const std::size_t array =
      cbor_size_add(wire::head_size(maximum_items), cbor_size_multiply(maximum_items, scalar));
  return cbor_maximum(scalar, array);
}

/// Use the enclosing member's text limit for each string or path in the sequence.
template <class Declaration, class Item, DynamicValueBound Mode>
[[nodiscard]] consteval std::size_t maximum_sequence_element_bytes() {
  /// Recognize text elements independently of the sequence's access qualifiers.
  using U = RemoveCvRef<Item>;
  if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::filesystem::path>) {
    return cbor_text_size(maximum_member_bytes<Declaration>());
  } else {
    return maximum_cbor_bytes<U, Mode>();
  }
}

/// Compute a field's encoded value bound using its declared limits, fixed extents and dynamic
/// payload accounting mode.
template <class Declaration, class Value, DynamicValueBound Mode = DynamicValueBound::Full>
[[nodiscard]] consteval std::size_t maximum_member_cbor_bytes() {
  /// Determine which storage bounds apply before descending through optional layers.
  using U = RemoveCvRef<Value>;
  if constexpr (kIsOptional<U>) {
    return cbor_maximum(
        1U, maximum_member_cbor_bytes<Declaration, typename IsOptional<U>::value_type, Mode>());
  } else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::filesystem::path>) {
    return cbor_text_size(maximum_member_bytes<Declaration>());
  } else if constexpr (std::is_same_v<U, wire::Value>) {
    if constexpr (Mode == DynamicValueBound::ExternallyBudgeted) {
      return 0U;
    } else {
      return maximum_dynamic_cbor_bytes(maximum_member_bytes<Declaration>(),
                                        maximum_member_items<Declaration>(), 0U);
    }
  } else if constexpr (std::is_same_v<U, wire::FlatValue>) {
    return maximum_flat_dynamic_cbor_bytes(maximum_member_bytes<Declaration>(),
                                           maximum_member_items<Declaration>());
  } else if constexpr (kByteSequence<U>) {
    if constexpr (kIsArray<U>) {
      return cbor_byte_string_size(IsArray<U>::extent);
    } else if constexpr (kIsSpan<U>) {
      if constexpr (IsSpan<U>::extent != std::dynamic_extent) {
        return cbor_byte_string_size(IsSpan<U>::extent);
      }
      return cbor_byte_string_size(maximum_member_bytes<Declaration>());
    } else {
      return cbor_byte_string_size(maximum_member_bytes<Declaration>());
    }
  } else if constexpr (kIsVector<U>) {
    const std::size_t items = maximum_member_items<Declaration>();
    return cbor_size_add(
        wire::head_size(items),
        cbor_size_multiply(
            items,
            maximum_sequence_element_bytes<Declaration, typename IsVector<U>::value_type, Mode>()));
  } else if constexpr (kIsArray<U>) {
    return cbor_size_add(
        wire::head_size(IsArray<U>::extent),
        cbor_size_multiply(
            IsArray<U>::extent,
            maximum_sequence_element_bytes<Declaration, typename IsArray<U>::value_type, Mode>()));
  } else if constexpr (kIsSpan<U>) {
    const std::size_t items = IsSpan<U>::extent == std::dynamic_extent
                                  ? maximum_member_items<Declaration>()
                                  : IsSpan<U>::extent;
    return cbor_size_add(
        wire::head_size(items),
        cbor_size_multiply(
            items,
            maximum_sequence_element_bytes<Declaration, typename IsSpan<U>::value_type, Mode>()));
  } else if constexpr (kIsInplaceVector<U>) {
    const std::size_t items =
        maximum_member_items_or_capacity<Declaration>(IsInplaceVector<U>::capacity);
    return cbor_size_add(
        wire::head_size(items),
        cbor_size_multiply(
            items,
            maximum_sequence_element_bytes<Declaration, typename IsInplaceVector<U>::value_type,
                                           Mode>()));
  } else {
    return maximum_cbor_bytes<U, Mode>();
  }
}

/// Sum a caller's per-field byte contributions across the complete base and member order.
template <class T, class Contribution>
[[nodiscard]] consteval std::size_t reflected_object_member_sum(const Contribution& contribution) {
  std::size_t result = 0U;
  reflection::visit_owned_record_fields<T>([&]<class Owner, class Declaration>(const auto& fact) {
    result = cbor_size_add(result, contribution.template operator()<Owner, Declaration>(fact));
  });
  return result;
}

/// Include each text key and its maximum encoded payload, excluding the map header.
template <class T, DynamicValueBound Mode>
[[nodiscard]] consteval std::size_t maximum_reflected_object_members_bytes() {
  return reflected_object_member_sum<T>([]<class Owner, class Declaration>(const auto& fact) {
    /// Use the field's declared type alongside its owning policy for payload sizing.
    using Member = typename Declaration::member_type;
    return cbor_size_add(cbor_text_size(fact.member_name.size()),
                         maximum_member_cbor_bytes<Declaration, Member, Mode>());
  });
}

/// Budget both envelope keys and independent maxima for discriminator text and payload.
template <class Variant, DynamicValueBound Mode>
[[nodiscard]] consteval std::size_t maximum_variant_cbor_bytes() {
  return []<class... Alternatives>(std::type_identity<std::variant<Alternatives...>>) consteval {
    std::size_t kind = 0U;
    std::size_t payload = 0U;
    ((kind = cbor_maximum(kind, cbor_text_size(static_variant_name<Alternatives>().size())),
      payload = cbor_maximum(payload, maximum_cbor_bytes<Alternatives, Mode>())),
     ...);
    const std::size_t members =
        cbor_size_add(cbor_text_size(wire::VariantEnvelope::kind_key.size()), kind);
    return cbor_size_add(
        cbor_size_add(wire::head_size(wire::VariantEnvelope::field_count), members),
        cbor_size_add(cbor_text_size(wire::VariantEnvelope::payload_key.size()), payload));
  }(std::type_identity<RemoveCvRef<Variant>>{});
}

template <class T, DynamicValueBound Mode>
[[nodiscard]] consteval std::size_t maximum_cbor_bytes() {
  /// Resolve the value type whose range, extent or record graph determines the bound.
  using U = RemoveCvRef<T>;
  static_assert(supported_type<U>(), "A reflected CBOR byte bound requires a supported wire type.");
  if constexpr (std::is_same_v<U, wire::Value> && Mode == DynamicValueBound::ExternallyBudgeted) {
    return 0U;
  } else if constexpr (std::is_same_v<U, std::monostate>) {
    return 1U;
  } else if constexpr (std::is_same_v<U, bool>) {
    return 1U;
  } else if constexpr (std::is_same_v<U, std::byte>) {
    return wire::head_size(255U);
  } else if constexpr (std::is_integral_v<U> && std::is_signed_v<U>) {
    const std::size_t positive =
        wire::head_size(static_cast<std::uint64_t>(std::numeric_limits<U>::max()));
    const std::size_t negative =
        wire::head_size(static_cast<std::uint64_t>(-(std::numeric_limits<U>::lowest() + 1)));
    return cbor_maximum(positive, negative);
  } else if constexpr (std::is_integral_v<U>) {
    return wire::head_size(static_cast<std::uint64_t>(std::numeric_limits<U>::max()));
  } else if constexpr (std::is_floating_point_v<U>) {
    return sizeof(U) <= sizeof(float) ? 5U : 9U;
  } else if constexpr (std::is_enum_v<U>) {
    std::size_t bytes = 0U;
    for (const auto& enumerator : enumerators<U>()) {
      bytes = cbor_maximum(bytes, cbor_text_size(enumerator.name.size()));
    }
    if (bytes == 0U)
      throw "reflected CBOR enum has no enumerators";
    return bytes;
  } else if constexpr (kIsOptional<U>) {
    return cbor_maximum(1U, maximum_cbor_bytes<typename IsOptional<U>::value_type, Mode>());
  } else if constexpr (kIsVariant<U>) {
    return maximum_variant_cbor_bytes<U, Mode>();
  } else if constexpr (kIsArray<U>) {
    if constexpr (kByteSequence<U>) {
      return cbor_byte_string_size(IsArray<U>::extent);
    } else {
      return cbor_size_add(
          wire::head_size(IsArray<U>::extent),
          cbor_size_multiply(IsArray<U>::extent,
                             maximum_cbor_bytes<typename IsArray<U>::value_type, Mode>()));
    }
  } else if constexpr (kIsInplaceVector<U>) {
    return cbor_size_add(
        wire::head_size(IsInplaceVector<U>::capacity),
        cbor_size_multiply(IsInplaceVector<U>::capacity,
                           maximum_cbor_bytes<typename IsInplaceVector<U>::value_type, Mode>()));
  } else if constexpr (kReflectedObject<U>) {
    audit_object<U>();
    return cbor_size_add(wire::head_size(record_field_count<U>()),
                         maximum_reflected_object_members_bytes<U, Mode>());
  } else {
    throw "reflected CBOR byte bound needs declaration-owned dynamic limits";
  }
}

/// Check fixed capacity or extent before decoding each index. Return the first element error
/// without publishing a partial sequence.
template <class Sequence, class Decode>
  requires kIsOwnedSequence<Sequence>
[[nodiscard]] std::expected<Sequence, wire::DecodeError> decode_sequence(const std::size_t count,
                                                                         Decode&& decode) {
  if constexpr (kIsArray<Sequence>) {
    if (count != IsArray<Sequence>::extent)
      return std::unexpected(decode_error(wire::ErrorCode::Overflow));
  } else if constexpr (kIsInplaceVector<Sequence>) {
    if (count > IsInplaceVector<Sequence>::capacity)
      return std::unexpected(decode_error(wire::ErrorCode::LimitExceeded));
  }
  Sequence result{};
  if constexpr (kIsVector<Sequence>)
    result.reserve(count);
  for (std::size_t index = 0U; index < count; ++index) {
    auto decoded = decode(index);
    if (!decoded)
      return std::unexpected(std::move(decoded.error()));
    if constexpr (kIsArray<Sequence>)
      result[index] = std::move(*decoded);
    else
      result.push_back(std::move(*decoded));
  }
  return result;
}

/// Copy the byte view into owned storage, rejecting a mismatched fixed array length.
template <class Sequence>
  requires(kByteSequence<Sequence> && (kIsArray<Sequence> || kIsVector<Sequence>))
[[nodiscard]] std::expected<Sequence, wire::DecodeError> decode_owned_bytes(wire::ByteView bytes) {
  const auto convert = [](std::byte byte) {
    return from_wire_byte<SequenceElementT<Sequence>>(byte);
  };
  if constexpr (kIsArray<Sequence>) {
    if (bytes.size() != IsArray<Sequence>::extent)
      return std::unexpected(decode_error(wire::ErrorCode::Overflow));
    Sequence result{};
    std::transform(bytes.begin(), bytes.end(), result.begin(), convert);
    return result;
  } else {
    Sequence result;
    result.reserve(bytes.size());
    std::transform(bytes.begin(), bytes.end(), std::back_inserter(result), convert);
    return result;
  }
}

/// Borrow recursive scalars or consume reader scalars. The reader uses unsigned storage for
/// nonnegative integers. Reject incompatible types, unknown enum spellings and inexact
/// numeric conversions.
template <class T, class Scalar>
[[nodiscard]] std::expected<T, wire::DecodeError> convert_scalar(Scalar&& scalar) {
  constexpr bool projected = std::same_as<RemoveCvRef<Scalar>, wire::FlatValue>;
  const auto convert = []<class Leaf>(Leaf&& leaf) -> std::expected<T, wire::DecodeError> {
    /// Distinguish wire leaf types without losing the original value category when moving
    /// storage.
    using L = RemoveCvRef<Leaf>;
    constexpr bool integer = std::same_as<L, std::int64_t> || std::same_as<L, std::uint64_t>;
    if constexpr (std::same_as<T, std::monostate> || std::same_as<T, bool>) {
      if constexpr (std::same_as<L, T>)
        return leaf;
    } else if constexpr (std::same_as<T, std::byte>) {
      if constexpr (integer && (!projected || std::same_as<L, std::uint64_t>)) {
        return decode_integer_scalar<unsigned char>(leaf).transform(
            [](unsigned char value) { return std::byte{value}; });
      }
    } else if constexpr (std::integral<T>) {
      if constexpr (integer)
        return decode_integer_scalar<T>(leaf);
    } else if constexpr (std::floating_point<T>) {
      if constexpr (integer || std::same_as<L, double>)
        return decode_float_scalar<T>(leaf);
    } else if constexpr (std::is_enum_v<T>) {
      if constexpr (std::same_as<L, std::string>) {
        if (auto decoded = reflection::try_enum_from_name<T>(leaf))
          return *decoded;
        return std::unexpected(decode_error(wire::ErrorCode::UnknownKey));
      }
    } else if constexpr (std::same_as<T, std::string> || std::same_as<T, std::filesystem::path>) {
      if constexpr (std::same_as<L, std::string>)
        return T(std::forward<Leaf>(leaf));
    } else if constexpr (kByteSequence<T> && kIsOwnedSequence<T> &&
                         std::same_as<L, wire::ByteBuffer>) {
      if constexpr (projected && std::same_as<T, wire::ByteBuffer>)
        return std::forward<Leaf>(leaf);
      else
        return decode_owned_bytes<T>(leaf);
    }
    return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
  };
  if constexpr (projected)
    return std::forward<Scalar>(scalar).visit(convert);
  else
    return std::visit(convert, scalar.storage);
}

template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> from_value(const wire::Value& value) {
  /// Choose reconstruction by native shape, rejecting spans that lack destination storage.
  using U = RemoveCvRef<T>;
  static_assert(supported_type<U>(), "Attempted to decode an unsupported reflected CBOR type.");
  if constexpr (std::is_same_v<U, wire::Value>) {
    return value;
  } else if constexpr (std::is_same_v<U, wire::FlatValue>) {
    // FlatValue is decoded by the reader projection below so its storage
    // never passes through recursive wire::Value. This fallback remains a
    // hard type error for callers that bypass the projected reader.
    return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
  } else if constexpr (kIsSpan<U>) {
    // A span is a borrowed destination.  Decode it through decode_into(),
    // where the caller supplies storage with an exact required extent.
    return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
  } else if constexpr (kIsOptional<U>) {
    if (std::holds_alternative<std::monostate>(value.storage)) {
      return U{};
    }
    auto decoded = from_value<typename IsOptional<U>::value_type>(value);
    return decoded ? std::expected<U, wire::DecodeError>(std::move(*decoded))
                   : std::unexpected(decoded.error());
  } else if constexpr (kIsVariant<U>) {
    return decode_variant<U>(value);
  } else if constexpr (kIsOwnedSequence<U> && !kByteSequence<U>) {
    const auto* array = std::get_if<wire::Value::Array>(&value.storage);
    if (array == nullptr) {
      return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
    }
    return decode_sequence<U>(array->size(), [&](std::size_t index) {
      return from_value<SequenceElementT<U>>((*array)[index]);
    });
  } else if constexpr (kReflectedObject<U>) {
    return decode_object<U>(value);
  } else {
    return convert_scalar<U>(value);
  }
}

/// Select one field along an allocation path, optionally within a particular variant.
struct DecodePathSelector {
  /// Match the field name reported by the reader at this path position.
  std::string name;
  /// Restrict this step to a discriminator spelling, or leave empty to accept any
  /// alternative.
  std::string object_kind;
};

/// Constrain an allocation before the reader creates storage for a selected field.
struct DecodeAllocationLimit {
  /// Match the ordered field selectors from the root to the budget owner.
  std::vector<DecodePathSelector> path;
  /// Limit individual text and binary payloads when a byte ceiling applies.
  std::optional<std::size_t> max_bytes;
  /// Limit sequence lengths and applicable dynamic or variant map sizes.
  std::optional<std::size_t> max_items;
  /// Apply the same budget to all descendants of this dynamic field.
  bool recursive_dynamic = false;
};

/// Collect allocation rules derived from a complete reflected input type.
struct DecodeAllocationLimits {
  /// Keep overlapping ancestor budgets and alternative-specific guards for joint evaluation.
  std::vector<DecodeAllocationLimit> entries;
};
/// Collect path-specific bounds through containers, bases and alternatives, stopping on a
/// repeated active type.
template <class T, class... Active>
void append_decode_allocation_limits(DecodeAllocationLimits& limits,
                                     std::vector<DecodePathSelector>& path);

/// Guard a variant payload path by discriminator and collect the selected alternative's
/// nested limits.
template <class Alternative, class... Active>
void append_variant_allocation_limits(DecodeAllocationLimits& limits,
                                      std::vector<DecodePathSelector>& path) {
  DecodePathSelector selector;
  selector.name = wire::VariantEnvelope::payload_key;
  selector.object_kind = static_variant_name<Alternative>();
  path.push_back(std::move(selector));
  DecodeAllocationLimit discriminator_guard;
  discriminator_guard.path = path;
  if constexpr (std::is_aggregate_v<Alternative> && !std::is_same_v<Alternative, wire::Value> &&
                !kIsSequence<Alternative> && !kIsOptional<Alternative> &&
                !kIsVariant<Alternative>) {
    constexpr std::size_t member_count = declarations<Alternative>().size();
    discriminator_guard.max_items = member_count;
  }
  limits.entries.push_back(std::move(discriminator_guard));
  append_decode_allocation_limits<Alternative, Active...>(limits, path);
  path.pop_back();
}

/// Combine field policy with fixed storage bounds before descending into a member's value
/// type.
template <class Owner, class Declaration, class... Active>
void append_member_allocation_limits(const std::string_view name, DecodeAllocationLimits& limits,
                                     std::vector<DecodePathSelector>& path) {
  /// Retain the declared wrapper when traversing the nested allocation graph.
  using MemberType = typename Declaration::member_type;
  /// Inspect the underlying storage for static capacity and recursive payloads.
  using ValueType = OptionalValueT<MemberType>;
  DecodePathSelector selector;
  selector.name = name;
  path.push_back(std::move(selector));
  DecodeAllocationLimit limit;
  limit.path = path;
  constexpr auto policy = serialized_member_policy<Declaration>();
  if constexpr (policy.maximum_bytes != 0U) {
    limit.max_bytes = policy.maximum_bytes;
  }
  if constexpr (policy.maximum_items != 0U) {
    limit.max_items = policy.maximum_items;
  }
  if constexpr (kIsArray<ValueType>) {
    if constexpr (kByteSequence<ValueType>) {
      limit.max_bytes = limit.max_bytes ? std::min(*limit.max_bytes, IsArray<ValueType>::extent)
                                        : IsArray<ValueType>::extent;
    } else {
      limit.max_items = limit.max_items ? std::min(*limit.max_items, IsArray<ValueType>::extent)
                                        : IsArray<ValueType>::extent;
    }
  } else if constexpr (kIsInplaceVector<ValueType>) {
    limit.max_items = limit.max_items
                          ? std::min(*limit.max_items, IsInplaceVector<ValueType>::capacity)
                          : IsInplaceVector<ValueType>::capacity;
  }
  if constexpr (std::is_same_v<ValueType, wire::Value> ||
                std::is_same_v<ValueType, wire::FlatValue>) {
    limit.recursive_dynamic = true;
  }
  if (limit.max_bytes || limit.max_items) {
    limits.entries.push_back(std::move(limit));
  }
  append_decode_allocation_limits<MemberType, Active...>(limits, path);
  path.pop_back();
}

template <class T, class... Active>
void append_decode_allocation_limits(DecodeAllocationLimits& limits,
                                     std::vector<DecodePathSelector>& path) {
  /// Use normalized type identity to stop recursion along the current path.
  using U = RemoveCvRef<T>;
  if constexpr (!(std::is_same_v<U, Active> || ...)) {
    if constexpr (kIsOptional<U> || kIsSequence<U>) {
      append_decode_allocation_limits<NestedValueT<U>, Active..., U>(limits, path);
    } else if constexpr (kIsVariant<U>) {
      []<class... Alternatives>(std::type_identity<std::variant<Alternatives...>>,
                                DecodeAllocationLimits& target,
                                std::vector<DecodePathSelector>& selectors) {
        (append_variant_allocation_limits<Alternatives, Active..., U>(target, selectors), ...);
      }(std::type_identity<U>{}, limits, path);
    } else if constexpr (kReflectedObject<U>) {
      visit_bases<U>(
          [&]<class Base>() { append_decode_allocation_limits<Base, Active..., U>(limits, path); });
      visit_members<U>([&]<class Declaration>(const auto& fact) {
        append_member_allocation_limits<U, Declaration, Active..., U>(fact.member_name, limits,
                                                                      path);
      });
    }
  }
}

/// Build and retain one immutable allocation table per root type on first use.
template <class T>
[[nodiscard]] const DecodeAllocationLimits& decode_allocation_limits() {
  static const DecodeAllocationLimits limits = [] {
    DecodeAllocationLimits result;
    std::vector<DecodePathSelector> path;
    append_decode_allocation_limits<T>(result, path);
    return result;
  }();
  return limits;
}

/// Combine the root type's cached limits with the caller's policy during a decode.
struct DecodePolicyContext {
  /// Borrow the root type's allocation table for field-specific checks.
  const DecodeAllocationLimits* reflected = nullptr;
  /// Consult the original allocation callback before applying reflected limits.
  wire::AllocationPolicy upstream{};
};

/// Match names exactly or as a prefix for recursive dynamic budgets.
[[nodiscard]] bool allocation_path_names_match(const DecodeAllocationLimit& limit,
                                               const wire::AllocationRequest& request) noexcept;
/// Check the discriminator restrictions after the request's path names have matched.
[[nodiscard]] bool allocation_discriminators_match(const DecodeAllocationLimit& limit,
                                                   const wire::AllocationRequest& request) noexcept;
/// Enforce the applicable ceiling without treating a sequence length as its elements' field
/// count.
[[nodiscard]] bool allocation_limit_accepts(const DecodeAllocationLimit& limit,
                                            const wire::AllocationRequest& request) noexcept;
/// Require upstream approval, every applicable limit and a matching alternative on
/// discriminator-dependent paths.
[[nodiscard]] bool allocation_allowed(const void* raw_context,
                                      const wire::AllocationRequest& request) noexcept;

/// Find reachable flat fields that require direct typed projection. The wire reader validates
/// each scalar before conversion to its declared type.
template <class T, class... Active>
[[nodiscard]] consteval bool contains_flat_value() {
  /// Stop at dynamic value leaves and at recursive edges already visited on this path.
  using U = RemoveCvRef<T>;
  if constexpr (std::is_same_v<U, wire::FlatValue>) {
    return true;
  } else if constexpr (std::is_same_v<U, wire::Value> || (std::is_same_v<U, Active> || ...)) {
    return false;
  } else if constexpr (kIsOptional<U> || kIsSequence<U>) {
    return contains_flat_value<NestedValueT<U>, Active..., U>();
  } else if constexpr (kIsVariant<U>) {
    return []<class... Alternatives>(std::type_identity<std::variant<Alternatives...>>) consteval {
      return (contains_flat_value<Alternatives, Active..., U>() || ...);
    }(std::type_identity<U>{});
  } else if constexpr (kReflectedObject<U>) {
    bool contains = false;
    visit_bases<U>(
        [&]<class Base>() { contains = contains || contains_flat_value<Base, Active..., U>(); });
    visit_members<U>([&]<class Declaration>(const auto&) {
      /// Inspect a member's declared payload for nested flat storage.
      using Member = typename Declaration::member_type;
      contains = contains || contains_flat_value<Member, Active..., U>();
    });
    return contains;
  }
  return false;
}
/// Select the streaming reader for a root containing a flat field anywhere in its graph.
template <class T>
inline constexpr bool kContainsFlatValue = contains_flat_value<T>();
/// Read one typed item at the current depth, leaving end-of-input checks to the root caller.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode_projected(wire::Reader& reader,
                                                                   std::size_t depth);

/// Read and validate a field before assignment. Return false without consuming its value if
/// the key is unknown.
template <class T>
  requires(!mmltk::frameworks::reflection::kOpaqueRelationStorage<T>)
[[nodiscard]] std::expected<bool, wire::DecodeError> decode_projected_member(
    T& destination, wire::Reader& reader, const std::size_t depth, const std::string_view name) {
  bool matched = false;
  std::optional<wire::DecodeError> failure;
  reflection::visit_record_fields<T>([&]<class Declaration>(const auto& fact) {
    if constexpr (requires { Declaration::pointer; }) {
      constexpr auto member = Declaration::pointer;
      if (!matched && !failure && name == fact.member_name) {
        /// Construct the decoded value independently of the destination member's reference.
        using Member = RemoveCvRef<decltype(destination.*member)>;
        auto scope = reader.enter_path(name);
        auto decoded = decode_projected<Member>(reader, depth + 1U);
        if (!decoded) {
          failure = reader.contextualize(decoded.error());
        } else if (!member_constraints_accept<Declaration>(*decoded)) {
          failure = reader.contextualize(decode_error(wire::ErrorCode::LimitExceeded));
        } else {
          destination.*member = std::move(*decoded);
          matched = true;
        }
      }
    }
  });
  return failure ? std::unexpected(std::move(*failure))
                 : std::expected<bool, wire::DecodeError>(matched);
}

/// Attach the reader's current path and the failing key to a decode error.
[[nodiscard]] inline wire::DecodeError contextual_key_error(wire::Reader& reader,
                                                            const wire::ErrorCode code,
                                                            const std::string_view key) {
  auto error = reader.contextualize(decode_error(code));
  if (!error.path.empty())
    error.path.push_back('.');
  error.path.append(key);
  return error;
}

/// Read a text key and reject a repeated name before consuming its payload.
template <class Seen>
[[nodiscard]] std::expected<std::string, wire::DecodeError> read_unique_object_key(
    wire::Reader& reader, const std::size_t depth, const Seen& seen) {
  auto key = reader.read_object_key(depth + 1U);
  if (!key)
    return std::unexpected(key.error());
  if (std::ranges::find(seen, *key) != seen.end())
    return std::unexpected(contextual_key_error(reader, wire::ErrorCode::DuplicateKey, *key));
  return key;
}

template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> OpaqueCborFacade::DecodeProjectedObject(
    wire::Reader& reader, const std::size_t depth) {
  static_assert(mmltk::frameworks::reflection::kOpaqueRelationStorage<T>);
  auto member_count = reader.begin_object_item(depth);
  if (!member_count)
    return std::unexpected(member_count.error());
  T result{};
  std::inplace_vector<std::string, 1U> seen;
  for (std::size_t index = 0U; index < *member_count; ++index) {
    auto key = read_unique_object_key(reader, depth, seen);
    if (!key)
      return std::unexpected(key.error());
    std::expected<bool, wire::DecodeError> decoded = false;
    mmltk::frameworks::reflection::detail::OpaqueRelationStorageAccess::VisitMember(
        result, [&]<std::meta::info Member>(auto& member_value) {
          const auto member_name = std::define_static_string(std::meta::identifier_of(Member));
          if (!decoded || *decoded || *key != member_name)
            return;
          /// Decode a temporary of the private field's type before checking its policy.
          using MemberType = RemoveCvRef<decltype(member_value)>;
          auto scope = reader.enter_path(*key);
          auto member = decode_projected<MemberType>(reader, depth + 1U);
          if (!member) {
            decoded = std::unexpected(reader.contextualize(member.error()));
          } else if (!mmltk::frameworks::reflection::field_value_satisfies(
                         *member, mmltk::frameworks::reflection::policy_of<Member>())) {
            decoded =
                std::unexpected(reader.contextualize(decode_error(wire::ErrorCode::LimitExceeded)));
          } else {
            member_value = std::move(*member);
            decoded = true;
          }
        });
    if (!decoded)
      return std::unexpected(decoded.error());
    if (!*decoded)
      return std::unexpected(contextual_key_error(reader, wire::ErrorCode::UnknownKey, *key));
    seen.push_back(std::move(*key));
  }
  if (seen.empty()) {
    std::string_view missing_name;
    mmltk::frameworks::reflection::detail::OpaqueRelationStorageAccess::VisitMember(
        result, [&]<std::meta::info Member>(auto&) {
          missing_name = std::define_static_string(std::meta::identifier_of(Member));
        });
    return std::unexpected(contextual_key_error(reader, wire::ErrorCode::UnknownKey, missing_name));
  }
  return result;
}

/// Read one named record, rejecting duplicate, unknown and missing required fields.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode_projected_object(wire::Reader& reader,
                                                                          const std::size_t depth) {
  audit_object<T>();
  if constexpr (mmltk::frameworks::reflection::kOpaqueRelationStorage<T>) {
    return OpaqueCborFacade::DecodeProjectedObject<T>(reader, depth);
  } else {
    auto member_count = reader.begin_object_item(depth);
    if (!member_count)
      return std::unexpected(member_count.error());
    T result{};
    std::inplace_vector<std::string, record_field_count<T>()> seen;
    for (std::size_t index = 0U; index < *member_count; ++index) {
      auto key = read_unique_object_key(reader, depth, seen);
      if (!key)
        return std::unexpected(key.error());
      auto decoded = decode_projected_member(result, reader, depth, *key);
      if (!decoded) {
        auto error = decoded.error();
        if (error.path.empty())
          prepend_path(error, *key);
        return std::unexpected(std::move(error));
      }
      // CLEANUP-IGNORE: Ordinary and opaque records already share contextual key errors but retain distinct required-member policies.
      if (!*decoded)
        return std::unexpected(contextual_key_error(reader, wire::ErrorCode::UnknownKey, *key));
      seen.push_back(std::move(*key));
    }
    std::optional<wire::DecodeError> missing;
    reflection::visit_record_fields<T>([&]<class Declaration>(const auto& fact) {
      if constexpr (!kIsOptional<typename Declaration::member_type>) {
        if (!missing && std::ranges::find(seen, fact.member_name) == seen.end())
          missing = contextual_key_error(reader, wire::ErrorCode::UnknownKey, fact.member_name);
      }
    });
    if (missing)
      return std::unexpected(std::move(*missing));
    return result;
  }
}

/// Require the next key to match the expected envelope position and report that position on
/// mismatch.
[[nodiscard]] inline std::expected<void, wire::DecodeError> require_variant_key(
    wire::Reader& reader, const std::size_t depth, const std::string_view expected) {
  auto key = reader.read_object_key(depth);
  if (!key)
    return std::unexpected(key.error());
  if (*key == expected)
    return {};
  return std::unexpected(contextual_key_error(reader, wire::ErrorCode::TypeMismatch, expected));
}

/// Read the discriminator before selecting a typed payload decoder. Preserve payload errors
/// separately from unknown discriminator errors.
template <class Variant>
[[nodiscard]] std::expected<Variant, wire::DecodeError> decode_projected_variant(
    wire::Reader& reader, const std::size_t depth) {
  auto member_count = reader.begin_object_item(depth);
  if (!member_count) {
    return std::unexpected(member_count.error());
  }
  if (*member_count != wire::VariantEnvelope::field_count) {
    return std::unexpected(decode_error(wire::ErrorCode::TypeMismatch));
  }
  auto kind_key = require_variant_key(reader, depth + 1U, wire::VariantEnvelope::kind_key);
  if (!kind_key)
    return std::unexpected(kind_key.error());
  std::string kind;
  {
    auto scope = reader.enter_path(wire::VariantEnvelope::kind_key);
    auto decoded = reader.read_scalar_item(depth + 1U);
    if (!decoded)
      return std::unexpected(decoded.error());
    auto converted = convert_scalar<std::string>(std::move(*decoded));
    if (!converted) {
      return std::unexpected(reader.contextualize(converted.error()));
    }
    kind = std::move(*converted);
  }
  auto payload_key = require_variant_key(reader, depth + 1U, wire::VariantEnvelope::payload_key);
  if (!payload_key)
    return std::unexpected(payload_key.error());
  {
    auto scope = reader.enter_path(wire::VariantEnvelope::payload_key);
    auto match = decode_variant_payload<Variant>(kind, [&]<class Alternative>() {
      return decode_projected<Alternative>(reader, depth + 1U);
    });
    if (match) {
      if (!match->has_value())
        return std::unexpected(reader.contextualize(std::move(match->error())));
      return std::move(*match);
    }
  }
  return std::unexpected(
      contextual_key_error(reader, wire::ErrorCode::UnknownKey, wire::VariantEnvelope::kind_key));
}

/// Consume a validated wire scalar and move its storage into the requested native type when
/// possible.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode_projected_scalar(wire::Reader& reader,
                                                                          const std::size_t depth) {
  auto decoded = reader.read_scalar_item(depth);
  return decoded ? convert_scalar<T>(std::move(*decoded)) : std::unexpected(decoded.error());
}

template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode_projected(wire::Reader& reader,
                                                                   const std::size_t depth) {
  /// Choose between direct wire reads, container traversal and typed scalar conversion.
  using U = RemoveCvRef<T>;
  if constexpr (std::is_same_v<U, wire::Value>) {
    return reader.read_value_item(depth);
  } else if constexpr (std::is_same_v<U, wire::FlatValue>) {
    return reader.read_flat_item(depth);
  } else if constexpr (kIsOptional<U>) {
    /// Decode a present optional's payload at the same nesting depth as its wrapper.
    using Element = typename IsOptional<U>::value_type;
    auto absent = reader.next_is_null();
    if (!absent) {
      return std::unexpected(absent.error());
    }
    if (*absent) {
      auto ignored = reader.read_scalar_item(depth);
      if (!ignored) {
        return std::unexpected(ignored.error());
      }
      return U{};
    }
    auto decoded = decode_projected<Element>(reader, depth);
    return decoded ? std::expected<U, wire::DecodeError>(U(std::move(*decoded)))
                   : std::unexpected(decoded.error());
  } else if constexpr (kByteSequence<U>) {
    return decode_projected_scalar<U>(reader, depth);
  } else if constexpr (kIsOwnedSequence<U>) {
    const auto count = reader.begin_array_item(depth);
    if (!count)
      return std::unexpected(count.error());
    return decode_sequence<U>(*count, [&](std::size_t) {
      return decode_projected<SequenceElementT<U>>(reader, depth + 1U);
    });
  } else if constexpr (kIsVariant<U>) {
    return decode_projected_variant<U>(reader, depth);
  } else if constexpr (kReflectedObject<U>) {
    return decode_projected_object<U>(reader, depth);
  } else {
    return decode_projected_scalar<U>(reader, depth);
  }
}
}  // namespace detail

/// Write CBOR into caller-owned storage without growing the buffer. A failed write can leave
/// an incomplete prefix.
class FixedCborEncoder final {
public:
  /// Borrow the writable span and begin at offset zero.
  explicit FixedCborEncoder(std::span<std::byte> destination) noexcept;
  /// Write an unsigned argument with its shortest CBOR header.
  [[nodiscard]] bool unsigned_integer(std::uint64_t value) noexcept;
  /// Encode negative values using the CBOR complement convention, including the signed
  /// minimum.
  [[nodiscard]] bool signed_integer(std::int64_t value) noexcept;
  /// Write the shortest exact supported float encoding or reject a nonfinite value.
  [[nodiscard]] bool floating(double value) noexcept;
  /// Append a single CBOR simple value for true or false.
  [[nodiscard]] bool boolean(bool value) noexcept;
  /// Append the null marker used for an absent positional value.
  [[nodiscard]] bool null() noexcept;
  /// Write a byte count and the supplied text verbatim. The caller supplies valid UTF-8.
  [[nodiscard]] bool text(std::string_view value) noexcept;

  /// Emit a definite-length binary string by converting each element to a wire byte.
  template <class Range>
  [[nodiscard]] bool bytes(const Range& value) noexcept {
    if (!head(2U, value.size()))
      return false;
    for (const auto byte : value)
      if (!put(detail::to_wire_byte(byte)))
        return false;
    return true;
  }

  /// Write an array header. The caller must append exactly the declared number of items.
  [[nodiscard]] bool array(std::size_t size) noexcept;
  /// Start a definite-length map whose size counts key-value pairs.
  [[nodiscard]] bool object(std::size_t size) noexcept;
  /// Report bytes written so far, including any prefix left by an unsuccessful write.
  [[nodiscard]] std::size_t size() const noexcept;
  /// After failure, distinguish exhausted output capacity from a rejected value.
  [[nodiscard]] wire::ErrorCode error() const noexcept;

private:
  /// Store one byte and advance the cursor only if space remains.
  [[nodiscard]] bool put(std::byte value) noexcept;
  /// Copy the complete span or flag a capacity failure before copying any of its bytes.
  [[nodiscard]] bool append(std::span<const std::byte> value) noexcept;
  /// Combine a major type with the shortest width capable of holding its argument.
  [[nodiscard]] bool head(std::uint8_t major, std::uint64_t value) noexcept;
  /// Append the requested low bytes in network order after checking the remaining space.
  [[nodiscard]] bool big_endian(std::uint64_t value, std::size_t bytes) noexcept;
  /// Borrow the entire output range for the writer's lifetime.
  std::span<std::byte> destination_{};
  /// Track the first unwritten byte in the destination.
  std::size_t position_ = 0U;
  /// Remember any capacity failure for subsequent error reporting.
  bool capacity_exceeded_ = false;
};

namespace detail {
/// Append a named encoding directly to fixed storage. Paths use their native spelling and
/// enums use the last matching declaration.
template <class T>
[[nodiscard]] bool encode_fixed_projection(FixedCborEncoder& writer, const T& value);

/// Validate each present member before writing its name and payload to the fixed writer.
template <class T>
  requires(!mmltk::frameworks::reflection::kOpaqueRelationStorage<T>)
[[nodiscard]] bool encode_fixed_object_fields(FixedCborEncoder& writer, const T& value) {
  bool valid = true;
  visit_object_fields<ObjectLayout::Named>(
      value, [&]<class Declaration>(const auto& fact, const auto& member) {
        valid = valid && member_constraints_accept<Declaration>(member) &&
                writer.text(fact.member_name) && encode_fixed_projection(writer, member);
      });
  return valid;
}

template <class T>
[[nodiscard]] bool OpaqueCborFacade::EncodeFixedObject(FixedCborEncoder& writer, const T& value) {
  static_assert(mmltk::frameworks::reflection::kOpaqueRelationStorage<T>);
  bool valid = writer.object(declarations<T>().size());
  mmltk::frameworks::reflection::detail::OpaqueRelationStorageAccess::VisitMember(
      value, [&]<std::meta::info Member>(const auto& member_value) {
        if (!valid)
          return;
        const auto name = std::define_static_string(std::meta::identifier_of(Member));
        valid = mmltk::frameworks::reflection::field_value_satisfies(
                    member_value, mmltk::frameworks::reflection::policy_of<Member>()) &&
                writer.text(name) && encode_fixed_projection(writer, member_value);
      });
  return valid;
}

template <class T>
[[nodiscard]] bool encode_fixed_projection(FixedCborEncoder& writer, const T& value) {
  /// Select a direct write operation for the underlying field type.
  using U = RemoveCvRef<T>;
  static_assert(supported_type<U>(), "Attempted to encode an unsupported reflected CBOR type.");
  if constexpr (std::is_same_v<U, wire::Value>) {
    return std::visit(
        [&writer](const auto& item) {
          /// Distinguish recursive map and array storage from ordinary leaf items.
          using Item = RemoveCvRef<decltype(item)>;
          if constexpr (std::is_same_v<Item, wire::Value::Array>) {
            if (!writer.array(item.size()))
              return false;
            for (const auto& child : item)
              if (!encode_fixed_projection(writer, child))
                return false;
            return true;
          } else if constexpr (std::is_same_v<Item, wire::Value::Object>) {
            if (!writer.object(item.size()))
              return false;
            for (const auto& [key, child] : item)
              if (!writer.text(key) || !encode_fixed_projection(writer, child))
                return false;
            return true;
          } else {
            return encode_fixed_projection(writer, item);
          }
        },
        value.storage);
  } else if constexpr (std::is_same_v<U, wire::FlatValue>) {
    return value.visit([&writer](const auto& leaf) {
      /// Detect a flat array that needs a container header before its scalar elements.
      using Leaf = RemoveCvRef<decltype(leaf)>;
      if constexpr (kFlatScalar<Leaf>) {
        return encode_fixed_projection(writer, leaf);
      } else {
        if (!writer.array(leaf.size()))
          return false;
        for (const auto& scalar : leaf)
          if (!std::visit(
                  [&writer](const auto& item) { return encode_fixed_projection(writer, item); },
                  scalar))
            return false;
        return true;
      }
    });
  } else if constexpr (std::is_same_v<U, std::monostate>) {
    return writer.null();
  } else if constexpr (std::is_same_v<U, bool>) {
    return writer.boolean(value);
  } else if constexpr (std::is_same_v<U, std::byte>) {
    return writer.unsigned_integer(std::to_integer<unsigned char>(value));
  } else if constexpr (std::is_integral_v<U> && std::is_signed_v<U>) {
    return writer.signed_integer(static_cast<std::int64_t>(value));
  } else if constexpr (std::is_integral_v<U>) {
    return writer.unsigned_integer(static_cast<std::uint64_t>(value));
  } else if constexpr (std::is_floating_point_v<U>) {
    const double encoded = static_cast<double>(value);
    return std::isfinite(value) && static_cast<U>(encoded) == value && writer.floating(encoded);
  } else if constexpr (std::is_same_v<U, std::string>) {
    return writer.text(value);
  } else if constexpr (std::is_same_v<U, std::filesystem::path>) {
    return writer.text(value.native());
  } else if constexpr (std::is_enum_v<U>) {
    std::string_view name;
    for (const auto& enumerator : enumerators<U>())
      if (value == enumerator.value)
        name = enumerator.name;
    return !name.empty() && writer.text(name);
  } else if constexpr (kByteSequence<U>) {
    return writer.bytes(value);
  } else if constexpr (kIsOptional<U>) {
    return value ? encode_fixed_projection(writer, *value) : writer.null();
  } else if constexpr (kIsVariant<U>) {
    static_assert(kUniqueVariantAlternatives<U>,
                  "Reflected CBOR variant alternatives require unique type identifiers.");
    return std::visit(
        [&writer](const auto& alternative) {
          return writer.object(wire::VariantEnvelope::field_count) &&
                 writer.text(wire::VariantEnvelope::kind_key) &&
                 writer.text(static_variant_name<RemoveCvRef<decltype(alternative)>>()) &&
                 writer.text(wire::VariantEnvelope::payload_key) &&
                 encode_fixed_projection(writer, alternative);
        },
        value);
  } else if constexpr (kIsSequence<U>) {
    if (!writer.array(value.size()))
      return false;
    for (const auto& element : value)
      if (!encode_fixed_projection(writer, element))
        return false;
    return true;
  } else {
    audit_object<U>();
    if constexpr (mmltk::frameworks::reflection::kOpaqueRelationStorage<U>) {
      return OpaqueCborFacade::EncodeFixedObject(writer, value);
    } else {
      return writer.object(reflected_object_present_count(value)) &&
             encode_fixed_object_fields(writer, value);
    }
  }
}
}  // namespace detail

/// Start recursive fixed-buffer projection at the writer's current position.
template <class T>
[[nodiscard]] bool encode_fixed(FixedCborEncoder& writer, const T& value) {
  return detail::encode_fixed_projection(writer, value);
}

/// Materialize the named value and let the wire encoder measure it before replacing the
/// buffer.
template <class T>
[[nodiscard]] std::expected<void, wire::EncodeError> encode(const T& value,
                                                            wire::ByteBuffer& destination,
                                                            const wire::Limits limits) {
  auto encoded = detail::to_value(value);
  if (!encoded) {
    return std::unexpected(encoded.error());
  }
  return wire::encode(*encoded, destination, limits);
}

/// Reject spans exceeding the message byte limit, then report fixed-writer failure or the
/// used length.
template <class T>
[[nodiscard]] std::expected<std::size_t, wire::EncodeError> encode(
    const T& value, const std::span<std::byte> destination, const wire::Limits limits) {
  if (destination.size() > limits.max_bytes)
    return std::unexpected(detail::encode_error(wire::ErrorCode::LimitExceeded));
  FixedCborEncoder writer(destination);
  if (!encode_fixed(writer, value))
    return std::unexpected(detail::encode_error(writer.error()));
  return writer.size();
}

/// Count a projection without building a tree, prioritizing projection errors over deferred
/// wire failures.
template <detail::ObjectLayout Layout = detail::ObjectLayout::Named, class T>
[[nodiscard]] std::expected<std::size_t, wire::EncodeError> measure(const T& value,
                                                                    const wire::Limits limits) {
  detail::Projection counter(limits);
  auto projected = detail::project_value<Layout, false>(value, &counter, 0U);
  if (!projected)
    return std::unexpected(std::move(projected.error()));
  return counter.finish();
}

/// Combine reflected and upstream allocation policy for both typed streaming and value-tree
/// decoding.
template <class T>
[[nodiscard]] std::expected<T, wire::DecodeError> decode(const wire::ByteSegments bytes,
                                                         const wire::Limits limits) {
  const detail::DecodePolicyContext context{
    .reflected = &detail::decode_allocation_limits<T>(),
    .upstream = limits.allocation_policy,
  };
  wire::Limits bounded_limits = limits;
  bounded_limits.allocation_policy = {.context = &context, .allows = detail::allocation_allowed};
  if constexpr (detail::kContainsFlatValue<T>) {
    wire::Reader reader(bytes, bounded_limits);
    auto projected = detail::decode_projected<T>(reader, 0U);
    if (!projected) {
      return std::unexpected(projected.error());
    }
    auto completed = reader.finish();
    return completed ? std::expected<T, wire::DecodeError>(std::move(*projected))
                     : std::unexpected(completed.error());
  }
  auto decoded = wire::decode(bytes, bounded_limits);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }
  return detail::from_value<T>(*decoded);
}

/// Convert a previously parsed item using the destination's storage requirements.
template <class T>
[[nodiscard]] std::expected<void, wire::DecodeError> decode_into(T& destination,
                                                                 const wire::Value& value) {
  return detail::from_value_into(destination, value);
}

/// Select the default named layout for an owned intermediate value.
template <class T>
[[nodiscard]] std::expected<wire::Value, wire::EncodeError> reflected_value(const T& value) {
  return detail::to_value(value);
}
/// Expose the byte-string decision used by projected and fixed encoders.
template <class T>
inline constexpr bool reflected_byte_sequence = detail::kByteSequence<T>;

/// Compute the full named-record budget including recursively bounded dynamic fields.
template <class T>
[[nodiscard]] consteval std::size_t reflected_maximum_cbor_bytes() {
  return detail::maximum_cbor_bytes<T>();
}

/// Copy the canonical reflected type spelling into an owned schema string.
template <class T>
[[nodiscard]] std::string reflected_schema_type_name() {
  return std::string(mmltk::frameworks::reflection::type_name<T>());
}

/// Use the shared CBOR reader and writer for schema-agreed interactions with positional
/// records and numeric discriminators.
namespace compact_detail {
/// Classify a type by the compact representation shared by sizing, encoding and decoding.
enum class Shape {
  /// Reject a type whose structure has no bounded compact representation.
  Unsupported,
  /// Use the ordinary CBOR encoding of a boolean, integer or floating value.
  Scalar,
  /// Represent absence with null and presence with the contained item.
  Optional,
  /// Use a definite-length array bounded by fixed or inline storage.
  Sequence,
  /// Use the underlying integer of a declared enumerator.
  Enum,
  /// Pair the zero-based alternative index with its payload in a two-element array.
  Variant,
  /// Group flattened members in declaration order without field names.
  Object
};
/// Require supported shapes for every reachable base, member, element and variant
/// alternative.
template <class T>
inline constexpr Shape shape = [] consteval {
  /// Classify a value independently of references and top-level qualifiers.
  using U = std::remove_cvref_t<T>;
  if constexpr (mmltk::frameworks::reflection::kReflectedIntegerScalar<U>) {
    return Shape::Scalar;
  } else if constexpr (std::same_as<U, float> || std::same_as<U, double>) {
    return Shape::Scalar;
  } else if constexpr (detail::kByteSequence<U> || std::same_as<U, std::monostate> ||
                       mmltk::frameworks::reflection::kOpaqueRelationStorage<U>) {
    return Shape::Unsupported;
  } else if constexpr (std::is_enum_v<U>) {
    return detail::enumerators<U>().empty() || shape<std::underlying_type_t<U>> != Shape::Scalar
               ? Shape::Unsupported
               : Shape::Enum;
  } else if constexpr (detail::kIsOptional<U>) {
    return shape<typename detail::IsOptional<U>::value_type> == Shape::Unsupported
               ? Shape::Unsupported
               : Shape::Optional;
  } else if constexpr (detail::kIsArray<U> || detail::kIsInplaceVector<U>) {
    return shape<detail::SequenceElementT<U>> == Shape::Unsupported ? Shape::Unsupported
                                                                    : Shape::Sequence;
  } else if constexpr (detail::kIsVariant<U>) {
    return []<class... A>(std::type_identity<std::variant<A...>>) {
      return ((shape<A> != Shape::Unsupported) && ...) ? Shape::Variant : Shape::Unsupported;
    }(std::type_identity<U>{});
  } else if constexpr (detail::kReflectedObject<U>) {
    bool supported = true;
    detail::visit_bases<U>(
        [&]<class Base>() { supported = supported && shape<Base> == Shape::Object; });
    detail::visit_members<U>([&]<class Declaration>(const auto&) {
      supported = supported && shape<typename Declaration::member_type> != Shape::Unsupported;
    });
    return supported ? Shape::Object : Shape::Unsupported;
  }
  return Shape::Unsupported;
}();

/// Derive a conservative compact buffer bound from capacities, numeric tags and the largest
/// payload.
template <class T>
[[nodiscard]] consteval std::size_t maximum_bytes() {
  static_assert(shape<T> != Shape::Unsupported, "unsupported compact wire projection");
  if constexpr (shape<T> == Shape::Optional) {
    return detail::cbor_maximum(1U, maximum_bytes<typename detail::IsOptional<T>::value_type>());
  } else if constexpr (shape<T> == Shape::Sequence) {
    constexpr std::size_t count = [] consteval {
      if constexpr (detail::kIsArray<T>)
        return detail::IsArray<T>::extent;
      else
        return detail::IsInplaceVector<T>::capacity;
    }();
    return detail::cbor_size_add(
        wire::head_size(count),
        detail::cbor_size_multiply(count, maximum_bytes<detail::SequenceElementT<T>>()));
  } else if constexpr (shape<T> == Shape::Enum) {
    std::size_t result = 0U;
    for (const auto enumerator : detail::enumerators<T>()) {
      std::uint64_t argument = 0U;
      if constexpr (std::is_signed_v<std::underlying_type_t<T>>) {
        const auto value = static_cast<std::int64_t>(enumerator.value);
        argument = value < 0 ? static_cast<std::uint64_t>(-(value + 1))
                             : static_cast<std::uint64_t>(value);
      } else {
        argument = static_cast<std::uint64_t>(enumerator.value);
      }
      result = detail::cbor_maximum(result, wire::head_size(argument));
    }
    return result;
  } else if constexpr (shape<T> == Shape::Variant) {
    return []<class... A>(std::type_identity<std::variant<A...>>) consteval {
      std::size_t largest = 0U;
      ((largest = detail::cbor_maximum(largest, maximum_bytes<A>())), ...);
      return detail::cbor_size_add(1U + wire::head_size(sizeof...(A) - 1U), largest);
    }(std::type_identity<T>{});
  } else if constexpr (shape<T> == Shape::Object) {
    detail::audit_object<T>();
    return detail::cbor_size_add(
        wire::head_size(record_field_count<T>()),
        detail::reflected_object_member_sum<T>([]<class, class Declaration>(const auto&) {
          return maximum_bytes<typename Declaration::member_type>();
        }));
  } else {
    return detail::maximum_cbor_bytes<T>();
  }
}

/// Write the compact representation, validating member policy and rejecting invalid enums or
/// valueless variants.
template <class T>
[[nodiscard]] bool encode(FixedCborEncoder& writer, const T& value) {
  /// Reuse the named codec's record audit and field constraints during compact output.
  namespace d = detail;
  static_assert(shape<T> != Shape::Unsupported, "unsupported compact wire projection");
  if constexpr (shape<T> == Shape::Optional) {
    return value ? encode(writer, *value) : writer.null();
  } else if constexpr (shape<T> == Shape::Sequence) {
    if (!writer.array(value.size()))
      return false;
    for (const auto& item : value)
      if (!encode(writer, item))
        return false;
    return true;
  } else if constexpr (shape<T> == Shape::Enum) {
    return mmltk::frameworks::reflection::enum_contains(value) &&
           encode(writer, static_cast<std::underlying_type_t<T>>(value));
  } else if constexpr (shape<T> == Shape::Variant) {
    return !value.valueless_by_exception() && writer.array(2U) &&
           writer.unsigned_integer(value.index()) &&
           std::visit([&](const auto& alternative) { return encode(writer, alternative); }, value);
  } else if constexpr (shape<T> == Shape::Object) {
    d::audit_object<T>();
    bool valid = writer.array(record_field_count<T>());
    auto field = [&]<class Declaration>(const auto&, const auto& member) {
      valid = valid && d::member_constraints_accept<Declaration>(member) && encode(writer, member);
    };
    d::visit_object_fields<d::ObjectLayout::Positional>(value, field);
    return valid;
  } else {
    return encode_fixed(writer, value);
  }
}

/// Read one compact item in place, checking lengths, numeric discriminators and field
/// policies. Failure may leave earlier assignments intact.
template <class T>
[[nodiscard]] bool decode(wire::Reader& reader, T& value, const std::size_t depth) {
  /// Use the shared projected scalar reader and reflected validation for positional input.
  namespace d = detail;
  static_assert(shape<T> != Shape::Unsupported, "unsupported compact wire projection");
  if constexpr (shape<T> == Shape::Optional) {
    auto absent = reader.next_is_null();
    if (!absent)
      return false;
    if (*absent) {
      value.reset();
      return reader.read_scalar_item(depth).has_value();
    }
    value.emplace();
    return decode(reader, *value, depth);
  } else if constexpr (shape<T> == Shape::Sequence) {
    auto count = reader.begin_array_item(depth);
    if (!count)
      return false;
    if constexpr (d::kIsArray<T>) {
      if (*count != value.size())
        return false;
    } else {
      if (*count > value.capacity())
        return false;
      value.resize(*count);
    }
    for (auto& item : value)
      if (!decode(reader, item, depth + 1U))
        return false;
    return true;
  } else if constexpr (shape<T> == Shape::Enum) {
    std::underlying_type_t<T> raw{};
    if (!decode(reader, raw, depth))
      return false;
    value = static_cast<T>(raw);
    return mmltk::frameworks::reflection::enum_contains(value);
  } else if constexpr (shape<T> == Shape::Variant) {
    auto count = reader.begin_array_item(depth);
    std::uint64_t index = 0U;
    if (!count || *count != 2U || !decode(reader, index, depth + 1U) ||
        index >= std::variant_size_v<T>)
      return false;
    return [&]<std::size_t... I>(std::index_sequence<I...>) {
      bool valid = false;
      ((index == I ? (value.template emplace<I>(),
                      valid = decode(reader, std::get<I>(value), depth + 1U), void())
                   : void()),
       ...);
      return valid;
    }(std::make_index_sequence<std::variant_size_v<T>>{});
  } else if constexpr (shape<T> == Shape::Object) {
    d::audit_object<T>();
    auto count = reader.begin_array_item(depth);
    if (!count || *count != record_field_count<T>())
      return false;
    bool valid = true;
    auto field = [&]<class Declaration>(const auto&, auto& member) {
      valid = valid && decode(reader, member, depth + 1U) &&
              d::member_constraints_accept<Declaration>(member);
    };
    d::visit_object_fields<d::ObjectLayout::Positional>(value, field);
    return valid;
  } else {
    auto scalar = d::decode_projected<T>(reader, depth);
    if (!scalar)
      return false;
    value = std::move(*scalar);
    return true;
  }
}
}  // namespace compact_detail
}  // namespace mmltk::frameworks::serialization::implementation
