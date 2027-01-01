#pragma once
#include "backend/data/compiler/compile_output_options.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "prediction_output.h"
#include "source_selection.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/capture/capture_selection.h"
#include "backend/media/live/live_display_settings.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/media/capture/source_rate.h"
#include "backend/data/benchmark/benchmark_dataset_options.h"
#include "backend/data/loading/data_loading_options.h"
#include <array>
#include <algorithm>
#include "common/types/container_utils.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/imaging/visual_geometry.h"
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "backend/models/catalog/artifacts.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "explore_filter.h"
#include "validation_display.h"
#include "controller/contracts/workspace/annotation_limits.h"
#include "controller/contracts/model/model_selection_types.h"
#include "controller/contracts/provider_family.h"
#include "workflows.h"
#include "workflow_output.h"

namespace mmltk::controller::contracts {
/// Effective rectangular region within a video frame in pixel coordinates.
struct ResolvedVideoCrop {
  /// Horizontal position of the crop's left edge.
  int x = 0;
  /// Vertical position of the crop's top edge.
  int y = 0;
  /// Number of source pixels across the resolved region.
  int width = 0;
  /// Number of source rows in the resolved region.
  int height = 0;
};
/// Where the training workload is intended to run.
enum class TrainExecutionTarget : std::uint8_t {
  /// Use resources on the application host.
  Local = 0,
  /// Use a provider-managed training instance.
  Remote = 1,
};
/// Saved scaling preference for an enlarged Explore image.
enum class ExploreDetailScaleMode : std::uint8_t {
  /// Prefer a low-cost resize for quick inspection.
  Fast = 0,
  /// Request model-based enlargement for detail inspection.
  Neural = 1,
  /// Use ordinary image scaling for the detail view.
  Basic = 2,
};
/// Preferred workspace proportions expressed as width to height.
enum class WorkspaceAspectRatio : std::uint8_t {
  /// Lay out the workspace at 16:9.
  Widescreen = 0,
  /// Use a vertical 9:16 presentation.
  Portrait = 1,
  /// Use the traditional 4:3 display shape.
  Standard = 2,
  /// Fit a photographic 3:2 frame.
  Photo = 3,
  /// Give the workspace equal width and height.
  Square = 4,
  /// Use a 16:10 display shape.
  SixteenTen = 5,
};
/// Preset name borrowed from the first model catalog entry.
inline constexpr std::string_view kDefaultModelPresetName =
    mmltk::backend::models::rfdetr::kPresetCatalog.front().preset_name;
/// Default model input size in pixels from the first catalog entry.
inline constexpr int kDefaultModelResolution =
    static_cast<int>(mmltk::backend::models::rfdetr::kPresetCatalog.front().resolution);
/// Upper bound on gallery columns accepted by the settings editor.
inline constexpr int kMaxExploreGridColumns = 99;

/// Shared editable model choice for views storing selection directly.
struct WorkflowModelSelectionState {
  /// Catalog preset determining the model configuration.
  MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset)
      MMLTK_CATALOG(mmltk::backend::models::rfdetr::RfdetrPresetCatalog) std::string preset_name{
        std::string(kDefaultModelPresetName)};
  /// Positive model input size in pixels.
  MMLTK_MINIMUM(int, 1) int model_resolution = kDefaultModelResolution;
  /// Choose managed preset weights or a user-supplied model file.
  ModelSelectionSource model_source = ModelSelectionSource::Canonical;
  /// Format of the chosen input, initially unselected.
  ModelArtifactInputKind model_input = ModelArtifactInputKind::None;
};

