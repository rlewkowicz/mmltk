#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "controller/contracts/application_boundary.h"
#include "controller/application_systems.h"
#include "controller/contracts/artifact.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "controller/contracts/workflow/source_selection.h"
#include "controller/contracts/workflow/workflows.h"
#include "controller/browser/bindings/binding_writer.h"
#include "controller/browser/schema/application_schema.h"
#include "controller/browser/schema/schema_fingerprint.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/browser/schema/system_members.h"
#include "controller/browser/bindings/projections/settings_access_emitter.h"
#include "controller/browser/bindings/workspace_abi_emitter.h"
#include "controller/browser/application_materializer.h"
#include "controller/browser/bindings/outer_routing_emitter.h"
#include "controller/browser/bindings/record_emitter.h"
#include "controller/browser/bindings/projections/visual_emitter.h"
#include "controller/browser/application_event_publisher.h"
#include "annotation_wire_fixture.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <span>
#include <string_view>
#include <vector>
#include <cctype>
#include <concepts>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <inplace_vector>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <meta>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include "common/types/container_shape.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/models/rfdetr/contract/evaluation_metrics.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/train_recipe.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/presentation/abi/workspace_frame_signal.h"
#include "controller/presentation/abi/workspace_surface_import_abi.h"
#include "controller/services/file_dialog/file_dialog_catalog.h"
#include "controller/presentation/presentation_system.h"
#include "controller/presentation/tests/support/allocation_tracking.h"
#include "controller/subsystems/annotation/annotation_system.h"
#include "controller/subsystems/explore/explore_system.h"
#include "controller/subsystems/upscale/upscale_system.h"
#include "controller/subsystems/system/dataset_system.h"
#include "controller/subsystems/system/prediction/predict_system.h"
#include "controller/subsystems/train/training_system.h"
#include "controller/subsystems/validate/validation_types.h"
#include "controller/subsystems/live/live_system.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_source_projection.h"
#include "frameworks/serialization/reflected_cbor.h"
#include "frameworks/serialization/reflected_json.h"

namespace {
namespace app = mmltk::controller;
namespace reflect = mmltk::frameworks::reflection;
namespace serial = mmltk::frameworks::serialization;
namespace rf = mmltk::backend::models::rfdetr;
namespace policies = mmltk::controller::contracts::reflection;
}  // namespace

namespace mmltk::controller::browser::relation_audit_test {
struct OrphanProvider final {
  [[nodiscard]] static consteval bool valid() noexcept { return true; }
};

struct FirstProvider final {
  [[nodiscard]] static consteval bool valid() noexcept { return true; }
};

struct SecondProvider final {
  [[nodiscard]] static consteval bool valid() noexcept { return true; }
};

struct InvalidDestinationProvider final {
  [[nodiscard]] static consteval bool valid() noexcept { return true; }
};

class[[= reflect::OpaqueRelationStorage{}]] OverrideState {
public:
  constexpr OverrideState() noexcept = default;

  constexpr explicit OverrideState(std::uint16_t value) noexcept : mask(value) {}

  constexpr bool operator==(const OverrideState&) const noexcept = default;

private:
  MMLTK_MAXIMUM(std::uint16_t, 1U) std::uint16_t mask = 0U;
};

struct Row final {
  std::uint16_t value = 0U;
};

struct OrphanSettings final {
  OverrideState overrides;
};

struct MultipleClaimSettings final {
  MMLTK_CATALOG(FirstProvider) std::uint16_t first = 0U;
  MMLTK_CATALOG(SecondProvider) std::uint16_t second = 0U;
  std::uint16_t value = 0U;
  OverrideState overrides;
};

struct InvalidDestinationSettings final {
  MMLTK_CATALOG(InvalidDestinationProvider) std::uint16_t selector = 0U;
  [[= policies::PersistenceMetadata{}]] std::uint16_t persisted = 0U;
  OverrideState overrides;
};

struct RecipeScopes final {
  rf::TrainRecipeSettings global;
  rf::TrainRecipeSettings model;
};
MMLTK_REFLECT_FIELDS(RecipeScopes)
MMLTK_REFLECT_FIELDS(OverrideState)
MMLTK_REFLECT_FIELDS(Row)
MMLTK_REFLECT_FIELDS(OrphanSettings)
MMLTK_REFLECT_FIELDS(MultipleClaimSettings)
MMLTK_REFLECT_FIELDS(InvalidDestinationSettings)

template <class Settings, auto Selector, auto Destination>
struct RelationFixture
    : reflect::StaticMemberRelation<
          Row, Settings, 1U,
          reflect::MemberRelationEntry<reflect::member_path<&Row::value>, Destination>> {
  using override_state_type = OverrideState;
  inline static constexpr auto source_selector = reflect::member_path<&Row::value>;
  inline static constexpr auto destination_selector = Selector;
  inline static constexpr auto destination_override_state =
      reflect::member_path<&Settings::overrides>;
  inline static constexpr std::uint16_t valid_bits = 1U;

  [[nodiscard]] static consteval bool audit() { return RelationFixture::valid(); }
};
}  // namespace mmltk::controller::browser::relation_audit_test

namespace mmltk::frameworks::reflection {
template <>
struct catalog_provider_relation<app::browser::relation_audit_test::FirstProvider>
    : app::browser::relation_audit_test::RelationFixture<
          app::browser::relation_audit_test::MultipleClaimSettings,
          member_path<&app::browser::relation_audit_test::MultipleClaimSettings::first>,
          member_path<&app::browser::relation_audit_test::MultipleClaimSettings::value>> {};

template <>
struct catalog_provider_relation<app::browser::relation_audit_test::SecondProvider>
    : app::browser::relation_audit_test::RelationFixture<
          app::browser::relation_audit_test::MultipleClaimSettings,
          member_path<&app::browser::relation_audit_test::MultipleClaimSettings::second>,
          member_path<&app::browser::relation_audit_test::MultipleClaimSettings::value>> {};

// CLEANUP-IGNORE: Each specialization installs a distinct provider selector and malformed relation topology.
template <>
struct catalog_provider_relation<app::browser::relation_audit_test::InvalidDestinationProvider>
    : app::browser::relation_audit_test::RelationFixture<
          app::browser::relation_audit_test::InvalidDestinationSettings,
          member_path<&app::browser::relation_audit_test::InvalidDestinationSettings::selector>,
          member_path<&app::browser::relation_audit_test::InvalidDestinationSettings::persisted>> {
};
}  // namespace mmltk::frameworks::reflection

namespace mmltk::controller::browser {
namespace {
constexpr char tags[] = "[controller][browser][reflection]";
enum class IntegrationPolicyBaseline : std::uint8_t {
  Command[[= contracts::IntegrationCommandDirection{false, false, false}]] = 7U,
};
enum class IntegrationPolicyUnchanged : std::uint8_t {
  Command[[= contracts::IntegrationCommandDirection{false, false, false}]] = 7U,
};
enum class IntegrationPolicyServer : std::uint8_t {
  Command[[= contracts::IntegrationCommandDirection{true, false, false}]] = 7U,
};
enum class IntegrationPolicyReadGeneration : std::uint8_t {
  Command[[= contracts::IntegrationCommandDirection{false, true, false}]] = 7U,
};
enum class IntegrationPolicyCompiledIndex : std::uint8_t {
  Command[[= contracts::IntegrationCommandDirection{false, false, true}]] = 7U,
};
enum class IntegrationPolicyRenamed : std::uint8_t {
  Renamed[[= contracts::IntegrationCommandDirection{false, false, false}]] = 7U,
};
enum class IntegrationPolicyReassigned : std::uint8_t {
  Command[[= contracts::IntegrationCommandDirection{false, false, false}]] = 8U,
};
static_assert(!contracts::settings_relations_are_valid<relation_audit_test::OrphanSettings>());
static_assert(
    !contracts::settings_relations_are_valid<relation_audit_test::MultipleClaimSettings>());
static_assert(
    !contracts::settings_relations_are_valid<relation_audit_test::InvalidDestinationSettings>());
static_assert(contracts::settings_relations_are_valid<contracts::GuiSettingsState>());

struct Increment final {
  MMLTK_MINIMUM_VALUE(std::int32_t{1}) std::int32_t amount = 1;
};

struct CounterSnapshot final {
  std::int32_t value = 0;
};

struct MMLTK_EVENT(Transient) CounterChanged final {
  std::int32_t value = 0;
};
MMLTK_REFLECT_FIELDS(Increment)
MMLTK_REFLECT_FIELDS(CounterSnapshot)
MMLTK_REFLECT_FIELDS(CounterChanged)

[[nodiscard]] Interaction counter_interaction(const std::uint64_t endpoint_id,
                                              const std::int32_t amount) {
  wire::ByteBuffer bytes(64U);
  serial::FixedCborEncoder writer(bytes);
  REQUIRE(serial::encode_compact(writer, Increment{.amount = amount}));
  bytes.resize(writer.size());
  return {.endpoint_id = endpoint_id, .value = std::move(bytes)};
}
enum class DiscoveryMode : std::uint8_t {
  Ready,
  Complete,
};
MMLTK_REFLECT_ENUM(DiscoveryMode)
static_assert(reflect::enum_values_match_positions<DiscoveryMode>());
enum class NegativePosition : int {
  First = -1,
  Second = 0
};
enum class SparsePosition : unsigned {
  First = 0,
  Second = 2
};
enum class AliasedPosition : unsigned {
  First = 0,
  Second = 0
};
enum class PermutedPosition : unsigned {
  First = 1,
  Second = 0
};
MMLTK_REFLECT_ENUM(NegativePosition)
MMLTK_REFLECT_ENUM(SparsePosition)
MMLTK_REFLECT_ENUM(AliasedPosition)
MMLTK_REFLECT_ENUM(PermutedPosition)
static_assert(!reflect::enum_values_match_positions<NegativePosition>());
static_assert(!reflect::enum_values_match_positions<SparsePosition>());
static_assert(!reflect::enum_values_match_positions<AliasedPosition>());
static_assert(!reflect::enum_values_match_positions<PermutedPosition>());
static_assert(reflect::enum_contains(SparsePosition::Second));

struct DiscoveryLeaf final {
  DiscoveryMode mode = DiscoveryMode::Ready;
  std::vector<std::uint32_t> samples;
};

struct DiscoveryEnvelope final {
  std::optional<DiscoveryLeaf> value;
};
MMLTK_REFLECT_FIELDS(DiscoveryLeaf)
MMLTK_REFLECT_FIELDS(DiscoveryEnvelope)

struct UnreflectedReachable final {
  std::uint32_t value = 0U;
};

class InvalidAritySystem final {
public:
  MMLTK_INTENT std::int32_t Invalid(Increment, Increment) { return 0; }
};

class AnnotationEligibilityExamples final {
  MMLTK_INTENT void PrivateEndpoint() {}

public:
  MMLTK_INTENT std::int32_t ValidEndpoint(Increment) { return 0; }

  MMLTK_INTENT void BorrowedRequest(const Increment&) {}

  MMLTK_INTENT const Increment& BorrowedResult() const;

  MMLTK_INTENT void VolatileEndpoint() volatile {}

  MMLTK_INTENT void RefEndpoint() && {}

  [[nodiscard]] static consteval bool private_eligible() {
    return application_schema_detail::system_method_eligible<
        ^^AnnotationEligibilityExamples::PrivateEndpoint>();
  }

  MMLTK_INTENT static std::int32_t StaticEndpoint(Increment) { return 0; }

  MMLTK_SNAPSHOT(256U) CounterSnapshot ValidSnapshot() const { return {}; }

  MMLTK_SNAPSHOT(256U) CounterSnapshot RefQualifiedSnapshot() const& { return {}; }

  MMLTK_SNAPSHOT(256U) static CounterSnapshot StaticSnapshot() { return {}; }

  MMLTK_SNAPSHOT() CounterSnapshot MissingBudget() const { return {}; }

  MMLTK_INTENT MMLTK_INTERACTION() void Ambiguous(Increment) {}
};

struct DuplicateSnapshotSystem final {
  MMLTK_SNAPSHOT(256U) CounterSnapshot First() const { return {}; }

  MMLTK_SNAPSHOT(256U) CounterSnapshot Second() { return {}; }
};

struct OverloadedSystem final {
  MMLTK_INTENT void Apply() {}

  MMLTK_INTENT void Apply(Increment) {}
};

struct OverloadedComposition final {
  OverloadedSystem* system = nullptr;
};

struct IncompatibleUnitField final {
  MMLTK_UNIT_FLOAT std::uint32_t count = 0U;
};
MMLTK_REFLECT_FIELDS(IncompatibleUnitField)

class CounterSystem final {
public:
  using event_type = std::variant<CounterChanged>;

  MMLTK_INTENT std::int32_t IncrementBy(Increment request) {
    value_ += request.amount;
    return value_;
  }

  MMLTK_INTERACTION() void Replace(Increment request) {
    if (request.amount == 13)
      throw contracts::FailedError("counter replacement failed");
    value_ = request.amount;
  }

  MMLTK_SNAPSHOT(256U) [[nodiscard]] CounterSnapshot snapshot() const noexcept {
    return {.value = value_};
  }

private:
  std::int32_t value_ = 0;
};

struct TestSystems final {
  CounterSystem* counter = nullptr;
};

struct TestSettings final {
  std::uint32_t limit = 7U;
};

struct TestSettingsSnapshot final {
  TestSettings settings{};
};

struct OtherSettingsSnapshot final {
  TestSettings settings{};
};

struct QualifiedSettingsSnapshot final {
  const TestSettings settings{};
};
MMLTK_REFLECT_FIELDS(QualifiedSettingsSnapshot)

struct MMLTK_EVENT(Critical) TestSettingsChanged final {
  TestSettingsSnapshot snapshot{};
};
MMLTK_REFLECT_FIELDS(TestSettings)
MMLTK_REFLECT_FIELDS(TestSettingsSnapshot)
MMLTK_REFLECT_FIELDS(OtherSettingsSnapshot)
MMLTK_REFLECT_FIELDS(TestSettingsChanged)

[[nodiscard]] TestSettings default_test_settings() {
  return {};
}

[[nodiscard]] std::uint32_t wrong_test_settings_factory() {
  return 0U;
}

class TestSettingsSystem final {
public:
  using event_type = std::variant<TestSettingsChanged>;
  using settings_surface = SettingsSurface<&TestSettingsSnapshot::settings, &default_test_settings>;

  MMLTK_SNAPSHOT(256U) [[nodiscard]] TestSettingsSnapshot snapshot() const noexcept { return {}; }
};

class WrongOwnerSettingsSystem final {
public:
  using event_type = std::variant<TestSettingsChanged>;
  using settings_surface =
      SettingsSurface<&OtherSettingsSnapshot::settings, &default_test_settings>;

  MMLTK_SNAPSHOT(256U) [[nodiscard]] TestSettingsSnapshot snapshot() const noexcept { return {}; }
};

class WrongFactorySettingsSystem final {
public:
  using event_type = std::variant<TestSettingsChanged>;
  using settings_surface =
      SettingsSurface<&TestSettingsSnapshot::settings, &wrong_test_settings_factory>;

  MMLTK_SNAPSHOT(256U) [[nodiscard]] TestSettingsSnapshot snapshot() const noexcept { return {}; }
};

struct QualifiedSettingsSystem final {
  using settings_surface =
      SettingsSurface<&QualifiedSettingsSnapshot::settings, &default_test_settings>;

  MMLTK_SNAPSHOT(256U) [[nodiscard]] QualifiedSettingsSnapshot snapshot() const noexcept {
    return {};
  }
};

struct QualifiedSettingsSystems final {
  QualifiedSettingsSystem* settings = nullptr;
};

struct TestSettingsSystems final {
  TestSettingsSystem* settings = nullptr;
  CounterSystem* counter = nullptr;
};

struct TwoSettingsSystems final {
  TestSettingsSystem* first = nullptr;
  TestSettingsSystem* second = nullptr;
};

struct WrongOwnerSystems final {
  WrongOwnerSettingsSystem* settings = nullptr;
};

struct WrongFactorySystems final {
  WrongFactorySettingsSystem* settings = nullptr;
};

struct SyntheticRequest final {
  std::uint32_t value = 0U;
  MMLTK_UNIT_FLOAT float confidence = 0.25F;
};

struct SyntheticSnapshot final {
  std::uint32_t value = 0U;
};

struct MMLTK_EVENT(Transient) SyntheticChanged final {
  std::uint32_t value = 0U;
};
MMLTK_REFLECT_FIELDS(SyntheticRequest)
MMLTK_REFLECT_FIELDS(SyntheticSnapshot)
MMLTK_REFLECT_FIELDS(SyntheticChanged)

class AdditionalSyntheticSystem final {
public:
  using event_type = std::variant<SyntheticChanged>;

  MMLTK_INTENT std::uint32_t Apply(SyntheticRequest request) { return request.value; }

  MMLTK_INTENT [[nodiscard]] float Confidence(SyntheticRequest request) const noexcept {
    return request.confidence;
  }

  MMLTK_INTERACTION(.replaceable = true) void Observe(SyntheticRequest) {}

  MMLTK_SNAPSHOT(256U) [[nodiscard]] SyntheticSnapshot snapshot() const noexcept { return {}; }
};

struct OptionalAmount final {
  std::optional<std::uint32_t> amount = 3U;
};

struct EmptyRequest final {};

struct LogicalReceipt {
  MMLTK_MAXIMUM(std::uint32_t, 9U) std::uint32_t amount {};
};

struct NativeReceipt final : LogicalReceipt {
  using control_type = LogicalReceipt;
  bool private_fact = true;
};
MMLTK_REFLECT_FIELDS(OptionalAmount)
MMLTK_REFLECT_FIELDS(EmptyRequest)
MMLTK_REFLECT_FIELDS(LogicalReceipt)

struct CommandSystem final {
  unsigned calls = 0U;

  MMLTK_INTENT void Clear() { ++calls; }

  MMLTK_INTENT void Reset(EmptyRequest) { ++calls; }

  MMLTK_INTENT NativeReceipt Apply(OptionalAmount request) {
    ++calls;
    if (!request.amount)
      throw contracts::BusyError("amount unavailable");
    return {{*request.amount}};
  }
};

struct CommandComposition final {
  CommandSystem* commands{};
};

struct ChangedTestSettingsSystems final {
  TestSettingsSystem* settings = nullptr;
  CounterSystem* counter = nullptr;
  AdditionalSyntheticSystem* additional = nullptr;
};

struct RoutingSystems final {
  CounterSystem* counter = nullptr;
  AdditionalSyntheticSystem* additional = nullptr;
};

template <class Second>
struct SnapshotReplySystem final {
  using event_type = std::variant<CounterChanged>;

  MMLTK_INTENT CounterSnapshot Start() { return {}; }

  MMLTK_INTENT Second Stop() { return {}; }

  MMLTK_SNAPSHOT(256U) [[nodiscard]] CounterSnapshot snapshot() const noexcept { return {}; }
};

struct MixedReceiptSystem final {
  using event_type = std::variant<CounterChanged>;

  MMLTK_INTENT NativeReceipt Start(Increment) noexcept { return {}; }

  MMLTK_INTENT LogicalReceipt Inspect() const { return {}; }

  MMLTK_INTENT NativeReceipt Query(Increment) const { return {}; }

  MMLTK_SNAPSHOT(256U) NativeReceipt snapshot() noexcept { return {}; }
};

struct ReplySystems final {
  SnapshotReplySystem<CounterSnapshot>* homogeneous = nullptr;
  SnapshotReplySystem<std::uint32_t>* mixed = nullptr;
  MixedReceiptSystem* receipts = nullptr;
};

struct SyntheticVisualOperation final {
  std::uint64_t revision = 0U;
  std::uint64_t alternate = 0U;
};

struct SyntheticVisualSnapshot final {
  SyntheticVisualOperation operation{};
  VisualFrame product{};
  MMLTK_MAX_BYTES(4096U) std::string detail {};
};

struct UnreflectedVisualOperation final {
  std::uint64_t revision = 0U;
};

struct UnreflectedNestedVisualSnapshot final {
  UnreflectedVisualOperation operation{};
  VisualFrame product{};
};
MMLTK_REFLECT_FIELDS(SyntheticVisualOperation)
MMLTK_REFLECT_FIELDS(SyntheticVisualSnapshot)
MMLTK_REFLECT_FIELDS(UnreflectedNestedVisualSnapshot)

struct SyntheticVisualReads {
  mutable std::size_t observations{}, snapshot_calls{};

  [[nodiscard]] auto CopySnapshot(this const auto& producer) {
    ++producer.snapshot_calls;
    return producer.state;
  }

  [[nodiscard]] VisualSourceObservation ObserveSource(this const auto& producer) {
    using Projection = typename std::remove_cvref_t<decltype(producer)>::visual_source;
    ++producer.observations;
    return Projection::Observe(producer.state);
  }

  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const {
    return {};
  }

  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const {
    return {};
  }

  [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const {
    return {};
  }

  void RequestWorkspace(VisualWorkspaceRequest) {}
};

template <PresentationSourceKind Kind,
          auto Revision = reflect::member_path<&SyntheticVisualSnapshot::operation,
                                               &SyntheticVisualOperation::revision>,
          class Image = VisualImageMetadata>
class SyntheticVisualSystem final : public SyntheticVisualReads {
public:
  using event_type = std::variant<SyntheticChanged>;
  using visual_source =
      VisualSourceProjection<SyntheticVisualSnapshot, Kind,
                             reflect::member_path<&SyntheticVisualSnapshot::product>, Revision,
                             Image>;

  MMLTK_INTENT std::uint32_t Apply(SyntheticRequest request) { return request.value; }

  MMLTK_SNAPSHOT(64U * 1024U) [[nodiscard]] SyntheticVisualSnapshot snapshot() const {
    return CopySnapshot();
  }

  SyntheticVisualSnapshot state{.operation = {.revision = 91U},
                                .product = visual_frame({Kind, 1U}, {12U, 8U}, 7U)};
};

struct SyntheticDerivedSnapshot final {
  std::uint64_t revision = 1U;
  VisualFrame frame{};
  VisualFrame input{};
};
MMLTK_REFLECT_FIELDS(SyntheticDerivedSnapshot)

class SyntheticDerivedSystem final : public SyntheticVisualReads {
public:
  using event_type = std::variant<SyntheticChanged>;
  using visual_source =
      VisualSourceProjection<SyntheticDerivedSnapshot, PresentationSourceKind::Upscale,
                             reflect::member_path<&SyntheticDerivedSnapshot::frame>,
                             reflect::member_path<&SyntheticDerivedSnapshot::revision>,
                             SyntheticDerivedSnapshot>;

  MMLTK_SNAPSHOT(64U * 1024U) SyntheticDerivedSnapshot snapshot() const { return CopySnapshot(); }

  bool VisitImageMetadata(const VisualSourceObservation& observation,
                          std::function_ref<bool(const SyntheticDerivedSnapshot&,
                                                 const std::shared_ptr<const wire::Value>&)>
                              visit) const {
    return visual_source::Observe(state) == observation && visit(state, source);
  }

  SyntheticDerivedSnapshot state{.frame = visual_frame(visual_source::identity, {48U, 32U}, 9U)};
  std::shared_ptr<const wire::Value> source;
};

struct DerivedVisualComposition final {
  SyntheticVisualSystem<PresentationSourceKind::Explore>* explore = nullptr;
  SyntheticVisualSystem<PresentationSourceKind::Validation>* validation = nullptr;
  SyntheticDerivedSystem* derived = nullptr;
  TestSettingsSystem* settings = nullptr;
};

struct SyntheticVisualComposition final {
  SyntheticVisualSystem<PresentationSourceKind::Predict>* producer = nullptr;
};

struct ExtendedVisualComposition final {
  SyntheticVisualSystem<PresentationSourceKind::Predict>* producer = nullptr;
  SyntheticVisualSystem<PresentationSourceKind::Explore>* additional = nullptr;
  TestSettingsSystem* settings = nullptr;
};

struct DuplicateVisualComposition final {
  SyntheticVisualSystem<PresentationSourceKind::Predict>* producer = nullptr;
  SyntheticVisualSystem<PresentationSourceKind::Predict>* duplicate = nullptr;
};

struct VisualFingerprintComposition final {
  TestSettingsSystem* settings = nullptr;
  SyntheticVisualSystem<PresentationSourceKind::Predict>* producer = nullptr;
};

struct AlternateVisualFingerprintComposition final {
  TestSettingsSystem* settings = nullptr;
  SyntheticVisualSystem<PresentationSourceKind::Predict,
                        reflect::member_path<&SyntheticVisualSnapshot::operation,
                                             &SyntheticVisualOperation::alternate>>* producer =
      nullptr;
};

struct DoubleScaleImage final {
  static constexpr std::uint32_t output_scale = 2U;
  VisualFrame frame{};
};

struct TripleScaleImage final {
  static constexpr std::uint32_t output_scale = 3U;
  VisualFrame frame{};
};
MMLTK_REFLECT_FIELDS(DoubleScaleImage)
MMLTK_REFLECT_FIELDS(TripleScaleImage)

template <class Image>
struct ScaledVisualComposition final {
  TestSettingsSystem* settings = nullptr;
  SyntheticVisualSystem<PresentationSourceKind::Predict,
                        reflect::member_path<&SyntheticVisualSnapshot::operation,
                                             &SyntheticVisualOperation::revision>,
                        Image>* producer = nullptr;
};

// Match ordered Rust tokens, keeping identifiers, quoted text and compound operators intact.
class RustTokens final {
public:
  explicit RustTokens(std::string_view source) {
    const auto word = [](unsigned char c) {
      return std::isalnum(c) || c == '_';
    };
    while (!source.empty()) {
      const char c = source.front();
      std::size_t n = 1U;
      if (word(c)) {
        while (n < source.size() && word(source[n]))
          ++n;
      } else if (c == '"') {
        while (n < source.size()) {
          if (source[n++] == '"')
            break;
          if (source[n - 1U] == '\\' && n < source.size())
            ++n;
        }
      } else if (source.starts_with("::") || source.starts_with("->") || source.starts_with("=>") ||
                 source.starts_with("==") || source.starts_with("&&")) {
        ++n;
      }
      if (!std::isspace(static_cast<unsigned char>(c)))
        tokens_.push_back(source.substr(0U, n));
      source.remove_prefix(n);
    }
  }

