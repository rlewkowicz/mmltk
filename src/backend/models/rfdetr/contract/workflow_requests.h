#pragma once
#include "augmentation_config.h"
#include "deployment.h"
#include "precision.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "backend/imaging/resample/image_resize.h"
#include "prediction_limits.h"
#include "backend/data/loading/data_loading_options.h"
#include <cstddef>
#include "execution_plan.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "mmltk/frameworks/reflection/member_relation.h"
#include "model_config.h"
#include "preset_catalog.h"
#include "train_recipe.h"
#include "train_hyperparameters.h"
#include "training_supervision.h"

namespace mmltk::backend::models::rfdetr {
/// Default inference prefetch multiplier of two.
inline constexpr std::size_t kDefaultInferencePrefetchFactor = 2U;
/// Bound an explicit image-file request to 4,096 inputs.
inline constexpr std::size_t kMaximumCliImageInputs = 4096U;
/// Identifies the artifact representation used to execute inference.
enum class InferenceArtifactKind : std::uint8_t {
  /// Execute the native model with checkpoint parameters.
  Weights,
  /// Use an ONNX graph for inference or conversion.
  Onnx,
  /// Run a serialized TensorRT engine.
  TensorRt,
};
MMLTK_REFLECT_ENUM(InferenceArtifactKind)
/// Parse ordered comma-separated canonical backend tokens, rejecting empty orders, unknown names
/// and duplicates.
[[nodiscard]] std::vector<InferenceArtifactKind> parse_evaluation_order(std::string_view order);
/// Parse case-insensitive backend names including native and trt, returning no preference for empty
/// or auto and throwing on unknown input.
[[nodiscard]] std::optional<InferenceArtifactKind> parse_inference_backend(
    std::string_view spelling);
/// Return the canonical backend token or auto for no preference, rejecting invalid kinds.
[[nodiscard]] std::string_view inference_backend_spelling(
    std::optional<InferenceArtifactKind> backend);

/// Marks an artifact path with its input kind for generated bindings.
struct InferenceInputPath {
  /// Generate input bindings without adding a wire field or validation constraint.
  static constexpr bool binding_generation_only = true;
  /// Artifact representation associated with the annotated path.
  InferenceArtifactKind kind;
};

/// Collects possible model inputs and optional overrides shared by inference and conversion.
struct ModelArtifactRequest {
  /// Native checkpoint supplying model parameters.
  MMLTK_MAX_PATH_BYTES[[= InferenceInputPath{InferenceArtifactKind::Weights}]] std::filesystem::path
      weights_path{};
  /// Optional external descriptor resolving classifier semantics.
  MMLTK_MAX_PATH_BYTES std::filesystem::path class_layout_path{};
  /// ONNX graph supplied for execution or engine construction.
  MMLTK_MAX_PATH_BYTES[[= InferenceInputPath{InferenceArtifactKind::Onnx}]] std::filesystem::path
      onnx_path{};
  /// Serialized TensorRT engine supplied for execution.
  MMLTK_MAX_PATH_BYTES[[= InferenceInputPath{
    InferenceArtifactKind::TensorRt}]] std::filesystem::path tensorrt_path{};
  /// Catalog selector used to resolve the model configuration.
  MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset)
      MMLTK_CATALOG(RfdetrPresetCatalog) std::string preset_name{};
  /// Input side length in pixels, zero to retain the resolved size.
  MMLTK_MINIMUM(int, 0) int resolution = 0;
  /// Return the sole populated input kind or throw invalid_argument for missing or competing
  /// inputs.
  [[nodiscard]] InferenceArtifactKind single_input_kind() const;
  /// Count nonempty artifact paths independently of preset and class metadata.
  [[nodiscard]] std::size_t selected_input_count() const noexcept;
};

/// Selects the CUDA device used for a model operation.
struct DeviceExecutionConfig {
  /// Zero-based CUDA ordinal, initially the first device.
  MMLTK_MINIMUM(int, 0) int device_id = 0;
};

