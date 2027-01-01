#pragma once
#include <array>
#include <cstddef>
#include "backend/data/catalog/class_catalog.h"
#include "backend/imaging/raster/chw_image.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include <cstdint>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/models/rfdetr/core/evaluation.h"
#include "backend/models/rfdetr/inference/prediction_delivery.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/contracts/workflow/validation_display.h"
#include "controller/contracts/workflow/prediction_output.h"
#include "controller/contracts/workspace/workspace.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::controller::detail {
/// Creates an isolated preview context with reserved custody for restoration failure.
[[nodiscard]] mmltk::frameworks::gpu::DeviceContext CreatePredictionPreviewContext(
    const mmltk::frameworks::gpu::DeviceExecution&,
    const std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>&,
    mmltk::frameworks::gpu::CudaContextApi = {});

/// Owns raw model-space pixels and annotations for drawing on the visual worker.
class PredictionPreviewFrame final : public std::enable_shared_from_this<PredictionPreviewFrame> {
public:
  /// Settles source and receiver resources or preserves them under terminal custody.
  ~PredictionPreviewFrame();
  /// Forbids copying one pool slot's physical storage and retirement obligations.
  PredictionPreviewFrame(const PredictionPreviewFrame&) = delete;
  /// Prevents assignment from replacing a captured slot's context or buffers.
  PredictionPreviewFrame& operator=(const PredictionPreviewFrame&) = delete;
  /// Checks whether the output runtime uses this frame's receiver context.
  [[nodiscard]] bool CompatibleWith(
      const mmltk::frameworks::gpu::SystemImageRuntime&) const noexcept;
  /// Draws the entire captured frame into an uncommitted output candidate.
  void Draw(mmltk::frameworks::gpu::SystemImageRuntime&,
            mmltk::frameworks::gpu::SystemImageRuntime::OutputCandidate&) const;
  /// Borrows reference annotations for the lifetime of the captured frame.
  [[nodiscard]] std::span<const mmltk::backend::models::rfdetr::Prediction> ground_truth()
      const noexcept;
  /// Borrows the model detections retained with these pixels.
  [[nodiscard]] std::span<const mmltk::backend::models::rfdetr::Prediction> predictions()
      const noexcept;
  /// Exposes catalog names while the frame remains retained.
  [[nodiscard]] std::span<const std::string> classes() const noexcept;
  /// Borrows the category metadata governing labels and joint schemas.
  [[nodiscard]] const mmltk::backend::data::catalog::ClassCatalog& catalog() const noexcept;
  /// Returns the admitted category domain width for this frame.
  [[nodiscard]] int class_count() const noexcept;
  /// Returns the GPU ordinal owning the visualization context.
  [[nodiscard]] int receiver_device() const noexcept;
  /// Builds sanitized joints with optional reference visibility and rejects mismatched schemas.
  [[nodiscard]] VisualSkeleton Skeleton(const mmltk::backend::models::rfdetr::Prediction&,
                                        bool ground_truth = false) const;
  /// Builds an immutable document for the selected layer. Raw output slots retain display metadata
  /// but cannot become editable annotation objects.
  [[nodiscard]] std::shared_ptr<const VisualDocument> Document(contracts::WorkspaceResource,
                                                               std::uint32_t frame_index,
                                                               bool ground_truth = false) const;

private:
  friend class PredictionPreviewPool;
  friend class PredictionPreviewComposition;
  /// Orders drawing after source readiness, rejects scaling without composition storage and stages
  /// each changed layer until publication settles.
  void DrawRegion(mmltk::frameworks::gpu::SystemImageRuntime&,
                  mmltk::frameworks::gpu::ImagePlaneView clean,
                  mmltk::frameworks::gpu::ImagePlaneView semantic, std::uintptr_t stream,
                  bool prediction_boxes, bool prediction_masks, bool ground_truth_boxes,
                  bool ground_truth_masks, bool complementary_layers, bool write_clean,
                  bool write_semantic, std::optional<float> confidence_threshold,
                  bool prediction_keypoints, bool ground_truth_keypoints,
                  bool prediction_uncertainty, bool ground_truth_uncertainty) const;
  struct State;
  /// Reserves retirement capacity before adopting a source into an isolated receiver slot.
  PredictionPreviewFrame(const mmltk::frameworks::gpu::DeviceContext&,
                         std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>,
                         std::shared_ptr<void>, mmltk::frameworks::gpu::CudaContextApi);
  /// Preserves unsafe frame resources and blocks subsequent admission after CUDA failure.
  void RetainUnsafe(cudaError_t) const noexcept;
  /// Restores the caller's context and retains this frame on recovery failure.
  [[nodiscard]] mmltk::frameworks::gpu::CudaContextScope ContextScope() const noexcept;
  /// Marks unsafe context recovery for retention by the enclosing composition.
  [[nodiscard]] mmltk::frameworks::gpu::CudaContextScope CompositionScope() const noexcept;
  /// Shares the pool's authority for admitting and retaining GPU work.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
  /// Reserves one emergency ownership transfer for this frame.
  mutable mmltk::frameworks::gpu::TerminalCudaRetirementLease lease_;
  /// Keeps captured data and GPU dependencies together across asynchronous drawing.
  std::shared_ptr<State> state_;
};

