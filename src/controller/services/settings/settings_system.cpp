#include "settings_system.h"
#include "controller/contracts/compute.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "pch_std.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/contracts/settings/settings_vocabulary.h"
#include "controller/contracts/workflow/view_state.h"
#include "settings_store.h"
#include "training/train_run_store.h"
#include "controller/runtime/local_run.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/serialization/reflected_json.h"
#include "common/io/json_file.h"
#include "common/types/generation.h"
#include "pch_json.h"

namespace mmltk::controller {
namespace {
/// Normalize checkpoint resume state and install the checkpoint as custom training weights.
void select_training_session(contracts::GuiSettingsState& candidate,
                             const std::filesystem::path& checkpoint) {
  mmltk::backend::models::rfdetr::normalize_train_resume_request(candidate.workflows.train.request,
                                                                 checkpoint);
  /// Reflected model selection fields associated with training weights.
  using Row = contracts::TrainWeightsModelSelection;
  Row::source(candidate) = contracts::ModelSelectionSource::Custom;
  Row::input(candidate) = contracts::ModelArtifactInputKind::Weights;
  Row::artifact(candidate) = checkpoint;
  candidate.workflows.train.resume_epochs_edited = false;
  if (!contracts::gui_settings_valid(candidate))
    throw contracts::InvalidIntentError("checkpoint training settings are invalid");
}

/// Restore reusable checkpoint settings while preserving deliberate epoch extensions and clearing
/// worker launch state.
void restore_training_session(contracts::GuiSettingsState& candidate,
                              backend::models::rfdetr::TrainRequest request,
                              const std::filesystem::path& checkpoint,
                              const std::filesystem::path& selected_artifact = {}) {
  request = mmltk::backend::models::rfdetr::reusable_train_request(std::move(request));
  // Resume may extend a saved run. A freshly selected artifact's catalog
  // defaults must not silently extend it.
  const auto& current = candidate.workflows.train.request;
  if (current.resume_path == checkpoint ||
      (candidate.workflows.train.resume_epochs_edited &&
       current.weights_path == (selected_artifact.empty() ? checkpoint : selected_artifact)))
    request.epochs = std::max(request.epochs, current.epochs);
  request.output_dir.clear();
  // Worker launch coordinates are process state, not a reusable GUI run.
  request.distributed_worker = false;
  request.distributed_rank = 0;
  request.distributed_world_size = 1;
  request.distributed_store_path.clear();
  if (request.device_ids.empty())
    request.device_ids.push_back(request.device_id);
  candidate.workflows.train.request = std::move(request);
  candidate.workflows.train.use_compiled_directory_defaults = false;
  select_training_session(candidate, checkpoint);
}

/// Restore a newer available session for the selected learning profile.
void select_latest_profile_session(contracts::GuiSettingsState& candidate) {
  auto& train = candidate.workflows.train;
  const auto& profile = backend::models::rfdetr::learning_profile(train.learning_profile);
  if (auto session = services::TrainRunStore::LatestProfile(train.output_root(), profile,
                                                            train.request.resume_path);
      session && session->checkpoint != train.request.resume_path)
    restore_training_session(candidate, std::move(session->request), session->checkpoint);
}
}  // namespace

void SettingsSystem::RestoreTrainingCheckpoint(mmltk::backend::models::rfdetr::TrainRequest request,
                                               const std::filesystem::path& checkpoint,
                                               const std::filesystem::path& selected_artifact) {
  {
    std::unique_lock mutation_lock(mutation_mutex_);
    if (training_locked_)
      throw contracts::BusyError("training configuration is locked during an admitted run");
    auto candidate = mutation_candidate();
    restore_training_session(candidate, std::move(request), checkpoint, selected_artifact);
    persist_and_publish(mutation_lock, std::move(candidate));
  }
}

namespace {
/// Require a bounded nonhidden name without path separators, controls or surrounding spaces.
bool valid_profile_name(std::string_view name) {
  return !name.empty() && name.size() <= contracts::kLiveProfileNameBytes && name.front() != '.' &&
         name.front() != ' ' && name.back() != ' ' &&
         std::ranges::none_of(
             name, [](unsigned char c) { return c < 32 || c == 127 || c == '/' || c == '\\'; });
}

/// Locate saved live profiles beside the active settings file.
std::filesystem::path live_profile_directory(const services::SettingsLocation& location) {
  return std::filesystem::path(location.value()).parent_path() / "live-profiles";
}

/// Display name identifying the built-in four-crop console profile.
constexpr std::string_view kXboxProfile = "Xbox 1080p — Four crops";

/// Build a four-crop console configuration using the selected live preferences.
contracts::LiveViewState xbox_profile(const contracts::LiveViewState& selected) {
  /// Model configuration types used by the built-in capture profile.
  namespace rf = backend::models::rfdetr;
  contracts::LiveViewState live;
  live.source = selected.source;
  live.video_device_path = selected.video_device_path;
  const auto by_size = [](std::uint32_t size) -> const rf::LearningProfileDefinition& {
    if (const auto* profile = rf::find_learning_profile(size, size))
      return *profile;
    throw contracts::InvalidIntentError(
        std::format("Xbox layout needs a {}px profile in training-profiles", size));
  };
  const auto& person = by_size(640);
  const auto& scope = by_size(350);
  const auto& hud = by_size(100);
  static_cast<contracts::LiveModelSlot&>(live) = contracts::LiveModelSlot{0, person.preset()};
  live.other_models.emplace_back(1, scope.preset());
  live.other_models.emplace_back(2, hud.preset());
  live.request.device_id = selected.request.device_id;
  live.share_device();
  live.request.deployment.emplace();
  for (auto& model : live.other_models)
    model.request.deployment.emplace();
  live.enable_model = true;
  live.samples.size = backend::media::live::LiveSaveSize::Capture;
  live.samples.destination = "./dataset/";
  live.samples.resize = backend::media::live::LiveResizePreference::Stretch;
  live.samples.learning_crop = 1;
  const auto offset = static_cast<std::int32_t>((person.crop_size + scope.crop_size) / 2);
  const auto square = [](const auto& profile) {
    return backend::imaging::VisualExtent{profile.crop_size, profile.crop_size};
  };
  const backend::media::live::LiveCropRoute outside{0, {person.classes.front()}};
  live.capture_regions = {{-offset, 0, square(person), outside},
                          {0, 0, square(scope), {1}},
                          {offset, 0, square(person), outside},
                          {0, 0, square(hud), {2}}};
  return live;
}

/// List the built-in profile first, then valid saved names in sorted order, throwing on excess
/// entries.
std::vector<contracts::LiveProfileName> live_profile_names(
    const services::SettingsLocation& location) {
  std::vector<contracts::LiveProfileName> names{{std::string{kXboxProfile}, true}};
  const auto directory = live_profile_directory(location);
  if (!std::filesystem::exists(directory))
    return names;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    const auto name = entry.path().stem().string();
    if (!entry.is_regular_file() || entry.path().extension() != ".json" ||
        !valid_profile_name(name))
      continue;
    if (names.size() > contracts::kLiveProfileCapacity)
      throw contracts::FailedError("Live profile directory exceeds profile capacity");
    names.push_back({name});
  }
  std::ranges::sort(names.begin() + 1, names.end(), {}, &contracts::LiveProfileName::name);
  return names;
}

/// Describes slot membership and model changes affecting live state versions.
struct LiveModelChanges {
  /// At least one model choice or occupied slot differs.
  bool selection_changed = false;
  /// An old slot identity became available for reuse.
  bool removed = false;
};

/// Detect model changes and reject removal of slots still referenced by live work.
[[nodiscard]] LiveModelChanges compare_live_models(
    const contracts::LiveViewState& installed, const contracts::LiveViewState& candidate,
    const backend::media::live::LiveProtectedSlots* retained = nullptr) {
  const auto current = installed.model_slots();
  const auto next = candidate.model_slots();
  if (!current || !next)
    throw contracts::InvalidIntentError("Invalid Live model slots");
  LiveModelChanges changes;
  for (std::size_t id = 0; id < current->size(); ++id) {
    const auto* before = (*current)[id];
    const auto* after = (*next)[id];
    if (before && !after) {
      if (retained && (*retained)[id])
        throw contracts::BusyError(
            "Live still references this slot in a capture, pending edit or undo layout");
      changes.removed = true;
    }
    if (!changes.selection_changed && (before || after))
      changes.selection_changed =
          !before || !after ||
          contracts::live_model_selection(*before) != contracts::live_model_selection(*after);
  }
  return changes;
}

/// Visit spatial bindings on policy regions and bound layers.
template <class Visitor>
void visit_spatial_bindings(contracts::LiveViewState& live, Visitor&& visitor) {
  for (auto& region : live.policy.regions)
    visitor(region.binding);
  for (auto& layer : live.policy.layers)
    if (layer.binding)
      visitor(*layer.binding);
}

/// Clear persisted geometry so a new capture must establish its own mapping.
void invalidate_saved_geometry(contracts::LiveViewState& live) {
  visit_spatial_bindings(live, [](auto& saved) { saved.geometry = {}; });
}

/// Compare locked training state while permitting output and Explore preview changes.
[[nodiscard]] bool same_training_configuration(const contracts::TrainViewState& left,
                                               const contracts::TrainViewState& right) {
  /// Derive admitted configuration fields from the training settings declaration.
  using Train = contracts::TrainViewState;
  return frameworks::reflection::record_equal_except<&Train::output,
                                                     &Train::visualize_augmentation_in_explore>(
      left, right);
}

/// Extract the current gallery filtering preferences.
[[nodiscard]] ExploreFilterPreferences explore_preferences(
    const contracts::ExploreViewState& explore) {
  ExploreFilterPreferences result{
    .class_catalog_identity = explore.class_catalog_identity,
  };
  contracts::ExploreSettingsProjection::Project(explore, result.policy);
  const auto project = [](const auto& values) {
    ExploreClassSelection selection;
    const auto selected = std::ranges::count(values, true);
    if (selected == static_cast<std::ptrdiff_t>(values.size())) {
      selection.mode = ExploreClassSelectionMode::All;
    } else if (selected == 0) {
      selection.mode = ExploreClassSelectionMode::None;
    } else {
      selection.mode = ExploreClassSelectionMode::Subset;
      for (std::size_t index = 0U; index != values.size(); ++index)
        if (values[index])
          selection.classes.push_back(static_cast<std::uint32_t>(index));
    }
    return selection;
  };
  result.policy.filter.class_selection = project(explore.sample_classes);
  result.policy.overlay.class_selection = project(explore.overlay_classes);
  return result;
}

/// Apply an Explore filter request to a private settings candidate.
void install_explore_preferences(contracts::ExploreViewState& explore,
                                 const ExploreFilterUpdate& request) {
  contracts::ExploreSettingsProjection::Install(request, explore);
  const auto install = [](auto& target, const ExploreClassSelection& selection) {
    target.fill(selection.mode == ExploreClassSelectionMode::All);
    if (selection.mode != ExploreClassSelectionMode::Subset)
      return;
    target.fill(false);
    for (const auto index : selection.classes) {
      if (index >= target.size())
        throw contracts::InvalidIntentError("Explore class is outside settings capacity");
      target[index] = true;
    }
  };
  install(explore.sample_classes, request.filter.class_selection);
  install(explore.overlay_classes, request.overlay.class_selection);
}

/// Apply the selected transfer strategy to workflow loading options.
void select_data_loading(contracts::GuiSettingsState& state,
                         const mmltk::backend::data::SourceTransfer transfer) {
  mmltk::frameworks::reflection::visit_materialized_members<contracts::WorkflowSettingsState>(
      [&]<class Declaration>(const auto&) {
        auto& workflow = state.workflows.*Declaration::pointer;
        if constexpr (requires { workflow.source_transfer; }) {
          workflow.source_transfer = transfer;
        } else if constexpr (requires { workflow.request.source_transfer; }) {
          workflow.request.source_transfer = transfer;
        }
        const auto select_calibration = [&](auto& deployment) {
          if (deployment.calibration)
            deployment.calibration->source_transfer = transfer;
        };
        if constexpr (requires { workflow.deployment.calibration; })
          select_calibration(workflow.deployment);
        else if constexpr (requires { workflow.request.deployment->calibration; }) {
          if (workflow.request.deployment)
            select_calibration(*workflow.request.deployment);
          if constexpr (std::same_as<typename Declaration::member_type, contracts::LiveViewState>)
            for (auto& model : workflow.other_models)
              if (model.request.deployment)
                select_calibration(*model.request.deployment);
        }
      });
}

/// Prepare a versioned UI snapshot retaining installed device facts.
contracts::SettingsUiState staged_settings(
    const contracts::SettingsUiState& installed, contracts::GuiSettingsState&& candidate,
    const backend::models::rfdetr::LearningProfileCatalog& learning,
    std::vector<contracts::LiveProfileName> profiles, std::uint64_t revision, std::uint64_t policy,
    std::uint64_t membership) {
  return {.learning_profiles = learning,
          .live_profiles = std::move(profiles),
          .cuda_devices = installed.cuda_devices,
          .revision = revision,
          .live_policy_version = policy,
          .live_membership_version = membership,
          .settings_state = std::move(candidate),
          .validation_source = {}};
}

/// Derive effective sources, execution facts and batch distribution from a snapshot.
contracts::SettingsUiState project_settings(
    contracts::SettingsUiState result,
    const std::optional<mmltk::backend::data::SourceTransfer> override_loading) {
  if (override_loading)
    select_data_loading(result.settings_state, *override_loading);
  result.validation_source = contracts::resolve_validation_source(result.settings_state).native();
  result.explore_source = contracts::resolve_explore_source(result.settings_state);
  result.train_execution = mmltk::backend::models::rfdetr::derive_execution_facts(
      result.settings_state.workflows.train.request, result.revision);
  result.training_batch_distribution = mmltk::backend::models::rfdetr::TrainingBatchPartition(
                                           result.settings_state.workflows.train.request)
                                           .distribution();
  result.training_validation_execution =
      mmltk::backend::models::rfdetr::derive_training_validation_facts(
          result.settings_state.workflows.train.request, result.revision);
  result.validation_execution = mmltk::backend::models::rfdetr::derive_execution_facts(
      result.settings_state.workflows.validate.request, result.revision);
  result.prediction_execution = mmltk::backend::models::rfdetr::derive_execution_facts(
      result.settings_state.workflows.predict.request, result.revision);
  return result;
}

/// Check projected state against the application snapshot byte budget.
bool snapshot_fits(contracts::SettingsUiState candidate,
                   const std::optional<mmltk::backend::data::SourceTransfer> override_loading) {
  const auto projected = project_settings(std::move(candidate), override_loading);
  return frameworks::serialization::measure_transport(
             projected, {.max_bytes = contracts::kSettingsUiStateByteBudget,
                         .max_items = contracts::kSettingsUiStateByteBudget})
      .has_value();
}
}  // namespace