/// Combines model execution, device placement and data-loading preferences.
struct InferenceExecutionConfig : DeviceExecutionConfig, mmltk::backend::data::DataLoadingOptions {
  /// Native tracing policy, defaulting to selective compilation.
  CompilationMode compilation_mode = CompilationMode::kSelective;
  /// CPU placement requested for inference workers.
  MMLTK_MAX_NAME_BYTES std::string cpu_affinity;
  /// Host worker count requested for inference.
  MMLTK_MINIMUM(int, 0) int workers = 0;
  /// Numerical precision for native weight execution.
  ComputePrecision precision = ComputePrecision::Float16;
};

/// Pairs an input model and device with conversion settings and an output destination.
struct ModelArtifactOutputRequest : ModelArtifactRequest, DeviceExecutionConfig {
  /// Destination required by the complete conversion request.
  MMLTK_MAX_PATH_BYTES std::filesystem::path output_path;
  /// Artifact precision, batch and calibration configuration.
  DeploymentBuild deployment{};
};

/// Requests a TensorRT engine from a single ONNX graph.
struct BuildEngineRequest : ModelArtifactOutputRequest {
  /// Path to the TensorRT builder timing cache.
  MMLTK_MAX_PATH_BYTES std::filesystem::path timing_cache;
  /// Build from the supplied graph without requesting calibration.
  bool as_supplied = false;
};

/// Requests ONNX production from one checkpoint or existing graph.
struct ExportOnnxRequest : ModelArtifactOutputRequest {
  /// ONNX operator set version, defaulting to 19.
  MMLTK_MINIMUM(int, 1) int opset_version = 19;
  /// Request graph simplification as part of export.
  bool simplify = false;
};
/// Selects one mutually exclusive source of prediction images.
enum class PredictSourceKind : std::uint8_t {
  /// Read examples from a compiled dataset.
  CompiledDataset,
  /// Process an explicit ordered collection of image files.
  ImageFiles,
  /// Decode frames from one video file.
  VideoFile,
};

/// Preserves a file’s path and reporting identity during prediction.
struct PredictImageInput {
  /// Filesystem location of the image to decode.
  MMLTK_MAX_PATH_BYTES std::filesystem::path image_path;
  /// Source label associated with emitted predictions.
  MMLTK_MAX_NAME_BYTES std::string source_name;
  /// Numeric image identity carried into per-image output.
  std::int64_t image_id = 0;
};

/// Specifies one model, one input stream and prediction output limits.
struct PredictRequest : ModelArtifactRequest, InferenceExecutionConfig, OptionalDeploymentRequest {
  /// Discriminator required to agree with the populated source fields.
  PredictSourceKind source_kind = PredictSourceKind::CompiledDataset;
  /// RGB resampling method used for prediction inputs.
  mmltk::backend::imaging::resample::RgbResizeMethod resize_method =
      mmltk::backend::imaging::resample::RgbResizeMethod::Native;
  /// Video input path used only for video prediction.
  MMLTK_MAX_PATH_BYTES std::filesystem::path video_path;
  /// Compiled data location used only for dataset prediction.
  MMLTK_MAX_PATH_BYTES std::filesystem::path compiled_path;
  /// One to 4,096 files for explicit image prediction.
  MMLTK_MAX_ITEMS(mmltk::backend::models::rfdetr::kMaximumCliImageInputs)
  std::vector<PredictImageInput> image_inputs;
  /// Destination for prediction results.
  MMLTK_MAX_PATH_BYTES MMLTK_RUNTIME_DESTINATION std::filesystem::path output_path;
  /// Preferred execution representation, otherwise resolved from artifact and deployment.
  std::optional<InferenceArtifactKind> backend{};
  /// Positive image count per prediction batch.
  MMLTK_MINIMUM(std::size_t, 1U) std::size_t batch_size = 1U;
  /// Per-image detection limit, defaulting to 500.
  MMLTK_MINIMUM(std::size_t, 0U)
  MMLTK_MAXIMUM(std::size_t, kMaximumPredictionCandidates) std::size_t max_dets_per_image = 500U;
  /// Number of concurrent prediction lanes, at least one.
  MMLTK_MINIMUM(int, 1) int lanes = 1;
  /// Minimum confidence on the unit interval for reported detections.
  MMLTK_UNIT_FLOAT float threshold = 0.0F;
  /// Maximum images to process, zero to leave the source uncapped.
  std::size_t limit_images = 0U;
  /// Include mask output when the model supplies segmentation.
  bool include_masks = true;
  /// Request progress display while processing the prediction source.
  bool progress_bar = true;
};
/// Controls how validation communicates routine status.
enum class ValidationLogMode : std::uint8_t {
  /// Suppress interactive validation output.
  Quiet,
  /// Display progress feedback during validation.
  Interactive,
};

