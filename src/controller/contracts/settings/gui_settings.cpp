#include "gui_settings.h"
#include <algorithm>
#include <cmath>
#include <concepts>
#include <filesystem>
#include <fstream>
#include <meta>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <memory>
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/train_hyperparameters.h"
#include "backend/models/rfdetr/contract/training_request_json.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "gui_settings_mutation.h"
#include "gui_settings_states.h"
#include "controller/contracts/workflow/view_state.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/serialization/reflected_json.h"
#include "frameworks/serialization/serialization.h"
import mmltk.common.logging.mmltk_logging;

namespace mmltk::controller::contracts {
namespace {
/// Use the model backend's native types when translating GUI settings.
namespace rfdetr = ::mmltk::backend::models::rfdetr;

/// Decode an existing key exactly, preserving the previous value when absent.
template <typename T>
void get_optional(const nlohmann::json& j, const char* key, T& out) {
  if (j.contains(key)) {
    mmltk::frameworks::serialization::decode_json_value_exact(j.at(key), out);
  }
}

/// Replace a Boolean precision flag with an explicit precision selection, preserving an existing
/// selection.
void migrate_gui_precision_record(nlohmann::json& record, const char* old_field) {
  if (auto legacy = record.find(old_field); legacy != record.end()) {
    if (!record.contains("precision"))
      record["precision"] =
          static_cast<int>(legacy->get<bool>() ? rfdetr::ComputePrecision::Float16
                                               : rfdetr::ComputePrecision::Float32);
    record.erase(old_field);
  }
}

/// Round a native floating-point setting to the nearest hundredth.
[[nodiscard]] float quantize_hundredths(const float value) noexcept {
  return std::round(value * 100.0F) / 100.0F;
}

/// Return the value rounded to two decimal places in JSON's numeric representation.
[[nodiscard]] double json_hundredths(const float value) noexcept {
  return std::round(static_cast<double>(value) * 100.0) / 100.0;
}

/// Read the optional compilation setting and fall back to selective compilation for unsupported
/// values.
void get_optional_compile_mode(const nlohmann::json& j, const char* key,
                               rfdetr::CompilationMode& out) {
  int compile_mode = static_cast<int>(out);
  get_optional(j, key, compile_mode);
  out = compile_mode >= static_cast<int>(rfdetr::CompilationMode::kNone) &&
                compile_mode <= static_cast<int>(rfdetr::CompilationMode::kFullTrace)
            ? static_cast<rfdetr::CompilationMode>(compile_mode)
            : rfdetr::CompilationMode::kSelective;
}

/// Map a stored artifact index to a recognized format or the caller's fallback.
[[nodiscard]] ModelArtifactInputKind model_input_from_index(
    const int value, const ModelArtifactInputKind fallback) noexcept {
  const auto kind = static_cast<ModelArtifactInputKind>(value);
  return frameworks::reflection::enum_contains(kind) ? kind : fallback;
}

/// Decode the model origin index, defaulting to the supplied origin for unknown values.
[[nodiscard]] ModelSelectionSource model_selection_source_from_index(
    const int value,
    const ModelSelectionSource fallback = ModelSelectionSource::Canonical) noexcept {
  switch (static_cast<ModelSelectionSource>(value)) {
    case ModelSelectionSource::Canonical:
      return ModelSelectionSource::Canonical;
    case ModelSelectionSource::Custom:
      return ModelSelectionSource::Custom;
  }
  return fallback;
}

/// Use the common draft selection while converting workflow-specific model fields.
using mmltk::controller::contracts::ModelArtifactSelectionState;
/// External section holding input directories and compiled split paths.
constexpr const char* kDatasetPathsKey = "dataset_paths";
/// Section shared by workflow model selections and associated file paths.
constexpr const char* kModelArtifactsKey = "model_artifacts";
/// Section for device, loading and execution choices.
constexpr const char* kExecutionKey = "execution";
/// Section carrying the training recipe, schedule and worker configuration.
constexpr const char* kTrainingKey = "training";
/// Section for image transformations and their preview settings.
constexpr const char* kAugmentationKey = "augmentation";
/// Section containing evaluation options within the validation workflow.
constexpr const char* kValidationKey = "validation";
/// External key identifying prediction settings and their workflow section.
constexpr const char* kPredictKey = "predict";
/// Document key identifying the annotation workflow and editing preferences.
constexpr const char* kAnnotateKey = "annotate";
/// External key for model conversion and deployment options.
constexpr const char* kExportKey = "export";
/// Document key for browsing and gallery preferences.
constexpr const char* kExploreKey = "explore";

/// Reset unsupported selections and supply the preset resolution when needed. Validation retains
/// alternate paths for a selected input.
template <ModelArtifactSelectionView State>
void normalize_model_artifacts(ModelArtifactSelectionState& state) {
  const rfdetr::PresetCatalogEntry* preset = rfdetr::find_preset_catalog_entry(state.preset_name);
  bool unsupported_input = state.input != ModelArtifactInputKind::None;
  visit_model_inputs<State>([&]<ModelArtifactInputKind Kind, auto, auto>() {
    if (state.input == Kind)
      unsupported_input = false;
  });
  if (preset == nullptr || unsupported_input) {
    state = ModelArtifactSelectionState{};
    return;
  }
  state.preset_name = preset->preset_name;
  if (state.resolution <= 0) {
    state.resolution = static_cast<int>(preset->resolution);
  }
  if (state.input == ModelArtifactInputKind::None) {
    clear_model_inputs(state);
    return;
  }
  if (state.source == ModelSelectionSource::Canonical) {
    state.input = ModelArtifactInputKind::Weights;
    if constexpr (!std::same_as<State, ValidateViewState>)
      clear_model_inputs(state, state.input);
  }
}

/// Mark a borrowed floating-point field for rounding to hundredths in both directions.
template <typename T>
struct Hundredths {
  /// Field referenced during the current conversion.
  T& value;
};

/// Infer the borrowed field type while preserving constness.
template <typename T>
Hundredths(T&) -> Hundredths<T>;
// One field list per struct drives both serialization directions: the same visit_* lambda is invoked
// with a JsonFieldWriter to emit JSON and with a JsonFieldReader to apply it back onto the state.
/// Select storage budgets for live and training records. Zero bytes selects ordinary field
/// conversion.
template <class T>
constexpr auto record_limits = [] {
  /// Serialization limits used by bounded settings records.
  using Limits = frameworks::serialization::wire::Limits;
  if constexpr (std::same_as<T, LiveViewState>)
    return kLiveSettingsPersistenceLimits;
  else if constexpr (std::same_as<T, rfdetr::DeploymentBuild> ||
                     std::same_as<T, rfdetr::TrainRecipeSettings> ||
                     std::same_as<T, rfdetr::TrainLaneConfiguration> ||
                     std::same_as<T, rfdetr::TrainDataPolicy> ||
                     std::same_as<T, std::vector<rfdetr::TrainingWorker>>)
    return rfdetr::kTrainRequestJsonLimits;
  else
    return Limits{.max_bytes = 0};
}();

/// Encode a reflected value within its limits. Also reject live JSON exceeding the byte budget
/// after escaping.
template <class T>
nlohmann::json persisted_record(const T& value) {
  const auto scratch = std::make_unique_for_overwrite<std::byte[]>(record_limits<T>.max_bytes);
  auto record = mmltk::frameworks::serialization::reflected_json(
      value, {scratch.get(), record_limits<T>.max_bytes}, record_limits<T>);
  if constexpr (std::same_as<T, LiveViewState>) {
    // Reload parses this compact JSON after merging legacy defaults. Escaped text
    // can be considerably larger than its already bounded named CBOR projection.
    if (record.dump().size() > record_limits<T>.max_bytes)
      throw std::runtime_error("Live settings exceed the JSON persistence budget");
  }
  return record;
}

/// Derive missing deployment precision from export options, preserving an explicit deployment
/// configuration.
void migrate_export_deployment(nlohmann::json& output, const nlohmann::json& execution) {
  const bool legacy_output = output.contains("export_onnx") && output.contains("build_tensorrt");
  if (output.contains("deployment") || (!legacy_output && !execution.contains("allow_fp16")))
    return;
  const bool fp16 = output.value("build_tensorrt", true) && execution.value("allow_fp16", true);
  output["deployment"] = persisted_record(
      rfdetr::DeploymentBuild{.precision = fp16 ? rfdetr::DeploymentPrecision::Float16
                                                : rfdetr::DeploymentPrecision::Float32});
}

/// Mark a learning profile identifier for specialized persistence.
template <typename T>
struct ProfileKey {
  /// Borrowed selection key read or written during the visit.
  T& value;
};

/// Deduce the profile key's type from the referenced setting.
template <typename T>
ProfileKey(T&) -> ProfileKey<T>;

/// Emit external JSON using the same field lists as the reader.
struct JsonFieldWriter {
  /// Write the selected learning profile's string identifier.
  template <class T>
  void operator()(const char* key, const ProfileKey<T>& profile) const {
    json[key] = profile.value;
  }