  [[nodiscard]] bool contains(std::string_view part) const {
    return std::ranges::contains_subrange(tokens_, RustTokens(part).tokens_);
  }

  [[nodiscard]] bool operator==(std::string_view whole) const {
    return tokens_ == RustTokens(whole).tokens_;
  }

  [[nodiscard]] RustTokens body(std::string_view header) const {
    const auto match = std::ranges::search(tokens_, RustTokens(std::string(header) + " {").tokens_);
    if (match.empty())
      throw std::logic_error("missing Rust block for " + std::string(header));
    std::size_t depth = 1U;
    for (auto it = match.end(); it != tokens_.end(); ++it) {
      if (*it == "{")
        ++depth;
      if (*it == "}" && --depth == 0U) {
        RustTokens result("");
        result.tokens_.assign(match.end(), it);
        return result;
      }
    }
    throw std::logic_error("unterminated Rust block for " + std::string(header));
  }

private:
  std::vector<std::string_view> tokens_;
};

[[nodiscard]] std::string binding_text(auto emit) {
  ApplicationBindingSection output;
  ApplicationBindingWriter writer(output);
  emit(writer);
  return std::move(output).str();
}

void check_binding_collision(std::string_view scope, std::string_view symbol, auto emit) {
  CAPTURE(scope, symbol);
  ApplicationBindingSection output;
  ApplicationBindingWriter writer(output);
  writer.define(scope, symbol, "existing declaration");
  CHECK_THROWS_AS(emit(writer), std::logic_error);
}

static_assert(!application_settings_surface_is_valid<TestSystems>());
static_assert(!application_settings_surface_is_valid<TwoSettingsSystems>());
static_assert(!application_settings_surface_is_valid<WrongOwnerSystems>());
static_assert(!application_settings_surface_is_valid<WrongFactorySystems>());
static_assert(std::same_as<application_schema_detail::CompositionSettingsSurface<
                               QualifiedSettingsSystems>::settings_type,
                           const TestSettings>);
static_assert(!application_settings_surface_is_valid<QualifiedSettingsSystems>());
static_assert(application_settings_surface_is_valid<TestSettingsSystems>());

struct ChangedSystems final {
  CounterSystem* renamed_counter = nullptr;
};

inline constexpr reflect::FixedText kValidFixedText{
  .capacity = 4U,
  .characters = reflect::FixedTextCharacterPolicy::PrintableAscii,
};

struct[[= kValidFixedText]] ValidFixedText final {
  std::array<char, kValidFixedText.capacity> bytes{};
  std::uint8_t size = 0U;
};
MMLTK_REFLECT_FIELDS(ValidFixedText)
inline constexpr reflect::FixedText kMismatchedFixedText{
  .capacity = 5U,
  .characters = reflect::FixedTextCharacterPolicy::PrintableAscii,
};

struct[[= kMismatchedFixedText]] MismatchedFixedText final {
  std::array<char, 4U> bytes{};
  std::uint8_t size = 0U;
};
MMLTK_REFLECT_FIELDS(MismatchedFixedText)
inline constexpr reflect::FixedText kUnsupportedFixedText{
  .capacity = 4U,
  .characters = static_cast<reflect::FixedTextCharacterPolicy>(255U),
};

struct[[= kUnsupportedFixedText]] UnsupportedFixedText final {
  std::array<char, 4U> bytes{};
  std::uint8_t size = 0U;
};
MMLTK_REFLECT_FIELDS(UnsupportedFixedText)

struct[[= kValidFixedText]] SignedSizeFixedText final {
  std::array<char, kValidFixedText.capacity> bytes{};
  std::int8_t size = 0;
};
MMLTK_REFLECT_FIELDS(SignedSizeFixedText)
inline constexpr reflect::FixedText kWideFixedText{
  .capacity = 300U,
  .characters = reflect::FixedTextCharacterPolicy::PrintableAscii,
};

struct[[= kWideFixedText]] NarrowSizeFixedText final {
  std::array<char, kWideFixedText.capacity> bytes{};
  std::uint8_t size = 0U;
};
MMLTK_REFLECT_FIELDS(NarrowSizeFixedText)

struct[[= kValidFixedText]] WrongByteStorageFixedText final {
  std::array<std::uint8_t, kValidFixedText.capacity> bytes{};
  std::uint8_t size = 0U;
};
MMLTK_REFLECT_FIELDS(WrongByteStorageFixedText)

struct DirectInheritanceRequest final {
  MMLTK_MINIMUM(std::int32_t, 1) MMLTK_MAXIMUM(std::int32_t, 9) std::int32_t inherited_limit = 4;
  bool derived_enabled = true;
};

struct InheritedRequestBase {
  MMLTK_MINIMUM(std::int32_t, 1) MMLTK_MAXIMUM(std::int32_t, 9) std::int32_t inherited_limit = 4;
};

struct InheritedRequest final : InheritedRequestBase {
  bool derived_enabled = true;
};

struct ComparisonRequest final : InheritedRequestBase {
  DirectInheritanceRequest omitted{};

  struct Last {
    bool operator==(const Last&) const {
      throw std::logic_error("comparison continued after the first difference");
    }
  } last{};
};
MMLTK_REFLECT_FIELDS(ComparisonRequest)
template <class Record, auto... Exclusions>
concept ComparableExcept =
    requires(const Record& value) { reflect::record_equal_except<Exclusions...>(value, value); };

struct ChangedInheritedRequestBase {
  MMLTK_MINIMUM(std::int32_t, 2) MMLTK_MAXIMUM(std::int32_t, 9) std::int32_t inherited_limit = 4;
};

struct ChangedInheritedRequest final : ChangedInheritedRequestBase {
  bool derived_enabled = true;
};

struct PrivateBaseRequest final : relation_audit_test::OverrideState, InheritedRequestBase {
  constexpr PrivateBaseRequest() : OverrideState(1U), InheritedRequestBase{8} {}
};

struct AmbiguousSource final : InheritedRequestBase, ChangedInheritedRequestBase {};

struct EscapedSource final : InheritedRequestBase {
  std::uint16_t box = 9U;
};

struct EscapedTarget final {
  std::uint16_t box = 0U;
  std::int32_t inherited_limit = 0;
};

struct EscapedAlias final {
  std::uint16_t bo_x = 0U;
};
MMLTK_REFLECT_FIELDS(PrivateBaseRequest)
MMLTK_REFLECT_FIELDS(AmbiguousSource)
MMLTK_REFLECT_FIELDS(EscapedSource)
MMLTK_REFLECT_FIELDS(EscapedTarget)
MMLTK_REFLECT_FIELDS(EscapedAlias)
MMLTK_REFLECT_FIELDS(DirectInheritanceRequest)
MMLTK_REFLECT_FIELDS(InheritedRequestBase)
MMLTK_REFLECT_FIELDS(InheritedRequest)
MMLTK_REFLECT_FIELDS(ChangedInheritedRequestBase)
MMLTK_REFLECT_FIELDS(ChangedInheritedRequest)

template <class Request>
class InheritanceFixtureSystem final {
public:
  using event_type = std::variant<CounterChanged>;

  MMLTK_INTENT std::int32_t Apply(Request request) { return request.inherited_limit; }