SettingsSystem::SettingsSystem(SystemEventSink<event_type> events,
                               std::vector<mmltk::frameworks::gpu::CudaDeviceFact> devices,
                               const frameworks::gpu::DeviceDmaSession* memory,
                               std::function<frameworks::gpu::CaptureGraphics()> graphics)
    : events_(std::move(events)), memory_(memory), graphics_(std::move(graphics)) {
  if (devices.size() > mmltk::frameworks::gpu::kCudaDeviceCapacity)
    throw std::invalid_argument("CUDA device inventory exceeds capacity");
  state_.cuda_devices = std::move(devices);
}

SettingsSystem::~SettingsSystem() {
  StopSetup();
  JoinSetup();
}

services::SettingsMutationResult SettingsSystem::Load(
    services::SettingsLocation location,
    const std::optional<mmltk::backend::data::SourceTransfer> source_transfer_override) {
  services::SettingsMutationResult result;
  {
    std::scoped_lock mutation_lock(mutation_mutex_);
    if (training_locked_)
      throw contracts::BusyError("settings load is locked during admitted training");
    if (!crop_session_.expired())
      throw contracts::BusyError("Stop Live before reloading settings");
    if (!location.valid()) {
      std::scoped_lock lock(mutex_);
      terminal_ = {services::SettingsTerminal::Rejected, state_.revision,
                   "invalid settings location"};
      result = terminal_;
    } else {
      auto loaded = services::SettingsStore::load(location.value());
      auto profiles = live_profile_names(location);
      auto* value = loaded.settings.get();
      // A saved pixel mapping cannot authorize a new capture session after a settings reload.
      if (value) {
        auto& train = value->workflows.train;
        if (!train.learning_profile.empty() && train.output.automatic) {
          train.output.directory = train.output_root().string();
          // A previous process may have published a new run before saving its
          // selection. Keep deliberate transfers and manual destinations intact.
          if (!train.request.resume_path.empty() &&
              train.request.weights_path == train.request.resume_path)
            select_latest_profile_session(*value);
        }
        invalidate_saved_geometry(value->workflows.live);
      }
      std::scoped_lock lock(mutex_);
      if (candidate_version_ == std::numeric_limits<std::uint64_t>::max()) {
        loaded_ = false;
        retryable_ = false;
        terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision,
                     "settings candidate version exhausted"};
      } else if (!loaded.succeeded() || value == nullptr ||
                 !contracts::gui_settings_valid(*value)) {
        loaded_ = false;
        retryable_ = false;
        ++candidate_version_;
        terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision,
                     contracts::bounded_compute_error(loaded.detail)};
      } else {
        auto revision =
            std::max<std::uint64_t>(1U, std::max(state_.revision, loaded.revision_frontier));
        if (loaded_ && revision == state_.revision && !common::types::advance_generation(revision))
          return {services::SettingsTerminal::PersistenceFailed, state_.revision,
                  "settings revision exhausted"};
        const auto version = candidate_version_ + 1;
        auto candidate =
            staged_settings(state_, std::move(*value), backend::models::rfdetr::learning_profiles(),
                            std::move(profiles), revision, version, state_.revision ? version : 0U);
        if (!snapshot_fits(candidate, source_transfer_override)) {
          ++candidate_version_;
          loaded_ = false;
          retryable_ = false;
          terminal_ = {services::SettingsTerminal::Rejected, state_.revision,
                       "settings exceed the snapshot budget"};
          return terminal_;
        }
        state_ = std::move(candidate);
        source_transfer_override_ = source_transfer_override;
        location_ = std::move(location);
        loaded_ = true;
        retryable_ = false;
        ++candidate_version_;
        terminal_ = {services::SettingsTerminal::Applied, state_.revision, {}};
      }
      result = terminal_;
    }
  }
  return publish_result(std::move(result));
}

