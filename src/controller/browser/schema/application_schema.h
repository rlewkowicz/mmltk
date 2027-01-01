#pragma once
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <meta>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "stable_identity.h"
#include "system_members.h"
#include "value_schema.h"
#include "controller/browser/client_record.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/visual_source.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::frameworks::gpu {
class BorrowedImageProductReadView;
class BorrowedImageWorkspace;
struct ImageWorkspaceObservation;
}  // namespace mmltk::frameworks::gpu

namespace mmltk::controller {
struct VisualWorkspaceRequest;
}

namespace mmltk::controller::browser {
/// Carry the identity, constraints and editor roles of one reflected endpoint request field.
struct ApplicationRequestFieldFact final {
  /// Stable route of the endpoint that accepts this field.
  std::uint64_t endpoint_id = 0U;
  /// Field identity scoped to that endpoint rather than to its position in a request.
  std::uint64_t stable_id = 0U;
  /// Borrow the canonical member spelling from the native declaration.
  std::string_view name{};
  /// Validation policy applied to values supplied for this member.
  frameworks::reflection::FieldConstraint constraint{};
  /// Presentation hint available to the frontend when rendering this input.
  frameworks::reflection::PresentationKind presentation =
      frameworks::reflection::PresentationKind::Default;
  /// This field supplies the settings identity used by a file dialog.
  bool file_dialog_identity = false;
  /// This field carries the values submitted in a settings update.
  bool settings_update_values = false;
};

/// Describe a reachable catalog provider once for binding and metadata consumers.
struct ApplicationCatalogProviderFact final {
  /// Unqualified native provider declaration name.
  std::string_view name{};
  /// Provider-defined nonempty key from which wire identities are derived.
  std::string_view identity{};
  /// Reflected type spelling shared by all rows of this provider.
  std::string_view row_type{};
  /// Nonzero catalog identity independent of traversal order.
  std::uint64_t stable_id = 0U;
};

/// Identify one row within the declared ordering of a catalog.
struct ApplicationCatalogRowFact final {
  /// Stable ID of the catalog that supplied this row.
  std::uint64_t provider_id = 0U;
  /// Identity derived from the provider's declared key and this row's key.
  std::uint64_t stable_id = 0U;
  /// Borrow the provider's nonempty unique key for this row.
  std::string_view key{};
  /// Zero-based position in the provider's row array.
  std::size_t index = 0U;
};

/// Select the application-facing result when an ordinary native result needs no separate control
/// projection.
template <class T, class = void>
struct ApplicationLogicalResult {
  /// Expose the original value type by default.
  using type = T;
};

/// Project a richer native return through its declared control base and require that inheritance
/// relationship.
template <class T>
struct ApplicationLogicalResult<T, std::void_t<typename T::control_type>> {
  /// Base subobject carried in the browser-facing result.
  using type = typename T::control_type;
  static_assert(std::derived_from<T, type>);
};
/// Resolve the logical control value of a system method's return type.
template <class T>
using ApplicationLogicalResultT = typename ApplicationLogicalResult<T>::type;

/// Describe one ordinary member function for compile-time boundary validation.
template <class Result, class Owner, class... Arguments>
struct SystemMethodContract {
  /// Native class whose instance receives the call.
  using owner_type = Owner;
  /// Exact declared return type before any control projection.
  using native_result_type = Result;
  /// Logical result to encode in the application protocol.
  using result_type = ApplicationLogicalResultT<Result>;
  /// Unqualified first argument, or void when the method accepts no input.
  using request_type = std::remove_cvref_t<std::tuple_element_t<0, std::tuple<Arguments..., void>>>;
  /// Distinguish argument-free endpoints from typed request handlers.
  static constexpr bool has_request = sizeof...(Arguments) != 0U;
  /// All arguments can cross this boundary without reference parameters.
  static constexpr bool request_by_value = (!std::is_reference_v<Arguments> && ...);
  /// Reject borrowed results by detecting reference return types.
  static constexpr bool result_by_value = !std::is_reference_v<Result>;
};
/// Recognize the supported member-pointer forms for reflected application methods.
template <class>
struct SystemMethodSignature;

/// Describe a mutable ordinary method with at most one argument, preserving support for noexcept.
template <class Result, class Owner, bool Noexcept, class... Arguments>
  requires(sizeof...(Arguments) <= 1U)
struct SystemMethodSignature<Result (Owner::*)(Arguments...) noexcept(Noexcept)> final
    : SystemMethodContract<Result, Owner, Arguments...> {};

/// Describe a const method with zero or one argument regardless of its noexcept specification.
template <class Result, class Owner, bool Noexcept, class... Arguments>
  requires(sizeof...(Arguments) <= 1U)
struct SystemMethodSignature<Result (Owner::*)(Arguments...) const noexcept(Noexcept)> final
    : SystemMethodContract<Result, Owner, Arguments...> {};

/// Discover and validate the native declarations used by the browser schema.
namespace application_schema_detail {
/// Count annotations of exactly the requested type on one reflected member.
template <std::meta::info Member, class Annotation>
[[nodiscard]] consteval std::size_t annotation_count() {
  return frameworks::reflection::reflected_annotation_count<Member>(
      []<class Actual> { return std::same_as<Actual, Annotation>; });
}

/// Read the last matching typed annotation or return its default value. Validate uniqueness
/// separately.
template <std::meta::info Member, class Annotation>
[[nodiscard]] consteval Annotation annotation_value() {
  Annotation result{};
  frameworks::reflection::visit_annotations<Member>([&]<class Actual>(const Actual& value) {
    if constexpr (std::same_as<Actual, Annotation>)
      result = value;
  });
  return result;
}

/// Require a public, user-declared instance function other than a constructor or destructor.
template <std::meta::info Member>
[[nodiscard]] consteval bool system_method_eligible() {
  return std::meta::is_function(Member) && std::meta::is_public(Member) &&
         std::meta::is_user_declared(Member) && !std::meta::is_constructor(Member) &&
         !std::meta::is_destructor(Member) && !std::meta::is_static_member(Member);
}

/// Count both intent and interaction declarations to detect competing endpoint roles.
template <std::meta::info Member>
[[nodiscard]] consteval std::size_t endpoint_annotation_count() {
  constexpr auto intents =
      annotation_count<Member, contracts::reflection::direct::IntentEndpoint>();
  constexpr auto interactions =
      annotation_count<Member, contracts::reflection::direct::InteractionEndpoint>();
  return intents + interactions;
}

/// Require exactly one endpoint annotation across both routing categories.
template <std::meta::info Member>
concept SingleEndpointRole = endpoint_annotation_count<Member>() == 1U;

/// Ignore unmarked members and diagnose duplicate or ineligible endpoint declarations at compile
/// time.
template <std::meta::info Member>
[[nodiscard]] consteval bool is_endpoint_method() {
  if constexpr (endpoint_annotation_count<Member>() == 0U) {
    return false;
  } else {
    static_assert(SingleEndpointRole<Member>,
                  "ordinary system member has duplicate endpoint annotations");
    static_assert(
        system_method_eligible<Member>(),
        "endpoint annotation requires a public, user-declared, non-static ordinary method");
    return true;
  }
}

/// Recognize the single interaction annotation that selects compact one-way dispatch.
template <std::meta::info Member>
[[nodiscard]] consteval bool is_interaction_method() {
  return annotation_count<Member, contracts::reflection::direct::InteractionEndpoint>() == 1U;
}

/// Hold compiler-owned lists of reflected application operations for a system.
struct SystemMethods final {
  /// Annotated intent and interaction methods in discovery order.
  std::span<const std::meta::info> endpoints;
  /// Candidates identified by the typed snapshot annotation.
  std::span<const std::meta::info> snapshots;