// CLEANUP-IGNORE: Validation and training are distinct canonical requests even where their reflected path fields align.
/// Describes dataset preparation, model execution and reporting for validation.
struct ValidateRequest : ModelArtifactRequest, InferenceExecutionConfig, OptionalDeploymentRequest {
  /// Positive concurrency requested for validation batches.
  MMLTK_MINIMUM(int, 1) int lanes = 1;
  // CLEANUP-IGNORE: Distinct canonical path fields share constraints, not duplicated runtime behavior.
  /// Required compiled dataset location for evaluation.
  MMLTK_MAX_PATH_BYTES std::filesystem::path compiled_path;
  /// Source dataset directory required when recompiling.
  MMLTK_MAX_PATH_BYTES std::filesystem::path source_dir;
  /// Destination for an engine retained after validation.
  MMLTK_MAX_PATH_BYTES std::filesystem::path save_engine_path;
  /// JSON destination for the validation report.
  MMLTK_MAX_PATH_BYTES MMLTK_RUNTIME_DESTINATION std::filesystem::path report_json_path;
  /// Execution representation selected for deployment-backed validation.
  InferenceArtifactKind deployment_backend = InferenceArtifactKind::TensorRt;
  /// Ordered backend comparison list, initially ONNX followed by TensorRT.
  MMLTK_MAX_NAME_BYTES std::string eval_order = "onnx,tensorrt";
  /// Dataset split requested for this evaluation.
  MMLTK_MAX_NAME_BYTES std::string split;
  /// Images in a validation batch, at least one.
  MMLTK_MINIMUM(std::size_t, 1U) std::size_t batch_size = 1U;
  /// Image count ceiling, zero for unrestricted validation.
  std::size_t limit_images = 0U;
  /// Requested candidate pool before applying evaluation detection limits.
  std::size_t candidate_count = 0U;
  /// Override for the evaluator’s maximum detections per image.
  std::size_t eval_max_dets = 0U;
  /// Maximum images retained to compare ONNX and TensorRT predictions.
  std::size_t alignment_images = 16U;
  /// Positive multiplier controlling validation input prefetch.
  MMLTK_MINIMUM(std::size_t, 1U) std::size_t prefetch_factor = kDefaultInferencePrefetchFactor;
  /// Image fitting policy when compiling the validation split.
  mmltk::backend::imaging::resample::ImageResizeMode compile_resize_mode =
      mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
  /// Resampling filter used during validation dataset preparation.
  mmltk::backend::imaging::resample::RgbResizeMethod compile_resize_method =
      mmltk::backend::imaging::resample::RgbResizeMethod::Native;
  /// Compilation worker setting, defaulting to negative one.
  MMLTK_MINIMUM(int, -1) int compile_workers = -1;
  /// CUDA mask compilation batch setting, initially zero.
  MMLTK_MINIMUM(int, 0) int compile_cuda_mask_batch_size = 0;
  /// Nonnegative CUDA ordinal used for validation data compilation.
  MMLTK_MINIMUM(int, 0) int compile_cuda_device_id = 0;
  /// Rebuild the compiled dataset from the supplied source directory.
  bool recompile = false;
  /// Collect performance measurements during validation.
  bool profile = false;
  /// Enable publication of the JSON evaluation report.
  bool write_report_json = true;
  /// Choose whether validation displays interactive status.
  ValidationLogMode log_mode = ValidationLogMode::Interactive;
};