void SettingsSystem::LockTrainingConfiguration(const std::uint64_t revision) {
  std::scoped_lock mutation_lock(mutation_mutex_);
  std::scoped_lock lock(mutex_);
  if (!loaded_ || revision != state_.revision)
    throw contracts::BusyError("training settings changed before admission");
  if (training_locked_)
    throw contracts::BusyError("training settings are already admitted");
  training_locked_ = true;
}

void SettingsSystem::UnlockTrainingConfiguration(const std::filesystem::path& published_session) {
  {
    std::unique_lock mutation_lock(mutation_mutex_);
    if (!training_locked_)
      return;
    training_locked_ = false;
    if (published_session.empty())
      return;
    // Only replace the admitted model. Output and unrelated preferences may
    // have been edited while the worker was running.
    auto candidate = mutation_candidate();
    const auto& train = candidate.workflows.train;
    if (train.model_source == contracts::ModelSelectionSource::Custom &&
        train.request.weights_path == published_session &&
        train.request.resume_path == published_session)
      return;
    select_training_session(candidate, published_session);
    persist_and_publish(mutation_lock, std::move(candidate));
  }
}

contracts::SettingsUiState SettingsSystem::Update(contracts::SettingsUpdateRequest request) {
  return Update(std::move(request), std::nullopt);
}

