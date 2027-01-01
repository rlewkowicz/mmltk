#include "gui_settings_mutation.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <span>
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
#include "mmltk/frameworks/reflection/member_path.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "gui_settings_states.h"
#include "controller/contracts/model/model_selection.h"
#include "settings_commands.h"
#include "settings_vocabulary.h"
#include "settings_projection.h"
#include "backend/models/rfdetr/contract/train_recipe.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "controller/contracts/workflow/view_state.h"
#include "controller/contracts/workflow/workflow_output.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller::contracts {
namespace {
/// Number of editable settings leaves available for staging a value batch.
inline constexpr std::size_t kGuiSettingsMutableLeafCount =
    settings_vocabulary::mutable_leaf_count<GuiSettingsState>();
static_assert(mmltk::frameworks::reflection::reflected_defaults_are_valid<UiSettingsState>());
/// Detect fixed arrays whose update must match the exact extent.
template <class T>
using IsStdArray = settings_vocabulary::is_array<T>;
/// Recognize optional destinations that can accept an explicit empty value.
template <class T>
using IsOptional = settings_vocabulary::is_optional<T>;
/// Identify resizable destinations for a flat collection update.
template <class T>
using IsStdVector = settings_vocabulary::is_vector<T>;

/// Convert one wire scalar with range and enum checks. Distinguish incompatible types from invalid
/// values.
template <class T, class Source>
[[nodiscard]] std::expected<void, SettingsMutationError> assign_flat_scalar(T& destination,
                                                                            const Source& source) {
  /// Native destination type controlling scalar conversion.
  using U = std::remove_cvref_t<T>;
  /// Wire alternative supplying the value to convert.
  using V = std::remove_cvref_t<Source>;
  if constexpr (IsOptional<U>::value) {
    if constexpr (std::same_as<V, std::monostate>) {
      destination.reset();
      return {};
    } else if constexpr (std::same_as<U,
                                      std::optional<
                                          mmltk::backend::models::rfdetr::InferenceArtifactKind>> &&
                         std::same_as<V, std::string>) {
      try {
        destination = mmltk::backend::models::rfdetr::parse_inference_backend(source);
        return {};
      } catch (const std::invalid_argument&) {
        return std::unexpected(SettingsMutationError::OutOfRange);
      }
    } else {
      typename U::value_type candidate{};
      auto result = assign_flat_scalar(candidate, source);
      if (result)
        destination = std::move(candidate);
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
      const auto candidate = frameworks::reflection::try_enum_from_name<U>(source);
      if (!candidate)
        return std::unexpected(SettingsMutationError::OutOfRange);
      destination = *candidate;
      return {};
    } else if constexpr (std::same_as<V, std::int64_t> || std::same_as<V, std::uint64_t>) {
      /// Enum integer type whose bounds are checked before membership.
      using Storage = std::underlying_type_t<U>;
      if (!std::in_range<Storage>(source))
        return std::unexpected(SettingsMutationError::OutOfRange);
      const U candidate = static_cast<U>(static_cast<Storage>(source));
      if (!frameworks::reflection::enum_contains(candidate))
        return std::unexpected(SettingsMutationError::OutOfRange);
      destination = candidate;
      return {};
    }
  } else if constexpr (std::integral<U>) {
    if constexpr (std::same_as<V, std::int64_t> || std::same_as<V, std::uint64_t>) {
      if (!std::in_range<U>(source))
        return std::unexpected(SettingsMutationError::OutOfRange);
      destination = static_cast<U>(source);
      return {};
    }
  } else if constexpr (std::floating_point<U>) {
    if constexpr (std::same_as<V, double> || std::same_as<V, std::int64_t> ||
                  std::same_as<V, std::uint64_t>) {
      const double converted = static_cast<double>(source);
      if (!std::isfinite(converted) ||
          converted < static_cast<double>(std::numeric_limits<U>::lowest()) ||
          converted > static_cast<double>(std::numeric_limits<U>::max())) {
        return std::unexpected(SettingsMutationError::OutOfRange);
      }
      const U narrowed = static_cast<U>(source);
      if constexpr (!std::same_as<V, double>) {
        if (static_cast<long double>(narrowed) != static_cast<long double>(source))
          return std::unexpected(SettingsMutationError::OutOfRange);
      }
      if (!std::isfinite(narrowed)) {
        return std::unexpected(SettingsMutationError::OutOfRange);
      }
      destination = narrowed;
      return {};
    }
  }
  return std::unexpected(SettingsMutationError::TypeMismatch);
}

/// Assign one scalar or stage a complete collection, preserving the destination on element errors.
template <class T>
[[nodiscard]] std::expected<void, SettingsMutationError> assign_flat_leaf(
    T& destination, const mmltk::frameworks::serialization::wire::FlatValue& value) {
  /// Native leaf type determining array, vector or scalar handling.
  using U = std::remove_cvref_t<T>;
  return value.visit(
      [&]<class Source>(const Source& source) -> std::expected<void, SettingsMutationError> {
        /// Wire alternative inspected for a collection of scalar values.
        using V = std::remove_cvref_t<Source>;
        if constexpr (requires(const V& values) {
                        values.begin();
                        values.end();
                      } && !std::same_as<V, std::string> &&
                      !std::same_as<V, mmltk::frameworks::serialization::wire::ByteBuffer>) {
          if constexpr (IsStdArray<U>::value) {
            if (source.size() != IsStdArray<U>::extent) {
              return std::unexpected(SettingsMutationError::OutOfRange);
            }
            U candidate{};
            for (std::size_t index = 0U; index < source.size(); ++index) {
              const auto result = std::visit(
                  [&](const auto& scalar) { return assign_flat_scalar(candidate[index], scalar); },
                  source[index]);
              if (!result)
                return result;
            }
            destination = std::move(candidate);
            return {};
          } else if constexpr (IsStdVector<U>::value) {
            U candidate;
            if constexpr (requires { candidate.reserve(source.size()); })
              candidate.reserve(source.size());
            for (const auto& item : source) {
              typename U::value_type converted{};
              const auto result = std::visit(
                  [&](const auto& scalar) { return assign_flat_scalar(converted, scalar); }, item);
              if (!result)
                return result;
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

/// Require every nonzero crop dimension and its offset to fit the corresponding capture axis.
[[nodiscard]] bool valid_source(const SourceSelectionState& source) noexcept {
  return (source.crop_width == 0 || (source.crop_width <= source.capture_width &&
                                     source.crop_x <= source.capture_width - source.crop_width)) &&
         (source.crop_height == 0 || (source.crop_height <= source.capture_height &&
                                      source.crop_y <= source.capture_height - source.crop_height));
}

/// Check source transfer and derive execution facts, including validation placement for training.
template <class Request>
[[nodiscard]] bool valid_execution_products(const Request& request) noexcept {
  if (!request.valid_source_transfer())
    return false;
  try {
    (void)mmltk::backend::models::rfdetr::derive_execution_facts(request, 0);
    if constexpr (std::same_as<Request, mmltk::backend::models::rfdetr::TrainRequest>)
      (void)mmltk::backend::models::rfdetr::derive_training_validation_facts(request, 0);
    return true;
  } catch (...) {
    return false;
  }
}

/// Check training placement, device uniqueness, compile choices and recipe relationships for a
/// local request.
[[nodiscard]] bool valid_train(const TrainViewState& train) noexcept {
  const auto& request = train.request;
  if (!valid_execution_products(request) ||
      !mmltk::frameworks::reflection::enum_contains(train.compile_output.format) ||
      !mmltk::frameworks::reflection::enum_contains(train.compile_output.backend))
    return false;
  try {
    mmltk::backend::models::rfdetr::validate_train_placement(request);
  } catch (...) {
    return false;
  }
  const bool valid_distributed = !request.distributed_worker && request.distributed_rank == 0 &&
                                 request.distributed_world_size == 1 &&
                                 request.distributed_store_path.empty();
  return !request.device_ids.empty() && request.resolution > 0 &&
         mmltk::frameworks::reflection::unique_nonnegative_identifiers(request.device_ids) &&
         mmltk::backend::models::rfdetr::train_recipe_valid(request.recipe) &&
         mmltk::backend::models::rfdetr::gpu_augmentation_relationships_valid(
             request.gpu_augmentation) &&
         mmltk::backend::models::rfdetr::training_supervision_config_valid(
             request.training_supervision) &&
         valid_distributed;
}

/// Require valid prediction geometry and execution with input paths left for materialization.
[[nodiscard]] bool valid_predict(const PredictViewState& predict) noexcept {
  const auto& request = predict.request;
  return valid_execution_products(request) && request.resolution > 0 &&
         request.compiled_path.empty() && request.image_inputs.empty() &&
         valid_source(predict.source);
}

/// Require a known preset and positive resolution. A selected custom input also requires a
/// compatible format and a nonempty path.
[[nodiscard]] bool valid_model_selection_draft(std::string_view preset, int resolution,
                                               ModelArtifactInputKind input,
                                               ModelSelectionSource source, bool compatible,
                                               bool artifact) noexcept {
  if (backend::models::rfdetr::find_preset_catalog_entry(preset) == nullptr || resolution <= 0)
    return false;
  if (input == ModelArtifactInputKind::None)
    return true;
  return compatible && (source != ModelSelectionSource::Custom || artifact);
}

/// Check the draft model settings for each workflow represented by the supplied root.
template <class Root>
[[nodiscard]] bool valid_model_selection_relations(const Root& state) noexcept {
  bool valid = true;
  visit_selected_models(state, [&]<class Row>(bool matches, bool compatible) {
    valid = valid && valid_model_selection_draft(Row::preset(state), Row::resolution(state),
                                                 Row::input(state), Row::source(state), compatible,
                                                 matches && !Row::artifact(state).empty());
  });
  return valid;
}

/// Validate annotation's canonical weights or explicit artifact choice against its available slots.
[[nodiscard]] bool valid_annotation_model_selection(const AnnotateViewState& view) noexcept {
  const bool compatible = view.model_source == ModelSelectionSource::Canonical
                              ? view.model_input == ModelArtifactInputKind::Weights
                              : view.model_source == ModelSelectionSource::Custom &&
                                    view.model_input != ModelArtifactInputKind::None;
  bool artifact = false;
  visit_model_inputs<AnnotateViewState>([&]<ModelArtifactInputKind Kind, auto, auto Slot>() {
    if (view.model_input == Kind)
      artifact = !(view.*Slot).empty();
  });
  return valid_model_selection_draft(view.preset_name, view.model_resolution, view.model_input,
                                     view.model_source, compatible, artifact);
}
/// Use native capture policy types while checking live settings edits.
namespace live = backend::media::live;

/// Check unique rule identities, class targets, sampled regions, mask domains and seed positions
/// together.
[[nodiscard]] bool valid_live_policy_relationships(const live::LiveDetectionPolicy& policy) {
  std::unordered_map<std::uint64_t, std::unordered_set<std::string_view>> classes;
  for (const auto& entry : policy.classes)
    if (!entry.key.valid() || !classes[entry.key.catalog].insert(entry.key.name.value).second)
      return false;
  std::unordered_set<std::uint32_t> rules, layers;
  const auto within_sample = [](const backend::imaging::VisualRegion area,
                                const live::LiveSpatialBinding& binding) {
    if (area.x < binding.sampled.x || area.y < binding.sampled.y)
      return false;
    const backend::imaging::VisualRegion local{area.x - binding.sampled.x,
                                               area.y - binding.sampled.y, area.width, area.height};
    return binding.valid() && local.fits_within({binding.sampled.width, binding.sampled.height});
  };
  for (const auto& entry : policy.regions) {
    if (!entry.id.value || !rules.insert(entry.id.value).second ||
        !within_sample(entry.area, entry.binding) ||
        (entry.target ? !entry.target->valid() : entry.kind == live::LiveRuleKind::Allowed))
      return false;
  }
  for (const auto& layer : policy.layers) {
    if (!layer.id.value || !layers.insert(layer.id.value).second || !layer.recipe.valid() ||
        (layer.target && !layer.target->valid()))
      return false;
    if (layer.binding && !layer.binding->valid())
      return false;
    if (layer.outside_domain && !layer.domain)
      return false;
    if (layer.domain && (!layer.binding || !within_sample(*layer.domain, *layer.binding)))
      return false;
    if (layer.create_mask &&
        (!layer.target || !layer.domain || layer.outside_domain || layer.detection_domain))
      return false;
    for (const auto& seed : layer.recipe.seeds)
      if (!layer.binding || seed.x >= layer.binding->sampled.width ||
          seed.y >= layer.binding->sampled.height)
        return false;
  }
  return true;
}

/// Apply a bounded list operation with valid indices and payload shape, preserving identity on
/// replacement.
template <class Sequence, class Edit>
bool apply_ordered_edit(Sequence& entries, const Edit& edit, std::size_t capacity) {
  /// Use the policy's operation codes to distinguish insertion, replacement, movement and removal.
  using live::LiveListOperation;
  const auto index = edit.index;
  if (edit.value.has_value() !=
      (edit.operation == LiveListOperation::Insert || edit.operation == LiveListOperation::Replace))
    return false;
  switch (edit.operation) {
    case LiveListOperation::Insert:
      if (index > entries.size() || entries.size() == capacity)
        return false;
      entries.insert(entries.begin() + index, *edit.value);
      break;
    case LiveListOperation::Replace:
      if (index >= entries.size())
        return false;
      if constexpr (requires { edit.value->id; }) {
        if (entries[index].id != edit.value->id)
          return false;
      }
      if constexpr (requires { edit.value->key; }) {
        if (entries[index].key != edit.value->key)
          return false;
      }
      entries[index] = *edit.value;
      break;
    case LiveListOperation::Remove:
      if (index >= entries.size())
        return false;
      entries.erase(entries.begin() + index);
      break;
    case LiveListOperation::Move: {
      const auto to = edit.destination;
      if (index >= entries.size() || to >= entries.size())
        return false;
      auto first = entries.begin() + std::min(index, to),
           last = entries.begin() + std::max(index, to) + 1;
      std::rotate(first, index < to ? first + 1 : last - 1, last);
      break;
    }
    case LiveListOperation::Reset:
      entries.clear();
      break;
    default:
      return false;
  }
  return true;
}

/// Check live model membership, shared device, crop routing, capture policy and persistence limits.
[[nodiscard]] bool valid_live_settings(const LiveViewState& live_settings) noexcept {
  try {
    const auto slots = live_settings.model_slots();
    if (!slots)
      return false;
    for (const auto& model : live_settings.other_models)
      if (model.request.device_id != live_settings.request.device_id ||
          !valid_model_selection_relations(model))
        return false;
    for (const auto& crop : live_settings.capture_regions)
      if (!crop.route.valid() || !(*slots)[crop.route.slot])
        return false;
    const auto& samples = live_settings.samples;
    return live_settings.capture_transport.valid_order() && live_settings.capture_crop.valid() &&
           live_settings.capture_regions.size() <= backend::ml::runtime::kMaximumAnalysisRegions &&
           samples.learning_crop <= backend::ml::runtime::kMaximumAnalysisRegions &&
           samples.custom.valid() && !samples.destination.empty() &&
           samples.destination.find('\0') == std::string::npos &&
           samples.bin_override.find('\0') == std::string::npos &&
           valid_live_policy_relationships(live_settings.policy) &&
           live_settings_fit_persistence(live_settings);
  } catch (...) {
    return false;
  }
}

/// Validate reflected settings and cross-workflow source, execution, range and model constraints.
[[nodiscard]] bool valid_settings(const GuiSettingsState& state) noexcept {
  return !mmltk::frameworks::reflection::validate_reflected_fields(state).has_value() &&
         valid_train(state.workflows.train) &&
         valid_execution_products(state.workflows.validate.request) &&
         valid_predict(state.workflows.predict) && valid_live_settings(state.workflows.live) &&
         valid_source(state.workflows.annotate.source) &&
         state.workflows.explore.valid_source_transfer() &&
         state.workflows.explore.min_instances <= state.workflows.explore.max_instances &&
         state.workflows.explore.min_compiled_index <= state.workflows.explore.max_compiled_index &&
         valid_annotation_model_selection(state.workflows.annotate) &&
         valid_model_selection_relations(state);
}

/// Choose the directory-linked validation split when linking is enabled, otherwise the stored path.
[[nodiscard]] std::filesystem::path effective_train_validation_path(const TrainViewState& train) {
  return train.use_compiled_directory_defaults ? train.linked_validation_path()
                                               : train.request.val_compiled_path;
}
/// Name the model backend supplying learning profiles and recipe policies.
namespace rf = backend::models::rfdetr;

/// Apply training profile defaults, resetting checkpoint inputs and linking profile-specific
/// dataset and output paths.
void select_learning_profile(TrainViewState& train, const rf::LearningProfileDefinition& profile) {
  auto& request = train.request;
  train.model_source = ModelSelectionSource::Canonical;
  train.model_input = ModelArtifactInputKind::Weights;
  train.resume_epochs_edited = false;
  request.from_scratch = false;
  request.resume_path.clear();
  request.encoder_weights_path.clear();
  request.weights_path.clear();
  request.class_layout_path.clear();
  request.test_compiled_path.clear();
  request.preset_name = profile.preset_name;
  request.resolution = static_cast<int>(profile.preset().resolution);
  train.compile_benchmark_dataset_override = false;
  train.compile_dimensions = false;
  train.overwrite_compiled_dataset = false;
  train.compile_resize_mode = backend::imaging::resample::ImageResizeMode::Stretch;
  train.compiled_dataset_dir = (std::filesystem::path{"./compiled-xbox"} / profile.key).string();
  train.dataset_source_dir = (std::filesystem::path{"./dataset"} / profile.key).string();
  train.use_compiled_directory_defaults = true;
  train.output.automatic = true;
  train.output.directory = train.output_root().string();
}

/// Select the profile's canonical annotation model and dedicated output folder, clearing custom
/// inputs.
void select_learning_profile(AnnotateViewState& annotate,
                             const rf::LearningProfileDefinition& profile) {
  annotate.model_source = ModelSelectionSource::Canonical;
  annotate.model_input = ModelArtifactInputKind::Weights;
  annotate.preset_name = profile.preset_name;
  annotate.model_resolution = static_cast<int>(profile.preset().resolution);
  clear_model_inputs(annotate);
  annotate.output_dir = (std::filesystem::path{"./annotated-scenes"} / profile.key).string();
}

/// Switch to the weights input whenever a workflow returns to a canonical model.
void normalize_canonical_source_transitions(const GuiSettingsState& installed,
                                            GuiSettingsState& candidate) noexcept {
  mmltk::frameworks::reflection::visit_materialized_members<WorkflowSettingsState>(
      [&]<class Workflow>(const auto&) {
        if constexpr (ModelArtifactSelectionView<typename Workflow::member_type>) {
          const auto& old = installed.workflows.*Workflow::pointer;
          auto& next = candidate.workflows.*Workflow::pointer;
          if (old.model_source != ModelSelectionSource::Canonical &&
              next.model_source == ModelSelectionSource::Canonical)
            next.model_input = ModelArtifactInputKind::Weights;
        }
      });
}

/// Recognize the immediate live slot member even for unknown descendants so stale targeting takes
/// priority.
[[nodiscard]] bool claims_live_slot(std::string_view path) noexcept {
  /// Use the reflected live root and slot names for ownership checks.
  using namespace frameworks::reflection;
  constexpr auto live = reflected_member_path<
      GuiSettingsState, member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::live>>();
  if (!path.starts_with(live.view()))
    return false;
  path.remove_prefix(live.view().size());
  return path.starts_with('.') &&
         kRecordNameIndex<LiveModelSlot>.find(settings_vocabulary::split_path(path.substr(1)).first).has_value();
}

/// Index a borrowed batch once for ordered assignment and explicit policy decisions. Keep input
/// storage alive throughout.
class SuppliedEdits final {
  /// Total indexed leaves, including read-only positions used during lookup.
  static constexpr std::size_t count = settings_vocabulary::leaf_count<GuiSettingsState>();
  static_assert(count < std::numeric_limits<std::uint16_t>::max() &&
                kMaxSettingsUpdates <= kGuiSettingsMutableLeafCount);
  /// How an indexed edit participates in assignment or recipe resolution.
  enum class Action : std::uint8_t {
    /// Unresolved or repeated literal path that will fail assignment.
    Invalid,
    /// Convert the supplied wire value at its resolved destination.
    Assign,
    /// Remove an explicit recipe override during relationship resolution.
    Clear
  };

  /// Compact staging entry for one incoming update.
  struct Edit {
    /// Zero-based destination in the reflected settings leaf inventory.
    std::uint16_t ordinal{};
    /// Operation determined from the input path, value and request source.
    Action action{};
  };

  /// Borrowed updates in request order, including their value payloads.
  std::span<const SettingsValueUpdate> updates_;
  /// Fixed staging storage indexed by incoming update position.
  std::array<Edit, kGuiSettingsMutableLeafCount> edits_{};
  /// One-based positions of exact path spellings. A trailing dot carries no policy intent.
  std::array<std::uint16_t, count> canonical_{};
  /// Number of service requests to remove overrides in this batch.
  std::size_t clears_{};

  /// Find the staged edit for a canonical typed path, returning null if omitted.
  template <auto Path>
  [[nodiscard]] const Edit* supplied() const noexcept {
    constexpr auto name = frameworks::reflection::reflected_member_path<GuiSettingsState, Path>();
    constexpr auto ordinal = settings_vocabulary::kPathIndex<GuiSettingsState>.find(name.view());
    static_assert(ordinal.has_value());
    const auto position = canonical_[*ordinal];
    return position ? &edits_[position - 1] : nullptr;
  }

public:
  /// Admission context determining how to treat empty values and live slot paths.
  enum class Source {
    /// Apply raw values using ordinary optional-value conversion.
    Values,
    /// Handle service updates with current live membership.
    Service,
    /// Reject edits claiming a live slot whose target is no longer current.
    StaleLive
  };

  /// Borrow at most kGuiSettingsMutableLeafCount edits, indexing duplicates, override clears and
  /// stale live targets.
  SuppliedEdits(std::span<const SettingsValueUpdate> updates, Source source) : updates_(updates) {
    std::bitset<count> alternate;
    for (std::size_t index = 0; index < updates.size(); ++index) {
      const auto& update = updates[index];
      if (source == Source::StaleLive && claims_live_slot(update.path)) {
        stale = true;
        break;
      }
      if (update.path.empty() || update.path.size() > kMaxSettingsPathBytes)
        continue;
      const auto ordinal = settings_vocabulary::resolve_path<GuiSettingsState>(update.path);
      if (!ordinal)
        continue;
      if (update.path.ends_with('.')) {
        if (alternate.test(*ordinal))
          continue;
        alternate.set(*ordinal);
      } else {
        if (canonical_[*ordinal])
          continue;
        canonical_[*ordinal] = static_cast<std::uint16_t>(index + 1);
      }
      const bool clear =
          source != Source::Values && update.value.visit([]<class Value>(const Value&) {
            return std::same_as<Value, std::monostate>;
          });
      edits_[index] = {static_cast<std::uint16_t>(*ordinal),
                       clear ? Action::Clear : Action::Assign};
      clears_ += clear;
    }
  }

  /// Whether an edit claimed a superseded live model slot.
  bool stale{};

  /// Report whether the batch needs processing beyond override removal.
  [[nodiscard]] bool has_assignments() const noexcept { return updates_.size() != clears_; }

  /// Check for an explicit assignment at the exact canonical member path.
  template <auto Path>
  [[nodiscard]] bool contains() const noexcept {
    const auto* edit = supplied<Path>();
    return edit && edit->action == Action::Assign;
  }

  /// Apply non-clear edits in order to the isolated candidate, returning the first path or
  /// conversion error.
  [[nodiscard]] std::expected<void, SettingsMutationError> assign(
      GuiSettingsState& candidate) const {
    for (std::size_t index = 0; index < updates_.size(); ++index) {
      const auto& edit = edits_[index];
      if (edit.action == Action::Invalid)
        return std::unexpected(SettingsMutationError::InvalidPath);
      if (edit.action == Action::Clear)
        continue;
      std::expected<void, SettingsMutationError> result;
      const bool found =
          settings_vocabulary::visit_ordinal<GuiSettingsState>(edit.ordinal, [&]<class Field> {
            if constexpr (!Field::editable)
              return false;
            else
              return Field::access(candidate, [&](auto& value) {
                result = assign_flat_leaf(value, updates_[index].value);
              });
          });
      if (!found)
        return std::unexpected(SettingsMutationError::InvalidPath);
      if (!result)
        return result;
    }
    return {};
  }

  /// Update recipe override bits and resolve defaults. Return false for any unclaimed clear
  /// request.
  [[nodiscard]] bool resolve_recipe(GuiSettingsState& candidate) const {
    std::size_t cleared = 0;
    visit_settings_relations<GuiSettingsState>(
        [&]<class Provider, class Relation, auto Selector>() {
          static_assert(std::same_as<Provider, rf::TrainRecipeCatalog>);
          /// Root-relative recipe mapping used to find destination overrides.
          using Projection = SettingsRelation<GuiSettingsState, Relation, Selector>;
          auto& overrides = Projection::overrides(candidate);
          Projection::visit_destinations([&]<class Entry, auto Destination>() {
            const auto* edit = supplied<Destination>();
            if (!edit)
              return;
            if (edit->action == Action::Clear) {
              Relation::template clear_override<Entry::destination>(overrides);
              ++cleared;
            } else
              Relation::template set_override<Entry::destination>(overrides);
          });
        });
    rf::resolve_train_recipe(candidate.workflows.train.request.recipe);
    return cleared == clears_;
  }
};

/// Treat an explicit directory as manual even if unchanged, unless the batch supplies its own
/// automatic policy.
void apply_output_selections(GuiSettingsState& candidate, const SuppliedEdits& supplied) {
  /// Discover output selectors and their typed paths across workflows.
  using namespace mmltk::frameworks::reflection;
  visit_materialized_members<WorkflowSettingsState>([&]<class Workflow>(const auto&) {
    visit_materialized_members<typename Workflow::member_type>([&]<class Member>(const auto&) {
      if constexpr (std::same_as<typename Member::member_type, WorkflowOutputSelection>) {
        constexpr auto directory =
            member_path<&GuiSettingsState::workflows, Workflow::pointer, Member::pointer,
                        &WorkflowOutputSelection::directory>;
        constexpr auto automatic =
            member_path<&GuiSettingsState::workflows, Workflow::pointer, Member::pointer,
                        &WorkflowOutputSelection::automatic>;
        // Supplying a directory is a manual selection even when its bytes are unchanged.
        // An explicitly supplied policy takes precedence regardless of update order.
        if (supplied.contains<directory>() && !supplied.contains<automatic>()) {
          (candidate.workflows.*Workflow::pointer.*Member::pointer).automatic = false;
        }
      }
    });
  });
}

/// Apply assignments and dependent defaults to an isolated draft. Explicit settings take precedence
/// over preset defaults.
[[nodiscard]] std::expected<SettingsEditEffects, SettingsMutationError> apply_edits(
    GuiSettingsState& candidate, const GuiSettingsState& installed, const SuppliedEdits& supplied) {
  if (supplied.stale)
    return std::unexpected(SettingsMutationError::StaleLiveSlot);
  if (!supplied.has_assignments())
    return SettingsEditEffects{};
  if (auto result = supplied.assign(candidate); !result)
    return std::unexpected(result.error());
  SettingsEditEffects effects;
  const auto apply_profile = [&]<auto Workflow>() {
    /// Construct the profile selection path for the workflow being edited.
    using namespace frameworks::reflection;
    auto& target = candidate.workflows.*Workflow;
    /// Concrete workflow state whose learning profile was supplied.
    using View = std::remove_reference_t<decltype(target)>;
    constexpr auto path =
        member_path<&GuiSettingsState::workflows, Workflow, &View::learning_profile>;
    if (target.learning_profile.empty() || !supplied.contains<path>())
      return;
    if constexpr (std::same_as<View, TrainViewState>)
      effects.train_profile_selected = true;
    select_learning_profile(target, rf::learning_profile(target.learning_profile));
  };
  try {
    apply_profile.template operator()<&WorkflowSettingsState::train>();
    apply_profile.template operator()<&WorkflowSettingsState::annotate>();
  } catch (const std::invalid_argument&) {
    return std::unexpected(SettingsMutationError::CrossFieldViolation);
  }
  /// Training relation used to distinguish preset selection from custom weight loading.
  using TrainSelection = TrainWeightsModelSelection;
  const bool preset_selected =
      TrainSelection::source(candidate) == ModelSelectionSource::Canonical &&
      supplied.contains<TrainSelection::preset>();
  const bool custom_loaded = TrainSelection::source(candidate) == ModelSelectionSource::Custom &&
                             supplied.contains<TrainSelection::artifact>();
  if (preset_selected || custom_loaded) {
    auto& training = candidate.workflows.train.request;
    const auto* preset =
        mmltk::backend::models::rfdetr::find_preset_catalog_entry(training.preset_name);
    if (!preset)
      return std::unexpected(SettingsMutationError::CrossFieldViolation);
    mmltk::backend::models::rfdetr::apply_preset_training_defaults(training, *preset);
    training.resume_path.clear();
    training.encoder_weights_path.clear();
    if (preset_selected)
      training.weights_path.clear();
    // Explicit settings accompanying selection win over the catalog regardless of edit order.
    if (auto result = supplied.assign(candidate); !result)
      return std::unexpected(result.error());
  }
  constexpr auto epochs_member = mmltk::frameworks::reflection::member_path<
      &GuiSettingsState::workflows, &WorkflowSettingsState::train, &TrainViewState::request,
      &mmltk::backend::models::rfdetr::TrainRequest::epochs>;
  effects.lanes_supplied = supplied.contains<frameworks::reflection::member_path<
      &GuiSettingsState::workflows, &WorkflowSettingsState::train, &TrainViewState::request,
      &rf::TrainRequest::lanes>>();
  auto& train = candidate.workflows.train;
  train.resume_epochs_edited =
      TrainSelection::source(candidate) == ModelSelectionSource::Custom &&
      !train.request.weights_path.empty() &&
      (supplied.contains<epochs_member>() || (!custom_loaded && train.resume_epochs_edited));
  const auto& installed_train = installed.workflows.train.request;
  auto& selected_train = candidate.workflows.train.request;
  const auto placement = [](const auto& value) {
    return std::tie(value.device_id, value.device_ids, value.worker_devices, value.numa_nodes,
                    value.numa_node, value.cpu_affinity, value.workers);
  };
  if (placement(installed_train) != placement(selected_train))
    selected_train.worker_plan.clear();
  if (selected_train.train_compiled_path != installed_train.train_compiled_path ||
      selected_train.val_compiled_path != installed_train.val_compiled_path)
    candidate.workflows.train.use_compiled_directory_defaults = false;
  apply_output_selections(candidate, supplied);
  candidate.workflows.train.apply_compiled_directory_defaults();
  normalize_canonical_source_transitions(installed, candidate);
  candidate.workflows.live.share_device();
  return effects;
}
}  // namespace

std::expected<SettingsEditEffects, SettingsMutationError> prepare_gui_settings_update(
    GuiSettingsState& candidate, const GuiSettingsState& installed,
    const SettingsUpdateRequest& request, std::uint64_t live_membership_version) {
  const bool current = request.live_slot.value_or(0) == installed.workflows.live.slot &&
                       request.live_membership_version == live_membership_version;
  const SuppliedEdits supplied{std::span{request.updates}, current
                                                               ? SuppliedEdits::Source::Service
                                                               : SuppliedEdits::Source::StaleLive};
  auto result = apply_edits(candidate, installed, supplied);
  if (result && !supplied.resolve_recipe(candidate))
    return std::unexpected(SettingsMutationError::InvalidPath);
  return result;
}

std::expected<void, SettingsMutationError> apply_gui_settings_values(
    GuiSettingsState& state, const std::span<const SettingsValueUpdate> updates) {
  if (updates.empty() || updates.size() > kGuiSettingsMutableLeafCount)
    return std::unexpected(SettingsMutationError::InvalidPath);
  GuiSettingsState candidate = state;
  const SuppliedEdits supplied{updates, SuppliedEdits::Source::Values};
  if (auto result = apply_edits(candidate, state, supplied); !result)
    return std::unexpected(result.error());
  if (!valid_settings(candidate))
    return std::unexpected(SettingsMutationError::CrossFieldViolation);
  state = std::move(candidate);
  return {};
}

bool apply_live_policy_edit(live::LiveDetectionPolicy& installed,
                            const live::LivePolicyMutation& mutation) {
  auto candidate = installed;
  const bool applied = std::visit(
      [&]<class Edit>(const Edit& edit) {
        if constexpr (std::same_as<Edit, live::LiveClassEdit>)
          return apply_ordered_edit(candidate.classes, edit,
                                    backend::data::catalog::kClassCatalogCapacity);
        else if constexpr (std::same_as<Edit, live::LiveRegionEdit>) {
          if (edit.operation != live::LiveListOperation::Replace)
            return apply_ordered_edit(candidate.regions, edit, live::kLiveRegionCapacity);
          if (edit.index >= candidate.regions.size())
            return false;
          const auto before = candidate.regions[edit.index];
          if (!apply_ordered_edit(candidate.regions, edit, live::kLiveRegionCapacity))
            return false;
          const auto& after = candidate.regions[edit.index];
          // Existing profiles store the selected rectangle and its capture mapping.
          // Move every layer sharing that scope in the same policy transaction.
          // A different capture mapping cannot inherit the old pixel selections.
          if (before.binding == after.binding && before.area != after.area)
            for (auto& layer : candidate.layers)
              if (layer.binding == before.binding && layer.domain == before.area)
                layer.domain = after.area;
          return true;
        } else if constexpr (std::same_as<Edit, live::LiveLayerEdit>)
          return apply_ordered_edit(candidate.layers, edit, live::kLiveLayerCapacity);
        else if constexpr (std::same_as<Edit, live::LiveSeedEdit>) {
          const auto position = live::live_layer_position(candidate.layers, edit.layer);
          return position && apply_ordered_edit(candidate.layers[*position].recipe.seeds, edit,
                                                backend::imaging::kAssistSeedCapacity);
        } else if constexpr (std::same_as<Edit, live::LiveGainEdit>) {
          candidate.gain = edit.gain;
          return true;
        } else if constexpr (std::same_as<Edit, live::LiveCropRuleEdit>) {
          if (edit.index >= backend::ml::runtime::kMaximumAnalysisRegions)
            return false;
          if (candidate.crops.size() <= edit.index)
            candidate.crops.resize(edit.index + 1);
          candidate.crops[edit.index] = edit.value;
          while (!candidate.crops.empty() && candidate.crops.back() == live::LiveCropRule{})
            candidate.crops.pop_back();
          return true;
        } else {
          static_assert(std::same_as<Edit, live::LivePolicyReset>);
          candidate = {};
          return true;
        }
      },
      mutation);
  if (!applied || frameworks::reflection::validate_reflected_fields(candidate) ||
      !valid_live_policy_relationships(candidate) ||
      !frameworks::serialization::measure(candidate, kLiveSettingsPersistenceLimits))
    return false;
  installed = std::move(candidate);
  return true;
}

LiveSaveSelection live_save_selection(const GuiSettingsState& settings,
                                      backend::imaging::VisualExtent crop,
                                      std::span<const backend::imaging::VisualRegion> regions) {
  const auto& samples = settings.workflows.live.samples;
  if (samples.learning_crop) {
    const auto index = samples.learning_crop - 1;
    backend::imaging::VisualExtent extent{};
    if (index < regions.size())
      extent = {regions[index].width, regions[index].height};
    return {{live::LiveSaveSize::Capture, live::LiveResizePreference::Stretch},
            {},
            false,
            extent,
            samples.destination,
            static_cast<std::uint16_t>(index)};
  }
  const bool explicit_bin = !samples.bin_override.empty();
  auto source = explicit_bin
                    ? ExploreSourceFact{ExploreDatasetSource::Custom, samples.bin_override, true}
                    : resolve_explore_source(settings);
  return {samples, std::move(source), explicit_bin, crop, samples.destination};
}

bool gui_settings_valid(const GuiSettingsState& state) noexcept {
  return valid_settings(state);
}

std::filesystem::path resolve_validation_source(const GuiSettingsState& state) {
  const auto& override_path = state.workflows.validate.request.compiled_path;
  if (!override_path.empty())
    return override_path;
  return effective_train_validation_path(state.workflows.train);
}

ExploreSourceFact resolve_explore_source(const GuiSettingsState& state) {
  const auto& train = state.workflows.train;
  const auto& explore = state.workflows.explore;
  std::string compiled_source;
  switch (explore.dataset_source) {
    case ExploreDatasetSource::Train:
      compiled_source = train.request.train_compiled_path;
      break;
    case ExploreDatasetSource::Validation:
      compiled_source = train.request.val_compiled_path;
      break;
    case ExploreDatasetSource::Test:
      compiled_source = train.request.test_compiled_path;
      break;
    case ExploreDatasetSource::Custom:
      compiled_source = explore.custom_compiled_path;
      break;
  }
  const bool available = !compiled_source.empty();
  return {
    .selection = explore.dataset_source,
    .compiled_source = std::move(compiled_source),
    .available = available,
  };
}
}  // namespace mmltk::controller::contracts
