#pragma once
#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <inplace_vector>
#include <limits>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include "common/types/container_shape.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include "field_policy.h"
#include "reflection_metadata.h"

namespace mmltk::frameworks::serialization::implementation::detail {
struct OpaqueCborFacade;
}

namespace mmltk::frameworks::reflection {
/// Use the same policy lookup for mutable values, const values and references.
template <class T>
using RemoveCvRef = std::remove_cvref_t<T>;
/// Admit bool, fixed-width integers and plain char when it has int8_t's signed range.
template <class T>
inline constexpr bool kReflectedIntegerScalar =
    std::same_as<RemoveCvRef<T>, bool> || std::same_as<RemoveCvRef<T>, std::uint8_t> ||
    std::same_as<RemoveCvRef<T>, std::uint16_t> || std::same_as<RemoveCvRef<T>, std::uint32_t> ||
    std::same_as<RemoveCvRef<T>, std::uint64_t> || std::same_as<RemoveCvRef<T>, std::int8_t> ||
    std::same_as<RemoveCvRef<T>, std::int16_t> || std::same_as<RemoveCvRef<T>, std::int32_t> ||
    std::same_as<RemoveCvRef<T>, std::int64_t> ||
    (std::same_as<RemoveCvRef<T>, char> && std::is_signed_v<char> &&
     std::numeric_limits<char>::digits == std::numeric_limits<std::int8_t>::digits);

/// Mark a relation's private override storage so ordinary traversal can inspect its policy
/// without obtaining a member pointer.
struct OpaqueRelationStorage : Annotation {
  /// Signal the restricted reflection query before constructing any field declarations.
  static constexpr bool is_opaque_relation_storage = true;
};

/// Detect a single OpaqueRelationStorage annotation on the type. Duplicate markers fail
/// constant evaluation.
template <class Type>
inline constexpr bool kOpaqueRelationStorage = [] consteval {
  std::size_t markers = 0U;
  template for (constexpr auto annotation : reflected_annotations<^^Type>()) {
    /// Compare the annotation's exact type to distinguish the marker from unrelated policies.
    using AnnotationType = RemoveCvRef<typename[:std::meta::type_of(annotation):]>;
    markers += std::same_as<AnnotationType, OpaqueRelationStorage> ? 1U : 0U;
  }
  if (markers > 1U)
    throw "a reflected type has duplicate opaque-relation-storage annotations";
  return markers == 1U;
}();

/// Expose native presentation identifiers for schema and UI projections.
MMLTK_REFLECT_ENUM(PresentationKind)
/// Publish the declared failure reasons for validation diagnostics.
MMLTK_REFLECT_ENUM(Violation)
/// Expose the character policies available to fixed-capacity text fields.
MMLTK_REFLECT_ENUM(FixedTextCharacterPolicy)

/// Match only the concrete FixedText annotation, ignoring qualifiers.
template <class Annotation>
inline constexpr bool kFixedTextAnnotation = std::same_as<RemoveCvRef<Annotation>, FixedText>;

/// Count type-level text policies so schema admission can reject multiple declarations.
template <class Type>
[[nodiscard]] consteval std::size_t fixed_text_annotation_count() {
  return reflected_annotation_count<^^Type>(
      []<class Annotation> { return kFixedTextAnnotation<Annotation>; });
}

/// Return the last FixedText policy on Type. An unannotated type gets zero capacity and the
/// printable ASCII policy. Check the count separately to require a unique annotation.
template <class Type>
[[nodiscard]] consteval FixedText fixed_text_policy_of() {
  FixedText result{{}, 0U, FixedTextCharacterPolicy::PrintableAscii};
  template for (constexpr auto annotation : reflected_annotations<^^Type>()) {
    /// Type used to extract the text policy only from a matching annotation.
    using AnnotationType = RemoveCvRef<typename[:std::meta::type_of(annotation):]>;
    if constexpr (kFixedTextAnnotation<AnnotationType>)
      result = std::meta::extract<AnnotationType>(annotation);
  }
  return result;
}

/// Treat byte and uint8_t spans, arrays and vectors as raw bytes. A fixed std::array of char
/// also qualifies.
template <class T>
inline constexpr bool kByteSequence = [] {
  /// Container type used for exact shape checks.
  using U = RemoveCvRef<T>;
  if constexpr (common::IsSpan<U>::value) {
    /// Ignore span element constness so read-only and writable byte views share the same
    /// limits.
    using Element = std::remove_const_t<typename common::IsSpan<U>::value_type>;
    return std::same_as<Element, std::byte> || std::same_as<Element, std::uint8_t>;
  } else if constexpr (common::IsArray<U>::value || common::IsVector<U>::value) {
    /// Stored element type used to distinguish byte buffers from ordinary sequences.
    using Element = typename U::value_type;
    return std::same_as<Element, std::byte> || std::same_as<Element, std::uint8_t> ||
           (common::IsArray<U>::value && std::same_as<Element, char>);
  }
  return false;
}();
/// Recognize sized, iterable collections of strings or paths. MaxItems limits the collection
/// and MaxBytes applies separately to each item.
template <class T>
inline constexpr bool kTextSequence = [] {
  /// Type checked for a size, iterators and a declared value type.
  using U = RemoveCvRef<T>;
  if constexpr (requires(const U& value) {
                  typename U::value_type;
                  value.size();
                  value.begin();
                  value.end();
                }) {
    /// Unqualified element type tested for native string or filesystem path semantics.
    using Item = RemoveCvRef<typename U::value_type>;
    return std::is_same_v<Item, std::string> || std::is_same_v<Item, std::filesystem::path>;
  }
  return false;
}();

/// Specialize at a format boundary for dynamic values that require byte and item budgets and
/// should be treated as leaves by policy audits.
template <class T>
struct LeafPolicy {
  /// Ordinary types follow their structural rules unless the boundary opts in.
  static constexpr bool bounded_dynamic = false;
};

/// Consult the leaf policy of the underlying value through const and reference wrappers.
template <class T>
inline constexpr bool kBoundedDynamicLeaf = LeafPolicy<RemoveCvRef<T>>::bounded_dynamic;

/// Exclude other containers from capacity checks specific to std::inplace_vector.
template <class>
struct IsInplaceVector : std::false_type {};

/// Expose the stored element type and fixed slot count to policy and parser checks.
template <class Value, std::size_t Capacity>
struct IsInplaceVector<std::inplace_vector<Value, Capacity>> : common::ContainerElement<Value> {
  /// Total number of elements that fit in inline storage.
  static constexpr std::size_t capacity = Capacity;
};

/// Reject an explicit item limit larger than an inplace_vector's capacity. A zero limit or
/// another container type passes this check.
template <class T>
[[nodiscard]] consteval bool fixed_sequence_capacity_is_valid(const std::size_t maximum_items) {
  if constexpr (IsInplaceVector<T>::value) {
    return maximum_items == 0U || maximum_items <= IsInplaceVector<T>::capacity;
  }
  return true;
}

/// Inspect an optional field without constructing a value or testing runtime presence.
template <class T>
struct OptionalValue {
  /// True for a std::optional specialization.
  static constexpr bool value = common::IsOptional<T>::value;
  /// Unqualified payload after removing one optional layer, or the original value type.
  using type =
      RemoveCvRef<std::conditional_t<value, typename common::IsOptional<T>::value_type, T>>;
};

/// Select the type to which field constraints apply, including for optional members.
template <class T>
using OptionalValueT = typename OptionalValue<RemoveCvRef<T>>::type;

/// Recover the declaring class only for pointer-to-member types.
template <class T>
struct MemberPointerOwner;

/// Match the class encoded in the pointer even when access starts from a derived record.
template <class Owner, class Value>
struct MemberPointerOwner<Value Owner::*> {
  /// Owner whose direct field declarations contain the selected member.
  using type = Owner;
};

/// Extract each annotation on Target as a typed value and pass it to the visitor in source
/// order.
template <std::meta::info Target, class Visitor>
constexpr void visit_annotations(Visitor&& visitor) {
  // GCC does not support annotation-value splice expressions. Keep the
  // extraction in the reflection owner so callers do not duplicate it.
  static constexpr auto annotations = std::define_static_array(std::meta::annotations_of(Target));
  template for (constexpr auto annotation : annotations) {
    /// Concrete value type required by the compiler's annotation extraction operation.
    using AnnotationType = RemoveCvRef<typename[:std::meta::type_of(annotation):]>;
    visitor(std::meta::extract<AnnotationType>(annotation));
  }
}

/// Define a concept requiring a true category marker and a value convertible to ValueType.
/// Check the declared value type so const access does not change the conversion test. A present
/// marker must be usable as a constant expression.
#define MMLTK_VALUE_ANNOTATION(Name, Marker, ValueType)                                   \
  template <class Annotation>                                                             \
  concept Name = requires {                                                               \
    Annotation::Marker;                                                                   \
    std::declval<const Annotation&>().value;                                              \
  } && [] {                                                                               \
    return std::bool_constant < Annotation::Marker &&                                     \
               std::is_convertible_v < decltype(std::declval<const Annotation&>().value), \
           ValueType >> ::value;                                                          \
  }();

/// Admit a lower bound whose declared value converts to long double for comparisons.
MMLTK_VALUE_ANNOTATION(MinimumAnnotation, is_minimum, long double)
/// Admit an upper bound whose declared value converts to long double for comparisons.
MMLTK_VALUE_ANNOTATION(MaximumAnnotation, is_maximum, long double)
/// Require a byte floor whose declared value converts to the native size type.
MMLTK_VALUE_ANNOTATION(MinBytesAnnotation, is_min_bytes, std::size_t)
/// Match a byte ceiling whose declared value converts to the native size type.
MMLTK_VALUE_ANNOTATION(MaxBytesAnnotation, is_max_bytes, std::size_t)
/// Match a collection limit convertible to the size type used for element counts.
MMLTK_VALUE_ANNOTATION(MaxItemsAnnotation, is_max_items, std::size_t)
#undef MMLTK_VALUE_ANNOTATION

/// Match an annotation whose finite-value marker is a true constant expression.
template <class Annotation>
concept FiniteAnnotation = requires { Annotation::is_finite; } && [] {
  return std::bool_constant<Annotation::is_finite>::value;
}();

/// Accept a kind declaration whose type converts to PresentationKind.
template <class Annotation>
concept PresentationAnnotation =
    requires { requires std::is_convertible_v<decltype(Annotation::kind), PresentationKind>; };

/// Classify constraints, presentation hints and catalog providers for consumers that permit
/// only field policy metadata.
template <class Annotation>
inline constexpr bool kPolicyAnnotation =
    MinimumAnnotation<RemoveCvRef<Annotation>> || MaximumAnnotation<RemoveCvRef<Annotation>> ||
    FiniteAnnotation<RemoveCvRef<Annotation>> || MinBytesAnnotation<RemoveCvRef<Annotation>> ||
    MaxBytesAnnotation<RemoveCvRef<Annotation>> || MaxItemsAnnotation<RemoveCvRef<Annotation>> ||
    PresentationAnnotation<RemoveCvRef<Annotation>> ||
    is_catalog_provider_annotation<RemoveCvRef<Annotation>>;

/// Apply the first matching constraint category to result. A later annotation in that category
/// replaces its bound. Validate duplicates separately.
template <class Annotation>
constexpr void apply_field_constraint(FieldConstraint& result, const Annotation& annotation) {
  /// Type used to select the conversion from an annotation's native value to a shared bound.
  using A = RemoveCvRef<Annotation>;
  if constexpr (MinimumAnnotation<A>) {
    result.has_minimum = true;
    result.minimum = static_cast<long double>(annotation.value);
  } else if constexpr (MaximumAnnotation<A>) {
    result.has_maximum = true;
    result.maximum = static_cast<long double>(annotation.value);
  } else if constexpr (FiniteAnnotation<A>) {
    result.finite = true;
  } else if constexpr (MinBytesAnnotation<A>) {
    result.minimum_bytes = static_cast<std::size_t>(annotation.value);
  } else if constexpr (MaxBytesAnnotation<A>) {
    result.maximum_bytes = static_cast<std::size_t>(annotation.value);
  } else if constexpr (MaxItemsAnnotation<A>) {
    result.maximum_items = static_cast<std::size_t>(annotation.value);
  }
}

/// Replace result when the annotation supplies a presentation kind. Other annotations leave the
/// current hint intact.
template <class Annotation>
constexpr void apply_presentation_kind(PresentationKind& result, const Annotation&) {
  /// Read the hint from the annotation type independently of an instance.
  using A = RemoveCvRef<Annotation>;
  if constexpr (PresentationAnnotation<A>)
    result = static_cast<PresentationKind>(A::kind);
}

/// Fold a reflected member's annotations into a single set of constraints. An unannotated field
/// retains the default limits.
template <std::meta::info Member>
[[nodiscard]] consteval FieldConstraint policy_of() {
  FieldConstraint result{};
  visit_annotations<Member>(
      [&](const auto& annotation) { apply_field_constraint(result, annotation); });
  return result;
}

/// Return the last presentation hint on Member, or the default kind if none is present.
template <std::meta::info Member>
[[nodiscard]] consteval PresentationKind presentation_of() {
  PresentationKind result = PresentationKind::Default;
  visit_annotations<Member>(
      [&](const auto& annotation) { apply_presentation_kind(result, annotation); });
  return result;
}

/// Check category uniqueness, field compatibility, bound ordering and inline capacity. Byte and
/// item limits of zero are inactive. Completeness is checked separately.
template <std::meta::info Member>
[[nodiscard]] consteval bool valid_policy_annotations() {
  /// Payload type used to admit bounds on both optional and ordinary members.
  using MemberType = OptionalValueT<typename[:std::meta::type_of(Member):]>;
  std::size_t minima = 0U;
  std::size_t maxima = 0U;
  std::size_t finite_markers = 0U;
  std::size_t byte_minima = 0U;
  std::size_t byte_limits = 0U;
  std::size_t item_limits = 0U;
  std::size_t presentation_markers = 0U;
  std::size_t catalog_markers = 0U;
  visit_annotations<Member>([&]<class Annotation>(const Annotation&) {
    /// Classify each annotation independently so repeated markers are visible before merging.
    using A = RemoveCvRef<Annotation>;
    minima += MinimumAnnotation<A> ? 1U : 0U;
    maxima += MaximumAnnotation<A> ? 1U : 0U;
    finite_markers += FiniteAnnotation<A> ? 1U : 0U;
    byte_minima += MinBytesAnnotation<A> ? 1U : 0U;
    byte_limits += MaxBytesAnnotation<A> ? 1U : 0U;
    item_limits += MaxItemsAnnotation<A> ? 1U : 0U;
    presentation_markers += PresentationAnnotation<A> ? 1U : 0U;
    catalog_markers += is_catalog_provider_annotation<A> ? 1U : 0U;
  });
  constexpr bool numeric = std::is_arithmetic_v<MemberType> && !std::is_same_v<MemberType, bool>;
  constexpr bool dynamic_value = kBoundedDynamicLeaf<MemberType>;
  constexpr bool minimum_byte_bounded = std::is_same_v<MemberType, std::string> ||
                                        std::is_same_v<MemberType, std::filesystem::path> ||
                                        kByteSequence<MemberType>;
  constexpr bool byte_bounded = minimum_byte_bounded || dynamic_value || kTextSequence<MemberType>;
  constexpr bool item_bounded =
      (requires(const MemberType& value) {
        typename MemberType::value_type;
        value.size();
      } && (!byte_bounded || kByteSequence<MemberType> || kTextSequence<MemberType>)) ||
      dynamic_value;
  const FieldConstraint policy = policy_of<Member>();
  const bool fixed_sequence_capacity =
      fixed_sequence_capacity_is_valid<MemberType>(policy.maximum_items);
  return minima <= 1U && maxima <= 1U && finite_markers <= 1U && byte_minima <= 1U &&
         byte_limits <= 1U && item_limits <= 1U && presentation_markers <= 1U &&
         catalog_markers <= 1U && (!policy.has_minimum || numeric) &&
         (!policy.has_maximum || numeric) &&
         (!policy.finite || std::is_floating_point_v<MemberType>) &&
         (policy.minimum_bytes == 0U || minimum_byte_bounded) &&
         (policy.maximum_bytes == 0U || byte_bounded) &&
         (policy.maximum_items == 0U || item_bounded) &&
         (policy.minimum_bytes == 0U || policy.maximum_bytes == 0U ||
          policy.minimum_bytes <= policy.maximum_bytes) &&
         (!policy.has_minimum || !policy.has_maximum || policy.minimum <= policy.maximum) &&
         fixed_sequence_capacity;
}

/// Keep policy facts in direct declaration order for consumers that do not need compiler
/// reflection.
struct MaterializedFieldPolicy final {
  /// Native identifier with static storage, independent of external spellings.
  std::string_view member_name{};
  /// Effective numeric and size limits derived from the field's annotations.
  FieldConstraint constraint{};
  /// Hint for choosing a control when projecting this field into the UI.
  PresentationKind presentation = PresentationKind::Default;
  /// Whether recognized markers pass the declaration checks, even if required limits are
  /// absent.
  bool annotations_valid = true;
  /// True when every annotation is policy metadata, including the case of no annotations.
  bool only_policy_annotations = true;
  /// Access classification used to require private storage for relation overrides.
  bool private_member = false;
  /// For opaque storage, whether the default member equals a value-initialized instance of its
  /// type. Ordinary fields leave this false.
  bool default_zero = false;
};

/// Retain direct base types separately from fields so callers control recursive traversal.
template <class... Bases>
struct MaterializedBaseList final {
  /// Number of direct bases, used by consumers requiring a specific inheritance shape.
  static constexpr std::size_t count = sizeof...(Bases);

