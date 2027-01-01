#pragma once
#include "test_support/profile/profile_runner_common.h"
#include "frameworks/reflection/cli_declarations.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "backend/models/rfdetr/contract/postprocess_selection.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <optional>
#include <stdexcept>
#include <string>

namespace mmltk::backend::models::rfdetr::test_support {
struct InferenceProfileOptions final : mmltk::testsupport::CommonProfileOptions {
  std::string compiled_path;
  std::string checkpoint_path;
  std::string onnx_path, engine_path, save_engine_path, deployment_precision, calibration_path,
      report_path;
  std::string calibration_sample_path;
  std::string preset_name;
  int resolution = 0;
  std::string native_precision = "Float16";
  std::string transfer = "Auto";
  int calibration_images = 100;
  int analysis_frames = 0;
  int live_pipeline = 0;
  int model_frames = 0;
  int model_inflight = 1;
  int source_size = 640, source_width{}, source_height{}, analysis_crops = 1, measure_detector{};
  std::string selection_method, analysis_regions;
  std::optional<PostprocessSelectionMethod> method;
  int limit_images = 0;

  void Finalize() {
    if (compiled_path.empty() ||
        int(!checkpoint_path.empty()) + int(!onnx_path.empty()) + int(!engine_path.empty()) != 1) {
      throw std::runtime_error(
          "RF-DETR profile runner requires a compiled dataset and exactly one model artifact");
    }
    if (repetitions <= 0 || warmup_runs < 0 || batch_size <= 0 || limit_images < 0 ||
        analysis_frames < 0 || model_frames < 0 || calibration_images <= 0 || source_size <= 0 ||
        resolution < 0) {
      throw std::runtime_error(
          "repetitions, warmup-runs, and batch-size must be positive/non-negative");
    }
    if (!selection_method.empty())
      method = mmltk::frameworks::reflection::enum_from_name<PostprocessSelectionMethod>(
          selection_method);
    if ((analysis_crops != 1 && analysis_crops != 3) ||
        (measure_detector != 0 && measure_detector != 1) || source_width < 0 || source_height < 0)
      throw std::invalid_argument(
          "invalid analysis crop count, source size or detector timing treatment");
    if (!source_width)
      source_width = source_size;
    if (!source_height)
      source_height = source_size;
    if (analysis_frames && batch_size != 1)
      throw std::invalid_argument("Live analysis profiling requires batch size one");
    if (analysis_frames && model_frames)
      throw std::invalid_argument("select one latency scope");
    if (model_inflight < 1 || model_inflight > 2 ||
        (model_inflight > 1 && (!model_frames || analysis_crops != 3)))
      throw std::invalid_argument("two in-flight model frames require three matched model crops");
    if ((live_pipeline != 0 && live_pipeline != 1) || (live_pipeline && !analysis_frames))
      throw std::invalid_argument("Live pipeline profiling requires analysis frames");
  }
};
MMLTK_REFLECT_FIELDS(InferenceProfileOptions)
using InferenceProfile = frameworks::reflection::CliScope<InferenceProfileOptions>;
inline constexpr auto kInferenceProfileOptions =
    mmltk::testsupport::profile_options<InferenceProfileOptions>(
        MMLTK_CLI_OPTION(InferenceProfile, compiled_path, "Compiled dataset"),
        MMLTK_CLI_OPTION(InferenceProfile, checkpoint_path, "Native checkpoint"),
        MMLTK_CLI_OPTION(InferenceProfile, onnx_path, "ONNX model"),
        MMLTK_CLI_OPTION(InferenceProfile, engine_path, "TensorRT engine"),
        MMLTK_CLI_NAMED(InferenceProfile, save_engine_path, "--save-engine", "Engine output"),
        MMLTK_CLI_OPTION(InferenceProfile, deployment_precision, "Deployment precision"),
        MMLTK_CLI_NAMED(InferenceProfile, transfer, "--source-transfer", "Source transfer policy"),
        MMLTK_CLI_OPTION(InferenceProfile, native_precision, "Native inference precision"),
        MMLTK_CLI_NAMED(InferenceProfile, preset_name, "--preset", "Model preset"),
        MMLTK_CLI_OPTION(InferenceProfile, resolution, "Model input resolution"),
        MMLTK_CLI_OPTION(InferenceProfile, calibration_path, "Calibration data"),
        MMLTK_CLI_OPTION(InferenceProfile, calibration_sample_path, "Calibration sample output"),
        MMLTK_CLI_OPTION(InferenceProfile, report_path, "Report output"),
        MMLTK_CLI_OPTION(InferenceProfile, calibration_images, "Calibration image count"),
        MMLTK_CLI_OPTION(InferenceProfile, analysis_frames, "Analysis frames"),
        MMLTK_CLI_OPTION(InferenceProfile, live_pipeline, "Run the Live pipeline"),
        MMLTK_CLI_OPTION(InferenceProfile, model_frames, "Model frames"),
        MMLTK_CLI_OPTION(InferenceProfile, model_inflight, "In-flight model frames"),
        MMLTK_CLI_OPTION(InferenceProfile, source_size, "Default source extent"),
        MMLTK_CLI_OPTION(InferenceProfile, source_width, "Source width"),
        MMLTK_CLI_OPTION(InferenceProfile, source_height, "Source height"),
        MMLTK_CLI_OPTION(InferenceProfile, analysis_crops, "Analysis crop count"),
        MMLTK_CLI_OPTION(InferenceProfile, measure_detector, "Measure detector time"),
        MMLTK_CLI_OPTION(InferenceProfile, analysis_regions, "Analysis regions as JSON"),
        MMLTK_CLI_OPTION(InferenceProfile, selection_method, "Postprocess selection method"),
        MMLTK_CLI_OPTION(InferenceProfile, limit_images, "Evaluation image limit"));
}  // namespace mmltk::backend::models::rfdetr::test_support