  MMLTK_SNAPSHOT(256U) [[nodiscard]] CounterSnapshot snapshot() const noexcept { return {}; }
};

struct DirectInheritanceSystems final {
  InheritanceFixtureSystem<DirectInheritanceRequest>* fixture = nullptr;
};

struct InheritedSystems final {
  InheritanceFixtureSystem<InheritedRequest>* fixture = nullptr;
};

struct ChangedInheritedSystems final {
  InheritanceFixtureSystem<ChangedInheritedRequest>* fixture = nullptr;
};

struct PrivateBaseSystems final {
  InheritanceFixtureSystem<PrivateBaseRequest>* fixture = nullptr;
};

template <class Snapshot, class Progress>
void check_progress_bindings(Snapshot& snapshot, const Progress& progress,
                             std::initializer_list<std::string_view> expected) {
  const auto text =
      binding_text(emit_record_projection<ApplicationLogicalResultT<Snapshot>, Progress>);
  for (const std::string_view name : expected) {
    const std::string member(name);
    CHECK(text.contains(member + ": source." + member + ".clone(),"));
    CHECK(text.contains("target." + member + " = self." + member + ".clone();"));
    CHECK(text.contains("target." + member + " = self." + member + ";"));
    CHECK(text.contains("self." + member + " == source." + member));
  }
  CHECK_FALSE(text.contains("inspection"));
  CHECK_FALSE(text.contains("labels"));
  reflect::visit_record_projection<Progress, Snapshot>(
      [&]<class Target, class Field>(const auto&, const auto&) {
        snapshot.*Field::pointer = progress.*Target::pointer;
      });
}

struct DirectInheritanceSettings final {
  MMLTK_MINIMUM(std::uint32_t, 2U)
  MMLTK_MAXIMUM(std::uint32_t, 12U) std::uint32_t inherited_limit = 6U;
  [[= contracts::reflection::PersistenceMetadata{}]] std::uint64_t persisted_revision = 17U;
  bool derived_enabled = true;
};

struct InheritedSettingsBase {
  MMLTK_MINIMUM(std::uint32_t, 2U)
  MMLTK_MAXIMUM(std::uint32_t, 12U) std::uint32_t inherited_limit = 6U;
  [[= contracts::reflection::PersistenceMetadata{}]] std::uint64_t persisted_revision = 17U;
};

struct InheritedSettings final : InheritedSettingsBase {
  bool derived_enabled = true;
};
MMLTK_REFLECT_FIELDS(DirectInheritanceSettings)
MMLTK_REFLECT_FIELDS(InheritedSettingsBase)
MMLTK_REFLECT_FIELDS(InheritedSettings)

struct PresenceSettings final {
  [[= contracts::reflection::PersistenceMetadata{}]] std::optional<rf::DeploymentCalibration>
      calibration;
};
MMLTK_REFLECT_FIELDS(PresenceSettings)
static_assert(contracts::settings_vocabulary::mutable_leaf_count<PresenceSettings>() ==
              contracts::settings_vocabulary::mutable_leaf_count<rf::DeploymentCalibration>());

TEST_CASE("derived image envelopes select the exact reflected source system") {
  SyntheticVisualSystem<PresentationSourceKind::Explore> explore;
  SyntheticVisualSystem<PresentationSourceKind::Validation> validation;
  SyntheticDerivedSystem derived;
  TestSettingsSystem settings;
  const auto readers = materialize_visual_source_readers(
      DerivedVisualComposition{&explore, &validation, &derived, &settings});
  const auto found = std::ranges::find_if(readers, [](const auto& reader) {
    return reader.source.kind == PresentationSourceKind::Upscale;
  });
  REQUIRE(found != readers.end());
  wire::ByteBuffer bytes;
  for (const auto kind : {PresentationSourceKind::Explore, PresentationSourceKind::Validation}) {
    derived.state.input =
        kind == PresentationSourceKind::Explore ? explore.state.product : validation.state.product;
    const auto snapshot_calls = derived.snapshot_calls;
    const auto observations = derived.observations;
    for (int read = 0; read < 3; ++read) {
      const auto observed = found->observe();
      CHECK(observed == SyntheticDerivedSystem::visual_source::Observe(derived.state));
      CHECK(observed.input == derived.state.input);
    }
    CHECK(derived.observations == observations + 3U);
    CHECK(derived.snapshot_calls == snapshot_calls);
    auto source = serial::reflected_transport_value(VisualImageMetadata{derived.state.input});
    REQUIRE(source);
    derived.source = std::make_shared<const wire::Value>(*source);
    const auto observation = found->observe();
    REQUIRE(found->image_metadata(observation, bytes));
    auto decoded = wire::decode(
        {.first = bytes},
        {.max_bytes = 4096U, .max_items = 1024U, .max_depth = wire::kMaximumNestingDepth});
    REQUIRE(decoded);
    std::uint64_t source_id = 0U, product_id = 0U;
    ApplicationSchema<DerivedVisualComposition>::VisitVisualSources(
        [&]<class Cell, std::meta::info, class Projection>() {
          if (Projection::kind == kind)
            source_id = Cell::stable_id;
          if (Projection::kind == PresentationSourceKind::Upscale)
            product_id = Cell::stable_id;
        });
    const auto product = serial::reflected_transport_value(derived.snapshot());
    REQUIRE(product);
    const auto expected = serial::reflected_transport_value(WorkspaceImageMetadata{
      .schema_fingerprint = application_schema_fingerprint<DerivedVisualComposition>().words,
      .frame = derived.state.frame,
      .product = {.system_id = product_id, .value = *product},
      .source = SystemSnapshot{.system_id = source_id, .value = *source}});
    REQUIRE(expected);
    CHECK(*decoded == *expected);
    wire::ByteBuffer reference;
    REQUIRE(wire::encode(*expected, reference, {.max_bytes = 4096U, .max_items = 1024U}));
    CHECK(bytes == reference);
    const auto* allocation = bytes.data();
    REQUIRE(found->image_metadata(observation, bytes));
    CHECK(bytes.data() == allocation);
    CHECK(bytes == reference);
    derived.source.reset();
    CHECK_FALSE(found->image_metadata(observation, bytes));
    CHECK(bytes.empty());
  }
  const auto capacity = bytes.capacity();
  bytes.push_back(std::byte{0xff});
  const auto read = [&] {
    return found->image_metadata(found->observe(), bytes);
  };
  const auto invalid_resize = static_cast<mmltk::backend::imaging::resample::ImageResizeMode>(255U);
  derived.state.input = explore.state.product;
  derived.state.input.resize_mode = invalid_resize;
  CHECK_THROWS_WITH(read(), "workspace image metadata cannot be projected");
  CHECK(bytes.empty());
  derived.source = std::make_shared<const wire::Value>();
  derived.state.input.source.kind = PresentationSourceKind::Predict;
  CHECK_THROWS_WITH(read(), "workspace image metadata cannot be projected");
  derived.state.input.resize_mode.reset();
  CHECK_FALSE(read());
  CHECK(bytes.empty());
  derived.state.input = explore.state.product;
  derived.state.frame.resize_mode = invalid_resize;
  CHECK_THROWS_WITH(read(), "workspace image metadata cannot be projected");
  CHECK(bytes.empty());
  derived.state.frame.resize_mode.reset();
  REQUIRE(read());
  CHECK(bytes.capacity() == capacity);
  WorkspaceImageMetadata envelope{.frame = derived.state.frame};
  const auto write_with_short_budget = [&] {
    application_materializer_detail::write_image_metadata(envelope, derived.state, nullptr, bytes,
                                                          {.max_bytes = 1U, .max_items = 1U});
  };
  CHECK_THROWS_WITH(write_with_short_budget(), "workspace image envelope cannot be projected");
  CHECK(bytes.empty());
  envelope.product.system_id = 1U;
  CHECK_THROWS_WITH(write_with_short_budget(),
                    "workspace image metadata exceeds the graphics envelope");
  CHECK(bytes.empty());
}

TEST_CASE("canonical application schema owns endpoint dispatch and stable identities", tags) {
  using Surface = ApplicationIntentSurface<TestSystems>;
  STATIC_REQUIRE(Surface::count == 2U);
  STATIC_REQUIRE(Surface::HasUniqueStableIds());
  CounterSystem counter;
  TestSystems systems{.counter = &counter};
  std::uint64_t intent_id = 0U;
  std::uint64_t interaction_id = 0U;
  Surface::Visit([&]<class Endpoint>() {
    if constexpr (Endpoint::interaction)
      interaction_id = Endpoint::stable_id;
    else
      intent_id = Endpoint::stable_id;
  });
  std::uint64_t amount_id = 0U;
  Surface::Visit([&]<class Endpoint>() {
    if constexpr (!Endpoint::interaction) {
      ApplicationSchema<TestSystems>::template VisitRequestFields<Endpoint>(
          [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
            amount_id = field.stable_id;
          });
    }
  });
  REQUIRE(amount_id != 0U);
  const auto reply = dispatch_intent(
      systems, Intent{.correlation = 7U,
                      .endpoint_id = intent_id,
                      .fields = {{.field_id = amount_id, .value = wire::Value(std::int64_t{4})}}});
  REQUIRE(reply.result.has_value());
  CHECK(counter.snapshot().value == 4);
  for (const auto endpoint : {interaction_id, std::numeric_limits<std::uint64_t>::max()}) {
    bool received = false;
    const auto wrong = dispatch_intent(
        systems, {.correlation = 8U, .endpoint_id = endpoint, .fields = {}}, [&]<class Endpoint>() {
          received = true;
          CHECK(std::is_void_v<Endpoint> == (endpoint != interaction_id));
        });
    REQUIRE(received);
    REQUIRE(wrong.error);
    CHECK(wrong.error->detail == "unknown intent endpoint");
  }
  CHECK(dispatch_interaction(systems, counter_interaction(intent_id, 6)).disposition ==
        InteractionDispatchDisposition::ProtocolInvalid);
  CHECK(counter.snapshot().value == 4);
  const auto accepted = dispatch_interaction(systems, counter_interaction(interaction_id, 9));
  CHECK(accepted.disposition == InteractionDispatchDisposition::Accepted);
  CHECK_FALSE(accepted.error.has_value());
  CHECK(counter.snapshot().value == 9);
  const auto unknown = dispatch_interaction(
      systems, Interaction{.endpoint_id = std::numeric_limits<std::uint64_t>::max(), .value = {}});
  CHECK(unknown.disposition == InteractionDispatchDisposition::ProtocolInvalid);
  CHECK_FALSE(unknown.error.has_value());
  const auto malformed = dispatch_interaction(
      systems, Interaction{.endpoint_id = interaction_id, .value = {std::byte{0xf6}}});
  CHECK(malformed.disposition == InteractionDispatchDisposition::ProtocolInvalid);
  CHECK_FALSE(malformed.error.has_value());
  TestSystems unavailable_systems{};
  const auto unavailable =
      dispatch_interaction(unavailable_systems, counter_interaction(interaction_id, 7));
  // CLEANUP-IGNORE: Unavailable and failed endpoints independently require a rejected disposition and error presence before different category checks.
  CHECK(unavailable.disposition == InteractionDispatchDisposition::ApplicationRejected);
  REQUIRE(unavailable.error.has_value());
  CHECK(unavailable.error->category == contracts::ApplicationErrorCategory::Unavailable);
  const auto failed = dispatch_interaction(systems, counter_interaction(interaction_id, 13));
  // CLEANUP-IGNORE: Unavailable and failed endpoints independently require a rejected disposition and error presence before different category checks.
  CHECK(failed.disposition == InteractionDispatchDisposition::ApplicationRejected);
  REQUIRE(failed.error.has_value());
  CHECK(failed.error->category == contracts::ApplicationErrorCategory::Failed);
}

TEST_CASE("direct dispatch retains receipt order, argument shape and failure correlation", tags) {
  CommandSystem commands;
  CommandComposition systems{&commands};
  constexpr auto clear = application_stable_id("commands", "Clear");
  constexpr auto reset = application_stable_id("commands", "Reset");
  constexpr auto apply = application_stable_id("commands", "Apply");
  const IntentField amount{application_field_stable_id(apply, "amount"),
                           wire::Value(std::uint64_t{6})};
  Intent command{.correlation = 44U, .endpoint_id = clear, .fields = {}};
  const auto dispatch = [&] {
    const auto calls = commands.calls;
    unsigned receipts = 0U;
    auto result = dispatch_intent(systems, command, [&]<class Endpoint>() {
      ++receipts;
      CHECK(commands.calls == calls);
      if constexpr (!std::is_void_v<Endpoint>)
        CHECK(Endpoint::stable_id == command.endpoint_id);
    });
    CHECK(receipts == 1U);
    CHECK(result.correlation == 44U);
    CHECK(result.error.has_value() != result.result.has_value());
    return result;
  };
  for (const auto endpoint : {clear, reset}) {
    command.endpoint_id = endpoint;
    command.fields.clear();
    CHECK(dispatch().result == wire::Value(wire::Value::Object{}));
    command.fields.push_back(amount);
    const auto refused = dispatch();
    REQUIRE(refused.error);
    CHECK(refused.error->detail == (endpoint == clear
                                        ? "parameterless intent contains fields"
                                        : "intent contains an unknown or duplicate field"));
  }
  CHECK(commands.calls == 2U);
  command.endpoint_id = apply;
  CHECK(dispatch().result == wire::Value(wire::Value::Array{amount.value}));
  command.fields.clear();
  CHECK(dispatch().result == wire::Value(wire::Value::Array{wire::Value(std::uint64_t{3})}));
  command.fields = {amount};
  command.fields[0].value = wire::Value{};
  const auto busy = dispatch();
  REQUIRE(busy.error);
  CHECK(busy.error->category == contracts::ApplicationErrorCategory::Busy);
  command.fields[0].value = wire::Value(std::uint64_t{10});
  const auto invalid_result = dispatch();
  REQUIRE(invalid_result.error);
  CHECK(invalid_result.error->detail == "intent result cannot be encoded");
  CHECK(commands.calls == 6U);
  command.fields[0].value = wire::Value(false);
  command.fields.push_back(amount);
  const auto duplicate = dispatch();
  REQUIRE(duplicate.error);
  CHECK(duplicate.error->detail == "intent contains an unknown or duplicate field");
  systems.commands = nullptr;
  const auto absent = dispatch();
  REQUIRE(absent.error);
  CHECK(absent.error->category == contracts::ApplicationErrorCategory::Unavailable);
  CHECK(commands.calls == 6U);
}

TEST_CASE("visual producer projections derive nested observations and composition routing", tags) {
  STATIC_REQUIRE(ApplicationSchema<ApplicationSystems>::VisualSourceCount() == 6U);
  STATIC_REQUIRE(ApplicationSchema<SyntheticVisualComposition>::VisualSourceCount() == 1U);
  STATIC_REQUIRE(ApplicationSchema<ExtendedVisualComposition>::VisualSourceCount() == 2U);
  STATIC_REQUIRE_FALSE(ApplicationSchema<DuplicateVisualComposition>::VisualSourcesAreUnique());
  using namespace mmltk::frameworks::reflection;
  using WrongOwner = VisualSourceProjection<
      SyntheticVisualSnapshot, PresentationSourceKind::Predict,
      member_path<&ExploreSnapshot::frame>,
      member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
  using WrongType = VisualSourceProjection<SyntheticVisualSnapshot, PresentationSourceKind::Predict,
                                           member_path<&SyntheticVisualSnapshot::operation>,
                                           member_path<&SyntheticVisualSnapshot::product>>;
  using EmptyKind = VisualSourceProjection<
      SyntheticVisualSnapshot, PresentationSourceKind::None,
      member_path<&SyntheticVisualSnapshot::product>,
      member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
  using UnknownKind = VisualSourceProjection<
      SyntheticVisualSnapshot, static_cast<PresentationSourceKind>(255U),
      member_path<&SyntheticVisualSnapshot::product>,
      member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
  constexpr auto callable_frame = [](SyntheticVisualSnapshot& value) -> VisualFrame& {
    return value.product;
  };
  constexpr auto callable_operation =
      [](SyntheticVisualSnapshot& value) -> SyntheticVisualOperation& {
    return value.operation;
  };
  using CallableFrame = VisualSourceProjection<
      SyntheticVisualSnapshot, PresentationSourceKind::Predict, callable_frame,
      member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
  using CallableSegment =
      VisualSourceProjection<SyntheticVisualSnapshot, PresentationSourceKind::Predict,
                             member_path<&SyntheticVisualSnapshot::product>,
                             member_path<callable_operation, &SyntheticVisualOperation::revision>>;
  using UnreflectedSegment =
      VisualSourceProjection<UnreflectedNestedVisualSnapshot, PresentationSourceKind::Predict,
                             member_path<&UnreflectedNestedVisualSnapshot::product>,
                             member_path<&UnreflectedNestedVisualSnapshot::operation,
                                         &UnreflectedVisualOperation::revision>>;
  STATIC_REQUIRE_FALSE(WrongOwner::valid());
  STATIC_REQUIRE_FALSE(WrongType::valid());
  STATIC_REQUIRE_FALSE(EmptyKind::valid());
  STATIC_REQUIRE_FALSE(UnknownKind::valid());
  STATIC_REQUIRE_FALSE(CallableFrame::valid());
  STATIC_REQUIRE_FALSE(CallableSegment::valid());
  STATIC_REQUIRE_FALSE(UnreflectedSegment::valid());
  STATIC_REQUIRE_FALSE(
      application_event_is_member<TestSystems, &TestSystems::counter, SyntheticChanged>());
  SyntheticVisualSystem<PresentationSourceKind::Predict> producer;
  SyntheticVisualSystem<PresentationSourceKind::Explore> additional;
  producer.state.detail.assign(4096U, 'p');
  additional.state.detail.assign(4096U, 'e');
  TestSettingsSystem settings;
  auto readers = materialize_visual_source_readers(ExtendedVisualComposition{
    .producer = &producer, .additional = &additional, .settings = &settings});
  for (const auto& reader : readers) {
    for (int read = 0; read < 3; ++read) {
      const auto observation = reader.observe();
      CHECK(observation.snapshot_revision == 91U);
      CHECK(observation.frame.revision == 7U);
      CHECK(observation.frame.source == reader.source);
    }
  }
  CHECK(producer.observations == 3U);
  CHECK(additional.observations == 3U);
  CHECK(producer.snapshot_calls == 0U);
  CHECK(additional.snapshot_calls == 0U);
  for (const auto& reader : readers) {
    const auto observation = reader.observe();
    const auto& frame = observation.frame;
    auto& snapshot =
        frame.source.kind == PresentationSourceKind::Predict ? producer.state : additional.state;
    const auto& calls = frame.source.kind == PresentationSourceKind::Predict
                            ? producer.snapshot_calls
                            : additional.snapshot_calls;
    const auto before = calls;
    wire::ByteBuffer bytes;
    REQUIRE(reader.image_metadata(observation, bytes));
    CHECK(calls == before + 1U);
    CHECK(bytes.size() < 1024U);
    const auto image = wire::decode(
        {.first = bytes},
        {.max_bytes = 1024U, .max_items = 1024U, .max_depth = wire::kMaximumNestingDepth});
    REQUIRE(image.has_value());
    std::uint64_t system_id = 0U;
    ApplicationSchema<ExtendedVisualComposition>::VisitVisualSources(
        [&]<class Cell, std::meta::info, class Projection>() {
          if (Projection::kind == frame.source.kind)
            system_id = Cell::stable_id;
        });
    REQUIRE(system_id != 0U);
    auto product = serial::reflected_transport_value(VisualImageMetadata{.frame = frame});
    REQUIRE(product.has_value());
    const auto expected = serial::reflected_transport_value(WorkspaceImageMetadata{
      .schema_fingerprint = application_schema_fingerprint<ExtendedVisualComposition>().words,
      .frame = frame,
      .product = {.system_id = system_id, .value = std::move(*product)},
      .source = std::nullopt,
    });
    REQUIRE(expected.has_value());
    CHECK(*image == *expected);
    auto mismatched = observation;
    ++mismatched.frame.revision;
    CHECK_FALSE(reader.image_metadata(mismatched, bytes));
    ++snapshot.operation.revision;
    CHECK_FALSE(reader.image_metadata(observation, bytes));
    const auto replacement = reader.observe();
    REQUIRE(replacement.frame == frame);
    REQUIRE(replacement.snapshot_revision != observation.snapshot_revision);
    REQUIRE(reader.image_metadata(replacement, bytes));
    CHECK(calls == before + 4U);
  }
  const auto output = binding_text(emit_application_visual_projection<ExtendedVisualComposition>);
  const RustTokens projection(output);
  CHECK(
      projection.contains("pub fn registered_presentation_source(kind: PresentationSourceKind) -> "
                          "Option<PresentationSourceIdentity> { match kind {"));
  CHECK_FALSE(projection.contains("snapshot.product"));
  check_binding_collision("module", "registered_presentation_source",
                          emit_application_visual_projection<ExtendedVisualComposition>);
  CHECK(application_schema_fingerprint<VisualFingerprintComposition>() ==
        application_schema_fingerprint<AlternateVisualFingerprintComposition>());
  application_schema_detail::FingerprintSink double_structure;
  application_schema_detail::FingerprintSink triple_structure;
  application_schema_detail::append_type<DoubleScaleImage>(double_structure);
  application_schema_detail::append_type<TripleScaleImage>(triple_structure);
  CHECK(double_structure.words() == triple_structure.words());
  CHECK(application_schema_fingerprint<ScaledVisualComposition<DoubleScaleImage>>() !=
        application_schema_fingerprint<ScaledVisualComposition<TripleScaleImage>>());
  const auto scaled_output =
      binding_text(emit_application_visual_projection<ScaledVisualComposition<TripleScaleImage>>);
  const RustTokens scaled(scaled_output);
  CHECK(scaled.contains("impl TripleScaleImage { pub const OUTPUT_SCALE: u32 = 3; }"));
  for (const auto geometry : {"VisualExtent", "VisualRegion"}) {
    CAPTURE(geometry);
    const auto method = scaled.body(std::string("impl ") + geometry)
                            .body("pub fn checked_scale(&self, scale: u32) -> Option<Self>");
    const auto origin = std::string_view(geometry) == "VisualExtent"
                            ? ""
                            : "x: self.x.checked_mul(scale)?, y: self.y.checked_mul(scale)?, ";
    CHECK(method ==
          std::string("Some(Self { ") + origin +
              "width: self.width.checked_mul(scale)?, height: self.height.checked_mul(scale)?, })");
  }
}

TEST_CASE("materialized event publisher preserves transient and essential failure policy", tags) {
  STATIC_REQUIRE(application_event_is_published<SyntheticChanged>);
  STATIC_REQUIRE(application_event_is_published<ExploreChanged>);
  STATIC_REQUIRE(application_event_is_published<PresentationFailed>);
  STATIC_REQUIRE_FALSE(application_event_is_published<VisualSourceChanged>);
  STATIC_REQUIRE_FALSE(application_event_is_published<LiveOutputObservation>);
  STATIC_REQUIRE_FALSE(application_event_is_published<PresentationCompleted>);
  STATIC_REQUIRE_FALSE(application_event_is_published<PresentationCapabilityChanged>);
  std::size_t lost = 0U;
  std::function<void(SystemEvent)> failing = [](SystemEvent) {
    throw std::runtime_error("publication failed");
  };
  ApplicationEventPublisher<&RoutingSystems::additional, RoutingSystems> transient(failing,
                                                                                   [&] { ++lost; });
  transient(AdditionalSyntheticSystem::event_type{SyntheticChanged{}});
  CHECK(lost == 0U);
  ApplicationEventPublisher<&ApplicationSystems::explore> essential(failing, [&] {
    ++lost;
    throw std::runtime_error("continuity callback failed");
  });
  essential(ExploreSystem::event_type{ExploreChanged{}});
  CHECK(lost == 1U);
  std::size_t delivered = 0U;
  std::function<void(SystemEvent)> receiving = [&](SystemEvent) {
    ++delivered;
  };
  ApplicationEventPublisher<&ApplicationSystems::explore> encoding(receiving, [&] { ++lost; });
  ExploreFailed oversized;
  oversized.detail.assign(kVisualFailureByteCapacity + 1U, 'x');
  encoding(ExploreSystem::event_type{oversized});
  CHECK(delivered == 0U);
  CHECK(lost == 2U);
  SystemEvent published;
  std::function<void(SystemEvent)> presentation_sink = [&](SystemEvent event) {
    published = std::move(event);
  };
  ApplicationEventPublisher<&ApplicationSystems::presentation> presentation(presentation_sink,
                                                                            [&] { ++lost; });
  const PresentationFailed failure{.snapshot = {.revision = 73U}, .detail = "presentation failed"};
  const auto expected = serial::reflected_transport_value(failure);
  REQUIRE(expected.has_value());
  presentation(PresentationSystem::event_type{failure});
  CHECK(published.delivery == contracts::reflection::EventDelivery::Critical);
  CHECK(published.state_revision == 0U);
  CHECK(published.value == *expected);
  CHECK(published.event_id ==
        ApplicationEventIdentity<ApplicationSystems, &ApplicationSystems::presentation,
                                 PresentationFailed>::event_id);
  CHECK(lost == 2U);
  std::optional<PresentationSourceIdentity> notified;
  std::function<void(SystemEvent)> absent;
  ApplicationEventPublisher<&ApplicationSystems::annotation> annotation(
      absent, {}, [&](const PresentationSourceIdentity source) { notified = source; });
  annotation(AnnotationSystem::event_type{VisualSourceChanged{}});
  CHECK((notified ==
         std::optional{PresentationSourceIdentity{PresentationSourceKind::Annotation, 1U}}));
  notified.reset();
  ApplicationEventPublisher<&ApplicationSystems::explore> explore(
      presentation_sink, {}, [&](const PresentationSourceIdentity source) {
        notified = source;
        throw std::runtime_error("source callback failed");
      });
  ExploreExportChanged export_progress;
  export_progress.snapshot.revision = 4U;
  explore(ExploreSystem::event_type{export_progress});
  CHECK_FALSE(notified);
  CHECK(published.delivery == contracts::reflection::EventDelivery::LatestState);
  CHECK(published.state_revision == 4U);
  explore(ExploreSystem::event_type{ExploreChanged{}});
  CHECK(published.event_id ==
        ApplicationEventIdentity<ApplicationSystems, &ApplicationSystems::explore,
                                 ExploreChanged>::event_id);
  CHECK(
      (notified == std::optional{PresentationSourceIdentity{PresentationSourceKind::Explore, 1U}}));
  notified.reset();
  ApplicationEventPublisher<&ApplicationSystems::live> live(
      absent, {}, [&](const PresentationSourceIdentity source) { notified = source; });
  live(LiveSystem::event_type{LiveOutputObservation{}});
  CHECK((notified == std::optional{PresentationSourceIdentity{PresentationSourceKind::Live, 1U}}));
  notified.reset();
  live(LiveSystem::event_type{LiveCollectionChanged{}});
  CHECK_FALSE(notified);
  live(LiveSystem::event_type{LiveVideoDevicesChanged{}});
  CHECK_FALSE(notified);
}

TEST_CASE(
    "clean identity preserves semantic updates and distinguishes geometry and legacy products",
    tags) {
  const auto projection = binding_text(emit_application_visual_projection<ApplicationSystems>);
  CHECK(RustTokens(projection)
            .contains(
                "impl ValidationImageMetadata { pub const ATLAS_COLUMNS: u32 = 2; pub const "
                "ATLAS_ROWS: u32 = 3; "
                "pub const ATLAS_UNIT_WIDTH: u32 = 8; pub const ATLAS_UNIT_HEIGHT: u32 = 9; }"));
  for (const auto symbol : {"ATLAS_COLUMNS", "ATLAS_ROWS", "ATLAS_UNIT_WIDTH", "ATLAS_UNIT_HEIGHT"})
    check_binding_collision("impl ValidationImageMetadata", symbol,
                            emit_application_visual_projection<ApplicationSystems>);
  const std::array kinds{PresentationSourceKind::None,       PresentationSourceKind::Explore,
                         PresentationSourceKind::Annotation, PresentationSourceKind::Predict,
                         PresentationSourceKind::Live,       PresentationSourceKind::Upscale};
  for (std::size_t session = 0U; session < kinds.size(); ++session)
    CHECK(presentation_source_session(kinds[session]) == session);
  auto frame = visual_frame({PresentationSourceKind::Explore, 1U}, {32U, 24U}, 7U);
  frame.content = {1U, 2U, 20U, 16U};
  CHECK(visual_clean_content_identity(frame).revision == 7U);
  frame.clean_revision = 43U;
  const auto identity = visual_clean_content_identity(frame);
  auto semantic = frame;
  ++semantic.revision;
  CHECK(visual_clean_content_identity(semantic) == identity);
  const VisualSourceObservation metadata{semantic, 100U};
  CHECK(visual_clean_content_identity(metadata.frame) == identity);
  ++semantic.extent.width;
  CHECK(visual_clean_content_identity(semantic) != identity);
  semantic = frame;
  ++semantic.content.x;
  CHECK(visual_clean_content_identity(semantic) != identity);
  semantic = frame;
  ++semantic.source.instance;
  CHECK(visual_clean_content_identity(semantic) != identity);
}

TEST_CASE("fixed text schema policy validates its complete native storage shape") {
  STATIC_REQUIRE(application_schema_detail::valid_fixed_text_shape<ValidFixedText>());
  STATIC_REQUIRE_FALSE(application_schema_detail::valid_fixed_text_shape<MismatchedFixedText>());
  STATIC_REQUIRE_FALSE(application_schema_detail::valid_fixed_text_shape<UnsupportedFixedText>());
  STATIC_REQUIRE_FALSE(application_schema_detail::valid_fixed_text_shape<SignedSizeFixedText>());
  STATIC_REQUIRE_FALSE(application_schema_detail::valid_fixed_text_shape<NarrowSizeFixedText>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::valid_fixed_text_shape<WrongByteStorageFixedText>());
}

TEST_CASE("closed application categories discover nested reflected declarations transitively") {
  STATIC_REQUIRE_FALSE(application_schema_detail::runtime_boundary_projectable<AmbiguousSource>());
  STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<AmbiguousSource>());
  STATIC_REQUIRE(reflect::record_field_count<AnnotationUndoEdit>() == 0U);
  STATIC_REQUIRE(reflect::record_field_names<AnnotationUndoEdit>().empty());
  STATIC_REQUIRE(reflect::unique_record_field_names<AnnotationUndoEdit>());
  STATIC_REQUIRE_FALSE(reflect::kRecordNameIndex<EmptyRequest>.find("anything").has_value());
  constexpr reflect::RecordFieldIndex<SyntheticRequest, unsigned> index{{7U, 3U}};
  STATIC_REQUIRE(index.find(3U) == 1U);
  STATIC_REQUIRE(index.find(7U) == 0U);
  STATIC_REQUIRE_FALSE(index.find(4U).has_value());
  STATIC_REQUIRE_FALSE(index.find(8U).has_value());
  STATIC_REQUIRE(application_schema_detail::runtime_boundary_projectable<AnnotationUndoEdit>());
  STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<AnnotationUndoEdit>());
  STATIC_REQUIRE(application_schema_detail::runtime_boundary_projectable<DiscoveryEnvelope>());
  STATIC_REQUIRE(application_schema_detail::runtime_boundary_projectable<
                 std::variant<DiscoveryEnvelope, std::array<std::byte, 4U>>>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::runtime_boundary_projectable<UnreflectedReachable>());
  STATIC_REQUIRE_FALSE(application_schema_detail::runtime_boundary_projectable<long double>());
  STATIC_REQUIRE_FALSE(application_schema_detail::runtime_boundary_projectable<std::string_view>());
  STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<rf::PresetCatalogEntry>());
  STATIC_REQUIRE(
      application_schema_detail::catalog_boundary_projectable<std::array<std::uint16_t, 2U>>());
  STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<
                 std::optional<std::array<std::string_view, 2U>>>());
  STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<std::string_view>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::catalog_boundary_projectable<std::optional<long double>>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::catalog_boundary_projectable<std::vector<std::uint16_t>>());
  STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<
                       std::inplace_vector<std::uint16_t, 2U>>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::catalog_boundary_projectable<std::array<std::uint16_t, 0U>>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::catalog_boundary_projectable<std::array<std::uint8_t, 2U>>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::catalog_boundary_projectable<std::array<char, 2U>>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::catalog_boundary_projectable<std::array<std::byte, 2U>>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::SupportedEndpointMethod<^^InvalidAritySystem::Invalid>);
  STATIC_REQUIRE_FALSE(application_schema_detail::SupportedEndpointMethod<
                       ^^AnnotationEligibilityExamples::BorrowedRequest>);
  STATIC_REQUIRE_FALSE(application_schema_detail::SupportedEndpointMethod<
                       ^^AnnotationEligibilityExamples::BorrowedResult>);
  STATIC_REQUIRE_FALSE(application_schema_detail::SupportedEndpointMethod<
                       ^^AnnotationEligibilityExamples::VolatileEndpoint>);
  STATIC_REQUIRE_FALSE(application_schema_detail::SupportedEndpointMethod<
                       ^^AnnotationEligibilityExamples::RefEndpoint>);
  STATIC_REQUIRE_FALSE(AnnotationEligibilityExamples::private_eligible());
  STATIC_REQUIRE(application_schema_detail::SupportedEndpointMethod<^^CommandSystem::Clear>);
  STATIC_REQUIRE(application_schema_detail::SupportedEndpointMethod<^^MixedReceiptSystem::Inspect>);
  STATIC_REQUIRE(application_schema_detail::SupportedEndpointMethod<^^MixedReceiptSystem::Start>);
  STATIC_REQUIRE(application_schema_detail::SupportedEndpointMethod<^^MixedReceiptSystem::Query>);
  STATIC_REQUIRE(
      application_schema_detail::SupportedEndpointMethod<^^AdditionalSyntheticSystem::Confidence>);
  STATIC_REQUIRE(application_schema_detail::SupportedSnapshotMethod<^^CounterSystem::snapshot>);
  STATIC_REQUIRE_FALSE(
      application_schema_detail::SupportedSnapshotMethod<^^MixedReceiptSystem::Start>);
  using Descriptor = application_schema_detail::SystemSnapshotDescriptor<MixedReceiptSystem>;
  STATIC_REQUIRE(std::same_as<Descriptor::signature::owner_type, MixedReceiptSystem>);
  STATIC_REQUIRE(std::same_as<Descriptor::native_result_type, NativeReceipt>);
  STATIC_REQUIRE(std::same_as<Descriptor::result_type, LogicalReceipt>);
  STATIC_REQUIRE(std::same_as<Descriptor::signature::request_type, void>);
  STATIC_REQUIRE(Descriptor::method == &MixedReceiptSystem::snapshot);
  STATIC_REQUIRE(Descriptor::byte_budget == 256U);
  STATIC_REQUIRE(application_schema_detail::system_methods<CommandSystem>.snapshots.empty());
  STATIC_REQUIRE(
      application_schema_detail::system_methods<DuplicateSnapshotSystem>.snapshots.size() == 2U);
  STATIC_REQUIRE_FALSE(application_schema_detail::SupportedEndpointMethod<
                       ^^AnnotationEligibilityExamples::StaticEndpoint>);
  STATIC_REQUIRE(application_schema_detail::system_methods<MixedReceiptSystem>.endpoints.size() ==
                 3U);
  STATIC_REQUIRE(application_schema_detail::system_methods<MixedReceiptSystem>.endpoints[1] ==
                 ^^MixedReceiptSystem::Inspect);
  STATIC_REQUIRE(application_schema_detail::system_method_eligible<
                 ^^AnnotationEligibilityExamples::ValidEndpoint>());
  STATIC_REQUIRE_FALSE(application_schema_detail::system_method_eligible<
                       ^^AnnotationEligibilityExamples::StaticEndpoint>());
  STATIC_REQUIRE(application_schema_detail::endpoint_annotation_count<
                     ^^AnnotationEligibilityExamples::StaticEndpoint>() == 1U);
  STATIC_REQUIRE(application_schema_detail::system_method_eligible<
                 ^^AnnotationEligibilityExamples::ValidSnapshot>());
  STATIC_REQUIRE(application_schema_detail::SupportedSnapshotMethod<
                 ^^AnnotationEligibilityExamples::ValidSnapshot>);
  STATIC_REQUIRE_FALSE(application_schema_detail::SupportedSnapshotMethod<
                       ^^AnnotationEligibilityExamples::RefQualifiedSnapshot>);
  STATIC_REQUIRE_FALSE(application_schema_detail::system_method_eligible<
                       ^^AnnotationEligibilityExamples::StaticSnapshot>());
  STATIC_REQUIRE(
      application_schema_detail::annotation_count<^^AnnotationEligibilityExamples::StaticSnapshot,
                                                  contracts::reflection::Snapshot>() == 1U);
  STATIC_REQUIRE(application_schema_detail::annotation_count<^^CounterChanged,
                                                             contracts::reflection::Event>() == 1U);
  STATIC_REQUIRE(
      application_schema_detail::BudgetedSnapshot<^^AnnotationEligibilityExamples::ValidSnapshot>);
  STATIC_REQUIRE_FALSE(
      application_schema_detail::BudgetedSnapshot<^^AnnotationEligibilityExamples::MissingBudget>);
  STATIC_REQUIRE_FALSE(
      application_schema_detail::SingleEndpointRole<^^AnnotationEligibilityExamples::Ambiguous>);
  STATIC_REQUIRE_FALSE(ApplicationIntentSurface<OverloadedComposition>::HasUniqueStableIds());
  STATIC_REQUIRE_FALSE(reflect::reflected_policies_are_valid<IncompatibleUnitField>());
  STATIC_REQUIRE_FALSE(
      application_schema_detail::runtime_boundary_projectable<std::span<const std::byte>>());
  STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<
                       std::span<const std::uint16_t, 2U>>());
  STATIC_REQUIRE_FALSE(application_schema_detail::runtime_boundary_projectable<
                       std::span<const std::uint16_t, 2U>>());
  namespace schema = application_schema_detail;
  using BoundedBytes = std::inplace_vector<std::uint8_t, 2U>;
  using EmptyBounded = std::inplace_vector<std::uint16_t, 0U>;
  using EmptyFixed = std::array<std::uint16_t, 0U>;
  STATIC_REQUIRE(std::same_as<reflect::IsInplaceVector<BoundedBytes>::value_type, std::uint8_t>);
  STATIC_REQUIRE(reflect::IsInplaceVector<BoundedBytes>::capacity == 2U);
  STATIC_REQUIRE_FALSE(reflect::IsInplaceVector<const BoundedBytes>::value);
  STATIC_REQUIRE_FALSE(reflect::IsInplaceVector<BoundedBytes&>::value);
  STATIC_REQUIRE_FALSE(reflect::IsInplaceVector<std::vector<std::uint8_t>>::value);
  STATIC_REQUIRE(schema::runtime_boundary_projectable<const BoundedBytes&>());
  STATIC_REQUIRE_FALSE(schema::catalog_boundary_projectable<BoundedBytes>());
  STATIC_REQUIRE_FALSE(schema::ByteSequence<BoundedBytes>::value);
  STATIC_REQUIRE(schema::Sequence<BoundedBytes>::extent == 2U);
  STATIC_REQUIRE_FALSE(schema::StaticArray<BoundedBytes>::value);
  STATIC_REQUIRE(schema::runtime_boundary_projectable<EmptyBounded>());
  STATIC_REQUIRE(schema::runtime_boundary_projectable<EmptyFixed>());
  STATIC_REQUIRE(schema::Sequence<EmptyBounded>::bounded);
  STATIC_REQUIRE(schema::Sequence<EmptyBounded>::extent == 0U);
  STATIC_REQUIRE(schema::StaticArray<EmptyFixed>::value);
  STATIC_REQUIRE(schema::Sequence<EmptyFixed>::extent == 0U);
  STATIC_REQUIRE_FALSE(schema::Sequence<std::vector<std::uint16_t>>::bounded);
  STATIC_REQUIRE(std::same_as<common::IsVector<std::pmr::vector<int>>::value_type, int>);
  STATIC_REQUIRE(std::same_as<common::IsSpan<std::span<const int>>::value_type, const int>);
  STATIC_REQUIRE(common::IsSpan<std::span<int>>::extent == std::dynamic_extent);
  STATIC_REQUIRE(common::IsArray<std::array<float, 4U>>::extent == 4U);
  STATIC_REQUIRE(reflect::kByteSequence<const std::span<const std::byte, 2U>&>);
  STATIC_REQUIRE_FALSE(reflect::kByteSequence<std::vector<char>>);
  STATIC_REQUIRE_FALSE(reflect::kByteSequence<std::span<volatile std::uint8_t>>);
}

TEST_CASE("annotation fingerprints preserve encoded identifiers typed values and order", tags) {
  using Annotations = reflect::MaterializedAnnotations<
      reflect::Minimum<std::int32_t>{-2}, reflect::Maximum<std::uint16_t>{7U}, reflect::Finite{},
      reflect::MinBytes{1U}, reflect::MaxBytes{8U}, reflect::MaxItems{3U},
      reflect::Presentation<reflect::PresentationKind::Norm>{}, reflect::RuntimeDestination{},
      contracts::PredictionSourcePath{contracts::SourceKind::VideoFile},
      policies::feature_scope(contracts::FeatureId::Live, contracts::FeatureId::Train),
      policies::OperationStateField{policies::OperationStateSemantic::Terminal},
      policies::ProgressField{policies::ProgressFieldSemantic::Total}>;
  STATIC_REQUIRE(Annotations::annotation_count == 12U);
  application_schema_detail::FingerprintSink actual;
  application_schema_detail::append_annotations<Annotations>(actual);
  application_schema_detail::FingerprintSink expected;
  // The existing encoding reflects the local A alias, whose identifier is A.
  // Preserve those deployed bytes while checking typed values and visit order.
  expected.append("A");
  expected.append_number(std::int32_t{-2});
  expected.append("A");
  expected.append_number(std::uint16_t{7U});
  expected.append("A");
  expected.append("A");
  expected.append_number(std::size_t{1U});
  expected.append("A");
  expected.append_number(std::size_t{8U});
  expected.append("A");
  expected.append_number(std::size_t{3U});
  expected.append("A");
  expected.append_number(std::uint8_t{5U});
  expected.append("A");
  expected.append("A");
  expected.append_number(std::uint8_t{4U});
  expected.append("A");
  expected.append_number(std::size_t{2U});
  expected.append_number(std::uint8_t{5U});
  expected.append_number(std::uint8_t{0U});
  expected.append("A");
  expected.append_number(std::uint8_t{2U});
  expected.append("A");
  expected.append_number(std::uint8_t{3U});
  CHECK(actual.words() == expected.words());
}

TEST_CASE("workflow annotations distinguish inherited scope from invalid explicit values", tags) {
  using contracts::FeatureId;
  constexpr auto all = policies::all_feature_scope();
  STATIC_REQUIRE(all.values == std::array{FeatureId::Train, FeatureId::Validate, FeatureId::Predict,
                                          FeatureId::Annotate, FeatureId::Export, FeatureId::Live,
                                          FeatureId::Explore});
  STATIC_REQUIRE_FALSE(policies::reflected_workflow_policy<CounterSnapshot>().has_value());
  constexpr auto ordered = policies::reflected_workflow_policy<
      contracts::WorkflowIntent<FeatureId::Live, FeatureId::Train>>();
  STATIC_REQUIRE(ordered && ordered->valid());
  STATIC_REQUIRE(ordered->count == 2U);
  STATIC_REQUIRE(ordered->workflows[0] == FeatureId::Live);
  STATIC_REQUIRE(ordered->workflows[1] == FeatureId::Train);
  STATIC_REQUIRE_FALSE(ordered->allows(FeatureId::Validate));
  constexpr auto invalid = [](auto... annotations) {
    std::optional<policies::ReflectedWorkflowPolicy> scope;
    (policies::collect_workflow_scope(scope, annotations), ...);
    return scope && !scope->valid();
  };
  STATIC_REQUIRE(invalid(policies::FeatureScope<0U>{}));
  STATIC_REQUIRE(invalid(policies::FeatureScope<contracts::kFeatureCount + 1U>{}));
  STATIC_REQUIRE(invalid(policies::feature_scope(static_cast<FeatureId>(255U))));
  STATIC_REQUIRE(invalid(policies::feature_scope(FeatureId::Live, FeatureId::Live)));
  STATIC_REQUIRE(invalid(policies::feature_scope(FeatureId::Live),
                         policies::feature_scope(FeatureId::Predict)));
  STATIC_REQUIRE(invalid(policies::FeatureScope<0U>{}, all));
}