  /// Invoke the visitor once per base in declaration order with its type as the template
  /// argument.
  template <class Visitor>
  static constexpr void Visit(Visitor&& visitor) {
    (visitor.template operator()<Bases>(), ...);
  }
};

/// Keep a member's original annotation values available to projections beyond field validation.
template <auto... Annotations>
struct MaterializedAnnotations {
  /// Count all annotations, including ones that supply no field constraints.
  static constexpr std::size_t annotation_count = sizeof...(Annotations);

  /// Pass each typed annotation value to the visitor in declaration order.
  template <class Visitor>
  static constexpr void VisitAnnotations(Visitor&& visitor) {
    (visitor(Annotations), ...);
  }
};

/// Publish an ordinary field's typed accessor alongside its annotation values.
template <auto Member, auto... Annotations>
struct MaterializedMemberDeclaration final : MaterializedAnnotations<Annotations...> {
  /// Unqualified type obtained when applying the pointer to its declaring record.
  using member_type = RemoveCvRef<
      decltype(std::declval<typename MemberPointerOwner<RemoveCvRef<decltype(Member)>>::type&>().*
               Member)>;
  /// Member pointer shared by projections, validation and identity lookup.
  static constexpr auto pointer = Member;
};

/// Expose a private storage field's type and policies while withholding direct access to its
/// value.
template <class Member, auto... Annotations>
struct MaterializedOpaqueMemberDeclaration final : MaterializedAnnotations<Annotations...> {
  /// Declared storage type used to check the representation of the override mask.
  using member_type = Member;
  /// Constraints available without dereferencing an opaque member.
  inline static constexpr FieldConstraint constraint = [] {
    FieldConstraint result{};
    (apply_field_constraint(result, Annotations), ...);
    return result;
  }();
  /// Presentation hint derived from the stored annotations, defaulting to the ordinary control.
  inline static constexpr PresentationKind presentation = [] {
    PresentationKind result = PresentationKind::Default;
    (apply_presentation_kind(result, Annotations), ...);
    return result;
  }();
  /// Check numeric marker uniqueness, applicability and bound order. The owner separately
  /// validates the full storage shape.
  inline static constexpr bool annotations_valid = [] {
    std::size_t minima = 0U;
    std::size_t maxima = 0U;
    std::size_t finite = 0U;
    ((minima += MinimumAnnotation<RemoveCvRef<decltype(Annotations)>> ? 1U : 0U,
      maxima += MaximumAnnotation<RemoveCvRef<decltype(Annotations)>> ? 1U : 0U,
      finite += FiniteAnnotation<RemoveCvRef<decltype(Annotations)>> ? 1U : 0U),
     ...);
    constexpr bool numeric = std::is_arithmetic_v<Member> && !std::is_same_v<Member, bool>;
    return minima <= 1U && maxima <= 1U && finite <= 1U && (!constraint.has_minimum || numeric) &&
           (!constraint.has_maximum || numeric) &&
           (!constraint.finite || std::is_floating_point_v<Member>) &&
           (!constraint.has_minimum || !constraint.has_maximum ||
            constraint.minimum <= constraint.maximum);
  }();
};

/// Associate each direct member declaration with a policy entry at the same ordinal.
template <class BaseList, class... Members>
struct MaterializedFieldPolicyProduct final {
  /// List of immediate base types for traversal before direct fields.
  using base_types = BaseList;
  /// One metadata record per direct field, in the order used by Visit.
  std::array<MaterializedFieldPolicy, sizeof...(Members)> values{};

