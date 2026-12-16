#include "src/controller/services/settings/settings_system.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/pch_std.h"
#include "src/controller/contracts/default_state.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/contracts/settings_vocabulary.h"
#include "src/controller/services/settings/settings_store.h"
#include "src/controller/runtime/local_run.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
#include "src/frameworks/serialization/reflected_json.h"
#include "src/common/io/json_file.h"
#include <fstream>
#include <chrono>
#include <cstdlib>
#include <sys/utsname.h>
#include <nlohmann/json.hpp>
#include "src/backend/data/loading/compiled_source_reader.h"
#include "src/backend/data/compiled/compiled_migration.h"
#include "src/common/system/dma_setup.h"
#include "src/common/system/dma_storage.h"
namespace mmltk::controller {
void SettingsSystem::RestoreTrainingCheckpoint(mmltk::backend::models::rfdetr::TrainRequest request, const std::filesystem::path& checkpoint) {
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  if (training_locked_) throw contracts::BusyError("training configuration is locked during an admitted run");
  auto candidate = mutation_candidate();
  request = mmltk::backend::models::rfdetr::reusable_train_request(std::move(request));
  request.output_dir.clear();
  mmltk::backend::models::rfdetr::normalize_train_resume_request(request, checkpoint);
  // Worker launch coordinates are process state, not a reusable GUI run.
  request.distributed_worker = false;
  request.distributed_rank = 0;
  request.distributed_world_size = 1;
  request.distributed_store_path.clear();
  if (request.device_ids.empty()) request.device_ids.push_back(request.device_id);
  candidate.workflows.train.request = std::move(request);
  candidate.workflows.train.use_compiled_directory_defaults = false;
  using Row = contracts::TrainWeightsModelSelection;
  Row::source(candidate) = contracts::ModelSelectionSource::Custom;
  Row::input(candidate) = contracts::ModelArtifactInputKind::Weights;
  Row::artifact(candidate) = checkpoint;
  // The old descriptor describes the pretrained bytes, not this checkpoint.
  Row::class_layout(candidate).clear();
  if (!contracts::gui_settings_valid(candidate)) throw contracts::InvalidIntentError("checkpoint training settings are invalid");
  result = persist(std::move(candidate));
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
}
namespace {
bool valid_profile_name(std::string_view name) {
 return !name.empty() && name.size() <= contracts::kLiveProfileNameBytes && name.front() != '.' && name.front() != ' ' && name.back() != ' ' &&
        std::ranges::none_of(name, [](unsigned char c) { return c < 32 || c == 127 || c == '/' || c == '\\'; });
}
std::filesystem::path live_profile_directory(const services::SettingsLocation& location) { return std::filesystem::path(location.value()).parent_path() / "live-profiles"; }
std::vector<contracts::LiveProfileName> live_profile_names(const services::SettingsLocation& location) {
 std::vector<contracts::LiveProfileName> names;
 const auto directory = live_profile_directory(location);
 if (!std::filesystem::exists(directory)) return names;
 for (const auto& entry : std::filesystem::directory_iterator(directory)) {
  const auto name = entry.path().stem().string();
  if (!entry.is_regular_file() || entry.path().extension() != ".json" || !valid_profile_name(name)) continue;
  if (names.size() == contracts::kLiveProfileCapacity) throw contracts::FailedError("Live profile directory exceeds profile capacity");
  names.push_back({name});
 }
 std::ranges::sort(names, {}, &contracts::LiveProfileName::name);
 return names;
}
[[nodiscard]] bool same_live_model(const contracts::GuiSettingsState& left, const contracts::GuiSettingsState& right) {
 return left.workflows.live.engine == right.workflows.live.engine &&
        contracts::model_settings_projection(left, contracts::FeatureId::Live) == contracts::model_settings_projection(right, contracts::FeatureId::Live);
}
[[nodiscard]] bool same_training_configuration(const contracts::TrainViewState& left, const contracts::TrainViewState& right) {
 namespace reflection = mmltk::frameworks::reflection;
 const auto compare = []<class T>(this auto&& self, const T& before, const T& after) -> bool {
  bool equal = true;
  reflection::visit_materialized_bases<T>([&]<class Base>() { equal = equal && self(static_cast<const Base&>(before), static_cast<const Base&>(after)); });
  reflection::visit_materialized_members<T>([&]<class Declaration>(const auto&) {
   constexpr auto member = std::meta::reflect_constant(Declaration::pointer);
   if constexpr (member != std::meta::reflect_constant(&contracts::TrainViewState::output) && member != std::meta::reflect_constant(&contracts::TrainViewState::visualize_augmentation_in_explore))
    equal = equal && before.*Declaration::pointer == after.*Declaration::pointer;
  });
  return equal;
 };
 return compare(left, right);
}
[[nodiscard]] bool flat_value_is_null(const mmltk::frameworks::serialization::wire::FlatValue& value) {
 bool null = false;
 value.visit([&]<class Item>(const Item&) { null = std::same_as<std::remove_cvref_t<Item>, std::monostate>; });
 return null;
}
[[nodiscard]] bool apply_train_recipe_relation(contracts::GuiSettingsState& candidate, const std::span<const contracts::SettingsValueUpdate> updates) {
 using Relation = mmltk::frameworks::reflection::catalog_provider_relation<mmltk::backend::models::rfdetr::TrainRecipeCatalog>;
 constexpr auto selector = mmltk::frameworks::reflection::member_path<&contracts::GuiSettingsState::workflows, &contracts::WorkflowSettingsState::train, &contracts::TrainViewState::request,
  &mmltk::backend::models::rfdetr::TrainRequest::recipe, &mmltk::backend::models::rfdetr::TrainRecipeSettings::optimizer>;
 auto& request = candidate.workflows.train.request;
 const auto& recipe = mmltk::backend::models::rfdetr::train_recipe(request.recipe.optimizer);
 bool valid = true;
 std::array<bool, contracts::kMaxSettingsUpdates> relation_updates{};
 Relation::VisitMembers([&]<class Entry>() {
  constexpr auto destination = mmltk::frameworks::reflection::rebase_member_path<contracts::GuiSettingsState, mmltk::backend::models::rfdetr::TrainRecipeSettings>(selector, Entry::destination);
  constexpr auto path = mmltk::frameworks::reflection::reflected_member_path<contracts::GuiSettingsState, destination>();
  for (std::size_t update_index = 0U; update_index < updates.size(); ++update_index) {
   const auto& update = updates[update_index];
   if (update.path != path.view()) continue;
   relation_updates[update_index] = true;
   if (flat_value_is_null(update.value)) {
    Entry::transform::apply(mmltk::frameworks::reflection::access<mmltk::backend::models::rfdetr::TrainRecipeSettings, Entry::destination>(request.recipe),
     mmltk::frameworks::reflection::access<const mmltk::backend::models::rfdetr::TrainRecipeCatalogEntry, Entry::source>(recipe));
    Relation::template clear_override<Entry::destination>(request.recipe.overrides);
   } else {
    Relation::template set_override<Entry::destination>(request.recipe.overrides);
   }
  }
 });
 for (std::size_t index = 0U; index < updates.size(); ++index) {
  if (flat_value_is_null(updates[index].value) && !relation_updates[index]) valid = false;
  for (std::size_t prior = 0U; prior < index; ++prior) valid = valid && updates[index].path != updates[prior].path;
 }
 mmltk::backend::models::rfdetr::resolve_train_recipe(request.recipe);
 return valid;
}
[[nodiscard]] ExploreFilterPreferences explore_preferences(const contracts::ExploreViewState& explore) {
 ExploreFilterPreferences result{
  .class_catalog_identity = explore.class_catalog_identity,
 };
 contracts::ExploreSettingsProjection::Visit([&]<auto Setting, auto Filter>() {
  mmltk::frameworks::reflection::access<ExploreFilterUpdate, Filter>(result.policy) = mmltk::frameworks::reflection::access<const contracts::ExploreViewState, Setting>(explore);
 });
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
    if (values[index]) selection.classes.push_back(static_cast<std::uint32_t>(index));
  }
  return selection;
 };
 result.policy.filter.class_selection = project(explore.sample_classes);
 result.policy.overlay.class_selection = project(explore.overlay_classes);
 return result;
}
void install_explore_preferences(contracts::ExploreViewState& explore, const ExploreFilterUpdate& request) {
 contracts::ExploreSettingsProjection::Visit([&]<auto Setting, auto Filter>() {
  mmltk::frameworks::reflection::access<contracts::ExploreViewState, Setting>(explore) = mmltk::frameworks::reflection::access<const ExploreFilterUpdate, Filter>(request);
 });
 const auto install = [](auto& target, const ExploreClassSelection& selection) {
  target.fill(selection.mode == ExploreClassSelectionMode::All);
  if (selection.mode != ExploreClassSelectionMode::Subset) return;
  target.fill(false);
  for (const auto index : selection.classes) {
   if (index >= target.size()) throw contracts::InvalidIntentError("Explore class is outside settings capacity");
   target[index] = true;
  }
 };
 install(explore.sample_classes, request.filter.class_selection);
 install(explore.overlay_classes, request.overlay.class_selection);
}
void select_data_loading(contracts::GuiSettingsState& state, const mmltk::backend::data::SourceTransfer transfer) {
 mmltk::frameworks::reflection::visit_materialized_members<contracts::WorkflowSettingsState>([&]<class Declaration>(const auto&) {
  auto& workflow = state.workflows.*Declaration::pointer;
  if constexpr (requires { workflow.source_transfer; }) {
   workflow.source_transfer = transfer;
  } else if constexpr (requires { workflow.request.source_transfer; }) {
   workflow.request.source_transfer = transfer;
  }
  const auto select_calibration = [&](auto& deployment) {
   if (deployment.calibration) deployment.calibration->source_transfer = transfer;
  };
  if constexpr (requires { workflow.deployment.calibration; })
   select_calibration(workflow.deployment);
  else if constexpr (requires { workflow.request.deployment->calibration; }) {
   if (workflow.request.deployment) select_calibration(*workflow.request.deployment);
  }
 });
}
contracts::SettingsUiState project_settings(contracts::SettingsUiState result, const std::optional<mmltk::backend::data::SourceTransfer> override_loading) {
 if (override_loading) select_data_loading(result.settings_state, *override_loading);
 result.validation_source = contracts::resolve_validation_source(result.settings_state).native();
 result.explore_source = contracts::resolve_explore_source(result.settings_state);
 result.train_execution = mmltk::backend::models::rfdetr::derive_execution_facts(result.settings_state.workflows.train.request, result.revision);
 result.training_batch_distribution = mmltk::backend::models::rfdetr::TrainingBatchPartition(result.settings_state.workflows.train.request).distribution();
 result.training_validation_execution = mmltk::backend::models::rfdetr::derive_training_validation_facts(result.settings_state.workflows.train.request, result.revision);
 result.validation_execution = mmltk::backend::models::rfdetr::derive_execution_facts(result.settings_state.workflows.validate.request, result.revision);
 result.prediction_execution = mmltk::backend::models::rfdetr::derive_execution_facts(result.settings_state.workflows.predict.request, result.revision);
 return result;
}
bool snapshot_fits(contracts::SettingsUiState candidate, const std::optional<mmltk::backend::data::SourceTransfer> override_loading) {
 const auto projected = project_settings(std::move(candidate), override_loading);
 return frameworks::serialization::measure_transport(projected, {.max_bytes = contracts::kSettingsUiStateByteBudget, .max_items = contracts::kSettingsUiStateByteBudget}).has_value();
}
}  // namespace
SettingsSystem::SettingsSystem(SystemEventSink<event_type> events, std::vector<mmltk::frameworks::gpu::CudaDeviceFact> devices, const frameworks::gpu::DeviceDmaSession* memory,
 std::function<frameworks::gpu::CaptureGraphics()> graphics)
    : events_(std::move(events)), memory_(memory), graphics_(std::move(graphics)) {
 if (devices.size() > mmltk::frameworks::gpu::kCudaDeviceCapacity) throw std::invalid_argument("CUDA device inventory exceeds capacity");
 state_.cuda_devices = std::move(devices);
}
SettingsSystem::~SettingsSystem() {
 StopSetup();
 JoinSetup();
}
void SettingsSystem::StopSetup() noexcept {
 std::scoped_lock lock(setup_mutex_);
 setup_closed_ = true;
 cancel_setup_.request_stop();
 setup_thread_.request_stop();
}
void SettingsSystem::JoinSetup() noexcept {
 if (setup_thread_.joinable()) setup_thread_.join();
}
void SettingsSystem::inspect_local(contracts::SystemInfo& info) const {
 {
  std::scoped_lock lock(mutex_);
  info.source_override = source_transfer_override_;
  info.saved_explore = static_cast<const backend::data::DataLoadingOptions&>(state_.settings_state.workflows.explore);
 }
 if (memory_) info.devices = memory_->devices();
 info.readers = backend::data::CompiledSourceReader::active_routes(16, info.readers_truncated);
 if (info.devices.size() > frameworks::gpu::kCudaDeviceCapacity) throw contracts::FailedError("GPU DMA inventory exceeds capacity");
 info.restart_required = false;
 for (const auto& device : info.devices) {
  if (device.state == frameworks::gpu::DmaState::Revoked) {
   info.live_verified = false;
   info.restart_required = true;
  }
  if (info.live_verified && (device.identity.package != info.package || device.identity.boot != info.boot || device.state != frameworks::gpu::DmaState::CheckPending)) info.restart_required = true;
 }
 inspect_confirmations(info);
}
void SettingsSystem::inspect_confirmations(contracts::SystemInfo& info) const {
 using namespace frameworks::gpu;
 if (!usb_ && !desktop_) return;
 const auto session = graphics_ ? graphics_() : CaptureGraphics{};
 const auto status = [&](const std::optional<CaptureReceipt>& proof) {
  if (!proof) return DmaState::Unavailable;
  const bool current = proof->current(session) && std::ranges::any_of(info.devices, [&](const DmaCapability& device) { return proof->matches_exporter(device); });
  if (current) return DmaState::Qualified;
  if (info.phase == contracts::SetupPhase::Complete && info.action == contracts::SetupAction::Capture && info.nonce == proof->nonce) {
   info.phase = contracts::SetupPhase::Uncertain;
   info.detail = "Capture confirmation was withdrawn or replaced. Check setup and verify another Live run.";
  }
  return DmaState::Revoked;
 };
 info.usb_proof = status(usb_);
 info.desktop_proof = status(desktop_);
}
std::shared_ptr<frameworks::gpu::CaptureQualification> SettingsSystem::BeginCapture() {
 std::scoped_lock lock(setup_mutex_);
 if (!std::exchange(armed_, false)) {
  if (setup_busy_ && info_.action == contracts::SetupAction::Capture) throw contracts::BusyError("Capture verification is settling");
  return {};
 }
 if (cancel_setup_.stop_requested() || !qualification_ || !qualification_->current()) throw contracts::UnavailableError("Presentation changed. Arm capture again.");
 return qualification_;
}
contracts::SystemInfo SettingsSystem::Setup(contracts::SetupRequest request) {
 using contracts::SetupAction;
 using contracts::SetupPhase;
 require_loaded();
 std::scoped_lock lock(setup_mutex_);
 if (setup_closed_) throw contracts::UnavailableError("Setup is shutting down");
 if (request.action == SetupAction::Inspect) {
  if (!setup_busy_) {
   inspect_local(info_);
   ++info_.revision;
  }
  return info_;
 }
 if (request.action == SetupAction::Cancel) {
  if (!setup_busy_ || info_.operation != request.operation) throw contracts::InvalidIntentError("Setup is no longer active");
  armed_ = false;
  cancel_setup_.request_stop();
  return info_;
 }
 if (!frameworks::reflection::enum_contains(request.action)) throw contracts::InvalidIntentError("Unknown setup operation");
 if (setup_busy_) throw contracts::BusyError("Another setup operation is active");
 if (!request.revision || request.revision != info_.revision) throw contracts::InvalidIntentError("Refresh System Info before setup");
 std::shared_ptr<frameworks::gpu::CaptureQualification> qualification;
 if (request.action == SetupAction::Capture) {
  if (!memory_ || !graphics_) throw contracts::UnavailableError("Native capture is unavailable");
  qualification = std::make_shared<frameworks::gpu::CaptureQualification>(graphics_());
 }
 if (!setup_thread_.joinable()) setup_thread_ = std::jthread([this](std::stop_token stop) { setup_worker(stop); });
 cancel_setup_ = {};
 contracts::SystemInfo next{};
 next.revision = info_.revision + 1;
 next.operation = info_.operation + 1;
 next.action = request.action;
 next.phase = request.action == SetupAction::Check ? SetupPhase::Checking : request.action == SetupAction::Capture ? SetupPhase::WaitingForCapture : SetupPhase::Authorizing;
 inspect_local(next);
 qualification_ = std::move(qualification);
 armed_ = bool(qualification_);
 info_ = std::move(next);
 setup_busy_ = setup_pending_ = true;
 setup_ready_.notify_one();
 return info_;
}
void SettingsSystem::setup_progress(contracts::SystemInfo& info) {
 {
  std::scoped_lock lock(setup_mutex_);
  if (setup_closed_ || info.operation != info_.operation) return;
  setup_busy_ = info.phase == contracts::SetupPhase::Running || info.phase == contracts::SetupPhase::Authorizing;
  if (!setup_busy_) {
   qualification_.reset();
   armed_ = false;
  }
  info.revision = info_.revision + 1;
  info_ = info;
 }
 direct::PublishLazyNoexcept(events_, [&] { return event_type{SetupChanged{info}}; });
}
void SettingsSystem::setup_worker(std::stop_token stop) {
 using contracts::SetupAction;
 using contracts::SetupPhase;
 for (;;) {
  contracts::SystemInfo info;
  std::stop_source cancel;
  std::shared_ptr<frameworks::gpu::CaptureQualification> qualification;
  {
   std::unique_lock lock(setup_mutex_);
   if (!setup_ready_.wait(lock, stop, [&] { return setup_pending_; }) || setup_closed_) return;
   setup_pending_ = false;
   info = info_;
   cancel = cancel_setup_;
   if (info.action == SetupAction::Capture) qualification = qualification_;
  }
  try {
   utsname kernel{};
   if (::uname(&kernel) == 0) info.kernel = kernel.release;
   std::ifstream("/sys/module/nvidia/version") >> info.driver;
   try {
    const auto* layout = std::getenv("MMLTK_DMA_STORAGE_LAYOUT");
    if (!layout || !*layout) throw std::runtime_error("Storage profile not projected by wrapper");
    auto volumes = common::system::inspect_dma_storage(layout, true);
    if (volumes.size() > 16) throw std::runtime_error("Storage profile exceeds display capacity");
    info.volumes = std::move(volumes);
   } catch (const std::exception& error) { info.storage_refusal = std::string(error.what()).substr(0, 512); }
   try {
    const auto settings = materialization_facts();
    const auto& train = settings.settings.workflows.train;
    const auto directory = train.use_compiled_directory_defaults ? std::filesystem::path(train.compiled_dataset_dir) : std::filesystem::path(train.request.train_compiled_path).parent_path();
    if (!directory.empty() && std::filesystem::is_directory(directory)) {
     using backend::data::GenerationState;
     for (const auto& item : backend::data::inspect_tensor_generations(directory)) {
      switch (item.state) {
       case GenerationState::Pending: ++info.pending; break;
       case GenerationState::Published: ++info.published; break;
       case GenerationState::Previous: ++info.previous; break;
       case GenerationState::Damaged: ++info.damaged; break;
      }
     }
    } else
     info.recovery_refusal = "Compiled output directory unavailable";
   } catch (const std::exception& error) { info.recovery_refusal = std::string(error.what()).substr(0, 512); }
   const auto session = graphics_ ? graphics_() : frameworks::gpu::CaptureGraphics{};
   if (session.identity.empty()) throw std::runtime_error("No active presentation session");
   std::stop_callback withdrawn(session.withdrawn, [cancel]() mutable { cancel.request_stop(); });
   const auto action = [&] {
    using common::system::DmaAction;
    switch (info.action) {
     case SetupAction::Check: return DmaAction::check;
     case SetupAction::Install: return DmaAction::install;
     case SetupAction::Verify: return DmaAction::verify;
     case SetupAction::Restore: return DmaAction::restore;
     case SetupAction::Capture: return DmaAction::capture;
     case SetupAction::Inspect:
     case SetupAction::Cancel: break;
    }
    throw contracts::InvalidIntentError("Local setup control cannot reach the host");
   }();
   std::optional<frameworks::gpu::DmaIdentity> captured;
   const auto capture = [&] {
    std::array<std::byte, 16384> scratch{};
    const auto result = qualification->result(session.identity);
    captured = result.identity;
    return frameworks::serialization::reflected_json(result, scratch, {scratch.size(), 256}).dump();
   };
   if (qualification) {
    qualification->await_stop(cancel.get_token(), std::chrono::minutes(10));
    static_cast<void>(capture());
    info.phase = SetupPhase::Authorizing;
    setup_progress(info);
   }
   const auto reply = common::system::transact_dma_setup(
    {.action = action, .package = {}, .session = session.identity, .selection = std::string(frameworks::gpu::dma_package_selection()), .stop = cancel.get_token(), .authorized = [&] {
    info.phase = SetupPhase::Running;
    setup_progress(info);
   }, .capture = capture});
   const auto& result = reply.at("result");
   info.package = reply.at("package").get<std::string>();
   info.boot = reply.at("boot").get<std::string>();
   info.nonce = reply.at("nonce").get<std::string>();
   info.installed = reply.value("installed", result.value("installed", false));
   info.live_verified = info.action == SetupAction::Verify || result.value("verified", false);
   info.reboot_required = result.value("reboot_required", false);
   info.running_trial = info.action == SetupAction::Check ? result.at("trial").get<bool>() : info.live_verified || (info.action == SetupAction::Restore && info.reboot_required);
   info.armed_trial = result.value("armed", false);
   info.restored = info.action == SetupAction::Restore || result.value("restored", false);
   info.application_enrolled = reply.value("application_enrolled", result.value("application_enrolled", false));
   if (qualification) {
    try {
     if (!captured || !result.value("qualified", false)) throw std::runtime_error("Capture confirmation unavailable");
     auto proof = frameworks::gpu::committed_capture(captured->route);
     if (proof.nonce != info.nonce || proof.evidence.identity != *captured || !proof.current(session) || cancel.stop_requested())
      throw std::runtime_error("Capture confirmation no longer matches this request");
     (captured->route == frameworks::gpu::DmaRoute::Usb ? usb_ : desktop_) = std::move(proof);
    } catch (const std::exception& error) { throw common::system::DmaSetupUncertain(error.what()); }
    info.graphics_session = session.identity;
    info.detail = "Capture confirmed for this presentation session. Live checks the negotiated mode on every start.";
   }
   info.phase = SetupPhase::Complete;
   if (cancel.stop_requested() || graphics_().identity != session.identity) throw common::system::DmaSetupUncertain("Presentation changed during setup. Check current state.");
   inspect_local(info);
  } catch (const common::system::DmaSetupDenied& error) {
   info.phase = SetupPhase::Denied;
   info.detail = std::string(error.what()).substr(0, 512);
  } catch (const common::system::DmaSetupUncertain& error) {
   info.live_verified = false;
   info.phase = SetupPhase::Uncertain;
   info.detail = std::string(error.what()).substr(0, 512);
  } catch (const std::exception& error) {
   info.phase = cancel.stop_requested() ? SetupPhase::Cancelled : SetupPhase::Failed;
   info.detail = std::string(error.what()).substr(0, 512);
  }
  if (info.phase != SetupPhase::Complete) {
   try {
    inspect_confirmations(info);
   } catch (...) {
    if (usb_) info.usb_proof = frameworks::gpu::DmaState::Revoked;
    if (desktop_) info.desktop_proof = frameworks::gpu::DmaState::Revoked;
   }
  }
  setup_progress(info);
 }
}
services::SettingsMutationResult SettingsSystem::Load(services::SettingsLocation location, const std::optional<mmltk::backend::data::SourceTransfer> source_transfer_override) {
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  if (training_locked_) throw contracts::BusyError("settings load is locked during admitted training");
  if (!location.valid()) {
   std::scoped_lock lock(mutex_);
   terminal_ = {services::SettingsTerminal::Rejected, state_.revision, "invalid settings location"};
   result = terminal_;
  } else {
   auto loaded = services::SettingsStore::load(location.value());
   const auto profiles = live_profile_names(location);
   auto* value = loaded.settings.get();
   // A saved pixel mapping cannot authorize a new capture session after a settings reload.
   if (value) {
    for (auto& region : value->workflows.live.policy.regions) region.binding.geometry = {};
    for (auto& layer : value->workflows.live.policy.layers)
     if (layer.binding) layer.binding->geometry = {};
   }
   std::scoped_lock lock(mutex_);
   if (candidate_version_ == std::numeric_limits<std::uint64_t>::max()) {
    loaded_ = false;
    retryable_ = false;
    terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision, "settings candidate version exhausted"};
   } else if (!loaded.succeeded() || value == nullptr || !contracts::gui_settings_valid(*value)) {
    loaded_ = false;
    retryable_ = false;
    ++candidate_version_;
    terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision, contracts::bounded_compute_error(loaded.detail)};
   } else {
    contracts::SettingsUiState candidate{};
    candidate.live_profiles = profiles;
    candidate.cuda_devices = state_.cuda_devices;
    candidate.settings_state = std::move(*value);
    candidate.revision = std::max<std::uint64_t>(1U, std::max(state_.revision, loaded.revision_frontier));
    if (loaded_ && candidate.revision == state_.revision) {
     const auto next = contracts::next_compute_generation(state_.revision);
     if (!next) return {services::SettingsTerminal::PersistenceFailed, state_.revision, "settings revision exhausted"};
     candidate.revision = *next;
    }
    candidate.live_policy_version = candidate_version_ + 1;
    if (!snapshot_fits(candidate, source_transfer_override)) {
     ++candidate_version_;
     loaded_ = false;
     retryable_ = false;
     terminal_ = {services::SettingsTerminal::Rejected, state_.revision, "settings exceed the snapshot budget"};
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
 publish(result);
 return result;
}
void SettingsSystem::LockTrainingConfiguration(const std::uint64_t revision) {
 std::scoped_lock mutation_lock(mutation_mutex_);
 std::scoped_lock lock(mutex_);
 if (!loaded_ || revision != state_.revision) throw contracts::BusyError("training settings changed before admission");
 if (training_locked_) throw contracts::BusyError("training settings are already admitted");
 training_locked_ = true;
}
void SettingsSystem::UnlockTrainingConfiguration() noexcept {
 std::scoped_lock mutation_lock(mutation_mutex_);
 training_locked_ = false;
}
contracts::SettingsUiState SettingsSystem::Update(contracts::SettingsUpdateRequest request) { return Update(std::move(request), std::nullopt); }
contracts::SettingsUiState SettingsSystem::Update(contracts::SettingsUpdateRequest request, std::optional<CalibrationSourcePrecondition> source) {
 if (request.updates.empty() && !request.lane_configuration && !request.training_model_count) throw contracts::InvalidIntentError("invalid settings update");
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  auto candidate = mutation_candidate();
  if (source && contracts::settings_vocabulary::read_enum<backend::models::rfdetr::CalibrationSource>(candidate, source->path) != source->expected)
   throw contracts::InvalidIntentError("calibration source changed during selection");
  contracts::SettingsUpdateRequest ordinary;
  for (const auto& update : request.updates) {
   if (!flat_value_is_null(update.value)) ordinary.updates.push_back(update);
  }
  // Resolve global selectors and overrides before native growth copies the recipe.
  if ((!ordinary.updates.empty() && !contracts::apply_gui_settings_values(candidate, std::span{ordinary.updates}, false)) || !apply_train_recipe_relation(candidate, std::span{request.updates}))
   throw contracts::InvalidIntentError("invalid settings update");
  auto& training = candidate.workflows.train.request;
  if (request.lane_configuration) {
   const auto& previous = training.lane_configuration;
   const auto& replacement = *request.lane_configuration;
   if (mmltk::frameworks::reflection::validate_reflected_fields(replacement)) throw contracts::InvalidIntentError("invalid typed training lane configuration");
   if (replacement.next_model_id != previous.next_model_id || replacement.models.size() != previous.models.size())
    throw contracts::InvalidIntentError("use the native model-count operation to change training membership");
   for (std::size_t index = 0; index < replacement.models.size(); ++index)
    if (replacement.models[index].model_id != previous.models[index].model_id) throw contracts::InvalidIntentError("training model identities are native-owned");
   training.lane_configuration = std::move(*request.lane_configuration);
   for (auto& model : training.lane_configuration.models) mmltk::backend::models::rfdetr::resolve_train_recipe(model.recipe);
   if (!request.training_model_count && training.lane_configuration.mode != mmltk::backend::models::rfdetr::TrainLaneMode::SharedGradients) {
    if (training.lane_configuration.models.empty())
     mmltk::backend::models::rfdetr::resize_training_models(training.lane_configuration, static_cast<std::size_t>(training.lanes), training.recipe, training.seed);
    else
     training.lanes = static_cast<int>(training.lane_configuration.models.size());
   }
  }
  if (request.training_model_count) {
   if (*request.training_model_count == 0 || *request.training_model_count > mmltk::backend::models::rfdetr::kMaximumTrainingModels)
    throw contracts::InvalidIntentError("training model count must be between one and sixteen");
   for (const auto& update : request.updates)
    if (update.path == "workflows.train.request.lanes") throw contracts::InvalidIntentError("training model count and lane edits conflict");
   mmltk::backend::models::rfdetr::resize_training_models(training.lane_configuration, *request.training_model_count, training.recipe, training.seed);
   training.lanes = static_cast<int>(*request.training_model_count);
  }
  if (!contracts::gui_settings_valid(candidate)) throw contracts::InvalidIntentError("invalid settings update");
  (void)mmltk::backend::models::rfdetr::derive_execution_facts(candidate.workflows.train.request, 0);
  result = persist(std::move(candidate));
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
 return snapshot();
}
contracts::SettingsUiState SettingsSystem::Reset(contracts::SettingsResetRequest) {
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  if (training_locked_) throw contracts::BusyError("settings reset is locked during admitted training");
  {
   std::scoped_lock lock(mutex_);
   if (!loaded_) throw contracts::UnavailableError("settings are not loaded");
  }
  result = persist(contracts::default_gui_settings_state());
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
 return snapshot();
}
contracts::SettingsUiState SettingsSystem::LiveProfile(contracts::LiveProfileRequest request) {
 if (!valid_profile_name(request.profile.name) || !frameworks::reflection::enum_contains(request.operation)) throw contracts::InvalidIntentError("Invalid Live profile name");
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  auto candidate = mutation_candidate();
  const auto directory = live_profile_directory(location_);
  const auto path = directory / (request.profile.name + ".json");
  auto profiles = live_profile_names(location_);
  const auto limits = contracts::kLiveSettingsPersistenceLimits;
  if (request.operation == contracts::LiveProfileOperation::Save) {
   if (std::ranges::find(profiles, request.profile) == profiles.end()) {
    if (profiles.size() == contracts::kLiveProfileCapacity) throw contracts::InvalidIntentError("Live profile capacity reached");
    profiles.push_back(request.profile);
    std::ranges::sort(profiles, {}, &contracts::LiveProfileName::name);
   }
   auto proposed = snapshot();
   proposed.live_profiles = profiles;
   if (!snapshot_fits(proposed, {})) throw contracts::InvalidIntentError("Live profiles exceed the settings snapshot budget");
   std::vector<std::byte> scratch(limits.max_bytes);
   const auto encoded = frameworks::serialization::reflected_json(LiveProfileRecord{.live = candidate.workflows.live}, scratch, limits).dump();
   if (encoded.size() > limits.max_bytes) throw contracts::InvalidIntentError("Live profile exceeds the persistence budget");
   std::filesystem::create_directories(directory);
   common::io::throw_on_json_write_failure(common::io::write_json_text_file_atomic(path, encoded), path, "Save Live profile");
  } else {
   std::ifstream input(path, std::ios::binary | std::ios::ate);
   if (!input) throw contracts::FailedError("Cannot open Live profile");
   const auto length = input.tellg();
   if (length <= 0 || length > static_cast<std::streamoff>(limits.max_bytes)) throw contracts::InvalidIntentError("Invalid Live profile size");
   std::string encoded(static_cast<std::size_t>(length), '\0');
   input.seekg(0);
   if (!input.read(encoded.data(), length)) throw contracts::FailedError("Cannot read Live profile");
   auto document = frameworks::serialization::parse_bounded_json(encoded, limits);
   std::vector<std::byte> scratch(limits.max_bytes);
   frameworks::serialization::complete_reflected_json(document.at("live"), contracts::LiveViewState{}, scratch, limits);
   auto record = frameworks::serialization::decode_reflected_json<LiveProfileRecord>(document.dump(), limits);
   candidate.workflows.live = std::move(record.live);
   candidate.workflows.live.reuse_spatial_bindings = true;
   // A saved session identity never authorizes a different capture. Live binds
   // these recipes after it admits the same source kind and pixel geometry.
   for (auto& region : candidate.workflows.live.policy.regions) region.binding.geometry = {};
   for (auto& layer : candidate.workflows.live.policy.layers)
    if (layer.binding) layer.binding->geometry = {};
   if (!contracts::gui_settings_valid(candidate)) throw contracts::InvalidIntentError("Invalid Live profile settings");
  }
  result = persist(std::move(candidate), false, std::move(profiles));
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
 return snapshot();
}
void SettingsSystem::BindLiveProfile(const backend::media::live::LiveSpatialBinding& binding) {
 if (!binding.valid() || !binding.geometry.session) return;
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  auto candidate = mutation_candidate();
  auto& live = candidate.workflows.live;
  if (!live.reuse_spatial_bindings) return;
  bool changed = false;
  const auto bind = [&](auto& saved) {
   if (saved.source == binding.source && saved.source_extent == binding.source_extent && saved.sampled == binding.sampled && saved.geometry != binding.geometry) {
    saved = binding;
    changed = true;
   }
  };
  for (auto& region : live.policy.regions) bind(region.binding);
  for (auto& layer : live.policy.layers)
   if (layer.binding) bind(*layer.binding);
  if (!changed) return;
  result = persist(std::move(candidate));
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
}
services::SettingsMutationResult SettingsSystem::Retry() {
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  contracts::GuiSettingsState candidate;
  {
   std::scoped_lock lock(mutex_);
   if (!retryable_) return terminal_;
   candidate = retry_snapshot_;
  }
  result = persist(std::move(candidate));
 }
 publish(result);
 return result;
}
contracts::GuiSettingsState SettingsSystem::mutation_candidate() const {
 std::scoped_lock lock(mutex_);
 if (!loaded_) throw contracts::UnavailableError("settings are not loaded");
 return state_.settings_state;
}
services::SettingsMutationResult SettingsSystem::persist(contracts::GuiSettingsState candidate, const bool preserve_retry_on_failure, std::optional<std::vector<contracts::LiveProfileName>> profiles) {
 services::SettingsMutationResult result;
 services::SettingsLocation location{std::string_view{}};
 std::uint64_t revision = 0;
 std::uint64_t candidate_version = 0U, live_version = 0U;
 contracts::SettingsUiState proposed_snapshot;
 std::optional<mmltk::backend::data::SourceTransfer> loading_override;
 {
  std::scoped_lock lock(mutex_);
  // All mutation entries converge here after applying native derivations. The
  // admitted request and model selection stay fixed; UI/output/history settings
  // remain independently editable, including persistence retries and Explore.
  const auto& admitted = state_.settings_state.workflows.train;
  const auto& proposed = candidate.workflows.train;
  if (training_locked_ && !same_training_configuration(proposed, admitted)) throw contracts::BusyError("training configuration is locked during an admitted run");
  if (!loaded_ || !location_.valid()) {
   terminal_ = {services::SettingsTerminal::NotLoaded, state_.revision, "settings are not loaded"};
  } else if (state_.revision == std::numeric_limits<std::uint64_t>::max()) {
   terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision, "settings revision exhausted"};
  } else if (candidate_version_ == std::numeric_limits<std::uint64_t>::max()) {
   terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision, "settings candidate version exhausted"};
  } else {
   location = location_;
   revision = state_.revision + 1U;
   candidate_version = candidate_version_ + 1U;
   const bool live_changed = state_.settings_state.workflows.live.policy != candidate.workflows.live.policy || !same_live_model(state_.settings_state, candidate);
   live_version = live_changed ? candidate_version : state_.live_policy_version;
   proposed_snapshot.cuda_devices = state_.cuda_devices;
   proposed_snapshot.live_profiles = profiles ? *profiles : state_.live_profiles;
   loading_override = source_transfer_override_;
   proposed_snapshot.live_policy_version = live_version;
   proposed_snapshot.revision = revision;
  }
  result = terminal_;
 }
 if (revision == 0) return result;
 proposed_snapshot.settings_state = candidate;
 if (!snapshot_fits(std::move(proposed_snapshot), loading_override)) throw contracts::InvalidIntentError("settings exceed the snapshot budget");
 const auto saved = services::SettingsStore::save(location.value(), candidate, revision);
 {
  std::scoped_lock lock(mutex_);
  if (!saved.succeeded() || saved.revision != revision) {
   if (!preserve_retry_on_failure) {
    retry_snapshot_ = std::move(candidate);
    retryable_ = true;
    candidate_version_ = candidate_version;
   }
   terminal_ = {services::SettingsTerminal::PersistenceFailed, state_.revision, contracts::bounded_compute_error(saved.detail)};
  } else {
   state_.settings_state = std::move(candidate);
   if (profiles) state_.live_profiles = std::move(*profiles);
   state_.revision = revision;
   state_.live_policy_version = live_version;
   retry_snapshot_ = {};
   retryable_ = false;
   candidate_version_ = candidate_version;
   terminal_ = {services::SettingsTerminal::Applied, revision, {}};
  }
  result = terminal_;
 }
 return result;
}
void SettingsSystem::publish(const services::SettingsMutationResult& result) noexcept {
 if (result.applied()) direct::PublishLazyNoexcept(events_, [this] { return event_type{SettingsChanged{snapshot()}}; });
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
 if (!loaded_) throw contracts::UnavailableError("settings are not loaded");
}
contracts::SettingsMaterializationFacts SettingsSystem::materialization_facts() const {
 std::scoped_lock lock(mutex_);
 auto settings = state_.settings_state;
 if (source_transfer_override_) select_data_loading(settings, *source_transfer_override_);
 return {std::move(settings), state_.revision, loaded_};
}
contracts::ProviderPreferences SettingsSystem::provider_preferences() const {
 std::scoped_lock lock(mutex_);
 contracts::ProviderPreferences result;
 if (!loaded_) return result;
 const auto& train = state_.settings_state.workflows.train;
 result.image = train.remote_container_image;
 result.template_text = train.remote_launch_template;
 for (std::size_t index = 0; index < train.remote_family_enabled.size(); ++index)
  if (train.remote_family_enabled[index])
   if (const auto family = contracts::provider_gpu_family_from_index(index)) result.families.push_back(*family);
 return result;
}
bool SettingsSystem::PublishForLiveSettings(std::uint64_t version, const backend::media::live::LiveDisplaySettings& display, bool enabled, std::function_ref<void()> publish) const {
 std::lock_guard lock(mutex_);
 const auto& live = state_.settings_state.workflows.live;
 if (version != state_.live_policy_version || display != live.display || enabled != live.enable_model) return false;
 publish();
 return true;
}
LivePolicyCandidate SettingsSystem::live_policy_candidate() const {
 std::scoped_lock lock(mutex_);
 if (!loaded_) throw contracts::UnavailableError("settings are not loaded");
 const auto& live = state_.settings_state.workflows.live;
 return {state_.live_policy_version, live.display.confidence, live.policy};
}
LivePolicyCandidate SettingsSystem::CommitLivePolicy(const std::uint64_t version, const backend::media::live::LivePolicyMutation& edit) {
 auto candidate = live_policy_candidate();
 if (candidate.version != version) throw contracts::BusyError("Live policy edit is stale");
 const bool valid = contracts::apply_live_policy_edit(candidate.policy, edit);
 return PersistLivePolicy(candidate, valid);
}
LivePolicyCandidate SettingsSystem::PublishLivePolicy(const LivePolicyCandidate& policy) { return PersistLivePolicy(policy, true); }
void SettingsSystem::SaveLiveCrops(std::vector<backend::media::live::LiveCropPlacement> crops) {
 services::SettingsMutationResult result;
 {
  std::scoped_lock lock(mutation_mutex_);
  auto candidate = mutation_candidate();
  if (candidate.workflows.live.capture_regions == crops) return;
  candidate.workflows.live.capture_regions = std::move(crops);
  if (!contracts::gui_settings_valid(candidate)) throw contracts::InvalidIntentError("Live crop layout is invalid");
  result = persist(std::move(candidate));
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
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
   if (!loaded_) throw contracts::UnavailableError("settings are not loaded");
   if (next.version != state_.live_policy_version) throw contracts::BusyError("Live policy edit is stale");
   const auto& installed = state_.settings_state;
   if (retryable_ && !same_live_model(retry_snapshot_, installed)) throw contracts::BusyError(pending_conflict);
   candidate = retryable_ ? retry_snapshot_ : installed;
   // Ordered positions belong to the installed version, including on resubmission.
   if (retryable_ && candidate.workflows.live.policy != installed.workflows.live.policy) pending_policy = std::exchange(candidate.workflows.live.policy, installed.workflows.live.policy);
  }
  candidate.workflows.live.policy = next.policy;
  if (pending_policy && (!valid || *pending_policy != candidate.workflows.live.policy)) throw contracts::BusyError(pending_conflict);
  if (!valid || !contracts::gui_settings_valid(candidate)) throw contracts::InvalidIntentError("Live policy edit is invalid or exceeds its budget");
  result = persist(std::move(candidate));
  if (result.applied()) accepted = live_policy_candidate();
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
 return accepted;
}
ExploreSettingsCandidate SettingsSystem::explore_settings_candidate() const {
 std::scoped_lock lock(mutex_);
 if (!loaded_) throw contracts::UnavailableError("settings are not loaded");
 const auto& settings = retryable_ ? retry_snapshot_ : state_.settings_state;
 auto loading = static_cast<mmltk::backend::data::DataLoadingOptions>(settings.workflows.explore);
 if (source_transfer_override_) loading.source_transfer = *source_transfer_override_;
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
ExploreSettingsCandidate SettingsSystem::Update(const ExploreSettingsCandidate& installed, const ExploreSettingsEdit& edit) {
 services::SettingsMutationResult result;
 {
  std::scoped_lock mutation_lock(mutation_mutex_);
  contracts::GuiSettingsState candidate;
  {
   std::scoped_lock lock(mutex_);
   if (!loaded_) throw contracts::UnavailableError("settings are not loaded");
   if (installed.version != candidate_version_) throw contracts::BusyError("Explore settings candidate is stale");
   candidate = retryable_ ? retry_snapshot_ : state_.settings_state;
  }
  if (edit.class_catalog_identity && !edit.preferences) throw contracts::InvalidIntentError("Explore preferences are invalid");
  if (edit.preferences) install_explore_preferences(candidate.workflows.explore, *edit.preferences);
  if (edit.augmentation_enabled) candidate.workflows.train.visualize_augmentation_in_explore = *edit.augmentation_enabled;
  if (edit.show_original_dimensions) candidate.workflows.explore.show_original_dimensions = *edit.show_original_dimensions;
  if (edit.class_catalog_identity) candidate.workflows.explore.class_catalog_identity = *edit.class_catalog_identity;
  if (!contracts::gui_settings_valid(candidate)) {
   const auto detail = edit.class_catalog_identity      ? "Explore preferences are invalid"
                       : edit.preferences               ? (edit.augmentation_enabled ? "Explore product preferences are invalid" : "Explore filter preferences are invalid")
                        : edit.show_original_dimensions ? "Explore detail settings are invalid"
                                                        : "Explore augmentation settings are invalid";
   throw contracts::InvalidIntentError(detail);
  }
  result = persist(std::move(candidate), edit.class_catalog_identity.has_value());
 }
 publish(result);
 if (!result.applied()) throw contracts::FailedError(result.detail);
 return explore_settings_candidate();
}
}  // namespace mmltk::controller