TEST_CASE("protocol-17 fingerprint is deterministic and covers stable composition identity", tags) {
  STATIC_REQUIRE(kBrowserProtocolVersion == 17U);
  CHECK(application_schema_fingerprint<ApplicationSystems>().words ==
        std::array<std::uint64_t, 2U>{15718682675383671255ULL, 456455031026361936ULL});
  STATIC_REQUIRE(serial::compact_shape<WorkspaceMouse> == serial::CompactShape::Object);
  STATIC_REQUIRE(serial::compact_shape<ExploreViewportUpdate> == serial::CompactShape::Object);
  STATIC_REQUIRE(serial::compact_shape<std::array<std::uint16_t, 2U>> ==
                 serial::CompactShape::Sequence);
  STATIC_REQUIRE(serial::compact_shape<const std::inplace_vector<std::uint8_t, 2U>&> ==
                 serial::CompactShape::Sequence);
  STATIC_REQUIRE(serial::compact_shape<std::vector<AnnotationPointer>> ==
                 serial::CompactShape::Unsupported);
  STATIC_REQUIRE(serial::compact_shape<std::string> == serial::CompactShape::Unsupported);
  STATIC_REQUIRE(serial::compact_shape<wire::Value> == serial::CompactShape::Unsupported);
  STATIC_REQUIRE(serial::compact_shape<std::variant<AnnotationPointer>> ==
                 serial::CompactShape::Variant);
  STATIC_REQUIRE(serial::compact_shape<long double> == serial::CompactShape::Unsupported);
  STATIC_REQUIRE(serial::compact_maximum_cbor_bytes<WorkspaceMouse>() <= kMaxIntentValueBytes);
  const auto structural = []<class T>() {
    application_schema_detail::FingerprintSink sink;
    application_schema_detail::append_type<T>(sink);
    return sink.words();
  };
  CHECK(structural.template operator()<std::string>() ==
        structural.template operator()<std::filesystem::path>());
  using Train = contracts::WorkflowIntent<contracts::FeatureId::Train>;
  CHECK(structural.template operator()<Train>() == structural.template operator()<const Train&>());
  CHECK(structural.template operator()<Train>() !=
        structural.template operator()<contracts::ExportWorkflowIntent>());
  CHECK(structural.template operator()<std::array<std::uint16_t, 2U>>() !=
        structural.template operator()<std::array<std::uint16_t, 3U>>());
  CHECK(structural.template operator()<std::array<std::uint16_t, 2U>>() !=
        structural.template operator()<std::array<std::uint32_t, 2U>>());
  CHECK(structural.template operator()<std::array<std::uint16_t, 2U>>() !=
        structural.template operator()<std::inplace_vector<std::uint16_t, 2U>>());
  CHECK(structural.template operator()<std::array<std::uint16_t, 0U>>() !=
        structural.template operator()<std::inplace_vector<std::uint16_t, 0U>>());
  CHECK(structural.template operator()<std::inplace_vector<std::uint16_t, 0U>>() !=
        structural.template operator()<std::vector<std::uint16_t>>());
  application_schema_detail::FingerprintSink default_value;
  application_schema_detail::append_wire_value(default_value, wire::Value{std::uint64_t{7U}});
  application_schema_detail::FingerprintSink expected_default;
  expected_default.append("integer");
  expected_default.append_number(sizeof(std::uint64_t));
  expected_default.append_number(false);
  expected_default.append_number(std::uint64_t{7U});
  CHECK(default_value.words() == expected_default.words());
  const auto repeated = []<class First, class Second>() {
    application_schema_detail::FingerprintSink sink;
    application_schema_detail::append_type<First>(sink);
    application_schema_detail::append_type<Second>(sink);
    return sink.words();
  };
  CHECK(
      (repeated.template operator()<std::optional<std::uint16_t>, std::optional<std::uint32_t>>() !=
       repeated.template operator()<std::optional<std::uint32_t>, std::optional<std::uint16_t>>()));
  const auto object_order = [](const bool reverse) {
    using Sink = application_schema_detail::FingerprintSink;
    std::vector<std::function<void(Sink&)>> fields;
    auto field = [&]<class, class Declaration>(const auto& fact) {
      fields.emplace_back([fact](Sink& sink) {
        sink.append(fact.member_name);
        application_schema_detail::append_constraint(sink, fact.constraint);
        sink.append_number(static_cast<std::uint8_t>(fact.presentation));
        application_schema_detail::append_annotations<Declaration>(sink);
        application_schema_detail::append_type<typename Declaration::member_type>(sink);
      });
    };
    reflect::visit_owned_record_fields<IntentField>(field);
    if (reverse)
      std::ranges::reverse(fields);
    Sink sink;
    sink.append("type");
    sink.append("object");
    sink.append_number(fields.size());
    for (const auto& append : fields)
      append(sink);
    sink.append("end-type");
    return sink.words();
  };
  CHECK(object_order(false) == structural.template operator()<IntentField>());
  CHECK(object_order(true) != object_order(false));
  const auto verify_variant = [&]<class Variant>() {
    application_schema_detail::FingerprintSink expected;
    expected.append("type");
    expected.append("variant");
    expected.append_number(std::variant_size_v<Variant>);
    application_schema_detail::Variant<Variant>::Visit([&]<class Alternative>() {
      expected.append(std::meta::identifier_of(^^Alternative));
      application_schema_detail::append_type<Alternative>(expected);
    });
    expected.append("end-type");
    CHECK(expected.words() == structural.template operator()<Variant>());
  };
  verify_variant.template operator()<ClientRecord>();
  verify_variant.template operator()<ServerRecord>();
  application_schema_detail::FingerprintSink actual_enum;
  application_schema_detail::append_type<policies::EventDelivery>(actual_enum);
  for (const bool reassign : {false, true}) {
    application_schema_detail::FingerprintSink expected_enum;
    expected_enum.append("type");
    expected_enum.append(
        "enum");  // CLEANUP-IGNORE: This altered-enum oracle independently verifies the production fingerprint.
    using Underlying = std::underlying_type_t<policies::EventDelivery>;
    expected_enum.append_number(sizeof(Underlying));
    expected_enum.append_number(std::is_signed_v<Underlying>);
    expected_enum.append_number(reflect::enum_entries<policies::EventDelivery>().size());
    for (const auto entry : reflect::enum_entries<policies::EventDelivery>()) {
      expected_enum.append(entry.name);
      expected_enum.append_number(
          static_cast<Underlying>(static_cast<Underlying>(entry.value) + (reassign ? 1U : 0U)));
    }
    expected_enum.append("end-type");
    CHECK((actual_enum.words() == expected_enum.words()) == !reassign);
  }
  const auto first = application_schema_fingerprint<TestSettingsSystems>();
  const auto second = application_schema_fingerprint<TestSettingsSystems>();
  const auto changed = application_schema_fingerprint<ChangedTestSettingsSystems>();
  CHECK(first == second);
  CHECK(first != changed);
  CHECK(first.words[0] != 0U);
  CHECK(first.words[1] != 0U);
  const auto settings_facts = []<class Composition>() {
    std::vector<std::pair<std::string, std::uint64_t>> leaves;
    ApplicationSchema<Composition>::VisitApplicationSettingsLeaves(
        [&]<class Owner, class Declaration, class Member>(const contracts::SettingsLeafFact& fact) {
          leaves.emplace_back(fact.path, fact.stable_id);
        });
    std::vector<std::pair<std::string, std::uint32_t>> defaults;
    ApplicationSchema<Composition>::VisitApplicationSettingsDefaults(
        [&]<class Owner, class Declaration, class Member>(
            const contracts::SettingsDefaultFact& fact, const Member& value) {
          if constexpr (std::same_as<Member, std::uint32_t>)
            defaults.emplace_back(fact.path, value);
        });
    return std::pair{leaves, defaults};
  };
  CHECK(settings_facts.template operator()<TestSettingsSystems>() ==
        settings_facts.template operator()<ChangedTestSettingsSystems>());
}

TEST_CASE(
    "application fingerprint includes canonical integration command identity and complete policy",
    tags) {
  const auto schema = application_schema_detail::application_schema_sink<TestSettingsSystems>();
  const auto with_policy = [&]<class Kind>() {
    auto sink = schema;
    application_schema_detail::append_integration_command_policy<Kind>(sink);
    return ApplicationSchemaFingerprint{sink.words()};
  };
  const auto baseline = with_policy.template operator()<IntegrationPolicyBaseline>();
  CHECK(baseline == with_policy.template operator()<IntegrationPolicyBaseline>());
  CHECK(baseline == with_policy.template operator()<IntegrationPolicyUnchanged>());
  CHECK(baseline != with_policy.template operator()<IntegrationPolicyServer>());
  CHECK(baseline != with_policy.template operator()<IntegrationPolicyReadGeneration>());
  CHECK(baseline != with_policy.template operator()<IntegrationPolicyCompiledIndex>());
  CHECK(baseline != with_policy.template operator()<IntegrationPolicyRenamed>());
  CHECK(baseline != with_policy.template operator()<IntegrationPolicyReassigned>());
  const auto canonical = with_policy.template operator()<contracts::IntegrationControlKind>();
  const auto actual = application_schema_fingerprint<TestSettingsSystems>();
  CHECK(actual == canonical);
  CHECK(actual != ApplicationSchemaFingerprint{schema.words()});
}

TEST_CASE("interaction opcodes are dense, reversible and reject non-interaction identities",
          "[controller][browser][reflection][routing]") {
  const auto emit = [](ApplicationBindingWriter& writer) {
    record_emission::emit_client_records<RoutingSystems>(writer, []<class>() {});
  };
  const auto output = binding_text(emit);
  const RustTokens text(output);
  CHECK(text.body("pub struct IntentField") == "pub field_id: u64, pub value: Value,");
  CHECK(text.body("pub struct Intent") ==
        "pub correlation: u64, pub endpoint_id: u64, pub fields: Vec<IntentField>,");
  CHECK(text.body("pub struct Interaction") ==
        "pub endpoint_id: u64, pub value: crate::application_codec::ByteBuffer,");
  const auto replace = std::to_string(application_stable_id("counter", "Replace"));
  const auto observe = std::to_string(application_stable_id("additional", "Observe"));
  CHECK(text.contains("pub const INTERACTION_COUNT: usize = 2;"));
  CHECK(text.body("pub const fn interaction_endpoint(opcode: u64) -> Option<u64>") ==
        "match opcode { 0 => Some(" + replace + "), 1 => Some(" + observe + "), _ => None }");
  CHECK(text.body("pub const fn interaction_opcode(endpoint: u64) -> Option<usize>") ==
        "match endpoint { " + replace + " => Some(0), " + observe + " => Some(1), _ => None }");
  CHECK(text.body("pub(crate) fn encode_interaction_record(input: "
                  "crate::protocol::client_records::InteractionInput<'_>, output: &mut Vec<u8>) -> "
                  "Result<(), crate::protocol::ProtocolError>")
            .contains("let opcode = interaction_opcode(endpoint);"));
  for (const auto symbol :
       {"interaction_endpoint", "interaction_opcode", "INTERACTION_COUNT", "ClientRecord"})
    check_binding_collision("module", symbol, emit);
  check_binding_collision("impl ClientRecord", "from_named", emit);
}

TEST_CASE(
    "static outer routing derives intent and interaction ownership from an endpoint-only "
    "composition",
    "[controller][browser][reflection][routing]") {
  using Endpoints = ApplicationIntentSurface<RoutingSystems>;
  using Counter =
      ReflectedSystem<RoutingSystems,
                      application_system_member<RoutingSystems, &RoutingSystems::counter>()>;
  using Replace = Endpoints::unique_interaction<Counter, Increment>;
  STATIC_REQUIRE(Replace::method == &CounterSystem::Replace);
  STATIC_REQUIRE(std::same_as<Endpoints::unique_interaction<Counter, SyntheticRequest>, void>);
  using Ambiguous = ApplicationEndpointSurface<Replace, Replace>;
  STATIC_REQUIRE(std::same_as<Ambiguous::unique_interaction<Counter, Increment>, void>);
  const auto generated = binding_text(emit_application_outer_routing<RoutingSystems>);
  const RustTokens text(generated);
  const auto check_intent_names = [](const RustTokens& part) {
    CHECK(part.contains("CounterIncrementBy"));
    CHECK(part.contains("AdditionalApply"));
    CHECK_FALSE(part.contains("CounterReplace"));
    CHECK_FALSE(part.contains("AdditionalObserve"));
  };
  const auto endpoints = text.body("pub enum ApplicationEndpoint");
  CHECK(endpoints.contains("CounterReplace"));
  CHECK(endpoints.contains("AdditionalObserve"));
  check_intent_names(text.body("pub enum ApplicationIntentEndpoint"));
  REQUIRE(text.contains(
      "pub const fn application_endpoint_stable_id(endpoint: ApplicationEndpoint) -> u64 {"));
  const auto decode = text.body(
      "pub const fn decode_application_intent_endpoint(stable_id: u64) -> "
      "Option<ApplicationIntentEndpoint>");
  CHECK(decode.contains(std::to_string(application_stable_id("counter", "IncrementBy"))));
  CHECK(decode.contains(std::to_string(application_stable_id("additional", "Apply"))));
  CHECK_FALSE(decode.contains(std::to_string(application_stable_id("counter", "Replace"))));
  CHECK_FALSE(decode.contains(std::to_string(application_stable_id("additional", "Observe"))));
  REQUIRE(
      text.contains("pub const fn application_intent_endpoint_stable_id(endpoint: "
                    "ApplicationIntentEndpoint) -> u64 {"));
  const auto interactions = text.body(
      "pub const fn application_interaction_system(stable_id: u64) -> Option<ApplicationSystem>");
  CHECK(interactions.contains(std::to_string(application_stable_id("counter", "Replace")) +
                              " => Some(ApplicationSystem::Counter)"));
  CHECK(interactions.contains(std::to_string(application_stable_id("additional", "Observe")) +
                              " => Some(ApplicationSystem::Additional)"));
  CHECK_FALSE(
      interactions.contains(std::to_string(application_stable_id("counter", "IncrementBy"))));
  CHECK_FALSE(interactions.contains(std::to_string(application_stable_id("additional", "Apply"))));
  CHECK(interactions.contains("_ => None"));
  check_intent_names(
      text.body("pub const fn application_reply_endpoint(reply: &ApplicationReply) -> "
                "ApplicationIntentEndpoint"));
  REQUIRE(
      text.contains("pub fn decode_application_snapshot(system_id: u64, value: Value) -> "
                    "Result<ApplicationSnapshot, String> {"));
  const auto requests = text.body("pub mod request");
  check_intent_names(requests);
  REQUIRE(text.contains("#[derive(Debug, Clone, PartialEq)] pub enum ApplicationSnapshot {"));
  CHECK(requests.contains("pub trait Intent: sealed::Sealed"));
  CHECK(requests.contains("pub struct CounterIncrementBy(pub super::Increment)"));
  CHECK(requests.contains("pub struct AdditionalConfidence(pub super::SyntheticRequest)"));
  CHECK(requests.body("impl Intent for AdditionalConfidence")
            .contains("super::encode_additional_Confidence(correlation, self.0)"));
  const auto apply_request = requests.body("impl Intent for AdditionalApply");
  CHECK(apply_request.contains("super::ApplicationIntentEndpoint::AdditionalApply"));
  CHECK(apply_request.contains("super::encode_additional_Apply(correlation, self.0)"));
  CHECK(text.body("pub enum ApplicationReply") ==
        "CounterIncrementBy(i32), AdditionalApply(u32), AdditionalConfidence(f32),");
  CHECK(text.contains(
      "fn project_counter_event(&mut self, event: CounterApplicationEvent) -> Result<(), Error>"));
  CHECK(
      text.contains("fn project_additional_reply(&mut self, correlation: u64, reply: "
                    "AdditionalApplicationReply) -> Result<(), Error>"));
  CHECK(
      text.contains("event: ApplicationEvent) -> Result<(), Error> where T: "
                    "ApplicationProjection<Error> { match event"));
  CHECK(
      text.contains("reply: ApplicationReply) -> Result<(), Error> where T: "
                    "ApplicationProjection<Error> { match reply"));
  CHECK_FALSE(text.contains("into_snapshot"));
  CHECK(text.contains(
      "ApplicationEvent::CounterCounterChanged(value) => "
      "target.project_counter_event(CounterApplicationEvent::CounterChanged(value))"));
  CHECK(text.contains(
      "ApplicationReply::AdditionalApply(value) => target.project_additional_reply(correlation, "
      "AdditionalApplicationReply::Apply(value))"));
  for (const auto& [scope, name] : std::array{
         std::pair{"module request", "CounterIncrementBy"},
         std::pair{"module", "CounterApplicationEvent"},
         std::pair{"enum ApplicationEndpoint", "CounterReplace"},
         std::pair{"enum ApplicationEndpoint", "CounterIncrementBy"},
         std::pair{"enum ApplicationSnapshot", "Counter"},
         std::pair{"enum ApplicationEvent", "CounterCounterChanged"},
         std::pair{"enum ApplicationReply", "AdditionalApply"},
         std::pair{"enum AdditionalApplicationReply", "Apply"},
       }) {
    check_binding_collision(scope, name, emit_application_outer_routing<RoutingSystems>);
  }
  const std::array fixture_constants{
    std::pair{"SYSTEM_Counter", application_stable_id("counter")},
    std::pair{"SYSTEM_Additional", application_stable_id("additional")},
    std::pair{"ENDPOINT_Counter_IncrementBy", application_stable_id("counter", "IncrementBy")},
    std::pair{"ENDPOINT_Counter_Replace", application_stable_id("counter", "Replace")},
    std::pair{"ENDPOINT_Additional_Apply", application_stable_id("additional", "Apply")},
    std::pair{"ENDPOINT_Additional_Confidence", application_stable_id("additional", "Confidence")},
    std::pair{"ENDPOINT_Additional_Observe", application_stable_id("additional", "Observe")},
  };
  std::set<std::uint64_t> fixture_ids;
  for (const auto& [symbol, native_id] : fixture_constants) {
    CAPTURE(symbol, native_id);
    CHECK(text.contains("pub const " + std::string(symbol) +
                        ": u64 = " + std::to_string(native_id) + ";"));
    CHECK(fixture_ids.insert(native_id).second);
  }
  CHECK(fixture_ids.size() == fixture_constants.size());
  CHECK_FALSE(text.contains("SCHEMA_FINGERPRINT"));
  using Schema = ApplicationSchema<RoutingSystems>;
  constexpr auto endpoint = application_stable_id("additional", "Confidence");
  constexpr auto confidence = application_field_stable_id(endpoint, "confidence");
  STATIC_REQUIRE(Schema::BootstrapPayloadBudget() == 512U);
  bool discovered = false;
  Schema::VisitEndpoints([&]<class Endpoint>() {
    if constexpr (Endpoint::interaction) {
      STATIC_REQUIRE(Endpoint::replaceable ==
                     std::same_as<typename Endpoint::system_type, AdditionalSyntheticSystem>);
    } else if constexpr (Endpoint::stable_id == endpoint) {
      STATIC_REQUIRE(std::same_as<typename Endpoint::request_type, SyntheticRequest>);
      STATIC_REQUIRE(std::same_as<typename Endpoint::result_type, float>);
      STATIC_REQUIRE(Endpoint::method == &AdditionalSyntheticSystem::Confidence);
      Schema::VisitRequestDefaults<Endpoint>([&]<class Owner, class Declaration, class Member>(
                                                 const ApplicationRequestFieldFact& fact,
                                                 const Member& value) {
        if constexpr (std::same_as<Member, float>) {
          using Expected =
              reflect::MaterializedAnnotations<reflect::Minimum<float>{0.0F},
                                               reflect::Maximum<float>{1.0F}, reflect::Finite{}>;
          STATIC_REQUIRE(std::derived_from<Declaration, Expected>);
          STATIC_REQUIRE(Declaration::pointer == &SyntheticRequest::confidence);
          CHECK(fact.stable_id == confidence);
          CHECK(fact.name == "confidence");
          CHECK(fact.constraint == reflect::FieldConstraint{.finite = true,
                                                            .has_minimum = true,
                                                            .has_maximum = true,
                                                            .minimum = 0.0L,
                                                            .maximum = 1.0L});
          CHECK(value == 0.25F);
          discovered = true;
        }
      });
    }
  });
  REQUIRE(discovered);
  AdditionalSyntheticSystem additional;
  RoutingSystems systems{.additional = &additional};
  Intent command{
    .correlation = 9U,
    .endpoint_id = endpoint,
    .fields = {{application_field_stable_id(endpoint, "value"), wire::Value(std::uint64_t{8})},
               {confidence, wire::Value(0.75)}}};
  const auto reply = dispatch_intent(systems, command);
  REQUIRE(reply.result.has_value());
  CHECK(*reply.result == wire::Value(0.75));
  std::ranges::reverse(command.fields);
  const bool matched = Endpoints::Match<false>(endpoint, [&]<class Endpoint>() {
    if constexpr (Endpoint::stable_id == endpoint) {
      const auto matches =
          application_materializer_detail::gather_request_fields<Schema, Endpoint>(command.fields);
      CHECK(matches[0].value == &command.fields[1].value);
      CHECK(matches[1].value == &command.fields[0].value);
    }
  });
  REQUIRE(matched);
  CHECK(dispatch_intent(systems, command).result == reply.result);
  std::ranges::reverse(command.fields);
  const auto other = application_stable_id("additional", "Apply");
  auto apply = command;
  apply.endpoint_id = other;
  apply.fields[0].value = wire::Value(false);
  apply.fields[0].field_id = application_field_stable_id(other, "value");
  const auto foreign = dispatch_intent(systems, apply);
  REQUIRE(foreign.error);
  CHECK(foreign.error->detail == "intent contains an unknown or duplicate field");
  apply.fields[0] = command.fields[0];
  CHECK_FALSE(dispatch_intent(systems, apply).result);
  apply.fields[0].field_id = application_field_stable_id(other, "value");
  apply.fields[1].field_id = application_field_stable_id(other, "confidence");
  CHECK(dispatch_intent(systems, apply).result == wire::Value(std::uint64_t{8}));
  const auto reject = [&] {
    const auto invalid = dispatch_intent(systems, command);
    REQUIRE(invalid.error.has_value());
    CHECK(invalid.error->category == contracts::ApplicationErrorCategory::InvalidIntent);
    CHECK_FALSE(invalid.result.has_value());
  };
  command.fields.back().value = wire::Value(1.25);
  reject();
  command.fields.back().value = wire::Value(true);
  reject();
  command.fields.back().value = wire::Value(0.75);
  command.fields.push_back(command.fields.back());
  reject();
}

TEST_CASE("Record comparison excludes only the specified member identities", tags) {
  using frameworks::reflection::record_equal_except;
  constexpr InheritedRequest original{}, base_change{{6}, true}, field_change{{4}, false};
  STATIC_REQUIRE(record_equal_except(original, original));
  STATIC_REQUIRE_FALSE(record_equal_except(original, base_change));
  STATIC_REQUIRE(
      record_equal_except<&InheritedRequestBase::inherited_limit>(original, base_change));
  STATIC_REQUIRE_FALSE(
      record_equal_except<&InheritedRequestBase::inherited_limit>(original, field_change));
  STATIC_REQUIRE(record_equal_except<&InheritedRequest::derived_enabled>(original, field_change));
  STATIC_REQUIRE_FALSE(
      record_equal_except<&InheritedRequest::derived_enabled>(original, base_change));
  STATIC_REQUIRE(
      record_equal_except<&InheritedRequest::derived_enabled,
                          &InheritedRequestBase::inherited_limit>(field_change, base_change));
  STATIC_REQUIRE_FALSE(ComparableExcept<InheritedRequest, &InheritedRequest::derived_enabled,
                                        &InheritedRequest::derived_enabled>);
  STATIC_REQUIRE_FALSE(
      ComparableExcept<InheritedRequest, &ChangedInheritedRequestBase::inherited_limit>);
  STATIC_REQUIRE_FALSE(ComparableExcept<ComparisonRequest>);
  STATIC_REQUIRE_FALSE(record_equal_except<&ComparisonRequest::omitted>(ComparisonRequest{},
                                                                        ComparisonRequest{{5}}));
  constexpr AmbiguousSource changed{{4}, {5}};
  STATIC_REQUIRE(record_equal_except<&ChangedInheritedRequestBase::inherited_limit>(
      AmbiguousSource{}, changed));
  STATIC_REQUIRE_FALSE(
      record_equal_except<&InheritedRequestBase::inherited_limit>(AmbiguousSource{}, changed));
  using Sibling =
      reflect::RecordComparison<AmbiguousSource, &InheritedRequestBase::inherited_limit>;
  std::size_t visited = 0;
  Sibling::visit([&]<class Field>(const auto&) {
    STATIC_REQUIRE(Field::pointer == &ChangedInheritedRequestBase::inherited_limit);
    ++visited;
  });
  CHECK(visited == 1U);
  std::vector<std::string_view> pixels;
  ExplorePixelFields::visit([&]<class>(const auto& field) { pixels.push_back(field.member_name); });
  CHECK(pixels == std::vector<std::string_view>{"class_selection", "show_boxes", "show_masks",
                                                "show_keypoints"});
}