  /// Number of direct fields, excluding inherited ones.
  [[nodiscard]] static consteval std::size_t size() noexcept { return sizeof...(Members); }

  /// Whether traversal of this record's direct fields makes no visitor calls.
  [[nodiscard]] static consteval bool empty() noexcept { return sizeof...(Members) == 0U; }

  /// Borrow the policy at an unchecked zero-based index. The index must be less than size().
  [[nodiscard]] constexpr const MaterializedFieldPolicy& operator[](
      const std::size_t index) const noexcept {
    return values[index];
  }

  /// Start read-only iteration in declaration order.
  [[nodiscard]] constexpr auto begin() const noexcept { return values.begin(); }

  /// Return the sentinel just past the final direct field.
  [[nodiscard]] constexpr auto end() const noexcept { return values.end(); }

  /// Invoke the visitor with each declaration type and its zero-based index as template
  /// arguments.
  template <class Visitor>
  static constexpr void Visit(Visitor&& visitor) {
    [&]<std::size_t... Index>(std::index_sequence<Index...>) {
      (visitor.template operator()<Members, Index>(), ...);
    }(std::index_sequence_for<Members...>{});
  }
};

/// Build the shared type and value metadata used by native field traversal and schema
/// generation.
struct FieldPolicyMaterializer final {
  /// Convert reflected bases, members and annotations into a policy product. Ordinary members
  /// retain pointers. Opaque members retain types and a check of their initial values.
  template <class Owner, class Reflection>
  [[nodiscard]] consteval auto operator()() const {
    constexpr std::meta::info product = [] consteval {
      std::vector<std::meta::info> base_types;
      base_types.reserve(Reflection::bases.size());
      template for (constexpr auto base : Reflection::bases)
          base_types.push_back(std::meta::type_of(base));
      const std::meta::info base_list = std::meta::substitute(^^MaterializedBaseList, base_types);
      std::vector<std::meta::info> product_arguments;
      product_arguments.reserve(Reflection::members.size() + 1U);
      product_arguments.push_back(base_list);
      template for (constexpr auto member : Reflection::members) {
        std::vector<std::meta::info> declaration_arguments;
        if constexpr (kOpaqueRelationStorage<Owner>)
          declaration_arguments.push_back(std::meta::type_of(member));
        else
          declaration_arguments.push_back(std::meta::reflect_constant(&[:member:]));
        template for (constexpr auto annotation :
                      std::define_static_array(std::meta::annotations_of(member))) {
          /// Extract a typed annotation constant for the member declaration's template
          /// arguments.
          using AnnotationType = RemoveCvRef<typename[:std::meta::type_of(annotation):]>;
          declaration_arguments.push_back(
              std::meta::reflect_constant(std::meta::extract<AnnotationType>(annotation)));
        }
        product_arguments.push_back(std::meta::substitute(
            kOpaqueRelationStorage<Owner> ? ^^MaterializedOpaqueMemberDeclaration
                                          : ^^MaterializedMemberDeclaration,
            declaration_arguments));
      }
      return std::meta::substitute(^^MaterializedFieldPolicyProduct, product_arguments);
    }();
    typename[:product:] result{};
    [[maybe_unused]] std::size_t index = 0U;
    template for (constexpr auto member : Reflection::members) {
      std::size_t annotation_count = 0U;
      std::size_t policy_annotation_count = 0U;
      visit_annotations<member>([&]<class Annotation>(const Annotation&) {
        ++annotation_count;
        if constexpr (kPolicyAnnotation<Annotation>)
          ++policy_annotation_count;
      });
      bool default_zero = false;
      if constexpr (kOpaqueRelationStorage<Owner>) {
        constexpr auto pointer = &[:member:];
        /// Value type used to compare the opaque field's initializer with its zero value.
        using Member = RemoveCvRef<decltype(std::declval<Owner&>().*pointer)>;
        default_zero = Owner{}.*pointer == Member{};
      }
      result.values[index++] = {
        .member_name = std::define_static_string(std::meta::identifier_of(member)),
        .constraint = policy_of<member>(),
        .presentation = presentation_of<member>(),
        .annotations_valid = valid_policy_annotations<member>(),
        .only_policy_annotations = annotation_count == policy_annotation_count,
        .private_member = std::meta::is_private(member),
        .default_zero = default_zero,
      };
    }
    return result;
  }
};

/// Materialize one product per owner using the restricted query for opaque storage.
template <class Owner>
inline constexpr auto kReflectedFieldPolicies = [] consteval {
  if constexpr (kOpaqueRelationStorage<Owner>)
    return materialize_opaque_field_policy<Owner>(FieldPolicyMaterializer{});
  else
    return materialize<Owner>(FieldPolicyMaterializer{});
}();

/// Place after the complete record in its namespace. An overload found by argument-dependent
/// lookup returns the owner's shared policy product.
#define MMLTK_REFLECT_FIELDS(Type)                                                            \
  [[nodiscard]] consteval const auto& materialized_field_policies(std::type_identity<Type>) { \
    return ::mmltk::frameworks::reflection::kReflectedFieldPolicies<Type>;                    \
  }

/// Reject field lookup when the record has no registration overload.
template <class Owner>
consteval void materialized_field_policies(std::type_identity<Owner>) = delete;

/// Make the bounds record itself available for structural projection.
MMLTK_REFLECT_FIELDS(FieldConstraint)

/// Borrow a registered record's policy product at compile time, ignoring cv-qualification and
/// references on Owner.
template <class Owner>
[[nodiscard]] consteval decltype(auto) field_declarations() {
  return materialized_field_policies(std::type_identity<RemoveCvRef<Owner>>{});
}

/// Pass each direct base type to the visitor without descending into its members.
template <class Owner, class Visitor>
constexpr void visit_materialized_bases(Visitor&& visitor) {
  /// Registered product that carries the base list independently of the field array.
  using Product = RemoveCvRef<decltype(field_declarations<Owner>())>;
  Product::base_types::Visit(std::forward<Visitor>(visitor));
}

/// Visit each direct field with its declaration type as a template argument and the
/// corresponding policy facts by const reference.
template <class Owner, class Visitor>
constexpr void visit_materialized_members(Visitor&& visitor) {
  constexpr const auto& product = field_declarations<Owner>();
  /// Product whose typed visitation order supplies the indices into the borrowed metadata.
  using Product = RemoveCvRef<decltype(product)>;
  Product::Visit([&]<class Declaration, std::size_t Index>() {
    visitor.template operator()<Declaration>(product[Index]);
  });
}

/// Find a pointer's ordinal in an ordinary field product. A missing match fails constant
/// evaluation.
template <auto MemberPointer, class Product>
[[nodiscard]] consteval std::size_t member_index(const Product& product) {
  std::size_t result = product.size();
  Product::Visit([&]<class Declaration, std::size_t Index>() {
    if constexpr (std::is_same_v<RemoveCvRef<decltype(Declaration::pointer)>,
                                 RemoveCvRef<decltype(MemberPointer)>>) {
      if (Declaration::pointer == MemberPointer)
        result = Index;
    }
  });
  if (result != product.size())
    return result;
  throw "member pointer does not identify a reflected data member";
}

/// Borrow the policy facts for a pointer from its declaring class. The pointer must identify a
/// materialized direct field.
template <auto MemberPointer>
[[nodiscard]] consteval decltype(auto) materialized_member_declaration() {
  /// Declaring class used for registration lookup, including for an inherited field.
  using Owner = typename MemberPointerOwner<RemoveCvRef<decltype(MemberPointer)>>::type;
  constexpr const auto& materialized = materialized_field_policies(std::type_identity<Owner>{});
  constexpr std::size_t index = member_index<MemberPointer>(materialized);
  static_assert(index < materialized.size());
  return (materialized[index]);
}

/// Read the registered native field name from a member pointer.
template <auto MemberPointer>
[[nodiscard]] consteval std::string_view materialized_member_name() {
  return materialized_member_declaration<MemberPointer>().member_name;
}

/// Return the member's bounds before any option-specific policies are merged.
template <auto MemberPointer>
[[nodiscard]] consteval FieldConstraint policy_of_member() {
  return materialized_member_declaration<MemberPointer>().constraint;
}

/// Check that the member carries no annotations outside the recognized policy categories.
template <auto MemberPointer>
[[nodiscard]] consteval bool has_materialized_policy_only_annotations() {
  return materialized_member_declaration<MemberPointer>().only_policy_annotations;
}

/// Query the stored result of the field's annotation checks without walking nested records.
template <auto MemberPointer>
[[nodiscard]] consteval bool materialized_policy_annotations_are_valid() {
  return materialized_member_declaration<MemberPointer>().annotations_valid;
}

/// Read the member's presentation hint independently of its validation constraints.
template <auto MemberPointer>
[[nodiscard]] consteval PresentationKind presentation_of_member() {
  return materialized_member_declaration<MemberPointer>().presentation;
}
template <class Value>
[[nodiscard]] constexpr bool field_value_satisfies(const Value& value,
                                                   const FieldConstraint& constraint) noexcept;
template <class Value>
[[nodiscard]] constexpr std::optional<Violation> field_value_violation(
    const Value& value, const FieldConstraint& constraint) noexcept;

/// Check a field's value-initialized default when its owner is trivially default constructible.
/// Other owners pass without a default check.
template <auto MemberPointer>
[[nodiscard]] consteval bool member_default_satisfies() {
  /// Class constructed to obtain the default for this specific member.
  using Owner = typename MemberPointerOwner<RemoveCvRef<decltype(MemberPointer)>>::type;
  if constexpr (std::is_trivially_default_constructible_v<Owner>) {
    constexpr Owner defaults{};
    return field_value_satisfies(defaults.*MemberPointer, policy_of_member<MemberPointer>());
  }
  return true;
}

/// Overlay the active bounds from right onto left. Nonzero length and count limits replace the
/// corresponding limits. Either side may require finite numbers.
[[nodiscard]] constexpr FieldConstraint merge(const FieldConstraint left,
                                              const FieldConstraint right) noexcept {
  FieldConstraint result = left;
  result.finite = left.finite || right.finite;
  if (right.has_minimum) {
    result.has_minimum = true;
    result.minimum = right.minimum;
  }
  if (right.has_maximum) {
    result.has_maximum = true;
    result.maximum = right.maximum;
  }
  if (right.minimum_bytes != 0U)
    result.minimum_bytes = right.minimum_bytes;
  if (right.maximum_bytes != 0U)
    result.maximum_bytes = right.maximum_bytes;
  if (right.maximum_items != 0U)
    result.maximum_items = right.maximum_items;
  return result;
}

/// Return true if the value passes the applicable checks for this field. Nested record
/// validation is separate.
template <class Value>
[[nodiscard]] constexpr bool field_value_satisfies(const Value& value,
                                                   const FieldConstraint& constraint) noexcept {
  return !field_value_violation(value, constraint).has_value();
}

/// Report the first applicable size, numeric or enum violation. Byte sequences check lengths
/// before item counts. Text collections check the count before per-item byte limits. Unhandled
/// value types pass this local check.
template <class Value>
[[nodiscard]] constexpr std::optional<Violation> field_value_violation(
    const Value& value, const FieldConstraint& constraint) noexcept {
  /// Unqualified type used to distinguish text, raw bytes and ordinary collections.
  using V = RemoveCvRef<Value>;
  if constexpr (kByteSequence<V>) {
    if (value.size() < constraint.minimum_bytes)
      return Violation::TooFewBytes;
    if (constraint.maximum_bytes != 0U && value.size() > constraint.maximum_bytes)
      return Violation::TooManyBytes;
    return satisfies_item_count(value, constraint) ? std::nullopt
                                                   : std::optional{Violation::TooManyItems};
  } else if constexpr (requires {
                         typename V::value_type;
                         value.size();
                       } && !std::is_same_v<V, std::string> &&
                       !std::is_same_v<V, std::filesystem::path>) {
    if (!satisfies_item_count(value, constraint))
      return Violation::TooManyItems;
    if constexpr (kTextSequence<V>) {
      if (constraint.maximum_bytes != 0U) {
        for (const auto& item : value)
          if (const auto violation = field_value_violation(item, constraint))
            return violation;
      }
    }
    return std::nullopt;
  } else if constexpr (std::is_same_v<V, std::string>) {
    if (value.size() < constraint.minimum_bytes)
      return Violation::TooFewBytes;
    return satisfies(std::string_view(value), constraint) ? std::nullopt
                                                          : std::optional{Violation::TooManyBytes};
  } else if constexpr (std::is_same_v<V, std::filesystem::path>) {
    if (value.native().size() < constraint.minimum_bytes)
      return Violation::TooFewBytes;
    return satisfies(value, constraint) ? std::nullopt : std::optional{Violation::TooManyBytes};
  } else if constexpr (std::is_arithmetic_v<V> && !std::is_same_v<V, bool>) {
    return numeric_violation(value, constraint);
  } else if constexpr (std::is_enum_v<V>) {
    for (const auto entry : enum_entries<V>()) {
      if (value == entry.value)
        return std::nullopt;
    }
    return Violation::InvalidValue;
  } else {
    return std::nullopt;
  }
}
template <class T>
[[nodiscard]] constexpr std::optional<ValidationError> validate_reflected_fields(
    const T& value) noexcept;
template <class T>
[[nodiscard]] consteval bool opaque_relation_storage_shape_is_valid(
    std::uint64_t valid_bits) noexcept;

namespace detail {
/// Limit private field access to the validation and CBOR implementations.
class OpaqueRelationStorageAccess final {
  friend struct OpaqueRelationStorageValidation;
  friend struct ::mmltk::frameworks::serialization::implementation::detail::OpaqueCborFacade;