/// Application display, typography and interaction preferences.
struct UiSettingsState {
  /// Use the dark interface palette.
  bool dark_mode = true;
  /// Show performance information in the workspace.
  bool show_workspace_performance = false;
  /// Allow contextual hints on hover.
  bool show_tooltips = true;
  /// Nonnegative wait in milliseconds before showing a hint.
  MMLTK_MINIMUM(int, 0) int tooltip_delay_ms = 1000;
  /// Finite interface scale multiplier from 0.85 through 1.75.
  MMLTK_MINIMUM(float, 0.85F) MMLTK_MAXIMUM(float, 1.75F) MMLTK_FINITE float ui_scale = 1.0f;
  /// Primary text size in logical pixels, from 10 through 32.
  MMLTK_MINIMUM(float, 10.0F) MMLTK_MAXIMUM(float, 32.0F) MMLTK_FINITE float font_size = 14.0f;
  /// Secondary text size in logical pixels, from 9 through 28.
  MMLTK_MINIMUM(float, 9.0F)
  MMLTK_MAXIMUM(float, 28.0F) MMLTK_FINITE float secondary_font_size = 12.0f;
  /// Monospaced text size in logical pixels, from 9 through 28.
  MMLTK_MINIMUM(float, 9.0F) MMLTK_MAXIMUM(float, 28.0F) MMLTK_FINITE float mono_font_size = 12.0f;
  /// Input control text size in logical pixels, from 9 through 31.
  MMLTK_MINIMUM(float, 9.0F)
  MMLTK_MAXIMUM(float, 31.0F) MMLTK_FINITE float text_input_font_size = 13.0f;
  /// Nonnegative hit tolerance on either side of a crop edge.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float crop_edge_hit_half_width = 8.0f;
  /// Nonnegative size of the interactive region at each crop corner.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float crop_corner_hit_size = 20.0f;
  /// Nonnegative radius used to draw crop handles.
  MMLTK_MINIMUM(float, 0.0F) MMLTK_FINITE float crop_handle_radius = 6.0f;
  /// Proportions used to derive workspace height from available width.
  WorkspaceAspectRatio workspace_aspect_ratio = WorkspaceAspectRatio::Widescreen;
  /// Annotation brush radius from 1 through 128 pixels.
  MMLTK_MINIMUM(int, kMinAnnotationBrushRadius)
  MMLTK_MAXIMUM(int, kMaxAnnotationBrushRadius)
  int annotation_brush_radius = kDefaultAnnotationBrushRadius;
  /// Mask cleanup radius from 1 through 32 pixels.
  MMLTK_MINIMUM(int, kMinAnnotationMaskCleanupRadius)
  MMLTK_MAXIMUM(int, kMaxAnnotationMaskCleanupRadius)
  int mask_cleanup_radius = kDefaultAnnotationMaskCleanupRadius;
  /// Bounded identifier of the selected workspace layout.
  MMLTK_MAX_NAME_BYTES std::string layout_key{};
};

/// Common model draft carrying selection and file slots across different workflow storage layouts.
struct ModelArtifactSelectionState {
  /// Optional path describing the model's class indexing.
  MMLTK_MAX_PATH_BYTES std::string class_layout_path{};
  /// Stored path for a weights or checkpoint input.
  MMLTK_MAX_PATH_BYTES std::string weights_path;
  /// Stored path for an interchange model.
  MMLTK_MAX_PATH_BYTES std::string onnx_path;
  /// Stored path for a compiled TensorRT engine.
  MMLTK_MAX_PATH_BYTES std::string tensorrt_path;
  // CLEANUP-IGNORE: The normalized artifact projection and stored workflow selection have different field ownership.
  /// Model catalog name used to interpret the selected artifact.
  MMLTK_MAX_NAME_BYTES MMLTK_PRESENTATION(mmltk::frameworks::reflection::PresentationKind::Preset)
      MMLTK_CATALOG(mmltk::backend::models::rfdetr::RfdetrPresetCatalog) std::string preset_name{
        std::string(kDefaultModelPresetName)};
  /// Positive input resolution in pixels associated with the selection.
  MMLTK_MINIMUM(int, 1) int resolution = kDefaultModelResolution;
  /// Origin policy for resolving the model.
  ModelSelectionSource source = ModelSelectionSource::Canonical;
  /// Format selecting which stored file path applies.
  ModelArtifactInputKind input = ModelArtifactInputKind::None;
};

/// Training destination and provider preferences retained alongside the training request.
struct TrainExecutionPaneState {
  /// Choose local execution or provisioning through a remote provider.
  TrainExecutionTarget execution_target = TrainExecutionTarget::Local;
  /// Enable offers by persisted GPU family ordinal, initially allowing all families.
  std::array<bool, kProviderFamilyCapacity> remote_family_enabled = [] {
    std::array<bool, kProviderFamilyCapacity> enabled{};
    enabled.fill(true);
    return enabled;
  }();
  /// Container image requested when creating a remote instance.
  MMLTK_MAX_NAME_BYTES std::string remote_container_image;
  /// Optional launch template forwarded to the provider.
  MMLTK_MAX_PATH_BYTES std::string remote_launch_template;
};

/// Editable training request with dataset compilation controls and model and output choices.
struct TrainViewState : TrainExecutionPaneState {
  /// Optional profile key linking training defaults and dataset directories.
  MMLTK_MAX_BYTES(backend::models::rfdetr::kLearningProfileKeyBytes)
  std::string learning_profile{};

  /// Initialize a single-device request with catalog defaults, linked splits and GPU augmentation
  /// enabled.
  TrainViewState() {
    request.workers = 16;
    request.prefetch_factor = 3;
    request.progress_bar = true;
    request.lanes = 1;
    request.device_ids = {0};
    apply_compiled_directory_defaults();
    request.output_dir.clear();
    request.preset_name = kDefaultModelPresetName;
    request.resolution = kDefaultModelResolution;
    mmltk::backend::models::rfdetr::apply_preset_training_defaults(
        request, mmltk::backend::models::rfdetr::kPresetCatalog.front());
    request.gpu_augmentation.enabled = true;
  }