TEST_CASE("native record matching precedes Rust identifier escaping in both directions", tags) {
  STATIC_REQUIRE(reflect::record_projection_valid<EscapedTarget, EscapedSource>());
  STATIC_REQUIRE_FALSE(reflect::record_projection_valid<InheritedRequestBase, CounterSnapshot>());
  STATIC_REQUIRE_FALSE(reflect::record_projection_valid<InheritedRequestBase, AmbiguousSource>());
  STATIC_REQUIRE_FALSE(reflect::record_projection_valid<AmbiguousSource, InheritedRequestBase>());
  STATIC_REQUIRE_FALSE(
      reflect::record_projection_valid<InheritedRequestBase, InheritedSettingsBase>());
  STATIC_REQUIRE_FALSE(reflect::record_projection_valid<EscapedAlias, EscapedSource>());
  STATIC_REQUIRE(
      std::same_as<reflect::matching_record_field_t<EscapedSource, &EscapedAlias::bo_x>, void>);
  STATIC_REQUIRE(
      reflect::matching_record_field_t<InheritedSettingsBase,
                                       &InheritedRequestBase::inherited_limit>::pointer ==
      &InheritedSettingsBase::inherited_limit);
  constexpr auto target = reflect::project_record<EscapedTarget>(EscapedSource{});
  STATIC_REQUIRE(target.inherited_limit == 4);
  STATIC_REQUIRE(target.box == 9U);
  CHECK(rust_identifier("bo_x", false) == "box_");
  CHECK(rust_identifier("box", false) == rust_identifier("bo_x", false));
  const auto output = binding_text(emit_record_projection<EscapedSource, EscapedTarget>);
  const RustTokens projection(output);
  CHECK(projection.contains(
      "impl From<&EscapedSource> for EscapedTarget { fn from(source: &EscapedSource) -> Self { "
      "Self { "
      "box_: source.box_.clone(), inheritedlimit: source.inheritedlimit.clone(), } } }"));
  CHECK(projection.body("impl EscapedTarget")
            .body("pub fn apply_to(&self, target: &mut EscapedSource)") ==
        "target.box_ = self.box_.clone(); target.inheritedlimit = self.inheritedlimit.clone();");
  for (const auto method : {"apply_to", "apply_into", "matches_snapshot"})
    check_binding_collision("impl EscapedTarget", method,
                            emit_record_projection<EscapedSource, EscapedTarget>);
  using BoxOnly = reflect::RecordComparison<EscapedSource, &InheritedRequestBase::inherited_limit>;
  ApplicationBindingSection comparison;
  ApplicationBindingWriter borrowed(comparison);
  emit_record_comparison<BoxOnly>(borrowed, "same_pixels");
  CHECK(RustTokens(comparison.view()) ==
        "impl EscapedSource { pub fn same_pixels(&self, source: &EscapedSource) -> bool { true && "
        "self.box_ == source.box_ } }");
  emit_record_comparison<ExplorePixelFields>(borrowed, "same_pixels");
  const RustTokens pixels(comparison.view());
  CHECK(pixels.body("impl ExploreOverlay")
            .body("pub fn same_pixels(&self, source: &ExploreOverlay) -> bool")
            .contains("self.classselection == source.classselection"));
  CHECK_FALSE(pixels.contains("showlabels"));
  CHECK_FALSE(pixels.contains("clone()"));
  CHECK_FALSE(pixels.contains("target:"));
  check_binding_collision("impl ExploreOverlay", "same_pixels", [](auto& writer) {
    emit_record_comparison<ExplorePixelFields>(writer, "same_pixels");
  });
}

TEST_CASE("Validation control grouping is exhaustive and local to binding generation", tags) {
  using Field = control::ValidationField;
  using Missing = reflect::MaterializedAnnotations<>;
  using Duplicate =
      reflect::MaterializedAnnotations<Field{Field::Selection}, Field{Field::Independent}>;
  using Invalid = reflect::MaterializedAnnotations<Field{static_cast<Field::Group>(255)}>;
  STATIC_REQUIRE_FALSE(control::validation_field_group<Missing>().has_value());
  STATIC_REQUIRE_FALSE(control::validation_field_group<Duplicate>().has_value());
  STATIC_REQUIRE_FALSE(control::validation_field_group<Invalid>().has_value());
  std::array<std::vector<std::string_view>, 3> groups;
  control::visit_validation_fields(
      [&]<auto group>(const auto& field) { groups[group].push_back(field.member_name); });
  CHECK(groups[Field::Selection] == std::vector<std::string_view>{"sample_selection_revision",
                                                                  "content_identity", "detail",
                                                                  "selected", "sample_identities",
                                                                  "sample_available", "overlays"});
  CHECK(groups[Field::Evaluation] ==
        std::vector<std::string_view>{"metrics", "deployment", "detail_rows"});
  CHECK(groups[Field::Independent] ==
        std::vector<std::string_view>{"operation", "execution", "overlay_selection"});
  application_schema_detail::FingerprintSink before, after;
  using Minimum = reflect::Minimum<std::int32_t>;
  application_schema_detail::append_annotations<reflect::MaterializedAnnotations<Minimum{1}>>(
      before);
  application_schema_detail::append_annotations<
      reflect::MaterializedAnnotations<Field{Field::Selection}, Minimum{1}>>(after);
  CHECK(before.words() == after.words());
  BorrowedRecordProjection subset("copy_sample_selection_to", "matches_sample_selection");
  const auto escaped = rust_identifier("box", false);
  subset.add(escaped, escaped);
  const auto emit = [&](ApplicationBindingWriter& writer) {
    subset.emit<EscapedSource>(writer);
  };
  const auto output = binding_text(emit);
  const RustTokens methods(output);
  CHECK(methods.body("impl EscapedSource") ==
        "pub fn copy_sample_selection_to(&self, target: &mut EscapedSource) { target.box_ = "
        "self.box_.clone(); } "
        "pub fn matches_sample_selection(&self, source: &EscapedSource) -> bool { true && "
        "self.box_ == source.box_ }");
  CHECK_FALSE(methods.contains("inheritedlimit"));
  for (const auto method : {"copy_sample_selection_to", "matches_sample_selection"})
    check_binding_collision("impl EscapedSource", method, emit);
  check_binding_collision("impl EscapedSource", "copy_evaluation_to", [](auto& writer) {
    BorrowedRecordProjection("copy_evaluation_to").emit<EscapedSource>(writer);
  });
}

TEST_CASE("Constraint projections preserve native bounds and both Rust field spellings", tags) {
  const reflect::FieldConstraint constraint{
    .finite = true,
    .has_minimum = true,
    .minimum = 0.L,
    .maximum = 9.25L,
    .minimum_bytes = 2U,
    .maximum_bytes = 11U,
    .maximum_items = 17U,
  };
  ApplicationBindingSection output;
  ApplicationBindingWriter definitions(output);
  CHECK(definitions.reserve("module", "Row", "first"));
  CHECK_FALSE(definitions.reserve("module", "Row", "first"));
  CHECK(definitions.reserve("nested", "Row", "first"));
  CHECK_THROWS_WITH((void)definitions.reserve("module", "Row", "second"),
                    "Rust symbol collision in module for `Row` between `first` and `second`");
  emit_budget(definitions, "LIMIT", 17U);
  CHECK_THROWS_AS(emit_budget(definitions, "LIMIT", 18U), std::logic_error);
  CHECK_THROWS_AS(
      emit_metadata_struct(definitions, "Repeated", "fixture", {{"key", "u64"}, {"key", "u64"}}),
      std::logic_error);
  CHECK(output.view() == "pub const LIMIT: usize = 17;\n");
  for (const auto names : {ConstraintNames::Compact, ConstraintNames::Settings}) {
    ApplicationBindingSection row;
    ApplicationBindingWriter writer(row);
    const auto emit = [&](ApplicationBindingWriter& target) {
      emit_metadata_struct(target, "Row", "test record", {{"key", "u64"}, {.constraints = names}});
    };
    emit(writer);
    const auto sizes =
        names == ConstraintNames::Compact
            ? "pub min_bytes: usize, pub max_bytes: usize, pub max_items: usize"
            : "pub minimum_bytes: usize, pub maximum_bytes: usize, pub maximum_items: usize";
    const auto original = row.str();
    CHECK(RustTokens(original).body("pub struct Row") ==
          std::string("pub key: u64, pub finite: bool, pub minimum: Option<f64>, pub maximum: "
                      "Option<f64>, ") +
              sizes);
    CHECK_THROWS_AS(emit(writer), std::logic_error);
    CHECK(row.view() == original);
    for (const auto field : {"key", "finite"})
      check_binding_collision("struct Row", field, emit);
    std::ostringstream values;
    emit_constraint_fields(values, constraint, names);
    CHECK(values.view().starts_with(
        "finite: true, minimum: Some(0.0000000000000000), maximum: None, "));
    CHECK(values.view().ends_with(names == ConstraintNames::Compact
                                      ? "min_bytes: 2, max_bytes: 11, max_items: 17"
                                      : "minimum_bytes: 2, maximum_bytes: 11, maximum_items: 17"));
  }
  std::ostringstream maximum;
  emit_constraint_fields(maximum, {.has_maximum = true, .maximum = 0.L}, ConstraintNames::Settings);
  CHECK(maximum.view().starts_with(
      "finite: false, minimum: None, maximum: Some(0.0000000000000000), "));
  std::ostringstream copy;
  emit_constraint_copy(copy);
  CHECK(copy.view() ==
        ", finite: self.finite, minimum: self.minimum, maximum: self.maximum, minimum_bytes: "
        "self.minimum_bytes, maximum_bytes: self.maximum_bytes, maximum_items: self.maximum_items");
  application_schema_detail::FingerprintSink actual, expected;
  application_schema_detail::append_constraint(actual, constraint);
  expected.append_number(true);
  expected.append_number(true);
  expected.append_number(false);
  expected.append_number(0.L);
  expected.append_number(9.25L);
  for (std::size_t size : {2U, 11U, 17U})
    expected.append_number(size);
  CHECK(actual.words() == expected.words());
}

TEST_CASE("Only native snapshot-only owners project an exhaustive consuming reply",
          "[controller][browser][reflection][routing]") {
  const auto output = binding_text(emit_application_outer_routing<ReplySystems>);
  const RustTokens replies(output);
  CHECK(replies.body("impl HomogeneousApplicationReply") ==
        "pub fn into_snapshot(self) -> CounterSnapshot { match self { Self::Start(snapshot) => "
        "snapshot, Self::Stop(snapshot) => snapshot, } }");
  CHECK_FALSE(replies.contains("impl MixedApplicationReply"));
  CHECK_FALSE(replies.contains("impl ReceiptsApplicationReply"));
  CHECK(replies.body("pub enum ReceiptsApplicationReply") ==
        "Snapshot(ApplicationIntentEndpoint, LogicalReceipt), Inspect(LogicalReceipt),");
  const auto dispatch =
      replies
          .body(
              "pub fn dispatch_application_reply<T, Error>(target: &mut T, correlation: u64, "
              "reply: ApplicationReply) -> Result<(), Error> where T: ApplicationProjection<Error>")
          .body("match reply");
  CHECK(dispatch.contains(
      "ApplicationReply::MixedStart(value) => target.project_mixed_reply(correlation, "
      "MixedApplicationReply::Start(value)),"));
  CHECK(dispatch.contains(
      "ApplicationReply::ReceiptsStart(value) => target.project_receipts_reply(correlation, "
      "ReceiptsApplicationReply::Snapshot(ApplicationIntentEndpoint::ReceiptsStart, value)), "
      "ApplicationReply::ReceiptsInspect(value) => target.project_receipts_reply(correlation, "
      "ReceiptsApplicationReply::Inspect(value)), "
      "ApplicationReply::ReceiptsQuery(value) => target.project_receipts_reply(correlation, "
      "ReceiptsApplicationReply::Snapshot(ApplicationIntentEndpoint::ReceiptsQuery, value)),"));
  CHECK(replies
            .body("pub const fn application_reply_endpoint(reply: &ApplicationReply) -> "
                  "ApplicationIntentEndpoint")
            .contains("ApplicationReply::MixedStop(_) => ApplicationIntentEndpoint::MixedStop,"));
  check_binding_collision("enum ReceiptsApplicationReply", "Snapshot",
                          emit_application_outer_routing<ReplySystems>);
  check_binding_collision("impl HomogeneousApplicationReply", "into_snapshot",
                          emit_application_outer_routing<ReplySystems>);
}

TEST_CASE("request metadata and defaults follow the defining subobject through opaque bases",
          "[controller][browser][reflection][inheritance]") {
  using Schema = ApplicationSchema<PrivateBaseSystems>;
  constexpr std::array<std::string_view, 2U> expected_names{"mask", "inherited_limit"};
  STATIC_REQUIRE(reflect::record_field_count<PrivateBaseRequest>() == expected_names.size());
  STATIC_REQUIRE(reflect::record_field_names<PrivateBaseRequest>() == expected_names);
  STATIC_REQUIRE_FALSE(reflect::record_projection_valid<PrivateBaseRequest, PrivateBaseRequest>());
  std::vector<std::string_view> names;
  Schema::VisitRequestFields(
      [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
        names.push_back(field.name);
        if constexpr (std::same_as<Owner, relation_audit_test::OverrideState>) {
          STATIC_REQUIRE_FALSE(requires { Declaration::pointer; });
          CHECK(field.constraint.maximum == 1.0L);
        }
      });
  CHECK(std::ranges::equal(names, expected_names));
  std::vector<std::int32_t> values;
  Schema::VisitRequestDefaults([&]<class Owner, class Declaration, class Member>(
                                   const ApplicationRequestFieldFact&, const Member& value) {
    if constexpr (std::same_as<Owner, relation_audit_test::OverrideState>) {
      STATIC_REQUIRE(std::same_as<Member, std::uint16_t>);
    } else {
      STATIC_REQUIRE(std::same_as<Owner, InheritedRequestBase>);
      STATIC_REQUIRE(Declaration::pointer == &InheritedRequestBase::inherited_limit);
    }
    values.push_back(value);
  });
  CHECK(values == std::vector<std::int32_t>{1, 8});
}

TEST_CASE(
    "native application schema flattens inherited request and settings declarations base first",
    "[controller][browser][reflection][inheritance]") {
  InheritanceFixtureSystem<InheritedRequest> fixture;
  InheritedSystems systems{&fixture};
  constexpr auto apply = application_stable_id("fixture", "Apply");
  Intent intent{
    .correlation = 1U,
    .endpoint_id = apply,
    .fields = {
      {application_field_stable_id(apply, "derived_enabled"), wire::Value(true)},
      {application_field_stable_id(apply, "inherited_limit"), wire::Value(std::int64_t{7})},
    }};
  CHECK(dispatch_intent(systems, intent).result == wire::Value(std::uint64_t{7}));
  intent.fields.pop_back();
  const auto missing = dispatch_intent(systems, intent);
  REQUIRE(missing.error);
  CHECK(missing.error->detail == "intent fields do not satisfy the reflected request declaration");
  std::vector<std::string_view> request_names;
  std::vector<std::int32_t> request_defaults;
  std::vector<std::uint64_t> request_ids;
  bool inherited_request_owner = false;
  ApplicationSchema<InheritedSystems>::VisitEndpoints([&]<class Endpoint>() {
    ApplicationSchema<InheritedSystems>::template VisitRequestFields<Endpoint>(
        [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
          request_names.push_back(field.name);
          request_ids.push_back(field.stable_id);
          if constexpr (std::same_as<Owner, InheritedRequestBase>) {
            inherited_request_owner = field.name == "inherited_limit";
            CHECK(field.constraint.has_minimum);
            CHECK(field.constraint.minimum == 1.0L);
            CHECK(field.constraint.has_maximum);
            CHECK(field.constraint.maximum == 9.0L);
          }
        });
    ApplicationSchema<InheritedSystems>::template VisitRequestDefaults<Endpoint>(
        [&]<class Owner, class Declaration, class Member>(const ApplicationRequestFieldFact& field,
                                                          const Member& value) {
          if constexpr (std::same_as<Member, std::int32_t>) {
            CHECK(field.name == "inherited_limit");
            request_defaults.push_back(value);
          }
        });
  });
  REQUIRE((request_names == std::vector<std::string_view>{"inherited_limit", "derived_enabled"}));
  REQUIRE((request_defaults == std::vector<std::int32_t>{4}));
  REQUIRE(request_ids.size() == 2U);
  CHECK(inherited_request_owner);
  std::uint64_t direct_request_id = 0U;
  ApplicationSchema<DirectInheritanceSystems>::VisitRequestFields(
      [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
        if (field.name == "inherited_limit")
          direct_request_id = field.stable_id;
      });
  CHECK(request_ids.front() == direct_request_id);

  struct SettingsFact final {
    std::string path;
    std::uint64_t stable_id;
    bool mutable_leaf;
  };

  std::vector<SettingsFact> settings;
  bool inherited_settings_owner = false;
  contracts::visit_settings_leaves<InheritedSettings>(
      [&]<class Owner, class Declaration, class Member>(const contracts::SettingsLeafFact& field) {
        settings.push_back({std::string(field.path), field.stable_id, field.mutable_leaf});
        CHECK(field.workflows.count == contracts::kFeatureCount);
        CHECK(field.workflows.workflows == contracts::reflection::all_feature_scope().values);
        if constexpr (std::same_as<Owner, InheritedSettingsBase>) {
          if (field.path == "inherited_limit") {
            inherited_settings_owner = true;
            CHECK(field.constraint.has_minimum);
            CHECK(field.constraint.minimum == 2.0L);
            CHECK(field.constraint.has_maximum);
            CHECK(field.constraint.maximum == 12.0L);
          }
        }
      });
  REQUIRE(settings.size() == 3U);
  CHECK(settings[0].path == "inherited_limit");
  CHECK(settings[0].stable_id == contracts::settings_field_stable_id("inherited_limit"));
  CHECK(settings[0].mutable_leaf);
  CHECK(settings[1].path == "persisted_revision");
  CHECK(settings[1].stable_id == contracts::settings_field_stable_id("persisted_revision"));
  CHECK_FALSE(settings[1].mutable_leaf);
  CHECK(settings[2].path == "derived_enabled");
  CHECK(settings[2].mutable_leaf);
  CHECK(inherited_settings_owner);
  std::uint64_t direct_settings_id = 0U;
  contracts::visit_settings_leaves<DirectInheritanceSettings>(
      [&]<class Owner, class Declaration, class Member>(const contracts::SettingsLeafFact& field) {
        if (field.path == "inherited_limit")
          direct_settings_id = field.stable_id;
      });
  CHECK(settings.front().stable_id == direct_settings_id);
  std::vector<std::uint64_t> settings_default_ids;
  std::vector<std::uint64_t> integer_defaults;
  ApplicationSchema<InheritedSystems>::VisitSettingsDefaults(
      InheritedSettings{}, [&]<class Owner, class Declaration, class Member>(
                               const contracts::SettingsDefaultFact& field, const Member& value) {
        settings_default_ids.push_back(field.stable_id);
        if constexpr (std::unsigned_integral<Member> && !std::same_as<Member, bool>)
          integer_defaults.push_back(static_cast<std::uint64_t>(value));
      });
  CHECK((settings_default_ids ==
         std::vector<std::uint64_t>{contracts::settings_field_stable_id("inherited_limit"),
                                    contracts::settings_field_stable_id("persisted_revision"),
                                    contracts::settings_field_stable_id("derived_enabled")}));
  CHECK((integer_defaults == std::vector<std::uint64_t>{6U, 17U}));
}

TEST_CASE("native application fingerprint contribution changes with an inherited field policy",
          "[controller][browser][reflection][inheritance]") {
  struct FieldContribution final {
    std::array<std::uint64_t, 2U> words;
    std::uint64_t endpoint_id = 0U;
    std::uint64_t field_id = 0U;
    std::string_view name;
  };
  const auto inherited_field_contribution = []<class Systems, class InheritedBase>() {
    application_schema_detail::FingerprintSink sink;
    bool appended = false;
    FieldContribution result{};
    ApplicationSchema<Systems>::VisitEndpoints([&]<class Endpoint>() {
      ApplicationSchema<Systems>::template VisitRequestFields<Endpoint>(
          [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
            if constexpr (std::same_as<Owner, InheritedBase>) {
              REQUIRE(field.name == "inherited_limit");
              application_schema_detail::append_request_field_fingerprint<Declaration>(sink, field);
              appended = true;
              result.endpoint_id = field.endpoint_id;
              result.field_id = field.stable_id;
              result.name = field.name;
            }
          });
    });
    REQUIRE(appended);
    result.words = sink.words();
    return result;
  };
  const auto inherited =
      inherited_field_contribution.template operator()<InheritedSystems, InheritedRequestBase>();
  const auto repeated =
      inherited_field_contribution.template operator()<InheritedSystems, InheritedRequestBase>();
  // CLEANUP-IGNORE: This independent schema-change oracle is unrelated to the import-channel provenance field assertions.
  const auto changed =
      inherited_field_contribution
          .template operator()<ChangedInheritedSystems, ChangedInheritedRequestBase>();
  // CLEANUP-IGNORE: The fingerprint oracle separately compares stable identity fields for identical and changed inherited policies before opposite word-array expectations.
  CHECK(inherited.endpoint_id == repeated.endpoint_id);
  CHECK(inherited.field_id == repeated.field_id);
  CHECK(inherited.name == repeated.name);
  CHECK(inherited.words == repeated.words);
  // CLEANUP-IGNORE: The fingerprint oracle separately compares stable identity fields for identical and changed inherited policies before opposite word-array expectations.
  CHECK(inherited.endpoint_id == changed.endpoint_id);
  CHECK(inherited.field_id == changed.field_id);
  CHECK(inherited.name == changed.name);
  CHECK(inherited.words != changed.words);
}

TEST_CASE("workflow requests preserve typed defaults and endpoint-specific results", tags) {
  using Schema = ApplicationSchema<ApplicationSystems>;
  using Train = contracts::WorkflowIntent<contracts::FeatureId::Train>;
  using Dataset = ApplicationSystemCell<ApplicationSystems, &ApplicationSystems::dataset>;
  using Compile = ReflectedEndpoint<Dataset, ^^DatasetSystem::Compile>;
  using Stop = ReflectedEndpoint<Dataset, ^^DatasetSystem::Stop>;
  STATIC_REQUIRE(std::same_as<typename Compile::request_type, Train>);
  STATIC_REQUIRE(std::same_as<typename Stop::request_type, void>);
  STATIC_REQUIRE(std::same_as<typename Compile::result_type, contracts::ArtifactUiState>);
  STATIC_REQUIRE(reflect::field_declarations<Train>().empty());
  using Training = ApplicationSystemCell<ApplicationSystems, &ApplicationSystems::training>;
  using Start = ReflectedEndpoint<Training, ^^TrainingSystem::Start>;
  STATIC_REQUIRE(std::same_as<typename Start::request_type, Train>);
  STATIC_REQUIRE(std::same_as<typename Start::result_type, TrainingSnapshot>);
  using Predict = ApplicationSystemCell<ApplicationSystems, &ApplicationSystems::predict>;
  const auto check = []<class Endpoint>() {
    STATIC_REQUIRE(std::same_as<typename Endpoint::request_type, contracts::PredictWorkflowIntent>);
    STATIC_REQUIRE(std::same_as<typename Endpoint::result_type, control::PredictSnapshot>);
    std::vector<std::string_view> names;
    Schema::VisitRequestDefaults<Endpoint>(
        [&]<class Owner, class Declaration, class Member>(const ApplicationRequestFieldFact& field,
                                                          const Member& value) {
          STATIC_REQUIRE(std::same_as<Owner, contracts::PredictWorkflowIntent>);
          CHECK(field.stable_id == application_field_stable_id(Endpoint::stable_id, field.name));
          CHECK(value == Member{});
          names.push_back(field.name);
        });
    CHECK(names == std::vector<std::string_view>{"preview", "saving", "compiled_population"});
  };
  check.template operator()<ReflectedEndpoint<Predict, ^^PredictSystem::Start>>();
  check.template operator()<ReflectedEndpoint<Predict, ^^PredictSystem::Stop>>();
}

TEST_CASE("settings accessor paths distinguish native names and byte spellings", tags) {
  CHECK(settings_accessor_segment("type") == "field_type");
  CHECK(settings_accessor_segment("snake_case") == "field_snake_case");
  CHECK(settings_accessor_segment("snake_case") != settings_accessor_segment("snakecase"));
  CHECK(settings_accessor_segment("_") == "field__");
  CHECK(settings_accessor_segment("1") == "bytes_31");
  CHECK(settings_accessor_segment("bytes_31") == "field_bytes_31");
  CHECK(settings_accessor_segment("a-b") == "bytes_612d62");
  CHECK(settings_accessor_segment("\xc3\xa9") == "bytes_c3a9");
  CHECK(settings_accessor_segment("") == "bytes_");
  CHECK(settings_accessor("type.gpu_2d") == "settings_access::field_type::field_gpu_2d::FIELD");
  ApplicationBindingSection output;
  ApplicationBindingWriter writer(output);
  SettingsAccessorModules modules(writer);
  modules.Open("type.gpu_2d");
  CHECK_THROWS_WITH(modules.Open("type.gpu_2d"),
                    "duplicate settings accessor in settings_access::field_type::field_gpu_2d");
  modules.Close();
  CHECK_THROWS_WITH(modules.Open("type.gpu_2d"),
                    "noncontiguous settings module in settings_access");
}