  /// Pass each direct member's reflection and value to the visitor, forwarding the owner's
  /// value category. Owner must carry the opaque storage marker.
  template <class Owner, class Visitor>
  static constexpr void VisitMember(Owner&& owner, Visitor&& visitor) {
    /// Unqualified owner used for the marker check and private member query.
    using U = RemoveCvRef<Owner>;
    static_assert(kOpaqueRelationStorage<U>);
    template for (constexpr auto member :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^U, std::meta::access_context::unchecked()))) {
      constexpr auto pointer = &[:member:];
      visitor.template operator()<member>(std::forward<Owner>(owner).*pointer);
    }
  }
};

/// Validate opaque fields through the restricted visitor without publishing member pointers.
struct OpaqueRelationStorageValidation final {
  /// Return the first failing field's name and reason, or no error if all direct fields pass.
  template <class T>
  [[nodiscard]] static constexpr std::optional<ValidationError> Validate(const T& value) noexcept {
    std::optional<ValidationError> result;
    OpaqueRelationStorageAccess::VisitMember(
        value, [&]<std::meta::info Member>(const auto& member_value) {
          if (result)
            return;
          constexpr FieldConstraint member_policy = policy_of<Member>();
          if (auto violation = field_value_violation(member_value, member_policy); violation) {
            result = ValidationError{std::define_static_string(std::meta::identifier_of(Member)),
                                     *violation};
          }
        });
    return result;
  }
};
}  // namespace detail

