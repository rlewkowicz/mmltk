#pragma once
#include "deployment.h"
#include "src/backend/models/rfdetr/contract/precision.h"
#include <nlohmann/json.hpp>
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/backend/imaging/resample/image_resize.h"
#include "src/backend/models/rfdetr/contract/prediction_limits.h"
#include "src/backend/data/loading/data_loading_options.h"
#include <cstddef>
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "src/backend/models/rfdetr/contract/model_config.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/models/rfdetr/contract/train_recipe.h"
#include "src/backend/models/rfdetr/contract/train_hyperparameters.h"
#include "src/backend/models/rfdetr/contract/training_supervision.h"
namespace mmltk::backend::models::rfdetr {
inline constexpr std::size_t kDefaultInferencePrefetchFactor = 2U;
inline constexpr std::size_t kMaximumCliImageInputs = 4096U;
inline constexpr std::size_t kMaximumTrainingDevices = 16U;
enum class InferenceArtifactKind : std::uint8_t {
 Weights,
 Onnx,
 TensorRt,
};
MMLTK_REFLECT_ENUM(InferenceArtifactKind)
[[nodiscard]] std::vector<InferenceArtifactKind> parse_evaluation_order(std::string_view order);
// An absent preference selects the backend from the admitted artifact and deployment request.
[[nodiscard]] std::optional<InferenceArtifactKind> parse_inference_backend(std::string_view spelling);
[[nodiscard]] std::string_view inference_backend_spelling(std::optional<InferenceArtifactKind> backend);
struct ModelArtifactRequest {
 // CLEANUP-IGNORE: Each canonical artifact path carries the same reflected path capacity for generated consumers.
 MMLTK_MAX_PATH_BYTES std::filesystem::path weights_path{};
 MMLTK_MAX_PATH_BYTES std::filesystem::path class_layout_path{};
 MMLTK_MAX_PATH_BYTES std::filesystem::path onnx_path{};
 MMLTK_MAX_PATH_BYTES std::filesystem::path tensorrt_path{};
 MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset) MMLTK_CATALOG(RfdetrPresetCatalog) std::string preset_name{};
 MMLTK_MINIMUM(int, 0) int resolution = 0;
 [[nodiscard]] InferenceArtifactKind single_input_kind() const;
 [[nodiscard]] std::size_t selected_input_count() const noexcept {
  return static_cast<std::size_t>(!weights_path.empty()) + static_cast<std::size_t>(!onnx_path.empty()) + static_cast<std::size_t>(!tensorrt_path.empty());
 }
};
struct DeviceExecutionConfig {
 MMLTK_MINIMUM(int, 0) int device_id = 0;
};
struct InferenceExecutionConfig : DeviceExecutionConfig, mmltk::backend::data::DataLoadingOptions {
 CompilationMode compilation_mode = CompilationMode::kSelective;
 MMLTK_MAX_NAME_BYTES std::string cpu_affinity;
 MMLTK_MINIMUM(int, 0) int workers = 0;
 ComputePrecision precision = ComputePrecision::Float16;
};
struct ModelArtifactOutputRequest : ModelArtifactRequest, DeviceExecutionConfig {
 MMLTK_MAX_PATH_BYTES std::filesystem::path output_path;
 DeploymentBuild deployment{};
};
struct BuildEngineRequest : ModelArtifactOutputRequest {
 MMLTK_MAX_PATH_BYTES std::filesystem::path timing_cache;
 bool as_supplied = false;
};
struct ExportOnnxRequest : ModelArtifactOutputRequest {
 MMLTK_MINIMUM(int, 1) int opset_version = 19;
 bool simplify = false;
};
enum class PredictSourceKind : std::uint8_t {
 CompiledDataset,
 ImageFiles,
 VideoFile,
};
struct PredictImageInput {
 MMLTK_MAX_PATH_BYTES std::filesystem::path image_path;
 MMLTK_MAX_NAME_BYTES std::string source_name;
 std::int64_t image_id = 0;
};
struct PredictRequest : ModelArtifactRequest, InferenceExecutionConfig, OptionalDeploymentRequest {
 PredictSourceKind source_kind = PredictSourceKind::CompiledDataset;
 mmltk::backend::imaging::resample::RgbResizeMethod resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::Native;
 MMLTK_MAX_PATH_BYTES std::filesystem::path video_path;
 MMLTK_MAX_PATH_BYTES std::filesystem::path compiled_path;
 MMLTK_MAX_ITEMS(mmltk::backend::models::rfdetr::kMaximumCliImageInputs) std::vector<PredictImageInput> image_inputs;
 MMLTK_MAX_PATH_BYTES MMLTK_RUNTIME_DESTINATION std::filesystem::path output_path;
 std::optional<InferenceArtifactKind> backend{};
 MMLTK_MINIMUM(std::size_t, 1U) std::size_t batch_size = 1U;
 MMLTK_MINIMUM(std::size_t, 0U) MMLTK_MAXIMUM(std::size_t, kMaximumPredictionCandidates) std::size_t max_dets_per_image = 500U;
 MMLTK_MINIMUM(int, 1) int lanes = 1;
 MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float threshold = 0.0F;
 std::size_t limit_images = 0U;
 bool include_masks = true;
 bool progress_bar = true;
};
enum class ValidationLogMode : std::uint8_t {
 Quiet,
 Interactive,
};
// CLEANUP-IGNORE: Validation and training are distinct canonical requests even where their reflected path fields align.
struct ValidateRequest : ModelArtifactRequest, InferenceExecutionConfig, OptionalDeploymentRequest {
 MMLTK_MINIMUM(int, 1) int lanes = 1;
 // CLEANUP-IGNORE: Distinct canonical path fields share constraints, not duplicated runtime behavior.
 MMLTK_MAX_PATH_BYTES std::filesystem::path compiled_path;
 MMLTK_MAX_PATH_BYTES std::filesystem::path source_dir;
 MMLTK_MAX_PATH_BYTES std::filesystem::path save_engine_path;
 MMLTK_MAX_PATH_BYTES MMLTK_RUNTIME_DESTINATION std::filesystem::path report_json_path;
 InferenceArtifactKind deployment_backend = InferenceArtifactKind::TensorRt;
 MMLTK_MAX_NAME_BYTES std::string eval_order = "onnx,tensorrt";
 MMLTK_MAX_NAME_BYTES std::string split;
 MMLTK_MINIMUM(std::size_t, 1U) std::size_t batch_size = 1U;
 std::size_t limit_images = 0U;
 std::size_t candidate_count = 0U;
 std::size_t eval_max_dets = 0U;
 std::size_t alignment_images = 16U;
 MMLTK_MINIMUM(std::size_t, 1U) std::size_t prefetch_factor = kDefaultInferencePrefetchFactor;
 mmltk::backend::imaging::resample::ImageResizeMode compile_resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
 mmltk::backend::imaging::resample::RgbResizeMethod compile_resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::Native;
 MMLTK_MINIMUM(int, -1) int compile_workers = -1;
 MMLTK_MINIMUM(int, 0) int compile_cuda_mask_batch_size = 0;
 MMLTK_MINIMUM(int, 0) int compile_cuda_device_id = 0;
 bool recompile = false;
 bool profile = false;
 bool write_report_json = true;
 ValidationLogMode log_mode = ValidationLogMode::Interactive;
};
inline constexpr float kAugmentationScalarMinimum = 0.0F;
inline constexpr float kAugmentationScalarMaximum = 1.0F;
struct AugmentationGroupConfig {
 // CLEANUP-IGNORE: Defaulted aggregate equality and distinct scalar policy declarations are not duplicated runtime
 // behavior.
 bool operator==(const AugmentationGroupConfig&) const = default;
 // CLEANUP-IGNORE: Every augmentation scalar deliberately exposes the same reflected unit-interval policy.
 MMLTK_MINIMUM(float, kAugmentationScalarMinimum)
 MMLTK_MAXIMUM(float, kAugmentationScalarMaximum) MMLTK_FINITE MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::UnitInterval) float probability = 0.0F;
 MMLTK_MINIMUM(float, kAugmentationScalarMinimum)
 MMLTK_MAXIMUM(float, kAugmentationScalarMaximum) MMLTK_FINITE MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::UnitInterval) float min_strength = 0.0F;
 MMLTK_MINIMUM(float, kAugmentationScalarMinimum)
 MMLTK_MAXIMUM(float, kAugmentationScalarMaximum) MMLTK_FINITE MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::UnitInterval) float max_strength = 0.0F;
};
inline constexpr AugmentationGroupConfig kDefaultAugmentationGroup{0.25F, 0.0375F, 0.375F};
struct GpuAugmentationConfig {
 bool operator==(const GpuAugmentationConfig&) const = default;
 bool enabled = false;
 bool perceptual_downscale = false;
 AugmentationGroupConfig geometry = kDefaultAugmentationGroup;
 AugmentationGroupConfig resize = kDefaultAugmentationGroup;
 AugmentationGroupConfig color = kDefaultAugmentationGroup;
 AugmentationGroupConfig noise = kDefaultAugmentationGroup;
 AugmentationGroupConfig blur = kDefaultAugmentationGroup;
 // CLEANUP-IGNORE: Occlusion remains a named generated field rather than an opaque indexed augmentation entry.
 AugmentationGroupConfig occlusion = kDefaultAugmentationGroup;
 MMLTK_MINIMUM(float, kAugmentationScalarMinimum)
 MMLTK_MAXIMUM(float, kAugmentationScalarMaximum) MMLTK_FINITE MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::UnitInterval) float copy_paste_probability = 0.80F;
};
// Reflected as flat request members so legacy paths and edit identities remain stable.
struct TrainingBatchPolicy {
 // Empty vectors select balanced counts and no per-worker cap respectively.
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_batches;
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_caps;
 bool automatic_batches = false;
 MMLTK_MINIMUM(int, 0) int execution_lanes = 0;
 MMLTK_MINIMUM(int, 0) int desktop_reserve_mib = 512;
 TrainingNormalization normalization = TrainingNormalization::Global;
 bool operator==(const TrainingBatchPolicy&) const=default;
};
MMLTK_REFLECT_FIELDS(TrainingBatchPolicy)
// CLEANUP-IGNORE: Train is the canonical reflected training request; coincident field shapes remain domain-named.
struct TrainRequest : mmltk::backend::data::DataLoadingOptions, TrainHyperparameters, OptionalDeploymentRequest, TrainingBatchPolicy {
 bool operator==(const TrainRequest&) const = default;
 // Rank-ordered overrides correspond exactly to device_ids; -1 selects automatic locality.
 MMLTK_MAX_ITEMS(mmltk::backend::models::rfdetr::kMaximumTrainingDevices)
 std::vector<int>
  // CLEANUP-IGNORE: The ranked NUMA vector and following Train paths are distinct canonical generated fields.
  numa_nodes;
 // CLEANUP-IGNORE: Training input paths each retain the shared path constraint in the authoritative declaration.
 MMLTK_MAX_PATH_BYTES std::filesystem::path train_compiled_path;
 // CLEANUP-IGNORE: Validation and training paths remain separately reflected domain fields with stable generated
 // identities.
 MMLTK_MAX_PATH_BYTES std::filesystem::path val_compiled_path;
 MMLTK_MAX_PATH_BYTES std::filesystem::path weights_path;
 MMLTK_MAX_PATH_BYTES std::filesystem::path class_layout_path;
 MMLTK_MAX_PATH_BYTES std::filesystem::path resume_path;
 // Launch-only base encoder input, resolved by acquisition before training.
 MMLTK_MAX_PATH_BYTES std::filesystem::path encoder_weights_path;
 bool from_scratch = false;
 MMLTK_MAX_PATH_BYTES MMLTK_RUNTIME_DESTINATION std::filesystem::path output_dir;
 MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset)
  // CLEANUP-IGNORE: Preset metadata is deliberately repeated on the Train field consumed by reflection.
  MMLTK_CATALOG(RfdetrPresetCatalog) std::string preset_name;
 // CLEANUP-IGNORE: Optional training artifact paths share a capacity but retain distinct generated identities.
 MMLTK_MAX_PATH_BYTES std::filesystem::path test_compiled_path;
 MMLTK_MAX_PATH_BYTES std::filesystem::path distributed_store_path;
 MMLTK_MAX_NAME_BYTES std::string cpu_affinity;
 MMLTK_MINIMUM(int, 1) int print_freq = 100;
 MMLTK_MINIMUM(int, 1) int prefetch_factor = 2;
 // CLEANUP-IGNORE: Seed and worker settings are separate generated fields despite adjacent scalar defaults.
 int seed = 42;
 MMLTK_MINIMUM(int, 0) int workers = 0;
 MMLTK_MINIMUM(int, 1) int lanes = 1;
 MMLTK_MINIMUM(int, 0) int resolution = 0;
 MMLTK_MINIMUM(int, 0) int device_id = 0;
 MMLTK_MAX_ITEMS(mmltk::backend::models::rfdetr::kMaximumTrainingDevices) std::vector<int> device_ids;
 // Empty requests use one worker per selected GPU. The launcher binds
 // resolved identities before exec and rechecks them in each worker.
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> worker_devices;
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<TrainingWorker> worker_plan;
 TrainingTransport transport = TrainingTransport::Ordinary;
 MMLTK_MINIMUM(int, 0) int distributed_rank = 0;
 MMLTK_MINIMUM(int, 1) int distributed_world_size = 1;
 TrainRecipeSettings recipe;
 TrainLaneConfiguration lane_configuration;
 TrainDataPolicy data_policy;
 MMLTK_MINIMUM(int, 1) int validation_lanes = 1;
 MMLTK_MINIMUM(int, 0) int unfreeze_encoder_last_epochs = 0;
 MMLTK_MINIMUM(int, 0) int disable_augmentation_last_epochs = 0;
 GpuAugmentationConfig gpu_augmentation;
 TrainingSupervisionConfig training_supervision;
 bool validation_profile = false;
 bool progress_bar = true;
 bool distributed_worker = false;
 CompilationMode compilation_mode = CompilationMode::kSelective;
};
inline constexpr void apply_preset_training_defaults(TrainRequest& request, const PresetCatalogEntry& preset) {
 static_cast<TrainHyperparameters&>(request) = preset.training_defaults;
 static_cast<TrainRecipeValues&>(request.recipe) = preset.training_defaults.recipe;
 request.recipe.overrides = {};
 for (auto& model : request.lane_configuration.models) model.recipe = request.recipe;
}
[[nodiscard]] std::string encode_train_request_json(const TrainRequest&);
[[nodiscard]] TrainRequest decode_train_request_json(std::string_view);
// Migrate prior request fields at owned persistence boundaries.
void migrate_deployment_record(nlohmann::json& deployment);
void migrate_train_request_record(nlohmann::json&);
[[nodiscard]] TrainRequest reusable_train_request(TrainRequest, const TrainRequest* original = nullptr);
void normalize_train_resume_request(TrainRequest&, const std::filesystem::path&);
MMLTK_REFLECT_FIELDS(TrainRequest)
}  // namespace mmltk::backend::models::rfdetr
namespace mmltk::backend::models::rfdetr {
MMLTK_REFLECT_FIELDS(ModelArtifactRequest)
MMLTK_REFLECT_FIELDS(DeviceExecutionConfig)
MMLTK_REFLECT_FIELDS(InferenceExecutionConfig)
MMLTK_REFLECT_FIELDS(ModelArtifactOutputRequest)
MMLTK_REFLECT_FIELDS(BuildEngineRequest)
MMLTK_REFLECT_FIELDS(ExportOnnxRequest)
MMLTK_REFLECT_FIELDS(PredictImageInput)
MMLTK_REFLECT_FIELDS(PredictRequest)
MMLTK_REFLECT_FIELDS(ValidateRequest)
// CLEANUP-IGNORE: Reflection registration and policy audits are declarative inventories of different canonical types.
MMLTK_REFLECT_FIELDS(AugmentationGroupConfig)
// CLEANUP-IGNORE: Reflection inventory entries intentionally share one declarative spelling per canonical type.
MMLTK_REFLECT_FIELDS(GpuAugmentationConfig)
static_assert(mmltk::frameworks::reflection::reflected_policies_are_valid<AugmentationGroupConfig>());
static_assert(mmltk::frameworks::reflection::reflected_policies_are_valid<GpuAugmentationConfig>());
static_assert(mmltk::frameworks::reflection::reflected_defaults_are_valid<AugmentationGroupConfig>());
static_assert(mmltk::frameworks::reflection::reflected_defaults_are_valid<GpuAugmentationConfig>());
[[nodiscard]] constexpr bool augmentation_group_relationship_valid(const AugmentationGroupConfig& group) noexcept { return group.min_strength <= group.max_strength; }
[[nodiscard]] constexpr bool gpu_augmentation_relationships_valid(const GpuAugmentationConfig& config) noexcept {
 return augmentation_group_relationship_valid(config.geometry) && augmentation_group_relationship_valid(config.resize) && augmentation_group_relationship_valid(config.color) &&
        augmentation_group_relationship_valid(config.noise) && augmentation_group_relationship_valid(config.blur) && augmentation_group_relationship_valid(config.occlusion);
}
[[nodiscard]] constexpr bool gpu_augmentation_config_valid(const GpuAugmentationConfig& config) noexcept {
 return !mmltk::frameworks::reflection::validate_reflected_fields(config).has_value() && gpu_augmentation_relationships_valid(config);
}
MMLTK_REFLECT_ENUM(PredictSourceKind)
MMLTK_REFLECT_ENUM(ValidationLogMode)
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<ModelArtifactRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<DeviceExecutionConfig>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<InferenceExecutionConfig>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<ModelArtifactOutputRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<BuildEngineRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<ExportOnnxRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<PredictRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<ValidateRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<TrainRequest>());
void validate_build_engine_request(const BuildEngineRequest& request);
void validate_export_onnx_source(const ExportOnnxRequest& request);
void validate_export_onnx_request(const ExportOnnxRequest& request);
void validate_predict_request(const PredictRequest& request);
void validate_validate_request(const ValidateRequest& request);
void validate_train_placement(const TrainRequest& request);
void validate_train_request(const TrainRequest& request);
}  // namespace mmltk::backend::models::rfdetr