TEST_CASE("canonical schema publishes unique request and recursive settings identities", tags) {
  std::set<std::uint64_t> identities;
  ApplicationSchema<TestSystems>::VisitRequestFields(
      [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
        REQUIRE(field.stable_id != 0U);
        CHECK(identities.insert(field.stable_id).second);
      });
  std::size_t dialog_count = 0U;
  std::size_t mutable_count = 0U;
  bool workspace_aspect_is_typed = false;
  bool explore_catalog_identity_is_persistence_metadata = false;
  bool opaque_override_storage_was_exposed = false;
  ApplicationSchema<app::ApplicationSystems>::VisitApplicationSettingsLeaves(
      [&]<class Owner, class Declaration, class Member>(const contracts::SettingsLeafFact& field) {
        REQUIRE(field.stable_id != 0U);
        REQUIRE_FALSE(field.path.empty());
        CHECK(identities.insert(field.stable_id).second);
        mutable_count += field.mutable_leaf ? 1U : 0U;
        if (field.path == "ui.workspace_aspect_ratio") {
          workspace_aspect_is_typed =
              std::same_as<std::remove_cvref_t<Member>, contracts::WorkspaceAspectRatio>;
        }
        if (field.path == "workflows.explore.class_catalog_identity") {
          explore_catalog_identity_is_persistence_metadata =
              !field.mutable_leaf &&
              field.stable_id ==
                  contracts::settings_field_stable_id("workflows.explore.class_catalog_identity");
        }
        opaque_override_storage_was_exposed =
            opaque_override_storage_was_exposed || field.path.contains("recipe.overrides");
        if (!field.file_dialog)
          return;
        ++dialog_count;
        const auto entries = services::file_dialog_catalog().entries();
        const auto match =
            std::ranges::find(entries, field.stable_id, &services::FileDialogDescriptor::stable_id);
        REQUIRE(match != entries.end());
        CHECK(match->field_path.view() == field.path);
        CHECK(match->workflows == field.workflows);
        CHECK(match->mode == field.file_dialog->mode);
        CHECK(match->allow_missing_folder == field.path.ends_with(".output.directory"));
        const auto admitted = services::file_dialog_catalog().resolve(
            {.target = services::FileDialogTarget{services::SettingsFieldTarget{field.stable_id}}});
        REQUIRE(admitted);
        CHECK(admitted->descriptor == *match);
      });
  CHECK(mutable_count ==
        contracts::settings_vocabulary::mutable_leaf_count<contracts::GuiSettingsState>());
  CHECK(workspace_aspect_is_typed);
  CHECK(explore_catalog_identity_is_persistence_metadata);
  CHECK_FALSE(opaque_override_storage_was_exposed);
  CHECK(dialog_count <= services::file_dialog_catalog().entries().size());
  std::size_t relation_count = 0U;
  contracts::visit_settings_relations<contracts::GuiSettingsState>(
      [&]<class Provider, class Relation, auto Selector>() {
        STATIC_REQUIRE(std::same_as<Provider, rf::TrainRecipeCatalog>);
        STATIC_REQUIRE(Relation::member_count == rf::kTrainRecipeFieldCount);
        constexpr auto selector_path =
            reflect::reflected_member_path<contracts::GuiSettingsState, Selector>();
        CHECK(selector_path.view() == "workflows.train.request.recipe.optimizer");
        contracts::SettingsRelation<contracts::GuiSettingsState, Relation,
                                    Selector>::visit_destinations([&]<class Entry, auto rebased>() {
          constexpr auto path =
              reflect::reflected_member_path<contracts::GuiSettingsState, rebased>();
          STATIC_REQUIRE(
              contracts::kUniqueMutableSettingsLeaf<contracts::GuiSettingsState, rebased>);
          CHECK(path.view().starts_with("workflows.train.request.recipe."));
          ++relation_count;
        });
      });
  CHECK(relation_count == rf::kTrainRecipeFieldCount);
}

TEST_CASE(
    "canonical recipe inheritance exposes complete flattened fields and discovers one catalog",
    tags) {
  using Relation = reflect::catalog_provider_relation<rf::TrainRecipeCatalog>;
  STATIC_REQUIRE(Relation::audit());
  STATIC_REQUIRE(std::is_aggregate_v<rf::TrainRecipeValues>);
  STATIC_REQUIRE(std::is_aggregate_v<rf::TrainRecipeCatalogEntry>);
  STATIC_REQUIRE(std::is_aggregate_v<rf::TrainRecipeSettings>);
  std::set<std::string> values;
  auto value_fields = [&]<class Owner, class Declaration>(const auto& fact) {
    STATIC_REQUIRE(std::same_as<Owner, rf::TrainRecipeValues>);
    CHECK(values.emplace(fact.member_name).second);
  };
  reflect::visit_owned_record_fields<rf::TrainRecipeCatalogEntry>(value_fields);
  CHECK(values.size() == rf::kTrainRecipeFieldCount + 1U);
  auto settings_fields = [&]<class Owner, class Declaration>(const auto& fact) {
    if constexpr (std::same_as<Owner, rf::TrainRecipeValues>)
      CHECK(values.erase(std::string(fact.member_name)) == 1U);
    else
      CHECK(fact.member_name == "overrides");
  };
  reflect::visit_owned_record_fields<rf::TrainRecipeSettings>(settings_fields);
  CHECK(values.empty());
  std::size_t catalogs = 0U;
  ApplicationSchema<app::ApplicationSystems>::VisitCatalogProviders(
      [&]<class Provider, class Row>(const auto& fact) {
        if constexpr (std::same_as<Provider, rf::TrainRecipeCatalog>) {
          STATIC_REQUIRE(std::same_as<Row, rf::TrainRecipeCatalogEntry>);
          CHECK(fact.identity == "rfdetr.train-recipes");
          ++catalogs;
        }
      });
  CHECK(catalogs == 1U);
  // The same inherited relation is valid both detached and in repeated roots.
  std::size_t detached = 0U;
  contracts::visit_settings_relations<rf::TrainRecipeSettings>(
      [&]<class Provider, class ValueRelation, auto Selector>() {
        CHECK(reflect::reflected_member_path<rf::TrainRecipeSettings, Selector>().view() ==
              "optimizer");
        ++detached;
      });
  CHECK(detached == 1U);
  using Scopes = relation_audit_test::RecipeScopes;
  std::set<std::string> scopes;
  contracts::visit_settings_relations<Scopes>(
      [&]<class Provider, class ValueRelation, auto Selector>() {
        scopes.emplace(reflect::reflected_member_path<Scopes, Selector>().view());
        ValueRelation::VisitMembers([&]<class Entry>() {
          STATIC_REQUIRE(std::same_as<decltype(Entry::source), decltype(Entry::destination)>);
          constexpr auto source_policy = reflect::accessor_policy<Entry::source>();
          constexpr auto destination_policy = reflect::accessor_policy<Entry::destination>();
          STATIC_REQUIRE(source_policy == destination_policy);
        });
      });
  CHECK(scopes == std::set<std::string>{"global.optimizer", "model.optimizer"});
}

TEST_CASE("reflected recipe overrides resolve and clear independently in each settings scope",
          tags) {
  using Relation = reflect::catalog_provider_relation<rf::TrainRecipeCatalog>;
  relation_audit_test::RecipeScopes scopes;
  scopes.global.optimizer = rf::TrainOptimizerKind::SGD;
  scopes.model.optimizer = rf::TrainOptimizerKind::Muon;
  rf::resolve_train_recipe(scopes.global);
  rf::resolve_train_recipe(scopes.model);
  const auto global = scopes.global;
  const auto model = scopes.model;
  Relation::VisitMembers([&]<class Entry>() {
    constexpr auto path =
        reflect::reflected_member_path<rf::TrainRecipeSettings, Entry::destination>();
    CAPTURE(path.view());
    auto& value = reflect::access<rf::TrainRecipeSettings, Entry::destination>(scopes.model);
    value = reflect::access<const rf::TrainRecipeSettings, Entry::destination>(global);
    Relation::template set_override<Entry::destination>(scopes.model.overrides);
    rf::resolve_train_recipe(scopes.model);
    CHECK(value == reflect::access<const rf::TrainRecipeSettings, Entry::destination>(global));
    CHECK(Relation::template overridden<Entry::destination>(scopes.model.overrides));
    CHECK(scopes.global == global);
    Relation::template clear_override<Entry::destination>(scopes.model.overrides);
    rf::resolve_train_recipe(scopes.model);
    CHECK(scopes.model == model);
    CHECK_FALSE(Relation::template overridden<Entry::destination>(scopes.model.overrides));
  });
  rf::reset_train_recipe(scopes.global);
  CHECK(scopes.global == global);
  CHECK(scopes.model == model);
}

TEST_CASE("Prediction source fields resolve their own settings dialogs",
          "[controller][browser][reflection][dialog][predict]") {
  using contracts::SourceKind;

  struct SourceField {
    SourceKind kind;
    std::string_view path;
    std::uint64_t id;
  };

  constexpr std::array expected{
    SourceField{SourceKind::CompiledDataset, "workflows.predict.source.compiled_path",
                13983369556148956396ULL},
    SourceField{SourceKind::SingleImage, "workflows.predict.source.single_image_path",
                8479137234372904519ULL},
    SourceField{SourceKind::VideoFile, "workflows.predict.source.video_file_path",
                8537909668349541807ULL},
  };
  std::size_t index = 0U;
  mmltk::controller::contracts::visit_prediction_source_settings([&]<SourceKind Kind, auto Path>() {
    constexpr auto path = reflect::reflected_member_path<contracts::GuiSettingsState, Path>();
    constexpr auto id = contracts::settings_field_stable_id(path.view());
    REQUIRE(index < expected.size());
    CHECK(Kind == expected[index].kind);
    CHECK(path.view() == expected[index].path);
    CHECK(id == expected[index].id);
    const auto target = services::FileDialogTarget{services::SettingsFieldTarget{id}};
    const auto resolved = services::file_dialog_catalog().resolve({.target = target});
    REQUIRE(resolved);
    CHECK(resolved->target == target);
    CHECK(resolved->descriptor.field_path.view() == path.view());
    CHECK(resolved->descriptor.workflows.allows(contracts::FeatureId::Predict));
    CHECK_FALSE(resolved->descriptor.defer_apply());
    CHECK(resolved->descriptor.mode == contracts::FileDialogMode::OpenFile);
    ++index;
  });
  CHECK(index == expected.size());

  struct CompiledDialog {
    std::string_view path;
    std::string_view title;
    contracts::FeatureId workflow;
  };

  for (const auto& [path, title, workflow] : std::array{
         CompiledDialog{"workflows.live.samples.bin_override", "Select Live reference dataset",
                        contracts::FeatureId::Live},
         CompiledDialog{"workflows.validate.request.compiled_path", "Select validation dataset",
                        contracts::FeatureId::Validate},
         CompiledDialog{"workflows.train.request.val_compiled_path", "Select validation dataset",
                        contracts::FeatureId::Train},
         CompiledDialog{"workflows.train.request.train_compiled_path", "Select training dataset",
                        contracts::FeatureId::Train},
         CompiledDialog{"workflows.train.request.test_compiled_path", "Select test dataset",
                        contracts::FeatureId::Train},
       }) {
    CAPTURE(path);
    const auto target = services::FileDialogTarget{
      services::SettingsFieldTarget{contracts::settings_field_stable_id(path)}};
    const auto resolved = services::file_dialog_catalog().resolve({.target = target});
    REQUIRE(resolved);
    const auto& descriptor = resolved->descriptor;
    CHECK(descriptor.field_path.view() == path);
    CHECK(descriptor.title.view() == title);
    CHECK(descriptor.filter.name.view() == "Compiled datasets");
    CHECK(descriptor.filter.pattern.view() == "*.mmltk *.bin");
    CHECK(descriptor.mode == contracts::FileDialogMode::OpenFile);
    CHECK(descriptor.workflows.count == 1U);
    CHECK(descriptor.workflows.allows(workflow));
  }
}

TEST_CASE("custom model dialogs derive from the canonical compatibility catalog",
          "[controller][browser][reflection][dialog][model]") {
  const auto entries = services::file_dialog_catalog().entries();
  std::size_t row_index = 0U;
  contracts::ModelSelectionRelation::VisitRows([&]<class Relation>(const auto& compatibility) {
    const auto typed_path =
        reflect::reflected_member_path<contracts::GuiSettingsState, Relation::artifact>();
    STATIC_REQUIRE(Relation::valid());
    std::size_t projected_fields = 0U;
    Relation::key_relation::VisitMembers([&]<class Entry>() {
      if constexpr (requires { Entry::source; }) {
        constexpr auto source =
            reflect::reflected_member_path<contracts::GuiSettingsState, Entry::source>();
        constexpr auto destination =
            reflect::reflected_member_path<contracts::ModelSelectionKey, Entry::destination>();
        std::size_t matches = 0U;
        contracts::visit_settings_leaves<contracts::GuiSettingsState>(
            [&]<class Owner, class Declaration, class Member>(
                const contracts::SettingsLeafFact& field) {
              if (field.path == source.view()) {
                ++matches;
                CHECK(field.stable_id == contracts::settings_field_stable_id(source.view()));
              }
            });
        CHECK(matches == 1U);
        CHECK_FALSE(destination.view().empty());
      } else if constexpr (std::same_as<std::remove_cv_t<decltype(Entry::value)>,
                                        contracts::FeatureId>) {
        STATIC_REQUIRE(Entry::value == Relation::workflow);
        STATIC_REQUIRE(Entry::destination.terminal_member ==
                       &contracts::ModelSelectionKey::workflow);
      } else {
        STATIC_REQUIRE(Entry::value == false);
        STATIC_REQUIRE(Relation::workflow != contracts::FeatureId::Train);
      }
      ++projected_fields;
    });
    CHECK(projected_fields == Relation::key_field_count);
    REQUIRE(row_index < contracts::kModelSelectionCompatibility.size());
    CHECK(typed_path.view() == compatibility.artifact_field_path);
    CHECK(std::ranges::count(contracts::kModelSelectionCompatibility, compatibility) == 1);
    ++row_index;
    if (!compatibility.custom_allowed)
      return;
    std::size_t leaf_matches = 0U;
    contracts::visit_settings_leaves<contracts::GuiSettingsState>(
        [&]<class Owner, class Declaration, class Member>(
            const contracts::SettingsLeafFact& field) {
          if (field.path == typed_path.view()) {
            ++leaf_matches;
            CHECK(field.stable_id == contracts::settings_field_stable_id(typed_path.view()));
          }
        });
    CHECK(leaf_matches == 1U);
    const auto found =
        std::ranges::find_if(entries, [&](const services::FileDialogDescriptor& entry) {
          return entry.workflows.allows(compatibility.workflow) &&
                 entry.model_input == compatibility.input;
        });
    REQUIRE(found != entries.end());
    CHECK(found->mode == contracts::FileDialogMode::OpenFile);
    CHECK_FALSE(found->allow_missing_folder);
    CHECK(found->title.view() == "Select custom model");
    CHECK(found->filter.name.view() == "Compatible model artifacts");
    CHECK(found->stable_id == contracts::settings_field_stable_id(typed_path.view()));
    CHECK(found->field_path.view() == typed_path.view());
    CHECK(found->filter.pattern.view().contains(compatibility.dialog_pattern));
    CHECK(found->filter.pattern.view().contains("*.onnx") ==
          (compatibility.workflow == contracts::FeatureId::Validate ||
           compatibility.workflow == contracts::FeatureId::Predict ||
           compatibility.workflow == contracts::FeatureId::Live ||
           compatibility.workflow == contracts::FeatureId::Export));
    CHECK(found->filter.pattern.view().contains("*.engine") ==
          (compatibility.workflow == contracts::FeatureId::Validate ||
           compatibility.workflow == contracts::FeatureId::Predict ||
           compatibility.workflow == contracts::FeatureId::Live));
    if (compatibility.workflow == contracts::FeatureId::Export)
      CHECK(found->filter.pattern.view() == "*.pt *.onnx");
  });
  CHECK(row_index == 12U);
}

TEST_CASE("export weights input and output directory publish distinct canonical dialogs",
          "[controller][browser][reflection][dialog]") {
  const auto entries = services::file_dialog_catalog().entries();
  const auto find_path = [&](const std::string_view path) {
    return std::ranges::find(entries, path, [](const services::FileDialogDescriptor& entry) {
      return entry.field_path.view();
    });
  };
  const auto input = find_path("workflows.export_state.weights_path");
  const auto output = find_path("workflows.export_state.output.directory");
  REQUIRE(input != entries.end());
  REQUIRE(output != entries.end());
  CHECK(input->stable_id == contracts::settings_field_stable_id(input->field_path.view()));
  CHECK(output->stable_id == contracts::settings_field_stable_id(output->field_path.view()));
  CHECK(input->stable_id != output->stable_id);
  CHECK(input->mode == contracts::FileDialogMode::OpenFile);
  CHECK(input->model_input == mmltk::backend::models::catalog::ModelArtifactInputKind::Weights);
  CHECK(output->mode == contracts::FileDialogMode::OpenFolder);
  CHECK_FALSE(output->model_input);
}

TEST_CASE("canonical schema projects typed catalog rows and settings defaults", tags) {
  STATIC_REQUIRE(rf::RfdetrPresetCatalog::rows.size() == rf::kPresetCatalog.size());
  STATIC_REQUIRE(rf::TrainRecipeCatalog::rows.size() == rf::kTrainRecipeCatalog.size());
  STATIC_REQUIRE(rf::EvaluationAxisCatalog::rows.size() == 1U);
  STATIC_REQUIRE(rf::EvaluationAxisCatalog::rows.data() == &rf::kEvaluationAxes);
  STATIC_REQUIRE(contracts::ModelSelectionCompatibilityCatalog::rows.size() == 12U);
  std::set<std::uint64_t> identities;
  std::size_t provider_count = 0U;
  std::size_t catalog_row_count = 0U;
  ApplicationSchema<app::ApplicationSystems>::VisitCatalogProviders(
      [&]<class Provider, class Row>(const ApplicationCatalogProviderFact& provider) {
        ++provider_count;
        REQUIRE(provider.stable_id != 0U);
        REQUIRE_FALSE(provider.identity.empty());
        REQUIRE_FALSE(provider.row_type.empty());
        CHECK(identities.insert(provider.stable_id).second);
        STATIC_REQUIRE(std::same_as<decltype(Provider::rows), const std::span<const Row>>);
        std::size_t position = 0U;
        ApplicationSchema<app::ApplicationSystems>::template VisitCatalogRows<Provider>(
            [&]<class ActualProvider, class ActualRow>(const ApplicationCatalogRowFact& row,
                                                       const ActualRow& value) {
              STATIC_REQUIRE(std::same_as<Row, ActualRow>);
              REQUIRE(position < Provider::rows.size());
              CHECK(row.index == position);
              CHECK(&value == &Provider::rows[position]);
              ++position;
              ++catalog_row_count;
              CHECK(row.provider_id == provider.stable_id);
              REQUIRE(row.stable_id != 0U);
              REQUIRE_FALSE(row.key.empty());
              CHECK(identities.insert(row.stable_id).second);
              CHECK(row.key == Provider::row_key(value));
            });
        CHECK(position == Provider::rows.size());
      });
  CHECK(provider_count == 4U);
  CHECK(catalog_row_count == rf::kPresetCatalog.size() + rf::kTrainRecipeCatalog.size() + 1U + 12U);
  std::vector<contracts::SettingsLeafFact> leaf_order;
  ApplicationSchema<app::ApplicationSystems>::VisitApplicationSettingsLeaves(
      [&]<class Owner, class Declaration, class Member>(const contracts::SettingsLeafFact& fact) {
        CHECK(fact.ordinal == leaf_order.size());
        CHECK(fact.stable_id == application_stable_id(fact.path));
        CHECK(contracts::settings_vocabulary::resolve_path<contracts::GuiSettingsState>(
                  fact.path) == fact.ordinal);
        leaf_order.push_back(fact);
      });
  std::set<std::uint64_t> default_ids;
  std::size_t default_count = 0U;
  ApplicationSchema<app::ApplicationSystems>::VisitApplicationSettingsDefaults(
      [&]<class Owner, class Declaration, class Member>(const contracts::SettingsDefaultFact& fact,
                                                        const Member& value) {
        REQUIRE(default_count < leaf_order.size());
        CHECK(fact.stable_id == leaf_order[default_count].stable_id);
        CHECK(fact.path == leaf_order[default_count].path);
        ++default_count;
        REQUIRE(fact.stable_id != 0U);
        REQUIRE_FALSE(fact.path.empty());
        CHECK(default_ids.insert(fact.stable_id).second);
        CHECK(serial::reflected_value(value).has_value());
      });
  CHECK(default_count == leaf_order.size());
  CHECK(default_count == contracts::settings_vocabulary::leaf_count<contracts::GuiSettingsState>());
  std::size_t request_default_count = 0U;
  ApplicationSchema<TestSystems>::VisitEndpoints([&]<class Endpoint>() {
    ApplicationSchema<TestSystems>::template VisitRequestDefaults<Endpoint>(
        [&]<class Owner, class Declaration, class Member>(const ApplicationRequestFieldFact& fact,
                                                          const Member& value) {
          ++request_default_count;
          REQUIRE(fact.endpoint_id != 0U);
          REQUIRE(fact.stable_id != 0U);
          REQUIRE_FALSE(fact.name.empty());
          CHECK(serial::reflected_value(value).has_value());
        });
  });
  std::size_t request_field_count = 0U;
  ApplicationSchema<TestSystems>::VisitRequestFields(
      [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact&) {
        ++request_field_count;
      });
  CHECK(request_default_count == request_field_count);
}

TEST_CASE("model selection compatibility is a reachable deterministic catalog",
          "[controller][browser][reflection][model]") {
  constexpr std::array expected_keys{
    std::string_view{"train.weights"},    std::string_view{"validate.weights"},
    std::string_view{"validate.onnx"},    std::string_view{"validate.tensorrt"},
    std::string_view{"predict.weights"},  std::string_view{"predict.onnx"},
    std::string_view{"predict.tensorrt"}, std::string_view{"live.weights"},
    std::string_view{"live.onnx"},        std::string_view{"live.tensorrt"},
    std::string_view{"export.weights"},   std::string_view{"export.onnx"},
  };
  STATIC_REQUIRE(contracts::ModelSelectionCompatibilityCatalog::identity ==
                 "model.selection.compatibility");
  STATIC_REQUIRE(contracts::ModelSelectionCompatibilityCatalog::valid());
  std::size_t provider_count = 0U;
  ApplicationSchema<app::ApplicationSystems>::VisitCatalogProviders(
      [&]<class Provider, class Row>(const ApplicationCatalogProviderFact& provider) {
        if constexpr (std::same_as<Provider, contracts::ModelSelectionCompatibilityCatalog>) {
          STATIC_REQUIRE(std::same_as<Row, contracts::ModelSelectionCompatibility>);
          ++provider_count;
          CHECK(provider.identity == contracts::ModelSelectionCompatibilityCatalog::identity);
          CHECK(provider.row_type == reflect::type_name<contracts::ModelSelectionCompatibility>());
          CHECK(provider.stable_id ==
                application_stable_id(contracts::ModelSelectionCompatibilityCatalog::identity));
          std::size_t row_index = 0U;
          ApplicationSchema<app::ApplicationSystems>::template VisitCatalogRows<Provider>(
              [&]<class ActualProvider, class ActualRow>(const ApplicationCatalogRowFact& fact,
                                                         const ActualRow& row) {
                STATIC_REQUIRE(std::same_as<ActualProvider, Provider>);
                STATIC_REQUIRE(std::same_as<ActualRow, Row>);
                REQUIRE(row_index < expected_keys.size());
                CHECK(row.key == expected_keys[row_index]);
                CHECK(fact.key == expected_keys[row_index]);
                CHECK_FALSE(row.artifact_field_path.empty());
                CHECK_FALSE(row.dialog_title.empty());
                CHECK_FALSE(row.dialog_filter.empty());
                CHECK_FALSE(row.dialog_pattern.empty());
                CHECK(fact.index == row_index);
                CHECK(fact.stable_id == application_stable_id(provider.identity, fact.key));
                ++row_index;
              });
          CHECK(row_index == expected_keys.size());
        }
      });
  CHECK(provider_count == 1U);
  for (std::uint8_t workflow_index = 0U;
       workflow_index <= static_cast<std::uint8_t>(contracts::FeatureId::Explore);
       ++workflow_index) {
    const auto workflow = static_cast<contracts::FeatureId>(workflow_index);
    CHECK(contracts::ModelSelectionRequest{.workflow = workflow}.valid() ==
          contracts::model_selection_workflow_supported(workflow));
    for (const auto source :
         {contracts::ModelSelectionSource::Canonical, contracts::ModelSelectionSource::Custom}) {
      for (const auto input :
           {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx,
            contracts::ModelArtifactInputKind::TensorRt, contracts::ModelArtifactInputKind::None}) {
        const contracts::ModelSelectionKey key{.workflow = workflow,
                                               .source = source,
                                               .input = input,
                                               .preset = "rf-detr-nano",
                                               .resolution = 1U};
        CHECK(key.valid() == contracts::model_selection_compatible(workflow, source, input));
      }
    }
  }
}

TEST_CASE("protocol-17 Bootstrap contains fingerprint and current snapshots only", tags) {
  CounterSystem counter;
  TestSettingsSystem settings;
  const auto bootstrap =
      materialize_bootstrap(TestSettingsSystems{.settings = &settings, .counter = &counter});
  CHECK(bootstrap.protocol_version == 17U);
  CHECK(bootstrap.input_epoch ==
        0U);  // The physical host installs the peer identity before encoding.
  CHECK(bootstrap.schema_fingerprint ==
        application_schema_fingerprint<TestSettingsSystems>().words);
  REQUIRE(bootstrap.snapshots.size() == 2U);
  CHECK(bootstrap.snapshots[0].system_id == application_stable_id("settings"));
  CHECK(bootstrap.snapshots[1].system_id == application_stable_id("counter"));
}
}  // namespace
}  // namespace mmltk::controller::browser