/// Check that an opaque record is default constructible and equality comparable, with no bases
/// and one private, initially zero, unsigned non-boolean field. Its annotations must be valid
/// policies and its maximum must equal valid_bits.
template <class T>
[[nodiscard]] consteval bool opaque_relation_storage_shape_is_valid(
    const std::uint64_t valid_bits) noexcept {
  /// Storage class checked independently of the caller's reference and cv-qualification.
  using U = RemoveCvRef<T>;
  if constexpr (!kOpaqueRelationStorage<U> || !std::equality_comparable<U> ||
                !std::is_default_constructible_v<U>) {
    return false;
  }
  constexpr const auto& declarations = field_declarations<U>();
  /// Registered product used to enforce a single field with no inherited storage.
  using Product = RemoveCvRef<decltype(declarations)>;
  if constexpr (Product::base_types::count != 0U || Product::size() != 1U) {
    return false;
  } else {
    bool valid = false;
    Product::Visit([&]<class Declaration, std::size_t Index>() {
      /// Declared mask type tested independently of the numeric maximum.
      using Member = typename Declaration::member_type;
      const auto& policy = declarations[Index];
      valid = policy.private_member && policy.default_zero && policy.annotations_valid &&
              policy.only_policy_annotations && std::unsigned_integral<Member> &&
              !std::same_as<Member, bool> && policy.constraint.has_maximum &&
              policy.constraint.maximum == static_cast<long double>(valid_bits);
    });
    return valid;
  }
}

