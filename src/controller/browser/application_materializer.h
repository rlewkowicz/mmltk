#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <concepts>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <meta>
#include <span>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "schema/application_schema.h"
#include "schema/schema_fingerprint.h"
#include "client_record.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/visual_source.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "controller/presentation/abi/workspace_metadata.h"
#include "controller/presentation/visual/visual_source_reader.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller {
struct ApplicationSystems;
}  // namespace mmltk::controller

namespace mmltk::controller::browser {
/// Project transport fields and results at the boundary between schema declarations and system
/// methods.
namespace application_materializer_detail {
/// Convert a reflected object to a wire value and preserve the conversion error code on failure.
template <class Value>
[[nodiscard]] std::expected<wire::Value, wire::ErrorCode> reflected_value(const Value& value) {
  auto result = mmltk::frameworks::serialization::reflected_transport_value(value);
  if (!result)
    return std::unexpected(result.error().code);
  return std::move(*result);
}
/// Map stable field IDs to declaration order at compile time, rejecting missing, reordered,
/// duplicated or zero identities.
template <class Schema, class Endpoint>
inline constexpr auto kRequestIndex = [] consteval {
  /// Native endpoint input whose member order determines the field slots.
  using Request = typename Endpoint::request_type;
  constexpr auto names = frameworks::reflection::record_field_names<Request>();
  static_assert(names.size() <= kMaxIntentFields);
  std::array<std::uint64_t, names.size()> fields{};
  std::size_t ordinal = 0U;
  Schema::template VisitRequestFields<Endpoint>(
      [&]<class, class>(const ApplicationRequestFieldFact& fact) {
        if (ordinal == names.size() || fact.name != names[ordinal] || !fact.stable_id)
          throw "invalid request field identity or order";
        fields[ordinal++] = fact.stable_id;
      });
  if (ordinal != names.size())
    throw "incomplete request field projection";
  const frameworks::reflection::RecordFieldIndex<Request, std::uint64_t> index{fields};
  if (!index.unique())
    throw "duplicate request field identity";
  return index;
}();

/// Borrow supplied field values by ordinal. Reject unknown IDs and duplicate assignments before
/// decoding.
template <class Schema, class Endpoint>
[[nodiscard]] auto gather_request_fields(std::span<const IntentField> fields) {
  constexpr const auto& index = kRequestIndex<Schema, Endpoint>;
  frameworks::serialization::RecordMatches<typename Endpoint::request_type> matches{};
  for (const auto& field : fields) {
    const auto ordinal = index.find(field.field_id);
    if (!ordinal || !matches.capture(*ordinal, field.value))
      throw contracts::InvalidIntentError("intent contains an unknown or duplicate field");
  }
  return matches;
}

/// Decode a typed request after bounding each dynamic value. Report invalid fields or schema
/// mismatches as invalid intents.
template <class Schema, class Endpoint>
[[nodiscard]] typename Endpoint::request_type materialize_request(
    std::span<const IntentField> fields) {
  const auto matches = gather_request_fields<Schema, Endpoint>(fields);
  const auto invalid = [] {
    return contracts::InvalidIntentError(
        "intent fields do not satisfy the reflected request declaration");
  };
  for (const auto& field : fields) {
    if (!wire::dynamic_value_within_limits(field.value, {.max_bytes = kMaxIntentValueBytes,
                                                         .max_items = kMaxIntentValueItems,
                                                         .max_depth = kMaxIntentValueDepth}))
      throw invalid();
  }
  auto request =
      frameworks::serialization::decode_record_matches<typename Endpoint::request_type>(matches);
  if (!request)
    throw invalid();
  return std::move(*request);
}

/// Project the logical method result to a wire value or throw if encoding fails.
template <class Result>
[[nodiscard]] wire::Value encode_result(Result&& result) {
  auto encoded = reflected_value(
      static_cast<const ApplicationLogicalResultT<std::remove_cvref_t<Result>>&>(result));
  if (!encoded)
    throw std::runtime_error("intent result cannot be encoded");
  return std::move(*encoded);
}

/// Byte and item budgets for image metadata derived from the workspace graphics slot.
inline constexpr wire::Limits kGraphicsMetadataLimits{
  .max_bytes = presentation::detail::kWorkspaceMetadataByteCapacity,
  .max_items = presentation::detail::kWorkspaceMetadataByteCapacity};

/// Throw when the product itself cannot be projected, independently of the enclosing metadata
/// budget.
template <class Product>
void require_projectable_image_product(const Product& product) {
  if (!mmltk::frameworks::serialization::reflected_transport_value(product))
    throw std::runtime_error("workspace image metadata cannot be projected");
}

/// Encode borrowed product and optional source data into the image envelope. Distinguish projection
/// errors from capacity failures.
template <class Product>
void write_image_metadata(const WorkspaceImageMetadata& metadata, const Product& product,
                          const wire::Value* source, wire::ByteBuffer& bytes,
                          wire::Limits limits = kGraphicsMetadataLimits) {
  /// Access borrowed transport fields during one metadata encoding operation.
  namespace serial = mmltk::frameworks::serialization;
  std::array fields{serial::borrow_transport_value(metadata.product.value, product),
                    serial::BorrowedTransportValue{}};
  if (source)
    fields[1] = serial::borrow_transport_value(metadata.source.value().value, *source);
  const auto result =
      serial::encode_transport(metadata, bytes, limits, std::span{fields}.first(source ? 2U : 1U));
  if (!result) {
    require_projectable_image_product(product);
    if (!result.error().path.empty())
      throw std::runtime_error("workspace image envelope cannot be projected");
    throw std::runtime_error("workspace image metadata exceeds the graphics envelope");
  }
}
}  // namespace application_materializer_detail

/// Dispatch a versioned intent with nonzero correlation and return its correlated result or error.
/// The optional observer receives the matched route, including a wrong-kind interaction, or void
/// for an unknown ID.
template <class Composition, class Received = std::nullptr_t>
[[nodiscard]] IntentReply dispatch_intent(Composition& systems, const Intent& intent,
                                          Received&& received = nullptr) noexcept {
  /// Reflected method set used to resolve request IDs for this composition.
  using Surface = ApplicationIntentSurface<Composition>;
  IntentReply reply{.correlation = intent.correlation, .result = {}, .error = {}};
  try {
    const bool found = Surface::template Match<false>(intent.endpoint_id, [&]<class Endpoint>() {
      if constexpr (!std::same_as<Received, std::nullptr_t>)
        received.template operator()<Endpoint>();
      auto* system = systems.*Endpoint::system_cell::pointer;
      if (system == nullptr)
        throw contracts::UnavailableError("application system is unavailable");
      if (intent.protocol_version != kBrowserProtocolVersion || !intent.correlation)
        throw contracts::InvalidIntentError("invalid intent envelope");
      const auto invoke = [&](auto&&... arguments) {
        if constexpr (std::is_void_v<typename Endpoint::result_type>) {
          std::invoke(Endpoint::method, *system, std::forward<decltype(arguments)>(arguments)...);
          reply.result.emplace(wire::Value::Object{});
        } else {
          reply.result = application_materializer_detail::encode_result(std::invoke(
              Endpoint::method, *system, std::forward<decltype(arguments)>(arguments)...));
        }
      };
      if constexpr (Endpoint::signature::has_request) {
        invoke(application_materializer_detail::materialize_request<ApplicationSchema<Composition>,
                                                                    Endpoint>(intent.fields));
      } else {
        if (!intent.fields.empty())
          throw contracts::InvalidIntentError("parameterless intent contains fields");
        invoke();
      }
    });
    if (!found) {
      if constexpr (!std::same_as<Received, std::nullptr_t>) {
        // Wrong-kind requests retain the qualified interaction name in diagnostics.
        if (!Surface::template Match<true>(intent.endpoint_id, received))
          received.template operator()<void>();
      }
      throw contracts::InvalidIntentError("unknown intent endpoint");
    }
  } catch (...) {
    reply.result.reset();
    reply.error = map_current_exception();
  }
  return reply;
}
/// Separate malformed input from a well-formed interaction refused by the application.
enum class InteractionDispatchDisposition : std::uint8_t {
  /// The selected system completed the requested interaction.
  Accepted,
  /// The version, endpoint or compact payload failed protocol validation.
  ProtocolInvalid,
  /// A matched system was unavailable or raised an error during execution.
  ApplicationRejected,
};

/// Return enough routing and failure information for the host to decide whether the peer may
/// continue.
struct InteractionDispatchResult final {
  /// Dispatch outcome, defaulting to invalid until the protocol and invocation are resolved.
  InteractionDispatchDisposition disposition = InteractionDispatchDisposition::ProtocolInvalid;
  /// Stable destination ID supplied in the incoming interaction.
  std::uint64_t endpoint_id = 0U;
  /// Static endpoint label populated only after a successful route match.
  std::string_view endpoint_name{};
  /// Generation reported by systems that expose one after successful input, otherwise zero.
  std::uint64_t generation = 0U;
  /// Mark workspace mouse input whose rejection can break input continuity.
  bool essential_input = false;
  /// Mapped cause of a system-level rejection.
  std::optional<ApplicationErrorRecord> error{};
};

/// Validate a borrowed compact interaction and invoke its typed endpoint. Return a classified
/// result without propagating exceptions.
template <class Composition>
[[nodiscard]] InteractionDispatchResult dispatch_interaction(
    Composition& systems, const InteractionView interaction) noexcept {
  InteractionDispatchResult result{.endpoint_id = interaction.Get<&Interaction::endpoint_id>()};
  try {
    if (interaction.Get<&Interaction::protocol_version>() != kBrowserProtocolVersion)
      return result;
    (void)ApplicationIntentSurface<Composition>::template Match<true>(
        result.endpoint_id, [&]<class Endpoint>() {
          result.endpoint_name = Endpoint::name;
          result.essential_input = std::same_as<typename Endpoint::request_type, WorkspaceMouse>;
          typename Endpoint::request_type request{};
          if (!mmltk::frameworks::serialization::decode_compact_into(
                  request, interaction.Get<&Interaction::value>(),
                  {.max_bytes = kMaxIntentValueBytes,
                   .max_items = kMaxIntentValueItems,
                   .max_depth = kMaxIntentValueDepth})) {
            return;
          }
          try {
            auto* system = systems.*Endpoint::system_cell::pointer;
            if (system == nullptr)
              throw mmltk::controller::contracts::UnavailableError(
                  "application system is unavailable");
            std::invoke(Endpoint::method, *system, std::move(request));
            if constexpr (requires { system->LastInteractionGeneration(); })
              result.generation = system->LastInteractionGeneration();
            result.disposition = InteractionDispatchDisposition::Accepted;
          } catch (...) {
            result.disposition = InteractionDispatchDisposition::ApplicationRejected;
            result.error = map_current_exception();
          }
        });
  } catch (...) {
    return result;
  }
  return result;
}

/// Dispatch an owned record through a temporary borrowed view without copying its payload.
template <class Composition>
[[nodiscard]] InteractionDispatchResult dispatch_interaction(
    Composition& systems, const Interaction& interaction) noexcept {
  return dispatch_interaction(systems, InteractionView{interaction});
}

/// Capture each installed system in schema order and pair its projected snapshot with the stable
/// system ID. Encoding failures throw.
template <class Composition>
[[nodiscard]] std::vector<SystemSnapshot> encode_application_snapshots(const Composition& systems) {
  std::vector<SystemSnapshot> snapshots;
  snapshots.reserve(kMaxSnapshotCount);
  ApplicationSchema<Composition>::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
    auto* system = systems.*SystemCell::pointer;
    if (system == nullptr)
      return;
    /// Resolve the system snapshot method and logical return type from the reflected declaration.
    using Descriptor = application_schema_detail::SnapshotDescriptor<Snapshot>;
    const typename Descriptor::result_type snapshot = std::invoke(Descriptor::method, *system);
    auto value = application_materializer_detail::reflected_value(snapshot);
    if (!value)
      throw std::runtime_error("system snapshot cannot be encoded");
    snapshots.push_back({.system_id = SystemCell::stable_id, .value = std::move(*value)});
  });
  return snapshots;
}

