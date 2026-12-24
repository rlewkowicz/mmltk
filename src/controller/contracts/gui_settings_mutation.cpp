#include "src/controller/contracts/gui_settings_mutation.h"
#include "src/backend/ml/runtime/analysis_shape.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <expected>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <tuple>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
#include <tuple>
#include "mmltk/frameworks/reflection/member_path.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/models/rfdetr/contract/training_supervision.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/gui_settings_states.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/contracts/settings_commands.h"
#include "src/controller/contracts/settings_vocabulary.h"
#include "src/controller/contracts/view_state.h"
#include "src/controller/contracts/workflow_output.h"
#include "src/frameworks/reflection/field_policy.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
#include "src/frameworks/serialization/serialization.h"
namespace mmltk::controller::contracts {
namespace {
inline constexpr std::size_t kGuiSettingsMutableLeafCount = settings_vocabulary::mutable_leaf_count<GuiSettingsState>();
static_assert(mmltk::frameworks::reflection::reflected_defaults_are_valid<UiSettingsState>());
template <class T>
using IsStdArray = settings_vocabulary::is_array<T>;
template <class T>
using IsOptional = settings_vocabulary::is_optional<T>;
template <class T>
using IsStdVector = settings_vocabulary::is_vector<T>;
template <class T, class Source>
[[nodiscard]] std::expected<void, SettingsMutationError> assign_flat_scalar(T& destination, const Source& source) {
 using U = std::remove_cvref_t<T>;
 using V = std::remove_cvref_t<Source>;
 if constexpr (IsOptional<U>::value) {
  if constexpr (std::same_as<V, std::monostate>) {
   destination.reset();
   return {};
  } else if constexpr (std::same_as<U, std::optional<mmltk::backend::models::rfdetr::InferenceArtifactKind>> && std::same_as<V, std::string>) {
   try {
    destination = mmltk::backend::models::rfdetr::parse_inference_backend(source);
    return {};
   } catch (const std::invalid_argument&) { return std::unexpected(SettingsMutationError::OutOfRange); }
  } else {
   typename U::value_type candidate{};
   auto result = assign_flat_scalar(candidate, source);
   if (result) destination = std::move(candidate);
   return result;
  }
 } else if constexpr (std::same_as<U, bool>) {
  if constexpr (std::same_as<V, bool>) {
   destination = source;
   return {};
  }
 } else if constexpr (std::same_as<U, std::string>) {
  if constexpr (std::same_as<V, std::string>) {
   destination = source;
   return {};
  }
 } else if constexpr (std::same_as<U, std::filesystem::path>) {
  if constexpr (std::same_as<V, std::string>) {
   destination = source;
   return {};
  }
 } else if constexpr (std::is_enum_v<U>) {
  if constexpr (std::same_as<V, std::string>) {
   bool matched = false;
   settings_vocabulary::for_each_enumerator<U>([&](const std::string_view name, const U enumerator) {
    if (source == name) {
     destination = enumerator;
     matched = true;
    }
   });
   return matched ? std::expected<void, SettingsMutationError>{} : std::unexpected(SettingsMutationError::OutOfRange);
  } else if constexpr (std::same_as<V, std::int64_t> || std::same_as<V, std::uint64_t>) {
   using Storage = std::underlying_type_t<U>;
   if (!std::in_range<Storage>(source)) return std::unexpected(SettingsMutationError::OutOfRange);
   const U candidate = static_cast<U>(static_cast<Storage>(source));
   bool known = false;
   settings_vocabulary::for_each_enumerator<U>([&](const std::string_view, const U enumerator) { known = known || candidate == enumerator; });
   if (!known) return std::unexpected(SettingsMutationError::OutOfRange);
   destination = candidate;
   return {};
  }
 } else if constexpr (std::integral<U>) {
  if constexpr (std::same_as<V, std::int64_t> || std::same_as<V, std::uint64_t>) {
   if (!std::in_range<U>(source)) return std::unexpected(SettingsMutationError::OutOfRange);
   destination = static_cast<U>(source);
   return {};
  }
 } else if constexpr (std::floating_point<U>) {
  if constexpr (std::same_as<V, double> || std::same_as<V, std::int64_t> || std::same_as<V, std::uint64_t>) {
   const double converted = static_cast<double>(source);
   if (!std::isfinite(converted) || converted < static_cast<double>(std::numeric_limits<U>::lowest()) || converted > static_cast<double>(std::numeric_limits<U>::max())) {
    return std::unexpected(SettingsMutationError::OutOfRange);
   }
   const U narrowed = static_cast<U>(source);
   if constexpr (!std::same_as<V, double>) {
    if (static_cast<long double>(narrowed) != static_cast<long double>(source)) return std::unexpected(SettingsMutationError::OutOfRange);
   }
   if (!std::isfinite(narrowed)) { return std::unexpected(SettingsMutationError::OutOfRange); }
   destination = narrowed;
   return {};
  }
 }
 return std::unexpected(SettingsMutationError::TypeMismatch);
}
template <class T>
[[nodiscard]] std::expected<void, SettingsMutationError> assign_flat_leaf(T& destination, const mmltk::frameworks::serialization::wire::FlatValue& value) {
 using U = std::remove_cvref_t<T>;
 return value.visit([&]<class Source>(const Source& source) -> std::expected<void, SettingsMutationError> {
  using V = std::remove_cvref_t<Source>;
  if constexpr (requires(const V& values) {
                 values.begin();
                 values.end();
                } && !std::same_as<V, std::string> && !std::same_as<V, mmltk::frameworks::serialization::wire::ByteBuffer>) {
   if constexpr (IsStdArray<U>::value) {
    if (source.size() != IsStdArray<U>::size) { return std::unexpected(SettingsMutationError::OutOfRange); }
    U candidate{};
    for (std::size_t index = 0U; index < source.size(); ++index) {
     const auto result = std::visit([&](const auto& scalar) { return assign_flat_scalar(candidate[index], scalar); }, source[index]);
     if (!result) return result;
    }
    destination = std::move(candidate);
    return {};
   } else if constexpr (IsStdVector<U>::value) {
    U candidate;
    if constexpr (requires { candidate.reserve(source.size()); }) candidate.reserve(source.size());
    for (const auto& item : source) {
     typename U::value_type converted{};
     const auto result = std::visit([&](const auto& scalar) { return assign_flat_scalar(converted, scalar); }, item);
     if (!result) return result;
     candidate.push_back(std::move(converted));
    }
    destination = std::move(candidate);
    return {};
   }
   return std::unexpected(SettingsMutationError::TypeMismatch);
  } else {
   return assign_flat_scalar(destination, source);
  }
 });
}
template <class T>
[[nodiscard]] std::expected<void, SettingsMutationError> assign_flat_path(T& destination, const std::string_view path, const mmltk::frameworks::serialization::wire::FlatValue& value) {
 if (path.empty()) return assign_flat_leaf(destination, value);
 using U = std::remove_cvref_t<T>;
 if constexpr (std::is_arithmetic_v<U> || std::is_enum_v<U> || std::same_as<U, std::string> || std::same_as<U, std::filesystem::path> || IsOptional<U>::value || IsStdArray<U>::value ||
               IsStdVector<U>::value) {
  return std::unexpected(SettingsMutationError::InvalidPath);
 } else {
  std::expected<void, SettingsMutationError> result = std::unexpected(SettingsMutationError::InvalidPath);
  const bool found = settings_vocabulary::visit_mutable_path(destination, path, [&](const std::string_view, auto& leaf) { result = assign_flat_leaf(leaf, value); });
  return found ? result : std::unexpected(SettingsMutationError::InvalidPath);
 }
}
[[nodiscard]] bool valid_source(const SourceSelectionState& source) noexcept {
 return (source.crop_width == 0 || (source.crop_width <= source.capture_width && source.crop_x <= source.capture_width - source.crop_width)) &&
        (source.crop_height == 0 || (source.crop_height <= source.capture_height && source.crop_y <= source.capture_height - source.crop_height));
}
template <class Request>
[[nodiscard]] bool valid_execution_products(const Request& request) noexcept {
 if (!request.valid_source_transfer()) return false;
 try {
  (void)mmltk::backend::models::rfdetr::derive_execution_facts(request, 0);
  if constexpr (std::same_as<Request, mmltk::backend::models::rfdetr::TrainRequest>) (void)mmltk::backend::models::rfdetr::derive_training_validation_facts(request, 0);
  return true;
 } catch (...) { return false; }
}
[[nodiscard]] bool valid_train(const TrainViewState& train) noexcept {
 const auto& request = train.request;
 if (!valid_execution_products(request) || mmltk::frameworks::reflection::validate_reflected_fields(train.compile_output) ||
     !mmltk::frameworks::reflection::enum_contains(train.compile_output.format) || !mmltk::frameworks::reflection::enum_contains(train.compile_output.backend))
  return false;
 try {
  mmltk::backend::models::rfdetr::validate_train_placement(request);
 } catch (...) { return false; }
 const bool valid_distributed = !request.distributed_worker && request.distributed_rank == 0 && request.distributed_world_size == 1 && request.distributed_store_path.empty();
 return !request.device_ids.empty() && request.resolution > 0 && !mmltk::frameworks::reflection::validate_reflected_fields(request) &&
        mmltk::frameworks::reflection::unique_nonnegative_identifiers(request.device_ids) && mmltk::backend::models::rfdetr::train_recipe_valid(request.recipe) &&
        mmltk::backend::models::rfdetr::gpu_augmentation_relationships_valid(request.gpu_augmentation) &&
        mmltk::backend::models::rfdetr::training_supervision_config_valid(request.training_supervision) && valid_distributed;
}
[[nodiscard]] bool valid_validate(const ValidateViewState& validate) noexcept {
 return valid_execution_products(validate.request) && !mmltk::frameworks::reflection::validate_reflected_fields(validate.request);
}
[[nodiscard]] bool valid_predict(const PredictViewState& predict) noexcept {
 const auto& request = predict.request;
 return valid_execution_products(request) && !mmltk::frameworks::reflection::validate_reflected_fields(request) && request.resolution > 0 && request.compiled_path.empty() &&
        request.image_inputs.empty() && valid_source(predict.source);
}
[[nodiscard]] bool selected_model_artifact_available(const ModelArtifactSelectionState& artifacts) noexcept {
 switch (artifacts.input) {
  case ModelArtifactInputKind::Weights: return !artifacts.weights_path.empty();
  case ModelArtifactInputKind::Onnx: return !artifacts.onnx_path.empty();
  case ModelArtifactInputKind::TensorRt: return !artifacts.tensorrt_path.empty();
  case ModelArtifactInputKind::None: return false;
 }
 return false;
}
[[nodiscard]] bool valid_model_selection_draft(const ModelArtifactSelectionState& artifacts, const bool concrete_compatible) noexcept {
 if (mmltk::backend::models::rfdetr::find_preset_catalog_entry(artifacts.preset_name) == nullptr || artifacts.resolution <= 0) { return false; }
 if (artifacts.input == ModelArtifactInputKind::None) return true;
 return concrete_compatible && (artifacts.source != ModelSelectionSource::Custom || selected_model_artifact_available(artifacts));
}
[[nodiscard]] bool valid_model_selection_relations(const GuiSettingsState& state) noexcept {
 std::array<bool, kFeatureCount> valid{}, required{};
 ModelSelectionRelation::VisitRows([&]<class Relation>(const ModelSelectionCompatibility& row) {
  constexpr auto index = static_cast<std::size_t>(Relation::workflow);
  required[index] = true;
  if (valid[index]) return;
  const auto source = Relation::source(state);
  const auto input = Relation::input(state);
  const auto& preset = Relation::preset(state);
  const auto resolution = Relation::resolution(state);
  const auto& artifact = Relation::artifact(state);
  if (mmltk::backend::models::rfdetr::find_preset_catalog_entry(preset) == nullptr || resolution <= 0) return;
  if (input == ModelArtifactInputKind::None) {
   valid[index] = true;
   return;
  }
  if (input != row.input || !model_selection_source_allowed(row, source) || (source == ModelSelectionSource::Custom && artifact.empty())) return;
  valid[index] = true;
 });
 return valid == required;
}
[[nodiscard]] bool valid_annotation_model_selection(const ModelArtifactSelectionState& artifacts) noexcept {
 const bool compatible = artifacts.source == ModelSelectionSource::Canonical ? artifacts.input == ModelArtifactInputKind::Weights
                                                                             : artifacts.source == ModelSelectionSource::Custom && artifacts.input != ModelArtifactInputKind::None;
 return valid_model_selection_draft(artifacts, compatible);
}
namespace live = backend::media::live;
[[nodiscard]] bool valid_live_policy(const live::LiveDetectionPolicy& policy) {
 if (frameworks::reflection::validate_reflected_fields(policy)) return false;
 std::unordered_map<std::uint64_t, std::unordered_set<std::string_view>> classes;
 for (const auto& entry : policy.classes)
  if (!entry.key.valid() || !classes[entry.key.catalog].insert(entry.key.name.value).second) return false;
 std::unordered_set<std::uint32_t> rules, layers;
 const auto within_sample = [](const backend::imaging::VisualRegion area, const live::LiveSpatialBinding& binding) {
  if (area.x < binding.sampled.x || area.y < binding.sampled.y) return false;
  const backend::imaging::VisualRegion local{area.x - binding.sampled.x, area.y - binding.sampled.y, area.width, area.height};
  return binding.valid() && local.fits_within({binding.sampled.width, binding.sampled.height});
 };
 for (const auto& entry : policy.regions) {
  if (!entry.id.value || !rules.insert(entry.id.value).second || !within_sample(entry.area, entry.binding) || (entry.target ? !entry.target->valid() : entry.kind == live::LiveRuleKind::Allowed))
   return false;
 }
 for (const auto& layer : policy.layers) {
  if (!layer.id.value || !layers.insert(layer.id.value).second || !layer.recipe.valid() || (layer.target && !layer.target->valid())) return false;
  if (layer.binding && !layer.binding->valid()) return false;
  if (layer.outside_domain && !layer.domain) return false;
  if (layer.domain && (!layer.binding || !within_sample(*layer.domain, *layer.binding))) return false;
  if (layer.create_mask && (!layer.target || !layer.domain || layer.outside_domain || layer.detection_domain)) return false;
  for (const auto& seed : layer.recipe.seeds)
   if (!layer.binding || seed.x >= layer.binding->sampled.width || seed.y >= layer.binding->sampled.height) return false;
 }
 return true;
}
template <class Sequence, class Edit>
bool apply_ordered_edit(Sequence& entries, const Edit& edit, std::size_t capacity) {
 using live::LiveListOperation;
 const auto index = edit.index;
 if (edit.value.has_value() != (edit.operation == LiveListOperation::Insert || edit.operation == LiveListOperation::Replace)) return false;
 switch (edit.operation) {
  case LiveListOperation::Insert:
   if (index > entries.size() || entries.size() == capacity) return false;
   entries.insert(entries.begin() + index, *edit.value);
   break;
  case LiveListOperation::Replace:
   if (index >= entries.size()) return false;
   if constexpr (requires { edit.value->id; }) {
    if (entries[index].id != edit.value->id) return false;
   }
   if constexpr (requires { edit.value->key; }) {
    if (entries[index].key != edit.value->key) return false;
   }
   entries[index] = *edit.value;
   break;
  case LiveListOperation::Remove:
   if (index >= entries.size()) return false;
   entries.erase(entries.begin() + index);
   break;
  case LiveListOperation::Move: {
   const auto to = edit.destination;
   if (index >= entries.size() || to >= entries.size()) return false;
   auto first = entries.begin() + std::min(index, to), last = entries.begin() + std::max(index, to) + 1;
   std::rotate(first, index < to ? first + 1 : last - 1, last);
   break;
  }
  case LiveListOperation::Reset: entries.clear(); break;
  default: return false;
 }
 return true;
}
[[nodiscard]] bool valid_live_settings(const LiveViewState& live_settings) noexcept {
 try {
  const auto& samples = live_settings.samples;
  return live_settings.capture_transport.valid_order() && live_settings.capture_crop.valid() && live_settings.capture_regions.size() <= backend::ml::runtime::kMaximumAnalysisRegions &&
         samples.custom.valid() && !samples.destination.empty() && samples.destination.find('\0') == std::string::npos && samples.bin_override.find('\0') == std::string::npos &&
         valid_live_policy(live_settings.policy) && live_settings_fit_persistence(live_settings);
 } catch (...) { return false; }
}
[[nodiscard]] bool valid_settings(const GuiSettingsState& state) noexcept {
 return !mmltk::frameworks::reflection::validate_reflected_fields(state).has_value() && valid_train(state.workflows.train) && valid_validate(state.workflows.validate) &&
        valid_predict(state.workflows.predict) && valid_live_settings(state.workflows.live) && valid_source(state.workflows.annotate.source) && state.workflows.explore.valid_source_transfer() &&
        state.workflows.explore.min_instances <= state.workflows.explore.max_instances && state.workflows.explore.min_compiled_index <= state.workflows.explore.max_compiled_index &&
        valid_annotation_model_selection(model_artifacts(state.workflows.annotate)) && valid_model_selection_relations(state);
}
[[nodiscard]] std::filesystem::path effective_train_validation_path(const TrainViewState& train) {
 return train.use_compiled_directory_defaults ? std::filesystem::path{train.compiled_dataset_dir} / "val.bin" : train.request.val_compiled_path;
}
void apply_compiled_directory_defaults(TrainViewState& train) {
 if (!train.use_compiled_directory_defaults) return;
 const std::filesystem::path directory{train.compiled_dataset_dir};
 train.request.train_compiled_path = directory / "train.bin";
 train.request.val_compiled_path = effective_train_validation_path(train);
}
void normalize_canonical_source_transitions(const GuiSettingsState& installed, GuiSettingsState& candidate) noexcept {
 mmltk::frameworks::reflection::visit_materialized_members<WorkflowSettingsState>([&]<class Workflow>(const auto&) {
  if constexpr (ModelArtifactSelectionView<typename Workflow::member_type>) {
   const auto& old = installed.workflows.*Workflow::pointer;
   auto& next = candidate.workflows.*Workflow::pointer;
   if (old.model_source != ModelSelectionSource::Canonical && next.model_source == ModelSelectionSource::Canonical) next.model_input = ModelArtifactInputKind::Weights;
  }
 });
}
void apply_output_selections(GuiSettingsState& candidate, const std::span<const std::string_view> supplied_paths) {
 using namespace mmltk::frameworks::reflection;
 visit_materialized_members<WorkflowSettingsState>([&]<class Workflow>(const auto&) {
  visit_materialized_members<typename Workflow::member_type>([&]<class Member>(const auto&) {
   if constexpr (std::same_as<typename Member::member_type, WorkflowOutputSelection>) {
    constexpr auto directory = reflected_member_path<GuiSettingsState, member_path<&GuiSettingsState::workflows, Workflow::pointer, Member::pointer, &WorkflowOutputSelection::directory>>();
    constexpr auto automatic = reflected_member_path<GuiSettingsState, member_path<&GuiSettingsState::workflows, Workflow::pointer, Member::pointer, &WorkflowOutputSelection::automatic>>();
    // Supplying a directory is a manual selection even when its bytes are unchanged.
    // An explicitly supplied policy takes precedence regardless of update order.
    if (std::ranges::contains(supplied_paths, directory.view()) && !std::ranges::contains(supplied_paths, automatic.view())) {
     (candidate.workflows.*Workflow::pointer.*Member::pointer).automatic = false;
    }
   }
  });
 });
}
}  // namespace
std::expected<void, SettingsMutationError> apply_gui_settings_values(GuiSettingsState& state, const std::span<const SettingsValueUpdate> updates, const bool validate) {
 if (updates.empty() || updates.size() > kGuiSettingsMutableLeafCount) { return std::unexpected(SettingsMutationError::InvalidPath); }
 GuiSettingsState candidate = state;
 std::array<std::string_view, kGuiSettingsMutableLeafCount> paths{};
 std::size_t count = 0U;
 for (const SettingsValueUpdate& update : updates) {
  if (count == paths.size()) return std::unexpected(SettingsMutationError::InvalidPath);
  if (update.path.empty() || update.path.size() > kMaxSettingsPathBytes) { return std::unexpected(SettingsMutationError::InvalidPath); }
  for (std::size_t previous = 0; previous < count; ++previous) {
   if (paths[previous] == update.path) { return std::unexpected(SettingsMutationError::InvalidPath); }
  }
  if (auto result = assign_flat_path(candidate, update.path, update.value); !result) { return result; }
  paths[count++] = update.path;
 }
 const auto supplied = std::span{paths.data(), count};
 using TrainSelection = TrainWeightsModelSelection;
 constexpr auto preset_path = mmltk::frameworks::reflection::reflected_member_path<GuiSettingsState, TrainSelection::preset>();
 const bool preset_selected = TrainSelection::source(candidate) == ModelSelectionSource::Canonical && std::ranges::contains(supplied, preset_path.view());
 const bool custom_loaded = TrainSelection::source(candidate) == ModelSelectionSource::Custom && std::ranges::contains(supplied, TrainSelection::artifact_field_path.view());
 if (preset_selected || custom_loaded) {
  auto& training = candidate.workflows.train.request;
  const auto* preset = mmltk::backend::models::rfdetr::find_preset_catalog_entry(training.preset_name);
  if (!preset) return std::unexpected(SettingsMutationError::CrossFieldViolation);
  mmltk::backend::models::rfdetr::apply_preset_training_defaults(training, *preset);
  training.resume_path.clear();
  training.encoder_weights_path.clear();
  if (preset_selected) training.weights_path.clear();
  // Explicit settings accompanying selection win over the catalog regardless of edit order.
  for (const auto& update : updates)
   if (auto result = assign_flat_path(candidate, update.path, update.value); !result) return result;
 }
 const auto& installed_train = state.workflows.train.request;
 auto& selected_train = candidate.workflows.train.request;
 const auto placement = [](const auto& value) { return std::tie(value.device_id, value.device_ids, value.worker_devices, value.numa_nodes, value.numa_node, value.cpu_affinity, value.workers); };
 if (placement(installed_train) != placement(selected_train)) selected_train.worker_plan.clear();
 if (selected_train.train_compiled_path != installed_train.train_compiled_path || selected_train.val_compiled_path != installed_train.val_compiled_path)
  candidate.workflows.train.use_compiled_directory_defaults = false;
 apply_output_selections(candidate, std::span{paths.data(), count});
 apply_compiled_directory_defaults(candidate.workflows.train);
 normalize_canonical_source_transitions(state, candidate);
 if (validate && !valid_settings(candidate)) return std::unexpected(SettingsMutationError::CrossFieldViolation);
 state = std::move(candidate);
 return {};
}
bool apply_live_policy_edit(live::LiveDetectionPolicy& installed, const live::LivePolicyMutation& mutation) {
 auto candidate = installed;
 const bool applied = std::visit([&]<class Edit>(const Edit& edit) {
  if constexpr (std::same_as<Edit, live::LiveClassEdit>)
   return apply_ordered_edit(candidate.classes, edit, backend::data::catalog::kClassCatalogCapacity);
  else if constexpr (std::same_as<Edit, live::LiveRegionEdit>) {
   if (edit.operation != live::LiveListOperation::Replace) return apply_ordered_edit(candidate.regions, edit, live::kLiveRegionCapacity);
   if (edit.index >= candidate.regions.size()) return false;
   const auto before = candidate.regions[edit.index];
   if (!apply_ordered_edit(candidate.regions, edit, live::kLiveRegionCapacity)) return false;
   const auto& after = candidate.regions[edit.index];
   // Existing profiles store the selected rectangle and its capture mapping.
   // Move every layer sharing that scope in the same policy transaction.
   // A different capture mapping cannot inherit the old pixel selections.
   if (before.binding == after.binding && before.area != after.area)
    for (auto& layer : candidate.layers)
     if (layer.binding == before.binding && layer.domain == before.area) layer.domain = after.area;
   return true;
  } else if constexpr (std::same_as<Edit, live::LiveLayerEdit>)
   return apply_ordered_edit(candidate.layers, edit, live::kLiveLayerCapacity);
  else if constexpr (std::same_as<Edit, live::LiveSeedEdit>) {
   const auto layer = std::ranges::find(candidate.layers, edit.layer, &live::LiveAssistLayer::id);
   return layer != candidate.layers.end() && apply_ordered_edit(layer->recipe.seeds, edit, backend::imaging::kAssistSeedCapacity);
  } else if constexpr (std::same_as<Edit, live::LiveGainEdit>) {
   candidate.gain = edit.gain;
   return true;
  } else if constexpr (std::same_as<Edit, live::LiveCropRuleEdit>) {
   if (edit.index >= backend::ml::runtime::kMaximumAnalysisRegions) return false;
   if (candidate.crops.size() <= edit.index) candidate.crops.resize(edit.index + 1);
   candidate.crops[edit.index] = edit.value;
   while (!candidate.crops.empty() && candidate.crops.back() == live::LiveCropRule{}) candidate.crops.pop_back();
   return true;
  } else {
   static_assert(std::same_as<Edit, live::LivePolicyReset>);
   candidate = {};
   return true;
  }
 }, mutation);
 if (!applied || !valid_live_policy(candidate) || !frameworks::serialization::measure(candidate, kLiveSettingsPersistenceLimits)) return false;
 installed = std::move(candidate);
 return true;
}
LiveSaveSelection live_save_selection(const GuiSettingsState& settings, backend::imaging::VisualExtent crop) {
 const auto& samples = settings.workflows.live.samples;
 const bool explicit_bin = !samples.bin_override.empty();
 auto source = explicit_bin ? ExploreSourceFact{ExploreDatasetSource::Custom, samples.bin_override, true} : resolve_explore_source(settings);
 return {samples, std::move(source), explicit_bin, crop, samples.destination};
}
bool gui_settings_valid(const GuiSettingsState& state) noexcept { return valid_settings(state); }
std::filesystem::path resolve_validation_source(const GuiSettingsState& state) {
 const auto& override_path = state.workflows.validate.request.compiled_path;
 if (!override_path.empty()) return override_path;
 return effective_train_validation_path(state.workflows.train);
}
ExploreSourceFact resolve_explore_source(const GuiSettingsState& state) {
 const auto& train = state.workflows.train;
 const auto& explore = state.workflows.explore;
 std::string compiled_source;
 switch (explore.dataset_source) {
  case ExploreDatasetSource::Train: compiled_source = train.request.train_compiled_path; break;
  case ExploreDatasetSource::Validation: compiled_source = train.request.val_compiled_path; break;
  case ExploreDatasetSource::Test: compiled_source = train.request.test_compiled_path; break;
  case ExploreDatasetSource::Custom: compiled_source = explore.custom_compiled_path; break;
 }
 const bool available = !compiled_source.empty();
 return {
  .selection = explore.dataset_source,
  .compiled_source = std::move(compiled_source),
  .available = available,
 };
}
}  // namespace mmltk::controller::contracts