/// Descend through present optionals, ranges and nested records to find the first record error.
/// Scalar and text constraints are checked by the enclosing field.
template <class Value>
[[nodiscard]] constexpr std::optional<ValidationError> validate_reflected_value(
    const Value& value) noexcept {
  /// Type used to separate text and path leaves from traversable objects.
  using V = RemoveCvRef<Value>;
  if constexpr (requires { value.has_value(); }) {
    return value.has_value() ? validate_reflected_value(*value) : std::nullopt;
  } else if constexpr (requires {
                         typename V::value_type;
                         value.begin();
                         value.end();
                       } && !std::is_same_v<V, std::string> &&
                       !std::is_same_v<V, std::filesystem::path>) {
    for (const auto& item : value) {
      if (auto invalid = validate_reflected_value(item); invalid)
        return invalid;
    }
    return std::nullopt;
  } else if constexpr (std::is_class_v<V> && !std::is_same_v<V, std::string> &&
                       !std::is_same_v<V, std::filesystem::path>) {
    return validate_reflected_fields(value);
  } else {
    return std::nullopt;
  }
}

/// Validate bases before direct members and each present member before its nested records.
/// Opaque storage uses its restricted validator.
/// @return The first failing member's native name and reason, or no error. The name omits
/// ancestor paths.
template <class T>
[[nodiscard]] constexpr std::optional<ValidationError> validate_reflected_fields(
    const T& value) noexcept {
  /// Canonical record type used to choose ordinary or opaque validation.
  using U = RemoveCvRef<T>;
  std::optional<ValidationError> result;
  if constexpr (kOpaqueRelationStorage<U>)
    return detail::OpaqueRelationStorageValidation::Validate(value);
  visit_materialized_bases<U>([&]<class Base>() {
    if (result)
      return;
    if (auto invalid = validate_reflected_fields(static_cast<const Base&>(value)); invalid)
      result = invalid;
  });
  visit_materialized_members<U>([&]<class Declaration>(const auto& fact) {
    if constexpr (requires { Declaration::pointer; }) {
      if (result)
        return;
      const auto& member_value = value.*Declaration::pointer;
      constexpr FieldConstraint member_policy = policy_of_member<Declaration::pointer>();
      if constexpr (requires { member_value.has_value(); }) {
        if (member_value.has_value()) {
          if (auto violation = field_value_violation(*member_value, member_policy); violation) {
            result = ValidationError{fact.member_name, *violation};
            return;
          }
        }
      } else if (auto violation = field_value_violation(member_value, member_policy); violation) {
        result = ValidationError{fact.member_name, *violation};
        return;
      }
      if (auto invalid = validate_reflected_value(member_value); invalid)
        result = invalid;
    }
  });
  return result;
}