  /// Native training inputs used to materialize a run.
  mmltk::backend::models::rfdetr::TrainRequest request;
  /// Choose managed preset weights or custom training input.
  ModelSelectionSource model_source = ModelSelectionSource::Canonical;
  /// Training artifact format, initialized to weights.
  ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
  /// Source directory from which to compile a dataset.
  MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<
      "Select dataset source", "Directories", "*">{
    .mode = mmltk::controller::contracts::FileDialogMode::OpenFolder}]] std::string
      dataset_source_dir = "./dataset";
  /// Base directory for compiled splits and their linked paths.
  MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<
      "Select compiled dataset", "Directories", "*">{
    .mode = mmltk::controller::contracts::FileDialogMode::OpenFolder}]] std::string
      compiled_dataset_dir = "./compiled";
  /// Automatic or manually chosen destination for training results.
  WorkflowOutputSelection output{};

  /// Resolve the training output directory from the current output policy.
  [[nodiscard]] std::filesystem::path output_root() const {
    return workflow_output_root(output, FeatureId::Train);
  }

  /// Remember whether the user explicitly changed the epoch count after selecting custom weights.
  [[= reflection::PersistenceMetadata{}]] bool resume_epochs_edited = false;
  /// Keep training and validation paths linked to the compiled directory.
  bool use_compiled_directory_defaults = true;

  /// Derive the train.bin path beneath the configured compiled directory.
  [[nodiscard]] std::filesystem::path linked_train_path() const {
    return std::filesystem::path{compiled_dataset_dir} / "train.bin";
  }

  /// Derive the val.bin path beneath the configured compiled directory.
  [[nodiscard]] std::filesystem::path linked_validation_path() const {
    return std::filesystem::path{compiled_dataset_dir} / "val.bin";
  }

  /// Refresh both derived split paths only while directory linking is enabled.
  void apply_compiled_directory_defaults() {
    if (!use_compiled_directory_defaults)
      return;
    request.train_compiled_path = linked_train_path();
    request.val_compiled_path = linked_validation_path();
  }

  /// Allow recompilation to replace existing dataset output.
  bool overwrite_compiled_dataset = false;
  /// Expose dimension controls for dataset compilation.
  bool compile_dimensions = false;
  /// Policy for fitting source images to the requested compile dimensions.
  mmltk::backend::imaging::resample::ImageResizeMode compile_resize_mode =
      mmltk::backend::imaging::resample::kDefaultResizeMode;
  /// RGB resampling method used during dataset compilation.
  mmltk::backend::imaging::resample::RgbResizeMethod compile_resize_method =
      mmltk::backend::imaging::resample::kDefaultResizeMethod;
  /// Request perceptual filtering when compilation reduces image dimensions.
  bool compile_perceptual_downscale =
      mmltk::backend::imaging::resample::kDefaultPerceptualDownscale;
  /// Select explicit benchmark inputs for dataset compilation.
  bool compile_benchmark_dataset_override = false;
  /// Benchmark dataset and validation variant used by the override.
  mmltk::backend::data::BenchmarkDatasetSelection benchmark_selection{};
  /// Storage format and backend choices for compiled output.
  mmltk::backend::data::CompileOutputOptions compile_output{};
  /// Request augmentation previews while browsing training data.
  bool visualize_augmentation_in_explore = false;
};

/// Evaluation request together with model selection, display and output preferences.
struct ValidateViewState {
  /// Start with quiet validation of the val split and the default model preset.
  ValidateViewState() {
    request.log_mode = mmltk::backend::models::rfdetr::ValidationLogMode::Quiet;
    request.report_json_path.clear();
    request.split = "val";
    request.preset_name = kDefaultModelPresetName;
    request.resolution = kDefaultModelResolution;
  }

  /// Native evaluation inputs used to prepare validation.
  mmltk::backend::models::rfdetr::ValidateRequest request;
  /// Policy for choosing the validation run directory.
  WorkflowOutputSelection output{};
  /// Confidence cutoff used when displaying evaluation samples.
  ValidationDisplaySettings display{};
  /// Choose preset weights or a custom evaluation model.
  ModelSelectionSource model_source = ModelSelectionSource::Canonical;
  /// Artifact format selected for evaluation.
  ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
};

/// Fixed number of inputs per GUI prediction batch.
inline constexpr std::size_t kGuiPredictionBatchSize = 1U;

/// Prediction source and model draft with execution, preview and saving preferences.
struct PredictViewState {
  /// Include predicted landmarks in the display.
  bool show_keypoints = true;
  /// Include available confidence uncertainty in the preview.
  bool show_uncertainty = false;
  /// Source-specific sampling and video output policy.
  PredictionOutputSettings saving{};
  /// Request a JSON report with prediction results.
  bool write_report_json = true;