contracts::SettingsUiState SettingsSystem::Update(
    contracts::SettingsUpdateRequest request, std::optional<CalibrationSourcePrecondition> source) {
  if (request.updates.empty() && !request.lane_configuration && !request.training_model_count)
    throw contracts::InvalidIntentError("invalid settings update");
  {
    std::unique_lock mutation_lock(mutation_mutex_);
    auto candidate = mutation_candidate();
    if (source &&
        contracts::settings_vocabulary::read_enum<backend::models::rfdetr::CalibrationSource>(
            candidate, source->path) != source->expected)
      throw contracts::InvalidIntentError("calibration source changed during selection");
    // The mutation lock keeps the installed baseline stable through native
    // derivation. Only the private candidate can change until persistence.
    const auto effects = contracts::prepare_gui_settings_update(
        candidate, state_.settings_state, request, state_.live_membership_version);
    if (!effects) {
      if (effects.error() == contracts::SettingsMutationError::StaleLiveSlot)
        throw contracts::BusyError("Live model slot changed before the edit");
      throw contracts::InvalidIntentError("invalid settings update");
    }
    if (effects->train_profile_selected)
      select_latest_profile_session(candidate);
    auto& training = candidate.workflows.train.request;
    if (request.lane_configuration) {
      const auto& previous = training.lane_configuration;
      const auto& replacement = *request.lane_configuration;
      if (mmltk::frameworks::reflection::validate_reflected_fields(replacement))
        throw contracts::InvalidIntentError("invalid typed training lane configuration");
      if (replacement.next_model_id != previous.next_model_id ||
          replacement.models.size() != previous.models.size())
        throw contracts::InvalidIntentError(
            "use the native model-count operation to change training membership");
      for (std::size_t index = 0; index < replacement.models.size(); ++index)
        if (replacement.models[index].model_id != previous.models[index].model_id)
          throw contracts::InvalidIntentError("training model identities are native-owned");
      training.lane_configuration = std::move(*request.lane_configuration);
      for (auto& model : training.lane_configuration.models)
        mmltk::backend::models::rfdetr::resolve_train_recipe(model.recipe);
      if (!request.training_model_count &&
          training.lane_configuration.mode !=
              mmltk::backend::models::rfdetr::TrainLaneMode::SharedGradients) {
        if (training.lane_configuration.models.empty())
          mmltk::backend::models::rfdetr::resize_training_models(
              training.lane_configuration, static_cast<std::size_t>(training.lanes),
              training.recipe, training.seed);
        else
          training.lanes = static_cast<int>(training.lane_configuration.models.size());
      }
    }
    if (request.training_model_count) {
      if (*request.training_model_count == 0 ||
          *request.training_model_count > mmltk::backend::models::rfdetr::kMaximumTrainingModels)
        throw contracts::InvalidIntentError("training model count must be between one and sixteen");
      if (effects->lanes_supplied)
        throw contracts::InvalidIntentError("training model count and lane edits conflict");
      mmltk::backend::models::rfdetr::resize_training_models(training.lane_configuration,
                                                             *request.training_model_count,
                                                             training.recipe, training.seed);
      training.lanes = static_cast<int>(*request.training_model_count);
    }
    if (!contracts::gui_settings_valid(candidate))
      throw contracts::InvalidIntentError("invalid settings update");
    persist_and_publish(mutation_lock, std::move(candidate));
  }
  return snapshot();
}