  /// Return the sole snapshot declaration. Missing or competing methods fail constant evaluation.
  [[nodiscard]] consteval std::meta::info snapshot() const {
    if (snapshots.size() != 1U)
      throw "ordinary system requires exactly one reflected snapshot method";
    return snapshots.front();
  }
};

/// Collect and validate annotated methods in one compile-time pass over a system.
struct SystemMethodMaterializer final {
  /// Request all members so invalid annotations on ineligible declarations remain visible.
  static constexpr auto query = frameworks::reflection::MaterializerQuery::AllMembers;

  /// Build static endpoint and snapshot arrays, rejecting repeated snapshot annotations and invalid
  /// methods.
  template <class, class Input>
  [[nodiscard]] consteval SystemMethods operator()() const {
    std::vector<std::meta::info> endpoints, snapshots;
    template for (constexpr auto member : Input::members) {
      if constexpr (is_endpoint_method<member>())
        endpoints.push_back(member);
      constexpr auto annotations = annotation_count<member, contracts::reflection::Snapshot>();
      static_assert(annotations <= 1U,
                    "ordinary system member has duplicate typed Snapshot annotations");
      if constexpr (annotations == 1U) {
        static_assert(
            system_method_eligible<member>(),
            "Snapshot annotation requires a public, user-declared, non-static ordinary method");
        snapshots.push_back(member);
      }
    }
    return {std::define_static_array(endpoints), std::define_static_array(snapshots)};
  }
};
/// Reuse materialized method lists across all consumers of the same system.
template <class System>
inline constexpr auto system_methods =
    frameworks::reflection::materialize<System>(SystemMethodMaterializer{});
/// Payload allowance in bytes declared on the native snapshot method.
template <std::meta::info Member>
inline constexpr auto snapshot_budget =
    annotation_value<Member, contracts::reflection::Snapshot>().byte_budget;
/// Require a positive snapshot payload allowance.
template <std::meta::info Member>
concept BudgetedSnapshot = snapshot_budget<Member> != 0U;

/// Report the presence of one role on a field and reject duplicate roles during constant
/// evaluation.
template <class Declaration, class Annotation>
[[nodiscard]] consteval bool declaration_has_annotation() {
  std::size_t count = 0U;
  Declaration::VisitAnnotations([&]<class Actual>(const Actual&) {
    count += std::same_as<std::remove_cvref_t<Actual>, Annotation> ? 1U : 0U;
  });
  if (count > 1U)
    throw "field has a duplicate role annotation";
  return count == 1U;
}
/// Require an event type that can be traversed as a variant of system events.
template <class System>
concept ReflectedEventVariant =
    requires { typename System::event_type; } && Variant<typename System::event_type>::value;
/// Recover the callable contract from a reflected member's address.
template <std::meta::info Method>
using MethodSignature = SystemMethodSignature<decltype(&[:Method:])>;
/// Accept eligible supported method signatures that pass their input and result by value.
template <std::meta::info Method>
concept SupportedEndpointMethod = system_method_eligible<Method>() && requires {
  typename MethodSignature<Method>::owner_type;
} && MethodSignature<Method>::request_by_value && MethodSignature<Method>::result_by_value;
/// Require a callable snapshot with no request argument and a nonvoid result.
template <std::meta::info Method>
concept SupportedSnapshotMethod =
    SupportedEndpointMethod<Method> && !MethodSignature<Method>::has_request &&
    !std::is_void_v<typename MethodSignature<Method>::result_type>;

/// Validate a snapshot method, positive budget and reachable control types before exposing them.
template <std::meta::info Method>
struct SnapshotDescriptor final {
  static_assert(BudgetedSnapshot<Method>, "Snapshot annotation requires a positive byte budget");
  static_assert(SupportedSnapshotMethod<Method>,
                "Snapshot annotation requires a supported zero-argument, unqualified or const, "
                "optionally noexcept method with a non-void value result");
  /// Supported method signature supplying native and logical return types.
  using signature = MethodSignature<Method>;
  /// Projectable control value included in the browser snapshot.
  using result_type = typename signature::result_type;
  /// Complete native snapshot returned to direct system callers.
  using native_result_type = typename signature::native_result_type;
  /// Reflection handle identifying the selected snapshot declaration.
  static constexpr auto member = Method;
  /// Member pointer used to capture the snapshot on an installed instance.
  static constexpr auto method = &[:Method:];
  /// Maximum payload bytes contributed by this system to bootstrap admission.
  static constexpr auto byte_budget = snapshot_budget<Method>;
  static_assert(runtime_boundary_projectable<result_type>(),
                "snapshot contains an unsupported or unreflected reachable type");
};
/// Resolve the single validated snapshot descriptor for a system type.
template <class System>
using SystemSnapshotDescriptor = SnapshotDescriptor<system_methods<System>.snapshot()>;

/// Traverse reachable value types once by schema name, reporting catalog providers attached to
/// record members.
template <class Value, class Visitor>
void visit_type_catalog_providers(Visitor& visitor, std::set<std::string>& seen_types) {
  /// Normalized type used to deduplicate nested container, variant and record traversal.
  using Type = std::remove_cvref_t<Value>;
  if constexpr (std::is_void_v<Type>) {
    return;
  } else {
    const std::string type_name(frameworks::serialization::reflected_schema_type_name<Type>());
    if (!seen_types.insert(type_name).second)
      return;
    if constexpr (Optional<Type>::value) {
      visit_type_catalog_providers<typename Optional<Type>::value_type>(visitor, seen_types);
    } else if constexpr (Sequence<Type>::value) {
      visit_type_catalog_providers<typename Sequence<Type>::value_type>(visitor, seen_types);
    } else if constexpr (Variant<Type>::value) {
      Variant<Type>::Visit([&]<class Alternative>() {
        visit_type_catalog_providers<Alternative>(visitor, seen_types);
      });
    } else if constexpr (ReflectedObject<Type> && !std::same_as<Type, std::string> &&
                         !std::same_as<Type, std::filesystem::path>) {
      auto field_visitor = [&]<class Owner, class Declaration>(const auto&) {
        /// Declared field type followed after visiting the field's own provider annotations.
        using Field = typename Declaration::member_type;
        contracts::visit_declaration_catalog_providers<Declaration>(visitor);
        visit_type_catalog_providers<Field>(visitor, seen_types);
      };
      frameworks::reflection::visit_owned_record_fields<Type>(field_visitor);
    }
  }
}
}  // namespace application_schema_detail

/// Bind a named event to the system member that publishes it.
template <class Composition, auto Member, class Event>
struct ApplicationEventIdentity final {
  /// Composition slot that establishes the event's owning system.
  using system_cell = ApplicationSystemCell<Composition, Member>;
  /// Stable publication owner derived from its composition name.
  static constexpr std::uint64_t system_id = system_cell::stable_id;
  static_assert(std::meta::has_identifier(^^Event),
                "application events require canonical declaration identifiers");
  /// Identity derived from the system name and the event declaration's identifier.
  static constexpr std::uint64_t event_id =
      application_stable_id(system_cell::name, std::meta::identifier_of(^^Event));
};

/// Check that the event occurs in the owning system's declared event variant.
template <class Composition, auto Member, class Event>
[[nodiscard]] consteval bool application_event_is_member() {
  /// Resolve the system whose variant defines valid event membership.
  using Cell = typename ApplicationEventIdentity<Composition, Member, Event>::system_cell;
  bool found = false;
  application_schema_detail::Variant<typename Cell::type::event_type>::Visit(
      [&]<class Candidate>() { found = found || std::same_as<Candidate, Event>; });
  return found;
}
/// Identify events explicitly annotated for publication to the browser.
template <class Event>
inline constexpr bool application_event_is_published =
    application_schema_detail::annotation_count<^^Event, contracts::reflection::Event>() != 0U;

/// Validate event membership, delivery policy and payload projection for a single publisher.
template <class Composition, auto Member, class Event>
struct ApplicationEventDescriptor final {
  /// Canonical source and event identity used by this delivery descriptor.
  using identity = ApplicationEventIdentity<Composition, Member, Event>;
  /// Composition slot whose event variant admits this payload.
  using system_cell = typename identity::system_cell;
  static_assert(application_event_is_member<Composition, Member, Event>(),
                "event must belong to the selected system event variant");
  static_assert(
      application_schema_detail::annotation_count<^^Event, contracts::reflection::Event>() == 1U,
      "event requires exactly one delivery annotation");
  /// Declared event policy read from the event type.
  static constexpr auto metadata =
      application_schema_detail::annotation_value<^^Event, contracts::reflection::Event>();
  /// Select delivery guarantees and whether state can be coalesced by revision.
  static constexpr auto delivery = metadata.delivery;
  static_assert(frameworks::reflection::enum_contains(delivery), "invalid event delivery");
  static_assert(application_schema_detail::runtime_boundary_projectable<Event>(),
                "event record contains an unsupported or unreflected reachable type");
  static_assert(
      delivery != contracts::reflection::EventDelivery::LatestState ||
          requires(const Event& event) {
            { event.snapshot.revision } -> std::same_as<const std::uint64_t&>;
          },
      "LatestState requires the canonical state snapshot revision");
  /// System routing key placed in the encoded event envelope.
  static constexpr auto system_id = identity::system_id;
  /// Event routing key distinguishing published variants within that system.
  static constexpr auto event_id = identity::event_id;