  /// Borrowed JSON object receiving the current section's fields.
  nlohmann::json& json;

  /// Serialize a bounded record, integer enum or ordinary JSON value according to its type.
  template <typename T>
  void operator()(const char* key, const T& value) const {
    if constexpr (record_limits<T>.max_bytes != 0) {
      json[key] = persisted_record(value);
    } else if constexpr (std::is_enum_v<T>) {
      json[key] = static_cast<int>(value);
    } else {
      json[key] = value;
    }
  }

  /// Write the deployment record or explicit null when disabled.
  void operator()(const char* key, const std::optional<rfdetr::DeploymentBuild>& value) const {
    json[key] = value ? persisted_record(*value) : nlohmann::json(nullptr);
  }

  /// Persist the backend selection using the inference parser's external spelling.
  void operator()(const char* key,
                  const std::optional<rfdetr::InferenceArtifactKind>& backend) const {
    json[key] = rfdetr::inference_backend_spelling(backend);
  }

  /// Encode compilation mode by its integer value.
  void operator()(const char* key, const rfdetr::CompilationMode& value) const {
    json[key] = static_cast<int>(value);
  }

  /// Write the scheduler using its canonical command-line name.
  void operator()(const char* key, const rfdetr::TrainLrSchedulerKind& value) const {
    json[key] = rfdetr::cli_enum_spelling(value);
  }

  /// Write the matching strategy using its canonical command-line name.
  void operator()(const char* key, const rfdetr::TrainAssignmentKind& value) const {
    json[key] = rfdetr::cli_enum_spelling(value);
  }

  /// Store the marked number rounded to two decimal places.
  template <typename T>
  void operator()(const char* key, const Hundredths<T>& field) const {
    json[key] = json_hundredths(field.value);
  }

  /// Build a child object with the supplied field visitor before installing it under the requested
  /// key.
  template <typename T, typename FieldVisitor>
  void nested(const char* key, const T& value, const FieldVisitor& fields) const {
    nlohmann::json child = nlohmann::json::object();
    fields(value, JsonFieldWriter{child});
    json[key] = std::move(child);
  }
};

/// Merge recognized schema members recursively, admitting optional fields even when absent from
/// current storage.
template <class T>
void apply_known_json_fields(nlohmann::json& destination, const nlohmann::json& patch) {
  if (!patch.is_object())
    throw std::runtime_error("settings record must be an object");
  /// Use the native schema to identify eligible document keys.
  namespace reflection = frameworks::reflection;
  // Absent optional members are omitted from named persistence. Their presence
  // in the schema, rather than the current value, admits a saved replacement.
  frameworks::reflection::visit_record_fields<T>([&]<class Declaration>(const auto& field) {
    const auto found = patch.find(field.member_name);
    if (found == patch.end())
      return;
    auto& value = destination[std::string(field.member_name)];
    /// Contained type used to recognize nested optional records.
    using Member = reflection::OptionalValueT<typename Declaration::member_type>;
    /// Find materialized policies for records requiring recursive patch application.
    using reflection::materialized_field_policies;
    if constexpr (requires { materialized_field_policies(std::type_identity<Member>{}); }) {
      if (value.is_object() && found->is_object()) {
        apply_known_json_fields<Member>(value, *found);
        return;
      }
    }
    value = *found;
  });
}
/// Recognize the two nested training supervision configurations.
template <class T>
concept SupervisionGroup = std::same_as<T, rfdetr::MatchFreeSupervisionConfig> ||
                           std::same_as<T, rfdetr::DenoisingSupervisionConfig>;

/// Apply external JSON using the shared field lists and each setting's conversion policy.
struct JsonFieldReader {
  /// Resolve named or numeric profile selections, rejecting malformed identifiers and clearing
  /// unavailable names.
  void operator()(const char* key, const ProfileKey<std::string>& profile) const {
    const auto field = json.find(key);
    if (field == json.end())
      return;
    std::string selection;
    if (field->is_string()) {
      selection = field->get<std::string>();
      if (!selection.empty() && !rfdetr::valid_learning_profile_key(selection))
        throw std::invalid_argument("invalid learning profile");
    } else {
      const auto legacy =
          frameworks::serialization::decode_json_integer_exact<std::uint8_t>(*field);
      if (legacy) {
        const auto& profiles = rfdetr::learning_profiles().profiles;
        const auto found =
            std::ranges::find(profiles, legacy, &rfdetr::LearningProfileDefinition::legacy_id);
        if (found == profiles.end())
          throw std::invalid_argument("invalid learning profile");
        selection = found->key;
      }
    }
    if (!selection.empty() &&
        !std::ranges::contains(rfdetr::learning_profiles().profiles, selection,
                               &rfdetr::LearningProfileDefinition::key))
      selection.clear();
    profile.value = std::move(selection);
  }

  /// Borrowed object supplying values throughout this section's visit.
  const nlohmann::json& json;

  /// Merge bounded records into the current values, replacing complete worker lists.
  template <typename T>
  void operator()(const char* key, T& value) const {
    if constexpr (record_limits<T>.max_bytes != 0) {
      const auto found = json.find(key);
      if (found != json.end()) {
        auto candidate = persisted_record(value);
        if constexpr (std::same_as<T, std::vector<rfdetr::TrainingWorker>>)
          candidate = *found;
        else
          apply_known_json_fields<T>(candidate, *found);
        if constexpr (std::same_as<T, LiveViewState> || std::same_as<T, rfdetr::DeploymentBuild>) {
          std::vector<std::byte> scratch(record_limits<T>.max_bytes);
          frameworks::serialization::complete_reflected_json(candidate, value, scratch,
                                                             record_limits<T>);
        }
        value = mmltk::frameworks::serialization::decode_reflected_json<T>(candidate.dump(),
                                                                           record_limits<T>);
      }
    } else if constexpr (std::is_same_v<T, mmltk::backend::data::BenchmarkDatasetVariant> ||
                         std::is_same_v<T, mmltk::backend::data::CoconutValidation>) {
      auto index = static_cast<std::underlying_type_t<T>>(value);
      get_optional(json, key, index);
      value = static_cast<T>(index);
    } else if constexpr (std::is_enum_v<T>) {
      int index = static_cast<int>(value);
      get_optional(json, key, index);
      value = static_cast<T>(index);
    } else {
      get_optional(json, key, value);
    }
  }