TEST_CASE(
    "Workspace graphics projection derives every native field offset without application codecs",
    "[browser][workspace][generation]") {
  std::ostringstream output;
  app::browser::ApplicationWorkspaceAbiEmitter(output).Emit();
  const auto generated = output.str();
  CHECK(generated.contains(
      "pub const ABI_VERSION: u32 = " +
      std::to_string(app::presentation::detail::workspace_surface_import::kAbiVersion) + ";"));
  CHECK(generated.contains("pub const OPCODE_ALLOCATE: u32 = 1;"));
  CHECK(generated.contains("pub const ALLOCATE_DESCRIPTOR_COUNT: usize = 3;"));
  namespace abi = mmltk::controller::presentation::detail::workspace_surface_import;
  CHECK(generated.contains("pub const ALLOCATE_SOURCE_DESCRIPTOR: usize = " +
                           std::to_string(abi::kAllocateSourceDescriptor) + ";"));
  CHECK(generated.contains("pub const MAXIMUM_DESCRIPTOR_COUNT: usize = " +
                           std::to_string(abi::kMaximumDescriptorCount) + ";"));
  CHECK(generated.contains("pub const SOURCE_SLOT_COUNT: u32 = 10;"));
  CHECK(generated.contains("pub const SOURCE_SLOT_BYTES: u32 = 11059200;"));
  CHECK(generated.contains("pub source: [u64; 8]"));
  CHECK(generated.contains("pub struct SourceSampling"));
  CHECK(generated.contains("pub struct SamplingIdentity"));
  CHECK(generated.contains("offset_of!(SourceSampling, range) == 28"));
  CHECK(generated.contains(
      "pub const GRAPHICS_METADATA_BYTE_CAPACITY: usize = " +
      std::to_string(app::presentation::detail::kGraphicsMetadataByteCapacity) + ";"));
  CHECK(generated.contains("pub source_buffer_bytes: u64"));
  CHECK(generated.contains("offset_of!(WorkspaceSourceView, pitch) == 28"));
  CHECK(generated.contains("offset_of!(WorkspaceFrameSignal, source) == 80"));
  CHECK(generated.contains("pub const READY_MEMORY_DESCRIPTOR: usize = 0;"));
  CHECK(generated.contains("pub const READY_TIMELINE_DESCRIPTOR: usize = 1;"));
  CHECK(generated.contains("pub opcode: u32"));
  CHECK(generated.contains(
      "pub const OPCODE_RELEASE_SUBMITTED: u32 = " +
      std::to_string(static_cast<std::uint32_t>(
          app::presentation::detail::workspace_surface_import::Opcode::ReleaseSubmitted)) +
      ";"));
  CHECK(generated.contains("pub const OPCODE_BINDING_CHANGED: u32 = " +
                           std::to_string(static_cast<std::uint32_t>(abi::Opcode::BindingChanged)) +
                           ";"));
  CHECK(generated.contains("pub withdrawn_product_revision: u64"));
  CHECK(generated.contains("pub sequence_lock: u64"));
  CHECK(generated.contains("pub metadata_bytes: u32"));
  CHECK(generated.contains("WORKSPACE_FRAME_MAPPING_BYTES"));
  CHECK(generated.contains("offset_of!(WorkspaceFrameSignal, content_height) == 60"));
  CHECK(generated.contains("offset_of!(ImageWorkspaceAccessSignal, padding_generation) == 32"));
  CHECK(generated.contains("offset_of!(ImageWorkspaceAccessSignal, bounded_width) == 40"));
  CHECK(generated.contains("offset_of!(ImageWorkspaceAccessSignal, bounded_height) == 44"));
  CHECK(generated.contains("offset_of!(Record, presentation_revision) == 64"));
  CHECK_FALSE(generated.contains("Atomic"));
  CHECK_FALSE(generated.contains("cbor"));
  CHECK_FALSE(generated.contains("application_bindings"));
  CHECK_FALSE(generated.contains("WGSL"));
  using mmltk::controller::presentation::detail::SourceSampling;
  std::ostringstream application;
  app::browser::ApplicationWorkspaceAbiEmitter(application).EmitApplicationSampling();
  const auto sampling = application.view();
  const auto shader = sampling.find("impl SourceSampling {\npub const WGSL:");
  REQUIRE(shader != std::string_view::npos);
  const auto records = sampling.substr(0, shader);
  CHECK(records.contains("pub struct SamplingIdentity"));
  CHECK(generated.contains(records));
  std::ostringstream rust;
  std::ostringstream wgsl;
  rust << "pub struct SourceSampling {\n";
  wgsl << "impl SourceSampling {\npub const WGSL: &'static str = r#\"struct SourceSampling {\n";
  [&]<class Sampling>() {
    template for (constexpr auto field :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^Sampling, std::meta::access_context::current()))) {
      constexpr auto name = std::meta::identifier_of(field);
      rust << "pub " << name << ": u32,\n";
      wgsl << "    src_" << name << ": u32,\n";
    }
  }.template operator()<SourceSampling>();
  rust << "}\n";
  wgsl << "}\n\"#;\n}\n";
  CHECK(records.contains(rust.view()));
  CHECK(sampling.substr(shader) == wgsl.view());
}

TEST_CASE("Maximum Annotation logical and distinct Upscale facts retain the existing wire budgets",
          "[browser][annotation][capacity]") {
  using namespace mmltk::controller;
  namespace c = contracts;
  AnnotationSnapshot snapshot;
  snapshot.revision = snapshot.ui_revision = snapshot.input_document_epoch = 1U;
  snapshot.ready = true;
  auto& ui = snapshot.ui;
  ui.document_revision = ui.scene_revision = ui.interaction_revision = 1U;
  auto& scene = ui.scene;
  scene.document = c::WorkspaceResource::From(std::string(c::kWorkspaceResourceCapacity, 'd'), 1U);
  scene.frame_width = scene.frame_height = std::numeric_limits<std::uint16_t>::max();
  scene.frame_ready = true;
  scene.categories.resize(
      c::kAnnotationCategoryCapacity,
      {.value = std::string(mmltk::backend::data::catalog::kClassNameCapacity, 'c')});
  scene.palette.resize(c::kAnnotationCategoryCapacity,
                       {.hue = 123.4567F, .saturation = 0.1234567F, .value = 0.7654321F});
  const c::AnnotationPoint point{1234.5678F, 2345.6789F};
  auto object = browser::test_support::make_annotation_wire_object(point, scene.palette.front());
  object.mask.cleanup_radius = std::numeric_limits<std::uint16_t>::max();
  object.category = static_cast<std::uint16_t>(c::kAnnotationCategoryCapacity - 1U);
  scene.objects.resize(c::kAnnotationObjectCapacity, object);
  scene.objects.front().mask = {
    .runs =
        std::vector<c::AnnotationMaskRun>(c::kAnnotationMaskRunCapacity, {65534U, 65532U, 65534U}),
    .cleanup_radius = std::numeric_limits<std::uint16_t>::max(),
    .present = true,
  };
  ui.editor.selected_object = 0U;
  SECTION("Full geometry retains its previously admitted mask extent") {
    scene.objects.front().mask.runs.resize(32768U);
  }
  SECTION("Half the full geometry retains its previously admitted mask extent") {
    scene.objects.front().mask.runs.resize(131072U);
    scene.objects.resize(c::kAnnotationObjectCapacity / 2U);
  }
  SECTION("Maximum masks share the unchanged aggregate byte budget") {
    // Raising mask capacity does not raise the combined scene byte budget.
    // The former all-fields maximum remains covered independently above.
    REQUIRE_FALSE(ui.valid());
    scene.objects.resize(c::kAnnotationObjectCapacity / 8U);
  }
  REQUIRE(ui.valid());
  // The aggregate mask bound belongs to each scene, not each object. A
  // retained drawable may differ at every point from the logical document.
  auto displayed = scene;
  for (auto& item : displayed.objects) {
    item.shape = c::AnnotationShape::Skeleton;
    item.point.x += 0.12345F;
    for (auto& knot : item.spline_knots)
      knot.in.point.x += 0.23456F;
  }
  displayed.objects.front().shape = c::AnnotationShape::Mask;
  auto value = browser::application_materializer_detail::reflected_value(snapshot);
  REQUIRE(value.has_value());
  browser::wire::CountingEncoder measure{{.max_bytes = browser::kMaxRecordWireBytes,
                                          .max_items = browser::kMaxRecordWireBytes,
                                          .max_depth = browser::kMaxIntentValueDepth}};
  const auto snapshot_size = measure.measure(*value);
  REQUIRE(snapshot_size.has_value());
  INFO("Complete Annotation snapshot bytes: " << *snapshot_size);
  const auto logical_value = browser::application_materializer_detail::reflected_value(ui);
  REQUIRE(logical_value.has_value());
  const auto logical_size = measure.measure(*logical_value);
  REQUIRE(logical_size.has_value());
  INFO("Editable Annotation state bytes: " << *logical_size);
  browser::wire::ByteBuffer encoded;
  REQUIRE(browser::wire::encode(*value, encoded,
                                {.max_bytes = browser::kMaxOutputValueBytes,
                                 .max_items = browser::kMaxOutputValueItems,
                                 .max_depth = browser::kMaxIntentValueDepth}));
  CHECK(encoded.size() <= c::kAnnotationUiStateByteBudget);
  {
    const auto failed =
        browser::encode_system_event<&ApplicationSystems::annotation>(AnnotationFailed{
          .snapshot = snapshot, .detail = std::string(kVisualFailureByteCapacity, 'e')});
    REQUIRE(browser::encode_server_record(browser::ServerRecord{failed}, encoded));
    const browser::IntentReply reply{
      .correlation = 1U,
      .result = browser::application_materializer_detail::encode_result(snapshot)};
    REQUIRE(browser::encode_server_record(browser::ServerRecord{reply}, encoded));
  }
  browser::Bootstrap bootstrap{
    .schema_fingerprint = browser::application_schema_fingerprint<ApplicationSystems>().words,
    .input_epoch = 1U,
    .snapshots = {{.system_id = browser::application_stable_id("annotation"),
                   .value = std::move(*value)}},
  };
  // Reconnect may also retain the full editable source in Explore and its
  // transformed Upscale result while Annotation shows a distinct body scene.
  ExploreSnapshot explore;
  explore.scene = scene;
  UpscaleSnapshot upscale;
  upscale.scene = displayed;
  const auto retain = [&](std::string_view name, const auto& state) {
    auto retained = browser::application_materializer_detail::reflected_value(state);
    REQUIRE(retained.has_value());
    bootstrap.snapshots.push_back(
        {.system_id = browser::application_stable_id(name), .value = std::move(*retained)});
  };
  retain("explore", explore);
  retain("upscale", upscale);
  REQUIRE(browser::encode_server_record(browser::ServerRecord{std::move(bootstrap)}, encoded));
  CHECK(encoded.size() < browser::kMaxRecordWireBytes);
}

namespace {
template <class Product>
void compare_graphics_envelope(std::string_view name, const Product& product,
                               const app::browser::SystemSnapshot* source = nullptr) {
  using namespace mmltk::controller;
  namespace browser = mmltk::controller::browser;
  constexpr auto limits = browser::application_materializer_detail::kGraphicsMetadataLimits;
  browser::WorkspaceImageMetadata metadata{
    .schema_fingerprint = browser::application_schema_fingerprint<ApplicationSystems>().words,
    .frame = product.frame};
  browser::ApplicationSchema<ApplicationSystems>::VisitVisualSources(
      [&]<class Cell, std::meta::info, class Projection>() {
        if (product.frame.source.kind == Projection::kind)
          metadata.product.system_id = Cell::stable_id;
      });
  REQUIRE(metadata.product.system_id);
  if (source)
    metadata.source = browser::SystemSnapshot{.system_id = source->system_id};
  serial::wire::ByteBuffer streamed, reference;
  auto write_direct = [&] {
    browser::application_materializer_detail::write_image_metadata(
        metadata, product, source ? &source->value : nullptr, streamed);
  };
  auto write_reference = [&] {
    auto owned = metadata;
    owned.product.value = serial::reflected_transport_value(product).value();
    if (source)
      owned.source = *source;
    const auto value = serial::reflected_transport_value(owned).value();
    serial::wire::encode(value, reference, limits).value();
  };
  write_direct();
  write_reference();
  REQUIRE(streamed == reference);
  const auto* allocation = streamed.data();
  const bool profile = std::getenv("MMLTK_GRAPHICS_METADATA_PROFILE") != nullptr;
  using Clock = std::chrono::steady_clock;
  for (unsigned sample = 0; sample < (profile ? 10U : 1U); ++sample) {
    const auto observe = [&](auto&& write) {
      const native_gallery_allocations::Scope count;
      const auto start = profile ? Clock::now() : Clock::time_point{};
      write();
      return std::pair{
        native_gallery_allocations::count,
        profile ? std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()
                : 0};
    };
    std::pair<std::size_t, std::int64_t> original, current;
    if (sample % 2U == 0U) {
      original = observe(write_reference);
      current = observe(write_direct);
    } else {
      current = observe(write_direct);
      original = observe(write_reference);
    }
    CAPTURE(name, sample);
    CHECK(streamed == reference);
    CHECK(streamed.data() == allocation);
    CHECK(current.first < original.first);
    if (profile)
      std::fprintf(stderr,
                   "graphics_metadata product=%.*s sample=%u bytes=%zu reference_allocations=%zu "
                   "streamed_allocations=%zu reference_ns=%lld streamed_ns=%lld\n",
                   static_cast<int>(name.size()), name.data(), sample, streamed.size(),
                   original.first, current.first, static_cast<long long>(original.second),
                   static_cast<long long>(current.second));
  }
}
}  // namespace

TEST_CASE("native image and Annotation measurements agree with emitted complete joint metadata",
          "[browser][reflection][capacity][keypoints]") {
  using namespace mmltk::controller;
  namespace catalog = mmltk::backend::data::catalog;
  namespace c = contracts;
  // One comparison exercises the actual owning projection and encoder for each
  // native declaration, including exact and one-byte-short successful budgets.
  const auto compare = [](const auto& source, bool transport,
                          std::size_t budget = kVisualMetadataByteBudget) {
    const auto projected =
        transport ? serial::reflected_transport_value(source) : serial::reflected_value(source);
    const auto measure = [&](std::size_t ceiling) {
      return transport ? serial::measure_transport(
                             source, {.max_bytes = ceiling, .max_items = kVisualMetadataByteBudget})
                       : serial::measure(source, {.max_bytes = ceiling,
                                                  .max_items = kVisualMetadataByteBudget});
    };
    const auto result = measure(budget);
    std::array ceilings{budget, budget, budget};
    for (std::size_t index = 0U; index < ceilings.size(); ++index) {
      const auto ceiling = ceilings[index];
      CAPTURE(transport, ceiling);
      serial::wire::ByteBuffer bytes;
      const auto emitted =
          projected
              ? serial::wire::encode(*projected, bytes,
                                     {.max_bytes = ceiling, .max_items = kVisualMetadataByteBudget})
              : std::expected<void, serial::wire::EncodeError>(std::unexpected(projected.error()));
      if (transport) {
        serial::wire::ByteBuffer streamed;
        const auto written = serial::encode_transport(
            source, streamed, {.max_bytes = ceiling, .max_items = kVisualMetadataByteBudget});
        REQUIRE(written.has_value() == emitted.has_value());
        CHECK(streamed == bytes);
      }
      const auto counted = index == 0U ? result : measure(ceiling);
      REQUIRE(counted.has_value() == emitted.has_value());
      if (!emitted) {
        CHECK(counted.error() == emitted.error());
        if (index == 0U)
          break;
      } else {
        CHECK(*counted == bytes.size());
        if (index == 0U) {
          ceilings[1] = bytes.size();
          ceilings[2] = bytes.size() - 1U;
        }
      }
    }
    return result;
  };
  VisualSkeleton full;
  for (std::size_t joint = 0U; joint < catalog::kKeypointsPerClassCapacity; ++joint) {
    auto name = "joint-" + std::to_string(joint);
    name.resize(catalog::kKeypointNameCapacity, 'j');
    full.schema.names.push_back(std::move(name));
    full.schema.horizontal_flip.push_back(static_cast<catalog::JointIndex>(joint));
    full.schema.oks_sigmas.push_back(.125);
    VisualKeypoint point{
      .point = {static_cast<float>(joint % 64U), static_cast<float>(joint / 64U)},
      .confidence = .75F};
    if (joint % 4U != 0U)
      point.visibility = static_cast<catalog::KeypointVisibility>(joint % 3U);
    if (joint % 2U != 0U)
      point.covariance = std::array{1.25F, -.25F, 2.5F};
    full.joints.push_back(point);
  }
  for (std::size_t distance = 1U; full.schema.skeleton.size() < catalog::kSkeletonEdgeCapacity;
       ++distance)
    for (std::size_t joint = 0U; joint + distance < full.schema.names.size() &&
                                 full.schema.skeleton.size() < catalog::kSkeletonEdgeCapacity;
         ++joint)
      full.schema.skeleton.push_back({static_cast<catalog::JointIndex>(joint),
                                      static_cast<catalog::JointIndex>(joint + distance)});
  REQUIRE_NOTHROW(catalog::validate_keypoint_schema(full.schema));
  REQUIRE(full.schema.names.size() == 256U);
  REQUIRE(full.schema.skeleton.size() == 512U);
  const VisualObjectLabel label{.box = {{0, 0}, {64, 64}},
                                .confidence = .875F,
                                .name = std::string(256U, 'c'),
                                .skeleton = full};
  const VisualSkeleton small{
    .schema = {{"left", "right"}, {{0U, 1U}}, {1U, 0U}, {.1, .1}},
    .joints = {{{1, 2}, .5F, catalog::KeypointVisibility::Occluded, {}},
               {{3, 4}, .75F, catalog::KeypointVisibility::Visible, std::array{1.0F, 0.0F, 1.0F}}}};
  PredictImageMetadata prediction;
  prediction.content_identity = 1U;
  prediction.frame = visual_frame({PresentationSourceKind::Predict, 1U}, {64U, 64U}, 1U);
  prediction.labels = {label, VisualObjectLabel{.skeleton = small}, VisualObjectLabel{}};
  prediction.preview = {.labels = true,
                        .boxes = true,
                        .masks = false,
                        .keypoints = true,
                        .uncertainty = true,
                        .confidence_threshold = .5F};
  LiveImageMetadata live{
    .capture = {LiveSource::Screen, {17, 2}, {1920, 1080}, {390, 211, 64, 64}, false},
    .frame = visual_frame({PresentationSourceKind::Live, 1U}, {64U, 64U}, 2U),
    .analyzed = true,
    .decisions = {{.candidate = 0, .raw = .875F, .adjusted = .875F, .evidence_available = true},
                  {.candidate = 1, .raw = .875F, .adjusted = .875F, .evidence_available = false},
                  {.candidate = 2,
                   .raw = .4F,
                   .evidence = .5F,
                   .adjusted = .65F,
                   .evidence_available = true}},
    .labels = prediction.labels};
  const auto candidate_facts = serial::reflected_value(live.decisions);
  REQUIRE(candidate_facts);
  decltype(live.decisions) decoded_decisions;
  REQUIRE(serial::decode_into(decoded_decisions, *candidate_facts));
  CHECK(decoded_decisions == live.decisions);
  ValidationImageMetadata validation;
  validation.frame = visual_frame({PresentationSourceKind::Validation, 1U}, {128U, 64U}, 3U);
  validation.content_identity = 1U;
  validation.samples.front().identity = {1U, 0U};
  validation.samples.back().identity = {1U, 1U};
  validation.samples.front().available = validation.samples.back().available = true;
  validation.samples.front().labels = {
    {.name = label.name, .skeleton = full}, {.ground_truth = true, .skeleton = small}, {}};
  validation.samples.back().labels = {{.ground_truth = true, .skeleton = full}, {}};
  c::AnnotationUiState annotation;
  annotation.document_revision = annotation.scene_revision = annotation.interaction_revision = 1U;
  auto& scene = annotation.scene;
  scene.document = c::WorkspaceResource::From("counting://document", 1U);
  prediction.document = live.document = validation.document = {scene.document, 1U};
  scene.frame_width = scene.frame_height = 64U;
  scene.frame_ready = true;
  scene.categories = {{"complete"}, {"small"}, {"empty"}};
  scene.keypoint_schemas = {full.schema, small.schema, {}};
  auto object = browser::test_support::make_annotation_wire_object({1, 2}, {});
  object.shape = c::AnnotationShape::Skeleton;
  object.skeleton_nodes.clear();
  object.skeleton_edges.clear();
  for (std::size_t joint = 0U; joint < full.joints.size(); ++joint)
    object.skeleton_nodes.push_back(
        {full.schema.names[joint], full.joints[joint].point,
         full.joints[joint].visibility.value_or(catalog::KeypointVisibility::Unannotated)});
  for (const auto edge : full.schema.skeleton)
    object.skeleton_edges.push_back({edge.first, edge.second});
  scene.objects = {object,
                   c::AnnotationObject{.name = c::AnnotationText::From("empty"), .category = 2U}};
  REQUIRE(annotation.valid());
  compare_graphics_envelope("preview",
                            LiveImageMetadata{.capture = {.preview = true}, .frame = live.frame});
  compare_graphics_envelope("live", live);
  compare_graphics_envelope("predict", prediction);
  compare_graphics_envelope("validation_gallery", validation);
  ExploreImageMetadata explore{
    .frame = visual_frame({PresentationSourceKind::Explore, 1U}, {64U, 64U}, 4U)};
  explore.dataset.class_names = scene.categories;
  explore.order.visible_indices = {0U, 1U};
  explore.labels.push_back({.box = {{0, 0}, {8, 8}}});
  compare_graphics_envelope("explore_gallery", explore);
  explore.mode = ExploreMode::Detail;
  explore.selected_image = 1U;
  explore.scene = scene;
  explore.scene.objects[0].mask = {.runs = {{1U, 2U, 3U}, {2U, 2U, 3U}}, .present = true};
  compare_graphics_envelope("explore_detail", explore);
  AnnotationImageMetadata edited{
    .frame = visual_frame({PresentationSourceKind::Annotation, 1U}, {64U, 64U}, 5U),
    .diagnostics = AnnotationRenderedFacts{},
    .assist_revision = 3U};
  compare_graphics_envelope("annotation", edited);
  const auto compare_derived = [&](std::string_view name, const auto& input) {
    constexpr auto scale = UpscaleImageMetadata::output_scale;
    auto frame = input.frame;
    frame.source = {PresentationSourceKind::Upscale, 1U};
    frame.revision = 6U;
    frame.extent = {frame.extent.width * scale, frame.extent.height * scale};
    frame.content = {frame.content.x * scale, frame.content.y * scale, frame.content.width * scale,
                     frame.content.height * scale};
    UpscaleImageMetadata derived{.frame = frame,
                                 .input = input.frame,
                                 .prepared_extent = input.frame.extent,
                                 .prepared_content = input.frame.content,
                                 .scene = explore.scene};
    browser::SystemSnapshot embedded{.value = serial::reflected_transport_value(input).value()};
    browser::ApplicationSchema<ApplicationSystems>::VisitVisualSources(
        [&]<class Cell, std::meta::info, class Projection>() {
          if (Projection::kind == input.frame.source.kind)
            embedded.system_id = Cell::stable_id;
        });
    compare_graphics_envelope(name, derived, &embedded);
  };
  compare_derived("upscale_explore", explore);
  compare_derived("upscale_predict", prediction);
  compare_derived("upscale_live", live);
  for (const bool transport : {false, true}) {
    REQUIRE(compare(prediction, transport));
    REQUIRE(compare(live, transport));
    const LiveImageMetadata preview{
      .capture = {LiveSource::Screen, {17, 2}, {1920, 1080}, {0, 0, 1920, 1080}, true},
      .frame = live.frame};
    REQUIRE(compare(preview, transport));
    REQUIRE(compare(validation, transport));
    REQUIRE(compare(annotation, transport));
  }
  validation.detail = true;
  validation.selected = validation.samples.front().identity;
  compare_graphics_envelope("validation_detail", validation);
  compare_derived("upscale_validation", validation);
  REQUIRE(compare(validation, true));
  REQUIRE(visual_metadata_admitted(prediction));
  REQUIRE(visual_metadata_admitted(live));
  REQUIRE(visual_metadata_admitted(validation));
  prediction.labels.assign(32U, label);
  REQUIRE(compare(prediction, true, kPredictSnapshotByteBudget));
  prediction.labels.resize(64U, label);
  REQUIRE_FALSE(compare(prediction, true, kPredictSnapshotByteBudget));
  REQUIRE(compare(prediction, true));
  REQUIRE(visual_metadata_admitted(prediction));
  prediction.labels.resize(128U, label);
  REQUIRE_FALSE(compare(prediction, true));
  CHECK_FALSE(visual_metadata_admitted(prediction));
  live.labels = prediction.labels;
  REQUIRE_FALSE(compare(live, true));
  CHECK_FALSE(visual_metadata_admitted(live));
  validation.samples.front().labels.resize(128U, validation.samples.front().labels.front());
  REQUIRE_FALSE(compare(validation, true));
  CHECK_FALSE(visual_metadata_admitted(validation));
  // Annotation intentionally admits through its conservative document policy.
  // Exact serialization still accepts some forms that that policy refuses.
  scene.objects.assign(64U, object);
  CHECK_FALSE(annotation.valid());
  REQUIRE(compare(annotation, false));
  scene.objects.resize(128U, object);
  REQUIRE_FALSE(compare(annotation, false));
  // Native projection errors retain field context even under zero aggregate
  // budget; malformed UTF-8 remains a wire error without a reflected path.
  prediction.labels = {label};
  prediction.labels.front().skeleton.joints.front().confidence =
      std::numeric_limits<float>::infinity();
  const auto invalid_joint = compare(prediction, true, 0U);
  REQUIRE_FALSE(invalid_joint);
  CHECK(invalid_joint.error().code == serial::wire::ErrorCode::LimitExceeded);
  CHECK(invalid_joint.error().path == "labels.skeleton.joints.confidence");
  prediction.labels.front().skeleton.joints.front().confidence = .75F;
  prediction.labels.front().skeleton.joints.front().covariance =
      std::array{1.0F, std::numeric_limits<float>::infinity(), 1.0F};
  const auto invalid_covariance = compare(prediction, true, 0U);
  REQUIRE_FALSE(invalid_covariance);
  CHECK(invalid_covariance.error().code == serial::wire::ErrorCode::InvalidFloat);
  CHECK(invalid_covariance.error().path == "labels.skeleton.joints.covariance");
  live.labels = {label};
  live.labels.front().skeleton.schema.names.front().push_back('x');
  const auto invalid_name = compare(live, true, 0U);
  REQUIRE_FALSE(invalid_name);
  CHECK(invalid_name.error().path == "labels.skeleton.schema.names");
  validation.samples.front().labels = {{.name = std::string("\xc0\x80", 2U)}};
  const auto invalid_utf8 = compare(validation, true);
  REQUIRE_FALSE(invalid_utf8);
  CHECK(invalid_utf8.error().code == serial::wire::ErrorCode::InvalidUtf8);
  CHECK(invalid_utf8.error().path.empty());
  scene.objects = {object};
  scene.objects.front().skeleton_nodes.front().visibility =
      static_cast<catalog::KeypointVisibility>(255U);
  const auto invalid_annotation = compare(annotation, false, 0U);
  REQUIRE_FALSE(invalid_annotation);
  CHECK(invalid_annotation.error().path == "scene.objects.skeleton_nodes.visibility");
}