/// Replace a nonfinite number with default_value when finiteness is required, then clamp to the
/// active inclusive bounds in place.
template <class Number>
constexpr void normalize_reflected_number(Number& value, const Number default_value,
                                          const FieldConstraint& constraint) noexcept {
  if constexpr (std::is_floating_point_v<Number>) {
    if (constraint.finite && !std::isfinite(value))
      value = default_value;
  }
  if (constraint.has_minimum && static_cast<long double>(value) < constraint.minimum) {
    value = static_cast<Number>(constraint.minimum);
  }
  if (constraint.has_maximum && static_cast<long double>(value) > constraint.maximum) {
    value = static_cast<Number>(constraint.maximum);
  }
}

/// Repair persisted numbers and invalid enum values using the corresponding defaults and
/// reflected bounds. Visit bases, nested records and present optional values. Preserve absent
/// optionals, opaque storage, text and collections so validation can report unrepairable input.
template <class T>
constexpr void normalize_reflected_intrinsics(T& value, const T& defaults) noexcept {
  /// Storage type checked before attempting to mutate a reflected record.
  using U = RemoveCvRef<T>;
  if constexpr (kOpaqueRelationStorage<U>) {
    return;
  }
  visit_materialized_bases<U>([&]<class Base>() {
    normalize_reflected_intrinsics(static_cast<Base&>(value), static_cast<const Base&>(defaults));
  });
  visit_materialized_members<U>([&]<class Declaration>(const auto&) {
    if constexpr (requires { Declaration::pointer; }) {
      auto& field = value.*Declaration::pointer;
      const auto& default_field = defaults.*Declaration::pointer;
      /// Type used to select an in-place repair for the current direct member.
      using Field = RemoveCvRef<decltype(field)>;
      constexpr FieldConstraint member_policy = policy_of_member<Declaration::pointer>();
      if constexpr (requires { field.has_value(); }) {
        if (field) {
          /// Present payload type. If its default is absent, value-initialize a fallback of
          /// this type.
          using Item = RemoveCvRef<decltype(*field)>;
          const Item fallback = default_field ? *default_field : Item{};
          if constexpr (std::is_arithmetic_v<Item> && !std::is_same_v<Item, bool>) {
            normalize_reflected_number(*field, fallback, member_policy);
          } else if constexpr (std::is_enum_v<Item>) {
            if (field_value_violation(*field, member_policy))
              *field = fallback;
          } else if constexpr (std::is_class_v<Item> && !std::is_same_v<Item, std::string> &&
                               !std::is_same_v<Item, std::filesystem::path> &&
                               !kBoundedDynamicLeaf<Item>) {
            normalize_reflected_intrinsics(*field, fallback);
          }
        }
      } else if constexpr (std::is_arithmetic_v<Field> && !std::is_same_v<Field, bool>) {
        normalize_reflected_number(field, default_field, member_policy);
      } else if constexpr (std::is_enum_v<Field>) {
        if (field_value_violation(field, member_policy))
          field = default_field;
      } else if constexpr (std::is_class_v<Field> && !std::is_same_v<Field, std::string> &&
                           !std::is_same_v<Field, std::filesystem::path> &&
                           !kBoundedDynamicLeaf<Field> &&
                           !requires { typename Field::value_type; }) {
        normalize_reflected_intrinsics(field, default_field);
      }
    }
  });
}
template <class Declaration, class Owner>
[[nodiscard]] consteval bool member_policy_is_complete();

