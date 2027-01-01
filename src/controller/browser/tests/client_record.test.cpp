#include "controller/application_systems.h"
#include "controller/browser/client_record.h"
#include "controller/presentation/abi/workspace_surface_import_abi.h"
#include "controller/presentation/tests/support/workspace_surface_socket_test_utils.hpp"
#include "controller/browser/application_materializer.h"
#include "controller/browser/schema/application_schema.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/integration_control.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/contracts/visual_source.h"
#include "controller/services/file_dialog/file_dialog_catalog.h"
#include "controller/services/file_dialog/file_dialog_system.h"
#include "controller/services/settings/settings_system.h"
#include "controller/subsystems/annotation/annotation_system.h"
#include "controller/subsystems/explore/explore_system.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {
namespace app = mmltk::controller;
namespace ipc = mmltk::controller::presentation::detail::workspace_surface_import;
namespace cbor = mmltk::frameworks::serialization;
}  // namespace

namespace mmltk::controller::browser {
namespace {
void check_decoded_server_record(const wire::ByteBuffer& encoded, const ServerRecord& expected) {
  const auto decoded = decode_server_record(wire::ByteSegments{.first = encoded, .second = {}});
  REQUIRE(decoded);
  CHECK(*decoded == expected);
}

void check_oversized_identities(std::uint64_t& last, std::uint64_t first, auto encode) {
  const auto unique = last;
  for (const auto id : {std::uint64_t{0U}, first, unique}) {
    last = id;
    const auto result = encode();
    REQUIRE_FALSE(result);
    CHECK(result.error().code ==
          (id == unique ? wire::ErrorCode::LimitExceeded : wire::ErrorCode::TypeMismatch));
  }
}

struct ClientFixture final {
  std::string kind;
  wire::ByteBuffer bytes;
};

class FixtureFileDialogSystem final {
public:
  using event_type = std::variant<app::FileDialogFailed>;