  /// Set the GUI batch size, default confidence threshold and initial model configuration.
  PredictViewState() {
    request.output_path.clear();
    request.batch_size = kGuiPredictionBatchSize;
    request.threshold = 0.25F;
    request.preset_name = kDefaultModelPresetName;
    request.resolution = kDefaultModelResolution;
  }

  /// Native inference settings completed from the selected source at launch.
  mmltk::backend::models::rfdetr::PredictRequest request;
  /// Destination policy for prediction artifacts.
  WorkflowOutputSelection output{};
  /// Input selection kept separately from the executable prediction request.
  SourceSelectionState source;
  /// Choose managed weights or an explicit inference file.
  ModelSelectionSource model_source = ModelSelectionSource::Canonical;
  /// Artifact format to load for prediction.
  ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
};

/// Per-model artifact, device and optional deployment inputs for live inference.
struct LiveModelRequest : backend::models::rfdetr::ModelArtifactRequest,
                          backend::models::rfdetr::DeviceExecutionConfig,
                          backend::models::rfdetr::OptionalDeploymentRequest {};

/// One independently selectable model in a shared live capture session.
struct LiveModelSlot {
  /// Create the primary slot using the segmentation nano preset.
  LiveModelSlot()
      : LiveModelSlot(0, *backend::models::rfdetr::find_preset_catalog_entry("rf-detr-seg-nano")) {}

  /// Copy the supplied preset name and resolution into the numbered slot.
  LiveModelSlot(std::uint32_t id, const backend::models::rfdetr::PresetCatalogEntry& preset)
      : slot(id) {
    request.preset_name = preset.preset_name;
    request.resolution = static_cast<int>(preset.resolution);
  }

  /// Persistent zero-based identity retained when changing which model is editable.
  [[= reflection::PersistenceMetadata{}]] MMLTK_MAXIMUM(std::uint32_t,
                                                        backend::media::live::kLiveModelSlots -
                                                            1) std::uint32_t slot{};
  /// Model file and execution choices specific to this slot.
  LiveModelRequest request;
  /// Select a catalog model or a custom live artifact.
  ModelSelectionSource model_source = ModelSelectionSource::Canonical;
  /// Format used to resolve the slot's model input.
  ModelArtifactInputKind model_input = ModelArtifactInputKind::Weights;
  /// Runtime family requested for live inference, defaulting to TensorRT.
  backend::models::rfdetr::InferenceArtifactKind engine =
      backend::models::rfdetr::InferenceArtifactKind::TensorRt;
};

/// Expose the edited model at stable settings paths while sharing capture and the compute device
/// across slots.
struct LiveViewState : LiveModelSlot {
  /// Other configured models, excluding the slot currently exposed for editing.
  MMLTK_MAX_ITEMS(backend::media::live::kLiveModelSlots - 1)
  std::vector<LiveModelSlot> other_models{};

  /// Borrow the matching slot or return null when absent. Slot edits can invalidate the pointer.
  [[nodiscard]] const LiveModelSlot* model_at(std::uint32_t id) const noexcept {
    if (slot == id)
      return this;
    return mmltk::common::find_by_member(other_models, id, &LiveModelSlot::slot);
  }

  /// Sparse index of borrowed models valid until the next slot edit or move.
  using ModelSlots = std::array<const LiveModelSlot*, backend::media::live::kLiveModelSlots>;

  /// Index occupied models by slot. Reject duplicate or invalid positions and a missing primary
  /// model.
  [[nodiscard]] std::optional<ModelSlots> model_slots() const& noexcept {
    ModelSlots slots{};
    if (slot >= slots.size())
      return std::nullopt;
    slots[slot] = this;
    for (const auto& model : other_models) {
      if (model.slot >= slots.size() || slots[model.slot])
        return std::nullopt;
      slots[model.slot] = &model;
    }
    if (!slots[0])
      return std::nullopt;
    return slots;
  }

  /// Prevent obtaining borrowed model pointers from a temporary live view.
  std::optional<ModelSlots> model_slots() const&& = delete;

  /// Copy the edited model's device ordinal to every other configured slot.
  void share_device() noexcept {
    for (auto& model : other_models)
      model.request.device_id = request.device_id;
  }

  /// Capture origin for the live session, initially the desktop.
  backend::media::live::LiveSource source = backend::media::live::LiveSource::Screen;
  /// Whether saved geometry may be rebound to a matching capture configuration.
  [[= reflection::PersistenceMetadata{}]] bool reuse_spatial_bindings = false;
  /// Video device node used for camera input.
  MMLTK_MAX_PATH_BYTES std::string video_device_path = "/dev/video0";
  /// Ordered transport preferences for acquiring frames.
  backend::media::capture::CaptureSelection capture_transport{};
  /// Requested frame rate limit in frames per second. A zero numerator disables the cap.
  backend::media::capture::SourceRate rate_cap{};
  /// Enable model inference on captured images.
  bool enable_model = false;
  /// Live visualization and overlay preferences.
  backend::media::live::LiveDisplaySettings display{};
  /// Requested capture extent in pixels.
  backend::imaging::VisualExtent capture_crop = backend::media::live::kDefaultLiveCrop;
  /// Bounded analysis regions with routes to configured model slots.
  MMLTK_MAX_ITEMS(backend::ml::runtime::kMaximumAnalysisRegions)
  std::vector<backend::media::live::LiveCropPlacement> capture_regions{};
  /// Output and region selection for saving live samples.
  backend::media::live::LiveSampleSettings samples{};
  /// Class, region and layer rules applied to live detections.
  backend::media::live::LiveDetectionPolicy policy{};
};