/// Composes compatible preview regions while retaining their sources through publication. Up to 63
/// raw frames can participate at once.
class PredictionPreviewComposition final {
public:
  /// Limits one composition to 63 simultaneously referenced frames.
  static constexpr std::size_t kMaximumFrames = 63U;

  /// Places one retained source into a destination rectangle.
  struct Region final {
    /// Pins the raw preview until its region finishes drawing.
    std::shared_ptr<const PredictionPreviewFrame> frame;
    /// Specifies the nonempty destination rectangle in output pixels.
    VisualRegion crop;
  };

  /// Controls drawing layers, score filtering and atlas initialization.
  struct Options final {
    /// Enables model bounding boxes by default.
    bool prediction_boxes = true;
    /// Enables available prediction masks by default.
    bool prediction_masks = true;
    /// Adds reference boxes when the ground-truth layer is requested.
    bool ground_truth_boxes = false;
    /// Adds reference segmentation masks to the semantic layer.
    bool ground_truth_masks = false;
    /// Selects complementary coloring for comparison of prediction and reference overlays.
    bool complementary_layers = false;
    /// Requests initialization of unused space around atlas cells.
    bool atlas_padding = false;
    /// Optionally suppresses detections below the selected confidence score.
    std::optional<float> confidence_threshold{};
    /// Enables predicted skeletons by default.
    bool prediction_keypoints = true;
    /// Controls visibility of reference joints and links.
    bool ground_truth_keypoints = false;
    /// Displays predicted joint uncertainty when enabled.
    bool prediction_uncertainty = false;
    /// Displays reference joint uncertainty when enabled.
    bool ground_truth_uncertainty = false;

    /// Projects the prediction preview controls into drawing choices.
    [[nodiscard]] static Options Prediction(const contracts::PredictionRunPreview& preview) {
      return {.prediction_boxes = preview.boxes,
              .prediction_masks = preview.masks,
              .confidence_threshold = preview.confidence_threshold,
              .prediction_keypoints = preview.keypoints,
              .prediction_uncertainty = preview.uncertainty};
    }

