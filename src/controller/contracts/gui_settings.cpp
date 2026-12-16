#include "src/controller/contracts/gui_settings.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <memory>
#include "src/backend/models/rfdetr/contract/model_config.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/gui_settings_mutation.h"
#include "src/controller/contracts/gui_settings_states.h"
#include "src/controller/contracts/view_state.h"
#include "src/controller/contracts/workflows.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
#include "src/frameworks/serialization/reflected_json.h"
#include "src/frameworks/serialization/serialization.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::controller::contracts {
namespace {
namespace rfdetr = ::mmltk::backend::models::rfdetr;
template <typename T>
void get_optional(const nlohmann::json& j, const char* key, T& out) {
 if (j.contains(key)) { mmltk::frameworks::serialization::decode_json_value_exact(j.at(key), out); }
}
void migrate_gui_precision_record(nlohmann::json& record, const char* old_field) {
 if (auto legacy = record.find(old_field); legacy != record.end()) {
  if (!record.contains("precision")) record["precision"] = static_cast<int>(legacy->get<bool>() ? rfdetr::ComputePrecision::Float16 : rfdetr::ComputePrecision::Float32);
  record.erase(old_field);
 }
}
template <typename T>
T get_value_or(const nlohmann::json& j, const char* key, T fallback) {
 const auto it = j.find(key);
 if (it != j.end()) { it->get_to(fallback); }
 return fallback;
}
[[nodiscard]] float quantize_hundredths(const float value) noexcept { return std::round(value * 100.0F) / 100.0F; }
[[nodiscard]] double json_hundredths(const float value) noexcept { return std::round(static_cast<double>(value) * 100.0) / 100.0; }
void get_optional_compile_mode(const nlohmann::json& j, const char* key, rfdetr::CompilationMode& out) {
 int compile_mode = static_cast<int>(out);
 get_optional(j, key, compile_mode);
 out = compile_mode >= static_cast<int>(rfdetr::CompilationMode::kNone) && compile_mode <= static_cast<int>(rfdetr::CompilationMode::kFullTrace) ? static_cast<rfdetr::CompilationMode>(compile_mode)
                                                                                                                                                 : rfdetr::CompilationMode::kSelective;
}
[[nodiscard]] ModelArtifactInputKind model_input_from_index(const int value, const ModelArtifactInputKind fallback) noexcept {
 switch (static_cast<ModelArtifactInputKind>(value)) {
  case ModelArtifactInputKind::Weights: return ModelArtifactInputKind::Weights;
  case ModelArtifactInputKind::Onnx: return ModelArtifactInputKind::Onnx;
  case ModelArtifactInputKind::TensorRt: return ModelArtifactInputKind::TensorRt;
  case ModelArtifactInputKind::None: return ModelArtifactInputKind::None;
 }
 return fallback;
}
[[nodiscard]] ModelSelectionSource model_selection_source_from_index(const int value, const ModelSelectionSource fallback = ModelSelectionSource::Canonical) noexcept {
 switch (static_cast<ModelSelectionSource>(value)) {
  case ModelSelectionSource::Canonical: return ModelSelectionSource::Canonical;
  case ModelSelectionSource::Custom: return ModelSelectionSource::Custom;
 }
 return fallback;
}
using mmltk::controller::contracts::ModelArtifactSelectionState;
constexpr const char* kDatasetPathsKey = "dataset_paths";
constexpr const char* kModelArtifactsKey = "model_artifacts";
constexpr const char* kExecutionKey = "execution";
constexpr const char* kTrainingKey = "training";
constexpr const char* kAugmentationKey = "augmentation";
constexpr const char* kValidationKey = "validation";
constexpr const char* kPredictKey = "predict";
constexpr const char* kAnnotateKey = "annotate";
constexpr const char* kExportKey = "export";
constexpr const char* kExploreKey = "explore";
struct ModelArtifactsShape {
 bool weights = true;
 bool onnx = true;
 bool tensorrt = true;
 bool preserve_comparison_paths = false;
};
void normalize_model_artifacts(ModelArtifactSelectionState& state, const ModelArtifactsShape& shape) {
 const rfdetr::PresetCatalogEntry* preset = rfdetr::find_preset_catalog_entry(state.preset_name);
 const bool unsupported_input = (state.input == ModelArtifactInputKind::Weights && !shape.weights) || (state.input == ModelArtifactInputKind::Onnx && !shape.onnx) ||
                                (state.input == ModelArtifactInputKind::TensorRt && !shape.tensorrt);
 if (preset == nullptr || unsupported_input) {
  state = ModelArtifactSelectionState{};
  return;
 }
 state.preset_name = preset->preset_name;
 if (state.resolution <= 0) { state.resolution = static_cast<int>(preset->resolution); }
 if (state.input == ModelArtifactInputKind::None) {
  state.weights_path.clear();
  state.onnx_path.clear();
  state.tensorrt_path.clear();
  return;
 }
 if (state.source == ModelSelectionSource::Canonical) {
  state.input = ModelArtifactInputKind::Weights;
  if (!shape.preserve_comparison_paths) {
   state.onnx_path.clear();
   state.tensorrt_path.clear();
  }
 }
}
ModelArtifactsShape train_model_artifacts_shape() {
 ModelArtifactsShape shape;
 shape.onnx = false;
 shape.tensorrt = false;
 return shape;
}
ModelArtifactsShape validate_model_artifacts_shape() {
 ModelArtifactsShape shape;
 shape.preserve_comparison_paths = true;
 return shape;
}
[[nodiscard]] const nlohmann::json* find_object(const nlohmann::json& parent, const char* key) {
 const auto it = parent.find(key);
 return it != parent.end() && it->is_object() ? &*it : nullptr;
}
// Marks a float field that is persisted rounded to hundredths in both directions.
template <typename T>
struct Hundredths {
 T& value;
};
template <typename T>
Hundredths(T&) -> Hundredths<T>;
// One field list per struct drives both serialization directions: the same visit_* lambda is invoked
// with a JsonFieldWriter to emit JSON and with a JsonFieldReader to apply it back onto the state.
template <class T>
constexpr auto record_limits = [] {
 using Limits = frameworks::serialization::wire::Limits;
 if constexpr (std::same_as<T, LiveViewState>)
  return kLiveSettingsPersistenceLimits;
 else if constexpr (std::same_as<T, rfdetr::DeploymentBuild> || std::same_as<T, rfdetr::TrainRecipeSettings> || std::same_as<T, rfdetr::TrainLaneConfiguration> ||
                    std::same_as<T, rfdetr::TrainDataPolicy> || std::same_as<T, std::vector<rfdetr::TrainingWorker>>)
  return Limits{.max_bytes = rfdetr::kMaximumTrainRequestJsonBytes, .max_items = 4096, .max_depth = 32};
 else
  return Limits{.max_bytes = 0};
}();
template <class T>
nlohmann::json persisted_record(const T& value) {
 const auto scratch = std::make_unique_for_overwrite<std::byte[]>(record_limits<T>.max_bytes);
 auto record = mmltk::frameworks::serialization::reflected_json(value, {scratch.get(), record_limits<T>.max_bytes}, record_limits<T>);
 if constexpr (std::same_as<T, LiveViewState>) {
  // Reload parses this compact JSON after merging legacy defaults. Escaped text
  // can be considerably larger than its already bounded named CBOR projection.
  if (record.dump().size() > record_limits<T>.max_bytes) throw std::runtime_error("Live settings exceed the JSON persistence budget");
 }
 return record;
}
void migrate_export_deployment(nlohmann::json& output, const nlohmann::json& execution) {
 const bool legacy_output = output.contains("export_onnx") && output.contains("build_tensorrt");
 if (output.contains("deployment") || (!legacy_output && !execution.contains("allow_fp16"))) return;
 const bool fp16 = output.value("build_tensorrt", true) && execution.value("allow_fp16", true);
 output["deployment"] = persisted_record(rfdetr::DeploymentBuild{.precision = fp16 ? rfdetr::DeploymentPrecision::Float16 : rfdetr::DeploymentPrecision::Float32});
}
struct JsonFieldWriter {
 nlohmann::json& json;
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
 void operator()(const char* key, const std::optional<rfdetr::DeploymentBuild>& value) const { json[key] = value ? persisted_record(*value) : nlohmann::json(nullptr); }
 void operator()(const char* key, const std::optional<rfdetr::InferenceArtifactKind>& backend) const { json[key] = rfdetr::inference_backend_spelling(backend); }
 void operator()(const char* key, const rfdetr::CompilationMode& value) const { json[key] = static_cast<int>(value); }
 void operator()(const char* key, const rfdetr::TrainLrSchedulerKind& value) const { json[key] = rfdetr::cli_enum_spelling(value); }
 void operator()(const char* key, const rfdetr::TrainAssignmentKind& value) const { json[key] = rfdetr::cli_enum_spelling(value); }
 template <typename T>
 void operator()(const char* key, const Hundredths<T>& field) const {
  json[key] = json_hundredths(field.value);
 }
 template <typename T, typename FieldVisitor>
 void nested(const char* key, const T& value, const FieldVisitor& fields) const {
  nlohmann::json child = nlohmann::json::object();
  fields(value, JsonFieldWriter{child});
  json[key] = std::move(child);
 }
};
template <class T>
void apply_known_json_fields(nlohmann::json& destination, const nlohmann::json& patch) {
 if (!patch.is_object()) throw std::runtime_error("settings record must be an object");
 namespace reflection = frameworks::reflection;
 // Absent optional members are omitted from named persistence. Their presence
 // in the schema, rather than the current value, admits a saved replacement.
 reflection::visit_materialized_bases<T>([&]<class Base>() { apply_known_json_fields<Base>(destination, patch); });
 reflection::visit_materialized_members<T>([&]<class Declaration>(const auto& field) {
  const auto found = patch.find(field.member_name);
  if (found == patch.end()) return;
  auto& value = destination[std::string(field.member_name)];
  using Member = reflection::OptionalValueT<typename Declaration::member_type>;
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
struct JsonFieldReader {
 const nlohmann::json& json;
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
     frameworks::serialization::complete_reflected_json(candidate, value, scratch, record_limits<T>);
    }
    value = mmltk::frameworks::serialization::decode_reflected_json<T>(candidate.dump(), record_limits<T>);
   }
  } else if constexpr (std::is_same_v<T, mmltk::backend::data::BenchmarkDatasetVariant> || std::is_same_v<T, mmltk::backend::data::CoconutValidation>) {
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
 template <class T>
  requires(std::same_as<T, rfdetr::TrainingTransport> || std::same_as<T, rfdetr::TrainingNormalization>)
 void operator()(const char* key, T& value) const {
  if (const auto found = json.find(key); found != json.end()) {
   using Index = std::underlying_type_t<T>;
   const auto selection = static_cast<T>(frameworks::serialization::decode_json_integer_exact<Index>(*found));
   if (!frameworks::reflection::enum_contains(selection)) throw std::invalid_argument("invalid training execution setting");
   value = selection;
  }
 }
 void operator()(const char* key, mmltk::backend::data::SourceTransfer& value) const {
  using Transfer = mmltk::backend::data::SourceTransfer;
  if (const auto found = json.find(key); found != json.end()) {
   const auto selection = static_cast<Transfer>(mmltk::frameworks::serialization::decode_json_integer_exact<std::uint8_t>(*found));
   if (!mmltk::frameworks::reflection::enum_contains(selection) || (std::string_view(key) == "legacy_preference" && selection != Transfer::H2d && selection != Transfer::GdrCopy))
    throw std::invalid_argument("invalid source transfer selection");
   value = selection;
  } else if (std::string_view(key) == "legacy_preference") {
   if (auto old = json.find("h2d_dataloader"); old != json.end()) {
    if (!old->is_boolean()) throw std::invalid_argument("invalid legacy source preference");
    value = mmltk::backend::data::legacy_transfer(old->get<bool>());
   }
  }
 }
 void operator()(const char* key, std::optional<rfdetr::DeploymentBuild>& value) const {
  const auto found = json.find(key);
  if (found == json.end()) return;
  if (found->is_null())
   value.reset();
  else {
   auto deployment = *found;
   rfdetr::migrate_deployment_record(deployment);
   value = frameworks::serialization::decode_reflected_json<rfdetr::DeploymentBuild>(deployment.dump(), record_limits<rfdetr::DeploymentBuild>);
  }
 }
 void operator()(const char* key, std::optional<rfdetr::InferenceArtifactKind>& backend) const {
  if (auto found = json.find(key); found != json.end()) backend = rfdetr::parse_inference_backend(found->get<std::string>());
 }
 void operator()(const char* key, rfdetr::CompilationMode& value) const { get_optional_compile_mode(json, key, value); }
 void operator()(const char* key, rfdetr::TrainLrSchedulerKind& value) const {
  const auto found = json.find(key);
  if (found == json.end()) return;
  if (found->is_number_integer()) {
   const int index = found->get<int>();
   const auto candidate = static_cast<rfdetr::TrainLrSchedulerKind>(index);
   if (mmltk::frameworks::reflection::enum_contains(candidate)) value = candidate;
   return;
  }
  if (!found->is_string()) return;
  if (const auto parsed = rfdetr::train_lr_scheduler_from_spelling(found->get<std::string>())) value = *parsed;
 }
 // CLEANUP-IGNORE: Assignment rejects invalid strings; scheduler loading tolerates legacy integers and ignores unsupported values.
 void operator()(const char* key, rfdetr::TrainAssignmentKind& value) const {
  const auto found = json.find(key);
  if (found == json.end()) return;
  if (!found->is_string()) throw std::runtime_error("training assignment must be a canonical string");
  const auto parsed = rfdetr::train_assignment_from_spelling(found->get<std::string>());
  if (!parsed) throw std::runtime_error("training assignment is invalid");
  value = *parsed;
 }
 void operator()(const char* key, ModelArtifactInputKind& value) const {
  int index = static_cast<int>(value);
  get_optional(json, key, index);
  value = model_input_from_index(index, value);
 }
 // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
 void operator()(const char* key, ModelSelectionSource& value) const {
  int index = static_cast<int>(value);
  get_optional(json, key, index);
  value = model_selection_source_from_index(index, value);
 }
 // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
 void operator()(const char* key, ExploreDatasetSource& value) const {
  int index = static_cast<int>(value);
  get_optional(json, key, index);
  value = index >= static_cast<int>(ExploreDatasetSource::Train) && index <= static_cast<int>(ExploreDatasetSource::Custom) ? static_cast<ExploreDatasetSource>(index) : ExploreDatasetSource::Train;
 }
 // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
 void operator()(const char* key, ExploreOrder& value) const {
  int index = static_cast<int>(value);
  get_optional(json, key, index);
  value = index == static_cast<int>(ExploreOrder::Shuffled) ? ExploreOrder::Shuffled : ExploreOrder::Sequential;
 }
 // CLEANUP-IGNORE: This enum retains its own persisted integer admission and fallback policy; adjacent enum policies differ.
 void operator()(const char* key, ExploreDetailScaleMode& value) const {
  int index = static_cast<int>(value);
  get_optional(json, key, index);
  switch (index) {
   case static_cast<int>(ExploreDetailScaleMode::Fast): value = ExploreDetailScaleMode::Fast; break;
   case static_cast<int>(ExploreDetailScaleMode::Neural): value = ExploreDetailScaleMode::Neural; break;
   case static_cast<int>(ExploreDetailScaleMode::Basic):
   default: value = ExploreDetailScaleMode::Basic; break;
  }
 }
 template <typename T>
 void operator()(const char* key, const Hundredths<T>& field) const {
  get_optional(json, key, field.value);
  field.value = quantize_hundredths(field.value);
 }
 template <typename T, typename FieldVisitor>
 void nested(const char* key, T& value, const FieldVisitor& fields) const {
  const auto found = json.find(key);
  if constexpr (std::is_same_v<T, rfdetr::TrainingSupervisionConfig>) {
   T candidate{};
   if (found == json.end()) {
    value = candidate;
    return;
   }
   if (!found->is_object()) throw std::runtime_error("training_supervision must be an object");
   fields(candidate, JsonFieldReader{*found});
   if (!rfdetr::training_supervision_config_valid(candidate)) throw std::runtime_error("training_supervision violates canonical constraints");
   value = candidate;
  } else if constexpr (std::is_same_v<T, mmltk::backend::data::BenchmarkDatasetSelection>) {
   if (found == json.end()) return;
   if (!found->is_object()) throw std::runtime_error("benchmark_selection must be an object");
   T candidate = value;
   candidate.recover_dropped_masks = T{}.recover_dropped_masks;
   fields(candidate, JsonFieldReader{*found});
   if (!mmltk::backend::data::valid_benchmark_selection(candidate)) throw std::runtime_error("benchmark selection is invalid");
   value = candidate;
  } else if constexpr (std::is_same_v<T, rfdetr::MatchFreeSupervisionConfig> || std::is_same_v<T, rfdetr::DenoisingSupervisionConfig>) {
   if (found == json.end()) return;
   if (!found->is_object()) throw std::runtime_error(std::string(key) + " must be an object");
   fields(value, JsonFieldReader{*found});
  } else if (const nlohmann::json* child = find_object(json, key)) {
   fields(value, JsonFieldReader{*child});
  }
 }
};
template <typename State, typename FieldVisitor>
[[nodiscard]] nlohmann::json snapshot_fields(const State& state, const FieldVisitor& fields) {
 nlohmann::json json = nlohmann::json::object();
 fields(state, JsonFieldWriter{json});
 return json;
}
template <class Record, class State, class Visitor>
void visit_record_fields(State& state, const Visitor& visit) {
 mmltk::frameworks::reflection::visit_materialized_bases<Record>([&]<class Base>() { visit_record_fields<Base>(state, visit); });
 mmltk::frameworks::reflection::visit_materialized_members<Record>([&]<class Declaration>(const auto& field) { visit(field.member_name.data(), state.*Declaration::pointer); });
}
template <auto SourceMember, class Record, class State, class Visitor>
void visit_matching_field(State& state, const Visitor& visit) {
 namespace reflection = mmltk::frameworks::reflection;
 constexpr auto name = reflection::materialized_member_name<SourceMember>();
 reflection::visit_materialized_bases<Record>([&]<class Base>() { visit_matching_field<SourceMember, Base>(state, visit); });
 reflection::visit_materialized_members<Record>([&]<class Field>(const auto&) {
  if constexpr (reflection::materialized_member_name<Field::pointer>() == name) visit(name.data(), state.*Field::pointer);
 });
}
template <class Record, class State, class Visitor>
void visit_matching_fields(State& state, const Visitor& visit) {
 mmltk::frameworks::reflection::visit_materialized_members<Record>([&]<class Field>(const auto&) { visit_matching_field<Field::pointer, std::remove_cvref_t<State>>(state, visit); });
}
constexpr auto model_path_fields = [](auto& state, const auto& visit) {
 mmltk::frameworks::reflection::visit_materialized_members<rfdetr::ModelArtifactRequest>([&]<class Field>(const auto&) {
  if constexpr (std::is_same_v<typename Field::member_type, std::filesystem::path>) visit_matching_field<Field::pointer, std::remove_cvref_t<decltype(state)>>(state, visit);
 });
};
constexpr auto compile_output_fields = [](auto& value, const auto& fields) { visit_record_fields<mmltk::backend::data::CompileOutputOptions>(value, fields); };
constexpr auto benchmark_selection_fields = [](auto& selection, const auto& fields) { visit_record_fields<mmltk::backend::data::BenchmarkDatasetSelection>(selection, fields); };
constexpr auto output_selection_fields = [](auto& state, const auto& visit) { visit_record_fields<WorkflowOutputSelection>(state, visit); };
constexpr auto prediction_output_fields = [](auto& state, const auto& visit) { visit_record_fields<PredictionOutputSettings>(state, visit); };
constexpr auto validation_display_fields = [](auto& state, const auto& visit) { visit_record_fields<ValidationDisplaySettings>(state, visit); };
constexpr auto source_fields = [](auto& state, const auto& visit) { visit_record_fields<SourceSelectionState>(state, visit); };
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
 visit("compile_benchmark_dataset_override", state.compile_benchmark_dataset_override);
 visit.nested("benchmark_selection", state.benchmark_selection, benchmark_selection_fields);
 visit.nested("compile_output", state.compile_output, compile_output_fields);
};
constexpr auto validate_dataset_fields = [](auto& request, const auto& visit) {
 visit("compiled_path", request.compiled_path);
 visit("source_dir", request.source_dir);
};
constexpr auto train_execution_target_fields = [](auto& state, const auto& visit) { visit_record_fields<TrainExecutionPaneState>(state, visit); };
constexpr auto train_training_fields = [](auto& state, const auto& visit) {
 auto& request = state.request;
 visit_record_fields<rfdetr::OptionalDeploymentRequest>(request, visit);
 visit("recipe", request.recipe);
 visit("lane_configuration", request.lane_configuration);
 visit("data_policy", request.data_policy);
 visit("validation_lanes", request.validation_lanes);
 visit("unfreeze_encoder_last_epochs", request.unfreeze_encoder_last_epochs);
 visit("disable_augmentation_last_epochs", request.disable_augmentation_last_epochs);
 visit("resume_path", request.resume_path);
 visit("from_scratch", request.from_scratch);
 visit("batch_size", request.batch_size);
 visit("val_batch_size", request.val_batch_size);
 visit("epochs", request.epochs);
 visit("grad_accum_steps", request.grad_accum_steps);
 visit("num_queries", request.num_queries);
 visit("eval_max_dets", request.eval_max_dets);
 visit("ema_tau", request.ema_tau);
 visit("print_freq", request.print_freq);
 visit("prefetch_factor", request.prefetch_factor);
 visit("seed", request.seed);
 visit("clip_max_norm", request.clip_max_norm);
 visit("ema_decay", request.ema_decay);
 visit("use_ema", request.use_ema);
 visit("validation_profile", request.validation_profile);
 visit("precision", request.precision);
 visit("freeze_encoder", request.freeze_encoder);
 visit("fused_optimizer", request.fused_optimizer);
 visit("distributed_store_path", request.distributed_store_path);
 visit("distributed_rank", request.distributed_rank);
 visit("distributed_world_size", request.distributed_world_size);
 visit("distributed_worker", request.distributed_worker);
 visit("local_device_ids", request.device_ids);
 visit("worker_devices", request.worker_devices);
 visit("worker_plan", request.worker_plan);
 visit("transport", request.transport);
 visit_record_fields<rfdetr::TrainingBatchPolicy>(request, visit);
 visit.nested("training_supervision", request.training_supervision, [](auto& supervision, const auto& nested) {
  nested("assignment", supervision.assignment);
  nested.nested("match_free", supervision.match_free, [](auto& match_free, const auto& field) {
   field("rho", match_free.rho);
   field("correspondence_weight", match_free.correspondence_weight);
   field("query_weight", match_free.query_weight);
  });
  nested.nested("denoising", supervision.denoising, [](auto& denoising, const auto& field) {
   field("enabled", denoising.enabled);
   field("groups", denoising.groups);
   field("label_noise_ratio", denoising.label_noise_ratio);
   field("center_noise_scale", denoising.center_noise_scale);
   field("size_noise_scale", denoising.size_noise_scale);
  });
 });
};
constexpr auto augmentation_group_fields = [](auto& group, const auto& visit) {
 visit("probability", Hundredths{group.probability});
 visit("min_strength", group.min_strength);
 visit("max_strength", group.max_strength);
};
constexpr auto gpu_augmentation_fields = [](auto& config, const auto& visit) {
 visit("enabled", config.enabled);
 visit("perceptual_downscale", config.perceptual_downscale);
 visit.nested("geometry", config.geometry, augmentation_group_fields);
 visit.nested("resize", config.resize, augmentation_group_fields);
 visit.nested("color", config.color, augmentation_group_fields);
 visit.nested("noise", config.noise, augmentation_group_fields);
 visit.nested("blur", config.blur, augmentation_group_fields);
 visit.nested("occlusion", config.occlusion, augmentation_group_fields);
 visit("copy_paste_probability", Hundredths{config.copy_paste_probability});
};
constexpr auto model_artifact_fields = [](auto& state, const ModelArtifactsShape& shape, const auto& visit) {
 visit("preset_name", state.preset_name);
 visit("resolution", state.resolution);
 visit("source", state.source);
 visit("input", state.input);
 visit("class_layout_path", state.class_layout_path);
 if (shape.weights) { visit("weights_path", state.weights_path); }
 if (shape.onnx) { visit("onnx_path", state.onnx_path); }
 if (shape.tensorrt) { visit("tensorrt_path", state.tensorrt_path); }
};
constexpr auto train_execution_fields = [](auto& request, const auto& visit) {
 visit("numa_nodes", request.numa_nodes);
 visit_record_fields<mmltk::backend::data::DataLoadingOptions>(request, visit);
 visit("cpu_affinity", request.cpu_affinity);
 visit("workers", request.workers);
 visit("lanes", request.lanes);
 visit("progress_bar", request.progress_bar);
 visit("compile_mode", request.compilation_mode);
};
constexpr auto inference_execution_fields = [](auto& request, const auto& visit) {
 visit_record_fields<rfdetr::InferenceExecutionConfig>(request, [&](const char* name, auto& field) { visit(std::string_view{name} == "compilation_mode" ? "compile_mode" : name, field); });
};
constexpr auto validate_execution_fields = [](auto& request, const auto& visit) {
 inference_execution_fields(request, visit);
 visit("lanes", request.lanes);
};
constexpr auto predict_execution_fields = [](auto& request, const auto& visit) {
 inference_execution_fields(request, visit);
 visit("lanes", request.lanes);
 visit("progress_bar", request.progress_bar);
};
constexpr auto export_execution_fields = [](auto& state, const auto& visit) {
 visit_matching_fields<rfdetr::DeviceExecutionConfig>(state, visit);
 visit_matching_fields<rfdetr::BuildEngineRequest>(state, visit);
};
constexpr auto annotate_execution_fields = [](auto& state, const auto& visit) {
 export_execution_fields(state, visit);
 visit("compile_mode", state.compile_mode);
};
nlohmann::json snapshot_train_workflow_state(const TrainViewState& state) { return snapshot_fields(state, train_training_fields); }
nlohmann::json snapshot_gpu_augmentation(const rfdetr::GpuAugmentationConfig& config) { return snapshot_fields(config, gpu_augmentation_fields); }
void apply_gpu_augmentation_json(const nlohmann::json& json, rfdetr::GpuAugmentationConfig& config) { gpu_augmentation_fields(config, JsonFieldReader{json}); }
nlohmann::json snapshot_model_artifacts(const ModelArtifactSelectionState& state, const ModelArtifactsShape& shape) {
 nlohmann::json json = nlohmann::json::object();
 model_artifact_fields(state, shape, JsonFieldWriter{json});
 return json;
}
template <class Selection, class Visitor>
void workflow_selection_fields(Selection& selection, const Visitor& visit) {
 visit("preset_name", selection.preset_name);
 visit("model_resolution", selection.resolution);
 visit("model_source", selection.source);
 visit("model_input", selection.input);
}
template <ModelArtifactSelectionView State>
void add_workflow_selection_json(nlohmann::json& json, const State& state) {
 ModelArtifactSelectionState selection = model_artifacts(state);
 JsonFieldWriter write{json};
 workflow_selection_fields(selection, write);
 if constexpr (requires { state.output; }) write.nested("output", state.output, output_selection_fields);
}
template <ModelArtifactSelectionView State>
void apply_workflow_selection_json(const nlohmann::json& json, State& state) {
 ModelArtifactSelectionState selection = model_artifacts(state);
 JsonFieldReader read{json};
 workflow_selection_fields(selection, read);
 apply_model_artifacts(state, selection);
 if constexpr (requires { state.output; }) read.nested("output", state.output, output_selection_fields);
}
void apply_model_artifacts_json(const nlohmann::json& json, ModelArtifactSelectionState& state, const ModelArtifactsShape& shape) {
 model_artifact_fields(state, shape, JsonFieldReader{json});
 normalize_model_artifacts(state, shape);
}
// Fields persisted only in the flat legacy layout of to_json/from_json(TrainViewState).
constexpr auto train_flat_fields = [](auto& state, auto& artifact_state, const auto& visit) {
 visit("train_compiled_path", state.request.train_compiled_path);
 visit("val_compiled_path", state.request.val_compiled_path);
 visit("test_compiled_path", state.request.test_compiled_path);
 visit("compile_benchmark_dataset_override", state.compile_benchmark_dataset_override);
 visit.nested("benchmark_selection", state.benchmark_selection, benchmark_selection_fields);
 visit.nested("compile_output", state.compile_output, compile_output_fields);
 visit("weights_path", artifact_state.weights_path);
 visit("class_layout_path", artifact_state.class_layout_path);
 visit_record_fields<mmltk::backend::data::DataLoadingOptions>(state.request, visit);
 visit("cpu_affinity", state.request.cpu_affinity);
 visit("workers", state.request.workers);
 visit("lanes", state.request.lanes);
 visit("progress_bar", state.request.progress_bar);
 visit("compile_mode", state.request.compilation_mode);
};
// The "validation" workflow section; also reused inside the flat ValidateViewState layout.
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
constexpr auto validate_flat_fields = [](auto& state, const auto& visit) {
 validate_execution_fields(state, visit);
 visit("compiled_path", state.compiled_path);
 visit("source_dir", state.source_dir);
 model_path_fields(state, visit);
 validation_fields(state, visit);
};
constexpr auto predict_fields = [](auto& state, const auto& visit) {
 visit_record_fields<rfdetr::OptionalDeploymentRequest>(state, visit);
 visit("resize_method", state.resize_method);
 visit("backend", state.backend);
 visit("batch_size", state.batch_size);
 visit("max_dets_per_image", state.max_dets_per_image);
 visit("threshold", state.threshold);
};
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
constexpr auto annotate_fields = [](auto& state, const auto& visit) {
 visit("output_dir", state.output_dir);
 visit("split", state.split);
 visit("backend", state.backend);
 visit("max_dets_per_image", state.max_dets_per_image);
 visit("threshold", state.threshold);
 visit("full_frame", state.full_frame);
};
constexpr auto annotate_flat_fields = [](auto& state, const auto& visit) {
 visit("source", state.source);
 model_path_fields(state, visit);
 annotate_execution_fields(state, visit);
 annotate_fields(state, visit);
};
constexpr auto export_fields = [](auto& state, const auto& visit) {
 visit("deployment", state.deployment);
 visit("opset_version", state.opset_version);
 visit("export_onnx", state.export_onnx);
 visit("build_tensorrt", state.build_tensorrt);
 visit("simplify", state.simplify);
};
constexpr auto export_flat_fields = [](auto& state, const auto& visit) {
 visit("onnx_path", state.onnx_path);
 visit("weights_path", state.weights_path);
 if constexpr (requires { state.class_layout_path; }) visit("class_layout_path", state.class_layout_path);
 visit("device_id", state.device_id);
 export_fields(state, visit);
};
constexpr auto ui_settings_fields = [](auto& state, const auto& visit) { visit_record_fields<UiSettingsState>(state, visit); };
constexpr auto explore_fields = [](auto& state, const auto& visit) {
 visit_record_fields<ExploreViewState>(state, [&](const char* name, auto& field) {
  if constexpr (std::same_as<std::remove_cvref_t<decltype(field)>, WorkflowOutputSelection>)
   visit.nested(name, field, output_selection_fields);
  else
   visit(name, field);
 });
};
template <typename State, typename Execution, typename ExecutionFields>
[[nodiscard]] nlohmann::json snapshot_workflow_artifacts_and_execution(
 const State& s, const ModelArtifactsShape& artifacts_shape, const Execution& execution, const ExecutionFields& execution_fields) {
 return nlohmann::json{
  {kModelArtifactsKey, snapshot_model_artifacts(model_artifacts(s), artifacts_shape)},
  {kExecutionKey, snapshot_fields(execution, execution_fields)},
 };
}
template <typename State, typename Execution, typename ExecutionFields>
void apply_workflow_artifacts_and_execution(const nlohmann::json& workflow, State& s, const ModelArtifactsShape& artifacts_shape, Execution& execution, const ExecutionFields& execution_fields) {
 ModelArtifactSelectionState artifact_state = model_artifacts(s);
 if (const nlohmann::json* artifacts = find_object(workflow, kModelArtifactsKey)) { apply_model_artifacts_json(*artifacts, artifact_state, artifacts_shape); }
 if (const nlohmann::json* execution_json = find_object(workflow, kExecutionKey)) { execution_fields(execution, JsonFieldReader{*execution_json}); }
 apply_model_artifacts(s, artifact_state);
}
// Reads one flat field section out of a workflow object when the section is present.
template <typename State, typename FieldList>
void apply_workflow_section(const nlohmann::json& workflow, State& s, const char* section_key, const FieldList& fields) {
 if (const nlohmann::json* section = find_object(workflow, section_key)) { fields(s, JsonFieldReader{*section}); }
}
// Workflows that persist only the shared artifacts/execution blocks plus one flat field section.
template <typename State, typename Execution, typename ExecutionFields, typename FieldList>
void apply_section_workflow(const nlohmann::json& workflow, State& s, const ModelArtifactsShape& artifacts_shape, Execution& execution, const ExecutionFields& execution_fields,
 const char* section_key, const FieldList& fields) {
 apply_workflow_artifacts_and_execution(workflow, s, artifacts_shape, execution, execution_fields);
 apply_workflow_section(workflow, s, section_key, fields);
}
// Predict and annotate persist the same layout: a source block, the shared artifacts/execution
// blocks, and one flat field section. Only the shapes, the section key and the field list differ.
template <typename State, typename Execution, typename ExecutionFields, typename FieldList>
void apply_source_workflow(const nlohmann::json& workflow, State& s, const ModelArtifactsShape& artifacts_shape, Execution& execution, const ExecutionFields& execution_fields, const char* section_key,
 const FieldList& fields) {
 if (const nlohmann::json* source = find_object(workflow, "source")) { source_fields(s.source, JsonFieldReader{*source}); }
 apply_section_workflow(workflow, s, artifacts_shape, execution, execution_fields, section_key, fields);
}
// Every workflow branch below is the same lookup: skip the workflow when the caller passed no state,
// then skip it again when the document has no object for it. Only the body differs, so the two
// guards are written once here.
template <typename State, typename ApplyFn>
void apply_workflow(const nlohmann::json& workflows_json, State* state, const char* workflow_key, ApplyFn&& apply) {
 if (state == nullptr) { return; }
 if (const nlohmann::json* workflow = find_object(workflows_json, workflow_key)) { apply(*workflow, *state); }
}
// Train and validate persist only projections of their canonical request fields.
template <typename State, typename Dataset, typename DatasetFields, typename Execution, typename ExecutionFields>
void apply_dataset_workflow(const nlohmann::json& workflow, State& s, const ModelArtifactsShape& artifacts_shape, Dataset& dataset, const DatasetFields& dataset_fields, Execution& execution,
 const ExecutionFields& execution_fields) {
 if (const nlohmann::json* datasets = find_object(workflow, kDatasetPathsKey)) { dataset_fields(dataset, JsonFieldReader{*datasets}); }
 apply_workflow_artifacts_and_execution(workflow, s, artifacts_shape, execution, execution_fields);
}
nlohmann::json normalize_gui_settings_document_impl(const nlohmann::json& j) {
 if (!j.is_object()) { throw std::runtime_error("GUI settings must be a JSON object"); }
 const auto schema_it = j.find("schema_version");
 if (schema_it == j.end()) { throw std::runtime_error("GUI settings schema_version is missing"); }
 if (!schema_it->is_number_integer() && !schema_it->is_number_unsigned()) { throw std::runtime_error("GUI settings schema_version must be an integer"); }
 if (mmltk::frameworks::serialization::decode_json_integer_exact<std::uint32_t>(*schema_it) != kGuiSettingsSchemaVersion) { throw std::runtime_error("unsupported GUI settings schema_version"); }
 auto normalized = j;
 if (auto workflows = normalized.find("workflows"); workflows != normalized.end() && workflows->is_object()) {
  if (auto stored = workflows->find("export"); stored != workflows->end() && stored->is_object()) {
   auto& output = (*stored)["export"];
   if (output.is_null()) output = nlohmann::json::object();
   if (output.is_object()) migrate_export_deployment(output, stored->value("execution", nlohmann::json::object()));
  }
  for (const auto* workflow : {"train", "validate", "predict"}) {
   auto selected = workflows->find(workflow);
   if (selected == workflows->end() || !selected->is_object()) continue;
   const bool training = std::string_view(workflow) == "train";
   auto section = selected->find(training ? kTrainingKey : kExecutionKey);
   if (section == selected->end() || !section->is_object()) continue;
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
 } catch (...) { return false; }
}
namespace settings_json_detail {
void convert(JsonWrite<SourceSelectionState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 j = snapshot_fields(s, source_fields);
}
void convert(JsonRead<SourceSelectionState> value) {
 const auto& j = value.json;
 auto& s = value.state;
 source_fields(s, JsonFieldReader{j});
}
void convert(JsonWrite<TrainViewState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 const ModelArtifactSelectionState artifact_state = model_artifacts(s);
 j = snapshot_train_workflow_state(s);
 const JsonFieldWriter write{j};
 train_flat_fields(s, artifact_state, write);
 write.nested("gpu_augmentation", s.request.gpu_augmentation, gpu_augmentation_fields);
 write("visualize_augmentation_in_explore", s.visualize_augmentation_in_explore);
 train_execution_target_fields(s, write);
 add_workflow_selection_json(j, s);
}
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
void convert(JsonWrite<AnnotateViewState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 j = snapshot_fields(s, annotate_flat_fields);
 add_workflow_selection_json(j, s);
}
void convert(JsonRead<AnnotateViewState> value) {
 const auto& j = value.json;
 auto& s = value.state;
 annotate_flat_fields(s, JsonFieldReader{j});
 apply_workflow_selection_json(j, s);
}
void convert(JsonWrite<ExportViewState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 j = snapshot_fields(s, export_flat_fields);
 add_workflow_selection_json(j, s);
}
void convert(JsonRead<ExportViewState> value) {
 auto j = value.json;
 migrate_export_deployment(j, j);
 auto& s = value.state;
 export_flat_fields(s, JsonFieldReader{j});
 apply_workflow_selection_json(j, s);
}
void convert(JsonWrite<ValidateViewState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 j = snapshot_fields(s.request, validate_flat_fields);
 JsonFieldWriter{j}.nested("display", s.display, validation_display_fields);
 add_workflow_selection_json(j, s);
}
void convert(JsonRead<ValidateViewState> value) {
 auto j = value.json;
 migrate_gui_precision_record(j, "allow_fp16");
 auto& s = value.state;
 validate_flat_fields(s.request, JsonFieldReader{j});
 JsonFieldReader{j}.nested("display", s.display, validation_display_fields);
 apply_workflow_selection_json(j, s);
}
void convert(JsonWrite<PredictViewState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 j = snapshot_fields(s.request, predict_flat_fields);
 j["source"] = s.source;
 j["show_keypoints"] = s.show_keypoints;
 j["show_uncertainty"] = s.show_uncertainty;
 j["write_report_json"] = s.write_report_json;
 add_workflow_selection_json(j, s);
}
void convert(JsonRead<PredictViewState> value) {
 auto j = value.json;
 migrate_gui_precision_record(j, "allow_fp16");
 auto& s = value.state;
 predict_flat_fields(s.request, JsonFieldReader{j});
 s.request.batch_size = 1U;
 get_optional(j, "source", s.source);
 get_optional(j, "show_keypoints", s.show_keypoints);
 get_optional(j, "show_uncertainty", s.show_uncertainty);
 get_optional(j, "write_report_json", s.write_report_json);
 apply_workflow_selection_json(j, s);
}
void convert(JsonWrite<UiSettingsState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 j = snapshot_fields(s, ui_settings_fields);
}
void convert(JsonRead<UiSettingsState> value) {
 const auto& j = value.json;
 auto& s = value.state;
 ui_settings_fields(s, JsonFieldReader{j});
 mmltk::frameworks::reflection::normalize_reflected_intrinsics(s, UiSettingsState{});
}
void convert(JsonWrite<ExploreViewState> value) {
 auto& j = value.json;
 const auto& s = value.state;
 j = snapshot_fields(s, explore_fields);
}
void convert(JsonRead<ExploreViewState> value) {
 const auto& j = value.json;
 auto& s = value.state;
 explore_fields(s, JsonFieldReader{j});
 mmltk::frameworks::reflection::normalize_reflected_intrinsics(s, ExploreViewState{});
 s.max_instances = std::max(s.max_instances, s.min_instances);
 if (s.max_compiled_index < s.min_compiled_index) { s.max_compiled_index = s.min_compiled_index; }
}
}  // namespace settings_json_detail
nlohmann::json snapshot_workflows(const GuiSettingsState& settings) {
 nlohmann::json j = nlohmann::json::object();
 {
  const TrainViewState& s = settings.workflows.train;
  nlohmann::json train_json = snapshot_workflow_artifacts_and_execution(s, train_model_artifacts_shape(), s.request, train_execution_fields);
  train_json[kDatasetPathsKey] = snapshot_fields(s, train_dataset_fields);
  nlohmann::json training_json = snapshot_train_workflow_state(s);
  training_json.update(snapshot_fields(s, train_execution_target_fields));
  train_json[kTrainingKey] = std::move(training_json);
  train_json[kAugmentationKey] = snapshot_gpu_augmentation(s.request.gpu_augmentation);
  train_json[kAugmentationKey]["visualize_in_explore"] = s.visualize_augmentation_in_explore;
  train_json["output"] = snapshot_fields(s.output, output_selection_fields);
  j["train"] = std::move(train_json);
 }
 {
  const ValidateViewState& s = settings.workflows.validate;
  nlohmann::json validate_json = snapshot_workflow_artifacts_and_execution(s, validate_model_artifacts_shape(), s.request, validate_execution_fields);
  validate_json[kDatasetPathsKey] = snapshot_fields(s.request, validate_dataset_fields);
  validate_json[kValidationKey] = snapshot_fields(s.request, validation_fields);
  validate_json["display"] = snapshot_fields(s.display, validation_display_fields);
  validate_json["output"] = snapshot_fields(s.output, output_selection_fields);
  j["validate"] = std::move(validate_json);
 }
 {
  const PredictViewState& s = settings.workflows.predict;
  nlohmann::json predict_json = snapshot_workflow_artifacts_and_execution(s, ModelArtifactsShape{}, s.request, predict_execution_fields);
  predict_json["source"] = s.source;
  predict_json["saving"] = snapshot_fields(s.saving, prediction_output_fields);
  predict_json[kPredictKey] = snapshot_fields(s.request, predict_fields);
  predict_json[kPredictKey]["show_keypoints"] = s.show_keypoints;
  predict_json[kPredictKey]["show_uncertainty"] = s.show_uncertainty;
  predict_json[kPredictKey]["write_report_json"] = s.write_report_json;
  predict_json["output"] = snapshot_fields(s.output, output_selection_fields);
  j["predict"] = std::move(predict_json);
 }
 {
  const AnnotateViewState& s = settings.workflows.annotate;
  nlohmann::json annotate_json = snapshot_workflow_artifacts_and_execution(s, ModelArtifactsShape{}, s, annotate_execution_fields);
  annotate_json["source"] = s.source;
  annotate_json[kAnnotateKey] = snapshot_fields(s, annotate_fields);
  j["annotate"] = std::move(annotate_json);
 }
 {
  const ExportViewState& s = settings.workflows.export_state;
  nlohmann::json export_json = snapshot_workflow_artifacts_and_execution(s, ModelArtifactsShape{.tensorrt = false}, s, export_execution_fields);
  export_json[kExportKey] = snapshot_fields(s, export_fields);
  export_json["output"] = snapshot_fields(s.output, output_selection_fields);
  j["export"] = std::move(export_json);
 }
 JsonFieldWriter{j}("live", settings.workflows.live);
 j[kExploreKey] = settings.workflows.explore;
 return j;
}
void apply_workflows(const nlohmann::json& j, GuiSettingsState& settings) {
 const nlohmann::json* workflows_json = find_object(j, "workflows");
 if (workflows_json == nullptr) { return; }
 apply_workflow(*workflows_json, &settings.workflows.train, "train", [](const nlohmann::json& train, TrainViewState& s) {
  apply_workflow_section(train, s.output, "output", output_selection_fields);
  apply_dataset_workflow(train, s, train_model_artifacts_shape(), s, train_dataset_fields, s.request, train_execution_fields);
  if (const nlohmann::json* training = find_object(train, kTrainingKey)) {
   const JsonFieldReader read{*training};
   train_training_fields(s, read);
   train_execution_target_fields(s, read);
  }
  if (const nlohmann::json* augmentation = find_object(train, kAugmentationKey)) {
   apply_gpu_augmentation_json(*augmentation, s.request.gpu_augmentation);
   get_optional(*augmentation, "visualize_in_explore", s.visualize_augmentation_in_explore);
  }
 });
 apply_workflow(*workflows_json, &settings.workflows.validate, "validate", [](const nlohmann::json& validate, ValidateViewState& s) {
  apply_workflow_section(validate, s.output, "output", output_selection_fields);
  apply_dataset_workflow(validate, s, validate_model_artifacts_shape(), s.request, validate_dataset_fields, s.request, validate_execution_fields);
  apply_workflow_section(validate, s.request, kValidationKey, validation_fields);
  apply_workflow_section(validate, s.display, "display", validation_display_fields);
 });
 apply_workflow(*workflows_json, &settings.workflows.predict, "predict", [](const nlohmann::json& predict, PredictViewState& s) {
  apply_workflow_section(predict, s.output, "output", output_selection_fields);
  apply_workflow_section(predict, s.saving, "saving", prediction_output_fields);
  if (const nlohmann::json* source = find_object(predict, "source")) { source_fields(s.source, JsonFieldReader{*source}); }
  apply_workflow_artifacts_and_execution(predict, s, ModelArtifactsShape{}, s.request, predict_execution_fields);
  apply_workflow_section(predict, s.request, kPredictKey, predict_fields);
  if (const nlohmann::json* values = find_object(predict, kPredictKey)) {
   get_optional(*values, "show_keypoints", s.show_keypoints);
   get_optional(*values, "show_uncertainty", s.show_uncertainty);
   get_optional(*values, "write_report_json", s.write_report_json);
  }
 });
 apply_workflow(*workflows_json, &settings.workflows.annotate, "annotate",
  [](const nlohmann::json& annotate, AnnotateViewState& s) { apply_source_workflow(annotate, s, ModelArtifactsShape{}, s, annotate_execution_fields, kAnnotateKey, annotate_fields); });
 apply_workflow(*workflows_json, &settings.workflows.export_state, "export", [](const nlohmann::json& export_json, ExportViewState& s) {
  apply_workflow_section(export_json, s.output, "output", output_selection_fields);
  apply_section_workflow(export_json, s, ModelArtifactsShape{.tensorrt = false}, s, export_execution_fields, kExportKey, export_fields);
 });
 JsonFieldReader{*workflows_json}("live", settings.workflows.live);
 apply_workflow(*workflows_json, &settings.workflows.explore, kExploreKey, [](const nlohmann::json& explore, ExploreViewState& s) { explore.get_to(s); });
}
nlohmann::json normalize_gui_settings_document(const nlohmann::json& j) { return normalize_gui_settings_document_impl(j); }
nlohmann::json default_gui_settings_document() { return normalize_gui_settings_document_impl(snapshot_gui_settings(default_gui_settings_state())); }
GuiSettingsState load_initial_gui_settings_state(const std::string& path) {
 GuiSettingsState states = default_gui_settings_state();
 static_cast<void>(load_gui_settings_file(path, states));
 return states;
}
nlohmann::json snapshot_gui_settings(const GuiSettingsState& state) {
 nlohmann::json j;
 j["schema_version"] = kGuiSettingsSchemaVersion;
 j["current_view"] = static_cast<int>(state.current_view);
 j["ui"] = state.ui;
 const nlohmann::json workflows = snapshot_workflows(state);
 if (!workflows.empty()) j["workflows"] = workflows;
 return j;
}
void apply_gui_settings(const nlohmann::json& j, GuiSettingsState& state) {
 const nlohmann::json normalized = normalize_gui_settings_document(j);
 GuiSettingsState candidate = state;
 if (normalized.contains("current_view")) {
  const int value = mmltk::frameworks::serialization::decode_json_integer_exact<int>(normalized.at("current_view"));
  candidate.current_view = value >= static_cast<int>(mmltk::controller::contracts::FeatureId::Train) && value <= static_cast<int>(mmltk::controller::contracts::FeatureId::Explore)
                            ? static_cast<mmltk::controller::contracts::FeatureId>(value)
                            : mmltk::controller::contracts::FeatureId::Train;
 }
 if (normalized.contains("ui")) normalized.at("ui").get_to(candidate.ui);
 apply_workflows(normalized, candidate);
 candidate.workflows.predict.request.batch_size = 1U;
 const auto normalize_start_selection = [](auto& workflow) {
  if (workflow.model_input == ModelArtifactInputKind::None && workflow.model_source == ModelSelectionSource::Canonical) workflow.model_input = ModelArtifactInputKind::Weights;
 };
 normalize_start_selection(candidate.workflows.train);
 normalize_start_selection(candidate.workflows.validate);
 normalize_start_selection(candidate.workflows.predict);
 if (!gui_settings_valid(candidate) || !rfdetr::training_supervision_config_valid(candidate.workflows.train.request.training_supervision)) {
  throw std::runtime_error("GUI settings violate typed field or cross-field constraints");
 }
 candidate.workflows.train.request.output_dir.clear();
 state = std::move(candidate);
}
namespace settings_json_detail {
void convert(JsonWrite<GuiSettingsState> value) {
 auto& json = value.json;
 const auto& state = value.state;
 json = snapshot_gui_settings(state);
}
void convert(JsonRead<GuiSettingsState> value) {
 const auto& json = value.json;
 auto& state = value.state;
 apply_gui_settings(json, state);
}
}  // namespace settings_json_detail
bool load_gui_settings_file(const std::string& path, GuiSettingsState& state, nlohmann::json* const normalized_document, bool* const repair_required) {
 std::ifstream file(path);
 if (!file.is_open()) { return false; }
 try {
  const nlohmann::json raw = nlohmann::json::parse(file);
  const nlohmann::json normalized = normalize_gui_settings_document(raw);
  GuiSettingsState candidate = state;
  apply_gui_settings(normalized, candidate);
  bool repaired = normalized != raw;
  const auto repair_selection = [&repaired](auto& selection) {
   ModelArtifactSelectionState artifacts = model_artifacts(selection);
   if (rfdetr::find_preset_catalog_entry(artifacts.preset_name) != nullptr) { return; }
   const auto* fallback = rfdetr::find_preset_catalog_entry(kDefaultModelPresetName);
   if (fallback == nullptr) { throw std::runtime_error("default RF-DETR preset is unavailable"); }
   artifacts.preset_name = fallback->preset_name;
   artifacts.resolution = static_cast<int>(fallback->resolution);
   artifacts.source = ModelSelectionSource::Canonical;
   artifacts.input = ModelArtifactInputKind::None;
   artifacts.weights_path.clear();
   artifacts.onnx_path.clear();
   artifacts.tensorrt_path.clear();
   apply_model_artifacts(selection, artifacts);
   repaired = true;
  };
  repair_selection(candidate.workflows.train);
  repair_selection(candidate.workflows.validate);
  repair_selection(candidate.workflows.predict);
  repair_selection(candidate.workflows.live);
  repair_selection(candidate.workflows.annotate);
  repair_selection(candidate.workflows.export_state);
  if (candidate.workflows.train.use_compiled_directory_defaults) {
   const std::filesystem::path directory{candidate.workflows.train.compiled_dataset_dir};
   const bool defaults_match = candidate.workflows.train.request.train_compiled_path == directory / "train.bin" && candidate.workflows.train.request.val_compiled_path == directory / "val.bin";
   if (!defaults_match) {
    candidate.workflows.train.use_compiled_directory_defaults = false;
    repaired = true;
   }
  }
  if (!gui_settings_valid(candidate)) { throw std::runtime_error("GUI settings violate typed field or cross-field constraints"); }
  repaired = repaired || snapshot_gui_settings(candidate) != normalized;
  state = std::move(candidate);
  if (normalized_document != nullptr) { *normalized_document = normalized; }
  if (repair_required != nullptr) { *repair_required = repaired; }
  return true;
 } catch (const std::exception& e) {
  mmltk::common::logging::warn([&](auto& logger) { logger.warn("[gui] ignoring malformed settings from {}: {}", path, e.what()); });
  return false;
 }
}
}  // namespace mmltk::controller::contracts