  /// Return the snapshot revision for replaceable state and zero for other delivery policies.
  [[nodiscard]] static constexpr std::uint64_t StateRevision(const Event& event) noexcept {
    if constexpr (delivery == contracts::reflection::EventDelivery::LatestState) {
      return event.snapshot.revision;
    }
    return 0U;
  }
};

namespace application_schema_detail {
/// Adapt a variant visitor to reach only events declared for browser publication.
template <class Composition, auto Member, class Visitor>
struct EventVisitor final {
  /// Borrow the downstream consumer for the current traversal.
  Visitor& visitor;

  /// Pass published event types, validated descriptors and metadata to the consumer.
  template <class Event>
  constexpr void operator()() const {
    if constexpr (application_event_is_published<Event>) {
      /// Descriptor tying the visited event to its owner and delivery semantics.
      using Identity = ApplicationEventDescriptor<Composition, Member, Event>;
      visitor.template operator()<Identity, Event>(Identity::metadata);
    }
  }
};
}  // namespace application_schema_detail

/// Expose a validated application endpoint, requiring compact by-value input and no reply for
/// interactions.
template <class SystemCell, std::meta::info Method>
struct ReflectedEndpoint final {
  static_assert(
      application_schema_detail::SupportedEndpointMethod<Method>,
      "annotated endpoint must be a public non-static method with zero or one by-value request and "
      "supported cv/noexcept qualifiers");
  /// Composition slot used to locate the endpoint receiver.
  using system_cell = SystemCell;
  /// Concrete system type on which this endpoint is invoked.
  using system_type = typename SystemCell::type;
  /// Direct pointer to the annotated member function.
  static constexpr auto method = &[:Method:];
  /// Method traits used to validate argument and result ownership.
  using signature = application_schema_detail::MethodSignature<Method>;
  /// Typed endpoint payload, or void for a parameterless intent.
  using request_type = typename signature::request_type;
  /// Logical reply type visible to the protocol, void for an interaction.
  using result_type = typename signature::result_type;
  /// Declared method spelling used in route identities and generated names.
  static constexpr std::string_view name = std::meta::identifier_of(Method);
  /// Nonzero routing identity derived from the system slot and method name.
  static constexpr std::uint64_t stable_id = application_stable_id(SystemCell::name, name);
  /// Select one-way compact delivery instead of correlated request dispatch.
  static constexpr bool interaction = application_schema_detail::is_interaction_method<Method>();
  /// Allow newer input to replace this interaction only when explicitly declared.
  static constexpr bool replaceable = [] consteval {
    if constexpr (interaction)
      return application_schema_detail::annotation_value<
                 Method, contracts::reflection::direct::InteractionEndpoint>()
          .replaceable;
    return false;
  }();
  static_assert(application_schema_detail::runtime_boundary_projectable<request_type>(),
                "annotated endpoint request contains an unsupported or unreflected reachable type");
  static_assert(application_schema_detail::runtime_boundary_projectable<result_type>(),
                "annotated endpoint result contains an unsupported or unreflected reachable type");
  static_assert(!interaction || frameworks::serialization::compact_shape<request_type> !=
                                    frameworks::serialization::CompactShape::Unsupported,
                "interaction request has no compact wire projection");
  static_assert(!interaction || (signature::has_request && std::is_void_v<result_type>),
                "InteractionEndpoint requires one typed request and no reply");
};

/// Enumerate and match the typed endpoints of a complete composition.
template <class... Endpoint>
struct ApplicationEndpointSurface final {
  /// Invoke the supplied type visitor once per endpoint in pack order.
  template <class Visitor>
  static constexpr void Visit(Visitor&& visitor) {
    (visitor.template operator()<Endpoint>(), ...);
  }