/// Governs physical distribution of training work independently of logical model lanes. Flat
/// reflected fields preserve persisted paths and edit identities.
struct TrainingBatchPolicy {
  /// Per-rank image counts summing to the global batch, empty for balanced allocation.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_batches;
  /// Per-rank image ceilings, empty for no additional caps.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_caps;
  /// Request automatic selection of worker batch allocations.
  bool automatic_batches = false;
  /// Concurrent physical lanes, zero to derive from placement and logical lanes.
  MMLTK_MINIMUM(int, 0) int execution_lanes = 0;
  /// Nonnegative GPU memory reserve for the desktop in MiB.
  MMLTK_MINIMUM(int, 0) int desktop_reserve_mib = 512;
  /// Scope used to aggregate batch normalization statistics.
  TrainingNormalization normalization = TrainingNormalization::Global;
  /// Compare batch allocation, concurrency, memory reservation and normalization.
  bool operator==(const TrainingBatchPolicy&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingBatchPolicy)

// CLEANUP-IGNORE: Train is the canonical reflected training request; coincident field shapes remain domain-named.
/// Defines a training launch, its data, initialization, model policy and worker placement.
struct TrainRequest : mmltk::backend::data::DataLoadingOptions,
                      TrainHyperparameters,
                      OptionalDeploymentRequest,
                      TrainingBatchPolicy {
  /// Compare all launch inputs including inherited execution and deployment settings.
  bool operator==(const TrainRequest&) const = default;
  /// NUMA placement in selected device order, with negative one for automatic placement.
  MMLTK_MAX_ITEMS(mmltk::backend::models::rfdetr::kMaximumTrainingDevices)
  std::vector<int>
      // CLEANUP-IGNORE: The ranked NUMA vector and following Train paths are distinct canonical generated fields.
      numa_nodes;
  // CLEANUP-IGNORE: Training input paths each retain the shared path constraint in the authoritative declaration.
  /// Required compiled training split.
  MMLTK_MAX_PATH_BYTES std::filesystem::path train_compiled_path;
  // CLEANUP-IGNORE: Validation and training paths remain separately reflected domain fields with stable generated
  // identities.
  /// Required compiled validation split for training evaluations.
  MMLTK_MAX_PATH_BYTES std::filesystem::path val_compiled_path;
  /// Transfer-learning checkpoint, mutually exclusive with scratch and resume.
  MMLTK_MAX_PATH_BYTES std::filesystem::path weights_path;
  /// External classifier descriptor disallowed for scratch initialization.
  MMLTK_MAX_PATH_BYTES std::filesystem::path class_layout_path;
  /// Checkpoint or session selected for exact training continuation.
  MMLTK_MAX_PATH_BYTES std::filesystem::path resume_path;
  /// Encoder-only weight source accepted during scratch initialization.
  MMLTK_MAX_PATH_BYTES std::filesystem::path encoder_weights_path;
  /// Initialize a known preset without supplying transfer or resume weights.
  bool from_scratch = false;
  /// Required output directory for run metadata, history and checkpoints.
  MMLTK_MAX_PATH_BYTES MMLTK_RUNTIME_DESTINATION std::filesystem::path output_dir;
  MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset)
      // CLEANUP-IGNORE: Preset metadata is deliberately repeated on the Train field consumed by reflection.
      /// Preset identifying the requested training architecture.
      MMLTK_CATALOG(RfdetrPresetCatalog) std::string preset_name;
  // CLEANUP-IGNORE: Optional training artifact paths share a capacity but retain distinct generated identities.
  /// Optional compiled test split for final output evaluation.
  MMLTK_MAX_PATH_BYTES std::filesystem::path test_compiled_path;
  /// Rendezvous location required for a distributed worker.
  MMLTK_MAX_PATH_BYTES std::filesystem::path distributed_store_path;
  /// CPU affinity specification for the launch or assigned worker.
  MMLTK_MAX_NAME_BYTES std::string cpu_affinity;
  /// Positive number of completed batches between routine training status reports.
  MMLTK_MINIMUM(int, 1) int print_freq = 100;
  /// Positive multiplier controlling training and validation input prefetch.
  MMLTK_MINIMUM(int, 1) int prefetch_factor = 2;
  // CLEANUP-IGNORE: Seed and worker settings are separate generated fields despite adjacent scalar defaults.
  /// Session seed for reproducible model initialization and sampling.
  int seed = 42;
  /// Total host worker budget divided across training ranks.
  MMLTK_MINIMUM(int, 0) int workers = 0;
  /// Positive logical lane count controlling accumulation or model membership.
  MMLTK_MINIMUM(int, 1) int lanes = 1;
  /// Training input side in pixels, zero to use model configuration.
  MMLTK_MINIMUM(int, 0) int resolution = 0;
  /// Primary CUDA ordinal when no device list overrides it.
  MMLTK_MINIMUM(int, 0) int device_id = 0;
  /// Selected physical GPU ordinals in requested order.
  MMLTK_MAX_ITEMS(mmltk::backend::models::rfdetr::kMaximumTrainingDevices)
  std::vector<int> device_ids;
  /// Empty selects one worker per GPU. For paired placement, list each of the two selected GPUs
  /// twice consecutively in selection order.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> worker_devices;
  /// Resolved placement retained for every launched rank.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<TrainingWorker> worker_plan;
  /// Communication path compatible with the selected card and worker arrangement.
  TrainingTransport transport = TrainingTransport::Ordinary;
  /// Zero-based global rank, zero for a standalone launch.
  MMLTK_MINIMUM(int, 0) int distributed_rank = 0;
  /// Number of distributed ranks, one outside a worker launch.
  MMLTK_MINIMUM(int, 1) int distributed_world_size = 1;
  /// Shared optimizer settings and their explicit overrides.
  TrainRecipeSettings recipe;
  /// Logical model membership, update mode and merge policy.
  TrainLaneConfiguration lane_configuration;
  /// Sampling strategy and bounds for balancing training examples.
  TrainDataPolicy data_policy;
  /// Lanes reserved for concurrent validation batches.
  MMLTK_MINIMUM(int, 1) int validation_lanes = 1;
  /// Final epochs during which a frozen encoder is allowed to train.
  MMLTK_MINIMUM(int, 0) int unfreeze_encoder_last_epochs = 0;
  /// Number of trailing epochs run without augmentation.
  MMLTK_MINIMUM(int, 0) int disable_augmentation_last_epochs = 0;
  /// Image transformation policy applied to training batches on the GPU.
  GpuAugmentationConfig gpu_augmentation;
  /// Assignment and denoising settings whose optional extensions preclude full tracing.
  TrainingSupervisionConfig training_supervision;
  /// Enable profiling for validation passes during training.
  bool validation_profile = false;
  /// Request interactive progress for training work.
  bool progress_bar = true;
  /// Run this request as a member of a distributed launch.
  bool distributed_worker = false;
  /// Tracing strategy for supported model and training computations.
  CompilationMode compilation_mode = CompilationMode::kSelective;
};