    /// Combines validation layer switches with per-overlay settings and optional atlas padding.
    [[nodiscard]] static Options Validation(const ValidationOverlays& overlays, float threshold,
                                            bool atlas = false) {
      return {
        .prediction_boxes = overlays.prediction_layer && overlays.prediction_boxes,
        .prediction_masks = overlays.prediction_layer && overlays.prediction_masks,
        .ground_truth_boxes = overlays.ground_truth_layer && overlays.ground_truth_boxes,
        .ground_truth_masks = overlays.ground_truth_layer && overlays.ground_truth_masks,
        .complementary_layers = true,
        .atlas_padding = atlas,
        .confidence_threshold = threshold,
        .prediction_keypoints = overlays.prediction_layer && overlays.prediction_keypoints,
        .ground_truth_keypoints = overlays.ground_truth_layer && overlays.ground_truth_keypoints,
        .prediction_uncertainty = overlays.prediction_layer && overlays.uncertainty,
        .ground_truth_uncertainty = overlays.ground_truth_layer && overlays.uncertainty};
    }

    /// Compares every rendering option before reusing semantic pixels.
    bool operator==(const Options&) const = default;
  };

  /// Draws up to 63 compatible in-bounds regions from a common owner, limited to six when caching.
  /// Holds all participants until publication settles.
  static void Draw(mmltk::frameworks::gpu::SystemImageRuntime&,
                   mmltk::frameworks::gpu::SystemImageRuntime::OutputCandidate&, VisualExtent,
                   std::span<const Region>, Options,
                   PredictionPreviewComposition* retained = nullptr,
                   mmltk::frameworks::gpu::ImageProductBuffer::ProductSubmit finalize = {});

private:
  /// Caches an allocation-local drawing decision without keeping the source slot occupied. The
  /// capture serial distinguishes successive uses of the same frame storage.
  struct Cell final {
    /// Weakly identifies the source used for this cell.
    std::weak_ptr<const PredictionPreviewFrame> frame;
    /// Detects reuse of the same frame object for a different capture.
    std::uint64_t capture = 0U;
    /// Identifies the destination pixels covered by the prior draw.
    VisualRegion crop;
    /// Records layer and filtering decisions used for this cell.
    Options options;
    /// Marks the cell's clean pixels reusable for the captured source.
    bool clean = false;
    /// Marks semantic pixels reusable under the recorded options.
    bool semantic = false;
  };

  /// Tracks valid cells for a specific pair of output plane allocations.
  struct Allocation final {
    /// Identifies the physical clean plane whose pixels may be reused.
    mmltk::frameworks::gpu::ImageAllocation clean{};
    /// Identifies the physical overlay plane covered by this record.
    mmltk::frameworks::gpu::ImageAllocation semantic{};
    /// Records the output geometry used to validate retained drawing.
    VisualExtent extent;
    /// Tracks whether the prior draw initialized atlas padding.
    bool padding = false;
    /// Indicates that the allocation record describes settled pixel contents.
    bool initialized = false;
    /// Retains drawing decisions for up to six regions.
    std::array<Cell, 6U> cells;
    /// Number of populated cells in this allocation record.
    std::size_t count = 0U;
  };

  /// Caches two output allocation histories across alternating draws.
  std::array<Allocation, 2U> allocations_{};
  /// Selects which history to replace for an unfamiliar allocation.
  std::size_t replacement_ = 0U;
};

/// Recycles raw preview slots only after outstanding users release their frames.
class PredictionPreviewPool final {
public:
  /// Allows three raw frames to remain referenced concurrently by default.
  static constexpr std::size_t kSlotCapacity = 3U;