  /// Require an exact recognized ordinal for training transport or normalization.
  template <class T>
    requires(std::same_as<T, rfdetr::TrainingTransport> ||
             std::same_as<T, rfdetr::TrainingNormalization>)
  void operator()(const char* key, T& value) const {
    if (const auto found = json.find(key); found != json.end()) {
      /// Declared integer representation of the execution choice.
      using Index = std::underlying_type_t<T>;
      const auto selection =
          static_cast<T>(frameworks::serialization::decode_json_integer_exact<Index>(*found));
      if (!frameworks::reflection::enum_contains(selection)) {
        throw std::invalid_argument("invalid training execution setting");
      }
      value = selection;
    }
  }

  /// Decode the transfer policy, restricting the compatibility preference to host copies or
  /// GDRCopy.
  void operator()(const char* key, mmltk::backend::data::SourceTransfer& value) const {
    /// Backend transfer enumeration used to validate stored choices.
    using Transfer = mmltk::backend::data::SourceTransfer;
    if (const auto found = json.find(key); found != json.end()) {
      const auto selection = static_cast<Transfer>(
          mmltk::frameworks::serialization::decode_json_integer_exact<std::uint8_t>(*found));
      if (!mmltk::frameworks::reflection::enum_contains(selection) ||
          (std::string_view(key) == "legacy_preference" && selection != Transfer::H2d &&
           selection != Transfer::GdrCopy))
        throw std::invalid_argument("invalid source transfer selection");
      value = selection;
    } else if (std::string_view(key) == "legacy_preference") {
      if (auto old = json.find("h2d_dataloader"); old != json.end()) {
        if (!old->is_boolean())
          throw std::invalid_argument("invalid legacy source preference");
        value = mmltk::backend::data::legacy_transfer(old->get<bool>());
      }
    }
  }

  /// Preserve absent deployment settings, reset on null or decode a migrated build record.
  void operator()(const char* key, std::optional<rfdetr::DeploymentBuild>& value) const {
    const auto found = json.find(key);
    if (found == json.end())
      return;
    if (found->is_null())
      value.reset();
    else {
      auto deployment = *found;
      rfdetr::migrate_deployment_record(deployment);
      value = frameworks::serialization::decode_reflected_json<rfdetr::DeploymentBuild>(
          deployment.dump(), record_limits<rfdetr::DeploymentBuild>);
    }
  }

  /// Parse a present inference backend spelling into the optional selection.
  void operator()(const char* key, std::optional<rfdetr::InferenceArtifactKind>& backend) const {
    if (auto found = json.find(key); found != json.end())
      backend = rfdetr::parse_inference_backend(found->get<std::string>());
  }

  /// Apply the optional compilation mode with its selective fallback.
  void operator()(const char* key, rfdetr::CompilationMode& value) const {
    get_optional_compile_mode(json, key, value);
  }

  /// Accept recognized scheduler names or numeric indices and ignore unsupported selections.
  void operator()(const char* key, rfdetr::TrainLrSchedulerKind& value) const {
    const auto found = json.find(key);
    if (found == json.end())
      return;
    if (found->is_number_integer()) {
      const int index = found->get<int>();
      const auto candidate = static_cast<rfdetr::TrainLrSchedulerKind>(index);
      if (mmltk::frameworks::reflection::enum_contains(candidate))
        value = candidate;
      return;
    }
    if (!found->is_string())
      return;
    if (const auto parsed = rfdetr::train_lr_scheduler_from_spelling(found->get<std::string>()))
      value = *parsed;
  }

  // CLEANUP-IGNORE: Assignment rejects invalid strings; scheduler loading tolerates legacy integers and ignores unsupported values.
  /// Require a recognized assignment strategy string when present or throw.
  void operator()(const char* key, rfdetr::TrainAssignmentKind& value) const {
    const auto found = json.find(key);
    if (found == json.end())
      return;
    if (!found->is_string())
      throw std::runtime_error("training assignment must be a canonical string");
    const auto parsed = rfdetr::train_assignment_from_spelling(found->get<std::string>());
    if (!parsed)
      throw std::runtime_error("training assignment is invalid");
    value = *parsed;
  }

  /// Keep the current input format when its saved index is unrecognized.
  void operator()(const char* key, ModelArtifactInputKind& value) const {
    int index = static_cast<int>(value);
    get_optional(json, key, index);
    value = model_input_from_index(index, value);
  }

  // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
  /// Keep the current model origin when its saved index is unrecognized.
  void operator()(const char* key, ModelSelectionSource& value) const {
    int index = static_cast<int>(value);
    get_optional(json, key, index);
    value = model_selection_source_from_index(index, value);
  }

  // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
  /// Restore the Explore split, falling back to training for an invalid index.
  void operator()(const char* key, ExploreDatasetSource& value) const {
    int index = static_cast<int>(value);
    get_optional(json, key, index);
    value = index >= static_cast<int>(ExploreDatasetSource::Train) &&
                    index <= static_cast<int>(ExploreDatasetSource::Custom)
                ? static_cast<ExploreDatasetSource>(index)
                : ExploreDatasetSource::Train;
  }

  // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
  /// Select shuffled browsing only for its explicit code, otherwise use sequential order.
  void operator()(const char* key, ExploreOrder& value) const {
    int index = static_cast<int>(value);
    get_optional(json, key, index);
    value = index == static_cast<int>(ExploreOrder::Shuffled) ? ExploreOrder::Shuffled
                                                              : ExploreOrder::Sequential;
  }

  // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
  /// Restore Fast or Neural scaling when selected and use Basic for other codes.
  void operator()(const char* key, ExploreDetailScaleMode& value) const {
    int index = static_cast<int>(value);
    get_optional(json, key, index);
    switch (index) {
      case static_cast<int>(ExploreDetailScaleMode::Fast):
        value = ExploreDetailScaleMode::Fast;
        break;
      case static_cast<int>(ExploreDetailScaleMode::Neural):
        value = ExploreDetailScaleMode::Neural;
        break;
      case static_cast<int>(ExploreDetailScaleMode::Basic):
      default:
        value = ExploreDetailScaleMode::Basic;
        break;
    }
  }

  /// Read the marked value if supplied and round it to hundredths.
  template <typename T>
  void operator()(const char* key, const Hundredths<T>& field) const {
    get_optional(json, key, field.value);
    field.value = quantize_hundredths(field.value);
  }