/// Install preset training hyperparameters and initial optimizer values on the request.
inline constexpr void apply_preset_training_defaults(TrainRequest& request,
                                                     const PresetCatalogEntry& preset) {
  static_cast<TrainHyperparameters&>(request) = preset.training_defaults;
  static_cast<TrainRecipeValues&>(request.recipe) = preset.training_defaults.recipe;
  request.recipe.overrides = {};
  for (auto& model : request.lane_configuration.models)
    model.recipe = request.recipe;
}

/// Validate and serialize the request, rejecting JSON larger than 64 KiB.
[[nodiscard]] std::string encode_train_request_json(const TrainRequest&);
/// Decode nonempty bounded JSON, complete persisted defaults and validate the resulting launch.
[[nodiscard]] TrainRequest decode_train_request_json(std::string_view);
/// Clear launch-only encoder weights, reconstruct placement from a distributed worker plan and
/// restore original initialization if supplied.
[[nodiscard]] TrainRequest reusable_train_request(TrainRequest,
                                                  const TrainRequest* original = nullptr);
/// Select the supplied continuation checkpoint and clear competing initialization paths.
void normalize_train_resume_request(TrainRequest&, const std::filesystem::path&);
MMLTK_REFLECT_FIELDS(TrainRequest)
}  // namespace mmltk::backend::models::rfdetr