/// Annotation inputs, assisted detection and output preferences.
struct AnnotateViewState : WorkflowModelSelectionState {
  /// Optional learning profile determining annotation model defaults and output location.
  MMLTK_MAX_BYTES(backend::models::rfdetr::kLearningProfileKeyBytes)
  std::string learning_profile{};

  /// Start annotation in image-directory mode.
  AnnotateViewState() { source.kind = SourceKind::ImageFolder; }

  /// Source frames or images to edit.
  SourceSelectionState source;
  /// Custom model weights available for assisted annotation.
  MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<
      "Select annotation weights", "Weights", "*.pt *.pth *.ckpt *.safetensors">{
    .mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string weights_path;
  /// ONNX model available to the annotation backend.
  MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<
      "Select annotation ONNX", "ONNX files", "*.onnx">{
    .mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string onnx_path;
  /// Prebuilt TensorRT engine for annotation inference.
  MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<
      "Select annotation engine", "TensorRT files",
      // CLEANUP-IGNORE: Each annotation artifact field
      // owns a distinct reflected dialog identity.
      "*.engine *.trt">{
    .mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string tensorrt_path;
  /// Directory receiving annotated scenes.
  MMLTK_MAX_PATH_BYTES
  [[= mmltk::controller::contracts::reflection::FileDialog<"Select annotation output",
                                                           "Directories", "*">{
    .mode = mmltk::controller::contracts::FileDialogMode::OpenFolder}]] std::string output_dir =
      "./annotated-scenes";
  /// Dataset split assigned to saved annotations, initially train.
  MMLTK_MAX_NAME_BYTES std::string split = "train";
  /// Requested detection backend, allowing automatic selection.
  MMLTK_MAX_NAME_BYTES std::string backend = "auto";
  /// Nonnegative GPU ordinal for annotation work.
  MMLTK_MINIMUM(int, 0) int device_id = 0;
  /// Positive ceiling on detections returned for each image.
  MMLTK_MINIMUM(int, 1) int max_dets_per_image = 300;
  /// Minimum accepted detection score on the inclusive zero-to-one scale.
  MMLTK_UNIT_FLOAT MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::UnitInterval) float threshold = 0.25f;
  /// Permit half-precision execution when supported.
  bool allow_fp16 = true;
  /// Request annotation of the entire source frame.
  bool full_frame = false;
  /// Model compilation policy for assisted inference.
  mmltk::backend::models::rfdetr::CompilationMode compile_mode =
      mmltk::backend::models::rfdetr::CompilationMode::kSelective;
};

// CLEANUP-IGNORE: Export owns distinct reflected artifact inputs that share the canonical path constraint.
/// Model conversion inputs and desired export products.
struct ExportViewState : WorkflowModelSelectionState {
  /// Start with a weights file as the conversion input.
  ExportViewState() { model_input = ModelArtifactInputKind::Weights; }

  /// Directory selection for exported artifacts.
  WorkflowOutputSelection output{};
  /// Optional class descriptor accompanying the selected model.
  MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select class layout", "Class descriptors",
                                                 "*.classes.json *.json">{
    .mode = FileDialogMode::OpenFile}]] std::string class_layout_path;
  /// Input checkpoint for exporting a model.
  MMLTK_MAX_PATH_BYTES std::string weights_path;
  /// Input graph for conversion from an existing ONNX artifact.
  MMLTK_MAX_PATH_BYTES std::string onnx_path;
  /// Nonnegative GPU ordinal for deployment work.
  MMLTK_MINIMUM(int, 0) int device_id = 0;
  /// Positive operator set version requested for ONNX export.
  MMLTK_MINIMUM(int, 1) int opset_version = 19;
  /// Precision and calibration options used for deployment.
  backend::models::rfdetr::DeploymentBuild deployment;
  /// Request generation of an ONNX graph.
  bool export_onnx = true;
  /// Request compilation of a TensorRT engine.
  bool build_tensorrt = true;
  /// Request simplification of the exported graph.
  bool simplify = false;
};

/// Persisted gallery loading, filtering and visualization choices.
struct ExploreViewState : mmltk::backend::data::DataLoadingOptions {
  /// Enable every class for sample selection and overlay rendering initially.
  ExploreViewState() {
    sample_classes.fill(true);
    overlay_classes.fill(true);
  }

