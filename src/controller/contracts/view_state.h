#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include "prediction_output.h"
#include "src/backend/media/live/live_display_settings.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/media/live/live_detection_policy.h"
#include "src/backend/media/live/live_sample_settings.h"
#include "src/backend/media/capture/source_rate.h"
#include "src/backend/data/benchmark/benchmark_dataset_options.h"
#include <array>
#include "src/backend/imaging/resample/image_resize.h"
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "src/backend/models/catalog/artifacts.h"
#include "src/backend/models/catalog/model_registry.h"
#include "src/backend/models/catalog/model_descriptor.h"
#include "src/backend/models/rfdetr/contract/model_config.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/explore_filter.h"
#include "src/controller/contracts/validation_display.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/contracts/model_selection_types.h"
#include "src/controller/contracts/workflows.h"
#include "src/controller/contracts/workflow_output.h"
namespace mmltk::controller::contracts {
enum class SourceKind : std::uint8_t {
 CompiledDataset,
 SingleImage,
 ImageFolder,
 VideoStream,
 VideoFile,
};
struct SourceSelectionState {
 SourceKind kind = SourceKind::CompiledDataset;
 MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select compiled dataset", "Compiled datasets", "*.mmltk *.bin">{.mode = FileDialogMode::OpenFile}]] std::string compiled_path;
 MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select image", "Images", "*.png *.jpg *.jpeg *.bmp *.webp">{.mode = FileDialogMode::OpenFile}]] std::string single_image_path;
 MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select image directory", "Directories", "*">{.mode = FileDialogMode::OpenFolder}]] std::string image_directory;
 MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select video file", "Video files", "*.mp4 *.mkv *.mov *.avi *.webm *.m4v">{.mode = FileDialogMode::OpenFile}]] std::string video_file_path;
 bool recursive = false;
 MMLTK_MINIMUM(int, 0) int device_index = 0;
 MMLTK_MINIMUM(int, 1) int capture_width = 1920;
 MMLTK_MINIMUM(int, 1) int capture_height = 1080;
 MMLTK_MINIMUM(int, 1) int capture_fps = 120;
 MMLTK_MINIMUM(int, 1) int v4l2_buffer_count = 4;
 MMLTK_MINIMUM(int, 0) int crop_x = 0;
 MMLTK_MINIMUM(int, 0) int crop_y = 0;
 MMLTK_MINIMUM(int, 0) int crop_width = 0;
 MMLTK_MINIMUM(int, 0) int crop_height = 0;
 bool operator==(const SourceSelectionState&) const = default;
};
struct ResolvedVideoCrop {
 int x = 0;
 int y = 0;
 int width = 0;
 int height = 0;
};
enum class TrainExecutionTarget : std::uint8_t {
 Local = 0,
 Remote = 1,
};
enum class ExploreDetailScaleMode : std::uint8_t {
 Fast = 0,
 Neural = 1,
 Basic = 2,
};
enum class WorkspaceAspectRatio : std::uint8_t {
 Widescreen = 0,
 Portrait = 1,
 Standard = 2,
 Photo = 3,
 Square = 4,
 SixteenTen = 5,
};
inline constexpr std::string_view kDefaultModelPresetName = mmltk::backend::models::rfdetr::kPresetCatalog.front().preset_name;
inline constexpr int kDefaultModelResolution = static_cast<int>(mmltk::backend::models::rfdetr::kPresetCatalog.front().resolution);
inline constexpr int kMaxExploreGridColumns = 99;
struct WorkflowModelSelectionState {
 MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset)
  MMLTK_CATALOG(mmltk::backend::models::rfdetr::RfdetrPresetCatalog) std::string preset_name{std::string(kDefaultModelPresetName)};
 MMLTK_MINIMUM(int, 1) int model_resolution = kDefaultModelResolution;
 ModelSelectionSource model_source = ModelSelectionSource::Canonical;
 ModelArtifactInputKind model_input = ModelArtifactInputKind::None;
};
struct UiSettingsState {
 bool dark_mode = false;
 bool show_workspace_performance = false;
 MMLTK_MINIMUM(float, 0.85F) MMLTK_MAXIMUM(float, 1.75F) MMLTK_FINITE float ui_scale = 1.0f;
 MMLTK_MINIMUM(float, 10.0F) MMLTK_MAXIMUM(float, 32.0F) MMLTK_FINITE float font_size = 14.0f;
 MMLTK_MINIMUM(float, 9.0F) MMLTK_MAXIMUM(float, 28.0F) MMLTK_FINITE float secondary_font_size = 12.0f;
 MMLTK_MINIMUM(float, 9.0F) MMLTK_MAXIMUM(float, 28.0F) MMLTK_FINITE float mono_font_size = 12.0f;
 MMLTK_MINIMUM(float, 9.0F) MMLTK_MAXIMUM(float, 31.0F) MMLTK_FINITE float text_input_font_size = 13.0f;
 MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float crop_edge_hit_half_width = 8.0f;
 MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float crop_corner_hit_size = 20.0f;
 MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float crop_handle_radius = 6.0f;
 WorkspaceAspectRatio workspace_aspect_ratio = WorkspaceAspectRatio::Widescreen;
 MMLTK_MINIMUM(int, kMinAnnotationBrushRadius) MMLTK_MAXIMUM(int, kMaxAnnotationBrushRadius) int annotation_brush_radius = kDefaultAnnotationBrushRadius;
 MMLTK_MINIMUM(int, kMinAnnotationMaskCleanupRadius) MMLTK_MAXIMUM(int, kMaxAnnotationMaskCleanupRadius) int mask_cleanup_radius = kDefaultAnnotationMaskCleanupRadius;
};
struct ModelArtifactSelectionState {
 MMLTK_MAX_PATH_BYTES std::string class_layout_path{};
 MMLTK_MAX_PATH_BYTES std::string weights_path;
 MMLTK_MAX_PATH_BYTES std::string onnx_path;
 MMLTK_MAX_PATH_BYTES std::string tensorrt_path;
 // CLEANUP-IGNORE: The normalized artifact projection and stored workflow selection have different field ownership.
 MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset)
  MMLTK_CATALOG(mmltk::backend::models::rfdetr::RfdetrPresetCatalog) std::string preset_name{std::string(kDefaultModelPresetName)};
 MMLTK_MINIMUM(int, 1) int resolution = kDefaultModelResolution;
 ModelSelectionSource source = ModelSelectionSource::Canonical;
 ModelArtifactInputKind input = ModelArtifactInputKind::None;
};
struct TrainExecutionPaneState {
 TrainExecutionTarget execution_target = TrainExecutionTarget::Local;
 std::array<bool, 5> remote_family_enabled{{true, true, true, true, true}};
 MMLTK_MAX_NAME_BYTES std::string remote_container_image;
 MMLTK_MAX_PATH_BYTES std::string remote_launch_template;
};
struct TrainViewState : TrainExecutionPaneState {
 TrainViewState() {
  request.workers = 16;
  request.prefetch_factor = 3;
  request.progress_bar = true;
  request.lanes = 1;
  request.device_ids = {0};
  request.train_compiled_path = "./compiled/train.bin";
  request.val_compiled_path = "./compiled/val.bin";
  request.output_dir.clear();
  request.preset_name = kDefaultModelPresetName;
  request.resolution = kDefaultModelResolution;
  mmltk::backend::models::rfdetr::apply_preset_training_defaults(request, mmltk::backend::models::rfdetr::kPresetCatalog.front());
  request.gpu_augmentation.enabled = true;
 }
 mmltk::backend::models::rfdetr::TrainRequest request;
 ModelSelectionSource model_source = ModelSelectionSource::Canonical;
 ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
 MMLTK_MAX_PATH_BYTES[
  [= mmltk::controller::contracts::reflection::FileDialog<"Select dataset source", "Directories", "*">{.mode = mmltk::controller::contracts::FileDialogMode::OpenFolder}]] std::string
  dataset_source_dir = "./dataset";
 MMLTK_MAX_PATH_BYTES[
  [= mmltk::controller::contracts::reflection::FileDialog<"Select compiled dataset", "Directories", "*">{.mode = mmltk::controller::contracts::FileDialogMode::OpenFolder}]] std::string
  compiled_dataset_dir = "./compiled";
 WorkflowOutputSelection output{};
 bool use_compiled_directory_defaults = true;
 bool overwrite_compiled_dataset = false;
 bool compile_dimensions = false;
 mmltk::backend::imaging::resample::ImageResizeMode compile_resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
 mmltk::backend::imaging::resample::RgbResizeMethod compile_resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::Native;
 bool compile_perceptual_downscale = false;
 bool compile_benchmark_dataset_override = false;
 mmltk::backend::data::BenchmarkDatasetSelection benchmark_selection{};
 bool visualize_augmentation_in_explore = false;
};
struct ValidateViewState {
 ValidateViewState() {
  request.log_mode = mmltk::backend::models::rfdetr::ValidationLogMode::Quiet;
  request.report_json_path.clear();
  request.split = "val";
  request.preset_name = kDefaultModelPresetName;
  request.resolution = kDefaultModelResolution;
 }
 mmltk::backend::models::rfdetr::ValidateRequest request;
 WorkflowOutputSelection output{};
 ValidationDisplaySettings display{};
 ModelSelectionSource model_source = ModelSelectionSource::Canonical;
 ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
};
struct PredictViewState {
 bool show_keypoints = true, show_uncertainty = false;
 PredictionOutputSettings saving{};
 bool write_report_json = true;
 PredictViewState() {
  request.output_path.clear();
  request.batch_size = 1;
  request.threshold = 0.25F;
  request.preset_name = kDefaultModelPresetName;
  request.resolution = kDefaultModelResolution;
 }
 mmltk::backend::models::rfdetr::PredictRequest request;
 WorkflowOutputSelection output{};
 SourceSelectionState source;
 ModelSelectionSource model_source = ModelSelectionSource::Canonical;
 ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
};
struct LiveModelRequest : backend::models::rfdetr::ModelArtifactRequest, backend::models::rfdetr::DeviceExecutionConfig, backend::models::rfdetr::OptionalDeploymentRequest {};
struct LiveViewState {
 LiveViewState() {
  request.preset_name = kDefaultModelPresetName;
  request.resolution = kDefaultModelResolution;
 }
 LiveModelRequest request;
 backend::media::live::LiveSource source = backend::media::live::LiveSource::Screen;
 [[= reflection::PersistenceMetadata{}]] bool reuse_spatial_bindings = false;
 MMLTK_MAX_PATH_BYTES std::string video_device_path = "/dev/video0";
 ModelSelectionSource model_source = ModelSelectionSource::Canonical;
 ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
 backend::models::rfdetr::InferenceArtifactKind engine = backend::models::rfdetr::InferenceArtifactKind::TensorRt;
 backend::media::capture::SourceRate rate_cap{};
 bool enable_model = false;
 backend::media::live::LiveDisplaySettings display{};
 backend::imaging::VisualExtent capture_crop = backend::media::live::kDefaultLiveCrop;
 MMLTK_MAX_ITEMS(backend::ml::runtime::kMaximumAnalysisRegions) std::vector<backend::media::live::LiveCropPlacement> capture_regions = backend::media::live::kDefaultLiveCropPlacements;
 backend::media::live::LiveSampleSettings samples{};
 backend::media::live::LiveDetectionPolicy policy{};
};
struct AnnotateViewState : WorkflowModelSelectionState {
 AnnotateViewState() { source.kind = SourceKind::ImageFolder; }
 SourceSelectionState source;
 MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<"Select annotation weights", "Weights",
  "*.pt *.pth *.ckpt *.safetensors">{.mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string weights_path;
 MMLTK_MAX_PATH_BYTES[
  [= mmltk::controller::contracts::reflection::FileDialog<"Select annotation ONNX", "ONNX files", "*.onnx">{.mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string onnx_path;
 MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<"Select annotation engine", "TensorRT files",
  // CLEANUP-IGNORE: Each annotation artifact field
  // owns a distinct reflected dialog identity.
  "*.engine *.trt">{.mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string tensorrt_path;
 MMLTK_MAX_PATH_BYTES
 [[= mmltk::controller::contracts::reflection::FileDialog<"Select annotation output", "Directories", "*">{.mode = mmltk::controller::contracts::FileDialogMode::OpenFolder}]] std::string output_dir =
  "./annotated-scenes";
 MMLTK_MAX_NAME_BYTES std::string split = "train";
 MMLTK_MAX_NAME_BYTES std::string backend = "auto";
 MMLTK_MINIMUM(int, 0) int device_id = 0;
 MMLTK_MINIMUM(int, 1) int max_dets_per_image = 300;
 MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::UnitInterval) float threshold = 0.25f;
 bool allow_fp16 = true;
 bool full_frame = false;
 mmltk::backend::models::rfdetr::CompilationMode compile_mode = mmltk::backend::models::rfdetr::CompilationMode::kSelective;
};
// CLEANUP-IGNORE: Export owns distinct reflected artifact inputs that share the canonical path constraint.
struct ExportViewState : WorkflowModelSelectionState {
 ExportViewState() { model_input = ModelArtifactInputKind::Weights; }
 WorkflowOutputSelection output{};
 MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select class layout", "Class descriptors", "*.classes.json *.json">{.mode = FileDialogMode::OpenFile}]] std::string class_layout_path;
 MMLTK_MAX_PATH_BYTES std::string weights_path;
 MMLTK_MAX_PATH_BYTES std::string onnx_path;
 MMLTK_MINIMUM(int, 0) int device_id = 0;
 MMLTK_MINIMUM(int, 1) int opset_version = 19;
 backend::models::rfdetr::DeploymentBuild deployment;
 bool export_onnx = true;
 bool build_tensorrt = true;
 bool simplify = false;
};
struct ExploreViewState : mmltk::backend::data::DataLoadingOptions {
 ExploreViewState() {
  sample_classes.fill(true);
  overlay_classes.fill(true);
 }
 WorkflowOutputSelection output{};
 ExploreDatasetSource dataset_source = ExploreDatasetSource::Train;
 MMLTK_MAX_PATH_BYTES[
  [= mmltk::controller::contracts::reflection::FileDialog<"Select compiled dataset", "Compiled datasets", "*.mmltk *.bin">{.mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string
  custom_compiled_path;
 MMLTK_MINIMUM(int, 0) int device_id = 0;
 MMLTK_MINIMUM(int, 1) MMLTK_MAXIMUM(int, kMaxExploreGridColumns) int grid_width = 3;
 ExploreOrder order = ExploreOrder::Sequential;
 std::uint64_t shuffle_seed = 0U;
 bool require_boxes = false;
 bool require_masks = false;
 MMLTK_MAXIMUM(std::uint32_t, 10'000U) std::uint32_t min_instances = 0U;
 MMLTK_MAXIMUM(std::uint32_t, 10'000U) std::uint32_t max_instances = 10'000U;
 std::uint64_t min_compiled_index = 0U;
 std::uint64_t max_compiled_index = std::numeric_limits<std::uint64_t>::max();
 [[= reflection::PersistenceMetadata{}]] ExploreClassCatalogIdentity class_catalog_identity = 0U;
 std::array<bool, kExploreClassCapacity> sample_classes{};
 std::array<bool, kExploreClassCapacity> overlay_classes{};
 bool show_boxes = true;
 bool show_masks = true;
 bool show_keypoints = true;
 bool show_labels = true;
 bool show_original_dimensions = false;
 ExploreDetailScaleMode detail_scale_mode = ExploreDetailScaleMode::Basic;
};
template <typename State>
concept ModelArtifactSelectionView = requires(State& s) {
 s.model_source;
 s.model_input;
} && (requires(State& s) { s.request.weights_path; } || requires(State& s) { s.weights_path; });
template <typename State>
[[nodiscard]] decltype(auto) canonical_request_or_state(State& state) {
 if constexpr (requires { state.request; }) {
  return (state.request);
 } else {
  return (state);
 }
}
// Views expose whichever artifact slots their workflow accepts: train takes weights only,
// export adds ONNX, and the inference views add TensorRT on top.
template <ModelArtifactSelectionView State>
[[nodiscard]] inline ModelArtifactSelectionState model_artifacts(const State& s) {
 const auto path_text = [](const auto& path) {
  if constexpr (std::same_as<std::remove_cvref_t<decltype(path)>, std::filesystem::path>) {
   return path.string();
  } else {
   return std::string(path);
  }
 };
 const auto& source = canonical_request_or_state(s);
 const std::string& preset_name = [&]() -> const std::string& {
  if constexpr (requires { s.request; })
   return source.preset_name;
  else
   return s.preset_name;
 }();
 const int resolution = [&] {
  if constexpr (requires { s.request; })
   return static_cast<int>(source.resolution);
  else
   return s.model_resolution;
 }();
 ModelArtifactSelectionState artifact_state{
  .class_layout_path = {},
  .weights_path = path_text(source.weights_path),
  .onnx_path = {},
  .tensorrt_path = {},
  .preset_name = preset_name,
  .resolution = resolution,
  .source = s.model_source,
  .input = s.model_input
 };
 if constexpr (requires { source.class_layout_path; }) { artifact_state.class_layout_path = path_text(source.class_layout_path); }
 if constexpr (requires { source.onnx_path; }) { artifact_state.onnx_path = path_text(source.onnx_path); }
 if constexpr (requires { source.tensorrt_path; }) { artifact_state.tensorrt_path = path_text(source.tensorrt_path); }
 return artifact_state;
}
template <ModelArtifactSelectionView State>
inline void apply_model_artifacts(State& s, const ModelArtifactSelectionState& artifact_state) {
 auto& destination = canonical_request_or_state(s);
 destination.weights_path = artifact_state.weights_path;
 if constexpr (requires { destination.class_layout_path; }) { destination.class_layout_path = artifact_state.class_layout_path; }
 if constexpr (requires { s.request; }) {
  destination.preset_name = artifact_state.preset_name;
  destination.resolution = static_cast<decltype(destination.resolution)>(artifact_state.resolution);
 } else {
  s.preset_name = artifact_state.preset_name;
  s.model_resolution = artifact_state.resolution;
 }
 s.model_source = artifact_state.source;
 s.model_input = artifact_state.input;
 if constexpr (requires { destination.onnx_path; }) { destination.onnx_path = artifact_state.onnx_path; }
 if constexpr (requires { destination.tensorrt_path; }) { destination.tensorrt_path = artifact_state.tensorrt_path; }
}
// CLEANUP-IGNORE: The view-state reflection inventory is authoritative declarative schema, not executable duplication.
MMLTK_REFLECT_FIELDS(SourceSelectionState)
// CLEANUP-IGNORE: ResolvedVideoCrop remains a separately named reflected settings type.
MMLTK_REFLECT_FIELDS(ResolvedVideoCrop)
MMLTK_REFLECT_FIELDS(WorkflowModelSelectionState)
MMLTK_REFLECT_FIELDS(UiSettingsState)
MMLTK_REFLECT_FIELDS(ModelArtifactSelectionState)
MMLTK_REFLECT_FIELDS(TrainExecutionPaneState)
MMLTK_REFLECT_FIELDS(TrainViewState)
MMLTK_REFLECT_FIELDS(ValidateViewState)
MMLTK_REFLECT_FIELDS(PredictViewState)
MMLTK_REFLECT_FIELDS(LiveModelRequest)
MMLTK_REFLECT_FIELDS(LiveViewState)
MMLTK_REFLECT_FIELDS(AnnotateViewState)
MMLTK_REFLECT_FIELDS(ExportViewState)
MMLTK_REFLECT_FIELDS(ExploreViewState)
MMLTK_REFLECT_ENUM(SourceKind)
MMLTK_REFLECT_ENUM(TrainExecutionTarget)
MMLTK_REFLECT_ENUM(ExploreDetailScaleMode)
MMLTK_REFLECT_ENUM(WorkspaceAspectRatio)
struct ExploreSettingsProjection final : mmltk::frameworks::reflection::StaticMemberRelation<
                                          // CLEANUP-IGNORE: Each relation entry identifies a different persisted field and destination; generic
                                          // projection already owns the repeated machinery.
                                          ExploreViewState, ExploreFilterUpdate, 12U,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::require_boxes>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::require_boxes>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::require_masks>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::require_masks>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::min_instances>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::minimum_instances>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::max_instances>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::maximum_instances>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::min_compiled_index>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::minimum_compiled_index>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::max_compiled_index>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::maximum_compiled_index>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::order>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::order>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::shuffle_seed>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::filter, &ExploreFilter::shuffle_seed>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::show_boxes>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::overlay, &ExploreOverlay::show_boxes>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::show_masks>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::overlay, &ExploreOverlay::show_masks>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::show_keypoints>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::overlay, &ExploreOverlay::show_keypoints>>,
                                          mmltk::frameworks::reflection::MemberRelationEntry<mmltk::frameworks::reflection::member_path<&ExploreViewState::show_labels>,
                                           mmltk::frameworks::reflection::member_path<&ExploreFilterUpdate::overlay, &ExploreOverlay::show_labels>>> {
 template <class Visitor>
 static constexpr void Visit(Visitor&& visitor) {
  VisitMembers([&]<class Entry>() { visitor.template operator()<Entry::source, Entry::destination>(); });
 }
};
[[nodiscard]] consteval bool explore_settings_projection_is_complete() {
 using namespace mmltk::frameworks::reflection;
 return ExploreSettingsProjection::valid();
}
static_assert(explore_settings_projection_is_complete(), "Explore settings projection must cover every required unique typed source and destination member");
}  // namespace mmltk::controller::contracts