  /// Supplies replaceable CUDA transfer and conversion primitives for preview capture.
  struct TransferOperations final {
    /// Copies source bytes asynchronously between CUDA contexts.
    decltype(&cuMemcpyPeerAsync) copy = &cuMemcpyPeerAsync;
    /// Records source stream readiness for the receiver.
    decltype(&cudaEventRecord) record = &cudaEventRecord;
    /// Synchronizes submitted source work during recovery.
    decltype(&cudaStreamSynchronize) settle = &cudaStreamSynchronize;
    /// Registers host staging pages before asynchronous uploads.
    decltype(&cuMemHostRegister) register_host = &cuMemHostRegister;
    /// Copies staged data on the supplied CUDA stream.
    cudaError_t (*upload)(void*, const void*, std::size_t, cudaMemcpyKind,
                          cudaStream_t) = &cudaMemcpyAsync;
    /// Provides current-context lookup and restoration for scoped operations.
    mmltk::frameworks::gpu::CudaContextApi context_api{};
    /// Converts channel-first float pixels into displayable RGBA.
    decltype(&mmltk::backend::imaging::raster::chw_float_to_rgba) convert =
        &mmltk::backend::imaging::raster::chw_float_to_rgba;
    /// Orders receiver work after an existing source event.
    decltype(&cudaStreamWaitEvent) wait = &cudaStreamWaitEvent;
    /// Zeros the requested pitched semantic region asynchronously.
    decltype(&cudaMemset2DAsync) clear_semantic = &cudaMemset2DAsync;
    /// Expands packed RGB bytes into RGBA display pixels.
    decltype(&mmltk::backend::imaging::raster::rgb8_to_rgba) convert_rgb8 =
        &mmltk::backend::imaging::raster::rgb8_to_rgba;
    /// Obtains a primary interoperability context for the producer's placement.
    mmltk::frameworks::gpu::DeviceContext (*source_context)(
        const mmltk::frameworks::gpu::DeviceExecution&) = [](const auto& execution) {
      /// Provides the device context and copy backend selected for source interoperability.
      namespace gpu = mmltk::frameworks::gpu;
      return gpu::DeviceContext(execution.device, gpu::cuda_image_copy_backend(),
                                gpu::DeviceContextMode::PrimaryInterop,
                                execution.placement.numa_node, execution);
    };
  };

  /// Creates a default three-slot pool for a matching isolated receiver.
  PredictionPreviewPool(mmltk::frameworks::gpu::DeviceExecution,
                        mmltk::frameworks::gpu::DeviceContext);
  /// Accepts one to 63 slots and requires complete transfer operations and a compatible receiver.
  PredictionPreviewPool(
      mmltk::frameworks::gpu::DeviceExecution, mmltk::frameworks::gpu::DeviceContext,
      TransferOperations operations,
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {},
      std::size_t slots = kSlotCapacity);
  /// Requires exactly one pixel layout, retained custody and compatible annotations. Returns empty
  /// if no slot is free and throws on invalid data or closed admission.
  [[nodiscard]] std::shared_ptr<const PredictionPreviewFrame> Capture(
      mmltk::backend::models::rfdetr::PredictionPixels,
      std::span<const mmltk::backend::models::rfdetr::Prediction>,
      const mmltk::backend::ml::runtime::AnalysisAnnotationStorage&,
      std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog>, int classes,
      std::span<const mmltk::backend::models::rfdetr::Prediction> ground_truth = {},
      bool composition = false);

  /// Reports whether failed recovery left producer resources unsafe to reuse.
  [[nodiscard]] bool HasUnsafeSourceCustody() const noexcept { return unsafe_source_; }

  /// Reports whether the shared retirement owner has closed preview admission.
  [[nodiscard]] bool HasUnsafeCustody() const noexcept { return !retirement_->admission_open(); }

private:
  /// Latches unresolved source completion so the producer can stop safely.
  bool unsafe_source_ = false;
  /// Stores transfer functions shared across reusable capture slots.
  TransferOperations operations_;
  /// Binds preview work to the selected GPU and NUMA placement.
  mmltk::frameworks::gpu::DeviceExecution execution_;
  /// Retains the isolated receiver used by all frames in this pool.
  mmltk::frameworks::gpu::DeviceContext context_;
  /// Accounts for terminal retention across frame and composition failures.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
  /// Owns reusable frames while external references prevent their replacement.
  std::vector<std::shared_ptr<PredictionPreviewFrame>> slots_;
};
}  // namespace mmltk::controller::detail