  /// Destination policy for outputs created while exploring data.
  WorkflowOutputSelection output{};
  /// Training split, test split, validation split or custom gallery input.
  ExploreDatasetSource dataset_source = ExploreDatasetSource::Train;
  /// Path used when browsing a separately selected compiled dataset.
  MMLTK_MAX_PATH_BYTES[[= mmltk::controller::contracts::reflection::FileDialog<
      "Select compiled dataset", "Compiled datasets", "*.mmltk *.bin">{
    .mode = mmltk::controller::contracts::FileDialogMode::OpenFile}]] std::string
      custom_compiled_path;
  /// Nonnegative GPU ordinal for browsing dataset images.
  MMLTK_MINIMUM(int, 0) int device_id = 0;
  /// Gallery columns per row, from one through 99.
  MMLTK_MINIMUM(int, 1) MMLTK_MAXIMUM(int, kMaxExploreGridColumns) int grid_width = 3;
  /// Sequential or seeded shuffled gallery traversal.
  ExploreOrder order = ExploreOrder::Sequential;
  /// Seed retained to reproduce a shuffled gallery.
  std::uint64_t shuffle_seed = 0U;
  /// Restrict gallery membership to images with bounding boxes.
  bool require_boxes = false;
  /// Require segmentation masks for gallery membership.
  bool require_masks = false;
  /// Inclusive minimum instance count, at most 10,000.
  MMLTK_MAXIMUM(std::uint32_t, 10'000U) std::uint32_t min_instances = 0U;
  /// Inclusive maximum instance count, at most 10,000 and at least the minimum.
  MMLTK_MAXIMUM(std::uint32_t, 10'000U) std::uint32_t max_instances = 10'000U;
  /// First eligible compiled image index.
  std::uint64_t min_compiled_index = 0U;
  /// Use an inclusive final compiled index. The maximum unsigned 64-bit value keeps the range open.
  std::uint64_t max_compiled_index = std::numeric_limits<std::uint64_t>::max();
  /// Fingerprint tying saved class flags to a particular ordered label catalog.
  [[= reflection::PersistenceMetadata{}]] ExploreClassCatalogIdentity class_catalog_identity = 0U;
  /// Per-class flags used when choosing samples for the gallery.
  std::array<bool, kExploreClassCapacity> sample_classes{};
  /// Independent per-class flags controlling annotations drawn on samples.
  std::array<bool, kExploreClassCapacity> overlay_classes{};
  /// Show object rectangles on gallery images.
  bool show_boxes = true;
  /// Show segmentation masks on gallery images.
  bool show_masks = true;
  /// Show annotated landmarks in the gallery.
  bool show_keypoints = true;
  /// Display local class captions.
  bool show_labels = true;
  /// Include original image dimensions in the presentation.
  bool show_original_dimensions = false;
  /// Preferred resizing method for the selected detail image.
  ExploreDetailScaleMode detail_scale_mode = ExploreDetailScaleMode::Basic;
};

/// Identify execution request roots and training selectors that derive their inputs. Output
/// controls remain independently editable.
template <auto Member>
[[nodiscard]] consteval bool execution_edit_member() {
  constexpr auto member = std::meta::reflect_constant(Member);
  return member == std::meta::reflect_constant(&TrainViewState::request) ||
         member == std::meta::reflect_constant(&ValidateViewState::request) ||
         member == std::meta::reflect_constant(&PredictViewState::request) ||
         member == std::meta::reflect_constant(&TrainViewState::model_source) ||
         member == std::meta::reflect_constant(&TrainViewState::model_input) ||
         member == std::meta::reflect_constant(&TrainViewState::compiled_dataset_dir) ||
         member == std::meta::reflect_constant(&TrainViewState::use_compiled_directory_defaults) ||
         member == std::meta::reflect_constant(&TrainViewState::learning_profile);
}

/// Require model origin and input selectors plus a direct or nested weights path.
template <typename State>
concept ModelArtifactSelectionView = requires(State& s) {
  s.model_source;
  s.model_input;
} && (requires(State& s) { s.request.weights_path; } || requires(State& s) { s.weights_path; });

/// Borrow the nested request when available, otherwise the supplied view itself.
template <typename State>
[[nodiscard]] decltype(auto) canonical_request_or_state(State& state) {
  if constexpr (requires { state.request; }) {
    return (state.request);
  } else {
    return (state);
  }
}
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
MMLTK_REFLECT_FIELDS(LiveModelSlot)
MMLTK_REFLECT_FIELDS(LiveViewState)
MMLTK_REFLECT_FIELDS(AnnotateViewState)
MMLTK_REFLECT_FIELDS(ExportViewState)
MMLTK_REFLECT_FIELDS(ExploreViewState)
MMLTK_REFLECT_ENUM(TrainExecutionTarget)
MMLTK_REFLECT_ENUM(ExploreDetailScaleMode)
MMLTK_REFLECT_ENUM(WorkspaceAspectRatio)

/// Resolve the matching input category from an inference artifact name during compilation.
[[nodiscard]] consteval ModelArtifactInputKind model_input_kind(
    backend::models::rfdetr::InferenceArtifactKind kind) {
  return frameworks::reflection::try_enum_from_name<ModelArtifactInputKind>(
             frameworks::reflection::enum_name(kind))
      .value();
}

static_assert([] consteval {
  constexpr auto kinds = frameworks::reflection::enum_entries<ModelArtifactInputKind>();
  if (kinds.size() != backend::models::rfdetr::kInferenceInputs.size() + 1U)
    return false;
  for (const auto kind : kinds) {
    std::size_t count = 0;
    for (const auto input : backend::models::rfdetr::kInferenceInputs)
      if (model_input_kind(input.kind) == kind.value)
        ++count;
    if (count != (kind.value == ModelArtifactInputKind::None ? 0U : 1U))
      return false;
  }
  return true;
}());

/// Visit supported slots with their matching selection members, including inactive model paths.
template <class State, class Visitor>
  requires(ModelArtifactSelectionView<State> || std::same_as<State, ModelArtifactSelectionState>)
constexpr void visit_model_inputs(Visitor&& visitor) {
  /// Concrete request or view containing the stored artifact files.
  using Storage = std::remove_cvref_t<decltype(canonical_request_or_state(std::declval<State&>()))>;
  backend::models::rfdetr::visit_inference_inputs([&]<auto Kind, auto Path>() {
    /// Same-named text destination in the common selection record.
    using Selection =
        frameworks::reflection::matching_record_field_t<ModelArtifactSelectionState, Path>;
    /// Storage member matching this format, or void for unsupported inputs.
    using Field = frameworks::reflection::matching_record_field_t<Storage, Path>;
    static_assert(std::same_as<typename Selection::member_type, std::string>);
    if constexpr (!std::is_void_v<Field>)
      visitor.template operator()<model_input_kind(Kind), Selection::pointer, Field::pointer>();
  });
}

/// Clear every supported artifact path except the optionally retained format.
template <class State>
void clear_model_inputs(State& state, ModelArtifactInputKind keep = ModelArtifactInputKind::None) {
  auto& storage = canonical_request_or_state(state);
  visit_model_inputs<State>([&]<ModelArtifactInputKind Kind, auto, auto Slot>() {
    if (Kind != keep)
      (storage.*Slot).clear();
  });
}

/// Pair stored and projected model fields by reference for reading or writing.
template <ModelArtifactSelectionView State, class Selection, class Visitor>
constexpr void visit_model_artifacts(State& state, Selection& selection, Visitor&& visit) {
  auto& storage = canonical_request_or_state(state);
  visit(state.model_source, selection.source);
  visit(state.model_input, selection.input);
  visit(storage.preset_name, selection.preset_name);
  if constexpr (requires { state.request; })
    visit(storage.resolution, selection.resolution);
  else
    visit(storage.model_resolution, selection.resolution);
  /// Matching optional class layout member in the workflow's storage type.
  using Layout = frameworks::reflection::matching_record_field_t<
      std::remove_cvref_t<decltype(storage)>, &ModelArtifactSelectionState::class_layout_path>;
  if constexpr (!std::is_void_v<Layout>)
    visit(storage.*Layout::pointer, selection.class_layout_path);
  visit_model_inputs<State>([&]<ModelArtifactInputKind, auto Member, auto Slot>() {
    visit(storage.*Slot, selection.*Member);
  });
}

/// Copy a workflow's model choice and supported paths into an independent draft.
template <ModelArtifactSelectionView State>
[[nodiscard]] inline ModelArtifactSelectionState model_artifacts(const State& state) {
  ModelArtifactSelectionState result;
  visit_model_artifacts(state, result, []<class Source>(const Source& stored, auto& value) {
    if constexpr (std::same_as<Source, std::filesystem::path>)
      value = stored.native();
    else
      value = stored;
  });
  return result;
}

/// Write the selection back to the workflow's supported model fields.
template <ModelArtifactSelectionView State>
inline void apply_model_artifacts(State& state, const ModelArtifactSelectionState& selection) {
  visit_model_artifacts(state, selection, [](auto& stored, const auto& value) { stored = value; });
}

/// Compile-time mapping between Explore settings and native filter or overlay controls.
namespace explore_settings_detail {
/// Build typed accessors into each filtering or rendering group.
using frameworks::reflection::member_path;

/// Visit every required destination except the two class selections converted by the settings
/// service.
template <class Visitor>
consteval void visit_required_destinations(Visitor&& visit) {
  /// Reflected path identity used to distinguish nested destinations.
  using Identity = frameworks::reflection::ReflectedMemberIdentity;
  frameworks::reflection::visit_record_fields<ExploreFilterUpdate>([&]<class Group>(const auto&) {
    constexpr auto group = Identity::from_path<ExploreFilterUpdate, Group::pointer>();
    static_assert(
        group == Identity::from_path<ExploreFilterUpdate, &ExploreFilterUpdate::filter>() ||
            group == Identity::from_path<ExploreFilterUpdate, &ExploreFilterUpdate::overlay>(),
        "unhandled Explore settings group");
    frameworks::reflection::visit_record_fields<typename Group::member_type>([&]<class Field>(
                                                                                 const auto&) {
      constexpr auto path =
          Identity::from_path<ExploreFilterUpdate, Group::pointer, Field::pointer>();
      // The settings service converts the two catalog-dependent selections.
      if constexpr (path != Identity::from_path<ExploreFilterUpdate, &ExploreFilterUpdate::filter,
                                                &ExploreFilter::class_selection>() &&
                    path != Identity::from_path<ExploreFilterUpdate, &ExploreFilterUpdate::overlay,
                                                &ExploreOverlay::class_selection>())
        visit(path);
    });
  });
}

/// Number of filter and overlay destinations mapped directly from settings.
inline constexpr auto destination_count = [] consteval {
  std::size_t count = 0U;
  visit_required_destinations([&](const auto&) { ++count; });
  return count;
}();
/// Associate a stored browsing preference with its native filter field.
template <auto Source, auto Destination>
using Filter = frameworks::reflection::MemberRelationEntry<
    member_path<Source>, member_path<&ExploreFilterUpdate::filter, Destination>>;
/// Associate a stored visualization switch with its native overlay field.
template <auto Source, auto Destination>
using Overlay = frameworks::reflection::MemberRelationEntry<
    member_path<Source>, member_path<&ExploreFilterUpdate::overlay, Destination>>;
/// Complete direct mapping for gallery membership, order and rendering switches.
using Projection = frameworks::reflection::StaticMemberRelation<
    ExploreViewState, ExploreFilterUpdate, destination_count,
    Filter<&ExploreViewState::require_boxes, &ExploreFilter::require_boxes>,
    Filter<&ExploreViewState::require_masks, &ExploreFilter::require_masks>,
    Filter<&ExploreViewState::min_instances, &ExploreFilter::minimum_instances>,
    Filter<&ExploreViewState::max_instances, &ExploreFilter::maximum_instances>,
    Filter<&ExploreViewState::min_compiled_index, &ExploreFilter::minimum_compiled_index>,
    Filter<&ExploreViewState::max_compiled_index, &ExploreFilter::maximum_compiled_index>,
    Filter<&ExploreViewState::order, &ExploreFilter::order>,
    Filter<&ExploreViewState::shuffle_seed, &ExploreFilter::shuffle_seed>,
    Overlay<&ExploreViewState::show_boxes, &ExploreOverlay::show_boxes>,
    Overlay<&ExploreViewState::show_masks, &ExploreOverlay::show_masks>,
    Overlay<&ExploreViewState::show_keypoints, &ExploreOverlay::show_keypoints>,
    Overlay<&ExploreViewState::show_labels, &ExploreOverlay::show_labels>>;
}  // namespace explore_settings_detail

/// Bidirectional access to the catalog-independent Explore settings relation.
struct ExploreSettingsProjection final : explore_settings_detail::Projection {
  /// Visit each paired settings and filter accessor without copying values.
  template <class Visitor>
  static constexpr void Visit(Visitor&& visitor) {
    VisitMembers(
        [&]<class Entry>() { visitor.template operator()<Entry::source, Entry::destination>(); });
  }

  /// Copy mapped filter and overlay values back into persisted gallery settings.
  static constexpr void Install(const ExploreFilterUpdate& update, ExploreViewState& settings) {
    Visit([&]<auto Setting, auto Filter>() { Setting(settings) = Filter(update); });
  }
};

/// Check that the relation covers every required destination exactly once with valid typed
/// mappings.
template <class Relation = ExploreSettingsProjection>
[[nodiscard]] consteval bool explore_settings_projection_is_complete() {
  if constexpr (!Relation::valid()) {
    return false;
  } else {
    std::size_t matched = 0U;
    explore_settings_detail::visit_required_destinations([&](const auto& path) {
      Relation::VisitMembers([&]<class Entry>() {
        if (path == frameworks::reflection::accessor_member_identity<ExploreFilterUpdate,
                                                                     Entry::destination>())
          ++matched;
      });
    });
    return matched == explore_settings_detail::destination_count &&
           matched == Relation::member_count;
  }
}

static_assert(explore_settings_projection_is_complete(),
              "Explore settings projection must cover every required unique typed source and "
              "destination member");
}  // namespace mmltk::controller::contracts