contracts::SettingsUiState SettingsSystem::Reset(contracts::SettingsResetRequest) {
  services::SettingsMutationResult result;
  {
    std::scoped_lock mutation_lock(mutation_mutex_);
    if (training_locked_)
      throw contracts::BusyError("settings reset is locked during admitted training");
    {
      std::scoped_lock lock(mutex_);
      RequireLoadedLocked();
    }
    result = persist(contracts::default_gui_settings_state(), false, {}, true);
  }
  publish_applied(result);
  return snapshot();
}

contracts::SettingsUiState SettingsSystem::LiveSlot(contracts::LiveSlotRequest request) {
  /// Typed live slot mutation requested by the caller.
  using Operation = contracts::LiveSlotOperation;
  if (request.slot >= backend::media::live::kLiveModelSlots ||
      !frameworks::reflection::enum_contains(request.operation))
    throw contracts::InvalidIntentError("Invalid Live slot request");
  {
    std::unique_lock mutation_lock(mutation_mutex_);
    auto candidate = mutation_candidate();
    {
      std::scoped_lock lock(mutex_);
      if (request.revision != state_.revision)
        throw contracts::BusyError("Live model settings changed before the slot edit");
    }
    auto& live = candidate.workflows.live;
    auto& edited = static_cast<contracts::LiveModelSlot&>(live);
    auto& others = live.other_models;
    auto find = [&](std::uint32_t id) {
      return std::ranges::find(others, id, &contracts::LiveModelSlot::slot);
    };
    if (request.operation == Operation::Remove) {
      if (!request.slot || !live.model_at(request.slot))
        throw contracts::InvalidIntentError("The primary or an absent Live slot cannot be removed");
      if (std::ranges::any_of(live.capture_regions,
                              [&](const auto& crop) { return crop.route.slot == request.slot; }))
        throw contracts::InvalidIntentError("Reassign this model's crops before removing the slot");
      if (edited.slot == request.slot)
        std::swap(edited, *find(0));
      others.erase(find(request.slot));
    } else {
      if (request.operation == Operation::Add) {
        if (live.model_at(request.slot))
          throw contracts::InvalidIntentError("Live model slot is already occupied");
        auto& model = others.emplace_back();
        model.slot = request.slot;
        model.request.device_id = edited.request.device_id;
      }
      if (request.slot == edited.slot)
        return snapshot();
      auto selected = find(request.slot);
      if (selected == others.end())
        throw contracts::InvalidIntentError("Live model slot is absent");
      std::swap(edited, *selected);
    }
    std::ranges::sort(others, {}, &contracts::LiveModelSlot::slot);
    if (!contracts::gui_settings_valid(candidate))
      throw contracts::InvalidIntentError("Invalid Live model settings");
    persist_and_publish(mutation_lock, std::move(candidate));
  }
  return snapshot();
}

contracts::SettingsUiState SettingsSystem::LiveProfile(contracts::LiveProfileRequest request) {
  if (!valid_profile_name(request.profile.name) ||
      !frameworks::reflection::enum_contains(request.operation))
    throw contracts::InvalidIntentError("Invalid Live profile name");
  if (request.profile.builtin && (request.operation != contracts::LiveProfileOperation::Load ||
                                  request.profile.name != kXboxProfile))
    throw contracts::InvalidIntentError("Built-in Live profiles are read-only");
  services::SettingsMutationResult result;
  {
    std::scoped_lock mutation_lock(mutation_mutex_);
    if (request.operation == contracts::LiveProfileOperation::Load && !crop_session_.expired())
      throw contracts::BusyError("Stop Live before loading a profile");
    auto candidate = mutation_candidate();
    const auto directory = live_profile_directory(location_);
    const auto path = directory / (request.profile.name + ".json");
    auto profiles = live_profile_names(location_);
    const auto limits = contracts::kLiveSettingsPersistenceLimits;
    if (request.profile.builtin) {
      candidate.workflows.live = xbox_profile(candidate.workflows.live);
    } else if (request.operation == contracts::LiveProfileOperation::Save) {
      if (request.profile.name == kXboxProfile)
        throw contracts::InvalidIntentError(
            "Choose a different name to copy the built-in Live profile");
      if (std::ranges::find(profiles, request.profile) == profiles.end()) {
        if (profiles.size() > contracts::kLiveProfileCapacity)
          throw contracts::InvalidIntentError("Live profile capacity reached");
        profiles.push_back(request.profile);
        std::ranges::sort(profiles.begin() + 1, profiles.end(), {},
                          &contracts::LiveProfileName::name);
      }
      auto proposed = snapshot();
      proposed.live_profiles = profiles;
      if (!snapshot_fits(proposed, {}))
        throw contracts::InvalidIntentError("Live profiles exceed the settings snapshot budget");
      std::vector<std::byte> scratch(limits.max_bytes);
      const auto encoded = frameworks::serialization::reflected_json(
                               LiveProfileRecord{.live = candidate.workflows.live}, scratch, limits)
                               .dump();
      if (encoded.size() > limits.max_bytes)
        throw contracts::InvalidIntentError("Live profile exceeds the persistence budget");
      std::filesystem::create_directories(directory);
      common::io::throw_on_json_write_failure(
          common::io::write_json_text_file_atomic(path, encoded), path, "Save Live profile");
    } else {
      std::ifstream input(path, std::ios::binary | std::ios::ate);
      if (!input)
        throw contracts::FailedError("Cannot open Live profile");
      const auto length = input.tellg();
      if (length <= 0 || length > static_cast<std::streamoff>(limits.max_bytes))
        throw contracts::InvalidIntentError("Invalid Live profile size");
      std::string encoded(static_cast<std::size_t>(length), '\0');
      input.seekg(0);
      if (!input.read(encoded.data(), length))
        throw contracts::FailedError("Cannot read Live profile");
      auto document = frameworks::serialization::parse_bounded_json(encoded, limits);
      std::vector<std::byte> scratch(limits.max_bytes);
      frameworks::serialization::complete_reflected_json(
          document.at("live"), contracts::LiveViewState{}, scratch, limits);
      auto record = frameworks::serialization::decode_reflected_json<LiveProfileRecord>(
          document.dump(), limits);
      candidate.workflows.live = std::move(record.live);
      candidate.workflows.live.reuse_spatial_bindings = true;
      // A saved session identity never authorizes a different capture. Live binds
      // these recipes after it admits the same source kind and pixel geometry.
      invalidate_saved_geometry(candidate.workflows.live);
    }
    if (!contracts::gui_settings_valid(candidate))
      throw contracts::InvalidIntentError("Invalid Live profile settings");
    result = persist(std::move(candidate), false, std::move(profiles),
                     request.operation == contracts::LiveProfileOperation::Load);
  }
  publish_applied(result);
  return snapshot();
}