/// Project a typed event together with its stable route, delivery policy and state revision. Throw
/// if projection fails.
template <auto Member, class Event, class Composition = mmltk::controller::ApplicationSystems>
[[nodiscard]] SystemEvent encode_system_event(const Event& event) {
  /// Derive event identity and delivery semantics from the declaring system member.
  using Descriptor = ApplicationEventDescriptor<Composition, Member, Event>;
  auto value = application_materializer_detail::reflected_value(event);
  if (!value)
    throw std::runtime_error("system event cannot be encoded");
  return {.system_id = Descriptor::system_id,
          .event_id = Descriptor::event_id,
          .delivery = Descriptor::delivery,
          .state_revision = Descriptor::StateRevision(event),
          .value = std::move(*value)};
}

/// Bind readers to borrowed visual systems in schema order. Missing systems fail construction. Keep
/// the systems alive while using the readers.
template <class Composition>
[[nodiscard]] auto materialize_visual_source_readers(const Composition& systems) {
  /// Enumerate the composition's visual sources and resolve optional input metadata identities.
  using Schema = ApplicationSchema<Composition>;
  std::array<VisualSourceReader, Schema::VisualSourceCount()> readers{};
  std::size_t index = 0U;
  Schema::VisitVisualSources([&]<class Cell, std::meta::info Snapshot, class Projection>() {
    auto* system = systems.*Cell::pointer;
    if (system == nullptr)
      throw std::logic_error("visual source is unavailable during application construction");
    readers[index++] = {
      .source = Projection::identity,
      .observe = [system] { return std::as_const(*system).ObserveSource(); },
      .borrow = [system] { return system->BorrowFrame(); },
      .observe_workspace = [system] { return system->ObserveWorkspace(); },
      .borrow_workspace = [system] { return system->BorrowWorkspace(); },
      .request_workspace =
          [system](VisualWorkspaceRequest request) {
            system->RequestWorkspace(std::move(request));
          },
      .image_metadata =
          [system](const VisualSourceObservation& observation, wire::ByteBuffer& bytes) {
            /// Concrete product representation whose frame must match the observation being
            /// encoded.
            using ProductSnapshot = typename Projection::image_type;
            bytes.clear();
            if (!observation.valid())
              return false;
            const auto& frame = observation.frame;
            const auto write = [&](const ProductSnapshot& product,
                                   const std::shared_ptr<const wire::Value>& source = {}) {
              if (product.frame != frame)
                return false;
              WorkspaceImageMetadata metadata{
                .schema_fingerprint = application_schema_fingerprint<Composition>().words,
                .frame = frame,
                .product = {.system_id = Cell::stable_id}};
              if constexpr (Projection::kind == PresentationSourceKind::Upscale) {
                if (source) {
                  Schema::VisitVisualSource(
                      product.input.source.kind, [&]<class SourceCell, class>() {
                        metadata.source = SystemSnapshot{.system_id = SourceCell::stable_id};
                      });
                }
                if (!metadata.source) {
                  application_materializer_detail::require_projectable_image_product(product);
                  return false;
                }
              }
              application_materializer_detail::write_image_metadata(metadata, product, source.get(),
                                                                    bytes);
              return true;
            };
            if constexpr (requires { system->VisitImageMetadata(observation, write); }) {
              return system->VisitImageMetadata(observation, write);
            } else if constexpr (
                requires { system->VisitImageMetadata(frame, write); } ||
                requires { system->ImageSnapshot(frame); }) {
              if (std::as_const(*system).ObserveSource() != observation)
                return false;
              if constexpr (requires { system->VisitImageMetadata(frame, write); }) {
                return system->VisitImageMetadata(frame, write);
              } else {
                const auto retained = system->ImageSnapshot(frame);
                return retained && write(*retained);
              }
            } else {
              const auto snapshot = std::invoke(&[:Snapshot:], *system);
              return Projection::Observe(snapshot) == observation &&
                     write(Projection::ImageOf(snapshot));
            }
          },
    };
  });
  return readers;
}

/// Pair the schema fingerprint with snapshots of installed systems for the start of a peer session.
template <class Composition>
[[nodiscard]] Bootstrap materialize_bootstrap(const Composition& systems) {
  return {.schema_fingerprint = application_schema_fingerprint<Composition>().words,
          .snapshots = encode_application_snapshots(systems)};
}
}  // namespace mmltk::controller::browser