  /// Dispatch a stable ID only within the requested endpoint category. Return false when no route
  /// matches.
  template <bool Interaction, class Visitor>
  [[nodiscard]] static constexpr bool Match(const std::uint64_t id, Visitor&& visitor) {
    static_assert(HasUniqueStableIds(), "reflected endpoint identities collide");
    const auto match = [&]<class Candidate>() {
      if constexpr (Candidate::interaction == Interaction) {
        if (id == Candidate::stable_id) {
          visitor.template operator()<Candidate>();
          return true;
        }
      }
      return false;
    };
    return (match.template operator()<Endpoint>() || ...);
  }

  /// Number of reflected methods across both endpoint categories.
  static constexpr std::size_t count = sizeof...(Endpoint);

  /// Find one matching interaction by system and request type. Return reflected void on absence or
  /// ambiguity. The generator reports failures in the context of the visual producer.
  template <class Cell, class Request>
  [[nodiscard]] static consteval std::meta::info unique_interaction_type() {
    std::meta::info result = ^^void;
    std::size_t matches = 0U;
    const auto consider = [&](bool match, std::meta::info type) {
      if (!match)
        return;
      ++matches;
      result = type;
    };
    (consider(Endpoint::interaction && std::same_as<typename Endpoint::system_cell, Cell> &&
                  std::same_as<typename Endpoint::request_type, Request>,
              ^^Endpoint),
     ...);
    return matches == 1U ? result : ^^void;
  }
  /// Resolved interaction descriptor or void when a unique route cannot be determined.
  template <class Cell, class Request>
  using unique_interaction = typename[:unique_interaction_type<Cell, Request>():];

