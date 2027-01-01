#pragma once
#include "compile_layout_options.h"
#include "common/types/container_utils.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <meta>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/train_recipe.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/inference/evaluation.h"
#include "entrypoints/source_transfer_options.h"
#include "frameworks/reflection/cli_declarations.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflected_descriptors.h"
#include "frameworks/reflection/reflected_field_policy.h"

/// Map RF-DETR command arguments to model requests, retaining presence information for options
/// whose omission has meaning.
namespace mmltk::entrypoints::cli::rfdetr_options {

/// Reuse compiler output settings and image extent limits for both compilation modes.
namespace data = mmltk::backend::data;
/// Derive parsing, emission and presence checks from typed request paths.
namespace reflection = mmltk::frameworks::reflection;
/// Use the model's request types, defaults and limits as the source of option constraints.
namespace rfdetr = mmltk::backend::models::rfdetr;

/// Allow command-specific parsing and emission for fields with special CLI spellings.
using reflection::custom_option;
/// Apply the model's per-image path policy while collecting repeated arguments.
using reflection::option_with_item_policy;

/// Supply the native engine builder's request directly to the option parser.
using rfdetr::BuildEngineRequest;
/// Carry the evaluator's artifact, split and execution settings together.
using rfdetr::EvaluateRequest;
/// Use the exporter request for both weight and floating-graph inputs.
using rfdetr::ExportOnnxRequest;
/// Store native prediction settings alongside the CLI's temporary path list.
using rfdetr::PredictRequest;
/// Identify the sampling policy carried by whole-request JSON.
using rfdetr::TrainDataPolicy;
/// Address assignment and denoising settings through the model's supervision contract.
using rfdetr::TrainingSupervisionConfig;
/// Identify the model identities and merge policy carried by whole-request JSON.
using rfdetr::TrainLaneConfiguration;
/// Use the model's recipe catalog to enumerate overridable fields.
using rfdetr::TrainRecipeCatalog;
/// Resolve recipe destinations relative to the native settings record.
using rfdetr::TrainRecipeSettings;
/// Keep training settings in the same request shape consumed by the launcher.
using rfdetr::TrainRequest;
/// Reuse validation's compilation, backend comparison and reporting policy.
using rfdetr::ValidateRequest;

/// Choose between a local train and validation pair and acquisition of a benchmark dataset.
struct CompileCliRequest final {
  /// Output format and shard placement applied in either compilation mode.
  data::CompileOutputOptions layout{};
  /// Required root of the two local splits. Benchmark mode acquires its own sources.
  MMLTK_MAX_PATH_BYTES std::filesystem::path source_dir;
  /// Destination for compiled splits. Only benchmark mode supplies a default.
  MMLTK_MAX_PATH_BYTES std::filesystem::path output_dir;
  /// Optional benchmark cache override. Local compilation rejects this field when nonempty.
  MMLTK_MAX_PATH_BYTES std::filesystem::path cache_dir;
  /// Square side in pixels for local splits, bounded by the compiler's image extent.
  MMLTK_MINIMUM(int, 1)
  MMLTK_MAXIMUM(int, static_cast<int>(data::MAX_IMAGE_EXTENT)) int resolution = 432;
  /// A positive side in pixels selects benchmark mode and supersedes the local resolution. Zero
  /// selects local compilation.
  MMLTK_MINIMUM(int, 0)
  MMLTK_MAXIMUM(int, static_cast<int>(data::MAX_IMAGE_EXTENT)) int benchmark_resolution = 0;
  /// CPU budget. Local compilation uses all allowed CPUs for nonpositive values.
  MMLTK_MINIMUM(int, -1) int num_workers = -1;
  /// Mask batch size forwarded only to the local compiler configuration.
  MMLTK_MINIMUM(int, 0) int cuda_mask_batch_size = 0;
  /// CUDA-visible device index forwarded only to the local compiler configuration.
  MMLTK_MINIMUM(int, 0) int cuda_device_id = 0;
  /// Permit replacement of compiled benchmark output. Invalid for local splits.
  bool overwrite = false;
  /// Use perceptual shrinking during resampling in either compilation mode.
  bool perceptual_downscale = mmltk::backend::imaging::resample::kDefaultPerceptualDownscale;
  /// Geometry policy for fitting source images to the selected square.
  mmltk::backend::imaging::resample::ImageResizeMode resize_mode =
      mmltk::backend::imaging::resample::kDefaultResizeMode;
  /// Filter for RGB resampling, independent of the geometry policy.
  mmltk::backend::imaging::resample::RgbResizeMethod resize_method =
      mmltk::backend::imaging::resample::kDefaultResizeMethod;
};

/// Select exactly one artifact for metadata inspection.
struct InfoCliRequest final {
  /// Graph passed to the sibling ONNX inspection executable.
  MMLTK_MAX_PATH_BYTES std::filesystem::path onnx_path;
  /// Serialized engine inspected in this process.
  MMLTK_MAX_PATH_BYTES std::filesystem::path tensorrt_path;
  /// CUDA-visible device used when inspecting an engine.
  MMLTK_MINIMUM(int, 0) int device_id = 0;
};

/// Decode a checkpoint and save the complete model state in native form.
struct NormalizeWeightsRequest final {
  /// Optional digest-bound class descriptor used for both decoding and saving.
  MMLTK_MAX_PATH_BYTES std::filesystem::path class_layout_path;
  /// Source weights resolved to an absolute path before decoding.
  MMLTK_MAX_PATH_BYTES std::filesystem::path input_path;
  /// Native checkpoint destination resolved against the current working directory.
  MMLTK_MAX_PATH_BYTES std::filesystem::path output_path;
};

/// Collect prediction inputs before assigning image identities and validating the model request.
struct PredictCliRequest final {
  /// Native prediction settings populated by scalar arguments and finalized after image selection.
  PredictRequest request;
  /// Ordered image paths moved into native input records during finalization.
  MMLTK_MAX_ITEMS(mmltk::backend::models::rfdetr::kMaximumCliImageInputs)
  std::vector<std::filesystem::path> image_paths;
};

/// Accept either a complete serialized training request or individually supplied training options.
struct TrainCliRequest final {
  /// Size-limited JSON that replaces the scalar request when supplied alone.
  MMLTK_MAX_BYTES(rfdetr::kMaximumTrainRequestJsonBytes) std::string request_json;
  /// Native request produced by JSON decoding or by resolving explicit recipe overrides.
  TrainRequest request;
};
MMLTK_REFLECT_FIELDS(CompileCliRequest)
MMLTK_REFLECT_FIELDS(InfoCliRequest)
MMLTK_REFLECT_FIELDS(NormalizeWeightsRequest)
MMLTK_REFLECT_FIELDS(PredictCliRequest)
MMLTK_REFLECT_FIELDS(TrainCliRequest)

/// Bind dataset and execution controls to the CLI's dual-mode compiler input.
using Compile = reflection::CliScope<CompileCliRequest>;
/// Address both inspection paths before dispatch enforces an exclusive choice.
using Info = reflection::CliScope<InfoCliRequest>;
/// Bind checkpoint paths and optional class metadata for conversion.
using Normalize = reflection::CliScope<NormalizeWeightsRequest>;
/// Address explicit engine build settings at the root of the builder request.
using Build = reflection::CliScope<BuildEngineRequest>;
/// Address graph inputs and deployment settings at the root of the export request.
using Export = reflection::CliScope<ExportOnnxRequest>;
/// Expose model scoring controls on the native evaluation request.
using Evaluate = reflection::CliScope<EvaluateRequest>;
/// Expose recompilation and backend comparison controls on the validation request.
using Validate = reflection::CliScope<ValidateRequest>;

/// Resolve native prediction fields through the wrapper that collects image paths.
using Predict = reflection::CliScope<PredictCliRequest>::within<&PredictCliRequest::request>;
/// Bind the serialized alternative at the outer level of the training command.
using TrainInput = reflection::CliScope<TrainCliRequest>;
/// Resolve scalar flags inside the embedded native training request.
using Train = TrainInput::within<&TrainCliRequest::request>;
/// Track lane configuration fields reserved for complete training requests.
using Lanes = Train::within<&TrainRequest::lane_configuration>;
/// Track sampling settings reserved for complete training requests.
using DataPolicy = Train::within<&TrainRequest::data_policy>;
/// Address scalar recipe overrides inside the training settings.
using Recipe = Train::within<&TrainRequest::recipe>;
/// Resolve the augmentation switch and reflected groups against one configuration.
using Augmentation = Train::within<&TrainRequest::gpu_augmentation>;
/// Bind the assignment strategy shared by the supervision options.
using Supervision = Train::within<&TrainRequest::training_supervision>;
/// Resolve sparse correspondence controls within match-free supervision.
using MatchFree = Supervision::within<&TrainingSupervisionConfig::match_free>;
/// Resolve group and noise settings within denoising supervision.
using Denoising = Supervision::within<&TrainingSupervisionConfig::denoising>;

/// Combine local and benchmark inputs with common resize and storage controls. Dispatch enforces
/// mode-specific requirements.
inline constexpr auto kCompileOptions = compile_options(
    std::array{MMLTK_CLI_OPTION(Compile, source_dir, "Source dataset root", "Dataset"),
               MMLTK_CLI_OPTION(Compile, output_dir, "Compiled output directory", "Dataset"),
               MMLTK_CLI_OPTION(Compile, cache_dir, "Benchmark cache root", "Dataset"),
               MMLTK_CLI_NAMED(Compile, benchmark_resolution, "--compile-benchmark-dataset",
                               "Compile benchmark dataset", "Dataset"),
               MMLTK_CLI_OPTION(Compile, overwrite, "Replace benchmark output", "Dataset"),
               MMLTK_CLI_OPTION(Compile, resolution, "Square image resolution", "Dataset"),
               MMLTK_CLI_NAMED(Compile, num_workers, "--workers", "CPU worker budget", "Dataset"),
               MMLTK_CLI_OPTION(Compile, cuda_mask_batch_size, "CUDA mask batch size", "Dataset"),
               MMLTK_CLI_OPTION(Compile, cuda_device_id, "CUDA device id", "Dataset", "--gpu")});

/// Bind a single device selector with a shared GPU alias and command-specific help.
template <class Scope>
[[nodiscard]] consteval auto device_option(std::string_view help = "CUDA device id") {
  return MMLTK_CLI_OPTION(Scope, device_id, help, "Execution", "--gpu");
}

/// Expose a NUMA placement override, preserving the request's automatic selection default.
template <class Scope>
[[nodiscard]] consteval auto numa_option(
    std::string_view help = "GPU-local NUMA node (-1 automatic)") {
  return MMLTK_CLI_OPTION(Scope, numa_node, help, "Execution");
}

/// Bind the input checkpoint path under the caller's chosen help group.
template <class Scope>
[[nodiscard]] consteval auto weights_option(std::string_view help = "RF-DETR checkpoint path",
                                            std::string_view group = "Model input") {
  return MMLTK_CLI_NAMED(Scope, weights_path, "--weights", help, group);
}

/// Use one preset selector for both model admission and scratch initialization.
template <class Scope>
[[nodiscard]] consteval auto preset_option(std::string_view help = "Declared RF-DETR preset",
                                           std::string_view group = "Model input") {
  return MMLTK_CLI_NAMED(Scope, preset_name, "--preset", help, group);
}

/// Expose the request's square model extent in pixels under the chosen group.
template <class Scope>
[[nodiscard]] consteval auto resolution_option(std::string_view help = "Square model resolution",
                                               std::string_view group = "Model input") {
  return MMLTK_CLI_OPTION(Scope, resolution, help, group);
}

/// Select a compiled split. Each workflow decides whether an alternative input is valid.
template <class Scope>
[[nodiscard]] consteval auto compiled_option(
    std::string_view help = "Compiled dataset split (.bin)") {
  return MMLTK_CLI_NAMED(Scope, compiled_path, "--compiled", help, "Dataset");
}

/// Use the request's worker policy for the dataset execution option.
template <class Scope>
[[nodiscard]] consteval auto workers_option() {
  return MMLTK_CLI_OPTION(Scope, workers, "Dataset worker count", "Execution");
}

/// Bind a Linux CPU list to the execution affinity field.
template <class Scope>
[[nodiscard]] consteval auto affinity_option() {
  return MMLTK_CLI_OPTION(Scope, cpu_affinity, "Linux CPU list", "Execution");
}

/// Select native compute precision independently of an optional deployment build.
template <class Scope>
[[nodiscard]] consteval auto precision_option() {
  return MMLTK_CLI_OPTION(Scope, precision, "Compute precision: Float32, Float16 or BFloat16",
                          "Execution");
}

/// Bind the lane count with a description specific to training or inference.
template <class Scope>
[[nodiscard]] consteval auto lanes_option(std::string_view help = "Parallel backend lanes") {
  return MMLTK_CLI_OPTION(Scope, lanes, help, "Execution");
}

/// Expose the optional image bound shared by evaluation and validation.
template <class Scope>
[[nodiscard]] consteval auto limit_images_option() {
  return MMLTK_CLI_OPTION(Scope, limit_images, "Image limit", "Execution");
}

/// Bind candidate selection while preserving zero as a request for the admitted model default.
template <class Scope>
[[nodiscard]] consteval auto candidate_option(std::string_view group = "Execution") {
  return MMLTK_CLI_OPTION(Scope, candidate_count,
                          "Selected candidate count (0: admitted model default)", group);
}

/// Expose the evaluation detection cap in the caller's execution or optimization group.
template <class Scope>
[[nodiscard]] consteval auto detection_cap_option(std::string_view group = "Execution") {
  return MMLTK_CLI_OPTION(Scope, eval_max_dets, "Detection cap", group);
}

/// Bind images per evaluation batch for scoring or validation.
template <class Scope>
[[nodiscard]] consteval auto evaluation_batch_option() {
  return MMLTK_CLI_OPTION(Scope, batch_size, "Evaluation batch size", "Execution");
}

/// Expose a graph path as either model input or an explicit build source.
template <class Scope>
[[nodiscard]] consteval auto onnx_option(std::string_view help = "ONNX model path",
                                         std::string_view group = "Model input") {
  return MMLTK_CLI_NAMED(Scope, onnx_path, "--onnx", help, group);
}

/// Pair graph and serialized engine paths for workflows that accept either artifact.
template <class Scope>
[[nodiscard]] consteval auto engine_inputs() {
  return std::array{onnx_option<Scope>(), MMLTK_CLI_NAMED(Scope, tensorrt_path, "--tensorrt",
                                                          "TensorRT engine path", "Model input")};
}

/// Group native precision and compilation mode with the positive and negative progress switches.
template <class Scope>
[[nodiscard]] consteval auto compute_options(std::string_view progress = "Render progress") {
  return std::array{
    precision_option<Scope>(),
    MMLTK_CLI_NAMED(Scope, progress_bar, "--progress", progress, "Execution", {}, "--no-progress"),
    MMLTK_CLI_NAMED(Scope, compilation_mode, "--compile-mode", "Native compilation mode",
                    "Execution")};
}

/// Pair the artifact selectors with device selection for in-process engine inspection.
inline constexpr auto kInfoOptions =
    common::join_arrays(engine_inputs<Info>(), std::array{device_option<Info>()});

/// Bind an external class descriptor through the workflow's own input field.
template <class Scope>
[[nodiscard]] consteval auto class_layout_option() {
  return MMLTK_CLI_NAMED(Scope, class_layout_path, "--class-layout",
                         "Digest-bound class descriptor", "Model input");
}

/// Keep checkpoint conversion inputs separate from model construction and execution controls.
inline constexpr std::array kNormalizeOptions{
  class_layout_option<Normalize>(),
  MMLTK_CLI_NAMED(Normalize, input_path, "--input", "Input upstream checkpoint",
                  "Input and output"),
  MMLTK_CLI_NAMED(Normalize, output_path, "--output", "Output native checkpoint",
                  "Input and output")};

/// Bind a deployment member or nested calibration field. Assignment creates missing optional
/// records on demand. Emission skips fields whose enclosing records are absent.
template <class Scope, auto... Members>
consteval auto deployment_option(std::string_view name, std::string_view help) {
  /// Outer request used by assignment and presence callbacks, including any CLI wrapper.
  using Request = typename Scope::request_type;
  constexpr auto root = Scope::template path<&Scope::owner_type::deployment>;
  constexpr auto field = Scope::template path<&Scope::owner_type::deployment, Members...>;
  constexpr bool optional =
      reflection::OptionalValue<reflection::accessor_value_t<Request, root>>::value;
  constexpr bool calibration = sizeof...(Members) == 2;
  constexpr auto present = +[](const Request& request) noexcept {
    const auto& selected = decltype(root){}(request);
    if constexpr (optional)
      return selected.has_value() && (!calibration || selected->calibration.has_value());
    else
      return !calibration || selected.calibration.has_value();
  };
  auto descriptor = reflection::option<Request, field, present>(
      name, help, calibration ? "Calibration" : "Deployment");
  descriptor.assign = +[](Request& request, std::string_view value, bool negated,
                          reflection::FieldConstraint constraint) {
    auto& selected = decltype(root){}(request);
    auto& build = [&]() -> rfdetr::DeploymentBuild& {
      if constexpr (optional)
        return selected ? *selected : selected.emplace();
      else
        return selected;
    }();
    if constexpr (calibration) {
      if (!build.calibration)
        build.calibration.emplace();
    }
    return reflection::assign_accessed<Request, field>(request, value, negated, constraint);
  };
  return descriptor;
}

/// Append the shared deployment and calibration bindings. Reserve unqualified precision and batch
/// flags for explicit build and export commands.
template <class Scope, class Options>
consteval auto with_deployment_options(Options options) {
  /// Root for deployment paths shared by explicit builds and optional workflow builds.
  using B = rfdetr::DeploymentBuild;
  /// Nested source of calibration fields accessed through the build's optional calibration record.
  using C = rfdetr::DeploymentCalibration;
  constexpr bool explicit_build = std::same_as<Scope, Build> || std::same_as<Scope, Export>;
  return std::apply(
      [](auto... existing) {
        return std::array{
          existing...,
          deployment_option<Scope, &B::precision>(
              explicit_build ? "--precision" : "--deployment-precision",
              "Graph precision (Float32, Float16 or MixedInt8Float16)"),
          deployment_option<Scope, &B::batch_size>(
              explicit_build ? "--batch-size" : "--deployment-batch-size",
              "Fixed batch or dynamic profile optimum"),
          deployment_option<Scope, &B::maximum_batch_size>(
              explicit_build ? "--maximum-batch-size" : "--deployment-maximum-batch-size",
              "Maximum batch for a dynamic input"),
          deployment_option<Scope, &B::calibration, &C::source>(
              "--calibration-source",
              "Representative image directory, normalized array, compiled dataset or selected "
              "training split"),
          deployment_option<Scope, &B::calibration, &C::path>("--calibration-path",
                                                              "Representative samples"),
          deployment_option<Scope, &B::calibration, &C::source_transfer>(
              "--calibration-transfer", source_transfer_help("Compiled calibration transfer")),
          deployment_option<Scope, &B::calibration, &C::image_limit>(
              "--calibration-limit", "Maximum selected directory images or compiled slots")};
      },
      options);
}

/// Combine ONNX input and engine output controls with graph conversion and calibration options.
inline constexpr auto kBuildEngineOptions = with_deployment_options<Build>(std::array{
  class_layout_option<Build>(), onnx_option<Build>("ONNX model path", "Input and output"),
  MMLTK_CLI_NAMED(Build, output_path, "--output", "Output TensorRT engine path",
                  "Input and output"),
  preset_option<Build>("Declared RF-DETR preset", "Input and output"),
  resolution_option<Build>("Square model resolution", "Input and output"), device_option<Build>(),
  MMLTK_CLI_OPTION(Build, as_supplied, "Compile the declared graph types without conversion",
                   "Execution"),
  MMLTK_CLI_OPTION(Build, timing_cache, "Optional TensorRT timing cache file", "Execution")});

/// Bind weights or a floating graph to the graph conversion and publication options.
inline constexpr auto kExportOnnxOptions = with_deployment_options<Export>(std::array{
  class_layout_option<Export>(),
  weights_option<Export>("RF-DETR checkpoint path", "Input and output"),
  MMLTK_CLI_NAMED(Export, output_path, "--output", "Output ONNX path", "Input and output"),
  preset_option<Export>("Declared RF-DETR preset", "Input and output"),
  resolution_option<Export>("Square model resolution", "Input and output"), device_option<Export>(),
  MMLTK_CLI_OPTION(Export, opset_version, "ONNX opset version", "Execution"),
  MMLTK_CLI_OPTION(Export, simplify, "Run ONNX validation", "Execution"),
  onnx_option<Export>("Floating source ONNX")});

/// Combine compiled input, backend selection and scoring limits for a single evaluation.
inline constexpr auto kEvaluateOptions = common::join_arrays(
    std::array{class_layout_option<Evaluate>(), source_transfer_option<EvaluateRequest>(),
               numa_option<Evaluate>(), compiled_option<Evaluate>("Compiled dataset split"),
               weights_option<Evaluate>()},
    engine_inputs<Evaluate>(),
    std::array{preset_option<Evaluate>("Declared preset"), resolution_option<Evaluate>(),
               candidate_option<Evaluate>("Model input"), evaluation_batch_option<Evaluate>(),
               device_option<Evaluate>(), limit_images_option<Evaluate>(),
               detection_cap_option<Evaluate>(), workers_option<Evaluate>(),
               lanes_option<Evaluate>(), affinity_option<Evaluate>(),
               MMLTK_CLI_OPTION(Evaluate, backend, "Backend preference", "Execution")},
    compute_options<Evaluate>());

/// Resolve backend aliases through the model parser. Invalid spellings return an InvalidValue
/// error and leave the selection unchanged.
inline std::expected<void, reflection::ParseError> assign_predict_backend(
    PredictCliRequest& state, std::string_view spelling, bool, reflection::FieldConstraint) {
  try {
    state.request.backend = rfdetr::parse_inference_backend(spelling);
    return {};
  } catch (const std::invalid_argument& error) {
    return std::unexpected(
        reflection::ParseError{reflection::ParseErrorCode::InvalidValue, spelling, error.what()});
  }
}

/// Append the option name and canonical backend spelling, including automatic selection.
inline void emit_predict_backend(std::vector<std::string>& arguments,
                                 const PredictCliRequest& state, std::string_view name,
                                 std::string_view, reflection::OptionKind, bool) {
  arguments.emplace_back(name);
  arguments.emplace_back(rfdetr::inference_backend_spelling(state.request.backend));
}

/// Collect repeated image inputs outside the native prediction request and bind model and
/// deployment options inside it.
inline constexpr auto kPredictOptions = with_deployment_options<Predict>(common::join_arrays(
    std::array{
      MMLTK_CLI_OPTION(Predict, resize_method,
                       "Image-file RGB resampling: Native, TorchBilinear or TorchBilinearAntialias",
                       "Input"),
      class_layout_option<Predict>(), numa_option<Predict>(),
      source_transfer_option<PredictCliRequest, Predict::path<&PredictRequest::source_transfer>>(),
      compiled_option<Predict>(),
      option_with_item_policy<PredictCliRequest, &PredictCliRequest::image_paths,
                              &rfdetr::PredictImageInput::image_path>(
          "--image", "Input image path; repeat for multiple images", "Dataset"),
      MMLTK_CLI_NAMED(Predict, output_path, "--output", "Prediction JSON output path", "Dataset"),
      weights_option<Predict>()},
    engine_inputs<Predict>(),
    std::array{preset_option<Predict>("Declared RF-DETR preset architecture"),
               resolution_option<Predict>("Square model input resolution"),
               MMLTK_CLI_OPTION(Predict, batch_size, "Batch size for inference", "Execution"),
               MMLTK_CLI_OPTION(Predict, max_dets_per_image, "Maximum saved detections per image",
                                "Execution"),
               device_option<Predict>(),
               MMLTK_CLI_OPTION(Predict, threshold, "Minimum score threshold", "Execution"),
               workers_option<Predict>(), lanes_option<Predict>("Parallel backend lane count"),
               affinity_option<Predict>(),
               custom_option<PredictCliRequest, Predict::path<&PredictRequest::backend>,
                             &assign_predict_backend, &emit_predict_backend>(
                   "--backend", "Backend preference", "Execution")},
    compute_options<Predict>("Render interactive progress")));

/// Group dataset recompilation, backend order, deployment and validation reporting.
inline constexpr auto kValidateOptions = with_deployment_options<Validate>(common::join_arrays(
    std::array{
      MMLTK_CLI_NAMED(Validate, compile_resize_method, "--resize-method",
                      "Recompile RGB resampling: Native, TorchBilinear or TorchBilinearAntialias",
                      "Dataset"),
      MMLTK_CLI_NAMED(Validate, compile_resize_mode, "--resize-mode",
                      "Compile image geometry: Stretch or Letterbox", "Dataset"),
      class_layout_option<Validate>(), source_transfer_option<ValidateRequest>(),
      numa_option<Validate>(), compiled_option<Validate>(),
      MMLTK_CLI_NAMED(Validate, source_dir, "--source", "Source dataset root", "Dataset"),
      MMLTK_CLI_OPTION(Validate, split, "Source split", "Dataset"),
      resolution_option<Validate>("Square resolution", "Dataset"),
      MMLTK_CLI_OPTION(Validate, recompile, "Recompile source dataset", "Dataset"),
      MMLTK_CLI_OPTION(Validate, compile_workers, "Compile worker count", "Dataset"),
      MMLTK_CLI_OPTION(Validate, compile_cuda_mask_batch_size, "CUDA mask batch size", "Dataset"),
      MMLTK_CLI_OPTION(Validate, compile_cuda_device_id, "CUDA device id", "Dataset"),
      weights_option<Validate>(), preset_option<Validate>()},
    engine_inputs<Validate>(),
    std::array{
      MMLTK_CLI_NAMED(Validate, save_engine_path, "--save-engine",
                      "Write generated TensorRT engine", "Model input"),
      MMLTK_CLI_NAMED(Validate, report_json_path, "--report-json", "Validation report JSON path",
                      "Output"),
      MMLTK_CLI_OPTION(Validate, eval_order, "Backend evaluation order", "Output"),
      evaluation_batch_option<Validate>(), limit_images_option<Validate>(),
      candidate_option<Validate>(), detection_cap_option<Validate>(),
      MMLTK_CLI_OPTION(Validate, deployment_backend,
                       "Backend receiving the explicit deployment build", "Deployment"),
      MMLTK_CLI_OPTION(Validate, alignment_images, "Backend alignment sample count", "Execution"),
      MMLTK_CLI_OPTION(Validate, prefetch_factor, "Dataset prefetch factor", "Execution"),
      device_option<Validate>(), workers_option<Validate>(), lanes_option<Validate>(),
      affinity_option<Validate>(), precision_option<Validate>(),
      MMLTK_CLI_OPTION(Validate, log_mode, "Validation logging mode", "Execution"),
      MMLTK_CLI_OPTION(Validate, profile, "Collect validation profile", "Execution"),
      MMLTK_CLI_OPTION(Validate, write_report_json, "Write validation report", "Output", {},
                       "--no-write-report-json")}));

/// Parse a comma-separated list within the member's declared capacity. Unique lists require
/// distinct nonnegative IDs. Other lists accept repeats and values down to minus one.
/// @return InvalidValue for a malformed or oversized list, leaving the destination intact.
template <auto Member, bool Unique>
std::expected<void, reflection::ParseError> assign_train_integer_list(
    TrainCliRequest& state, const std::string_view text, bool, const reflection::FieldConstraint) {
  constexpr auto capacity = reflection::policy_of_member<Member>().maximum_items;
  auto& destination = Train::path<Member>(state);
  static_assert(capacity > 0U && std::same_as<decltype(destination), std::vector<int>&>,
                "training integer lists require a bounded std::vector<int>");
  std::array<int, capacity> ids{};
  std::size_t count = 0U;
  std::size_t start = 0U;
  while (start <= text.size()) {
    if (count == ids.size()) {
      return std::unexpected(
          reflection::ParseError{reflection::ParseErrorCode::InvalidValue, text,
                                 "integer list exceeds the selected-device capacity"});
    }
    const std::size_t comma = text.find(',', start);
    const std::string_view item =
        text.substr(start, comma == std::string_view::npos ? text.size() - start : comma - start);
    int id = -1;
    const auto [end, error] = std::from_chars(item.data(), item.data() + item.size(), id);
    if (item.empty() || error != std::errc{} || end != item.data() + item.size() ||
        id < (Unique ? 0 : -1) ||
        (Unique && std::find(ids.begin(), ids.begin() + count, id) != ids.begin() + count)) {
      return std::unexpected(
          reflection::ParseError{reflection::ParseErrorCode::InvalidValue, text,
                                 Unique ? "--device-ids requires unique non-negative integers"
                                        : "expected a signed integer list with entries >= -1"});
    }
    ids[count++] = id;
    if (comma == std::string_view::npos)
      break;
    start = comma + 1U;
  }
  destination.assign(ids.begin(), ids.begin() + count);
  return {};
}

/// Append the option name and one comma-separated argument in stored order. Omit empty lists.
template <auto Member>
void emit_train_integer_list(std::vector<std::string>& arguments, const TrainCliRequest& state,
                             const std::string_view name, std::string_view, reflection::OptionKind,
                             bool) {
  const auto& ids = Train::path<Member>(state);
  if (ids.empty())
    return;
  std::string joined;
  for (const int id : ids) {
    if (!joined.empty())
      joined.push_back(',');
    joined += std::to_string(id);
  }
  arguments.emplace_back(name);
  arguments.emplace_back(std::move(joined));
}

/// Pair the bounded list parser and emitter with the spelling derived from the training member.
template <auto Member, bool Unique>
[[nodiscard]] consteval auto train_integer_list_option(std::string_view help) {
  return custom_option<TrainCliRequest, Train::path<Member>,
                       &assign_train_integer_list<Member, Unique>,
                       &emit_train_integer_list<Member>>(Train::name<Member>(), help, "Execution");
}

/// Insert probability and strength bounds for every reflected augmentation group between the two
/// supplied sets of flags.
template <std::size_t Before, std::size_t After>
[[nodiscard]] consteval auto with_augmentation_options(
    const std::array<reflection::OptionDescriptor<TrainCliRequest>, Before>& before,
    const std::array<reflection::OptionDescriptor<TrainCliRequest>, After>& after) {
  std::array<reflection::OptionDescriptor<TrainCliRequest>,
             Before + 3U * rfdetr::kGpuAugmentationGroups.size() + After>
      result{};
  auto out = std::ranges::copy(before, result.begin()).out;
  template for (constexpr auto group : rfdetr::kGpuAugmentationGroups) {
    /// Resolve each group's controls through its own member path in the training request.
    using Group = Augmentation::within<group>;
    const std::string name{reflection::materialized_member_name<group>()};
    const auto prefix = "--aug-" + name;
    *out++ = MMLTK_CLI_NAMED(Group, probability, std::define_static_string(prefix + "-prob"),
                             std::define_static_string(name + " selection probability"),
                             "GPU augmentation");
    *out++ =
        MMLTK_CLI_NAMED(Group, min_strength, std::define_static_string(prefix + "-min-strength"),
                        std::define_static_string(name + " minimum strength"), "GPU augmentation");
    *out++ =
        MMLTK_CLI_NAMED(Group, max_strength, std::define_static_string(prefix + "-max-strength"),
                        std::define_static_string(name + " maximum strength"), "GPU augmentation");
  }
  std::ranges::copy(after, out);
  return result;
}

/// Bind complete JSON input, scalar overrides and internal rank settings in one audited table.
/// Parsing records which inputs were explicit.
inline constexpr auto kTrainOptions = with_deployment_options<Train>(with_augmentation_options(
    std::array{
      MMLTK_CLI_OPTION(TrainInput, request_json,
                       "Complete canonical training request (maximum 64 KiB)", "Training"),
      MMLTK_CLI_OPTION(Recipe, nesterov, "SGD Nesterov momentum", "Optimization", {},
                       "--no-nesterov"),
      MMLTK_CLI_OPTION(Recipe, warmup_bias_lr, "Absolute SGD bias warmup learning rate",
                       "Optimization"),
      class_layout_option<Train>(),
      source_transfer_option<TrainCliRequest, Train::path<&TrainRequest::source_transfer>>(),
      train_integer_list_option<&TrainRequest::numa_nodes, false>(
          "Comma-separated NUMA overrides in selected device order (-1 automatic)"),
      MMLTK_CLI_NAMED(Train, train_compiled_path, "--train-compiled", "Compiled training split",
                      "Dataset"),
      MMLTK_CLI_NAMED(Train, val_compiled_path, "--val-compiled", "Compiled validation split",
                      "Dataset"),
      MMLTK_CLI_NAMED(Train, test_compiled_path, "--test-compiled", "Compiled test split",
                      "Dataset"),
      resolution_option<Train>("Square model input resolution", "Dataset"),
      MMLTK_CLI_OPTION(Train, output_dir, "Output directory", "Checkpoint"),
      weights_option<Train>("Source checkpoint", "Checkpoint"),
      MMLTK_CLI_NAMED(Train, resume_path, "--resume", "Native checkpoint to resume", "Checkpoint"),
      MMLTK_CLI_OPTION(
          Train, from_scratch,
          "Pretrained base encoder with new RF-DETR detector weights (requires --preset)",
          "Checkpoint"),
      preset_option<Train>("Declared preset", "Checkpoint"),
      MMLTK_CLI_OPTION(Train, num_queries, "Native query count", "Checkpoint"),
      MMLTK_CLI_OPTION(Train, batch_size, "Global microbatch image count", "Optimization"),
      MMLTK_CLI_OPTION(Train, val_batch_size, "Validation batch size", "Optimization"),
      MMLTK_CLI_OPTION(Train, epochs, "Epoch count", "Optimization"),
      MMLTK_CLI_OPTION(Train, grad_accum_steps, "Gradient accumulation", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, optimizer, "adamw, muon, or sgd", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, lr, "Decoder learning rate", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, lr_encoder, "Encoder learning rate", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, momentum, "Muon or SGD momentum", "Optimization"),
      MMLTK_CLI_OPTION(Train, freeze_encoder, "Freeze encoder", "Optimization", {},
                       "--no-freeze-encoder"),
      MMLTK_CLI_OPTION(Recipe, lr_component_decay, "Component decay", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, encoder_layer_decay, "Layer decay", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, weight_decay, "Weight decay", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, lr_drop, "Step drop epoch", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, lr_scheduler, "step, cosine, or ultralytics-linear", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, lr_min_factor, "Minimum LR multiplier", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, warmup_epochs, "Warmup duration", "Optimization"),
      MMLTK_CLI_OPTION(Recipe, warmup_momentum, "Warmup momentum", "Optimization"),
      MMLTK_CLI_OPTION(Train, clip_max_norm, "Gradient clipping norm", "Optimization"),
      MMLTK_CLI_OPTION(Train, fused_optimizer, "Use fused AdamW backend (AdamW only)",
                       "Optimization", {}, "--no-fused-optimizer"),
      MMLTK_CLI_OPTION(Train, use_ema, "Maintain EMA", "Optimization", {}, "--no-ema"),
      MMLTK_CLI_OPTION(Train, validation_profile, "Write validation profile", "Optimization", {},
                       "--no-validation-profile"),
      MMLTK_CLI_OPTION(Train, ema_decay, "EMA decay", "Optimization"),
      MMLTK_CLI_OPTION(Train, ema_tau, "EMA tau", "Optimization"),
      detection_cap_option<Train>("Optimization"),
      MMLTK_CLI_OPTION(Supervision, assignment, "hungarian or match-free", "Supervision"),
      MMLTK_CLI_NAMED(MatchFree, rho, "--match-free-rho", "Sparse correspondence threshold",
                      "Supervision"),
      MMLTK_CLI_NAMED(MatchFree, correspondence_weight, "--match-free-correspondence-weight",
                      "Correspondence objective weight", "Supervision"),
      MMLTK_CLI_NAMED(MatchFree, query_weight, "--match-free-query-weight",
                      "Query objective weight", "Supervision"),
      MMLTK_CLI_NAMED(Denoising, enabled, "--dn", "Enable denoising supervision", "Supervision", {},
                      "--no-dn"),
      MMLTK_CLI_NAMED(Denoising, groups, "--dn-groups", "Denoising group count", "Supervision"),
      MMLTK_CLI_NAMED(Denoising, label_noise_ratio, "--dn-label-noise-ratio",
                      "Denoising label flip probability", "Supervision"),
      MMLTK_CLI_NAMED(Denoising, center_noise_scale, "--dn-center-noise-scale",
                      "Denoising center noise scale", "Supervision"),
      MMLTK_CLI_NAMED(Denoising, size_noise_scale, "--dn-size-noise-scale",
                      "Denoising size noise scale", "Supervision"),
      MMLTK_CLI_NAMED(Augmentation, enabled, "--gpu-augment", "Apply GPU augmentation",
                      "GPU augmentation", {}, "--no-gpu-augment"),
      MMLTK_CLI_NAMED(Augmentation, perceptual_downscale, "--aug-perceptual-downscale",
                      "Perceptual shrinking", "GPU augmentation", {},
                      "--no-aug-perceptual-downscale"),
    },
    common::join_arrays(
        std::array{
          MMLTK_CLI_NAMED(Augmentation, copy_paste_probability, "--aug-copy-paste-prob",
                          "Copy-paste probability", "GPU augmentation"),
          numa_option<Train>("GPU-local NUMA node override (-1 selects known locality)"),
          device_option<Train>("Single CUDA device"),
          train_integer_list_option<&TrainRequest::device_ids, true>(
              "Comma-separated CUDA device ids"),
          train_integer_list_option<&TrainRequest::worker_devices, false>(
              "Rank-to-device mapping in selected GPU order, e.g. 0,0,1,1"),
          train_integer_list_option<&TrainRequest::rank_batches, false>(
              "Images per worker in rank order, summing to batch size. Seeds automatic balancing "
              "if selected"),
          train_integer_list_option<&TrainRequest::rank_caps, false>(
              "Maximum images per worker in rank order"),
          MMLTK_CLI_NAMED(Train, automatic_batches, "--automatic-batches",
                          "Measure concurrent batches before training", "Execution", {},
                          "--no-automatic-batches"),
          MMLTK_CLI_OPTION(Train, execution_lanes,
                           "Physical lanes per worker (0 selects from placement)", "Execution"),
          MMLTK_CLI_OPTION(Train, desktop_reserve_mib,
                           "Minimum additional free MiB per GPU for batch admission", "Execution"),
          MMLTK_CLI_OPTION(Train, normalization,
                           "Active BatchNorm policy (global or experimental alternate-card-global)",
                           "Execution"),
          MMLTK_CLI_OPTION(Train, transport,
                           "Ordinary, CudaStore, VulkanTransfer or experimental NativeMultiRank",
                           "Execution"),
          workers_option<Train>(),
          lanes_option<Train>("Logical training lanes"),
          MMLTK_CLI_OPTION(Train, validation_lanes, "Parallel training validation lanes",
                           "Execution"),
          MMLTK_CLI_OPTION(Train, unfreeze_encoder_last_epochs,
                           "Unfreeze the encoder for the final epochs", "Optimization"),
          MMLTK_CLI_OPTION(Train, disable_augmentation_last_epochs,
                           "Disable augmentation for the final epochs", "Optimization"),
          affinity_option<Train>(),
          MMLTK_CLI_OPTION(Train, prefetch_factor, "Prefetch factor", "Execution"),
          MMLTK_CLI_OPTION(Train, print_freq, "Logging frequency", "Execution"),
          MMLTK_CLI_OPTION(Train, seed, "Random seed", "Execution")},
        compute_options<Train>(),
        std::array{MMLTK_CLI_NAMED(Train, distributed_worker, "--dist-worker",
                                   "Internal distributed worker", "Distributed (internal)"),
                   MMLTK_CLI_NAMED(Train, distributed_rank, "--dist-rank", "Worker rank",
                                   "Distributed (internal)"),
                   MMLTK_CLI_NAMED(Train, distributed_world_size, "--dist-world-size",
                                   "Worker world size", "Distributed (internal)"),
                   MMLTK_CLI_NAMED(Train, distributed_store_path, "--dist-store-file",
                                   "Rendezvous file", "Distributed (internal)")})));

/// Map recipe fields to their override bits using the catalog's declared relation.
using TrainRelation = reflection::catalog_provider_relation<TrainRecipeCatalog>;
/// Keep the training request and its explicit-option bitset together through finalization.
using ParsedTrain = reflection::ParsedCommand<TrainCliRequest>;

/// Map a recipe catalog entry to the presence bit of its nested CLI destination.
template <class Entry>
inline constexpr auto recipe_ordinal =
    ParsedTrain::ordinal<kTrainOptions,
                         reflection::rebase_member_path<TrainCliRequest, TrainRecipeSettings>(
                             Recipe::path<&TrainRecipeSettings::optimizer>, Entry::destination)>;

/// Presence bit for the scalar device selector, including its alias.
inline constexpr auto kSingleDevice =
    ParsedTrain::ordinal<kTrainOptions, Train::path<&TrainRequest::device_id>>;
/// Presence bit used to reject a device list combined with an explicit single device.
inline constexpr auto kDeviceList =
    ParsedTrain::ordinal<kTrainOptions, Train::path<&TrainRequest::device_ids>>;

static_assert([] consteval {
  std::array<bool, kTrainOptions.size()> seen{};
  seen[kSingleDevice] = seen[kDeviceList] = true;
  std::size_t count = 0U;
  TrainRelation::VisitMembers([&]<class Entry>() {
    if (!std::exchange(seen[recipe_ordinal<Entry>], true))
      ++count;
  });
  return kSingleDevice != kDeviceList && count == TrainRelation::member_count;
}());
static_assert((reflection::audit_descriptors(kCompileOptions), true));
static_assert((reflection::audit_descriptors(kInfoOptions), true));
static_assert((reflection::audit_descriptors(kNormalizeOptions), true));

/// Account for inherited artifact paths excluded by the builder's ONNX input requirement.
inline constexpr std::array kBuildEngineUnexposed{
  MMLTK_CLI_UNEXPOSED(Build, weights_path, "build-engine accepts the selected ONNX artifact kind"),
  MMLTK_CLI_UNEXPOSED(Build, tensorrt_path,
                      "build-engine accepts the selected ONNX artifact kind")};

/// Exclude serialized engines from the audited set of valid graph export sources.
inline constexpr std::array kExportOnnxUnexposed{MMLTK_CLI_UNEXPOSED(
    Export, tensorrt_path, "export-onnx accepts native weights or a floating ONNX source")};

/// Account for GUI video selection and image records derived from ordered CLI paths.
inline constexpr std::array kPredictUnexposed{
  MMLTK_CLI_UNEXPOSED(Predict, video_path,
                      "local video selection belongs to the GUI prediction workflow"),
  MMLTK_CLI_UNEXPOSED(Predict, image_inputs,
                      "the CLI bounded image_paths collection derives the final image-input "
                      "records once in finalize_predict_request")};
static_assert((reflection::audit_descriptors(kBuildEngineOptions, kBuildEngineUnexposed), true));
static_assert((reflection::audit_descriptors(kExportOnnxOptions, kExportOnnxUnexposed), true));
static_assert((reflection::audit_descriptors(kEvaluateOptions), true));
static_assert((reflection::audit_descriptors(kPredictOptions, kPredictUnexposed), true));
static_assert((reflection::audit_descriptors(kValidateOptions), true));

/// Distinguish launcher-derived fields and JSON-only policies from missing scalar bindings during
/// the training audit.
inline constexpr std::array kTrainUnexposed{
  MMLTK_CLI_UNEXPOSED(Train, worker_plan,
                      "the native parent resolves worker placement before exec"),
  MMLTK_CLI_UNEXPOSED(
      Train, encoder_weights_path,
      "acquisition resolves the internal encoder path; request JSON carries it to workers"),
  MMLTK_CLI_UNEXPOSED(Lanes, models,
                      "--request-json owns the complete model recipes and identities"),
  MMLTK_CLI_UNEXPOSED(Lanes, next_model_id, "--request-json owns the model identity frontier"),
  MMLTK_CLI_UNEXPOSED(Lanes, merge_rounds, "--request-json owns the complete merge policy"),
  MMLTK_CLI_UNEXPOSED(DataPolicy, rare_threshold,
                      "--request-json owns the complete sampling policy"),
  MMLTK_CLI_UNEXPOSED(DataPolicy, maximum_repeat_factor,
                      "--request-json owns the complete sampling policy"),
  MMLTK_CLI_UNEXPOSED(DataPolicy, maximum_draw_multiplier,
                      "--request-json owns the complete sampling policy")};
static_assert((reflection::audit_descriptors(kTrainOptions, kTrainUnexposed), true));
}  // namespace mmltk::entrypoints::cli::rfdetr_options