/// Select one compile-time check for the entire reflected record tree.
enum class ReflectedPolicyAudit : unsigned char {
  /// Check that declared policy annotations are admissible together.
  AnnotationValidity,
  /// Check that each field carries the limits required for its representation.
  Completeness,
};

/// Apply the selected audit to one direct field. Ordinary fields use the member pointer. Opaque
/// declarations supply their own policy metadata.
template <ReflectedPolicyAudit Audit, class Declaration, class Owner>
[[nodiscard]] consteval bool reflected_member_policy_satisfies() {
  if constexpr (Audit == ReflectedPolicyAudit::AnnotationValidity) {
    if constexpr (requires { Declaration::pointer; }) {
      return materialized_policy_annotations_are_valid<Declaration::pointer>();
    } else {
      return Declaration::annotations_valid;
    }
  } else if constexpr (requires { Declaration::pointer; }) {
    return member_policy_is_complete<Declaration, Owner>();
  } else {
    constexpr FieldConstraint policy = Declaration::constraint;
    /// Private storage type checked for a required byte budget without reading the field.
    using Member = typename Declaration::member_type;
    return (!std::is_same_v<Member, std::string> &&
            !std::is_same_v<Member, std::filesystem::path> && !kBoundedDynamicLeaf<Member>) ||
           policy.maximum_bytes != 0U;
  }
}

/// Audit base classes and direct fields, recursively checking nested records and record
/// elements. Text, paths and bounded dynamic values stop the descent.
template <ReflectedPolicyAudit Audit, class T>
[[nodiscard]] consteval bool reflected_policies_satisfy() {
  /// Record whose registered bases and direct declarations drive this audit step.
  using U = RemoveCvRef<T>;
  bool valid = true;
  visit_materialized_bases<U>(
      [&]<class Base>() { valid = valid && reflected_policies_satisfy<Audit, Base>(); });
  visit_materialized_members<U>([&]<class Declaration>(const auto&) {
    valid = valid && reflected_member_policy_satisfies<Audit, Declaration, U>();
    /// Payload type examined after removing a possible optional wrapper.
    using Member = OptionalValueT<typename Declaration::member_type>;
    if constexpr (requires { typename Member::value_type; }) {
      /// Collection element type tested for nested policy requirements.
      using Element = RemoveCvRef<typename Member::value_type>;
      if constexpr (std::is_class_v<Element> && !kBoundedDynamicLeaf<Element> &&
                    !std::is_same_v<Element, std::string> &&
                    !std::is_same_v<Element, std::filesystem::path>) {
        valid = valid && reflected_policies_satisfy<Audit, Element>();
      }
    } else if constexpr (std::is_class_v<Member> && !kBoundedDynamicLeaf<Member> &&
                         !std::is_same_v<Member, std::string> &&
                         !std::is_same_v<Member, std::filesystem::path>) {
      valid = valid && reflected_policies_satisfy<Audit, Member>();
    }
  });
  return valid;
}

/// Check annotation validity throughout a reflected record tree. Missing required budgets are
/// reported by the completeness audit.
template <class T>  // CLEANUP-IGNORE Named canonical-walker validation.
[[nodiscard]] consteval bool reflected_policies_are_valid() {
  return reflected_policies_satisfy<ReflectedPolicyAudit::AnnotationValidity, T>();
}

/// Require finite floating-point values and byte limits for strings, paths and byte
/// sequences without a tuple size. Dynamic leaves require both byte and item limits.
/// Text collections need a per-item byte limit plus a count limit or fixed capacity.
/// Other sequences without a tuple size need an item limit.
template <class Declaration, class Owner>
[[nodiscard]] consteval bool member_policy_is_complete() {
  /// Effective policy target after accessing the field and unwrapping a possible optional.
  using MemberType = OptionalValueT<decltype(std::declval<Owner&>().*Declaration::pointer)>;
  constexpr FieldConstraint policy = policy_of_member<Declaration::pointer>();
  if constexpr (kBoundedDynamicLeaf<MemberType>) {
    return policy.maximum_bytes != 0U && policy.maximum_items != 0U;
  } else if constexpr (kByteSequence<MemberType> &&
                       !requires { std::tuple_size<MemberType>::value; }) {
    return policy.maximum_bytes != 0U;
  } else if constexpr (std::is_floating_point_v<MemberType>) {
    return policy.finite;
  } else if constexpr (std::is_same_v<MemberType, std::string> ||
                       std::is_same_v<MemberType, std::filesystem::path>) {
    return policy.maximum_bytes != 0U;
  } else if constexpr (kTextSequence<MemberType>) {
    return policy.maximum_bytes != 0U &&
           (policy.maximum_items != 0U || IsInplaceVector<MemberType>::value ||
            requires { std::tuple_size<MemberType>::value; });
  } else if constexpr (
      requires { typename MemberType::value_type; } &&
      !requires { std::tuple_size<MemberType>::value; }) {
    return policy.maximum_items != 0U;
  }
  return true;
}

/// Check for required bounds across all reachable declarations, including inherited and nested
/// fields.
template <class T>
[[nodiscard]] consteval bool reflected_policies_are_complete() {
  return reflected_policies_satisfy<ReflectedPolicyAudit::Completeness, T>();
}

/// Value-initialize T at compile time and check the resulting record through the ordinary
/// validation path.
template <class T>
[[nodiscard]] consteval bool reflected_defaults_are_valid() {
  return !validate_reflected_fields(T{}).has_value();
}

/// Require valid annotations and complete policies for every supplied input type. Validate
/// default instances separately.
template <class... Roots>
[[nodiscard]] consteval bool ingress_policies_are_valid() {
  return (reflected_policies_are_valid<Roots>() && ...) &&
         (reflected_policies_are_complete<Roots>() && ...);
}
}  // namespace mmltk::frameworks::reflection