TEST_CASE("Predict scalar progress excludes full retained labels and keeps native observation",
          "[browser][predict][reflection]") {
  using namespace mmltk::controller;
  constexpr auto snapshot_budget =
      browser::application_schema_detail::annotation_value<^^PredictSystem::snapshot,
                                                           contracts::reflection::Snapshot>()
          .byte_budget;
  // Joint products have aggregate admission, not a Cartesian allocation of
  // every object's maximum schema. The existing per-value ceiling remains.
  STATIC_REQUIRE(snapshot_budget == kPredictSnapshotByteBudget);
  STATIC_REQUIRE(snapshot_budget <= browser::kMaxOutputValueBytes);
  STATIC_REQUIRE(kVisualMetadataByteBudget == browser::kMaxOutputValueBytes);
  PredictSnapshot snapshot;
  CHECK_FALSE(PredictSystem::visual_source::Observe(snapshot).valid());
  snapshot.revision = 19U;
  snapshot.content_identity = std::uint64_t{1} << 40U;
  snapshot.frame = visual_frame({PresentationSourceKind::Predict, 1U}, {64U, 64U}, 7U);
  snapshot.operation.generation_frontier = 3U;
  snapshot.operation.active = true;
  snapshot.operation.terminal =
      contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Running, 3U);
  snapshot.operation.progress = {9U, 7U, 0U, "Decoded"};
  snapshot.video = true;
  snapshot.labels.resize(contracts::kAnnotationObjectCapacity);
  for (auto& label : snapshot.labels)
    label.name.assign(256U, 'c');
  const auto full = browser::application_materializer_detail::reflected_value(snapshot);
  REQUIRE(full);
  browser::wire::CountingEncoder full_measure{{.max_bytes = snapshot_budget,
                                               .max_items = browser::kMaxOutputValueItems,
                                               .max_depth = browser::kMaxIntentValueDepth}};
  REQUIRE(full_measure.measure(*full));
  const auto* retained_labels = snapshot.labels.data();
  const auto progress = reflect::project_record<PredictProgressState>(snapshot);
  CHECK(progress.revision == 19U);
  CHECK(progress.operation.progress == snapshot.operation.progress);
  CHECK(progress.video);
  auto updated = progress;
  ++updated.revision;
  updated.paused = true;
  browser::check_progress_bindings(snapshot, updated,
                                   {"revision", "operation", "execution", "paused", "video"});
  CHECK(snapshot.paused);
  CHECK(snapshot.revision == 20U);
  CHECK(snapshot.labels.data() == retained_labels);
  CHECK(snapshot.labels.size() == contracts::kAnnotationObjectCapacity);
  snapshot.paused = progress.paused;
  snapshot.revision = progress.revision;
  const auto encoded =
      browser::application_materializer_detail::reflected_value(PredictProgress{progress});
  REQUIRE(encoded);
  const auto observed = PredictSystem::visual_source::Observe(snapshot);
  CHECK(observed.snapshot_revision == snapshot.frame.revision);
  CHECK(observed.frame == snapshot.frame);
  CHECK(snapshot.labels.data() == retained_labels);
  const auto metadata = PredictSystem::visual_source::ImageOf(snapshot);
  CHECK(metadata.content_identity == snapshot.content_identity);
  CHECK(metadata.labels.size() == contracts::kAnnotationObjectCapacity);
  snapshot.labels.clear();
  CHECK(browser::application_materializer_detail::reflected_value(
            PredictProgress{reflect::project_record<PredictProgressState>(snapshot)}) == encoded);
  browser::wire::CountingEncoder measure{
    {.max_bytes = 4096U, .max_items = 4096U, .max_depth = browser::kMaxIntentValueDepth}};
  const auto bytes = measure.measure(*encoded);
  REQUIRE(bytes);
  CHECK(*bytes < 256U);
  snapshot.frame = visual_frame({PresentationSourceKind::Predict, 1U}, {}, 8U);
  const auto invalidated = PredictSystem::visual_source::Observe(snapshot);
  CHECK_FALSE(invalidated.valid());
  CHECK(invalidated.snapshot_revision == 8U);
  CHECK(invalidated.frame != observed.frame);
}

namespace mmltk::controller::browser {
TEST_CASE("workflow output destinations have one mutable directory authority",
          "[controller][browser][reflection][output]") {
  const auto entries = services::file_dialog_catalog().entries();
  for (const std::string_view path :
       {"workflows.train.output.directory", "workflows.validate.output.directory",
        "workflows.predict.output.directory", "workflows.export_state.output.directory"}) {
    CAPTURE(path);
    std::size_t matches = 0U;
    contracts::visit_settings_leaves<contracts::GuiSettingsState>(
        [&]<class Owner, class Declaration, class Member>(
            const contracts::SettingsLeafFact& field) {
          if (field.path != path)
            return;
          ++matches;
          CHECK(field.mutable_leaf);
          CHECK(field.stable_id == contracts::settings_field_stable_id(path));
        });
    CHECK(matches == 1U);
    const auto dialog = std::ranges::find(
        entries, path,
        [](const services::FileDialogDescriptor& entry) { return entry.field_path.view(); });
    REQUIRE(dialog != entries.end());
    CHECK(dialog->stable_id == contracts::settings_field_stable_id(path));
    CHECK(dialog->mode == contracts::FileDialogMode::OpenFolder);
  }
  for (const std::string_view path :
       {"workflows.train.request.output_dir", "workflows.validate.request.report_json_path",
        "workflows.predict.request.output_path"}) {
    CAPTURE(path);
    std::size_t matches = 0U;
    contracts::visit_settings_leaves<contracts::GuiSettingsState>(
        [&]<class Owner, class Declaration, class Member>(
            const contracts::SettingsLeafFact& field) {
          if (field.path != path)
            return;
          ++matches;
          CHECK_FALSE(field.mutable_leaf);
        });
    CHECK(matches == 1U);
    CHECK(std::ranges::none_of(entries, [&](const services::FileDialogDescriptor& entry) {
      return entry.field_path.view() == path;
    }));
  }
}
}  // namespace mmltk::controller::browser

TEST_CASE("Maximum training source retention fits JSON process browser and bootstrap envelopes",
          "[browser][training][capacity]") {
  rf::TrainRequest request;
  request.lanes = rf::kMaximumTrainingModels;
  request.use_ema = true;
  // CLEANUP-IGNORE: Telemetry and browser-contract fixtures independently select the maximal periodic model catalog before distinct projections.
  request.lane_configuration.mode = rf::TrainLaneMode::PeriodicAveraging;
  rf::resize_training_models(request.lane_configuration, rf::kMaximumTrainingModels, request.recipe,
                             request.seed);
  rf::TrainingProgressDocument document;
  auto& current = document.record;
  current.run_id = std::string(64, 'r');
  current.attempt_id = std::string(64, 'a');
  current.progress.session_id = current.run_id;
  current.progress.epoch = 7;
  current.role = rf::TrainingRecordRole::Epoch;
  current.progress.phase = rf::TrainingPhase::EpochComplete;
  document.sources.catalog = rf::training_source_catalog(request);
  const std::string path(reflect::kMaximumPathBytes, '\1');
  for (const auto& source : document.sources.catalog.available) {
    ++current.sequence;
    current.evaluated_weights = source.weights;
    current.progress.scope = source.scope;
    current.progress.model_id = source.model_id;
    current.progress.checkpoint_path = path;
    current.progress.full_checkpoint_path = path;
    current.progress.artifact.emplace();
    auto& artifact = *current.progress.artifact;
    artifact.session_id = current.run_id;
    artifact.model_id = source.model_id;
    artifact.weights = source.weights;
    artifact.epoch = 7;
    artifact.path = path;
    artifact.initialization = artifact.configuration = artifact.content = artifact.sha256 =
        artifact.validation = std::string(64, 'a');
    current.progress.val.emplace();
    current.progress.val->mask.emplace();
    artifact.evaluation = current.progress.val;
    rf::retain_training_source(document.sources, current);
  }
  document.sources.execution.emplace();
  document.sources.selected.emplace();
  auto& selected = *document.sources.selected;
  selected.artifact = *current.progress.artifact;
  selected.artifact.weights = rf::EvaluatedWeights::Soup;
  selected.artifact.selection_metric = .5;
  selected.validation = *selected.artifact.evaluation;
  selected.best_individual_metric = .5;
  for (std::uint64_t model = 1; model <= rf::kMaximumTrainingModels; ++model) {
    selected.ingredients.push_back({model, std::string(64, 'b'), 1.0 / rf::kMaximumTrainingModels});
    document.sources.distributions.push_back({model, 7, 100, 150, 200, 300, 2, 3});
  }
  document.final.emplace();
  document.final->selected = selected;
  current.role = rf::TrainingRecordRole::Terminal;
  current.progress.phase = rf::TrainingPhase::Error;
  for (std::uint64_t model = 0; model <= rf::kMaximumTrainingModels; ++model) {
    current.progress.failure =
        rf::TrainingFailure{current.run_id, model, model + 1, std::string(65536, '\1')};
    rf::retain_training_source(document.sources, current);
  }
  REQUIRE_NOTHROW(rf::validate_training_sources(document.sources, current));
  std::vector<std::byte> scratch(rf::kTrainingProgressWireBytes);
  const serial::wire::Limits limits{
    .max_bytes = rf::kTrainingProgressDocumentBytes, .max_items = 131072, .max_depth = 32};
  const auto json = serial::reflected_json(document, scratch, limits).dump();
  CHECK(json.size() < rf::kTrainingProgressDocumentBytes);
  CHECK(json.size() >
        6U * 1024U * 1024U);  // Real worst-case JSON escaping, not an ASCII-only fixture.
  const auto decoded = serial::decode_reflected_json<rf::TrainingProgressDocument>(json, limits);
  CHECK(decoded.sources == document.sources);
  app::TrainingSnapshot snapshot;
  snapshot.metrics = current;
  snapshot.sources = document.sources;
  const auto measured = serial::measure(
      snapshot,
      {.max_bytes = rf::kTrainingProgressWireBytes, .max_items = 131072, .max_depth = 32});
  REQUIRE(measured);
  CHECK(*measured <
        2U * 1024U * 1024U);  // Leaves the original complete-owner budget for other Training facts.
  app::TrainingProgress progress;
  progress.metrics = current;
  progress.sources = document.sources;
  app::TrainingSnapshot installed;
  app::browser::check_progress_bindings(
      installed, progress, {"revision", "activity", "local", "metrics", "sources", "persistence"});
  CHECK(installed.metrics == current);
  CHECK(installed.sources == document.sources);
  REQUIRE(serial::measure(
      progress,
      {.max_bytes = app::browser::kMaxOutputValueBytes, .max_items = 131072, .max_depth = 32}));
  STATIC_REQUIRE(rf::kTrainingProgressWireBytes <= app::browser::kMaxOutputValueBytes);
  STATIC_REQUIRE(
      serial::reflected_structural_cbor_bytes<std::variant<app::browser::Bootstrap>>(
          app::browser::ApplicationSchema<app::ApplicationSystems>::BootstrapPayloadBudget()) <=
      app::browser::kMaxRecordWireBytes);
}

namespace mmltk::controller::browser {
TEST_CASE("Dataset progress projects the canonical revisioned compile state without inspection",
          "[controller][browser][reflection][dataset]") {
  contracts::ArtifactUiState full;
  full.revision = 19;
  full.generation = 3;
  full.active = true;
  full.progress.phase = contracts::ArtifactCompilePhase::Pixels;
  full.progress.completed = 9;
  full.progress.total = 10;
  full.inspection.detail = "inspection belongs only to full snapshots";
  const auto progress = reflect::project_record<contracts::ArtifactCompileState>(full);
  CHECK(progress == static_cast<const contracts::ArtifactCompileState&>(full));
  contracts::ArtifactUiState installed;
  installed.inspection.detail = "retained inspection";
  check_progress_bindings(installed, progress,
                          {"revision", "generation", "active", "progress", "terminal"});
  CHECK(static_cast<const contracts::ArtifactCompileState&>(installed) == progress);
  CHECK(installed.inspection.detail == "retained inspection");
  const auto event = encode_system_event<&ApplicationSystems::dataset>(DatasetProgress{progress});
  CHECK(event.delivery == contracts::reflection::EventDelivery::LatestState);
  CHECK(event.state_revision == full.revision);
  contracts::ArtifactCompileState roundtrip;
  const auto projected = serial::reflected_value(progress);
  REQUIRE(projected);
  const auto decoded = serial::decode_into(roundtrip, *projected);
  REQUIRE(decoded);
  CHECK(roundtrip == progress);
  const auto settled = encode_system_event<&ApplicationSystems::dataset>(DatasetChanged{full});
  CHECK(settled.delivery == contracts::reflection::EventDelivery::Critical);
}
}  // namespace mmltk::controller::browser

namespace mmltk::controller::browser {
TEST_CASE("Live policy edits and complete settings fit their independent wire envelopes",
          "[browser][live][settings][capacity]") {
  namespace live = backend::media::live;
  LiveTelemetry frame;
  REQUIRE(serial::measure_transport(frame, {.max_bytes = 4096, .max_items = kMaxOutputValueItems}));
  LiveCatalogPage page{.cursor = {1, 0, 0}, .next = LiveCatalogCursor{1, 0, 16}};
  page.schema.names.resize(16, std::string(backend::data::catalog::kKeypointNameCapacity, 'x'));
  page.schema.skeleton.resize(16);
  page.schema.horizontal_flip.resize(16);
  page.schema.oks_sigmas.resize(16);
  REQUIRE(serial::measure_transport(page, {.max_bytes = 16384, .max_items = kMaxOutputValueItems}));
  live::LiveAssistLayer layer{.id = {1},
                              .target = live::LiveClassKey{1, {"red"}},
                              .binding = live::LiveSpatialBinding{
                                live::LiveSource::VideoDevice, {1, 1}, {90, 60}, {0, 0, 90, 60}}};
  layer.recipe.connected = true;
  layer.recipe.color.enabled = true;
  layer.recipe.seeds.resize(backend::imaging::kAssistSeedCapacity);
  live::LiveLayerEdit insert;
  insert.value = layer;
  live::LivePolicyEdit edit{1, live::LiveEditDelivery::Commit, insert};
  const auto request =
      serial::measure(edit, {.max_bytes = kMaxIntentValueBytes, .max_items = kMaxIntentValueItems});
  REQUIRE(request);
  contracts::SettingsUiState settings;
  settings.settings_state = contracts::default_gui_settings_state();
  auto& configured = settings.settings_state.workflows.live;
  while (configured.policy.layers.size() < live::kLiveLayerCapacity) {
    auto candidate = configured;
    layer.id.value = static_cast<std::uint32_t>(candidate.policy.layers.size() + 1);
    candidate.policy.layers.push_back(layer);
    if (!serial::measure(candidate, contracts::kLiveSettingsPersistenceLimits))
      break;
    configured = std::move(candidate);
  }
  REQUIRE_FALSE(configured.policy.layers.empty());
  REQUIRE(configured.policy.layers.size() < live::kLiveLayerCapacity);
  auto excessive = settings.settings_state;
  ++layer.id.value;
  excessive.workflows.live.policy.layers.push_back(layer);
  CHECK_FALSE(contracts::gui_settings_valid(excessive));
  auto name_heavy = settings.settings_state;
  auto& names = name_heavy.workflows.live.policy;
  names = {};
  for (std::uint64_t catalog = 1; catalog <= backend::data::catalog::kClassCatalogCapacity;
       ++catalog)
    names.classes.push_back(
        {{catalog, {std::string(backend::data::catalog::kClassNameCapacity, 'x')}}, .25F});
  CHECK_FALSE(
      serial::measure(name_heavy.workflows.live, contracts::kLiveSettingsPersistenceLimits));
  CHECK_FALSE(contracts::gui_settings_valid(name_heavy));
  const auto saved = serial::measure(configured, contracts::kLiveSettingsPersistenceLimits);
  REQUIRE(saved);
  REQUIRE(serial::measure_transport(settings, {.max_bytes = contracts::kSettingsUiStateByteBudget,
                                               .max_items = kMaxOutputValueItems}));
  ApplicationLogicalResultT<LiveSnapshot> running;
  running.running = true;
  running.model_phase = LiveModelPhase::Ready;
  auto& capture = running.capture;
  capture.mode = LiveCaptureMode::Editing;
  capture.identity = {1, 1};
  capture.source_extent = capture.maximum_crop = {640, 640};
  auto candidate = contracts::default_gui_settings_state();
  auto& models = candidate.workflows.live;
  for (std::uint32_t id = 0; id < live::kLiveModelSlots; ++id) {
    if (id)
      models.other_models.emplace_back().slot = id;
    auto& status = running.model_slots.emplace_back();
    status.slot = id;
    if (id == 1) {
      status.phase = LiveModelPhase::Failed;
      status.error.assign(kVisualFailureByteCapacity, 'e');
    } else if (id == 2) {
      status.phase = LiveModelPhase::Preparing;
      status.progress.stage = contracts::ModelProgressStage::PreparingEngine;
      status.progress.activity.assign(contracts::kModelDetailCapacity, 'p');
      running.model_progress = status.progress;
    } else {
      status.phase = LiveModelPhase::Ready;
      auto& ready = status.admitted_model.emplace();
      ready.model = contracts::live_model_selection(*models.model_at(id));
      ready.model.selection.artifact.assign(contracts::kModelArtifactCapacity, 'm');
      if (!running.admitted_model)
        running.admitted_model = ready;
    }
  }
  const auto layout = [&](std::uint32_t slot, auto& regions, auto& routes) {
    LiveCrop crop{capture.identity, {{0, 0, 640, 640}}, {{slot}}};
    for (std::size_t index = 0; index < 192; ++index) {
      auto& name = crop.routes.front().classes.emplace_back(std::to_string(slot) + "-" +
                                                            std::to_string(index));
      name.resize(backend::data::catalog::kClassNameCapacity, 'a');
    }
    REQUIRE(capture.check(crop));
    REQUIRE(serial::measure(
        crop, {.max_bytes = kMaxIntentValueBytes, .max_items = kMaxIntentValueItems}));
    models.capture_regions = {{0, 0, capture.source_extent, crop.routes.front()}};
    REQUIRE(contracts::gui_settings_valid(candidate));
    capture.protected_slots[slot] = true;
    regions = std::move(crop.regions);
    routes = std::move(crop.routes);
  };
  layout(1, capture.regions, capture.routes);
  layout(2, capture.default_regions, capture.default_routes);
  layout(3, capture.previous_regions, capture.previous_routes);
  capture.committed = capture.regions.front();
  capture.previous_crop = capture.previous_regions.front();
  constexpr auto budget =
      application_schema_detail::annotation_value<^^LiveSystem::snapshot,
                                                  contracts::reflection::Snapshot>()
          .byte_budget;
  const auto measured =
      serial::measure_transport(running, {.max_bytes = budget, .max_items = kMaxOutputValueItems});
  REQUIRE(measured);
  CHECK(*measured > 64U * 1024U);
  Bootstrap bootstrap{};
  bootstrap.schema_fingerprint = application_schema_fingerprint<ApplicationSystems>().words;
  bootstrap.input_epoch = 1;
  ApplicationSchema<ApplicationSystems>::VisitSnapshotDefaults([&]<class Cell, class Value>(
                                                                   const Value& value) {
    auto projected = [&] {
      if constexpr (std::same_as<Value, contracts::SettingsUiState>)
        return application_materializer_detail::reflected_value(settings);
      else if constexpr (std::same_as<Value, decltype(running)>)
        return application_materializer_detail::reflected_value(running);
      else
        return application_materializer_detail::reflected_value(value);
    }();
    REQUIRE(projected);
    bootstrap.snapshots.push_back({.system_id = Cell::stable_id, .value = std::move(*projected)});
  });
  wire::ByteBuffer encoded;
  REQUIRE(encode_server_record(ServerRecord{std::move(bootstrap)}, encoded));
  INFO("Complete bootstrap " << encoded.size() << " bytes, Live " << *measured
                             << " bytes, named Live settings " << *saved << " bytes, edit "
                             << *request << " bytes");
  CHECK(encoded.size() > *measured);
  CHECK(encoded.size() <= kMaxRecordWireBytes);
}
}  // namespace mmltk::controller::browser

namespace mmltk::controller::browser {
TEST_CASE(
    "Optional deployment controls retain typed member identities and resolve the calibration "
    "dialog in each workflow",
    "[browser][settings][deployment]") {
  std::vector<std::string> sources, paths, enabled;
  bool has_predict_backend = false;
  contracts::visit_settings_leaves<contracts::GuiSettingsState>(
      [&]<class Owner, class Declaration, class Member>(const auto& field) {
        if constexpr (std::same_as<Owner, rf::PredictRequest> &&
                      std::same_as<Member, std::optional<rf::InferenceArtifactKind>>) {
          CHECK(field.path == "workflows.predict.request.backend");
          CHECK(field.mutable_leaf);
          CHECK(field.stable_id ==
                contracts::settings_field_stable_id("workflows.predict.request.backend"));
          has_predict_backend = true;
        }
        if constexpr (std::same_as<Owner, rf::OptionalDeploymentRequest> ||
                      std::same_as<Owner, rf::DeploymentCalibration>) {
          REQUIRE(field.mutable_leaf);
          REQUIRE(field.stable_id == contracts::settings_field_stable_id(field.path));
          std::string projected;
          std::size_t optional_parents = 0;
          std::remove_cvref_t<decltype(field)>::field::VisitAncestors([&]<class Parent>() {
            projected += reflect::materialized_member_name<Parent::pointer>();
            projected += '.';
            if constexpr (contracts::settings_vocabulary::editable_optional_record_v<
                              typename Parent::member_type>)
              ++optional_parents;
          });
          projected += reflect::materialized_member_name<Declaration::pointer>();
          CHECK(projected == field.path);
          CHECK(field.identity.valid());
          if constexpr (std::same_as<Owner, rf::DeploymentCalibration>) {
            CHECK(optional_parents ==
                  (field.workflows.allows(contracts::FeatureId::Export) ? 1U : 2U));
          } else
            CHECK(optional_parents == 0);
          if constexpr (std::same_as<Owner, rf::OptionalDeploymentRequest>) {
            static_assert(std::same_as<Member, bool>);
            enabled.emplace_back(field.path);
          } else if constexpr (std::same_as<Member, rf::CalibrationSource>)
            sources.emplace_back(field.path);
          else if constexpr (std::same_as<Member, std::filesystem::path>)
            paths.emplace_back(field.path);
        }
      });
  REQUIRE(has_predict_backend);
  REQUIRE(enabled.size() == 4);
  REQUIRE(paths.size() == 5);
  REQUIRE(sources.size() == paths.size());
  auto defaults = contracts::default_gui_settings_state();
  auto& installed = defaults.workflows.predict.request.deployment.emplace();
  installed.calibration.emplace().path = "/existing.npy";
  std::size_t calibrated_paths = 0;
  ApplicationSchema<ApplicationSystems>::VisitSettingsDefaults(
      defaults,
      [&]<class Owner, class Declaration, class Member>(const auto& field, const Member& value) {
        if constexpr (std::same_as<Owner, rf::DeploymentCalibration> &&
                      std::same_as<Member, std::filesystem::path>) {
          ++calibrated_paths;
          if (field.path.starts_with("workflows.predict."))
            CHECK(&value == &installed.calibration->path);
          else
            CHECK(value == rf::DeploymentCalibration{}.path);
        }
      });
  CHECK(calibrated_paths == paths.size());
  const auto entries = services::file_dialog_catalog().entries();
  for (const auto& path : paths) {
    const auto dialog = std::ranges::find(entries, contracts::settings_field_stable_id(path),
                                          &services::FileDialogDescriptor::stable_id);
    REQUIRE(dialog != entries.end());
    CHECK(std::ranges::find(sources, dialog->calibration_source_path.view()) != sources.end());
    CHECK_FALSE(dialog->defer_apply());
  }
}
}  // namespace mmltk::controller::browser