namespace mmltk::backend::models::rfdetr {
MMLTK_REFLECT_FIELDS(ModelArtifactRequest)
/// Exhaustive correspondence between artifact kinds and their input path fields.
inline constexpr auto kInferenceInputs =
    frameworks::reflection::enum_member_bindings<ModelArtifactRequest, std::filesystem::path,
                                                 InferenceInputPath>(
        [](auto path) { return path != &ModelArtifactRequest::class_layout_path; },
        &InferenceInputPath::kind);

/// Visit the model’s annotated artifact inputs through their typed bindings.
template <class Visitor>
constexpr void visit_inference_inputs(Visitor&& visitor) {
  frameworks::reflection::visit_enum_members<kInferenceInputs>(visitor);
}
MMLTK_REFLECT_FIELDS(DeviceExecutionConfig)
MMLTK_REFLECT_FIELDS(InferenceExecutionConfig)
MMLTK_REFLECT_FIELDS(ModelArtifactOutputRequest)
MMLTK_REFLECT_FIELDS(BuildEngineRequest)
MMLTK_REFLECT_FIELDS(ExportOnnxRequest)
MMLTK_REFLECT_FIELDS(PredictImageInput)
MMLTK_REFLECT_FIELDS(PredictRequest)
MMLTK_REFLECT_FIELDS(ValidateRequest)
MMLTK_REFLECT_ENUM(PredictSourceKind)
MMLTK_REFLECT_ENUM(ValidationLogMode)
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<ModelArtifactRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<DeviceExecutionConfig>());
static_assert(
    mmltk::frameworks::reflection::ingress_policies_are_valid<InferenceExecutionConfig>());
static_assert(
    mmltk::frameworks::reflection::ingress_policies_are_valid<ModelArtifactOutputRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<BuildEngineRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<ExportOnnxRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<PredictRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<ValidateRequest>());
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<TrainRequest>());
/// Require valid deployment settings, one ONNX input and a destination, forbidding calibration for
/// supplied graphs.
void validate_build_engine_request(const BuildEngineRequest& request);
/// Require exactly one weight or graph source and fixed batch size for native weights.
void validate_export_onnx_source(const ExportOnnxRequest& request);
/// Check export source constraints and reject a missing output path.
void validate_export_onnx_request(const ExportOnnxRequest& request);
/// Require valid prediction limits, exactly one model and a source matching the selected input
/// kind.
void validate_predict_request(const PredictRequest& request);
/// Require compiled input, at least one artifact and a source directory for recompilation.
void validate_validate_request(const ValidateRequest& request);
/// Check worker topology, resources and device bindings, returning the validated image partition.
TrainingBatchPartition validate_train_placement(const TrainRequest& request);
/// Validate the complete training launch and return its physical partition or throw on conflicting
/// settings.
TrainingBatchPartition validate_train_request(const TrainRequest& request);
}  // namespace mmltk::backend::models::rfdetr
