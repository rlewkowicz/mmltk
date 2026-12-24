#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/frameworks/reflection/record_projection.h"
#include "src/controller/contracts/application_systems.h"
#include "src/controller/contracts/source_selection.h"
#include "src/controller/browser/application_schema.h"
#include "src/controller/browser/application_settings_access_emitter.h"
#include "src/controller/browser/application_workspace_abi_emitter.h"
#include "src/controller/browser/application_materializer.h"
#include "src/controller/browser/application_outer_routing_emitter.h"
#include "src/controller/browser/application_visual_projection_emitter.h"
#include "src/controller/browser/application_event_publisher.h"
#include "src/controller/browser/tests/annotation_wire_fixture.h"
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
#include <limits>
#include <memory>
#include <meta>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <variant>
#include "src/backend/imaging/resample/image_resize.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/controller/contracts/gui_settings_states.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/presentation/abi/workspace_frame_signal.h"
#include "src/controller/presentation/abi/workspace_surface_import_abi.h"
#include "src/controller/services/file_dialog/file_dialog_catalog.h"
#include "src/controller/presentation/tests/support/allocation_tracking.h"
#include "src/controller/subsystems/annotation/annotation_system.h"
#include "src/controller/subsystems/explore/explore_system.h"
#include "src/controller/subsystems/upscale/upscale_system.h"
#include "src/controller/subsystems/system/predict_system.h"
#include "src/controller/subsystems/validate/validation_types.h"
#include "src/controller/subsystems/live/live_system.h"
#include "src/controller/presentation/visual_document.h"
#include "src/frameworks/serialization/reflected_cbor.h"
#include "src/frameworks/serialization/reflected_json.h"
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
class[[= mmltk::frameworks::reflection::OpaqueRelationStorage{}]] OverrideState final {
public:
 constexpr OverrideState() noexcept = default;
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
 [[= mmltk::controller::contracts::reflection::PersistenceMetadata{}]] std::uint16_t persisted = 0U;
 OverrideState overrides;
};
struct RecipeScopes final {
 mmltk::backend::models::rfdetr::TrainRecipeSettings global;
 mmltk::backend::models::rfdetr::TrainRecipeSettings model;
};
MMLTK_REFLECT_FIELDS(RecipeScopes)
MMLTK_REFLECT_FIELDS(OverrideState)
MMLTK_REFLECT_FIELDS(Row)
MMLTK_REFLECT_FIELDS(OrphanSettings)
MMLTK_REFLECT_FIELDS(MultipleClaimSettings)
MMLTK_REFLECT_FIELDS(InvalidDestinationSettings)
template <class Settings, auto Selector, auto Destination>
struct RelationFixture
    : mmltk::frameworks::reflection::StaticMemberRelation<Row, Settings, 1U, mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&Row::value>, Destination>> {
 using override_state_type = OverrideState;
 inline static constexpr auto source_selector = mmltk::frameworks::reflection::member_path<&Row::value>;
 inline static constexpr auto destination_selector = Selector;
 inline static constexpr auto destination_override_state = mmltk::frameworks::reflection::member_path<&Settings::overrides>;
 inline static constexpr std::uint16_t valid_bits = 1U;
 [[nodiscard]] static consteval bool audit() { return RelationFixture::valid(); }
};
}  // namespace mmltk::controller::browser::relation_audit_test
namespace mmltk::frameworks::reflection {
template <>
struct catalog_provider_relation<mmltk::controller::browser::relation_audit_test::FirstProvider>
    : mmltk::controller::browser::relation_audit_test::RelationFixture<mmltk::controller::browser::relation_audit_test::MultipleClaimSettings,
       member_path<&mmltk::controller::browser::relation_audit_test::MultipleClaimSettings::first>, member_path<&mmltk::controller::browser::relation_audit_test::MultipleClaimSettings::value>> {};
template <>
struct catalog_provider_relation<mmltk::controller::browser::relation_audit_test::SecondProvider>
    : mmltk::controller::browser::relation_audit_test::RelationFixture<mmltk::controller::browser::relation_audit_test::MultipleClaimSettings,
       member_path<&mmltk::controller::browser::relation_audit_test::MultipleClaimSettings::second>, member_path<&mmltk::controller::browser::relation_audit_test::MultipleClaimSettings::value>> {};
// CLEANUP-IGNORE: Each specialization installs a distinct provider selector and malformed relation topology.
template <>
struct catalog_provider_relation<mmltk::controller::browser::relation_audit_test::InvalidDestinationProvider>
    : mmltk::controller::browser::relation_audit_test::RelationFixture<mmltk::controller::browser::relation_audit_test::InvalidDestinationSettings,
       member_path<&mmltk::controller::browser::relation_audit_test::InvalidDestinationSettings::selector>,
       member_path<&mmltk::controller::browser::relation_audit_test::InvalidDestinationSettings::persisted>> {};
}  // namespace mmltk::frameworks::reflection
namespace mmltk::controller::browser {
namespace {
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
static_assert(!application_schema_detail::settings_relations_are_valid<relation_audit_test::OrphanSettings>());
static_assert(!application_schema_detail::settings_relations_are_valid<relation_audit_test::MultipleClaimSettings>());
static_assert(!application_schema_detail::settings_relations_are_valid<relation_audit_test::InvalidDestinationSettings>());
static_assert(application_schema_detail::settings_relations_are_valid<contracts::GuiSettingsState>());
struct Increment final {
 MMLTK_MINIMUM_VALUE(std::int32_t{1}) std::int32_t amount = 1;
};
struct CounterSnapshot final {
 std::int32_t value = 0;
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Transient}]] CounterChanged final {
 std::int32_t value = 0;
};
MMLTK_REFLECT_FIELDS(Increment)
MMLTK_REFLECT_FIELDS(CounterSnapshot)
MMLTK_REFLECT_FIELDS(CounterChanged)
[[nodiscard]] Interaction counter_interaction(const std::uint64_t endpoint_id, const std::int32_t amount) {
 wire::ByteBuffer bytes(64U);
 mmltk::frameworks::serialization::FixedCborEncoder writer(bytes);
 REQUIRE(mmltk::frameworks::serialization::encode_compact(writer, Increment{.amount = amount}));
 bytes.resize(writer.size());
 return {.endpoint_id = endpoint_id, .value = std::move(bytes)};
}
enum class DiscoveryMode : std::uint8_t {
 Ready,
 Complete,
};
MMLTK_REFLECT_ENUM(DiscoveryMode)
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
 [[= contracts::reflection::direct::IntentEndpoint{}]] std::int32_t Invalid(Increment, Increment) { return 0; }
};
class AnnotationEligibilityExamples final {
public:
 [[= contracts::reflection::direct::IntentEndpoint{}]] std::int32_t ValidEndpoint(Increment) { return 0; }
 [[= contracts::reflection::direct::IntentEndpoint{}]] static std::int32_t StaticEndpoint(Increment) { return 0; }
 [[= contracts::reflection::Snapshot{256U}]] CounterSnapshot ValidSnapshot() const { return {}; }
 [[= contracts::reflection::Snapshot{256U}]] CounterSnapshot RefQualifiedSnapshot() const& { return {}; }
 [[= contracts::reflection::Snapshot{256U}]] static CounterSnapshot StaticSnapshot() { return {}; }
};
class CounterSystem final {
public:
 using event_type = std::variant<CounterChanged>;
 [[= contracts::reflection::direct::IntentEndpoint{}]] std::int32_t IncrementBy(Increment request) {
  value_ += request.amount;
  return value_;
 }
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void Replace(Increment request) {
  if (request.amount == 13) throw contracts::FailedError("counter replacement failed");
  value_ = request.amount;
 }
 [[= contracts::reflection::Snapshot{256U}]] [[nodiscard]] CounterSnapshot snapshot() const noexcept { return {.value = value_}; }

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
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] TestSettingsChanged final {
 TestSettingsSnapshot snapshot{};
};
MMLTK_REFLECT_FIELDS(TestSettings)
MMLTK_REFLECT_FIELDS(TestSettingsSnapshot)
MMLTK_REFLECT_FIELDS(OtherSettingsSnapshot)
MMLTK_REFLECT_FIELDS(TestSettingsChanged)
[[nodiscard]] TestSettings default_test_settings() { return {}; }
[[nodiscard]] std::uint32_t wrong_test_settings_factory() { return 0U; }
class TestSettingsSystem final {
public:
 using event_type = std::variant<TestSettingsChanged>;
 using settings_surface = SettingsSurface<&TestSettingsSnapshot::settings, &default_test_settings>;
 [[= contracts::reflection::Snapshot{256U}]] [[nodiscard]] TestSettingsSnapshot snapshot() const noexcept { return {}; }
};
class WrongOwnerSettingsSystem final {
public:
 using event_type = std::variant<TestSettingsChanged>;
 using settings_surface = SettingsSurface<&OtherSettingsSnapshot::settings, &default_test_settings>;
 [[= contracts::reflection::Snapshot{256U}]] [[nodiscard]] TestSettingsSnapshot snapshot() const noexcept { return {}; }
};
class WrongFactorySettingsSystem final {
public:
 using event_type = std::variant<TestSettingsChanged>;
 using settings_surface = SettingsSurface<&TestSettingsSnapshot::settings, &wrong_test_settings_factory>;
 [[= contracts::reflection::Snapshot{256U}]] [[nodiscard]] TestSettingsSnapshot snapshot() const noexcept { return {}; }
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
};
struct SyntheticSnapshot final {
 std::uint32_t value = 0U;
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Transient}]] SyntheticChanged final {
 std::uint32_t value = 0U;
};
MMLTK_REFLECT_FIELDS(SyntheticRequest)
MMLTK_REFLECT_FIELDS(SyntheticSnapshot)
MMLTK_REFLECT_FIELDS(SyntheticChanged)
class AdditionalSyntheticSystem final {
public:
 using event_type = std::variant<SyntheticChanged>;
 [[= contracts::reflection::direct::IntentEndpoint{}]] std::uint32_t Apply(SyntheticRequest request) { return request.value; }
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void Observe(SyntheticRequest) {}
 [[= contracts::reflection::Snapshot{256U}]] [[nodiscard]] SyntheticSnapshot snapshot() const noexcept { return {}; }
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
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const { return {}; }
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const { return {}; }
 [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const { return {}; }
 void RequestWorkspace(VisualWorkspaceRequest) {}
};
template <PresentationSourceKind Kind, auto Revision = mmltk::frameworks::reflection::member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>,
 class Image = VisualImageMetadata>
class SyntheticVisualSystem final : public SyntheticVisualReads {
public:
 using event_type = std::variant<SyntheticChanged>;
 using visual_source = VisualSourceProjection<SyntheticVisualSnapshot, Kind, mmltk::frameworks::reflection::member_path<&SyntheticVisualSnapshot::product>, Revision, Image>;
 [[= contracts::reflection::direct::IntentEndpoint{}]] std::uint32_t Apply(SyntheticRequest request) { return request.value; }
 [[= contracts::reflection::Snapshot{64U * 1024U}]] [[nodiscard]] SyntheticVisualSnapshot snapshot() const { return CopySnapshot(); }
 SyntheticVisualSnapshot state{.operation = {.revision = 91U}, .product = visual_frame({Kind, 1U}, {12U, 8U}, 7U)};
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
 using visual_source = VisualSourceProjection<SyntheticDerivedSnapshot, PresentationSourceKind::Upscale, mmltk::frameworks::reflection::member_path<&SyntheticDerivedSnapshot::frame>,
  mmltk::frameworks::reflection::member_path<&SyntheticDerivedSnapshot::revision>, SyntheticDerivedSnapshot>;
 [[= contracts::reflection::Snapshot{64U * 1024U}]] SyntheticDerivedSnapshot snapshot() const { return CopySnapshot(); }
 bool VisitImageMetadata(const VisualSourceObservation& observation, std::function_ref<bool(const SyntheticDerivedSnapshot&, const std::shared_ptr<const wire::Value>&)> visit) const {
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
 SyntheticVisualSystem<PresentationSourceKind::Predict, mmltk::frameworks::reflection::member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::alternate>>* producer = nullptr;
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
 SyntheticVisualSystem<PresentationSourceKind::Predict, mmltk::frameworks::reflection::member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>, Image>* producer =
  nullptr;
};
class RoutingTextWriter final {
public:
 explicit RoutingTextWriter(std::ostringstream& output) : output_(output) {}
 [[nodiscard]] std::ostream& output() const noexcept { return output_; }
 void reserve(const std::string_view scope, const std::string_view symbol, std::string_view) {
  if (!symbols_.emplace(std::string(scope), std::string(symbol)).second) throw std::logic_error("projected symbol collision");
 }
 [[nodiscard]] std::string identifier(const std::string_view source, const bool upper) const {
  std::string result(source);
  if (!result.empty()) {
   result.front() = upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(result.front()))) : static_cast<char>(std::tolower(static_cast<unsigned char>(result.front())));
  }
  return result;
 }
 template <class Type>
 [[nodiscard]] std::string rust_type() const {
  if constexpr (std::same_as<Type, void>) return "()";
  return identifier(mmltk::frameworks::serialization::reflected_schema_type_name<Type>(), true);
 }
 template <class Type>
 [[nodiscard]] std::string native_source() const {
  return std::string(std::meta::display_string_of(^^Type));
 }

private:
 std::ostringstream& output_;
 std::set<std::pair<std::string, std::string>> symbols_;
};
static_assert(!application_settings_surface_is_valid<TestSystems>());
static_assert(!application_settings_surface_is_valid<TwoSettingsSystems>());
static_assert(!application_settings_surface_is_valid<WrongOwnerSystems>());
static_assert(!application_settings_surface_is_valid<WrongFactorySystems>());
static_assert(application_settings_surface_is_valid<TestSettingsSystems>());
struct ChangedSystems final {
 CounterSystem* renamed_counter = nullptr;
};
inline constexpr mmltk::frameworks::reflection::FixedText kValidFixedText{
 .capacity = 4U,
 .characters = mmltk::frameworks::reflection::FixedTextCharacterPolicy::PrintableAscii,
};
struct[[= kValidFixedText]] ValidFixedText final {
 std::array<char, kValidFixedText.capacity> bytes{};
 std::uint8_t size = 0U;
};
MMLTK_REFLECT_FIELDS(ValidFixedText)
inline constexpr mmltk::frameworks::reflection::FixedText kMismatchedFixedText{
 .capacity = 5U,
 .characters = mmltk::frameworks::reflection::FixedTextCharacterPolicy::PrintableAscii,
};
struct[[= kMismatchedFixedText]] MismatchedFixedText final {
 std::array<char, 4U> bytes{};
 std::uint8_t size = 0U;
};
MMLTK_REFLECT_FIELDS(MismatchedFixedText)
inline constexpr mmltk::frameworks::reflection::FixedText kUnsupportedFixedText{
 .capacity = 4U,
 .characters = static_cast<mmltk::frameworks::reflection::FixedTextCharacterPolicy>(255U),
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
inline constexpr mmltk::frameworks::reflection::FixedText kWideFixedText{
 .capacity = 300U,
 .characters = mmltk::frameworks::reflection::FixedTextCharacterPolicy::PrintableAscii,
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
struct ChangedInheritedRequestBase {
 MMLTK_MINIMUM(std::int32_t, 2) MMLTK_MAXIMUM(std::int32_t, 9) std::int32_t inherited_limit = 4;
};
struct ChangedInheritedRequest final : ChangedInheritedRequestBase {
 bool derived_enabled = true;
};
MMLTK_REFLECT_FIELDS(DirectInheritanceRequest)
MMLTK_REFLECT_FIELDS(InheritedRequestBase)
MMLTK_REFLECT_FIELDS(InheritedRequest)
MMLTK_REFLECT_FIELDS(ChangedInheritedRequestBase)
MMLTK_REFLECT_FIELDS(ChangedInheritedRequest)
template <class Request>
class InheritanceFixtureSystem final {
public:
 using event_type = std::variant<CounterChanged>;
 [[= contracts::reflection::direct::IntentEndpoint{}]] std::int32_t Apply(Request request) { return request.inherited_limit; }
 [[= contracts::reflection::Snapshot{256U}]] [[nodiscard]] CounterSnapshot snapshot() const noexcept { return {}; }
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
struct DirectInheritanceSettings final {
 MMLTK_MINIMUM(std::uint32_t, 2U) MMLTK_MAXIMUM(std::uint32_t, 12U) std::uint32_t inherited_limit = 6U;
 [[= contracts::reflection::PersistenceMetadata{}]] std::uint64_t persisted_revision = 17U;
 bool derived_enabled = true;
};
struct InheritedSettingsBase {
 MMLTK_MINIMUM(std::uint32_t, 2U) MMLTK_MAXIMUM(std::uint32_t, 12U) std::uint32_t inherited_limit = 6U;
 [[= contracts::reflection::PersistenceMetadata{}]] std::uint64_t persisted_revision = 17U;
};
struct InheritedSettings final : InheritedSettingsBase {
 bool derived_enabled = true;
};
MMLTK_REFLECT_FIELDS(DirectInheritanceSettings)
MMLTK_REFLECT_FIELDS(InheritedSettingsBase)
MMLTK_REFLECT_FIELDS(InheritedSettings)
TEST_CASE("derived image envelopes select the exact reflected source system") {
 SyntheticVisualSystem<PresentationSourceKind::Explore> explore;
 SyntheticVisualSystem<PresentationSourceKind::Validation> validation;
 SyntheticDerivedSystem derived;
 TestSettingsSystem settings;
 const auto readers = materialize_visual_source_readers(DerivedVisualComposition{&explore, &validation, &derived, &settings});
 const auto found = std::ranges::find_if(readers, [](const auto& reader) { return reader.source.kind == PresentationSourceKind::Upscale; });
 REQUIRE(found != readers.end());
 wire::ByteBuffer bytes;
 for (const auto kind : {PresentationSourceKind::Explore, PresentationSourceKind::Validation}) {
  derived.state.input = kind == PresentationSourceKind::Explore ? explore.state.product : validation.state.product;
  const auto snapshot_calls = derived.snapshot_calls;
  const auto observations = derived.observations;
  for (int read = 0; read < 3; ++read) {
   const auto observed = found->observe();
   CHECK(observed == SyntheticDerivedSystem::visual_source::Observe(derived.state));
   CHECK(observed.input == derived.state.input);
  }
  CHECK(derived.observations == observations + 3U);
  CHECK(derived.snapshot_calls == snapshot_calls);
  auto source = mmltk::frameworks::serialization::reflected_transport_value(VisualImageMetadata{derived.state.input});
  REQUIRE(source);
  derived.source = std::make_shared<const wire::Value>(*source);
  const auto observation = found->observe();
  REQUIRE(found->image_metadata(observation, bytes));
  auto decoded = wire::decode({.first = bytes}, {.max_bytes = 4096U, .max_items = 1024U, .max_depth = wire::kMaximumNestingDepth});
  REQUIRE(decoded);
  std::uint64_t source_id = 0U, product_id = 0U;
  ApplicationSchema<DerivedVisualComposition>::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
   if (Projection::kind == kind) source_id = Cell::stable_id;
   if (Projection::kind == PresentationSourceKind::Upscale) product_id = Cell::stable_id;
  });
  const auto product = mmltk::frameworks::serialization::reflected_transport_value(derived.snapshot());
  REQUIRE(product);
  const auto expected = mmltk::frameworks::serialization::reflected_transport_value(WorkspaceImageMetadata{
   .schema_fingerprint = application_schema_fingerprint<DerivedVisualComposition>().words,
   .frame = derived.state.frame,
   .product = {.system_id = product_id, .value = *product},
   .source = SystemSnapshot{.system_id = source_id, .value = *source}
  });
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
 const auto read = [&] { return found->image_metadata(found->observe(), bytes); };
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
 const auto write_with_short_budget = [&] { application_materializer_detail::write_image_metadata(envelope, derived.state, nullptr, bytes, {.max_bytes = 1U, .max_items = 1U}); };
 CHECK_THROWS_WITH(write_with_short_budget(), "workspace image envelope cannot be projected");
 CHECK(bytes.empty());
 envelope.product.system_id = 1U;
 CHECK_THROWS_WITH(write_with_short_budget(), "workspace image metadata exceeds the graphics envelope");
 CHECK(bytes.empty());
}
TEST_CASE("canonical application schema owns endpoint dispatch and stable identities", "[controller][browser][reflection]") {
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
   ApplicationSchema<TestSystems>::template VisitRequestFields<Endpoint>([&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) { amount_id = field.stable_id; });
  }
 });
 REQUIRE(amount_id != 0U);
 const auto reply = dispatch_intent(systems, Intent{.correlation = 7U, .endpoint_id = intent_id, .fields = {{.field_id = amount_id, .value = wire::Value(std::int64_t{4})}}});
 REQUIRE(reply.result.has_value());
 CHECK(counter.snapshot().value == 4);
 const auto accepted = dispatch_interaction(systems, counter_interaction(interaction_id, 9));
 CHECK(accepted.disposition == InteractionDispatchDisposition::Accepted);
 CHECK_FALSE(accepted.error.has_value());
 CHECK(counter.snapshot().value == 9);
 const auto unknown = dispatch_interaction(systems, Interaction{.endpoint_id = std::numeric_limits<std::uint64_t>::max(), .value = {}});
 CHECK(unknown.disposition == InteractionDispatchDisposition::ProtocolInvalid);
 CHECK_FALSE(unknown.error.has_value());
 const auto malformed = dispatch_interaction(systems, Interaction{.endpoint_id = interaction_id, .value = {std::byte{0xf6}}});
 CHECK(malformed.disposition == InteractionDispatchDisposition::ProtocolInvalid);
 CHECK_FALSE(malformed.error.has_value());
 TestSystems unavailable_systems{};
 const auto unavailable = dispatch_interaction(unavailable_systems, counter_interaction(interaction_id, 7));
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
TEST_CASE("visual producer projections derive nested observations and composition routing", "[controller][browser][reflection]") {
 STATIC_REQUIRE(ApplicationSchema<ApplicationSystems>::VisualSourceCount() == 6U);
 STATIC_REQUIRE(ApplicationSchema<SyntheticVisualComposition>::VisualSourceCount() == 1U);
 STATIC_REQUIRE(ApplicationSchema<ExtendedVisualComposition>::VisualSourceCount() == 2U);
 STATIC_REQUIRE_FALSE(ApplicationSchema<DuplicateVisualComposition>::VisualSourcesAreUnique());
 using namespace mmltk::frameworks::reflection;
 using WrongOwner = VisualSourceProjection<SyntheticVisualSnapshot, PresentationSourceKind::Predict, member_path<&ExploreSnapshot::frame>,
  member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
 using WrongType = VisualSourceProjection<SyntheticVisualSnapshot, PresentationSourceKind::Predict, member_path<&SyntheticVisualSnapshot::operation>, member_path<&SyntheticVisualSnapshot::product>>;
 using EmptyKind = VisualSourceProjection<SyntheticVisualSnapshot, PresentationSourceKind::None, member_path<&SyntheticVisualSnapshot::product>,
  member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
 using UnknownKind = VisualSourceProjection<SyntheticVisualSnapshot, static_cast<PresentationSourceKind>(255U), member_path<&SyntheticVisualSnapshot::product>,
  member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
 constexpr auto callable_frame = [](SyntheticVisualSnapshot& value) -> VisualFrame& { return value.product; };
 constexpr auto callable_operation = [](SyntheticVisualSnapshot& value) -> SyntheticVisualOperation& { return value.operation; };
 using CallableFrame =
  VisualSourceProjection<SyntheticVisualSnapshot, PresentationSourceKind::Predict, callable_frame, member_path<&SyntheticVisualSnapshot::operation, &SyntheticVisualOperation::revision>>;
 using CallableSegment = VisualSourceProjection<SyntheticVisualSnapshot, PresentationSourceKind::Predict, member_path<&SyntheticVisualSnapshot::product>,
  member_path<callable_operation, &SyntheticVisualOperation::revision>>;
 using UnreflectedSegment = VisualSourceProjection<UnreflectedNestedVisualSnapshot, PresentationSourceKind::Predict, member_path<&UnreflectedNestedVisualSnapshot::product>,
  member_path<&UnreflectedNestedVisualSnapshot::operation, &UnreflectedVisualOperation::revision>>;
 STATIC_REQUIRE_FALSE(WrongOwner::valid());
 STATIC_REQUIRE_FALSE(WrongType::valid());
 STATIC_REQUIRE_FALSE(EmptyKind::valid());
 STATIC_REQUIRE_FALSE(UnknownKind::valid());
 STATIC_REQUIRE_FALSE(CallableFrame::valid());
 STATIC_REQUIRE_FALSE(CallableSegment::valid());
 STATIC_REQUIRE_FALSE(UnreflectedSegment::valid());
 STATIC_REQUIRE_FALSE(application_event_is_member<TestSystems, &TestSystems::counter, SyntheticChanged>());
 SyntheticVisualSystem<PresentationSourceKind::Predict> producer;
 SyntheticVisualSystem<PresentationSourceKind::Explore> additional;
 producer.state.detail.assign(4096U, 'p');
 additional.state.detail.assign(4096U, 'e');
 TestSettingsSystem settings;
 auto readers = materialize_visual_source_readers(ExtendedVisualComposition{.producer = &producer, .additional = &additional, .settings = &settings});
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
  auto& snapshot = frame.source.kind == PresentationSourceKind::Predict ? producer.state : additional.state;
  const auto& calls = frame.source.kind == PresentationSourceKind::Predict ? producer.snapshot_calls : additional.snapshot_calls;
  const auto before = calls;
  wire::ByteBuffer bytes;
  REQUIRE(reader.image_metadata(observation, bytes));
  CHECK(calls == before + 1U);
  CHECK(bytes.size() < 1024U);
  const auto image = wire::decode({.first = bytes}, {.max_bytes = 1024U, .max_items = 1024U, .max_depth = wire::kMaximumNestingDepth});
  REQUIRE(image.has_value());
  std::uint64_t system_id = 0U;
  ApplicationSchema<ExtendedVisualComposition>::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
   if (Projection::kind == frame.source.kind) system_id = Cell::stable_id;
  });
  REQUIRE(system_id != 0U);
  auto product = mmltk::frameworks::serialization::reflected_transport_value(VisualImageMetadata{.frame = frame});
  REQUIRE(product.has_value());
  const auto expected = mmltk::frameworks::serialization::reflected_transport_value(WorkspaceImageMetadata{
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
 std::ostringstream output;
 RoutingTextWriter writer(output);
 emit_application_visual_projection<ExtendedVisualComposition>(writer);
 CHECK(output.str().find("registered_presentation_source") != std::string::npos);
 CHECK(output.str().find("snapshot.product") == std::string::npos);
 std::ostringstream collision_output;
 RoutingTextWriter collision(collision_output);
 collision.reserve("module", "registered_presentation_source", "conflicting declaration");
 CHECK_THROWS_AS(emit_application_visual_projection<ExtendedVisualComposition>(collision), std::logic_error);
 CHECK(application_schema_fingerprint<VisualFingerprintComposition>() == application_schema_fingerprint<AlternateVisualFingerprintComposition>());
 application_schema_detail::FingerprintSink double_structure;
 application_schema_detail::FingerprintSink triple_structure;
 application_schema_detail::append_type<DoubleScaleImage>(double_structure);
 application_schema_detail::append_type<TripleScaleImage>(triple_structure);
 CHECK(double_structure.words() == triple_structure.words());
 CHECK(application_schema_fingerprint<ScaledVisualComposition<DoubleScaleImage>>() != application_schema_fingerprint<ScaledVisualComposition<TripleScaleImage>>());
 std::ostringstream scaled_output;
 RoutingTextWriter scaled_writer(scaled_output);
 emit_application_visual_projection<ScaledVisualComposition<TripleScaleImage>>(scaled_writer);
 CHECK(scaled_output.str().find("pub const OUTPUT_SCALE: u32 = 3;") != std::string::npos);
 CHECK(scaled_output.str().find("pub fn checked_scale(&self, scale: u32) -> Option<Self>") != std::string::npos);
 for (const auto field : {"width", "height", "x", "y"}) CHECK(scaled_output.str().find(std::string("self.") + field + ".checked_mul(scale)?") != std::string::npos);
}
TEST_CASE("materialized event publisher preserves transient and essential failure policy", "[controller][browser][reflection]") {
 std::size_t lost = 0U;
 std::function<void(SystemEvent)> failing = [](SystemEvent) { throw std::runtime_error("publication failed"); };
 ApplicationEventPublisher<&RoutingSystems::additional, RoutingSystems> transient(failing, [&] { ++lost; });
 transient(AdditionalSyntheticSystem::event_type{SyntheticChanged{}});
 CHECK(lost == 0U);
 ApplicationEventPublisher<&ApplicationSystems::explore> essential(failing, [&] { ++lost; });
 essential(ExploreSystem::event_type{ExploreChanged{}});
 CHECK(lost == 1U);
 std::size_t delivered = 0U;
 std::function<void(SystemEvent)> receiving = [&](SystemEvent) { ++delivered; };
 ApplicationEventPublisher<&ApplicationSystems::explore> encoding(receiving, [&] { ++lost; });
 ExploreFailed oversized;
 oversized.detail.assign(kVisualFailureByteCapacity + 1U, 'x');
 encoding(ExploreSystem::event_type{oversized});
 CHECK(delivered == 0U);
 CHECK(lost == 2U);
 SystemEvent published;
 std::function<void(SystemEvent)> presentation_sink = [&](SystemEvent event) { published = std::move(event); };
 ApplicationEventPublisher<&ApplicationSystems::presentation> presentation(presentation_sink, [&] { ++lost; });
 const PresentationFailed failure{.snapshot = {.revision = 73U}, .detail = "presentation failed"};
 const auto expected = mmltk::frameworks::serialization::reflected_transport_value(failure);
 REQUIRE(expected.has_value());
 presentation(PresentationSystem::event_type{failure});
 CHECK(published.delivery == contracts::reflection::EventDelivery::Critical);
 CHECK(published.state_revision == 0U);
 CHECK(published.value == *expected);
 CHECK(published.event_id == ApplicationEventIdentity<ApplicationSystems, &ApplicationSystems::presentation, PresentationFailed>::event_id);
 CHECK(lost == 2U);
 std::optional<PresentationSourceIdentity> notified;
 std::function<void(SystemEvent)> absent;
 ApplicationEventPublisher<&ApplicationSystems::annotation> annotation(absent, {}, [&](const PresentationSourceIdentity source) { notified = source; });
 annotation(AnnotationSystem::event_type{VisualSourceChanged{}});
 CHECK((notified == std::optional{PresentationSourceIdentity{PresentationSourceKind::Annotation, 1U}}));
 notified.reset();
 ApplicationEventPublisher<&ApplicationSystems::explore> explore(presentation_sink, {}, [&](const PresentationSourceIdentity source) { notified = source; });
 ExploreExportChanged export_progress;
 export_progress.snapshot.revision = 4U;
 explore(ExploreSystem::event_type{export_progress});
 CHECK_FALSE(notified);
 CHECK(published.delivery == contracts::reflection::EventDelivery::LatestState);
 CHECK(published.state_revision == 4U);
 explore(ExploreSystem::event_type{ExploreChanged{}});
 CHECK((notified == std::optional{PresentationSourceIdentity{PresentationSourceKind::Explore, 1U}}));
 notified.reset();
 ApplicationEventPublisher<&ApplicationSystems::live> live(absent, {}, [&](const PresentationSourceIdentity source) { notified = source; });
 live(LiveSystem::event_type{LiveOutputObservation{}});
 CHECK((notified == std::optional{PresentationSourceIdentity{PresentationSourceKind::Live, 1U}}));
 notified.reset();
 live(LiveSystem::event_type{LiveCollectionChanged{}});
 CHECK_FALSE(notified);
 live(LiveSystem::event_type{LiveVideoDevicesChanged{}});
 CHECK_FALSE(notified);
}
TEST_CASE("clean identity preserves semantic updates and distinguishes geometry and legacy products", "[controller][browser][reflection]") {
 const std::array kinds{
  PresentationSourceKind::None, PresentationSourceKind::Explore, PresentationSourceKind::Annotation, PresentationSourceKind::Predict, PresentationSourceKind::Live, PresentationSourceKind::Upscale
 };
 for (std::size_t session = 0U; session < kinds.size(); ++session) CHECK(presentation_source_session(kinds[session]) == session);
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
 STATIC_REQUIRE_FALSE(application_schema_detail::valid_fixed_text_shape<WrongByteStorageFixedText>());
}
TEST_CASE("closed application categories discover nested reflected declarations transitively") {
 STATIC_REQUIRE(application_schema_detail::runtime_boundary_projectable<DiscoveryEnvelope>());
 STATIC_REQUIRE(application_schema_detail::runtime_boundary_projectable<std::variant<DiscoveryEnvelope, std::array<std::byte, 4U>>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::runtime_boundary_projectable<UnreflectedReachable>());
 STATIC_REQUIRE_FALSE(application_schema_detail::runtime_boundary_projectable<long double>());
 STATIC_REQUIRE_FALSE(application_schema_detail::runtime_boundary_projectable<std::string_view>());
 STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<mmltk::backend::models::rfdetr::PresetCatalogEntry>());
 STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<std::array<std::uint16_t, 2U>>());
 STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<std::optional<std::array<std::string_view, 2U>>>());
 STATIC_REQUIRE(application_schema_detail::catalog_boundary_projectable<std::string_view>());
 STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<std::optional<long double>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<std::vector<std::uint16_t>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<std::inplace_vector<std::uint16_t, 2U>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<std::array<std::uint16_t, 0U>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<std::array<std::uint8_t, 2U>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<std::array<char, 2U>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::catalog_boundary_projectable<std::array<std::byte, 2U>>());
 STATIC_REQUIRE_FALSE(application_schema_detail::SupportedEndpointMethod<^^InvalidAritySystem::Invalid>);
 STATIC_REQUIRE(application_schema_detail::endpoint_member_eligible<^^AnnotationEligibilityExamples::ValidEndpoint>());
 STATIC_REQUIRE_FALSE(application_schema_detail::endpoint_member_eligible<^^AnnotationEligibilityExamples::StaticEndpoint>());
 STATIC_REQUIRE(application_schema_detail::endpoint_annotation_count<^^AnnotationEligibilityExamples::StaticEndpoint>() == 1U);
 STATIC_REQUIRE(application_schema_detail::snapshot_member_eligible<^^AnnotationEligibilityExamples::ValidSnapshot>());
 STATIC_REQUIRE(application_schema_detail::SupportedSnapshotMethod<^^AnnotationEligibilityExamples::ValidSnapshot>);
 STATIC_REQUIRE_FALSE(application_schema_detail::SupportedSnapshotMethod<^^AnnotationEligibilityExamples::RefQualifiedSnapshot>);
 STATIC_REQUIRE_FALSE(application_schema_detail::snapshot_member_eligible<^^AnnotationEligibilityExamples::StaticSnapshot>());
 STATIC_REQUIRE(application_schema_detail::annotation_count<^^AnnotationEligibilityExamples::StaticSnapshot, contracts::reflection::Snapshot>() == 1U);
 STATIC_REQUIRE(application_schema_detail::annotation_count<^^CounterChanged, contracts::reflection::Event>() == 1U);
}
TEST_CASE("annotation fingerprints preserve encoded identifiers typed values and order", "[controller][browser][reflection]") {
 namespace policy = mmltk::frameworks::reflection;
 using Annotations = policy::MaterializedAnnotations<policy::Minimum<std::int32_t>{-2}, policy::Maximum<std::uint16_t>{7U}, policy::Finite{}, policy::MinBytes{1U}, policy::MaxBytes{8U},
  policy::MaxItems{3U}, policy::Presentation<policy::PresentationKind::Norm>{}, policy::RuntimeDestination{}, contracts::PredictionSourcePath{contracts::SourceKind::VideoFile}>;
 STATIC_REQUIRE(Annotations::annotation_count == 9U);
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
 CHECK(actual.words() == expected.words());
}
TEST_CASE("protocol-17 fingerprint is deterministic and covers stable composition identity", "[controller][browser][reflection]") {
 namespace cbor = mmltk::frameworks::serialization;
 STATIC_REQUIRE(cbor::compact_shape<WorkspaceMouse> == cbor::CompactShape::Object);
 STATIC_REQUIRE(cbor::compact_shape<ExploreViewportUpdate> == cbor::CompactShape::Object);
 STATIC_REQUIRE(cbor::compact_shape<std::array<std::uint16_t, 2U>> == cbor::CompactShape::Sequence);
 STATIC_REQUIRE(cbor::compact_shape<std::vector<AnnotationPointer>> == cbor::CompactShape::Unsupported);
 STATIC_REQUIRE(cbor::compact_shape<std::string> == cbor::CompactShape::Unsupported);
 STATIC_REQUIRE(cbor::compact_shape<wire::Value> == cbor::CompactShape::Unsupported);
 STATIC_REQUIRE(cbor::compact_shape<std::variant<AnnotationPointer>> == cbor::CompactShape::Variant);
 STATIC_REQUIRE(cbor::compact_shape<long double> == cbor::CompactShape::Unsupported);
 STATIC_REQUIRE(cbor::compact_maximum_cbor_bytes<WorkspaceMouse>() <= kMaxIntentValueBytes);
 const auto structural = []<class T>() {
  application_schema_detail::FingerprintSink sink;
  application_schema_detail::append_type<T>(sink);
  return sink.words();
 };
 CHECK(structural.template operator()<std::string>() == structural.template operator()<std::filesystem::path>());
 CHECK(structural.template operator()<std::array<std::uint16_t, 2U>>() != structural.template operator()<std::array<std::uint16_t, 3U>>());
 CHECK(structural.template operator()<std::array<std::uint16_t, 2U>>() != structural.template operator()<std::array<std::uint32_t, 2U>>());
 CHECK(structural.template operator()<std::inplace_vector<std::uint16_t, 0U>>() != structural.template operator()<std::vector<std::uint16_t>>());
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
 CHECK((repeated.template operator()<std::optional<std::uint16_t>, std::optional<std::uint32_t>>() != repeated.template operator()<std::optional<std::uint32_t>, std::optional<std::uint16_t>>()));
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
  application_schema_detail::visit_fields<IntentField>(field);
  if (reverse) std::ranges::reverse(fields);
  Sink sink;
  sink.append("type");
  sink.append("object");
  sink.append_number(fields.size());
  for (const auto& append : fields) append(sink);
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
 application_schema_detail::append_type<mmltk::controller::contracts::reflection::EventDelivery>(actual_enum);
 for (const bool reassign : {false, true}) {
  application_schema_detail::FingerprintSink expected_enum;
  expected_enum.append("type");
  expected_enum.append("enum");  // CLEANUP-IGNORE: This altered-enum oracle independently verifies the production fingerprint.
  using Underlying = std::underlying_type_t<mmltk::controller::contracts::reflection::EventDelivery>;
  expected_enum.append_number(sizeof(Underlying));
  expected_enum.append_number(std::is_signed_v<Underlying>);
  expected_enum.append_number(mmltk::frameworks::reflection::enum_entries<mmltk::controller::contracts::reflection::EventDelivery>().size());
  for (const auto entry : mmltk::frameworks::reflection::enum_entries<mmltk::controller::contracts::reflection::EventDelivery>()) {
   expected_enum.append(entry.name);
   expected_enum.append_number(static_cast<Underlying>(static_cast<Underlying>(entry.value) + (reassign ? 1U : 0U)));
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
   [&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& fact) { leaves.emplace_back(fact.path, fact.stable_id); });
  std::vector<std::pair<std::string, std::uint32_t>> defaults;
  ApplicationSchema<Composition>::VisitApplicationSettingsDefaults([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsDefaultFact& fact, const Member& value) {
   if constexpr (std::same_as<Member, std::uint32_t>) defaults.emplace_back(fact.path, value);
  });
  return std::pair{leaves, defaults};
 };
 CHECK(settings_facts.template operator()<TestSettingsSystems>() == settings_facts.template operator()<ChangedTestSettingsSystems>());
}
TEST_CASE("application fingerprint includes canonical integration command identity and complete policy", "[controller][browser][reflection]") {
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
TEST_CASE("static outer routing derives intent and interaction ownership from an endpoint-only composition", "[controller][browser][reflection][routing]") {
 std::ostringstream output;
 RoutingTextWriter writer(output);
 emit_application_outer_routing<RoutingSystems>(writer);
 const auto text = output.str();
 const auto checked_slice = [&](std::size_t begin, std::size_t end) {
  REQUIRE(begin != std::string::npos);
  REQUIRE(end != std::string::npos);
  return std::string_view(text).substr(begin, end - begin);
 };
 const auto check_intent_names = [](std::string_view part) {
  CHECK(part.find("CounterIncrementBy") != std::string_view::npos);
  CHECK(part.find("AdditionalApply") != std::string_view::npos);
  CHECK(part.find("CounterReplace") == std::string_view::npos);
  CHECK(part.find("AdditionalObserve") == std::string_view::npos);
 };
 const auto endpoint_begin = text.find("pub enum ApplicationEndpoint");
 const auto intent_begin = text.find("pub enum ApplicationIntentEndpoint");
 REQUIRE(endpoint_begin != std::string::npos);
 const auto intent_end = text.find("pub const fn application_endpoint_stable_id", intent_begin);
 const auto intents = checked_slice(intent_begin, intent_end);
 const auto endpoints = std::string_view(text).substr(endpoint_begin, intent_begin - endpoint_begin);
 CHECK(endpoints.find("CounterReplace") != std::string_view::npos);
 CHECK(endpoints.find("AdditionalObserve") != std::string_view::npos);
 check_intent_names(intents);
 const auto decode_begin = text.find("decode_application_intent_endpoint");
 const auto decode_end = text.find("application_intent_endpoint_stable_id", decode_begin);
 const auto decode = checked_slice(decode_begin, decode_end);
 CHECK(decode.find(std::to_string(application_stable_id("counter", "IncrementBy"))) != std::string_view::npos);
 CHECK(decode.find(std::to_string(application_stable_id("additional", "Apply"))) != std::string_view::npos);
 CHECK(decode.find(std::to_string(application_stable_id("counter", "Replace"))) == std::string_view::npos);
 CHECK(decode.find(std::to_string(application_stable_id("additional", "Observe"))) == std::string_view::npos);
 const auto interaction_begin = text.find("pub const fn application_interaction_system");
 const auto interaction_end = text.find("#[derive", interaction_begin);
 const auto interactions = checked_slice(interaction_begin, interaction_end);
 CHECK(interactions.find(std::to_string(application_stable_id("counter", "Replace")) + " => Some(ApplicationSystem::Counter)") != std::string_view::npos);
 CHECK(interactions.find(std::to_string(application_stable_id("additional", "Observe")) + " => Some(ApplicationSystem::Additional)") != std::string_view::npos);
 CHECK(interactions.find(std::to_string(application_stable_id("counter", "IncrementBy"))) == std::string_view::npos);
 CHECK(interactions.find(std::to_string(application_stable_id("additional", "Apply"))) == std::string_view::npos);
 CHECK(interactions.find("_ => None") != std::string_view::npos);
 const auto reply_begin = text.find("application_reply_endpoint");
 const auto reply_end = text.find("decode_application_snapshot", reply_begin);
 const auto replies = checked_slice(reply_begin, reply_end);
 check_intent_names(replies);
 const auto requests_begin = text.find("pub mod request");
 const auto requests = checked_slice(requests_begin, text.find("pub enum ApplicationSnapshot", requests_begin));
 check_intent_names(requests);
 CHECK(requests.contains("pub trait Intent: sealed::Sealed"));
 CHECK(requests.contains("pub struct CounterIncrementBy(pub super::Increment)"));
 CHECK(requests.contains("super::ApplicationIntentEndpoint::AdditionalApply"));
 CHECK(requests.contains("super::encode_additional_apply(correlation, self.0)"));
 CHECK(text.contains("fn project_counter_event(&mut self, event: CounterApplicationEvent)"));
 CHECK(text.contains("fn project_additional_reply(&mut self, correlation: u64, reply: AdditionalApplicationReply)"));
 CHECK(text.contains("ApplicationEvent::CounterCounterChanged(value) => target.project_counter_event(CounterApplicationEvent::CounterChanged(value))"));
 CHECK(text.contains("ApplicationReply::AdditionalApply(value) => target.project_additional_reply(correlation, AdditionalApplicationReply::Apply(value))"));
 for (const auto& [scope, name] : std::array{
       std::pair{"module request", "CounterIncrementBy"},
       std::pair{"module", "CounterApplicationEvent"},
       std::pair{"enum AdditionalApplicationReply", "Apply"},
      }) {
  RoutingTextWriter collision(output);
  collision.reserve(scope, name, "conflicting declaration");
  CHECK_THROWS_AS(emit_application_outer_routing<RoutingSystems>(collision), std::logic_error);
 }
 const std::array fixture_constants{
  std::pair{"SYSTEM_Counter", application_stable_id("counter")},
  std::pair{"SYSTEM_Additional", application_stable_id("additional")},
  std::pair{"ENDPOINT_Counter_IncrementBy", application_stable_id("counter", "IncrementBy")},
  std::pair{"ENDPOINT_Counter_Replace", application_stable_id("counter", "Replace")},
  std::pair{"ENDPOINT_Additional_Apply", application_stable_id("additional", "Apply")},
  std::pair{"ENDPOINT_Additional_Observe", application_stable_id("additional", "Observe")},
 };
 std::set<std::uint64_t> fixture_ids;
 for (const auto& [symbol, native_id] : fixture_constants) {
  CAPTURE(symbol, native_id);
  CHECK(text.find("pub const " + std::string(symbol) + ": u64 = " + std::to_string(native_id) + ";") != std::string::npos);
  CHECK(fixture_ids.insert(native_id).second);
 }
 CHECK(fixture_ids.size() == fixture_constants.size());
 CHECK(text.find("SCHEMA_FINGERPRINT") == std::string::npos);
}
TEST_CASE("native application schema flattens inherited request and settings declarations base first", "[controller][browser][reflection][inheritance]") {
 std::vector<std::string_view> request_names;
 std::vector<std::int32_t> request_defaults;
 std::vector<std::uint64_t> request_ids;
 bool inherited_request_owner = false;
 ApplicationSchema<InheritedSystems>::VisitEndpoints([&]<class Endpoint>() {
  ApplicationSchema<InheritedSystems>::template VisitRequestFields<Endpoint>([&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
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
  ApplicationSchema<InheritedSystems>::template VisitRequestDefaults<Endpoint>([&]<class Owner, class Declaration, class Member>(const ApplicationRequestFieldFact& field, const Member& value) {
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
 ApplicationSchema<DirectInheritanceSystems>::VisitRequestFields([&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
  if (field.name == "inherited_limit") direct_request_id = field.stable_id;
 });
 CHECK(request_ids.front() == direct_request_id);
 struct SettingsFact final {
  std::string path;
  std::uint64_t stable_id;
  bool mutable_leaf;
 };
 std::vector<SettingsFact> settings;
 bool inherited_settings_owner = false;
 VisitSettingsLeaves<InheritedSettings>([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& field) {
  settings.push_back({std::string(field.path), field.stable_id, field.mutable_leaf});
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
 CHECK(settings[0].stable_id == application_settings_field_stable_id("inherited_limit"));
 CHECK(settings[0].mutable_leaf);
 CHECK(settings[1].path == "persisted_revision");
 CHECK(settings[1].stable_id == application_settings_field_stable_id("persisted_revision"));
 CHECK_FALSE(settings[1].mutable_leaf);
 CHECK(settings[2].path == "derived_enabled");
 CHECK(settings[2].mutable_leaf);
 CHECK(inherited_settings_owner);
 std::uint64_t direct_settings_id = 0U;
 VisitSettingsLeaves<DirectInheritanceSettings>([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& field) {
  if (field.path == "inherited_limit") direct_settings_id = field.stable_id;
 });
 CHECK(settings.front().stable_id == direct_settings_id);
 std::vector<std::uint64_t> settings_default_ids;
 std::vector<std::uint64_t> integer_defaults;
 ApplicationSchema<InheritedSystems>::VisitSettingsDefaults(InheritedSettings{}, [&]<class Owner, class Declaration, class Member>(const ApplicationSettingsDefaultFact& field, const Member& value) {
  settings_default_ids.push_back(field.stable_id);
  if constexpr (std::unsigned_integral<Member> && !std::same_as<Member, bool>) integer_defaults.push_back(static_cast<std::uint64_t>(value));
 });
 CHECK(
  (settings_default_ids == std::vector<std::uint64_t>{
                            application_settings_field_stable_id("inherited_limit"), application_settings_field_stable_id("persisted_revision"), application_settings_field_stable_id("derived_enabled")
                           }));
 CHECK((integer_defaults == std::vector<std::uint64_t>{6U, 17U}));
}
TEST_CASE("native application fingerprint contribution changes with an inherited field policy", "[controller][browser][reflection][inheritance]") {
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
   ApplicationSchema<Systems>::template VisitRequestFields<Endpoint>([&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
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
 const auto inherited = inherited_field_contribution.template operator()<InheritedSystems, InheritedRequestBase>();
 const auto repeated = inherited_field_contribution.template operator()<InheritedSystems, InheritedRequestBase>();
 // CLEANUP-IGNORE: This independent schema-change oracle is unrelated to the import-channel provenance field assertions.
 const auto changed = inherited_field_contribution.template operator()<ChangedInheritedSystems, ChangedInheritedRequestBase>();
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
TEST_CASE("settings accessor paths distinguish native names and byte spellings", "[controller][browser][reflection]") {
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
}
TEST_CASE("canonical schema publishes unique request and recursive settings identities", "[controller][browser][reflection]") {
 std::set<std::uint64_t> identities;
 ApplicationSchema<TestSystems>::VisitRequestFields([&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
  REQUIRE(field.stable_id != 0U);
  CHECK(identities.insert(field.stable_id).second);
 });
 std::size_t dialog_count = 0U;
 std::size_t mutable_count = 0U;
 bool workspace_aspect_is_typed = false;
 bool explore_catalog_identity_is_persistence_metadata = false;
 bool opaque_override_storage_was_exposed = false;
 ApplicationSchema<mmltk::controller::ApplicationSystems>::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& field) {
  REQUIRE(field.stable_id != 0U);
  REQUIRE_FALSE(field.path.empty());
  CHECK(identities.insert(field.stable_id).second);
  mutable_count += field.mutable_leaf ? 1U : 0U;
  if (field.path == "ui.workspace_aspect_ratio") { workspace_aspect_is_typed = std::same_as<std::remove_cvref_t<Member>, contracts::WorkspaceAspectRatio>; }
  if (field.path == "workflows.explore.class_catalog_identity") {
   explore_catalog_identity_is_persistence_metadata = !field.mutable_leaf && field.stable_id == application_settings_field_stable_id("workflows.explore.class_catalog_identity");
  }
  opaque_override_storage_was_exposed = opaque_override_storage_was_exposed || field.path.find("recipe.overrides") != std::string_view::npos;
  if (!field.file_dialog) return;
  ++dialog_count;
  const auto entries = services::file_dialog_catalog().entries();
  const auto match = std::ranges::find(entries, field.stable_id, &services::FileDialogDescriptor::stable_id);
  REQUIRE(match != entries.end());
  CHECK(match->field_path.view() == field.path);
  CHECK(match->workflows == field.workflows);
  CHECK(match->mode == field.file_dialog->mode);
  CHECK(match->allow_missing_folder == field.path.ends_with(".output.directory"));
  const auto admitted = services::file_dialog_catalog().resolve({.target = services::FileDialogTarget{services::SettingsFieldTarget{field.stable_id}}});
  REQUIRE(admitted);
  CHECK(admitted->descriptor == *match);
 });
 CHECK(mutable_count == contracts::settings_vocabulary::mutable_leaf_count<contracts::GuiSettingsState>());
 CHECK(workspace_aspect_is_typed);
 CHECK(explore_catalog_identity_is_persistence_metadata);
 CHECK_FALSE(opaque_override_storage_was_exposed);
 CHECK(dialog_count <= services::file_dialog_catalog().entries().size());
 std::size_t relation_count = 0U;
 ApplicationSchema<TestSystems>::VisitSettingsRelations<contracts::GuiSettingsState>([&]<class Provider, class Relation, auto Selector>() {
  STATIC_REQUIRE(std::same_as<Provider, mmltk::backend::models::rfdetr::TrainRecipeCatalog>);
  STATIC_REQUIRE(Relation::member_count == mmltk::backend::models::rfdetr::kTrainRecipeFieldCount);
  constexpr auto selector_path = mmltk::frameworks::reflection::reflected_member_path<contracts::GuiSettingsState, Selector>();
  CHECK(selector_path.view() == "workflows.train.request.recipe.optimizer");
  Relation::VisitMembers([&]<class Entry>() {
   constexpr auto rebased = mmltk::frameworks::reflection::rebase_member_path<contracts::GuiSettingsState, typename Relation::destination_type>(Selector, Entry::destination);
   constexpr auto path = mmltk::frameworks::reflection::reflected_member_path<contracts::GuiSettingsState, rebased>();
   CHECK(path.view().starts_with("workflows.train.request.recipe."));
   ++relation_count;
  });
 });
 CHECK(relation_count == mmltk::backend::models::rfdetr::kTrainRecipeFieldCount);
}
TEST_CASE("canonical recipe inheritance exposes complete flattened fields and discovers one catalog", "[controller][browser][reflection]") {
 namespace r = mmltk::backend::models::rfdetr;
 namespace reflection = mmltk::frameworks::reflection;
 using Relation = reflection::catalog_provider_relation<r::TrainRecipeCatalog>;
 STATIC_REQUIRE(Relation::audit());
 STATIC_REQUIRE(std::is_aggregate_v<r::TrainRecipeValues>);
 STATIC_REQUIRE(std::is_aggregate_v<r::TrainRecipeCatalogEntry>);
 STATIC_REQUIRE(std::is_aggregate_v<r::TrainRecipeSettings>);
 std::set<std::string> values;
 auto value_fields = [&]<class Owner, class Declaration>(const auto& fact) {
  STATIC_REQUIRE(std::same_as<Owner, r::TrainRecipeValues>);
  CHECK(values.emplace(fact.member_name).second);
 };
 application_schema_detail::visit_fields<r::TrainRecipeCatalogEntry>(value_fields);
 CHECK(values.size() == r::kTrainRecipeFieldCount + 1U);
 auto settings_fields = [&]<class Owner, class Declaration>(const auto& fact) {
  if constexpr (std::same_as<Owner, r::TrainRecipeValues>)
   CHECK(values.erase(std::string(fact.member_name)) == 1U);
  else
   CHECK(fact.member_name == "overrides");
 };
 application_schema_detail::visit_fields<r::TrainRecipeSettings>(settings_fields);
 CHECK(values.empty());
 std::size_t catalogs = 0U;
 ApplicationSchema<mmltk::controller::ApplicationSystems>::VisitCatalogProviders([&]<class Provider, class Row>(const auto& fact) {
  if constexpr (std::same_as<Provider, r::TrainRecipeCatalog>) {
   STATIC_REQUIRE(std::same_as<Row, r::TrainRecipeCatalogEntry>);
   CHECK(fact.identity == "rfdetr.train-recipes");
   ++catalogs;
  }
 });
 CHECK(catalogs == 1U);
 // The same inherited relation is valid both detached and in repeated roots.
 std::size_t detached = 0U;
 ApplicationSchema<TestSystems>::VisitSettingsRelations<r::TrainRecipeSettings>([&]<class Provider, class ValueRelation, auto Selector>() {
  CHECK(reflection::reflected_member_path<r::TrainRecipeSettings, Selector>().view() == "optimizer");
  ++detached;
 });
 CHECK(detached == 1U);
 using Scopes = relation_audit_test::RecipeScopes;
 std::set<std::string> scopes;
 ApplicationSchema<TestSystems>::VisitSettingsRelations<Scopes>([&]<class Provider, class ValueRelation, auto Selector>() {
  scopes.emplace(reflection::reflected_member_path<Scopes, Selector>().view());
  ValueRelation::VisitMembers([&]<class Entry>() {
   STATIC_REQUIRE(std::same_as<decltype(Entry::source), decltype(Entry::destination)>);
   constexpr auto source_policy = reflection::accessor_policy<Entry::source>();
   constexpr auto destination_policy = reflection::accessor_policy<Entry::destination>();
   STATIC_REQUIRE(source_policy == destination_policy);
  });
 });
 CHECK(scopes == std::set<std::string>{"global.optimizer", "model.optimizer"});
}
TEST_CASE("reflected recipe overrides resolve and clear independently in each settings scope", "[controller][browser][reflection]") {
 namespace r = mmltk::backend::models::rfdetr;
 namespace reflection = mmltk::frameworks::reflection;
 using Relation = reflection::catalog_provider_relation<r::TrainRecipeCatalog>;
 relation_audit_test::RecipeScopes scopes;
 scopes.global.optimizer = r::TrainOptimizerKind::SGD;
 scopes.model.optimizer = r::TrainOptimizerKind::Muon;
 r::resolve_train_recipe(scopes.global);
 r::resolve_train_recipe(scopes.model);
 const auto global = scopes.global;
 const auto model = scopes.model;
 Relation::VisitMembers([&]<class Entry>() {
  constexpr auto path = reflection::reflected_member_path<r::TrainRecipeSettings, Entry::destination>();
  CAPTURE(path.view());
  auto& value = reflection::access<r::TrainRecipeSettings, Entry::destination>(scopes.model);
  value = reflection::access<const r::TrainRecipeSettings, Entry::destination>(global);
  Relation::template set_override<Entry::destination>(scopes.model.overrides);
  r::resolve_train_recipe(scopes.model);
  CHECK(value == reflection::access<const r::TrainRecipeSettings, Entry::destination>(global));
  CHECK(Relation::template overridden<Entry::destination>(scopes.model.overrides));
  CHECK(scopes.global == global);
  Relation::template clear_override<Entry::destination>(scopes.model.overrides);
  r::resolve_train_recipe(scopes.model);
  CHECK(scopes.model == model);
  CHECK_FALSE(Relation::template overridden<Entry::destination>(scopes.model.overrides));
 });
 r::reset_train_recipe(scopes.global);
 CHECK(scopes.global == global);
 CHECK(scopes.model == model);
}
TEST_CASE("Prediction source fields resolve their own settings dialogs", "[controller][browser][reflection][dialog][predict]") {
 using contracts::SourceKind;
 struct SourceField {
  SourceKind kind;
  std::string_view path;
  std::uint64_t id;
 };
 constexpr std::array expected{
  SourceField{SourceKind::CompiledDataset, "workflows.predict.source.compiled_path", 13983369556148956396ULL},
  SourceField{SourceKind::SingleImage, "workflows.predict.source.single_image_path", 8479137234372904519ULL},
  SourceField{SourceKind::VideoFile, "workflows.predict.source.video_file_path", 8537909668349541807ULL},
 };
 std::size_t index = 0U;
 VisitPredictionSourceSettings([&]<SourceKind Kind, auto Path>() {
  constexpr auto path = mmltk::frameworks::reflection::reflected_member_path<contracts::GuiSettingsState, Path>();
  constexpr auto id = application_settings_field_stable_id(path.view());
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
}
TEST_CASE("custom model dialogs derive from the canonical compatibility catalog", "[controller][browser][reflection][dialog][model]") {
 const auto entries = services::file_dialog_catalog().entries();
 std::size_t row_index = 0U;
 contracts::ModelSelectionRelation::VisitRows([&]<class Relation>(const auto& compatibility) {
  const auto typed_path = mmltk::frameworks::reflection::reflected_member_path<contracts::GuiSettingsState, Relation::artifact>();
  STATIC_REQUIRE(Relation::valid());
  std::size_t projected_fields = 0U;
  Relation::key_relation::VisitMembers([&]<class Entry>() {
   if constexpr (requires { Entry::source; }) {
    constexpr auto source = mmltk::frameworks::reflection::reflected_member_path<contracts::GuiSettingsState, Entry::source>();
    constexpr auto destination = mmltk::frameworks::reflection::reflected_member_path<contracts::ModelSelectionKey, Entry::destination>();
    std::size_t matches = 0U;
    VisitSettingsLeaves<contracts::GuiSettingsState>([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& field) {
     if (field.path == source.view()) {
      ++matches;
      CHECK(field.stable_id == application_settings_field_stable_id(source.view()));
     }
    });
    CHECK(matches == 1U);
    CHECK_FALSE(destination.view().empty());
   } else {
    STATIC_REQUIRE(Entry::value == false);
    STATIC_REQUIRE(Relation::workflow != contracts::FeatureId::Train);
   }
   ++projected_fields;
  });
  CHECK(projected_fields + 1U == Relation::key_field_count);
  REQUIRE(row_index < contracts::kModelSelectionCompatibility.size());
  CHECK(typed_path.view() == compatibility.artifact_field_path);
  CHECK(std::ranges::count(contracts::kModelSelectionCompatibility, compatibility) == 1);
  ++row_index;
  if (!compatibility.custom_allowed) return;
  std::size_t leaf_matches = 0U;
  VisitSettingsLeaves<contracts::GuiSettingsState>([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& field) {
   if (field.path == typed_path.view()) {
    ++leaf_matches;
    CHECK(field.stable_id == application_settings_field_stable_id(typed_path.view()));
   }
  });
  CHECK(leaf_matches == 1U);
  const auto found =
   std::ranges::find_if(entries, [&](const services::FileDialogDescriptor& entry) { return entry.workflows.allows(compatibility.workflow) && entry.model_input == compatibility.input; });
  CHECK(found != entries.end());
  CHECK(found->stable_id == application_settings_field_stable_id(typed_path.view()));
  CHECK(found->field_path.view() == typed_path.view());
  CHECK(found->filter.pattern.view().contains(compatibility.dialog_pattern));
  CHECK(found->filter.pattern.view().contains("*.onnx") == (compatibility.workflow == contracts::FeatureId::Validate || compatibility.workflow == contracts::FeatureId::Predict ||
                                                            compatibility.workflow == contracts::FeatureId::Live || compatibility.workflow == contracts::FeatureId::Export));
  CHECK(found->filter.pattern.view().contains("*.engine") ==
        (compatibility.workflow == contracts::FeatureId::Validate || compatibility.workflow == contracts::FeatureId::Predict || compatibility.workflow == contracts::FeatureId::Live));
  if (compatibility.workflow == contracts::FeatureId::Export) CHECK(found->filter.pattern.view() == "*.pt *.onnx");
 });
 CHECK(row_index == 12U);
}
TEST_CASE("export weights input and output directory publish distinct canonical dialogs", "[controller][browser][reflection][dialog]") {
 const auto entries = services::file_dialog_catalog().entries();
 const auto find_path = [&](const std::string_view path) { return std::ranges::find(entries, path, [](const services::FileDialogDescriptor& entry) { return entry.field_path.view(); }); };
 const auto input = find_path("workflows.export_state.weights_path");
 const auto output = find_path("workflows.export_state.output.directory");
 REQUIRE(input != entries.end());
 REQUIRE(output != entries.end());
 CHECK(input->stable_id == application_settings_field_stable_id(input->field_path.view()));
 CHECK(output->stable_id == application_settings_field_stable_id(output->field_path.view()));
 CHECK(input->stable_id != output->stable_id);
 CHECK(input->mode == contracts::FileDialogMode::OpenFile);
 CHECK(input->model_input == mmltk::backend::models::catalog::ModelArtifactInputKind::Weights);
 CHECK(output->mode == contracts::FileDialogMode::OpenFolder);
 CHECK_FALSE(output->model_input);
}
TEST_CASE("canonical schema projects typed catalog rows and settings defaults", "[controller][browser][reflection]") {
 std::set<std::uint64_t> identities;
 std::size_t provider_count = 0U;
 std::size_t catalog_row_count = 0U;
 ApplicationSchema<mmltk::controller::ApplicationSystems>::VisitCatalogProviders([&]<class Provider, class Row>(const ApplicationCatalogProviderFact& provider) {
  ++provider_count;
  REQUIRE(provider.stable_id != 0U);
  REQUIRE_FALSE(provider.identity.empty());
  REQUIRE_FALSE(provider.row_type.empty());
  CHECK(identities.insert(provider.stable_id).second);
  ApplicationSchema<mmltk::controller::ApplicationSystems>::template VisitCatalogRows<Provider>(
   [&]<class ActualProvider, class ActualRow>(const ApplicationCatalogRowFact& row, const ActualRow& value) {
   STATIC_REQUIRE(std::same_as<Row, ActualRow>);
   ++catalog_row_count;
   CHECK(row.provider_id == provider.stable_id);
   REQUIRE(row.stable_id != 0U);
   REQUIRE_FALSE(row.key.empty());
   CHECK(identities.insert(row.stable_id).second);
   CHECK(row.key == Provider::row_key(value));
  });
 });
 CHECK(provider_count != 0U);
 CHECK(catalog_row_count != 0U);
 std::set<std::uint64_t> default_ids;
 std::size_t default_count = 0U;
 ApplicationSchema<mmltk::controller::ApplicationSystems>::VisitApplicationSettingsDefaults(
  [&]<class Owner, class Declaration, class Member>(const ApplicationSettingsDefaultFact& fact, const Member& value) {
  ++default_count;
  REQUIRE(fact.stable_id != 0U);
  REQUIRE_FALSE(fact.path.empty());
  CHECK(default_ids.insert(fact.stable_id).second);
  CHECK(mmltk::frameworks::serialization::reflected_value(value).has_value());
 });
 CHECK(default_count == contracts::settings_vocabulary::leaf_count<contracts::GuiSettingsState>());
 std::size_t request_default_count = 0U;
 ApplicationSchema<TestSystems>::VisitEndpoints([&]<class Endpoint>() {
  ApplicationSchema<TestSystems>::template VisitRequestDefaults<Endpoint>([&]<class Owner, class Declaration, class Member>(const ApplicationRequestFieldFact& fact, const Member& value) {
   ++request_default_count;
   REQUIRE(fact.endpoint_id != 0U);
   REQUIRE(fact.stable_id != 0U);
   REQUIRE_FALSE(fact.name.empty());
   CHECK(mmltk::frameworks::serialization::reflected_value(value).has_value());
  });
 });
 std::size_t request_field_count = 0U;
 ApplicationSchema<TestSystems>::VisitRequestFields([&]<class Owner, class Declaration>(const ApplicationRequestFieldFact&) { ++request_field_count; });
 CHECK(request_default_count == request_field_count);
}
TEST_CASE("model selection compatibility is a reachable deterministic catalog", "[controller][browser][reflection][model]") {
 constexpr std::array expected_keys{
  std::string_view{"train.weights"},
  std::string_view{"validate.weights"},
  std::string_view{"validate.onnx"},
  std::string_view{"validate.tensorrt"},
  std::string_view{"predict.weights"},
  std::string_view{"predict.onnx"},
  std::string_view{"predict.tensorrt"},
  std::string_view{"live.weights"},
  std::string_view{"live.onnx"},
  std::string_view{"live.tensorrt"},
  std::string_view{"export.weights"},
  std::string_view{"export.onnx"},
 };
 STATIC_REQUIRE(contracts::ModelSelectionCompatibilityCatalog::identity == "model.selection.compatibility");
 STATIC_REQUIRE(contracts::ModelSelectionCompatibilityCatalog::valid());
 std::size_t provider_count = 0U;
 ApplicationSchema<mmltk::controller::ApplicationSystems>::VisitCatalogProviders([&]<class Provider, class Row>(const ApplicationCatalogProviderFact& provider) {
  if constexpr (std::same_as<Provider, contracts::ModelSelectionCompatibilityCatalog>) {
   STATIC_REQUIRE(std::same_as<Row, contracts::ModelSelectionCompatibility>);
   ++provider_count;
   CHECK(provider.identity == contracts::ModelSelectionCompatibilityCatalog::identity);
   CHECK(provider.row_type == mmltk::frameworks::reflection::type_name<contracts::ModelSelectionCompatibility>());
   CHECK(provider.stable_id == application_stable_id(contracts::ModelSelectionCompatibilityCatalog::identity));
   std::size_t row_index = 0U;
   ApplicationSchema<mmltk::controller::ApplicationSystems>::template VisitCatalogRows<Provider>(
    [&]<class ActualProvider, class ActualRow>(const ApplicationCatalogRowFact& fact, const ActualRow& row) {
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
 for (std::uint8_t workflow_index = 0U; workflow_index <= static_cast<std::uint8_t>(contracts::FeatureId::Explore); ++workflow_index) {
  const auto workflow = static_cast<contracts::FeatureId>(workflow_index);
  CHECK(contracts::ModelSelectionRequest{.workflow = workflow}.valid() == contracts::model_selection_workflow_supported(workflow));
  for (const auto source : {contracts::ModelSelectionSource::Canonical, contracts::ModelSelectionSource::Custom}) {
   for (const auto input :
    {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx, contracts::ModelArtifactInputKind::TensorRt, contracts::ModelArtifactInputKind::None}) {
    const contracts::ModelSelectionKey key{.workflow = workflow, .source = source, .input = input, .preset = "rf-detr-nano", .resolution = 1U};
    CHECK(key.valid() == contracts::model_selection_compatible(workflow, source, input));
   }
  }
 }
}
TEST_CASE("protocol-17 Bootstrap contains fingerprint and current snapshots only", "[controller][browser][reflection]") {
 CounterSystem counter;
 TestSettingsSystem settings;
 const auto bootstrap = materialize_bootstrap(TestSettingsSystems{.settings = &settings, .counter = &counter});
 CHECK(bootstrap.protocol_version == 17U);
 CHECK(bootstrap.input_epoch == 0U);  // The physical host installs the peer identity before encoding.
 CHECK(bootstrap.schema_fingerprint == application_schema_fingerprint<TestSettingsSystems>().words);
 REQUIRE(bootstrap.snapshots.size() == 2U);
 CHECK(bootstrap.snapshots[0].system_id == application_stable_id("settings"));
 CHECK(bootstrap.snapshots[1].system_id == application_stable_id("counter"));
}
}  // namespace
}  // namespace mmltk::controller::browser
TEST_CASE("Workspace graphics projection derives every native field offset without application codecs", "[browser][workspace][generation]") {
 std::ostringstream output;
 mmltk::controller::browser::ApplicationWorkspaceAbiEmitter(output).Emit();
 const auto generated = output.str();
 CHECK(generated.find("pub const ABI_VERSION: u32 = " + std::to_string(mmltk::controller::presentation::detail::workspace_surface_import::kAbiVersion) + ";") != std::string::npos);
 CHECK(generated.find("pub const OPCODE_ALLOCATE: u32 = 1;") != std::string::npos);
 CHECK(generated.find("pub const ALLOCATE_DESCRIPTOR_COUNT: usize = 3;") != std::string::npos);
 namespace abi = mmltk::controller::presentation::detail::workspace_surface_import;
 CHECK(generated.find("pub const ALLOCATE_SOURCE_DESCRIPTOR: usize = " + std::to_string(abi::kAllocateSourceDescriptor) + ";") != std::string::npos);
 CHECK(generated.find("pub const MAXIMUM_DESCRIPTOR_COUNT: usize = " + std::to_string(abi::kMaximumDescriptorCount) + ";") != std::string::npos);
 CHECK(generated.find("pub const SOURCE_SLOT_COUNT: u32 = 10;") != std::string::npos);
 CHECK(generated.find("pub const SOURCE_SLOT_BYTES: u32 = 11059200;") != std::string::npos);
 CHECK(generated.find("pub source: [u64; 8]") != std::string::npos);
 CHECK(generated.find("pub struct SourceSampling") != std::string::npos);
 CHECK(generated.find("pub struct SamplingIdentity") != std::string::npos);
 CHECK(generated.find("offset_of!(SourceSampling, range) == 28") != std::string::npos);
 CHECK(generated.find("pub const GRAPHICS_METADATA_BYTE_CAPACITY: usize = " + std::to_string(mmltk::controller::presentation::detail::kGraphicsMetadataByteCapacity) + ";") != std::string::npos);
 CHECK(generated.find("pub source_buffer_bytes: u64") != std::string::npos);
 CHECK(generated.find("offset_of!(WorkspaceSourceView, pitch) == 28") != std::string::npos);
 CHECK(generated.find("offset_of!(WorkspaceFrameSignal, source) == 80") != std::string::npos);
 CHECK(generated.find("pub const READY_MEMORY_DESCRIPTOR: usize = 0;") != std::string::npos);
 CHECK(generated.find("pub const READY_TIMELINE_DESCRIPTOR: usize = 1;") != std::string::npos);
 CHECK(generated.find("pub opcode: u32") != std::string::npos);
 CHECK(generated.find("pub const OPCODE_RELEASE_SUBMITTED: u32 = " +
                      std::to_string(static_cast<std::uint32_t>(mmltk::controller::presentation::detail::workspace_surface_import::Opcode::ReleaseSubmitted)) + ";") != std::string::npos);
 CHECK(generated.find("pub const OPCODE_BINDING_CHANGED: u32 = " + std::to_string(static_cast<std::uint32_t>(abi::Opcode::BindingChanged)) + ";") != std::string::npos);
 CHECK(generated.find("pub withdrawn_product_revision: u64") != std::string::npos);
 CHECK(generated.find("pub sequence_lock: u64") != std::string::npos);
 CHECK(generated.find("pub metadata_bytes: u32") != std::string::npos);
 CHECK(generated.find("WORKSPACE_FRAME_MAPPING_BYTES") != std::string::npos);
 CHECK(generated.find("offset_of!(WorkspaceFrameSignal, content_height) == 60") != std::string::npos);
 CHECK(generated.find("offset_of!(ImageWorkspaceAccessSignal, padding_generation) == 32") != std::string::npos);
 CHECK(generated.find("offset_of!(ImageWorkspaceAccessSignal, bounded_width) == 40") != std::string::npos);
 CHECK(generated.find("offset_of!(ImageWorkspaceAccessSignal, bounded_height) == 44") != std::string::npos);
 CHECK(generated.find("offset_of!(Record, presentation_revision) == 64") != std::string::npos);
 CHECK(generated.find("Atomic") == std::string::npos);
 CHECK(generated.find("cbor") == std::string::npos);
 CHECK(generated.find("application_bindings") == std::string::npos);
 CHECK_FALSE(generated.contains("WGSL"));
 using mmltk::controller::presentation::detail::SourceSampling;
 std::ostringstream application;
 mmltk::controller::browser::ApplicationWorkspaceAbiEmitter(application).EmitApplicationSampling();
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
  template for (constexpr auto field : std::define_static_array(std::meta::nonstatic_data_members_of(^^Sampling, std::meta::access_context::current()))) {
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
TEST_CASE("Maximum Annotation logical and distinct Upscale facts retain the existing wire budgets", "[browser][annotation][capacity]") {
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
 scene.categories.resize(c::kAnnotationCategoryCapacity, {.value = std::string(mmltk::backend::data::catalog::kClassNameCapacity, 'c')});
 scene.palette.resize(c::kAnnotationCategoryCapacity, {.hue = 123.4567F, .saturation = 0.1234567F, .value = 0.7654321F});
 const c::AnnotationPoint point{1234.5678F, 2345.6789F};
 auto object = browser::test_support::make_annotation_wire_object(point, scene.palette.front());
 object.mask.cleanup_radius = std::numeric_limits<std::uint16_t>::max();
 object.category = static_cast<std::uint16_t>(c::kAnnotationCategoryCapacity - 1U);
 scene.objects.resize(c::kAnnotationObjectCapacity, object);
 scene.objects.front().mask = {
  .runs = std::vector<c::AnnotationMaskRun>(c::kAnnotationMaskRunCapacity, {65534U, 65532U, 65534U}),
  .cleanup_radius = std::numeric_limits<std::uint16_t>::max(),
  .present = true,
 };
 ui.editor.selected_object = 0U;
 SECTION("Full geometry retains its previously admitted mask extent") { scene.objects.front().mask.runs.resize(32768U); }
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
  for (auto& knot : item.spline_knots) knot.in.point.x += 0.23456F;
 }
 displayed.objects.front().shape = c::AnnotationShape::Mask;
 auto value = browser::application_materializer_detail::reflected_value(snapshot);
 REQUIRE(value.has_value());
 browser::wire::CountingEncoder measure{{.max_bytes = browser::kMaxRecordWireBytes, .max_items = browser::kMaxRecordWireBytes, .max_depth = browser::kMaxIntentValueDepth}};
 const auto snapshot_size = measure.measure(*value);
 REQUIRE(snapshot_size.has_value());
 INFO("Complete Annotation snapshot bytes: " << *snapshot_size);
 const auto logical_value = browser::application_materializer_detail::reflected_value(ui);
 REQUIRE(logical_value.has_value());
 const auto logical_size = measure.measure(*logical_value);
 REQUIRE(logical_size.has_value());
 INFO("Editable Annotation state bytes: " << *logical_size);
 browser::wire::ByteBuffer encoded;
 REQUIRE(browser::wire::encode(*value, encoded, {.max_bytes = browser::kMaxOutputValueBytes, .max_items = browser::kMaxOutputValueItems, .max_depth = browser::kMaxIntentValueDepth}));
 CHECK(encoded.size() <= c::kAnnotationUiStateByteBudget);
 {
  const auto failed = browser::encode_system_event<&ApplicationSystems::annotation>(AnnotationFailed{.snapshot = snapshot, .detail = std::string(kVisualFailureByteCapacity, 'e')});
  REQUIRE(browser::encode_server_record(browser::ServerRecord{failed}, encoded));
  const browser::IntentReply reply{.correlation = 1U, .result = browser::application_materializer_detail::encode_result(snapshot)};
  REQUIRE(browser::encode_server_record(browser::ServerRecord{reply}, encoded));
 }
 browser::Bootstrap bootstrap{
  .schema_fingerprint = browser::application_schema_fingerprint<ApplicationSystems>().words,
  .input_epoch = 1U,
  .snapshots = {{.system_id = browser::application_stable_id("annotation"), .value = std::move(*value)}},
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
  bootstrap.snapshots.push_back({.system_id = browser::application_stable_id(name), .value = std::move(*retained)});
 };
 retain("explore", explore);
 retain("upscale", upscale);
 REQUIRE(browser::encode_server_record(browser::ServerRecord{std::move(bootstrap)}, encoded));
 CHECK(encoded.size() < browser::kMaxRecordWireBytes);
}
namespace {
template <class Product>
void compare_graphics_envelope(std::string_view name, const Product& product, const mmltk::controller::browser::SystemSnapshot* source = nullptr) {
 using namespace mmltk::controller;
 namespace serial = mmltk::frameworks::serialization;
 namespace browser = mmltk::controller::browser;
 constexpr auto limits = browser::application_materializer_detail::kGraphicsMetadataLimits;
 browser::WorkspaceImageMetadata metadata{.schema_fingerprint = browser::application_schema_fingerprint<ApplicationSystems>().words, .frame = product.frame};
 browser::ApplicationSchema<ApplicationSystems>::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
  if (product.frame.source.kind == Projection::kind) metadata.product.system_id = Cell::stable_id;
 });
 REQUIRE(metadata.product.system_id);
 if (source) metadata.source = browser::SystemSnapshot{.system_id = source->system_id};
 serial::wire::ByteBuffer streamed, reference;
 auto write_direct = [&] { browser::application_materializer_detail::write_image_metadata(metadata, product, source ? &source->value : nullptr, streamed); };
 auto write_reference = [&] {
  auto owned = metadata;
  owned.product.value = serial::reflected_transport_value(product).value();
  if (source) owned.source = *source;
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
   return std::pair{native_gallery_allocations::count, profile ? std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0};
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
   std::fprintf(stderr, "graphics_metadata product=%.*s sample=%u bytes=%zu reference_allocations=%zu streamed_allocations=%zu reference_ns=%lld streamed_ns=%lld\n", static_cast<int>(name.size()),
    name.data(), sample, streamed.size(), original.first, current.first, static_cast<long long>(original.second), static_cast<long long>(current.second));
 }
}
}  // namespace
TEST_CASE("native image and Annotation measurements agree with emitted complete joint metadata", "[browser][reflection][capacity][keypoints]") {
 using namespace mmltk::controller;
 namespace serial = mmltk::frameworks::serialization;
 namespace catalog = mmltk::backend::data::catalog;
 namespace c = contracts;
 // One comparison exercises the actual owning projection and encoder for each
 // native declaration, including exact and one-byte-short successful budgets.
 const auto compare = [](const auto& source, bool transport, std::size_t budget = kVisualMetadataByteBudget) {
  const auto projected = transport ? serial::reflected_transport_value(source) : serial::reflected_value(source);
  const auto measure = [&](std::size_t ceiling) {
   return transport ? serial::measure_transport(source, {.max_bytes = ceiling, .max_items = kVisualMetadataByteBudget})
                    : serial::measure(source, {.max_bytes = ceiling, .max_items = kVisualMetadataByteBudget});
  };
  const auto result = measure(budget);
  std::array ceilings{budget, budget, budget};
  for (std::size_t index = 0U; index < ceilings.size(); ++index) {
   const auto ceiling = ceilings[index];
   CAPTURE(transport, ceiling);
   serial::wire::ByteBuffer bytes;
   const auto emitted = projected ? serial::wire::encode(*projected, bytes, {.max_bytes = ceiling, .max_items = kVisualMetadataByteBudget})
                                  : std::expected<void, serial::wire::EncodeError>(std::unexpected(projected.error()));
   if (transport) {
    serial::wire::ByteBuffer streamed;
    const auto written = serial::encode_transport(source, streamed, {.max_bytes = ceiling, .max_items = kVisualMetadataByteBudget});
    REQUIRE(written.has_value() == emitted.has_value());
    CHECK(streamed == bytes);
   }
   const auto counted = index == 0U ? result : measure(ceiling);
   REQUIRE(counted.has_value() == emitted.has_value());
   if (!emitted) {
    CHECK(counted.error() == emitted.error());
    if (index == 0U) break;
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
  VisualKeypoint point{.point = {static_cast<float>(joint % 64U), static_cast<float>(joint / 64U)}, .confidence = .75F};
  if (joint % 4U != 0U) point.visibility = static_cast<catalog::KeypointVisibility>(joint % 3U);
  if (joint % 2U != 0U) point.covariance = std::array{1.25F, -.25F, 2.5F};
  full.joints.push_back(point);
 }
 for (std::size_t distance = 1U; full.schema.skeleton.size() < catalog::kSkeletonEdgeCapacity; ++distance)
  for (std::size_t joint = 0U; joint + distance < full.schema.names.size() && full.schema.skeleton.size() < catalog::kSkeletonEdgeCapacity; ++joint)
   full.schema.skeleton.push_back({static_cast<catalog::JointIndex>(joint), static_cast<catalog::JointIndex>(joint + distance)});
 REQUIRE_NOTHROW(catalog::validate_keypoint_schema(full.schema));
 REQUIRE(full.schema.names.size() == 256U);
 REQUIRE(full.schema.skeleton.size() == 512U);
 const VisualObjectLabel label{.box = {{0, 0}, {64, 64}}, .confidence = .875F, .name = std::string(256U, 'c'), .skeleton = full};
 const VisualSkeleton small{
  .schema = {{"left", "right"}, {{0U, 1U}}, {1U, 0U}, {.1, .1}},
  .joints = {{{1, 2}, .5F, catalog::KeypointVisibility::Occluded, {}}, {{3, 4}, .75F, catalog::KeypointVisibility::Visible, std::array{1.0F, 0.0F, 1.0F}}}
 };
 PredictImageMetadata prediction;
 prediction.content_identity = 1U;
 prediction.frame = visual_frame({PresentationSourceKind::Predict, 1U}, {64U, 64U}, 1U);
 prediction.labels = {label, VisualObjectLabel{.skeleton = small}, VisualObjectLabel{}};
 prediction.preview = {.labels = true, .boxes = true, .masks = false, .keypoints = true, .uncertainty = true, .confidence_threshold = .5F};
 LiveImageMetadata live{
  .capture = {LiveSource::Screen, {17, 2}, {1920, 1080}, {390, 211, 64, 64}, false},
  .frame = visual_frame({PresentationSourceKind::Live, 1U}, {64U, 64U}, 2U),
  .analyzed = true,
  .decisions =
   {{.candidate = 0, .raw = .875F, .adjusted = .875F, .evidence_available = true}, {.candidate = 1, .raw = .875F, .adjusted = .875F, .evidence_available = false},
    {.candidate = 2, .raw = .4F, .evidence = .5F, .adjusted = .65F, .evidence_available = true}},
  .labels = prediction.labels
 };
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
 validation.samples.front().labels = {{.name = label.name, .skeleton = full}, {.ground_truth = true, .skeleton = small}, {}};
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
  object.skeleton_nodes.push_back({full.schema.names[joint], full.joints[joint].point, full.joints[joint].visibility.value_or(catalog::KeypointVisibility::Unannotated)});
 for (const auto edge : full.schema.skeleton) object.skeleton_edges.push_back({edge.first, edge.second});
 scene.objects = {object, c::AnnotationObject{.name = c::AnnotationText::From("empty"), .category = 2U}};
 REQUIRE(annotation.valid());
 compare_graphics_envelope("preview", LiveImageMetadata{.capture = {.preview = true}, .frame = live.frame});
 compare_graphics_envelope("live", live);
 compare_graphics_envelope("predict", prediction);
 compare_graphics_envelope("validation_gallery", validation);
 ExploreImageMetadata explore{.frame = visual_frame({PresentationSourceKind::Explore, 1U}, {64U, 64U}, 4U)};
 explore.dataset.class_names = scene.categories;
 explore.order.visible_indices = {0U, 1U};
 explore.labels.push_back({.box = {{0, 0}, {8, 8}}});
 compare_graphics_envelope("explore_gallery", explore);
 explore.mode = ExploreMode::Detail;
 explore.selected_image = 1U;
 explore.scene = scene;
 explore.scene.objects[0].mask = {.runs = {{1U, 2U, 3U}, {2U, 2U, 3U}}, .present = true};
 compare_graphics_envelope("explore_detail", explore);
 AnnotationImageMetadata edited{.frame = visual_frame({PresentationSourceKind::Annotation, 1U}, {64U, 64U}, 5U), .diagnostics = AnnotationRenderedFacts{}, .assist_revision = 3U};
 compare_graphics_envelope("annotation", edited);
 const auto compare_derived = [&](std::string_view name, const auto& input) {
  constexpr auto scale = UpscaleImageMetadata::output_scale;
  auto frame = input.frame;
  frame.source = {PresentationSourceKind::Upscale, 1U};
  frame.revision = 6U;
  frame.extent = {frame.extent.width * scale, frame.extent.height * scale};
  frame.content = {frame.content.x * scale, frame.content.y * scale, frame.content.width * scale, frame.content.height * scale};
  UpscaleImageMetadata derived{.frame = frame, .input = input.frame, .prepared_extent = input.frame.extent, .prepared_content = input.frame.content, .scene = explore.scene};
  browser::SystemSnapshot embedded{.value = serial::reflected_transport_value(input).value()};
  browser::ApplicationSchema<ApplicationSystems>::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
   if (Projection::kind == input.frame.source.kind) embedded.system_id = Cell::stable_id;
  });
  compare_graphics_envelope(name, derived, &embedded);
 };
 compare_derived("upscale_explore", explore);
 compare_derived("upscale_predict", prediction);
 compare_derived("upscale_live", live);
 for (const bool transport : {false, true}) {
  REQUIRE(compare(prediction, transport));
  REQUIRE(compare(live, transport));
  const LiveImageMetadata preview{.capture = {LiveSource::Screen, {17, 2}, {1920, 1080}, {0, 0, 1920, 1080}, true}, .frame = live.frame};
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
 prediction.labels.front().skeleton.joints.front().confidence = std::numeric_limits<float>::infinity();
 const auto invalid_joint = compare(prediction, true, 0U);
 REQUIRE_FALSE(invalid_joint);
 CHECK(invalid_joint.error().code == serial::wire::ErrorCode::LimitExceeded);
 CHECK(invalid_joint.error().path == "labels.skeleton.joints.confidence");
 prediction.labels.front().skeleton.joints.front().confidence = .75F;
 prediction.labels.front().skeleton.joints.front().covariance = std::array{1.0F, std::numeric_limits<float>::infinity(), 1.0F};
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
 scene.objects.front().skeleton_nodes.front().visibility = static_cast<catalog::KeypointVisibility>(255U);
 const auto invalid_annotation = compare(annotation, false, 0U);
 REQUIRE_FALSE(invalid_annotation);
 CHECK(invalid_annotation.error().path == "scene.objects.skeleton_nodes.visibility");
}
TEST_CASE("Predict scalar progress excludes full retained labels and keeps native observation", "[browser][predict][reflection]") {
 using namespace mmltk::controller;
 namespace reflection = mmltk::frameworks::reflection;
 constexpr auto snapshot_budget = browser::application_schema_detail::annotation_value<^^PredictSystem::snapshot, contracts::reflection::Snapshot>().byte_budget;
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
 snapshot.operation.terminal = contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Running, 3U);
 snapshot.operation.progress = {9U, 7U, 0U, "Decoded"};
 snapshot.video = true;
 snapshot.labels.resize(contracts::kAnnotationObjectCapacity);
 for (auto& label : snapshot.labels) label.name.assign(256U, 'c');
 const auto full = browser::application_materializer_detail::reflected_value(snapshot);
 REQUIRE(full);
 browser::wire::CountingEncoder full_measure{{.max_bytes = snapshot_budget, .max_items = browser::kMaxOutputValueItems, .max_depth = browser::kMaxIntentValueDepth}};
 REQUIRE(full_measure.measure(*full));
 const auto* retained_labels = snapshot.labels.data();
 const auto progress = reflection::project_record<PredictProgressState>(snapshot);
 const auto encoded = browser::application_materializer_detail::reflected_value(PredictProgress{progress});
 REQUIRE(encoded);
 const auto observed = PredictSystem::visual_source::Observe(snapshot);
 CHECK(observed.snapshot_revision == snapshot.frame.revision);
 CHECK(observed.frame == snapshot.frame);
 CHECK(snapshot.labels.data() == retained_labels);
 const auto metadata = PredictSystem::visual_source::ImageOf(snapshot);
 CHECK(metadata.content_identity == snapshot.content_identity);
 CHECK(metadata.labels.size() == contracts::kAnnotationObjectCapacity);
 snapshot.labels.clear();
 CHECK(browser::application_materializer_detail::reflected_value(PredictProgress{reflection::project_record<PredictProgressState>(snapshot)}) == encoded);
 browser::wire::CountingEncoder measure{{.max_bytes = 4096U, .max_items = 4096U, .max_depth = browser::kMaxIntentValueDepth}};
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
TEST_CASE("workflow output destinations have one mutable directory authority", "[controller][browser][reflection][output]") {
 const auto entries = services::file_dialog_catalog().entries();
 for (const std::string_view path : {"workflows.train.output.directory", "workflows.validate.output.directory", "workflows.predict.output.directory", "workflows.export_state.output.directory"}) {
  CAPTURE(path);
  std::size_t matches = 0U;
  VisitSettingsLeaves<contracts::GuiSettingsState>([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& field) {
   if (field.path != path) return;
   ++matches;
   CHECK(field.mutable_leaf);
   CHECK(field.stable_id == application_settings_field_stable_id(path));
  });
  CHECK(matches == 1U);
  const auto dialog = std::ranges::find(entries, path, [](const services::FileDialogDescriptor& entry) { return entry.field_path.view(); });
  REQUIRE(dialog != entries.end());
  CHECK(dialog->stable_id == application_settings_field_stable_id(path));
  CHECK(dialog->mode == contracts::FileDialogMode::OpenFolder);
 }
 for (const std::string_view path : {"workflows.train.request.output_dir", "workflows.validate.request.report_json_path", "workflows.predict.request.output_path"}) {
  CAPTURE(path);
  std::size_t matches = 0U;
  VisitSettingsLeaves<contracts::GuiSettingsState>([&]<class Owner, class Declaration, class Member>(const ApplicationSettingsLeafFact& field) {
   if (field.path != path) return;
   ++matches;
   CHECK_FALSE(field.mutable_leaf);
  });
  CHECK(matches == 1U);
  CHECK(std::ranges::none_of(entries, [&](const services::FileDialogDescriptor& entry) { return entry.field_path.view() == path; }));
 }
}
}  // namespace mmltk::controller::browser
TEST_CASE("Maximum training source retention fits JSON process browser and bootstrap envelopes", "[browser][training][capacity]") {
 namespace r = mmltk::backend::models::rfdetr;
 namespace serial = mmltk::frameworks::serialization;
 r::TrainRequest request;
 request.lanes = r::kMaximumTrainingModels;
 request.use_ema = true;
 // CLEANUP-IGNORE: Telemetry and browser-contract fixtures independently select the maximal periodic model catalog before distinct projections.
 request.lane_configuration.mode = r::TrainLaneMode::PeriodicAveraging;
 r::resize_training_models(request.lane_configuration, r::kMaximumTrainingModels, request.recipe, request.seed);
 r::TrainingProgressDocument document;
 auto& current = document.record;
 current.run_id = std::string(64, 'r');
 current.attempt_id = std::string(64, 'a');
 current.progress.session_id = current.run_id;
 current.progress.epoch = 7;
 current.role = r::TrainingRecordRole::Epoch;
 current.progress.phase = r::TrainingPhase::EpochComplete;
 document.sources.catalog = r::training_source_catalog(request);
 const std::string path(mmltk::frameworks::reflection::kMaximumPathBytes, '\1');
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
  artifact.initialization = artifact.configuration = artifact.content = artifact.sha256 = artifact.validation = std::string(64, 'a');
  current.progress.val.emplace();
  current.progress.val->mask.emplace();
  artifact.evaluation = current.progress.val;
  r::retain_training_source(document.sources, current);
 }
 document.sources.execution.emplace();
 document.sources.selected.emplace();
 auto& selected = *document.sources.selected;
 selected.artifact = *current.progress.artifact;
 selected.artifact.weights = r::EvaluatedWeights::Soup;
 selected.artifact.selection_metric = .5;
 selected.validation = *selected.artifact.evaluation;
 selected.best_individual_metric = .5;
 for (std::uint64_t model = 1; model <= r::kMaximumTrainingModels; ++model) {
  selected.ingredients.push_back({model, std::string(64, 'b'), 1.0 / r::kMaximumTrainingModels});
  document.sources.distributions.push_back({model, 7, 100, 150, 200, 300, 2, 3});
 }
 document.final.emplace();
 document.final->selected = selected;
 current.role = r::TrainingRecordRole::Terminal;
 current.progress.phase = r::TrainingPhase::Error;
 for (std::uint64_t model = 0; model <= r::kMaximumTrainingModels; ++model) {
  current.progress.failure = r::TrainingFailure{current.run_id, model, model + 1, std::string(65536, '\1')};
  r::retain_training_source(document.sources, current);
 }
 REQUIRE_NOTHROW(r::validate_training_sources(document.sources, current));
 std::vector<std::byte> scratch(r::kTrainingProgressWireBytes);
 const serial::wire::Limits limits{.max_bytes = r::kTrainingProgressDocumentBytes, .max_items = 131072, .max_depth = 32};
 const auto json = serial::reflected_json(document, scratch, limits).dump();
 CHECK(json.size() < r::kTrainingProgressDocumentBytes);
 CHECK(json.size() > 6U * 1024U * 1024U);  // Real worst-case JSON escaping, not an ASCII-only fixture.
 const auto decoded = serial::decode_reflected_json<r::TrainingProgressDocument>(json, limits);
 CHECK(decoded.sources == document.sources);
 mmltk::controller::TrainingSnapshot snapshot;
 snapshot.metrics = current;
 snapshot.sources = document.sources;
 const auto measured = serial::measure(snapshot, {.max_bytes = r::kTrainingProgressWireBytes, .max_items = 131072, .max_depth = 32});
 REQUIRE(measured);
 CHECK(*measured < 2U * 1024U * 1024U);  // Leaves the original complete-owner budget for other Training facts.
 mmltk::controller::TrainingProgress progress;
 progress.metrics = current;
 progress.sources = document.sources;
 REQUIRE(serial::measure(progress, {.max_bytes = mmltk::controller::browser::kMaxOutputValueBytes, .max_items = 131072, .max_depth = 32}));
 STATIC_REQUIRE(r::kTrainingProgressWireBytes <= mmltk::controller::browser::kMaxOutputValueBytes);
 STATIC_REQUIRE(serial::reflected_structural_cbor_bytes<std::variant<mmltk::controller::browser::Bootstrap>>(
                 mmltk::controller::browser::ApplicationSchema<mmltk::controller::ApplicationSystems>::BootstrapPayloadBudget()) <= mmltk::controller::browser::kMaxRecordWireBytes);
}
namespace mmltk::controller::browser {
TEST_CASE("Dataset progress projects the canonical revisioned compile state without inspection", "[controller][browser][reflection][dataset]") {
 contracts::ArtifactUiState full;
 full.revision = 19;
 full.generation = 3;
 full.active = true;
 full.progress.phase = contracts::ArtifactCompilePhase::Pixels;
 full.progress.completed = 9;
 full.progress.total = 10;
 full.inspection.detail = "inspection belongs only to full snapshots";
 const contracts::ArtifactCompileState progress = full;
 CHECK(progress == static_cast<const contracts::ArtifactCompileState&>(full));
 const auto event = encode_system_event<&ApplicationSystems::dataset>(DatasetProgress{progress});
 CHECK(event.delivery == contracts::reflection::EventDelivery::LatestState);
 CHECK(event.state_revision == full.revision);
 contracts::ArtifactCompileState roundtrip;
 const auto projected = mmltk::frameworks::serialization::reflected_value(progress);
 REQUIRE(projected);
 const auto decoded = mmltk::frameworks::serialization::decode_into(roundtrip, *projected);
 REQUIRE(decoded);
 CHECK(roundtrip == progress);
 const auto settled = encode_system_event<&ApplicationSystems::dataset>(DatasetChanged{full});
 CHECK(settled.delivery == contracts::reflection::EventDelivery::Critical);
}
}  // namespace mmltk::controller::browser
namespace mmltk::controller::browser {
TEST_CASE("Live policy edits and complete settings fit their independent wire envelopes", "[browser][live][settings][capacity]") {
 namespace live = backend::media::live;
 namespace serial = frameworks::serialization;
 LiveTelemetry frame;
 REQUIRE(serial::measure_transport(frame, {.max_bytes = 4096, .max_items = kMaxOutputValueItems}));
 LiveCatalogPage page{.cursor = {1, 0, 0}, .next = LiveCatalogCursor{1, 0, 16}};
 page.schema.names.resize(16, std::string(backend::data::catalog::kKeypointNameCapacity, 'x'));
 page.schema.skeleton.resize(16);
 page.schema.horizontal_flip.resize(16);
 page.schema.oks_sigmas.resize(16);
 REQUIRE(serial::measure_transport(page, {.max_bytes = 16384, .max_items = kMaxOutputValueItems}));
 live::LiveAssistLayer layer{.id = {1}, .target = live::LiveClassKey{1, {"red"}}, .binding = live::LiveSpatialBinding{live::LiveSource::VideoDevice, {1, 1}, {90, 60}, {0, 0, 90, 60}}};
 layer.recipe.connected = true;
 layer.recipe.color.enabled = true;
 layer.recipe.seeds.resize(backend::imaging::kAssistSeedCapacity);
 live::LiveLayerEdit insert;
 insert.value = layer;
 live::LivePolicyEdit edit{1, live::LiveEditDelivery::Commit, insert};
 const auto request = serial::measure(edit, {.max_bytes = kMaxIntentValueBytes, .max_items = kMaxIntentValueItems});
 REQUIRE(request);
 contracts::SettingsUiState settings;
 settings.settings_state = contracts::default_gui_settings_state();
 auto& configured = settings.settings_state.workflows.live;
 while (configured.policy.layers.size() < live::kLiveLayerCapacity) {
  auto candidate = configured;
  layer.id.value = static_cast<std::uint32_t>(candidate.policy.layers.size() + 1);
  candidate.policy.layers.push_back(layer);
  if (!serial::measure(candidate, contracts::kLiveSettingsPersistenceLimits)) break;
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
 for (std::uint64_t catalog = 1; catalog <= backend::data::catalog::kClassCatalogCapacity; ++catalog)
  names.classes.push_back({{catalog, {std::string(backend::data::catalog::kClassNameCapacity, 'x')}}, .25F});
 CHECK_FALSE(serial::measure(name_heavy.workflows.live, contracts::kLiveSettingsPersistenceLimits));
 CHECK_FALSE(contracts::gui_settings_valid(name_heavy));
 const auto saved = serial::measure(configured, contracts::kLiveSettingsPersistenceLimits);
 REQUIRE(saved);
 REQUIRE(serial::measure_transport(settings, {.max_bytes = contracts::kSettingsUiStateByteBudget, .max_items = kMaxOutputValueItems}));
 Bootstrap bootstrap{};
 bootstrap.schema_fingerprint = application_schema_fingerprint<ApplicationSystems>().words;
 bootstrap.input_epoch = 1;
 ApplicationSchema<ApplicationSystems>::VisitSnapshotDefaults([&]<class Cell, class Value>(const Value& value) {
  auto projected = [&] {
   if constexpr (std::same_as<Value, contracts::SettingsUiState>)
    return application_materializer_detail::reflected_value(settings);
   else
    return application_materializer_detail::reflected_value(value);
  }();
  REQUIRE(projected);
  bootstrap.snapshots.push_back({.system_id = Cell::stable_id, .value = std::move(*projected)});
 });
 wire::ByteBuffer encoded;
 REQUIRE(encode_server_record(ServerRecord{std::move(bootstrap)}, encoded));
 INFO("Complete bootstrap " << encoded.size() << " bytes, named Live settings " << *saved << " bytes, edit " << *request << " bytes");
 CHECK(encoded.size() <= kMaxRecordWireBytes);
}
}  // namespace mmltk::controller::browser
namespace mmltk::controller::browser {
TEST_CASE("Optional deployment controls retain typed member identities and resolve the calibration dialog in each workflow", "[browser][settings][deployment]") {
 namespace rf = backend::models::rfdetr;
 std::vector<std::string> sources, paths, enabled;
 bool has_predict_backend = false;
 VisitSettingsLeaves<contracts::GuiSettingsState>([&]<class Owner, class Declaration, class Member>(const auto& field) {
  if constexpr (std::same_as<Owner, rf::PredictRequest> && std::same_as<Member, std::optional<rf::InferenceArtifactKind>>) {
   CHECK(field.path == "workflows.predict.request.backend");
   CHECK(field.mutable_leaf);
   CHECK(field.stable_id == application_settings_field_stable_id("workflows.predict.request.backend"));
   has_predict_backend = true;
  }
  if constexpr (std::same_as<Owner, rf::OptionalDeploymentRequest> || std::same_as<Owner, rf::DeploymentCalibration>) {
   REQUIRE(field.mutable_leaf);
   REQUIRE(field.stable_id == application_settings_field_stable_id(field.path));
   std::string projected;
   std::size_t optional_parents = 0;
   field.VisitAncestors([&]<class Parent>() {
    projected += frameworks::reflection::materialized_member_name<Parent::pointer>();
    projected += '.';
    if constexpr (contracts::settings_vocabulary::editable_optional_record_v<typename Parent::member_type>) ++optional_parents;
   });
   projected += frameworks::reflection::materialized_member_name<Declaration::pointer>();
   CHECK(projected == field.path);
   CHECK(field.identity.valid());
   if constexpr (std::same_as<Owner, rf::DeploymentCalibration>) {
    CHECK(optional_parents == (field.workflows.allows(contracts::FeatureId::Export) ? 1U : 2U));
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
 ApplicationSchema<ApplicationSystems>::VisitSettingsDefaults(defaults, [&]<class Owner, class Declaration, class Member>(const auto& field, const Member& value) {
  if constexpr (std::same_as<Owner, rf::DeploymentCalibration> && std::same_as<Member, std::filesystem::path>) {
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
  const auto dialog = std::ranges::find(entries, application_settings_field_stable_id(path), &services::FileDialogDescriptor::stable_id);
  REQUIRE(dialog != entries.end());
  CHECK(std::ranges::find(sources, dialog->calibration_source_path.view()) != sources.end());
  CHECK_FALSE(dialog->defer_apply());
 }
}
}  // namespace mmltk::controller::browser