void SettingsSystem::BindLiveProfile(const backend::media::live::LiveSpatialBinding& binding) {
  if (!binding.valid() || !binding.geometry.session)
    return;
  {
    std::unique_lock mutation_lock(mutation_mutex_);
    auto candidate = mutation_candidate();
    auto& live = candidate.workflows.live;
    if (!live.reuse_spatial_bindings)
      return;
    bool changed = false;
    const auto bind = [&](auto& saved) {
      if (saved.source == binding.source && saved.source_extent == binding.source_extent &&
          saved.sampled == binding.sampled && saved.geometry != binding.geometry) {
        saved = binding;
        changed = true;
      }
    };
    visit_spatial_bindings(live, bind);
    if (!changed)
      return;
    persist_and_publish(mutation_lock, std::move(candidate));
  }
}

services::SettingsMutationResult SettingsSystem::Retry() {
  services::SettingsMutationResult result;
  {
    std::scoped_lock mutation_lock(mutation_mutex_);
    contracts::GuiSettingsState candidate;
    {
      std::scoped_lock lock(mutex_);
      if (!retryable_)
        return terminal_;
      candidate = retry_snapshot_;
    }
    result = persist(std::move(candidate), false, {}, retry_replaces_live_);
  }
  return publish_result(std::move(result));
}

void SettingsSystem::RequireLoadedLocked(const char* detail) const {
  if (!loaded_)
    throw contracts::UnavailableError(detail);
}

const contracts::GuiSettingsState& SettingsSystem::pending_or_installed_locked() const noexcept {
  return retryable_ ? retry_snapshot_ : state_.settings_state;
}

contracts::GuiSettingsState SettingsSystem::mutation_candidate() const {
  std::scoped_lock lock(mutex_);
  RequireLoadedLocked();
  return state_.settings_state;
}

services::SettingsMutationResult SettingsSystem::persist(
    contracts::GuiSettingsState candidate, const bool preserve_retry_on_failure,
    std::optional<std::vector<contracts::LiveProfileName>> profiles, const bool replace_live) {
  services::SettingsMutationResult result;
  services::SettingsLocation location{std::string_view{}};
  std::uint64_t candidate_version = 0U;
  std::optional<contracts::SettingsUiState> staged;
  std::optional<mmltk::backend::data::SourceTransfer> loading_override;
  {
    std::scoped_lock lock(mutex_);
    // All mutation entries converge here after applying native derivations. The
    // admitted request and model selection stay fixed; UI/output/history settings
    // remain independently editable, including persistence retries and Explore.
    const auto& admitted = state_.settings_state.workflows.train;
    const auto& proposed = candidate.workflows.train;
    if (training_locked_ && !same_training_configuration(proposed, admitted))
      throw contracts::BusyError("training configuration is locked during an admitted run");
    if (!loaded_ || !location_.valid()) {
      terminal_ = {services::SettingsTerminal::NotLoaded, state_.revision,
                   "settings are not loaded"};
    } else if (state_.revision == std::numeric_limits<std::uint64_t>::max()) {
      terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision,
                   "settings revision exhausted"};
    } else if (candidate_version_ == std::numeric_limits<std::uint64_t>::max()) {
      terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision,
                   "settings candidate version exhausted"};
    } else {
      location = location_;
      const auto revision = state_.revision + 1U;
      candidate_version = candidate_version_ + 1U;
      // Only removal can make a numeric ID available to a new occupant.
      // A complete replacement also invalidates edits when the IDs coincide.
      const auto session = crop_session_.lock();
      if (replace_live && session &&
          (session->pending ||
           std::ranges::contains(std::span{session->retained}.subspan(1), true)))
        throw contracts::BusyError("Stop Live before replacing settings used by capture regions");
      const auto& installed = state_.settings_state.workflows.live;
      const auto& proposed_live = candidate.workflows.live;
      const auto changes =
          compare_live_models(installed, proposed_live, session ? &session->retained : nullptr);
      const auto membership_version =
          replace_live || changes.removed ? candidate_version : state_.live_membership_version;
      const bool live_changed =
          changes.selection_changed || installed.policy != proposed_live.policy;
      staged = staged_settings(state_, std::move(candidate), state_.learning_profiles,
                               profiles ? std::move(*profiles) : state_.live_profiles, revision,
                               live_changed ? candidate_version : state_.live_policy_version,
                               membership_version);
      loading_override = source_transfer_override_;
    }
    result = terminal_;
  }
  if (!staged)
    return result;
  if (!snapshot_fits(*staged, loading_override))
    throw contracts::InvalidIntentError("settings exceed the snapshot budget");
  const auto revision = staged->revision;
  const auto saved =
      services::SettingsStore::save(location.value(), staged->settings_state, revision);
  {
    std::scoped_lock lock(mutex_);
    if (!saved.succeeded() || saved.revision != revision) {
      if (!preserve_retry_on_failure) {
        retry_snapshot_ = std::move(staged->settings_state);
        retry_replaces_live_ = replace_live;
        retryable_ = true;
        candidate_version_ = candidate_version;
      }
      terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision,
                   contracts::bounded_compute_error(saved.detail)};
    } else {
      state_ = std::move(*staged);
      retry_snapshot_ = {};
      retryable_ = false;
      candidate_version_ = candidate_version;
      terminal_ = {services::SettingsTerminal::Applied, revision, {}};
    }
    result = terminal_;
  }
  return result;
}