  [[= app::contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] app::FileDialogSnapshot
      Open(app::services::FileDialogOpen request) {
    const auto dialog = app::services::file_dialog_catalog().resolve(request);
    if (!dialog)
      throw app::contracts::InvalidIntentError("unknown fixture file dialog");
    opened = request;
    return {
      .generation = 1U,
      .active = true,
      .target = request.target,
      .revision = 1,
      .page = app::services::FileDialogPage{},
    };
  }

  [[= app::contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] app::FileDialogSnapshot
      Browse(app::services::FileDialogBrowse request) {
    browsed = std::move(request);
    return {.generation = browsed.generation,
            .active = true,
            .target = opened.target,
            .revision = browsed.revision + 1,
            .page = app::services::FileDialogPage{}};
  }

  app::services::FileDialogBrowse browsed{};

  [[= app::contracts::reflection::Snapshot{
    65536U}]] [[nodiscard]] app::FileDialogSnapshot snapshot() const {
    return {};
  }

  app::services::FileDialogOpen opened{};
};

class FixtureSettingsSystem final {
public:
  using event_type = std::variant<app::SettingsChanged>;

  [[= app::contracts::reflection::direct::IntentEndpoint{}]]
      [[nodiscard]] app::contracts::SettingsUiState Update(
          app::contracts::SettingsUpdateRequest request) {
    state = app::contracts::default_gui_settings_state();
    const auto applied = app::contracts::apply_gui_settings_values(
        state, std::span<const app::contracts::SettingsValueUpdate>{request.updates});
    if (!applied)
      throw app::contracts::InvalidIntentError("invalid fixture settings update");
    latest = std::move(request);
    return snapshot();
  }

  [[= app::contracts::reflection::Snapshot{app::contracts::kSettingsUiStateByteBudget}]]
      [[nodiscard]] app::contracts::SettingsUiState snapshot() const {
    return {.revision = 1U,
            .settings_state = state,
            .validation_source = app::contracts::resolve_validation_source(state)};
  }

  app::contracts::GuiSettingsState state{};
  app::contracts::SettingsUpdateRequest latest{};
};

class FixtureExploreSystem final {
public:
  using event_type = std::variant<app::ExploreChanged>;

  [[= app::contracts::reflection::direct::InteractionEndpoint{}]] void UpdateViewport(
      app::ExploreViewportUpdate request) {
    latest = request.viewport;
  }

  [[= app::contracts::reflection::Snapshot{
    64U * 1024U}]] [[nodiscard]] app::ExploreSnapshot snapshot() const {
    return {app::control::ExploreSnapshot{.viewport = latest}};
  }

  app::ExploreViewport latest{};
};

class FixtureAnnotationSystem final {
public:
  using event_type = std::variant<app::AnnotationChanged>;

  [[= app::contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] app::AnnotationSnapshot
      Edit(app::AnnotationEditRequest request) {
    if (const auto* category = std::get_if<app::AnnotationCategoryEdit>(&request.edit.value);
        category != nullptr && !category->category.valid())
      throw app::contracts::InvalidIntentError("invalid fixture annotation category");
    alternatives.push_back(request.edit.value.index());
    return {};
  }

  [[= app::contracts::reflection::Snapshot{
    256U * 1024U}]] [[nodiscard]] app::AnnotationSnapshot snapshot() const {
    return {};
  }

  [[= app::contracts::reflection::direct::InteractionEndpoint{}]] void Input(
      app::WorkspaceMouse batch) {
    input = std::move(batch);
  }

  app::WorkspaceMouse input;
  std::vector<std::size_t> alternatives;
};

struct FixtureApplicationSystems final {
  FixtureSettingsSystem* settings = nullptr;
  FixtureFileDialogSystem* file_dialog = nullptr;
  FixtureExploreSystem* explore = nullptr;
  FixtureAnnotationSystem* annotation = nullptr;
};

[[nodiscard]] std::vector<ClientFixture> protocol_client_fixtures() {
  std::ifstream input(MMLTK_PROTOCOL_V17_CLIENT_FIXTURE_PATH);
  REQUIRE(input.good());
  const auto nibble = [](const char value) -> unsigned char {
    if (value >= '0' && value <= '9')
      return static_cast<unsigned char>(value - '0');
    if (value >= 'a' && value <= 'f')
      return static_cast<unsigned char>(value - 'a' + 10);
    throw std::invalid_argument("invalid protocol fixture hex");
  };
  std::vector<ClientFixture> fixtures;
  for (std::string kind, hex; input >> kind >> hex;) {
    REQUIRE(hex.size() % 2U == 0U);
    wire::ByteBuffer bytes;
    bytes.reserve(hex.size() / 2U);
    for (std::size_t index = 0U; index < hex.size(); index += 2U)
      bytes.push_back(static_cast<std::byte>((nibble(hex[index]) << 4U) | nibble(hex[index + 1U])));
    fixtures.push_back({.kind = std::move(kind), .bytes = std::move(bytes)});
  }
  return fixtures;
}

[[nodiscard]] const ClientFixture& fixture_named(const std::vector<ClientFixture>& fixtures,
                                                 const std::string_view name) {
  const auto found = std::ranges::find(fixtures, name, &ClientFixture::kind);
  REQUIRE(found != fixtures.end());
  return *found;
}

[[nodiscard]] Intent decode_intent_fixture(const ClientFixture& fixture) {
  // CLEANUP-IGNORE: Intent and interaction codec paths independently guard decoded variants before accessing different typed contracts.
  const auto record =
      decode_client_record(wire::ByteSegments{.first = fixture.bytes, .second = {}});
  REQUIRE(record);
  REQUIRE(std::holds_alternative<Intent>(*record));
  Intent intent = std::get<Intent>(std::move(*record));
  CHECK(intent.protocol_version == kBrowserProtocolVersion);
  return intent;
}

template <class Endpoint>
[[nodiscard]] typename Endpoint::request_type materialize_intent_fixture(
    const std::vector<ClientFixture>& fixtures, std::string_view name, std::uint64_t correlation) {
  const auto intent = decode_intent_fixture(fixture_named(fixtures, name));
  CHECK(intent.correlation == correlation);
  REQUIRE(intent.endpoint_id == Endpoint::stable_id);
  return application_materializer_detail::materialize_request<ApplicationSchema<ApplicationSystems>,
                                                              Endpoint>(intent.fields);
}

void check_integration_round_trip(const IntegrationControl& source, const bool expected_server,
                                  wire::ByteBuffer& encoded) {
  REQUIRE((expected_server ? encode_server_record(source, encoded)
                           : encode_client_record(source, encoded)));
  const wire::ByteSegments bytes{.first = encoded, .second = {}};
  const auto client_record = decode_client_record(bytes);
  const auto server_record = decode_server_record(bytes);
  CHECK(client_record.has_value() == !expected_server);
  CHECK(server_record.has_value() == expected_server);
  if (client_record)
    CHECK(std::get<IntegrationControl>(*client_record) == source);
  if (server_record)
    CHECK(std::get<IntegrationControl>(*server_record) == source);
  CHECK_FALSE((expected_server ? encode_client_record(source, encoded)
                               : encode_server_record(source, encoded)));
}

template <class Exception>
[[nodiscard]] ApplicationErrorRecord map_exception(Exception exception) {
  try {
    throw std::move(exception);
  } catch (...) {
    return map_current_exception();
  }
}

TEST_CASE("browser client records are one complete canonical CBOR item",
          "[controller][browser][protocol]") {
  const ClientRecord source = Intent{
    .correlation = 7U,
    .endpoint_id = 11U,
    .fields = {{.field_id = 13U, .value = wire::Value(std::uint64_t{17U})}},
  };
  wire::ByteBuffer encoded;
  REQUIRE(encode_client_record(source, encoded));
  const auto decoded = decode_client_record(wire::ByteSegments{.first = encoded, .second = {}});
  REQUIRE(decoded);
  CHECK(*decoded == source);
  const auto second = decode_client_record_view({.second = encoded});
  REQUIRE(second);
  CHECK(std::get<Intent>(*second) == std::get<Intent>(source));
  const auto empty = decode_client_record_view({});
  REQUIRE_FALSE(empty);
  CHECK_FALSE(empty.error().compact);
  encoded.push_back(std::byte{0xf6});
  CHECK_FALSE(decode_client_record(wire::ByteSegments{.first = encoded, .second = {}}));
}

TEST_CASE("integration control retains typed direction and sequence validation",
          "[controller][browser][protocol]") {
  using Kind = contracts::IntegrationControlKind;
  using Sender = contracts::IntegrationSender;
  using Status = contracts::IntegrationReceiptStatus;

  struct Expected {
    Kind kind;
    Sender sender;
    bool requires_generation = false;
    bool allows_index = false;
  };

  // Independent protocol-17 expectations, in ordinal order.
  constexpr auto commands = std::to_array<Expected>({
    {Kind::Advance, Sender::Server},
    {Kind::Settled, Sender::Client},
    {Kind::Failed, Sender::Client},
    {Kind::Progress, Sender::Client},
    {Kind::PressureEntered, Sender::Client},
    {Kind::CapacityArmRequested, Sender::Client},
    {Kind::CapacityArmed, Sender::Server},
    {Kind::CapacityCompletionReleased, Sender::Server},
    {Kind::VisibleReadArmRequested, Sender::Client, false, true},
    {Kind::VisibleReadArmed, Sender::Server},
    {Kind::VisibleReadHeld, Sender::Server, true, true},
    {Kind::VisibleReadReleaseRequested, Sender::Client, true, true},
    {Kind::GalleryReadCompletionHeld, Sender::Server, true, true},
    {Kind::ArtifactMutationRequested, Sender::Client, false, true},
    {Kind::ArtifactMutationReady, Sender::Server, false, true},
    {Kind::FailureContextRequested, Sender::Server},
  });
  STATIC_REQUIRE(commands.size() == frameworks::reflection::enum_entries<Kind>().size());
  wire::ByteBuffer encoded;
  for (std::size_t ordinal = 0; ordinal < commands.size(); ++ordinal) {
    CAPTURE(ordinal);
    const auto [kind, sender, requires_generation, allows_index] = commands[ordinal];
    CHECK(static_cast<std::size_t>(kind) == ordinal);
    const bool server = sender == Sender::Server;
    const IntegrationControl source{.receipt = {.kind = kind,
                                                .sequence = 3U,
                                                .failureline = kind == Kind::Failed ? 123U : 0U,
                                                .read_generation = requires_generation ? 7U : 0U}};
    check_integration_round_trip(source, server, encoded);
    const auto invalid = [&](const IntegrationControl& control) {
      CHECK(classify_integration_receipt(control.receipt, sender) == Status::Invalid);
      CHECK(
          classify_integration_receipt(control.receipt, server ? Sender::Client : Sender::Server) ==
          Status::WrongDirection);
      CHECK_FALSE(encode_client_record(control, encoded));
      CHECK_FALSE(encode_server_record(control, encoded));
    };
    auto changed = source;
    changed.receipt.sequence = 0U;
    invalid(changed);
    changed = source;
    changed.receipt.read_generation = requires_generation ? 0U : 7U;
    invalid(changed);
    changed = source;
    changed.receipt.failureline = kind == Kind::Failed ? 0U : 123U;
    invalid(changed);
    if (kind != Kind::Failed) {
      changed = source;
      changed.receipt.failure = "Protocol: invalid frame";
      invalid(changed);
    }
    changed = source;
    changed.receipt.compiled_index = 9U;
    if (allows_index)
      check_integration_round_trip(changed, server, encoded);
    else
      invalid(changed);
    changed = source;
    changed.receipt.progress = 5U;
    if (server)
      invalid(changed);
    else
      check_integration_round_trip(changed, false, encoded);
  }
  const IntegrationControl unknown{.receipt = {.kind = static_cast<Kind>(255), .sequence = 1U}};
  for (const auto sender : {Sender::Server, Sender::Client})
    CHECK(classify_integration_receipt(unknown.receipt, sender) == Status::Invalid);
  CHECK_FALSE(encode_client_record(unknown, encoded));
  CHECK_FALSE(encode_server_record(unknown, encoded));
}

TEST_CASE("integration failure text has a bounded failed-only canonical payload",
          "[controller][browser][protocol]") {
  using namespace mmltk::controller::contracts;
  STATIC_REQUIRE(kIntegrationFailureMaxBytes == 4096U);
  for (const auto size : {0U, 1U, static_cast<unsigned>(kIntegrationFailureMaxBytes)}) {
    IntegrationControl source{.receipt = {.kind = IntegrationControlKind::Failed,
                                          .sequence = 3U,
                                          .progress = 7U,
                                          .failureline = 123U,
                                          .failure = std::string(size, 'x')}};
    wire::ByteBuffer encoded;
    check_integration_round_trip(source, false, encoded);
    source.receipt.failure.assign(kIntegrationFailureMaxBytes + 1U, 'x');
    CHECK_FALSE(encode_client_record(ClientRecord{source}, encoded));
    source.receipt.failure = "missing source line";
    source.receipt.failureline = 0U;
    CHECK_FALSE(encode_client_record(ClientRecord{source}, encoded));
  }
}

TEST_CASE("Rust Protocol-17 client fixtures are accepted by native codec",
          "[controller][browser][protocol][interop]") {
  STATIC_REQUIRE(kBrowserProtocolVersion == 17U);
  const auto fixtures = protocol_client_fixtures();
  constexpr auto annotation_alternatives = std::variant_size_v<decltype(AnnotationEdit::value)>;
  REQUIRE(std::ranges::count_if(fixtures, [](const auto& fixture) {
            return !fixture.kind.starts_with("IntegrationControl:");
          }) == 10U + annotation_alternatives);
  for (const auto* name : {"IntegrationControl:capacity", "IntegrationControl:visible-arm",
                           "IntegrationControl:visible-release"}) {
    const auto decoded =
        decode_client_record({.first = fixture_named(fixtures, name).bytes, .second = {}});
    // CLEANUP-IGNORE: Each decoded protocol alternative is explicitly checked before dereferencing its distinct fixture-specific receipt fields.
    REQUIRE(decoded);
    const auto* receipt = std::get_if<IntegrationControl>(&*decoded);
    REQUIRE(receipt);
    CHECK(receipt->receipt.compiled_index == 0U);
    CHECK(receipt->receipt.read_generation ==
          (std::string_view{name}.ends_with("release") ? 7U : 0U));
  }
  const auto& control_fixture = fixture_named(fixtures, "IntegrationControl");
  const auto control =
      decode_client_record(wire::ByteSegments{.first = control_fixture.bytes, .second = {}});
  // CLEANUP-IGNORE: Each decoded protocol alternative is explicitly checked before dereferencing its distinct fixture-specific receipt fields.
  REQUIRE(control);
  const auto* receipt = std::get_if<IntegrationControl>(&*control);
  REQUIRE(receipt);
  CHECK(receipt->receipt.kind == app::contracts::IntegrationControlKind::Settled);
  CHECK(receipt->receipt.sequence == 1U);
  const auto& dialog_fixture = fixture_named(fixtures, "Intent:file_dialog.Open");
  const auto& model_dialog_fixture =
      fixture_named(fixtures, "Intent:file_dialog.Open.model_artifact");
  const auto& settings_fixture = fixture_named(fixtures, "Intent:settings.Update");
  const auto& interaction_fixture = fixture_named(fixtures, "Interaction:explore.UpdateViewport");
  const auto& batch_fixture = fixture_named(fixtures, "Interaction:annotation.Input");
  const Intent intent = decode_intent_fixture(dialog_fixture);
  CHECK(intent.correlation == 17U);
  CHECK(intent.endpoint_id == application_stable_id("file_dialog", "Open"));
  REQUIRE(intent.fields.size() == 1U);
  FixtureFileDialogSystem file_dialog;
  FixtureSettingsSystem settings;
  FixtureExploreSystem explore;
  FixtureAnnotationSystem annotation;
  FixtureApplicationSystems systems{
    .settings = &settings,
    .file_dialog = &file_dialog,
    .explore = &explore,
    .annotation = &annotation,
  };
  const auto reply = dispatch_intent(systems, intent);
  CHECK(reply.result.has_value());
  CHECK_FALSE(reply.error.has_value());
  REQUIRE(app::services::file_dialog_stable_id(file_dialog.opened.target) != 0U);
  CHECK(
      std::holds_alternative<app::services::SettingsFieldTarget>(file_dialog.opened.target.value));
  REQUIRE(app::services::file_dialog_catalog().resolve(file_dialog.opened));
  const Intent browse = decode_intent_fixture(fixture_named(fixtures, "Intent:file_dialog.Browse"));
  REQUIRE(dispatch_intent(systems, browse).result);
  CHECK(file_dialog.browsed.generation == 1);
  CHECK(file_dialog.browsed.revision == 2);
  CHECK(file_dialog.browsed.action == app::services::FileDialogAction::Navigate);
  CHECK(file_dialog.browsed.path == "folder/資料");
  const Intent model_intent = decode_intent_fixture(model_dialog_fixture);
  CHECK(model_intent.correlation == 23U);
  CHECK(model_intent.endpoint_id == application_stable_id("file_dialog", "Open"));
  REQUIRE(model_intent.fields.size() == 1U);
  const auto model_reply = dispatch_intent(systems, model_intent);
  REQUIRE(model_reply.result.has_value());
  CHECK_FALSE(model_reply.error.has_value());
  REQUIRE(
      std::holds_alternative<app::services::ModelArtifactTarget>(file_dialog.opened.target.value));
  const auto& model_target =
      std::get<app::services::ModelArtifactTarget>(file_dialog.opened.target.value);
  const auto& expected_model = app::contracts::kModelSelectionCompatibility.front();
  CHECK(model_target.stable_id ==
        contracts::settings_field_stable_id(expected_model.artifact_field_path));
  CHECK(model_target.workflow == expected_model.workflow);
  CHECK(model_target.input == expected_model.input);
  REQUIRE(app::services::file_dialog_catalog().resolve(file_dialog.opened));
  const Intent settings_intent = decode_intent_fixture(settings_fixture);
  CHECK(settings_intent.correlation == 19U);
  CHECK(settings_intent.endpoint_id == application_stable_id("settings", "Update"));
  const auto settings_reply = dispatch_intent(systems, settings_intent);
  REQUIRE(settings_reply.result.has_value());
  CHECK_FALSE(settings_reply.error.has_value());
  REQUIRE(settings.latest.updates.size() == 1U);
  auto malformed = settings_intent;
  const auto updates_id = application_field_stable_id(malformed.endpoint_id, "updates");
  const auto updates = std::ranges::find(malformed.fields, updates_id, &IntentField::field_id);
  REQUIRE(updates != malformed.fields.end());
  auto& edits = std::get<wire::Value::Array>(updates->value.storage);
  REQUIRE(edits.size() == 1U);
  edits.front() = wire::Value(wire::Value::Object{});
  const auto refused = dispatch_intent(systems, malformed);
  REQUIRE(refused.error);
  CHECK(refused.error->detail == "intent fields do not satisfy the reflected request declaration");
  CHECK(refused.correlation == 19U);
  // CLEANUP-IGNORE: Settings and file-dialog fixtures prove separate generated endpoints and native dispatch paths.
  CHECK(app::contracts::gui_settings_valid(settings.state));
  namespace live = backend::media::live;
  namespace imaging = backend::imaging;
  using LiveEndpoint =
      ReflectedEndpoint<ReflectedSystem<ApplicationSystems, ^^ApplicationSystems::live>,
                        ^^LiveSystem::EditPolicy>;
  using MaskEndpoint =
      ReflectedEndpoint<ReflectedSystem<ApplicationSystems, ^^ApplicationSystems::annotation>,
                        ^^AnnotationSystem::Edit>;
  const auto authored =
      materialize_intent_fixture<MaskEndpoint>(fixtures, "Intent:annotation.Edit.12", 112);
  const auto* ranges = std::get_if<AnnotationMaskColorsEdit>(&authored.edit.value);
  REQUIRE(ranges);
  const contracts::AnnotationColorRange supported{.center = {10, 0.11F, 0.12F},
                                                  .minus = {20, 0.21F, 0.22F},
                                                  .plus = {30, 0.31F, 0.32F},
                                                  .sampling = true};
  const contracts::AnnotationColorRange unsupported{.center = {40, 0.41F, 0.42F},
                                                    .minus = {50, 0.51F, 0.52F},
                                                    .plus = {60, 0.61F, 0.62F},
                                                    .sampling = false};
  CHECK(ranges->sup == supported);
  CHECK(ranges->nosup == unsupported);
  const auto mask_edit =
      materialize_intent_fixture<MaskEndpoint>(fixtures, "Intent:annotation.Edit.invalid-hue", 149);
  const auto* colors = std::get_if<AnnotationMaskColorsEdit>(&mask_edit.edit.value);
  REQUIRE(colors);
  CHECK(colors->sup.center.hue == 361.F);
  CHECK_FALSE(colors->sup.valid());
  const auto invalid =
      materialize_intent_fixture<LiveEndpoint>(fixtures, "Intent:live.EditPolicy.invalid-hue", 29);
  const auto* invalid_layer = std::get_if<live::LiveLayerEdit>(&invalid.mutation);
  REQUIRE(invalid_layer);
  REQUIRE(invalid_layer->value);
  CHECK(invalid_layer->value->recipe.color.swatch.hue == 361.F);
  const live::LiveDetectionPolicy installed{.gain = 4};
  auto policy = installed;
  CHECK_FALSE(contracts::apply_live_policy_edit(policy, invalid.mutation));
  CHECK(policy == installed);
  const auto policy_edit =
      materialize_intent_fixture<LiveEndpoint>(fixtures, "Intent:live.EditPolicy", 29);
  CHECK(policy_edit.version == 7);
  CHECK(policy_edit.delivery == live::LiveEditDelivery::Commit);
  const auto* insert = std::get_if<live::LiveLayerEdit>(&policy_edit.mutation);
  REQUIRE(insert);
  CHECK(insert->operation == live::LiveListOperation::Insert);
  CHECK(insert->index == 0);
  live::LiveAssistLayer expected{
    .id = {17},
    .target = live::LiveClassKey{8, {"red"}},
    .binding =
        live::LiveSpatialBinding{live::LiveSource::Screen, {9, 3}, {400, 300}, {25, 60, 120, 90}}};
  expected.recipe.color.enabled = true;
  expected.recipe.color.swatch.hue = 359;
  expected.recipe.edge.algorithm = imaging::AssistEdgeAlgorithm::Sobel;
  expected.recipe.edge.kernel = 5;
  expected.recipe.connected = true;
  expected.recipe.seeds = {{imaging::AssistSeedOperation::Add, 6, 14},
                           {imaging::AssistSeedOperation::Subtract, 11, 18}};
  REQUIRE(contracts::apply_live_policy_edit(policy, policy_edit.mutation));
  CHECK(policy.layers == std::vector{expected});
  // CLEANUP-IGNORE: Intent and interaction codec paths independently guard decoded variants before accessing different typed contracts.
  const auto interaction_record =
      decode_client_record(wire::ByteSegments{.first = interaction_fixture.bytes, .second = {}});
  REQUIRE(interaction_record);
  REQUIRE(std::holds_alternative<Interaction>(*interaction_record));
  const Interaction& interaction = std::get<Interaction>(*interaction_record);
  CHECK(interaction.endpoint_id == application_stable_id("explore", "UpdateViewport"));
  ExploreViewportUpdate decoded_interaction{};
  REQUIRE(cbor::decode_compact_into(decoded_interaction, {.first = interaction.value},
                                    {.max_bytes = kMaxIntentValueBytes,
                                     .max_items = kMaxIntentValueItems,
                                     .max_depth = kMaxIntentValueDepth}));
  CHECK(decoded_interaction.viewport.first_row == 0U);
  CHECK(decoded_interaction.viewport.row_count == 1U);
  CHECK(decoded_interaction.viewport.columns == 1U);
  CHECK(decoded_interaction.viewport.valid());
  const auto batch_view = decode_client_record_view({.first = batch_fixture.bytes});
  REQUIRE(batch_view);
  CHECK(dispatch_interaction(systems, std::get<InteractionView>(*batch_view)).disposition ==
        InteractionDispatchDisposition::Accepted);
  REQUIRE(annotation.input.point);
  CHECK(annotation.input.point->x == 1.25F);
  CHECK(annotation.input.point->y == 2.5F);
  CHECK(annotation.input.document_epoch == 1U);
  CHECK(annotation.input.kind == WorkspaceMouseKind::Motion);
  CHECK(annotation.input.wheel_unit == WorkspaceWheelUnit::Pixels);
  const auto mouse_owned = decode_client_record({.first = batch_fixture.bytes});
  REQUIRE(mouse_owned);
  auto malformed_mouse = std::get<Interaction>(*mouse_owned);
  malformed_mouse.value.push_back(std::byte{0xf6});
  CHECK(dispatch_interaction(systems, malformed_mouse).disposition ==
        InteractionDispatchDisposition::ProtocolInvalid);
  // The numeric envelope accepts every segmented boundary, rejects obsolete
  // named records, and never tolerates truncation, unknown opcodes or trailing bytes.
  wire::ByteBuffer projected;
  REQUIRE(encode_client_record(interaction, projected));
  for (std::size_t split = 0U; split <= projected.size(); ++split) {
    const auto bytes = std::span<const std::byte>(projected);
    const wire::ByteSegments segments{bytes.first(split), bytes.subspan(split)};
    const auto borrowed = decode_client_record_view(segments);
    REQUIRE(borrowed);
    const auto& view = std::get<InteractionView>(*borrowed);
    CHECK(view.Get<&Interaction::endpoint_id>() == interaction.endpoint_id);
    const auto payload = view.Get<&Interaction::value>();
    REQUIRE(payload.size() == interaction.value.size());
    const auto offset = bytes.size() - payload.size();
    if (!payload.first.empty())
      CHECK(payload.first.data() == bytes.data() + offset);
    if (!payload.second.empty())
      CHECK(payload.second.data() == bytes.data() + std::max(split, offset));
    const auto owned = decode_client_record(segments);
    REQUIRE(owned);
    CHECK(std::get<Interaction>(*owned) == interaction);
  }
  const auto reject = [](wire::ByteView bytes, bool compact) {
    const auto view = decode_client_record_view({.second = bytes});
    REQUIRE_FALSE(view);
    CHECK(view.error().compact == compact);
    const auto owned = decode_client_record({.first = bytes});
    REQUIRE_FALSE(owned);
    CHECK(owned.error().code == view.error().code);
  };
  for (std::size_t size = 0U; size < projected.size(); ++size)
    reject(wire::ByteView(projected).first(size), size != 0U);
  auto trailing = projected;
  trailing.push_back(std::byte{0xf6});
  reject(trailing, true);
  auto unknown = projected;
  unknown[1] = std::byte{0x17};
  reject(unknown, true);
  unknown[0] = std::byte{0x81};
  reject(unknown, true);
  REQUIRE(cbor::encode(ClientRecord{interaction}, projected,
                       {.max_bytes = kMaxRecordWireBytes,
                        .max_items = kMaxIntentValueItems,
                        .max_depth = kMaxIntentValueDepth}));
  reject(projected, false);
  auto exact = interaction;
  exact.value.resize(kMaxIntentValueBytes);
  REQUIRE(encode_client_record(exact, projected));
  REQUIRE(decode_client_record_view({.second = projected}));
  exact.value.push_back(std::byte{0});
  CHECK_FALSE(encode_client_record(exact, projected));
  const auto accepted_interaction = dispatch_interaction(systems, interaction);
  CHECK(accepted_interaction.disposition == InteractionDispatchDisposition::Accepted);
  CHECK_FALSE(accepted_interaction.error.has_value());
  CHECK(explore.latest.extent.width == 64U);
  CHECK(explore.latest.extent.height == 64U);
  const auto malformed_interaction = dispatch_interaction(
      systems, Interaction{.endpoint_id = interaction.endpoint_id, .value = {std::byte{0xf6}}});
  CHECK(malformed_interaction.disposition == InteractionDispatchDisposition::ProtocolInvalid);
  systems.explore = nullptr;
  const auto unavailable_interaction = dispatch_interaction(systems, interaction);
  CHECK(unavailable_interaction.disposition == InteractionDispatchDisposition::ApplicationRejected);
  REQUIRE(unavailable_interaction.error.has_value());
  CHECK(unavailable_interaction.error->category ==
        app::contracts::ApplicationErrorCategory::Unavailable);
  systems.explore = &explore;
  for (std::size_t alternative = 0U; alternative != annotation_alternatives; ++alternative) {
    const std::string name = "Intent:annotation.Edit." + std::to_string(alternative);
    const auto& fixture = fixture_named(fixtures, name);
    const auto edit = decode_intent_fixture(fixture);
    CHECK(edit.correlation == 100U + alternative);
    CHECK(edit.endpoint_id == application_stable_id("annotation", "Edit"));
    const auto edit_reply = dispatch_intent(systems, edit);
    REQUIRE(edit_reply.result.has_value());
    CHECK_FALSE(edit_reply.error.has_value());
  }
  REQUIRE(annotation.alternatives.size() == annotation_alternatives);
  for (std::size_t alternative = 0U; alternative != annotation.alternatives.size(); ++alternative)
    // CLEANUP-IGNORE: Exhaustive annotation alternatives and renderer observations are independent protocol
    // evidence.
    CHECK(annotation.alternatives[alternative] == alternative);
}

TEST_CASE("browser server records preserve reply and event error vocabulary",
          "[controller][browser][protocol]") {
  const ServerRecord failed = IntentReply{
    .correlation = 23U,
    .result = {},
    .error =
        ApplicationErrorRecord{
          .category = app::contracts::ApplicationErrorCategory::Busy,
          .detail = "operation already active",
        },
  };
  wire::ByteBuffer encoded;
  REQUIRE(encode_server_record(failed, encoded));
  check_decoded_server_record(encoded, failed);
  auto reply = std::get<IntentReply>(failed);
  reply.result = wire::Value(wire::Value::Object{});
  CHECK_FALSE(encode_server_record(reply, encoded));
  reply.error.reset();
  REQUIRE(encode_server_record(reply, encoded));
  check_decoded_server_record(encoded, reply);
  reply.result.reset();
  CHECK_FALSE(encode_server_record(reply, encoded));
  for (const auto delivery : {app::contracts::reflection::EventDelivery::Transient,
                              app::contracts::reflection::EventDelivery::Critical,
                              app::contracts::reflection::EventDelivery::LatestState}) {
    const ServerRecord event = SystemEvent{
      .system_id = 29U,
      .event_id = 31U,
      .delivery = delivery,
      .state_revision = 3U,
      .value = wire::Value(wire::Value::Object{{"progress", wire::Value(std::uint64_t{3U})}}),
    };
    REQUIRE(encode_server_record(event, encoded));
    check_decoded_server_record(encoded, event);
  }
}

TEST_CASE("consumed server records retain empty and large nested leaf ownership",
          "[controller][browser][protocol][limits]") {
  for (const std::size_t size : {0U, 65535U, 65536U, 65537U}) {
    const wire::Value payload(wire::Value::Object{
      {"nested",
       wire::Value(wire::Value::Array{wire::Value(std::string(size, 'x')),
                                      wire::Value(wire::ByteBuffer(size, std::byte{0xa5}))})}});
    for (const ServerRecord& source : std::array<ServerRecord, 3U>{
           SystemEvent{.system_id = 1U, .event_id = 2U, .state_revision = 7U, .value = payload},
           Bootstrap{.schema_fingerprint = {11U, 13U},
                     .input_epoch = 1U,
                     .snapshots = {{.system_id = 1U, .value = payload}}},
           IntentReply{.correlation = 9U, .result = payload}}) {
      auto owned = source;
      wire::ByteBuffer expected;
      REQUIRE(encode_server_record(source, expected));
      wire::ByteBuffer encoded;
      std::visit(
          [&](auto& record) {
            REQUIRE(encode_server_record(ServerRecord{std::move(record)}, encoded));
          },
          owned);
      CHECK(encoded == expected);
      for (const std::size_t split :
           std::array<std::size_t, 3U>{0U, encoded.size() / 2U, encoded.size()}) {
        const auto decoded = decode_server_record(
            {std::span(encoded).first(split), std::span(encoded).subspan(split)});
        REQUIRE(decoded);
        CHECK(*decoded == source);
      }
      wire::ByteBuffer reused(65536U, std::byte{0xcc});
      REQUIRE(encode_server_record(source, reused));
      CHECK(reused == expected);
    }
  }
}

TEST_CASE("complete server records preserve exact 64 KiB neighboring extents",
          "[controller][browser][protocol][limits]") {
  for (const std::size_t target : {65535U, 65536U, 65537U}) {
    const auto payload = [](std::size_t text_size) {
      return wire::Value(wire::Value::Object{
        {"nested",
         wire::Value(wire::Value::Array{wire::Value(std::string(text_size, 'x')),
                                        wire::Value(wire::ByteBuffer(31U, std::byte{0xa5}))})}});
    };
    for (ServerRecord source : std::array<ServerRecord, 3U>{
           SystemEvent{
             .system_id = 1U, .event_id = 2U, .state_revision = 7U, .value = payload(32768U)},
           Bootstrap{.schema_fingerprint = {11U, 13U},
                     .input_epoch = 1U,
                     .snapshots = {{.system_id = 1U, .value = payload(32768U)}}},
           IntentReply{.correlation = 9U, .result = payload(32768U)}}) {
      wire::ByteBuffer expected;
      REQUIRE(encode_server_record(source, expected));
      REQUIRE(expected.size() < target);
      const auto text_size = 32768U + target - expected.size();
      // Both text lengths retain the same canonical CBOR length-head width.
      REQUIRE(text_size <= 65535U);
      std::visit(
          [&]<class Record>(Record& record) {
            if constexpr (std::is_same_v<Record, SystemEvent>)
              record.value = payload(text_size);
            else if constexpr (std::is_same_v<Record, Bootstrap>)
              record.snapshots.front().value = payload(text_size);
            else if constexpr (std::is_same_v<Record, IntentReply>)
              record.result = payload(text_size);
          },
          source);
      REQUIRE(encode_server_record(source, expected));
      REQUIRE(expected.size() == target);
      auto owned = source;
      wire::ByteBuffer encoded;
      std::visit(
          [&](auto& record) {
            REQUIRE(encode_server_record(ServerRecord{std::move(record)}, encoded));
          },
          owned);
      REQUIRE(encoded.size() == target);
      CHECK(encoded == expected);
      const auto decoded = decode_server_record({encoded, {}});
      REQUIRE(decoded);
      CHECK(*decoded == source);
    }
  }
}

TEST_CASE("output records admit bounded scene collections and complete bootstrap payloads",
          "[controller][browser][protocol][limits]") {
  wire::ByteBuffer encoded;
  wire::Value::Array objects(4096U, wire::Value(std::uint64_t{1U}));
  const ServerRecord event =
      SystemEvent{.system_id = 1U,
                  .event_id = 2U,
                  .delivery = app::contracts::reflection::EventDelivery::LatestState,
                  .state_revision = 1U,
                  .value = wire::Value(std::move(objects))};
  REQUIRE(encode_server_record(event, encoded));
  const auto event_payload_bytes =
      cbor::measure(std::get<SystemEvent>(event).value, {.max_bytes = kMaxOutputValueBytes,
                                                         .max_items = kMaxOutputValueItems,
                                                         .max_depth = kMaxIntentValueDepth});
  REQUIRE(event_payload_bytes);
  CHECK(encoded.size() <=
        cbor::reflected_structural_cbor_bytes<std::variant<SystemEvent>>(*event_payload_bytes));
  check_decoded_server_record(encoded, event);
  const wire::Value payload(std::string(kMaxOutputValueBytes, 'x'));
  const ServerRecord bootstrap = Bootstrap{
    .schema_fingerprint = {11U, 13U},
    .input_epoch = 1U,
    .snapshots = {{.system_id = 1U, .value = payload}, {.system_id = 2U, .value = payload}}};
  REQUIRE(encode_server_record(bootstrap, encoded));
  CHECK(encoded.size() > kMaxOutputValueBytes * 2U);
  CHECK(encoded.size() <= kMaxRecordWireBytes);
  const auto snapshot_bytes = cbor::measure(payload, {.max_bytes = kMaxRecordWireBytes,
                                                      .max_items = kMaxOutputValueItems,
                                                      .max_depth = kMaxIntentValueDepth});
  REQUIRE(snapshot_bytes);
  CHECK(encoded.size() <=
        cbor::reflected_structural_cbor_bytes<std::variant<Bootstrap>>(2U * *snapshot_bytes));
  REQUIRE(decode_server_record(wire::ByteSegments{.first = encoded, .second = {}}));
  const ServerRecord oversized =
      SystemEvent{.system_id = 1U,
                  .event_id = 2U,
                  .value = wire::Value(std::string(kMaxOutputValueBytes + 1U, 'x'))};
  CHECK_FALSE(encode_server_record(oversized, encoded));
  const ClientRecord oversized_input =
      Interaction{.endpoint_id = 2U, .value = wire::ByteBuffer(kMaxIntentValueBytes + 1U)};
  CHECK_FALSE(encode_client_record(oversized_input, encoded));
}

TEST_CASE("materialized Annotation categories retain native fixed text validation") {
  FixtureAnnotationSystem annotation;
  FixtureApplicationSystems systems{.annotation = &annotation};
  const auto intent = [](app::contracts::AnnotationText category) {
    const app::AnnotationEditRequest request{
      .edit = {.value = app::AnnotationCategoryEdit{std::move(category)}},
    };
    auto encoded = cbor::reflected_value(request);
    REQUIRE(encoded);
    auto object = std::get<wire::Value::Object>(std::move(encoded->storage));
    REQUIRE(object.size() == 1U);
    return Intent{
      .correlation = 1U,
      .endpoint_id = application_stable_id("annotation", "Edit"),
      .fields = {{
        .field_id =
            application_field_stable_id(application_stable_id("annotation", "Edit"), "edit"),
        .value = std::move(object.front().second),
      }},
    };
  };
  const auto rejected = [&systems, &intent](app::contracts::AnnotationText category) {
    const auto reply = dispatch_intent(systems, intent(std::move(category)));
    REQUIRE(reply.error);
    CHECK(reply.error->category == app::contracts::ApplicationErrorCategory::InvalidIntent);
  };
  rejected({});
  auto over_capacity = app::contracts::AnnotationText::From("x");
  over_capacity.size = static_cast<std::uint8_t>(over_capacity.bytes.size() + 1U);
  rejected(over_capacity);
  auto control = app::contracts::AnnotationText{};
  control.bytes[0] = '\n';
  control.size = 1U;
  rejected(control);
  auto nonzero_tail = app::contracts::AnnotationText::From("x");
  nonzero_tail.bytes[1] = 'y';
  rejected(nonzero_tail);
  const auto accepted =
      dispatch_intent(systems, intent(app::contracts::AnnotationText::From("category")));
  CHECK_FALSE(accepted.error);
  REQUIRE(accepted.result);
}

TEST_CASE("Bootstrap uses the compact protocol-17 fingerprint and bounded snapshots",
          "[controller][browser][protocol][limits]") {
  STATIC_REQUIRE(
      kMaxRecordWireBytes >=
      cbor::reflected_structural_cbor_bytes<std::variant<SystemEvent>>(kMaxOutputValueBytes));
  STATIC_REQUIRE(cbor::reflected_cbor_member_count<SystemEvent>() == 6U);
  STATIC_REQUIRE(cbor::reflected_structural_cbor_bytes<std::variant<Bootstrap>>() == 954U);
  STATIC_REQUIRE(kMaxOutputValueBytes == 8388608U);
  STATIC_REQUIRE(kMaxRecordWireBytes == 33554432U);
  STATIC_REQUIRE(kMaxIntentValueBytes == 65536U);
  STATIC_REQUIRE(kMaxIntentValueItems == 1024U);
  STATIC_REQUIRE(kMaxIntentValueDepth == 64U);
  STATIC_REQUIRE(kMaxSnapshotCount == 32U);
  STATIC_REQUIRE(kMaxIntentFields == 64U);
  STATIC_REQUIRE(kMaxErrorDetailBytes == 512U);
  const ServerRecord bootstrap = Bootstrap{
    .schema_fingerprint = {11U, 13U},
    .input_epoch = 1U,
    .snapshots = {},
  };
  wire::ByteBuffer encoded;
  REQUIRE(encode_server_record(bootstrap, encoded));
  REQUIRE(decode_server_record(wire::ByteSegments{.first = encoded, .second = {}}));
  auto zero_epoch = std::get<Bootstrap>(bootstrap);
  zero_epoch.input_epoch = 0U;
  CHECK_FALSE(encode_server_record(ServerRecord{zero_epoch}, encoded));
  for (const ServerRecord& record : std::array<ServerRecord, 2U>{
         InteractionRejected{.endpoint_id = 7U, .error = {.detail = "input unavailable"}},
         InteractionRejected{
           .endpoint_id = 1U,
           .error = {.category = app::contracts::ApplicationErrorCategory::Unavailable,
                     .detail = "unavailable"}}}) {
    // CLEANUP-IGNORE: Interaction rejection round trips are independent wire-variant oracles, not a second codec implementation.
    REQUIRE(encode_server_record(record, encoded));
    check_decoded_server_record(encoded, record);
  }
  std::vector<SystemSnapshot> too_many_snapshots;
  too_many_snapshots.reserve(kMaxSnapshotCount + 1U);
  for (std::size_t index = 0U; index <= kMaxSnapshotCount; ++index)
    too_many_snapshots.push_back({.system_id = index + 1U, .value = wire::Value{}});
  Bootstrap boundary{.schema_fingerprint = {11U, 13U},
                     .input_epoch = 1U,
                     .snapshots = std::move(too_many_snapshots)};
  check_oversized_identities(boundary.snapshots.back().system_id,
                             boundary.snapshots.front().system_id,
                             [&] { return encode_server_record(boundary, encoded); });
  boundary.snapshots.pop_back();
  REQUIRE(encode_server_record(boundary, encoded));
  check_decoded_server_record(encoded, boundary);
  boundary.snapshots.back().system_id = boundary.snapshots.front().system_id;
  const auto duplicate = encode_server_record(boundary, encoded);
  REQUIRE_FALSE(duplicate);
  CHECK(duplicate.error().code == wire::ErrorCode::TypeMismatch);
  CHECK_FALSE(
      encode_server_record(ServerRecord{Bootstrap{
                             .schema_fingerprint = {11U, 13U},
                             .input_epoch = 1U,
                             .snapshots = {{
                               .system_id = 1U,
                               .value = wire::Value(std::string(kMaxOutputValueBytes + 1U, 'x')),
                             }},
                           }},
                           encoded));
  REQUIRE(encode_server_record(bootstrap, encoded));
  encoded.push_back(std::byte{0xf6});
  CHECK_FALSE(decode_server_record(wire::ByteSegments{.first = encoded, .second = {}}));
  const wire::ByteBuffer malformed{std::byte{0xbf}};
  CHECK_FALSE(decode_server_record(wire::ByteSegments{.first = malformed, .second = {}}));
}

TEST_CASE("browser records reject duplicate identities and invalid renderer observations",
          "[controller][browser][protocol]") {
  wire::ByteBuffer encoded;
  Intent full{.correlation = 1U, .endpoint_id = 29U, .fields = {}};
  for (std::size_t index = kMaxIntentFields; index > 0; --index)
    full.fields.push_back({.field_id = index});
  full.fields.front().value = wire::Value(std::string(kMaxIntentValueBytes, 'x'));
  REQUIRE(encode_client_record(full, encoded));
  auto exact = decode_client_record({.first = encoded});
  REQUIRE(exact);
  CHECK(std::get<Intent>(*exact) == full);
  const auto refuse = [&](wire::ErrorCode code) {
    const auto result = encode_client_record(full, encoded);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == code);
  };
  full.fields.push_back({.field_id = kMaxIntentFields + 1U});
  check_oversized_identities(full.fields.back().field_id, full.fields.front().field_id,
                             [&] { return encode_client_record(full, encoded); });
  full.fields.pop_back();
  std::get<std::string>(full.fields.front().value.storage).push_back('x');
  refuse(wire::ErrorCode::LimitExceeded);
  full.fields.front().value = wire::Value{};
  for (std::uint64_t id : {0U, 2U}) {
    full.fields.front().field_id = id;
    refuse(wire::ErrorCode::TypeMismatch);
  }
  CHECK_FALSE(encode_client_record(ClientRecord{Intent{
                                     .correlation = 1U,
                                     .endpoint_id = 2U,
                                     .fields =
                                         {
                                           {.field_id = 3U, .value = wire::Value{}},
                                           {.field_id = 3U, .value = wire::Value{}},
                                         },
                                   }},
                                   encoded));
}

TEST_CASE("settings leaf traversal retains every reflected constraint dimension",
          "[controller][browser][schema][settings]") {
  std::size_t leaves = 0U;
  bool observed_byte_bound = false;
  bool observed_item_bound = false;
  contracts::visit_settings_leaves<app::contracts::GuiSettingsState>(
      [&]<class, class, class>(const contracts::SettingsLeafFact& fact) {
        CHECK(fact.ordinal == leaves);
        ++leaves;
        observed_byte_bound = observed_byte_bound || fact.constraint.minimum_bytes != 0U ||
                              fact.constraint.maximum_bytes != 0U;
        observed_item_bound = observed_item_bound || fact.constraint.maximum_items != 0U;
        CHECK((fact.constraint.maximum_bytes == 0U ||
               fact.constraint.minimum_bytes <= fact.constraint.maximum_bytes));
        CHECK((!fact.constraint.has_minimum || !fact.constraint.has_maximum ||
               fact.constraint.minimum <= fact.constraint.maximum));
      });
  CHECK(leaves != 0U);
  CHECK(observed_byte_bound);
  CHECK(observed_item_bound);
}

TEST_CASE("exception mapping preserves the common bounded error vocabulary",
          "[controller][browser][protocol]") {
  using mmltk::controller::contracts::ApplicationErrorCategory;
  const auto invalid = map_exception(app::contracts::InvalidIntentError("invalid"));
  const auto busy = map_exception(app::contracts::BusyError("busy"));
  const auto unavailable = map_exception(app::contracts::UnavailableError("unavailable"));
  const auto failed = map_exception(std::runtime_error("failed"));
  CHECK(invalid.category == ApplicationErrorCategory::InvalidIntent);
  CHECK(busy.category == ApplicationErrorCategory::Busy);
  CHECK(unavailable.category == ApplicationErrorCategory::Unavailable);
  CHECK(failed.category == ApplicationErrorCategory::Failed);
  CHECK(map_exception(std::runtime_error("")).detail == "application failure");
  CHECK(map_exception(5).detail == "unknown application failure");
  CHECK(map_exception(std::invalid_argument("refused")).category ==
        ApplicationErrorCategory::InvalidIntent);
  std::string oversized(kMaxErrorDetailBytes * 2U, 'x');
  oversized[1U] = '\n';
  oversized[2U] = static_cast<char>(0xff);
  const auto bounded = map_exception(app::contracts::BusyError(std::move(oversized)));
  CHECK(bounded.category == ApplicationErrorCategory::Busy);
  CHECK(bounded.detail.size() == kMaxErrorDetailBytes);
  CHECK(bounded.detail[1U] == '?');
  CHECK(bounded.detail[2U] == '?');
  wire::ByteBuffer encoded;
  InteractionRejected rejected{.endpoint_id = 1U,
                               .error = {.detail = std::string(kMaxErrorDetailBytes, 'r')}};
  REQUIRE(encode_server_record(ServerRecord{rejected}, encoded));
  REQUIRE(decode_server_record({.first = encoded}));
  rejected.error.detail.push_back('r');
  CHECK_FALSE(encode_server_record(ServerRecord{rejected}, encoded));
  REQUIRE(encode_server_record(
      ServerRecord{IntentReply{.correlation = 1U, .result = {}, .error = bounded}}, encoded));
  CHECK_FALSE(encode_server_record(ServerRecord{IntentReply{
                                     .correlation = 1U,
                                     .result = {},
                                     .error =
                                         ApplicationErrorRecord{
                                           .category = ApplicationErrorCategory::Failed,
                                           .detail = std::string(kMaxErrorDetailBytes + 1U, 'x'),
                                         },
                                   }},
                                   encoded));
}
}  // namespace
}  // namespace mmltk::controller::browser

TEST_CASE("Native graphics records reject unknown raw opcodes and malformed descriptor counts",
          "[browser][workspace][protocol]") {
  auto record = mmltk::testsupport::workspace_peer_layout(1U, 0U, 4U);
  record.descriptors = ipc::kAllocateDescriptorCount;
  record.arena_high = 2U;
  record.allocation_identity = 3U;
  REQUIRE(ipc::valid(record));
  record.opcode = static_cast<ipc::Opcode>(0xffff'ffffU);
  CHECK_FALSE(ipc::valid(record));
  record.opcode = ipc::Opcode::Allocate;
  --record.descriptors;
  CHECK_FALSE(ipc::valid(record));
  record.descriptors = ipc::kAllocateDescriptorCount;
  record.size = 95U;
  CHECK_FALSE(ipc::valid(record));
  auto packet = ipc::layout_packet();
  REQUIRE(ipc::valid(packet));
  ++packet.presentation_revision_offset;
  CHECK_FALSE(ipc::valid(packet));
}

TEST_CASE("Graphics arena negotiation and source completion use independent record shapes",
          "[browser][workspace][protocol]") {
  ipc::Record arena{.opcode = ipc::Opcode::Arena, .id_high = 1U, .width = 4U, .height = 3U};
  REQUIRE(ipc::valid(arena));
  arena.allocation_identity = 1U;
  CHECK_FALSE(ipc::valid(arena));
  auto layout = mmltk::testsupport::workspace_peer_layout(1U, 0U, 2U);
  layout.opcode = ipc::Opcode::ArenaReady;
  layout.size = 128U;
  layout.offset = 32U;
  REQUIRE(ipc::valid(layout));
  SECTION("direct sampling is a negotiated binary capability") {
    layout.direct_sampling = 1U;
    REQUIRE(ipc::valid(layout));
    layout.direct_sampling = 2U;
    CHECK_FALSE(ipc::valid(layout));
  }
  SECTION("subresource offset is included in allocation bounds") {
    ++layout.offset;
    CHECK_FALSE(ipc::valid(layout));
  }
  SECTION("unknown physical UUID is rejected") {
    layout.device_uuid[0] = 0U;
    CHECK_FALSE(ipc::valid(layout));
  }
  SECTION("alignment is a power of two") {
    layout.alignment = 3U;
    CHECK_FALSE(ipc::valid(layout));
  }
  SECTION("explicit visible withdrawal is bounded by its source and product frontier") {
    ipc::Record hidden{
      .opcode = ipc::Opcode::WithdrawVisible,
      .id_high = 3U,
      .stride = app::presentation_source_session(app::PresentationSourceKind::Explore),
      .code = 2U,
      .withdrawn_product_revision = 9U};
    REQUIRE(ipc::valid(hidden));
    hidden.presentation_revision = 9U;
    CHECK_FALSE(ipc::valid(hidden));
    hidden.presentation_revision = 0U;
    hidden.stride = 0U;
    CHECK_FALSE(ipc::valid(hidden));
    hidden.opcode = ipc::Opcode::Drop;
    CHECK_FALSE(ipc::valid(hidden));
    hidden.code = 0U;
    hidden.withdrawn_product_revision = 0U;
    CHECK(ipc::valid(hidden));
  }
  ipc::Record completed{.opcode = ipc::Opcode::ReadSettled,
                        .id_high = 3U,
                        .stride = 7U,
                        .size = 8U,
                        .presentation_revision = 9U,
                        .offset = 1U};
  REQUIRE(ipc::valid(completed));
  SECTION("exact acquisition and submitted release use the same physical identity") {
    completed.opcode = GENERATE(ipc::Opcode::Acquired, ipc::Opcode::ReleaseSubmitted);
    REQUIRE(ipc::valid(completed));
    CHECK(ipc::descriptor_count(completed.opcode) == 0U);
    auto malformed = completed;
    malformed.descriptors = 1U;
    CHECK_FALSE(ipc::valid(malformed));
    malformed = completed;
    malformed.presentation_revision = 0U;
    CHECK_FALSE(ipc::valid(malformed));
    malformed = completed;
    malformed.stride = malformed.size = 0U;
    CHECK_FALSE(ipc::valid(malformed));
    malformed = completed;
    malformed.abi_version = ipc::kAbiVersion - 1U;
    CHECK_FALSE(ipc::valid(malformed));
    completed.offset = 0U;
    CHECK_FALSE(ipc::valid(completed));
  }
  SECTION("source completion requires a physical transfer") {
    completed.offset = 0U;
    CHECK_FALSE(ipc::valid(completed));
  }
  SECTION("source completion has no sample slot code") {
    completed.code = 1U;
    CHECK_FALSE(ipc::valid(completed));
  }
}

TEST_CASE("compact workspace mouse records preserve fractional coordinates and wheel units",
          "[controller][browser][protocol]") {
  using namespace mmltk::controller;
  using namespace mmltk::controller::browser;
  constexpr wire::Limits limits{.max_bytes = kMaxIntentValueBytes,
                                .max_items = kMaxIntentValueItems,
                                .max_depth = kMaxIntentValueDepth};
  const WorkspaceMouse source{.source = PresentationSourceKind::Annotation,
                              .peer_epoch = 9U,
                              .document_epoch = 3U,
                              .kind = WorkspaceMouseKind::Wheel,
                              .point = WorkspacePoint{1.25F, 2.5F},
                              .button = WorkspaceMouseButton::Other,
                              .other_button = 127U,
                              .click_count = 2U,
                              .modifiers = 15U,
                              .wheel_unit = WorkspaceWheelUnit::Pixels,
                              .wheel = {0.125F, -0.25F}};
  wire::ByteBuffer bytes(cbor::compact_maximum_cbor_bytes<WorkspaceMouse>());
  cbor::FixedCborEncoder encoder(bytes);
  REQUIRE(cbor::encode_compact(encoder, source));
  bytes.resize(encoder.size());
  for (std::size_t split = 0U; split <= bytes.size(); ++split) {
    WorkspaceMouse decoded;
    const auto span = std::span<const std::byte>(bytes);
    REQUIRE(cbor::decode_compact_into(
        decoded, {.first = span.first(split), .second = span.subspan(split)}, limits));
    CHECK(decoded.point == source.point);
    CHECK(decoded.wheel == source.wheel);
    CHECK(decoded.wheel_unit == source.wheel_unit);
    CHECK(decoded.other_button == source.other_button);
    CHECK(decoded.modifiers == source.modifiers);
    CHECK(decoded.brush_radius == WorkspaceMouse{}.brush_radius);
    CHECK(decoded.click_count == source.click_count);
    CHECK(decoded.peer_epoch == source.peer_epoch);
    CHECK(decoded.document_epoch == source.document_epoch);
  }
}
