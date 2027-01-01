#pragma once
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include "backend/media/video/video_media.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/core/evaluation.h"

namespace mmltk::backend::models::rfdetr {
/// Pairs one source image with its semantic detections and original coordinate transform.
struct PredictionRecord {
  /// Position in the selected source used to resolve per-image demand.
  std::int64_t dataset_index = 0;
  /// Image identifier propagated to each detection.
  std::int64_t image_id = 0;
  /// Source label retained for reporting and serialized output.
  std::string source_name{};
  /// Semantic results in the prediction canvas coordinate system.
  std::vector<Prediction> detections{};
  /// Maps canvas to original pixels by x scale, y scale, x offset and y offset, leaving viewer and
  /// metric records in canvas coordinates.
  std::array<double, 4> original_transform{1, 1, 0, 0};
};

/// Describes the resolved execution and progress achieved by one prediction run.
struct PredictionRunResult {
  /// Model selection and configuration actually used for inference.
  ResolvedModelArtifacts artifacts{};
  /// Execution provider selected for this run.
  std::string backend_name{};
  /// Shared catalog used to resolve semantic class references.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog{};
  /// Interpretation of detection labels, defaulting to raw output slots.
  mmltk::backend::data::catalog::ClassReferenceDomain class_domain =
      mmltk::backend::data::catalog::ClassReferenceDomain::RawOutputSlot;
  /// Resolved per-image model candidate budget.
  std::size_t candidate_count = 0;
  /// Indicates whether the model can supply masks independently of delivery demand.
  bool masks_available = false;
  /// Records early termination by cancellation.
  bool cancelled = false;
  /// Number of images whose semantic delivery completed.
  std::size_t processed_images = 0;
  /// Full compiled dataset size before any image limit, or zero for image files and video.
  std::uint64_t source_images = 0;
  /// Admitted execution configuration and observed backend facts.
  ExecutionFacts execution{};
  /// Run duration, processed image count and throughput.
  PhaseTiming timing{};
};

/// Borrows current pixels and compact annotations for reads on the supplied stream, requiring the
/// receiver to retain custody, stop source workers and propagate the CUDA error if settlement
/// fails. Sources provide either planar device floats or decoded host RGB bytes.
struct PredictionPixels final {
  /// Planar device float pixels for GPU-backed sources.
  const float* chw = nullptr;
  /// Horizontal extent of the current source in pixels.
  std::uint32_t width = 0U;
  /// Vertical extent of the current source in pixels.
  std::uint32_t height = 0U;
  /// CUDA ordinal associated with the device planes.
  int device = -1;
  /// Stream on which receiver copies must precede source reuse.
  std::uintptr_t stream = 0U;
  /// Interleaved decoded RGB bytes for host-backed image delivery.
  const std::uint8_t* rgb8 = nullptr;
  /// Keeps the exact source and compact output buffers alive during receiver work.
  std::shared_ptr<void> custody{};
  /// Stops asynchronous source producers after failed copy settlement.
  void (*stop_source)(void*) = nullptr;
  /// Opaque argument passed to the source stop hook.
  void* source_control = nullptr;
  /// Reason optional preview pixels could not be supplied.
  std::string_view preview_failure{};
  /// Frame timing retained for video delivery.
  mmltk::backend::media::video::VideoTiming timing{};
};

/// Additional products requested for a particular source before batch execution.
struct PredictionDemand final {
  /// Requests preview pixels subject to configured visual extent limits.
  bool source_pixels = false;
  /// Requests saved-product pixels at native geometry within physical storage limits.
  bool native_pixels = false;
  /// Requests run-length mask data for semantic consumption.
  bool encoded_masks = false;
  /// Requests mask planes for an admitted visual result.
  bool preview_masks = false;
};

/// Configures source admission, optional rendering products and ordered result callbacks.
struct PredictionDelivery final {
  /// Existing evidence for the model artifact selected by the caller.
  ArtifactEvidence selection{};
  /// Cancellation token checked throughout the prediction workflow.
  std::stop_token stop{};
  /// Requests bounded current pixels with compact annotation planes while semantic records remain
  /// available independently. Without pixel demand the delivery has no available device planes.
  bool source_pixels = false;
  /// Enables semantic mask encoding for mask-enabled requests, even without a visual receiver.
  bool encoded_masks = true;
  /// Resolves additional per-source products by dataset index before the native forward.
  std::function<PredictionDemand(std::int64_t)> demand{};
  /// Largest width eligible for bounded preview delivery.
  std::uint32_t maximum_pixel_width = UINT32_MAX;
  /// Largest height eligible for bounded preview delivery.
  std::uint32_t maximum_pixel_height = UINT32_MAX;
  /// Returns false to stop before decoding the next video frame.
  std::function<bool()> before_source{};
  /// Receives optional presentation seconds and frames per second, returning false to end input
  /// before admitting this frame.
  std::function<bool(std::optional<double>, double)> before_frame{};
  /// Receives stream information when video input begins.
  std::function<void(const mmltk::backend::media::video::VideoMediaInfo&)> media_begin{};
  /// Receives audio packets associated with the selected video.
  std::function<void(const mmltk::backend::media::video::VideoAudioPacket&)> audio{};
  /// Receives resolved run metadata before record delivery.
  std::function<void(const PredictionRunResult&)> begin{};
  /// Receives each semantic record with any requested current pixels and available annotation
  /// planes.
  std::function<void(const PredictionRecord&, PredictionPixels,
                     const mmltk::backend::ml::runtime::AnalysisAnnotationStorage&)>
      completed{};
  /// Reports completed images and the available total, using zero for an unknown or exceeded
  /// estimate.
  std::function<void(std::size_t completed, std::size_t total)> progress{};
  /// Reports decoded video frames before frame admission, with zero for an unknown or exceeded
  /// total.
  std::function<void(std::size_t decoded, std::size_t total)> decoded{};
  /// Receives execution facts once the run is admitted.
  std::function<void(const ExecutionFacts&)> admitted{};
  /// Supplies terminal CUDA retirement authority for the session, rejecting a different owner after
  /// adoption.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement{};
  /// Host registration operations used for prediction staging and readback.
  mmltk::frameworks::gpu::PinnedHostBuffer::Operations registered_host_operations{};
};
}  // namespace mmltk::backend::models::rfdetr