void SettingsSystem::persist_and_publish(std::unique_lock<std::mutex>& mutation_lock,
                                         contracts::GuiSettingsState&& candidate) {
  const auto result = persist(std::move(candidate));
  mutation_lock.unlock();
  publish_applied(result);
}

void SettingsSystem::publish_applied(const services::SettingsMutationResult& result) {
  if (!result.applied())
    throw contracts::FailedError(result.detail);
  publish();
}

services::SettingsMutationResult SettingsSystem::publish_result(
    services::SettingsMutationResult result) {
  if (result.applied())
    publish();
  return result;
}

void SettingsSystem::publish() noexcept {
  direct::PublishLazyNoexcept(events_, [this] { return event_type{SettingsChanged{snapshot()}}; });
}

contracts::SettingsUiState SettingsSystem::snapshot() const {
  contracts::SettingsUiState installed;
  std::optional<mmltk::backend::data::SourceTransfer> loading_override;
  {
    std::scoped_lock lock(mutex_);
    installed = state_;
    loading_override = source_transfer_override_;
  }
  return project_settings(std::move(installed), loading_override);
}

contracts::ValidationDisplaySettings SettingsSystem::validation_display_settings() const {
  std::scoped_lock lock(mutex_);
  return state_.settings_state.workflows.validate.display;
}

void SettingsSystem::require_loaded() const {
  std::scoped_lock lock(mutex_);
  RequireLoadedLocked();
}

contracts::SettingsMaterializationFacts SettingsSystem::materialization_facts() const {
  std::scoped_lock lock(mutex_);
  return materialization_locked();
}

contracts::SettingsMaterializationFacts SettingsSystem::capture_workflow() const {
  std::scoped_lock lock(mutex_);
  RequireLoadedLocked("settings are unavailable");
  return materialization_locked();
}

contracts::SettingsMaterializationFacts SettingsSystem::materialization_locked() const {
  auto settings = state_.settings_state;
  if (source_transfer_override_)
    select_data_loading(settings, *source_transfer_override_);
  return {std::move(settings), state_.revision, loaded_};
}

contracts::ProviderPreferences SettingsSystem::provider_preferences() const {
  std::scoped_lock lock(mutex_);
  contracts::ProviderPreferences result;
  if (!loaded_)
    return result;
  const auto& train = state_.settings_state.workflows.train;
  result.image = train.remote_container_image;
  result.template_text = train.remote_launch_template;
  for (const auto family : frameworks::reflection::enum_entries<contracts::ProviderGpuFamily>()) {
    if (train.remote_family_enabled[static_cast<std::size_t>(family.value)])
      result.families.push_back(family.value);
  }
  return result;
}

bool SettingsSystem::PublishForLiveSettings(
    std::uint64_t version, const backend::media::live::LiveDisplaySettings& display, bool enabled,
    std::function_ref<void()> publish) const {
  std::lock_guard lock(mutex_);
  const auto& live = state_.settings_state.workflows.live;
  if (version != state_.live_policy_version || display != live.display ||
      enabled != live.enable_model)
    return false;
  publish();
  return true;
}

LivePolicyCandidate SettingsSystem::live_policy_candidate() const {
  std::scoped_lock lock(mutex_);
  RequireLoadedLocked();
  const auto& live = state_.settings_state.workflows.live;
  return {state_.live_policy_version, live.display.confidence, live.policy};
}

LivePolicyCandidate SettingsSystem::CommitLivePolicy(
    const std::uint64_t version, const backend::media::live::LivePolicyMutation& edit) {
  auto candidate = live_policy_candidate();
  if (candidate.version != version)
    throw contracts::BusyError("Live policy edit is stale");
  const bool valid = contracts::apply_live_policy_edit(candidate.policy, edit);
  return PersistLivePolicy(candidate, valid);
}

LivePolicyCandidate SettingsSystem::PublishLivePolicy(const LivePolicyCandidate& policy) {
  return PersistLivePolicy(policy, true);
}

std::shared_ptr<SettingsSystem::CropSession> SettingsSystem::StartCrops(
    std::uint64_t revision, backend::media::live::LiveProtectedSlots initial) {
  std::scoped_lock mutation_lock(mutation_mutex_);
  std::scoped_lock lock(mutex_);
  if (!loaded_ || state_.revision != revision || !crop_session_.expired())
    throw contracts::BusyError("Live settings changed before capture admission");
  auto session = std::make_shared<CropSession>();
  session->retained = initial;
  crop_session_ = session;
  return session;
}

void SettingsSystem::ReserveCrops(std::span<const backend::media::live::LiveCropRoute> routes,
                                  std::optional<std::uint64_t> version) {
  // Hold each referenced occupant through both algorithm admission and persistence,
  // including withdrawal. Unrelated slots can still be added or removed.
  std::scoped_lock mutation_lock(mutation_mutex_);
  std::scoped_lock lock(mutex_);
  const auto session = crop_session_.lock();
  if (!session || (version && *version != state_.live_membership_version))
    throw contracts::BusyError("Live models changed before the crop edit");
  const auto slots = state_.settings_state.workflows.live.model_slots();
  if (!slots)
    throw contracts::InvalidIntentError("Invalid Live model slots");
  auto retained = session->retained;
  for (const auto& route : routes) {
    if (route.slot >= retained.size() || !(*slots)[route.slot])
      throw contracts::InvalidIntentError("Live crop refers to an absent model slot");
    retained[route.slot] = true;
  }
  session->retained = retained;
  session->pending = true;
}