  /// Check that the endpoint set contains no zero or repeated routing identities.
  [[nodiscard]] static consteval bool HasUniqueStableIds() {
    constexpr std::array<std::uint64_t, count> values{Endpoint::stable_id...};
    for (std::size_t left = 0U; left < values.size(); ++left) {
      if (values[left] == 0U)
        return false;
      for (std::size_t right = left + 1U; right < values.size(); ++right)
        if (values[left] == values[right])
          return false;
    }
    return true;
  }
};

/// Assemble a typed endpoint pack from the annotated methods of each composition member.
template <class Composition>
[[nodiscard]] consteval std::meta::info endpoint_surface_info() {
  std::vector<std::meta::info> endpoints;
  template for (constexpr auto cell : application_system_members<Composition>) {
    /// System metadata paired with each method when specializing an endpoint descriptor.
    using SystemCell = ReflectedSystem<Composition, cell>;
    template for (constexpr auto method :
                  application_schema_detail::system_methods<typename SystemCell::type>.endpoints) {
      endpoints.push_back(^^ReflectedEndpoint<SystemCell, method>);
    }
  }
  return std::meta::substitute(^^ApplicationEndpointSurface, endpoints);
}
/// Materialize the endpoint set used by native dispatch and generated bindings.
template <class Composition>
using ApplicationIntentSurface = typename[:endpoint_surface_info<Composition>():];

namespace application_schema_detail {
/// Recognize a system exposing a settings snapshot member and a default factory.
template <class System>
concept SettingsSurfaceCarrier = requires {
  typename System::settings_surface;
  System::settings_surface::snapshot_member;
  System::settings_surface::defaults_factory;
};

/// Locate the single settings-owning system or reflect void if the composition has none or several.
template <class Composition>
[[nodiscard]] consteval std::meta::info settings_surface_system_info() {
  std::meta::info selected = ^^void;
  std::size_t count = 0U;
  template for (constexpr auto cell : application_system_members<Composition>) {
    /// Current composition member's system type checked for settings ownership.
    using System = typename ReflectedSystem<Composition, cell>::type;
    if constexpr (SettingsSurfaceCarrier<System>) {
      selected = ^^System;
      ++count;
    }
  }
  return count == 1U ? selected : ^^void;
}
/// Type of the uniquely selected settings owner, or void when selection fails.
template <class Composition>
using settings_surface_system = typename[:settings_surface_system_info<Composition>():];

/// Represent a system without a usable settings surface.
template <class System, bool = SettingsSurfaceCarrier<System>>
struct SettingsSurfaceDescriptor final {
  /// Use void to mark missing settings ownership.
  using settings_type = void;
};

/// Derive the settings and containing snapshot types from an owning system's member pointer.
template <class System>
struct SettingsSurfaceDescriptor<System, true> final {
  /// Native declaration providing the settings member and defaults factory.
  using surface = typename System::settings_surface;
  /// Record declaring the member selected by the settings surface.
  using snapshot_type = typename frameworks::reflection::MemberPointerOwner<
      std::remove_cv_t<decltype(surface::snapshot_member)>>::type;
  /// Type of the settings value stored in that snapshot.
  using settings_type =
      std::remove_reference_t<decltype(std::declval<snapshot_type&>().*surface::snapshot_member)>;
};
/// Resolve settings metadata from the unique owner within the composition.
template <class Composition>
using CompositionSettingsSurface = SettingsSurfaceDescriptor<settings_surface_system<Composition>>;
}  // namespace application_schema_detail

/// Verify unique ownership, a reflected settings record, matching defaults and the owner's logical
/// snapshot type.
template <class Composition>
[[nodiscard]] consteval bool application_settings_surface_is_valid() {
  /// Candidate settings owner, or void for ambiguous or absent ownership.
  using System = application_schema_detail::settings_surface_system<Composition>;
  if constexpr (std::same_as<System, void>) {
    return false;
  } else {
    /// Metadata pairing the selected settings record and its snapshot.
    using Descriptor = application_schema_detail::CompositionSettingsSurface<Composition>;
    /// Declaration whose factory must produce the exact settings type.
    using Surface = typename Descriptor::surface;
    /// Record checked for reflection support and compatible construction.
    using Settings = typename Descriptor::settings_type;
    /// Expected logical result of the owning system's snapshot method.
    using Snapshot = typename Descriptor::snapshot_type;
    if constexpr (!application_schema_detail::ReflectedObject<Settings> ||
                  !std::invocable<decltype(Surface::defaults_factory)> ||
                  !std::same_as<std::invoke_result_t<decltype(Surface::defaults_factory)>,
                                Settings>) {
      return false;
    } else {
      return std::same_as<
          typename application_schema_detail::SystemSnapshotDescriptor<System>::result_type,
          Snapshot>;
    }
  }
}

/// Enumerate the application boundary and derive browser metadata directly from the composition.
template <class Composition>
struct ApplicationSchema final {
  /// Settings record selected by the composition's declared owner.
  using settings_type =
      typename application_schema_detail::CompositionSettingsSurface<Composition>::settings_type;