  /// Apply nested objects with candidate validation for supervision and benchmark selection.
  template <typename T, typename FieldVisitor>
  void nested(const char* key, T& value, const FieldVisitor& fields) const {
    const auto found = json.find(key);
    if constexpr (std::is_same_v<T, rfdetr::TrainingSupervisionConfig>) {
      T candidate{};
      if (found == json.end()) {
        value = candidate;
        return;
      }
      if (!found->is_object())
        throw std::runtime_error("training_supervision must be an object");
      fields(candidate, JsonFieldReader{*found});
      if (!rfdetr::training_supervision_config_valid(candidate))
        throw std::runtime_error("training_supervision violates canonical constraints");
      value = candidate;
    } else if constexpr (std::is_same_v<T, mmltk::backend::data::BenchmarkDatasetSelection>) {
      if (found == json.end())
        return;
      if (!found->is_object())
        throw std::runtime_error("benchmark_selection must be an object");
      T candidate{.dataset = value.dataset, .validation = value.validation};
      fields(candidate, JsonFieldReader{*found});
      if (!mmltk::backend::data::valid_benchmark_selection(candidate))
        throw std::runtime_error("benchmark selection is invalid");
      value = candidate;
    } else if constexpr (SupervisionGroup<T>) {
      if (found == json.end())
        return;
      if (!found->is_object())
        throw std::runtime_error(std::string(key) + " must be an object");
      fields(value, JsonFieldReader{*found});
    } else if (found != json.end() && found->is_object()) {
      fields(value, JsonFieldReader{*found});
    }
  }
};

/// Build a new JSON object from a state's shared field visitor.
template <typename State, typename FieldVisitor>
[[nodiscard]] nlohmann::json snapshot_fields(const State& state, const FieldVisitor& fields) {
  nlohmann::json json = nlohmann::json::object();
  fields(state, JsonFieldWriter{json});
  return json;
}

/// Emit each reflected field immediately in its declared position.
constexpr auto declaration_order = []<auto>(const auto& emit) {
  emit();
};

/// Walk named record members with an optional ordering policy for the external format.
template <class Record, class State, class Visitor, class Order = decltype(declaration_order)>
void visit_record_fields(State& state, const Visitor& visit,
                         const Order& order = declaration_order) {
  frameworks::reflection::visit_record_fields<Record>([&]<class Declaration>(const auto& field) {
    order.template operator()<Declaration::pointer>(
        [&] { visit(field.member_name.data(), state.*Declaration::pointer); });
  });
}

/// Visit the corresponding destination member under the source name when a match exists.
template <auto SourceMember, class State, class Visitor>
void visit_matching_field(State& state, const Visitor& visit) {
  /// Matched destination declaration, or void when the setting is absent.
  using Field =
      frameworks::reflection::matching_record_field_t<std::remove_cvref_t<State>, SourceMember>;
  if constexpr (!std::same_as<Field, void>)
    visit(frameworks::reflection::materialized_member_name<SourceMember>().data(),
          state.*Field::pointer);
}

/// Visit all reflected source fields that also exist in the target state.
template <class Record, class State, class Visitor>
void visit_matching_fields(State& state, const Visitor& visit) {
  frameworks::reflection::visit_materialized_members<Record>(
      [&]<class Field>(const auto&) { visit_matching_field<Field::pointer>(state, visit); });
}

/// Project only matching filesystem paths from the canonical model request.
constexpr auto model_path_fields = [](auto& state, const auto& visit) {
  frameworks::reflection::visit_materialized_members<rfdetr::ModelArtifactRequest>(
      [&]<class Field>(const auto&) {
        if constexpr (std::same_as<typename Field::member_type, std::filesystem::path>)
          visit_matching_field<Field::pointer>(state, visit);
      });
};
/// Use the compile output schema for both reading and writing dataset options.
constexpr auto compile_output_fields = [](auto& value, const auto& fields) {
  visit_record_fields<mmltk::backend::data::CompileOutputOptions>(value, fields);
};
/// Translate the selected benchmark and validation variant through their native fields.
constexpr auto benchmark_selection_fields = [](auto& selection, const auto& fields) {
  visit_record_fields<mmltk::backend::data::BenchmarkDatasetSelection>(selection, fields);
};
/// Persist the workflow output mode and destination through one field list.
constexpr auto output_selection_fields = [](auto& state, const auto& visit) {
  visit_record_fields<WorkflowOutputSelection>(state, visit);
};
/// Map prediction saving choices through the reflected output settings.
constexpr auto prediction_output_fields = [](auto& state, const auto& visit) {
  visit_record_fields<PredictionOutputSettings>(state, visit);
};
/// Translate evaluation display preferences separately from execution settings.
constexpr auto validation_display_fields = [](auto& state, const auto& visit) {
  visit_record_fields<ValidationDisplaySettings>(state, visit);
};
/// Expose source selection fields to both persistence directions.
constexpr auto source_fields = [](auto& state, const auto& visit) {
  visit_record_fields<SourceSelectionState>(state, visit);
};
/// Group benchmark override, dataset selection and compile output options.
constexpr auto compile_selection_fields = [](auto& state, const auto& visit) {
  visit("compile_benchmark_dataset_override", state.compile_benchmark_dataset_override);
  visit.nested("benchmark_selection", state.benchmark_selection, benchmark_selection_fields);
  visit.nested("compile_output", state.compile_output, compile_output_fields);
};
/// Translate training dataset roots, linked split paths and compilation choices.
constexpr auto train_dataset_fields = [](auto& state, const auto& visit) {
  visit("source_dir", state.dataset_source_dir);
  visit("compiled_directory", state.compiled_dataset_dir);
  visit("use_compiled_directory_defaults", state.use_compiled_directory_defaults);
  visit("train_compiled_path", state.request.train_compiled_path);
  visit("val_compiled_path", state.request.val_compiled_path);
  visit("test_compiled_path", state.request.test_compiled_path);
  visit("overwrite", state.overwrite_compiled_dataset);
  visit("compile_dimensions", state.compile_dimensions);
  visit("resize_mode", state.compile_resize_mode);
  visit("resize_method", state.compile_resize_method);
  visit("perceptual_downscale", state.compile_perceptual_downscale);
  compile_selection_fields(state, visit);
};
/// Map validation input paths to the compiled and source directory keys.
constexpr auto validate_dataset_fields = [](auto& request, const auto& visit) {
  visit("compiled_path", request.compiled_path);
  visit("source_dir", request.source_dir);
};
/// Visit remote and local training target settings through the execution pane schema.
constexpr auto train_execution_target_fields = [](auto& state, const auto& visit) {
  visit_record_fields<TrainExecutionPaneState>(state, visit);
};
/// Persist profile, training request and supervision settings in stable error-reporting order
/// across both layouts.
constexpr auto train_training_fields = [](auto& state, const auto& visit) {
  visit("learning_profile", ProfileKey{state.learning_profile});
  auto& request = state.request;
  visit_record_fields<rfdetr::OptionalDeploymentRequest>(request, visit);
  visit("recipe", request.recipe);
  visit("lane_configuration", request.lane_configuration);
  visit("data_policy", request.data_policy);
  visit("validation_lanes", request.validation_lanes);
  visit("unfreeze_encoder_last_epochs", request.unfreeze_encoder_last_epochs);
  visit("disable_augmentation_last_epochs", request.disable_augmentation_last_epochs);
  visit("resume_path", request.resume_path);
  visit("resume_epochs_edited", state.resume_epochs_edited);
  visit("from_scratch", request.from_scratch);
  /// Hyperparameter declarations interleaved with request-specific settings in the persisted order.
  /// Preserve validation order so both persisted layouts report the same first malformed field.
  using Hyper = rfdetr::TrainHyperparameters;
  const auto insert = [&]<auto... Members> {
    (visit(frameworks::reflection::materialized_member_name<Members>().data(), request.*Members),
     ...);
  };
  visit_record_fields<Hyper>(request, visit, [&]<auto Member>(const auto& emit) {
    constexpr auto member = std::meta::reflect_constant(Member);
    if constexpr (member == std::meta::reflect_constant(&Hyper::num_queries) ||
                  member == std::meta::reflect_constant(&Hyper::eval_max_dets))
      return;
    emit();
    if constexpr (member == std::meta::reflect_constant(&Hyper::grad_accum_steps))
      insert.template operator()<&Hyper::num_queries, &Hyper::eval_max_dets>();
    if constexpr (member == std::meta::reflect_constant(&Hyper::ema_tau))
      insert.template
      operator()<&rfdetr::TrainRequest::print_freq, &rfdetr::TrainRequest::prefetch_factor,
                 &rfdetr::TrainRequest::seed>();
    if constexpr (member == std::meta::reflect_constant(&Hyper::use_ema))
      insert.template operator()<&rfdetr::TrainRequest::validation_profile>();
  });
  visit("distributed_store_path", request.distributed_store_path);
  visit("distributed_rank", request.distributed_rank);
  visit("distributed_world_size", request.distributed_world_size);
  visit("distributed_worker", request.distributed_worker);
  visit("local_device_ids", request.device_ids);
  visit("worker_devices", request.worker_devices);
  visit("worker_plan", request.worker_plan);
  visit("transport", request.transport);
  visit_record_fields<rfdetr::TrainingBatchPolicy>(request, visit);
  visit.nested("training_supervision", request.training_supervision,
               [](auto& supervision, const auto& nested) {
                 visit_record_fields<rfdetr::TrainingSupervisionConfig>(
                     supervision, [&](const char* name, auto& member) {
                       /// Type distinguishing nested supervision groups from individual controls.
                       using Member = std::remove_cvref_t<decltype(member)>;
                       if constexpr (SupervisionGroup<Member>)
                         nested.nested(name, member, [](auto& record, const auto& fields) {
                           visit_record_fields<Member>(record, fields);
                         });
                       else
                         nested(name, member);
                     });
               });
};
/// Visit augmentation parameters, rounding the group probability to hundredths.
constexpr auto augmentation_group_fields = [](auto& group, const auto& visit) {
  /// Canonical augmentation record identifying which member receives probability rounding.
  using Group = rfdetr::AugmentationGroupConfig;
  mmltk::frameworks::reflection::visit_materialized_members<Group>(
      [&]<class Field>(const auto& fact) {
        auto& value = group.*Field::pointer;
        if constexpr (Field::pointer == &Group::probability)
          visit(fact.member_name.data(), Hundredths{value});
        else
          visit(fact.member_name.data(), value);
      });
};
/// Group GPU augmentation controls and round copy-paste probability consistently.
constexpr auto gpu_augmentation_fields = [](auto& config, const auto& visit) {
  visit("enabled", config.enabled);
  visit("perceptual_downscale", config.perceptual_downscale);
  template for (constexpr auto group : rfdetr::kGpuAugmentationGroups) {
    visit.nested(mmltk::frameworks::reflection::materialized_member_name<group>().data(),
                 config.*group, augmentation_group_fields);
  }
  visit("copy_paste_probability", Hundredths{config.copy_paste_probability});
};
/// Persist the shared model selection and the input paths supported by this particular view.
template <ModelArtifactSelectionView State>
constexpr auto model_artifact_fields = [](auto& state, const auto& visit) {
  visit("preset_name", state.preset_name);
  visit("resolution", state.resolution);
  visit("source", state.source);
  visit("input", state.input);
  visit("class_layout_path", state.class_layout_path);
  visit_model_inputs<State>([&]<ModelArtifactInputKind, auto Member, auto>() {
    visit(frameworks::reflection::materialized_member_name<Member>().data(), state.*Member);
  });
};
/// Group training worker placement, loading and compilation settings.
constexpr auto train_execution_fields = [](auto& request, const auto& visit) {
  visit("numa_nodes", request.numa_nodes);
  visit_record_fields<mmltk::backend::data::DataLoadingOptions>(request, visit);
  visit("cpu_affinity", request.cpu_affinity);
  visit("workers", request.workers);
  visit("lanes", request.lanes);
  visit("progress_bar", request.progress_bar);
  visit("compile_mode", request.compilation_mode);
};
/// Map inference execution fields while retaining the external compilation mode spelling.
constexpr auto inference_execution_fields = [](auto& request, const auto& visit) {
  visit_record_fields<rfdetr::InferenceExecutionConfig>(
      request, [&](const char* name, auto& field) {
        visit(std::string_view{name} == "compilation_mode" ? "compile_mode" : name, field);
      });
};
/// Extend common inference settings with the validation lane count.
constexpr auto validate_execution_fields = [](auto& request, const auto& visit) {
  inference_execution_fields(request, visit);
  visit("lanes", request.lanes);
};
/// Include prediction lanes and progress display alongside shared inference options.
constexpr auto predict_execution_fields = [](auto& request, const auto& visit) {
  inference_execution_fields(request, visit);
  visit("lanes", request.lanes);
  visit("progress_bar", request.progress_bar);
};
/// Visit export settings matching the backend device and engine build records.
constexpr auto export_execution_fields = [](auto& state, const auto& visit) {
  visit_matching_fields<rfdetr::DeviceExecutionConfig>(state, visit);
  visit_matching_fields<rfdetr::BuildEngineRequest>(state, visit);
};
/// Add compilation mode to the execution fields shared with export.
constexpr auto annotate_execution_fields = [](auto& state, const auto& visit) {
  export_execution_fields(state, visit);
  visit("compile_mode", state.compile_mode);
};

/// Translate the common preset, resolution, origin and input fields for standalone workflow
/// records.
template <class Selection, class Visitor>
void workflow_selection_fields(Selection& selection, const Visitor& visit) {
  visit("preset_name", selection.preset_name);
  visit("model_resolution", selection.resolution);
  visit("model_source", selection.source);
  visit("model_input", selection.input);
}

/// Append model choices and any supported output section to an existing workflow object.
template <ModelArtifactSelectionView State>
void add_workflow_selection_json(nlohmann::json& json, const State& state) {
  ModelArtifactSelectionState selection = model_artifacts(state);
  JsonFieldWriter write{json};
  workflow_selection_fields(selection, write);
  if constexpr (requires { state.output; })
    write.nested("output", state.output, output_selection_fields);
}

/// Apply model choices and any supported output section to the destination workflow.
template <ModelArtifactSelectionView State>
void apply_workflow_selection_json(const nlohmann::json& json, State& state) {
  ModelArtifactSelectionState selection = model_artifacts(state);
  JsonFieldReader read{json};
  workflow_selection_fields(selection, read);
  apply_model_artifacts(state, selection);
  if constexpr (requires { state.output; })
    read.nested("output", state.output, output_selection_fields);
}

/// Translate split paths, compile choices, weights and loading fields in standalone training JSON.
constexpr auto train_flat_fields = [](auto& state, auto& artifact_state, const auto& visit) {
  visit("train_compiled_path", state.request.train_compiled_path);
  visit("val_compiled_path", state.request.val_compiled_path);
  visit("test_compiled_path", state.request.test_compiled_path);
  compile_selection_fields(state, visit);
  visit("weights_path", artifact_state.weights_path);
  visit("class_layout_path", artifact_state.class_layout_path);
  visit_record_fields<mmltk::backend::data::DataLoadingOptions>(state.request, visit);
  visit("cpu_affinity", state.request.cpu_affinity);
  visit("workers", state.request.workers);
  visit("lanes", state.request.lanes);
  visit("progress_bar", state.request.progress_bar);
  visit("compile_mode", state.request.compilation_mode);
};
/// Share evaluation, deployment and recompilation fields between sectioned and standalone
/// validation documents.
constexpr auto validation_fields = [](auto& state, const auto& visit) {
  visit_record_fields<rfdetr::OptionalDeploymentRequest>(state, visit);
  visit("save_engine_path", state.save_engine_path);
  visit("split", state.split);
  visit("eval_order", state.eval_order);
  visit("deployment_backend", state.deployment_backend);
  visit("resolution", state.resolution);
  visit("limit_images", state.limit_images);
  visit("alignment_images", state.alignment_images);
  visit("candidate_count", state.candidate_count);
  visit("eval_max_dets", state.eval_max_dets);
  visit("batch_size", state.batch_size);
  visit("prefetch_factor", state.prefetch_factor);
  visit("recompile", state.recompile);
  visit("profile", state.profile);
  visit("write_report_json", state.write_report_json);
  visit("compile_resize_mode", state.compile_resize_mode);
  visit("compile_resize_method", state.compile_resize_method);
  visit("compile_workers", state.compile_workers);
  visit("compile_cuda_mask_batch_size", state.compile_cuda_mask_batch_size);
  visit("compile_cuda_device_id", state.compile_cuda_device_id);
  visit("log_mode", state.log_mode);
};
/// Combine execution, source, model paths and evaluation fields for standalone validation JSON.
constexpr auto validate_flat_fields = [](auto& state, const auto& visit) {
  validate_execution_fields(state, visit);
  visit("compiled_path", state.compiled_path);
  visit("source_dir", state.source_dir);
  model_path_fields(state, visit);
  validation_fields(state, visit);
};
/// Translate prediction deployment, resizing, backend, batch and detection thresholds.
constexpr auto predict_fields = [](auto& state, const auto& visit) {
  visit_record_fields<rfdetr::OptionalDeploymentRequest>(state, visit);
  visit("resize_method", state.resize_method);
  visit("backend", state.backend);
  visit("batch_size", state.batch_size);
  visit("max_dets_per_image", state.max_dets_per_image);
  visit("threshold", state.threshold);
};
/// Map prediction overlays and JSON report preferences.
constexpr auto predict_preferences = [](auto& state, const auto& visit) {
  visit("show_keypoints", state.show_keypoints);
  visit("show_uncertainty", state.show_uncertainty);
  visit("write_report_json", state.write_report_json);
};
/// Combine loading, model paths, execution and inference settings for standalone prediction JSON.
constexpr auto predict_flat_fields = [](auto& state, const auto& visit) {
  visit_record_fields<mmltk::backend::data::DataLoadingOptions>(state, visit);
  model_path_fields(state, visit);
  visit("cpu_affinity", state.cpu_affinity);
  visit("device_id", state.device_id);
  visit("workers", state.workers);
  visit("lanes", state.lanes);
  visit("precision", state.precision);
  visit("progress_bar", state.progress_bar);
  visit("compile_mode", state.compilation_mode);
  predict_fields(state, visit);
};
/// Persist annotation profile, output, detection and frame preferences.
constexpr auto annotate_fields = [](auto& state, const auto& visit) {
  visit("learning_profile", ProfileKey{state.learning_profile});
  visit("output_dir", state.output_dir);
  visit("split", state.split);
  visit("backend", state.backend);
  visit("max_dets_per_image", state.max_dets_per_image);
  visit("threshold", state.threshold);
  visit("full_frame", state.full_frame);
};
/// Combine annotation sources, artifacts, execution and editing choices for standalone JSON.
constexpr auto annotate_flat_fields = [](auto& state, const auto& visit) {
  visit("source", state.source);
  model_path_fields(state, visit);
  annotate_execution_fields(state, visit);
  annotate_fields(state, visit);
};
/// Map deployment, ONNX generation, engine build and simplification choices.
constexpr auto export_fields = [](auto& state, const auto& visit) {
  visit("deployment", state.deployment);
  visit("opset_version", state.opset_version);
  visit("export_onnx", state.export_onnx);
  visit("build_tensorrt", state.build_tensorrt);
  visit("simplify", state.simplify);
};
/// Include model paths and device choice in standalone export settings.
constexpr auto export_flat_fields = [](auto& state, const auto& visit) {
  visit("onnx_path", state.onnx_path);
  visit("weights_path", state.weights_path);
  if constexpr (requires { state.class_layout_path; })
    visit("class_layout_path", state.class_layout_path);
  visit("device_id", state.device_id);
  export_fields(state, visit);
};
/// Visit global interface preferences using their reflected names.
constexpr auto ui_settings_fields = [](auto& state, const auto& visit) {
  visit_record_fields<UiSettingsState>(state, visit);
};
/// Translate browsing preferences and normalize loaded ranges so upper bounds cover lower bounds.
constexpr auto explore_fields = [](auto& state, const auto& visit) {
  visit_record_fields<ExploreViewState>(state, [&](const char* name, auto& field) {
    if constexpr (std::same_as<std::remove_cvref_t<decltype(field)>, WorkflowOutputSelection>)
      visit.nested(name, field, output_selection_fields);
    else
      visit(name, field);
  });
  if constexpr (std::same_as<std::remove_cvref_t<decltype(visit)>, JsonFieldReader>) {
    frameworks::reflection::normalize_reflected_intrinsics(state, ExploreViewState{});
    state.max_instances = std::max(state.max_instances, state.min_instances);
    state.max_compiled_index = std::max(state.max_compiled_index, state.min_compiled_index);
  }
};

/// Visit artifact and execution sections together, normalizing model choices before applying loaded
/// selections.
template <ModelArtifactSelectionView State, class Visitor, class ExecutionFields>
void model_sections(State& state, const Visitor& visit, const ExecutionFields& execution_fields) {
  /// Workflow type whose supported model inputs determine the persisted selection.
  using View = std::remove_const_t<State>;
  auto selection = model_artifacts(state);
  visit.nested(kModelArtifactsKey, selection, [](auto& artifacts, const auto& fields) {
    model_artifact_fields<View>(artifacts, fields);
    if constexpr (std::same_as<Visitor, JsonFieldReader>)
      normalize_model_artifacts<View>(artifacts);
  });
  visit.nested(kExecutionKey, canonical_request_or_state(state), execution_fields);
  if constexpr (std::same_as<Visitor, JsonFieldReader>)
    apply_model_artifacts(state, selection);
}

/// Visit each workflow once in error-reporting order, keeping live settings as one bounded record.
template <class Visitor>
constexpr void visit_workflow_sections(Visitor&& visit) {
  /// Aggregate supplying the unique native member for each external workflow section.
  using Workflows = WorkflowSettingsState;
  visit.template operator()<&Workflows::train>("train", [](auto& state, const auto& section) {
    section.nested("output", state.output, output_selection_fields);
    section.nested(kDatasetPathsKey, state, train_dataset_fields);
    model_sections(state, section, train_execution_fields);
    section.nested(kTrainingKey, state, [](auto& train, const auto& fields) {
      train_training_fields(train, fields);
      train_execution_target_fields(train, fields);
    });
    section.nested(kAugmentationKey, state, [](auto& train, const auto& fields) {
      gpu_augmentation_fields(train.request.gpu_augmentation, fields);
      fields("visualize_in_explore", train.visualize_augmentation_in_explore);
    });
  });
  visit.template operator()<&Workflows::validate>("validate", [](auto& state, const auto& section) {
    section.nested("output", state.output, output_selection_fields);
    section.nested(kDatasetPathsKey, state.request, validate_dataset_fields);
    model_sections(state, section, validate_execution_fields);
    section.nested(kValidationKey, state.request, validation_fields);
    section.nested("display", state.display, validation_display_fields);
  });
  visit.template operator()<&Workflows::predict>(kPredictKey, [](auto& state, const auto& section) {
    section.nested("output", state.output, output_selection_fields);
    section.nested("saving", state.saving, prediction_output_fields);
    section.nested("source", state.source, source_fields);
    model_sections(state, section, predict_execution_fields);
    section.nested(kPredictKey, state, [](auto& predict, const auto& fields) {
      predict_fields(predict.request, fields);
      predict_preferences(predict, fields);
    });
  });
  visit.template operator()<&Workflows::annotate>(
      kAnnotateKey, [](auto& state, const auto& section) {
        section.nested("source", state.source, source_fields);
        model_sections(state, section, annotate_execution_fields);
        section.nested(kAnnotateKey, state, annotate_fields);
      });
  visit.template operator()<&Workflows::export_state>(
      kExportKey, [](auto& state, const auto& section) {
        section.nested("output", state.output, output_selection_fields);
        model_sections(state, section, export_execution_fields);
        section.nested(kExportKey, state, export_fields);
      });
  visit.template operator()<&Workflows::live>("live");
  visit.template operator()<&Workflows::explore>(kExploreKey, explore_fields);
}

static_assert([] consteval {
  bool complete = true;
  std::size_t count{};
  visit_workflow_sections([&]<auto>(const char*, const auto&...) { ++count; });
  frameworks::reflection::visit_record_fields<WorkflowSettingsState>([&]<class Field>(const auto&) {
    std::size_t matches{};
    visit_workflow_sections([&]<auto Member>(const char*, const auto&...) {
      matches += std::meta::reflect_constant(Member) == std::meta::reflect_constant(Field::pointer);
    });
    complete &= matches == 1;
  });
  return complete && count == frameworks::reflection::record_field_count<WorkflowSettingsState>();
}());
/// Dispatch whole-record or nested conversion according to the workflow's persistence layout.
constexpr auto workflow_fields = [](auto& workflows, const auto& visit) {
  visit_workflow_sections([&]<auto Member>(const char* key, const auto&... fields) {
    if constexpr (sizeof...(fields) == 0)
      visit(key, workflows.*Member);
    else
      visit.nested(key, workflows.*Member, fields...);
  });
};

/// Require an object with the supported integer schema version and normalize deployment and
/// precision choices.
nlohmann::json normalize_gui_settings_document_impl(const nlohmann::json& j) {
  if (!j.is_object()) {
    throw std::runtime_error("GUI settings must be a JSON object");
  }
  const auto schema_it = j.find("schema_version");
  if (schema_it == j.end()) {
    throw std::runtime_error("GUI settings schema_version is missing");
  }
  if (!schema_it->is_number_integer() && !schema_it->is_number_unsigned()) {
    throw std::runtime_error("GUI settings schema_version must be an integer");
  }
  if (mmltk::frameworks::serialization::decode_json_integer_exact<std::uint32_t>(*schema_it) !=
      kGuiSettingsSchemaVersion) {
    throw std::runtime_error("unsupported GUI settings schema_version");
  }
  auto normalized = j;
  if (auto workflows = normalized.find("workflows");
      workflows != normalized.end() && workflows->is_object()) {
    if (auto stored = workflows->find("export");
        stored != workflows->end() && stored->is_object()) {
      auto& output = (*stored)["export"];
      if (output.is_null())
        output = nlohmann::json::object();
      if (output.is_object())
        migrate_export_deployment(output, stored->value("execution", nlohmann::json::object()));
    }
    for (const auto* workflow : {"train", "validate", "predict"}) {
      auto selected = workflows->find(workflow);
      if (selected == workflows->end() || !selected->is_object())
        continue;
      const bool training = std::string_view(workflow) == "train";
      auto section = selected->find(training ? kTrainingKey : kExecutionKey);
      if (section == selected->end() || !section->is_object())
        continue;
      migrate_gui_precision_record(*section, training ? "amp" : "allow_fp16");
    }
  }
  return normalized;
}
}  // namespace

bool live_settings_fit_persistence(const LiveViewState& settings) noexcept {
  try {
    (void)persisted_record(settings);
    return true;
  } catch (...) {
    return false;
  }
}

namespace settings_json_detail {
/// Write a standalone input selection using its source fields.
void convert(JsonWrite<SourceSelectionState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  j = snapshot_fields(s, source_fields);
}

/// Apply supplied source fields to the existing input selection.
void convert(JsonRead<SourceSelectionState> value) {
  const auto& j = value.json;
  auto& s = value.state;
  source_fields(s, JsonFieldReader{j});
}

/// Write standalone training JSON including augmentation, execution target and model selection.
void convert(JsonWrite<TrainViewState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  const ModelArtifactSelectionState artifact_state = model_artifacts(s);
  j = snapshot_fields(s, train_training_fields);
  const JsonFieldWriter write{j};
  train_flat_fields(s, artifact_state, write);
  write.nested("gpu_augmentation", s.request.gpu_augmentation, gpu_augmentation_fields);
  write("visualize_augmentation_in_explore", s.visualize_augmentation_in_explore);
  train_execution_target_fields(s, write);
  add_workflow_selection_json(j, s);
}

/// Restore standalone training settings after translating the saved precision flag.
void convert(JsonRead<TrainViewState> value) {
  auto j = value.json;
  migrate_gui_precision_record(j, "amp");
  auto& s = value.state;
  ModelArtifactSelectionState artifact_state = model_artifacts(s);
  const JsonFieldReader read{j};
  train_training_fields(s, read);
  train_flat_fields(s, artifact_state, read);
  train_execution_target_fields(s, read);
  read.nested("gpu_augmentation", s.request.gpu_augmentation, gpu_augmentation_fields);
  read("visualize_augmentation_in_explore", s.visualize_augmentation_in_explore);
  apply_model_artifacts(s, artifact_state);
  apply_workflow_selection_json(j, s);
}

/// Write annotation settings together with their model selection.
void convert(JsonWrite<AnnotateViewState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  j = snapshot_fields(s, annotate_flat_fields);
  add_workflow_selection_json(j, s);
}

/// Restore annotation source and controls before applying model choices.
void convert(JsonRead<AnnotateViewState> value) {
  const auto& j = value.json;
  auto& s = value.state;
  annotate_flat_fields(s, JsonFieldReader{j});
  apply_workflow_selection_json(j, s);
}

/// Encode standalone export settings, model selection and output.
void convert(JsonWrite<ExportViewState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  j = snapshot_fields(s, export_flat_fields);
  add_workflow_selection_json(j, s);
}

/// Restore export settings after supplying any missing deployment conversion.
void convert(JsonRead<ExportViewState> value) {
  auto j = value.json;
  migrate_export_deployment(j, j);
  auto& s = value.state;
  export_flat_fields(s, JsonFieldReader{j});
  apply_workflow_selection_json(j, s);
}

/// Write the validation request, display options and model selection together.
void convert(JsonWrite<ValidateViewState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  j = snapshot_fields(s.request, validate_flat_fields);
  JsonFieldWriter{j}.nested("display", s.display, validation_display_fields);
  add_workflow_selection_json(j, s);
}

/// Normalize precision and restore validation execution, display and selection settings.
void convert(JsonRead<ValidateViewState> value) {
  auto j = value.json;
  migrate_gui_precision_record(j, "allow_fp16");
  auto& s = value.state;
  validate_flat_fields(s.request, JsonFieldReader{j});
  JsonFieldReader{j}.nested("display", s.display, validation_display_fields);
  apply_workflow_selection_json(j, s);
}

/// Write prediction inputs and display preferences alongside the execution request.
void convert(JsonWrite<PredictViewState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  j = snapshot_fields(s.request, predict_flat_fields);
  j["source"] = s.source;
  predict_preferences(s, JsonFieldWriter{j});
  add_workflow_selection_json(j, s);
}

/// Restore prediction settings and enforce the GUI's fixed batch size.
void convert(JsonRead<PredictViewState> value) {
  auto j = value.json;
  migrate_gui_precision_record(j, "allow_fp16");
  auto& s = value.state;
  predict_flat_fields(s.request, JsonFieldReader{j});
  s.request.batch_size = kGuiPredictionBatchSize;
  get_optional(j, "source", s.source);
  predict_preferences(s, JsonFieldReader{j});
  apply_workflow_selection_json(j, s);
}

/// Encode application-wide UI preferences as a standalone JSON object.
void convert(JsonWrite<UiSettingsState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  j = snapshot_fields(s, ui_settings_fields);
}

/// Apply UI settings and normalize intrinsic constraints against defaults.
void convert(JsonRead<UiSettingsState> value) {
  const auto& j = value.json;
  auto& s = value.state;
  ui_settings_fields(s, JsonFieldReader{j});
  mmltk::frameworks::reflection::normalize_reflected_intrinsics(s, UiSettingsState{});
}

/// Write the Explore state with its nested output choice.
void convert(JsonWrite<ExploreViewState> value) {
  auto& j = value.json;
  const auto& s = value.state;
  j = snapshot_fields(s, explore_fields);
}

/// Restore Explore controls and normalize browsing bounds.
void convert(JsonRead<ExploreViewState> value) {
  const auto& j = value.json;
  auto& s = value.state;
  explore_fields(s, JsonFieldReader{j});
}
}  // namespace settings_json_detail

nlohmann::json default_gui_settings_document() {
  return normalize_gui_settings_document_impl(snapshot_gui_settings(default_gui_settings_state()));
}

nlohmann::json snapshot_gui_settings(const GuiSettingsState& state) {
  nlohmann::json j;
  j["schema_version"] = kGuiSettingsSchemaVersion;
  j["current_view"] = static_cast<int>(state.current_view);
  j["ui"] = state.ui;
  JsonFieldWriter{j}.nested("workflows", state.workflows, workflow_fields);
  return j;
}

namespace {
/// Populate a candidate from normalized JSON and enforce startup defaults for view, batch and model
/// selection.
void apply_normalized(const nlohmann::json& normalized, GuiSettingsState& candidate) {
  if (normalized.contains("current_view")) {
    const int value = mmltk::frameworks::serialization::decode_json_integer_exact<int>(
        normalized.at("current_view"));
    candidate.current_view =
        value >= static_cast<int>(mmltk::controller::contracts::FeatureId::Train) &&
                value <= static_cast<int>(mmltk::controller::contracts::FeatureId::Explore)
            ? static_cast<mmltk::controller::contracts::FeatureId>(value)
            : mmltk::controller::contracts::FeatureId::Train;
  }
  if (normalized.contains("ui"))
    normalized.at("ui").get_to(candidate.ui);
  JsonFieldReader{normalized}.nested("workflows", candidate.workflows, workflow_fields);
  candidate.workflows.predict.request.batch_size = kGuiPredictionBatchSize;
  const auto normalize_start_selection = [](auto& workflow) {
    if (workflow.model_input == ModelArtifactInputKind::None &&
        workflow.model_source == ModelSelectionSource::Canonical)
      workflow.model_input = ModelArtifactInputKind::Weights;
  };
  normalize_start_selection(candidate.workflows.train);
  normalize_start_selection(candidate.workflows.validate);
  normalize_start_selection(candidate.workflows.predict);
  if (!gui_settings_valid(candidate))
    throw std::runtime_error("GUI settings violate typed field or cross-field constraints");
  candidate.workflows.train.request.output_dir.clear();
}
}  // namespace

void apply_gui_settings(const nlohmann::json& j, GuiSettingsState& state) {
  const auto normalized = normalize_gui_settings_document_impl(j);
  GuiSettingsState candidate = state;
  apply_normalized(normalized, candidate);
  state = std::move(candidate);
}

namespace settings_json_detail {
/// Serialize the complete GUI aggregate using the versioned document layout.
void convert(JsonWrite<GuiSettingsState> value) {
  auto& json = value.json;
  const auto& state = value.state;
  json = snapshot_gui_settings(state);
}

/// Apply a complete GUI document through the copy-before-install conversion boundary.
void convert(JsonRead<GuiSettingsState> value) {
  const auto& json = value.json;
  auto& state = value.state;
  apply_gui_settings(json, state);
}
}  // namespace settings_json_detail

namespace {
/// Log the affected path and conversion error when ignoring malformed settings.
void report_malformed_settings(const std::string& path, const std::exception& error) {
  mmltk::common::logging::warn([&](auto& logger) {
    logger.warn("[gui] ignoring malformed settings from {}: {}", path, error.what());
  });
}
}  // namespace

std::optional<nlohmann::json> read_gui_settings_document(const std::string& path) {
  std::ifstream file(path);
  if (!file.is_open())
    return std::nullopt;
  try {
    return std::make_optional(nlohmann::json::parse(file));
  } catch (const std::exception& error) {
    report_malformed_settings(path, error);
    return std::nullopt;
  }
}

std::optional<GuiSettingsConversion> convert_gui_settings_document(const std::string& path,
                                                                   const nlohmann::json& raw,
                                                                   GuiSettingsState& state) {
  try {
    GuiSettingsConversion result{.normalized = normalize_gui_settings_document_impl(raw)};
    GuiSettingsState candidate = state;
    apply_normalized(result.normalized, candidate);
    bool repaired = false;
    const auto repair_selection = [&repaired](ModelArtifactSelectionView auto& selection) {
      if (rfdetr::find_preset_catalog_entry(canonical_request_or_state(selection).preset_name) !=
          nullptr)
        return;
      const auto* fallback = rfdetr::find_preset_catalog_entry(kDefaultModelPresetName);
      if (fallback == nullptr)
        throw std::runtime_error("default RF-DETR preset is unavailable");
      ModelArtifactSelectionState artifacts = model_artifacts(selection);
      artifacts.preset_name = fallback->preset_name;
      artifacts.resolution = static_cast<int>(fallback->resolution);
      artifacts.source = ModelSelectionSource::Canonical;
      artifacts.input = ModelArtifactInputKind::None;
      clear_model_inputs(artifacts);
      apply_model_artifacts(selection, artifacts);
      repaired = true;
    };
    frameworks::reflection::visit_record_fields<WorkflowSettingsState>(
        [&]<class Field>(const auto&) {
          /// Reflected workflow type used to locate model selections requiring preset repair.
          using View = typename Field::member_type;
          if constexpr (ModelArtifactSelectionView<View>) {
            auto& selection = candidate.workflows.*Field::pointer;
            repair_selection(selection);
            if constexpr (std::same_as<View, LiveViewState>) {
              for (auto& slot : selection.other_models)
                repair_selection(slot);
            }
          }
        });
    auto& train = candidate.workflows.train;
    if (train.use_compiled_directory_defaults &&
        (train.request.train_compiled_path != train.linked_train_path() ||
         train.request.val_compiled_path != train.linked_validation_path())) {
      train.use_compiled_directory_defaults = false;
      repaired = true;
    }
    if ((repaired || !state.workflows.train.request.output_dir.empty()) &&
        !gui_settings_valid(candidate))
      throw std::runtime_error("GUI settings violate typed field or cross-field constraints");
    result.repair_required = repaired || result.normalized != raw;
    if (!result.repair_required) {
      // Compare before removing store metadata. Even a canonical versioned
      // document requires a rewrite, including its normal failure handling.
      result.canonical = snapshot_gui_settings(candidate);
      result.repair_required = *result.canonical != result.normalized;
    }
    state = std::move(candidate);
    return result;
  } catch (const std::exception& error) {
    report_malformed_settings(path, error);
    return std::nullopt;
  }
}

bool load_gui_settings_file(const std::string& path, GuiSettingsState& state,
                            nlohmann::json* const normalized_document,
                            bool* const repair_required) {
  const auto raw = read_gui_settings_document(path);
  if (!raw)
    return false;
  auto converted = convert_gui_settings_document(path, *raw, state);
  if (!converted)
    return false;
  if (normalized_document)
    *normalized_document = std::move(converted->normalized);
  if (repair_required)
    *repair_required = converted->repair_required;
  return true;
}
}  // namespace mmltk::controller::contracts