void SettingsSystem::SettleCrops(backend::media::live::LiveProtectedSlots slots) {
  std::scoped_lock lock(mutex_);
  if (auto session = crop_session_.lock()) {
    session->retained = slots;
    session->pending = false;
  }
}

void SettingsSystem::SaveLiveCrops(std::vector<backend::media::live::LiveCropPlacement> crops) {
  {
    std::unique_lock mutation_lock(mutation_mutex_);
    {
      std::scoped_lock state_lock(mutex_);
      const auto session = crop_session_.lock();
      if (!session || !session->pending)
        throw contracts::BusyError("Live crop transaction expired");
      for (const auto& crop : crops)
        if (crop.route.slot >= session->retained.size() ||
            (crop.route.slot && !session->retained[crop.route.slot]))
          throw contracts::BusyError("Live crop assignment changed before commit");
    }
    auto candidate = mutation_candidate();
    if (candidate.workflows.live.capture_regions == crops)
      return;
    candidate.workflows.live.capture_regions = std::move(crops);
    if (!contracts::gui_settings_valid(candidate))
      throw contracts::InvalidIntentError("Live crop layout is invalid");
    persist_and_publish(mutation_lock, std::move(candidate));
  }
}

LivePolicyCandidate SettingsSystem::PersistLivePolicy(const LivePolicyCandidate& next, bool valid) {
  constexpr auto pending_conflict = "a different Live policy or model is pending persistence";
  services::SettingsMutationResult result;
  LivePolicyCandidate accepted;
  {
    std::scoped_lock mutation_lock(mutation_mutex_);
    contracts::GuiSettingsState candidate;
    std::optional<backend::media::live::LiveDetectionPolicy> pending_policy;
    {
      std::scoped_lock lock(mutex_);
      RequireLoadedLocked();
      if (next.version != state_.live_policy_version)
        throw contracts::BusyError("Live policy edit is stale");
      const auto& installed = state_.settings_state;
      if (retryable_ && (retry_replaces_live_ || compare_live_models(installed.workflows.live,
                                                                     retry_snapshot_.workflows.live)
                                                     .selection_changed))
        throw contracts::BusyError(pending_conflict);
      candidate = pending_or_installed_locked();
      // Ordered positions belong to the installed version, including on resubmission.
      if (retryable_ && candidate.workflows.live.policy != installed.workflows.live.policy)
        pending_policy =
            std::exchange(candidate.workflows.live.policy, installed.workflows.live.policy);
    }
    candidate.workflows.live.policy = next.policy;
    if (pending_policy && (!valid || *pending_policy != candidate.workflows.live.policy))
      throw contracts::BusyError(pending_conflict);
    if (!valid || !contracts::gui_settings_valid(candidate))
      throw contracts::InvalidIntentError("Live policy edit is invalid or exceeds its budget");
    result = persist(std::move(candidate));
    if (result.applied())
      accepted = live_policy_candidate();
  }
  publish_applied(result);
  return accepted;
}

ExploreSettingsCandidate SettingsSystem::explore_settings_candidate() const {
  std::scoped_lock lock(mutex_);
  RequireLoadedLocked();
  const auto& settings = pending_or_installed_locked();
  auto loading = static_cast<mmltk::backend::data::DataLoadingOptions>(settings.workflows.explore);
  if (source_transfer_override_)
    loading.source_transfer = *source_transfer_override_;
  return {
    .version = candidate_version_,
    .loading = loading,
    .device_id = settings.workflows.explore.device_id,
    .preferences = explore_preferences(settings.workflows.explore),
    .output = settings.workflows.explore.output,
    .augmentation = settings.workflows.train.request.gpu_augmentation,
    .augmentation_preview_enabled = settings.workflows.train.visualize_augmentation_in_explore,
    .show_original_dimensions = settings.workflows.explore.show_original_dimensions,
  };
}

ExploreSettingsCandidate SettingsSystem::Update(const ExploreSettingsCandidate& installed,
                                                const ExploreSettingsEdit& edit) {
  services::SettingsMutationResult result;
  {
    std::scoped_lock mutation_lock(mutation_mutex_);
    contracts::GuiSettingsState candidate;
    {
      std::scoped_lock lock(mutex_);
      RequireLoadedLocked();
      if (installed.version != candidate_version_)
        throw contracts::BusyError("Explore settings candidate is stale");
      candidate = pending_or_installed_locked();
    }
    if (edit.class_catalog_identity && !edit.preferences)
      throw contracts::InvalidIntentError("Explore preferences are invalid");
    if (edit.preferences)
      install_explore_preferences(candidate.workflows.explore, *edit.preferences);
    if (edit.augmentation_enabled)
      candidate.workflows.train.visualize_augmentation_in_explore = *edit.augmentation_enabled;
    if (edit.show_original_dimensions)
      candidate.workflows.explore.show_original_dimensions = *edit.show_original_dimensions;
    if (edit.class_catalog_identity)
      candidate.workflows.explore.class_catalog_identity = *edit.class_catalog_identity;
    if (!contracts::gui_settings_valid(candidate)) {
      const auto detail =
          edit.class_catalog_identity ? "Explore preferences are invalid"
          : edit.preferences
              ? (edit.augmentation_enabled ? "Explore product preferences are invalid"
                                           : "Explore filter preferences are invalid")
          : edit.show_original_dimensions ? "Explore detail settings are invalid"
                                          : "Explore augmentation settings are invalid";
      throw contracts::InvalidIntentError(detail);
    }
    result = persist(std::move(candidate), edit.class_catalog_identity.has_value(), {},
                     retryable_ && retry_replaces_live_);
  }
  publish_applied(result);
  return explore_settings_candidate();
}
}  // namespace mmltk::controller