  /// Visit systems declaring a visual projection after verifying their snapshot, borrowing and
  /// workspace request contracts.
  template <class Visitor>
  static constexpr void VisitVisualSources(Visitor&& visitor) {
    VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
      /// Native system checked for visual production capabilities.
      using System = typename SystemCell::type;
      if constexpr (SystemCell::produces_visual_source) {
        /// Declared mapping between the system snapshot and its image source.
        using Projection = typename System::visual_source;
        /// Snapshot contract against which the source projection is validated.
        using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
        static_assert(Projection::valid(), "malformed visual producer descriptor");
        static_assert(std::same_as<typename Projection::snapshot_type,
                                   typename Descriptor::native_result_type>,
                      "visual projection must name the system snapshot");
        static_assert(
            requires(const System& system) {
              { system.ObserveSource() } -> std::same_as<VisualSourceObservation>;
              {
                system.BorrowFrame()
              } -> std::same_as<frameworks::gpu::BorrowedImageProductReadView>;
              { system.BorrowWorkspace() } -> std::same_as<frameworks::gpu::BorrowedImageWorkspace>;
              {
                system.ObserveWorkspace()
              } -> std::same_as<frameworks::gpu::ImageWorkspaceObservation>;
            }, "visual producer must expose source observation and borrowed-product access");
        static_assert(
            requires(System& system, VisualWorkspaceRequest request) {
              { system.RequestWorkspace(std::move(request)) } -> std::same_as<void>;
            }, "visual producer must service workspace requests on its owner");
        visitor.template operator()<SystemCell, Snapshot, Projection>();
      }
    });
  }

  /// Visit the single registered producer of a given source kind, doing nothing for an unmatched
  /// kind.
  template <class Visitor>
  static constexpr void VisitVisualSource(PresentationSourceKind kind, Visitor&& visitor) {
    static_assert(VisualSourcesAreUnique(), "visual producer source kinds must be unique");
    VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
      if (kind == Projection::kind)
        visitor.template operator()<Cell, Projection>();
    });
  }

  /// Reject zero, out-of-range or repeated visual source kinds.
  [[nodiscard]] static consteval bool VisualSourcesAreUnique() {
    std::array<bool, presentation_source_metadata.size()> seen{};
    bool unique = true;
    VisitVisualSources([&]<class, std::meta::info, class Projection>() {
      constexpr auto index = static_cast<std::size_t>(Projection::kind);
      if (index == 0 || index >= seen.size() || seen[index]) {
        unique = false;
        return;
      }
      seen[index] = true;
    });
    return unique;
  }

  /// Count registered visual producers after establishing kind uniqueness.
  [[nodiscard]] static consteval std::size_t VisualSourceCount() {
    static_assert(VisualSourcesAreUnique(), "visual producer source kinds must be unique");
    std::size_t count = 0U;
    VisitVisualSources([&]<class, std::meta::info, class>() { ++count; });
    return count;
  }

  /// Visit each composition cell with its unique validated snapshot declaration.
  template <class Visitor>
  static constexpr void VisitSystems(Visitor&& visitor) {
    template for (constexpr auto cell : application_system_members<Composition>) {
      /// Typed composition slot passed to the system visitor.
      using SystemCell = ReflectedSystem<Composition, cell>;
      /// Resolve and validate the cell's sole snapshot method.
      using Descriptor =
          application_schema_detail::SystemSnapshotDescriptor<typename SystemCell::type>;
      visitor.template operator()<SystemCell, Descriptor::member>();
    }
  }

  /// Supply a default-constructed logical snapshot for every system without calling a live
  /// instance.
  template <class Visitor>
  static void VisitSnapshotDefaults(Visitor&& visitor) {
    VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
      /// Resolve the projected snapshot carried in the default catalog.
      using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
      /// Logical snapshot type required to support default initialization.
      using Value = typename Descriptor::result_type;
      static_assert(std::default_initializable<Value>,
                    "reflected snapshot must expose native defaults");
      visitor.template operator()<SystemCell, Value>(Value{});
    });
  }

  /// Sum declared snapshot payload allowances with checked arithmetic and enforce per-value and
  /// count ceilings.
  [[nodiscard]] static consteval std::size_t BootstrapPayloadBudget() {
    std::size_t bytes = 0U;
    std::size_t count = 0U;
    VisitSystems([&]<class, std::meta::info Snapshot>() {
      /// Source of the current system's byte contribution to the bootstrap bound.
      using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
      static_assert(Descriptor::byte_budget <= kMaxOutputValueBytes,
                    "snapshot exceeds output value admission ceiling");
      bytes = frameworks::serialization::implementation::detail::cbor_size_add(
          bytes, Descriptor::byte_budget);
      ++count;
    });
    if (count > kMaxSnapshotCount)
      throw "application snapshot count exceeds bootstrap capacity";
    return bytes;
  }

  /// Visit the full endpoint pack only after proving its route identities are distinct.
  template <class Visitor>
  static constexpr void VisitEndpoints(Visitor&& visitor) {
    static_assert(ApplicationIntentSurface<Composition>::HasUniqueStableIds(),
                  "reflected endpoint identities collide");
    ApplicationIntentSurface<Composition>::Visit(std::forward<Visitor>(visitor));
  }

  /// Traverse published alternatives of every system's required event variant.
  template <class Visitor>
  static constexpr void VisitEvents(Visitor&& visitor) {
    template for (constexpr auto cell : application_system_members<Composition>) {
      /// Identify the system member supplying the current event alternatives.
      using SystemCell = ReflectedSystem<Composition, cell>;
      static_assert(application_schema_detail::ReflectedEventVariant<typename SystemCell::type>,
                    "ordinary system event_type must be one reflected std::variant");
      application_schema_detail::Variant<typename SystemCell::type::event_type>::Visit(
          application_schema_detail::EventVisitor<Composition, SystemCell::pointer,
                                                  std::remove_reference_t<Visitor>>{visitor});
    }
  }

  /// Combine an endpoint's stable identity with the reflected field's name, policy and specialized
  /// roles.
  template <class Endpoint, class Declaration, class Policy>
  [[nodiscard]] static constexpr ApplicationRequestFieldFact RequestFieldFact(
      const Policy& policy) {
    constexpr bool file_dialog_identity = application_schema_detail::declaration_has_annotation<
        Declaration, contracts::reflection::direct::FileDialogFieldIdentity>();
    constexpr bool settings_update_values = application_schema_detail::declaration_has_annotation<
        Declaration, contracts::reflection::direct::SettingsUpdateValues>();
    return {
      .endpoint_id = Endpoint::stable_id,
      .stable_id = application_field_stable_id(Endpoint::stable_id, policy.member_name),
      .name = policy.member_name,
      .constraint = policy.constraint,
      .presentation = policy.presentation,
      .file_dialog_identity = file_dialog_identity,
      .settings_update_values = settings_update_values,
    };
  }

  /// Visit declared fields and endpoint-scoped facts for one typed request.
  template <class Endpoint, class Visitor>
  static constexpr void VisitRequestFields(Visitor&& visitor) {
    if constexpr (Endpoint::signature::has_request) {
      auto field_visitor = [&]<class Owner, class Declaration>(const auto& policy) {
        visitor.template operator()<Owner, Declaration>(
            RequestFieldFact<Endpoint, Declaration>(policy));
      };
      frameworks::reflection::visit_owned_record_fields<typename Endpoint::request_type>(
          field_visitor);
    }
  }

  /// Traverse request fields across all endpoints in schema order.
  template <class Visitor>
  static constexpr void VisitRequestFields(Visitor&& visitor) {
    VisitEndpoints([&]<class Endpoint>() { VisitRequestFields<Endpoint>(visitor); });
  }

  /// Report defaults for one request, validating the named representation of opaque relation
  /// storage.
  template <class Endpoint, class Visitor>
  static void VisitRequestDefaults(Visitor&& visitor) {
    if constexpr (Endpoint::signature::has_request) {
      /// Native request whose initialized fields supply the endpoint defaults.
      using Request = typename Endpoint::request_type;
      static_assert(std::default_initializable<Request>,
                    "reflected request must expose native defaults");
      const Request defaults{};
      auto field_visitor = [&]<class Owner, class Declaration>(const auto& policy) {
        /// Declared value type used when decoding an opaque request field.
        using Member = typename Declaration::member_type;
        const auto& owner = static_cast<const Owner&>(defaults);
        const auto fact = RequestFieldFact<Endpoint, Declaration>(policy);
        if constexpr (requires { Declaration::pointer; }) {
          visitor.template operator()<Owner, Declaration, Member>(fact,
                                                                  owner.*Declaration::pointer);
        } else {
          // Private relation storage exposes its one field only through its named wire representation.
          static_assert(frameworks::reflection::kOpaqueRelationStorage<Owner>);
          const auto encoded = frameworks::serialization::reflected_value(owner);
          const auto* fields =
              encoded ? std::get_if<wire::Value::Object>(&encoded->storage) : nullptr;
          Member value{};
          if (!fields || fields->size() != 1U || fields->front().first != fact.name ||
              !frameworks::serialization::decode_into(value, fields->front().second))
            throw std::logic_error("invalid opaque request default");
          visitor.template operator()<Owner, Declaration, Member>(fact, value);
        }
      };
      frameworks::reflection::visit_owned_record_fields<Request>(field_visitor);
    }
  }

  /// Enumerate default request values for the complete application endpoint set.
  template <class Visitor>
  static void VisitRequestDefaults(Visitor&& visitor) {
    VisitEndpoints([&]<class Endpoint>() { VisitRequestDefaults<Endpoint>(visitor); });
  }

  /// Obtain a new settings record from the validated owner's default factory.
  [[nodiscard]] static settings_type SettingsDefaults()
    requires(application_settings_surface_is_valid<Composition>())
  {
    /// Source of the composition-specific settings factory.
    using Surface =
        typename application_schema_detail::CompositionSettingsSurface<Composition>::surface;
    return Surface::defaults_factory();
  }

  /// Visit settings leaves and require a supported runtime projection for each declared storage
  /// type.
  template <class Visitor>
  static void VisitApplicationSettingsLeaves(Visitor&& visitor)
    requires(application_settings_surface_is_valid<Composition>())
  {
    contracts::visit_settings_leaves<settings_type>(
        [&]<class Owner, class Declaration, class Member>(const auto& fact) {
          static_assert(application_schema_detail::runtime_boundary_projectable<
                            typename Declaration::member_type>(),
                        "settings leaf contains a type unsupported by the runtime Rust projection");
          visitor.template operator()<Owner, Declaration, Member>(fact);
        });
  }

  /// Construct application defaults once for the traversal and visit their individual fields.
  template <class Visitor>
  static void VisitApplicationSettingsDefaults(Visitor&& visitor)
    requires(application_settings_surface_is_valid<Composition>())
  {
    const auto defaults = SettingsDefaults();
    VisitSettingsDefaults<settings_type>(defaults, std::forward<Visitor>(visitor));
  }

  /// Visit leaf defaults from the supplied settings instance using its native declaration order.
  template <class Settings, class Visitor>
  static void VisitSettingsDefaults(const Settings& defaults, Visitor&& visitor) {
    contracts::visit_settings_defaults(defaults, visitor);
  }

  /// Report catalog rows with stable identities, rejecting empty or duplicate keys and identity
  /// collisions.
  template <class Provider, class Visitor>
  static void VisitCatalogRows(Visitor&& visitor) {
    application_schema_detail::validate_catalog_provider<Provider>();
    /// Provider-declared type of each ordered catalog entry.
    using Row = typename Provider::row_type;
    constexpr std::string_view provider_identity = Provider::identity;
    if (provider_identity.empty())
      throw std::logic_error("catalog provider identity must not be empty");
    const std::uint64_t provider_id = application_stable_id(provider_identity);
    std::map<std::uint64_t, std::string> row_identities;
    std::set<std::string> row_keys;
    constexpr auto rows = Provider::rows;
    for (std::size_t index = 0U; index < rows.size(); ++index) {
      const Row& row = rows[index];
      const std::string_view key = Provider::row_key(row);
      if (key.empty())
        throw std::logic_error("catalog provider emitted an empty row key");
      if (!row_keys.emplace(key).second)
        throw std::logic_error("catalog provider emitted duplicate row key `" + std::string(key) +
                               "`");
      const std::uint64_t stable_id = application_stable_id(provider_identity, key);
      const auto [prior, inserted] = row_identities.emplace(stable_id, std::string(key));
      if (!inserted)
        throw std::logic_error("catalog row identity collision between `" + prior->second +
                               "` and `" + std::string(key) + "`");
      visitor.template operator()<Provider, Row>(
          ApplicationCatalogRowFact{
            .provider_id = provider_id,
            .stable_id = stable_id,
            .key = key,
            .index = index,
          },
          row);
    }
  }

  /// Visit distinct providers reachable through settings, snapshots, endpoints and events. Reject
  /// empty identities and conflicting names.
  template <class Visitor>
  static void VisitCatalogProviders(Visitor&& visitor) {
    std::set<std::string> seen_types;
    std::map<std::uint64_t, std::string> providers;
    auto visit_provider = [&]<class Provider>() {
      application_schema_detail::validate_catalog_provider<Provider>();
      /// Reflected row type included in the exported provider facts.
      using Row = typename Provider::row_type;
      static_assert(std::meta::has_identifier(^^Provider) && std::meta::has_identifier(^^Row),
                    "catalog providers and rows require canonical declaration identifiers");
      constexpr std::string_view name = std::meta::identifier_of(^^Provider);
      constexpr std::string_view identity = Provider::identity;
      constexpr std::string_view row_type = frameworks::reflection::type_name<Row>();
      if (identity.empty())
        throw std::logic_error("catalog provider identity must not be empty");
      const std::uint64_t stable_id = application_stable_id(identity);
      const auto [prior, inserted] = providers.emplace(stable_id, std::string(name));
      if (!inserted) {
        if (prior->second != name)
          throw std::logic_error("catalog provider identity collision between `" + prior->second +
                                 "` and `" + std::string(name) + "`");
        return;
      }
      visitor.template operator()<Provider, Row>(ApplicationCatalogProviderFact{
        .name = name,
        .identity = identity,
        .row_type = row_type,
        .stable_id = stable_id,
      });
    };
    const auto visit_type = [&]<class Type>() {
      application_schema_detail::visit_type_catalog_providers<Type>(visit_provider, seen_types);
    };
    static_assert(
        application_settings_surface_is_valid<Composition>(),
        "application settings and catalog APIs require exactly one valid settings surface");
    visit_type.template operator()<settings_type>();
    VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
      /// Source of the logical snapshot type searched for nested catalogs.
      using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
      visit_type.template operator()<typename Descriptor::result_type>();
    });
    VisitEndpoints([&]<class Endpoint>() {
      if constexpr (Endpoint::signature::has_request)
        visit_type.template operator()<typename Endpoint::request_type>();
      if constexpr (!std::is_void_v<typename Endpoint::result_type>)
        visit_type.template operator()<typename Endpoint::result_type>();
    });
    VisitEvents(
        [&]<class Identity, class Event>(const auto&) { visit_type.template operator()<Event>(); });
  }
};

/// Assign consecutive compact opcodes starting at zero to interactions in endpoint traversal order.
template <class Composition, class Visitor>
void visit_interaction_opcodes(Visitor&& visitor) {
  std::uint64_t opcode = 0U;
  ApplicationSchema<Composition>::VisitEndpoints([&]<class Endpoint>() {
    if constexpr (Endpoint::interaction)
      visitor.template operator()<Endpoint>(opcode++);
  });
}
}  // namespace mmltk::controller::browser
