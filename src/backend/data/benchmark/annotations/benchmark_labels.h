#pragma once
#include "benchmark_annotations.h"
#include "detail/compiled_label_workspace.h"
#include "compiled/compiled_format.h"
#include "backend/imaging/resample/image_resize.h"
#include "common/types/cancellation_observation.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
class CoconutNativeImage;

/// Retains immutable normalized backing and any native image independently of source controllers
/// and CPU lanes.
class BenchmarkLabelInput final {
public:
  /// Admits a checked view-relative image position and retains its complete source storage.
  explicit BenchmarkLabelInput(NormalizedAnnotationReadView, std::size_t image);

  /// Borrows the retained read view for the lifetime of this input.
  [[nodiscard]] const NormalizedAnnotationReadView& index() const noexcept { return index_; }

  /// Returns the image position relative to the retained selection.
  [[nodiscard]] std::size_t position() const noexcept { return image_; }

private:
  friend class CoconutNativeImage;
  /// Requires native image custody and a first row in the supplied view.
  BenchmarkLabelInput(NormalizedAnnotationReadView, std::shared_ptr<const CoconutNativeImage>);
  /// Keeps native image data alive when labels refer to its storage.
  std::shared_ptr<const CoconutNativeImage> native_;
  /// Retains the normalized records and source position mapping.
  NormalizedAnnotationReadView index_;
  /// Selects the image to project, using zero for native input.
  std::size_t image_ = 0;
};

/// Owns projected detections and masks for one source image independently of the workspace.
struct BenchmarkLabelChunk {
  /// Records decoded image width in source pixels.
  std::uint32_t width = 0;
  /// Records decoded image height in source pixels.
  std::uint32_t height = 0;
  /// Counts instances omitted because source dimensions disagreed with annotations.
  std::uint64_t dropped = 0;
  /// Owns packed boxes in compiled canvas coordinates.
  std::vector<PackedInstance> labels;
  /// Owns resized row-major foreground pairs addressed by the packed labels.
  std::vector<RLEPair> runs;
};

/// Borrows projected output until workspace reuse or release.
struct BenchmarkLabelView {
  /// Records the source width in pixels before resizing.
  std::uint32_t width = 0;
  /// Records the source height in pixels before resizing.
  std::uint32_t height = 0;
  /// Reports the number of labels excluded by the geometry check.
  std::uint64_t dropped = 0;
  /// Borrows the workspace's packed detections for this image.
  std::span<const PackedInstance> labels;
  /// Borrows the workspace's resized foreground runs for this image.
  std::span<const RLEPair> runs;
};

/// Reuses mask scratch and packed output capacity across image projections.
class BenchmarkLabelWorkspace final {
  /// Owns or borrows the charged scratch and output buffers.
  detail::CompiledLabelWorkspace workspace_;
  /// Tracks the prepared source width in pixels, reset when output is released.
  std::uint32_t prepared_width_ = 0;

public:
  /// Observes increases in label or run storage capacity during preparation.
  struct OutputGrowthObserver {
    /// Borrows caller state for the lifetime of installed growth notifications.
    void* context = nullptr;
    /// Receives context, a run-buffer flag and old and new capacities in bytes without throwing.
    void (*grown)(void*, bool, std::size_t, std::size_t) noexcept = nullptr;
  };

  /// Replaces the optional growth observer without taking ownership of its context.
  void observe_output_growth(OutputGrowthObserver observer) noexcept { growth_ = observer; }

  /// Computes workspace bytes for a source pixel width and requested output byte capacity.
  [[nodiscard]] static std::uint64_t required_bytes(
      std::uint32_t width,
      std::size_t capacity = detail::CompiledLabelWorkspace::initial_capacity) {
    return detail::CompiledLabelWorkspace::required_bytes(width, capacity);
  }

  /// Prepares scratch and output against the supplied grant and reports each increase in buffer
  /// bytes.
  void prepare(std::uint32_t width, detail::CompileAllowance allowance = {},
               std::size_t capacity = detail::CompiledLabelWorkspace::initial_capacity) {
    const auto previous = workspace_.labels.capacity() * sizeof(PackedInstance);
    const auto previous_runs = workspace_.runs.capacity() * sizeof(RLEPair);
    workspace_.prepare(width, std::move(allowance), capacity);
    prepared_width_ = width;
    if (growth_.grown && workspace_.labels.capacity() * sizeof(PackedInstance) > previous)
      growth_.grown(growth_.context, false, previous,
                    workspace_.labels.capacity() * sizeof(PackedInstance));
    if (growth_.grown && workspace_.runs.capacity() * sizeof(RLEPair) > previous_runs)
      growth_.grown(growth_.context, true, previous_runs,
                    workspace_.runs.capacity() * sizeof(RLEPair));
  }

  /// Releases borrowed workspace capacity and forgets the prepared width.
  void finish() noexcept {
    workspace_.release_borrow();
    prepared_width_ = 0;
  }

  /// Clears label and run contents for reuse without resetting preparation.
  void clear() noexcept {
    workspace_.labels.clear();
    workspace_.runs.clear();
  }

  /// Prepares additional width when needed using the current output capacity.
  void ensure_prepared(std::uint32_t width) {
    if (width > prepared_width_)
      prepare(width, {}, workspace_.capacity());
  }

  /// Reports the workspace storage retained between projections in bytes.
  [[nodiscard]] std::size_t retained_bytes() const noexcept { return workspace_.retained_bytes(); }

  /// Borrows mutable temporary storage for resizing row-major masks.
  [[nodiscard]] dataset::MaskResizeScratch& scratch() noexcept { return workspace_.scratch(); }

  /// Borrows the workspace that holds the current packed output.
  [[nodiscard]] detail::CompiledLabelWorkspace& output() noexcept { return workspace_; }

  /// Transfers output custody to a lease and resets the prepared width.
  [[nodiscard]] detail::CompiledLabelWorkspace::OutputLease release_output() {
    prepared_width_ = 0;
    return workspace_.release_output();
  }

private:
  /// Retains callback settings for reporting future capacity changes.
  OutputGrowthObserver growth_;
};

/// Returns owned labels and masks for a square pixel canvas, dropping mismatched source geometry
/// outside Open Images.
[[nodiscard]] BenchmarkLabelChunk compile_benchmark_image_labels(
    const NormalizedAnnotationReadView&, std::size_t image,
    std::pair<std::uint32_t, std::uint32_t> dimensions, std::uint32_t resolution,
    mmltk::backend::imaging::resample::ImageResizeMode, BenchmarkLabelWorkspace&,
    mmltk::common::concurrency::CancellationObservation = {});
/// Borrows output until workspace reuse and retries with larger owned storage or reports
/// insufficient supplied capacity.
[[nodiscard]] BenchmarkLabelView compile_benchmark_image_labels_reused(
    const NormalizedAnnotationReadView&, std::size_t image,
    std::pair<std::uint32_t, std::uint32_t> dimensions, std::uint32_t resolution,
    mmltk::backend::imaging::resample::ImageResizeMode, BenchmarkLabelWorkspace&,
    mmltk::common::concurrency::CancellationObservation = {});
/// Scales normalized corners and applies resize offsets without clipping, rejecting zero resized
/// dimensions.
[[nodiscard]] PackedInstance benchmark_canvas_box(
    std::uint8_t class_id, float x1, float y1, float x2, float y2,
    const mmltk::backend::imaging::resample::ImageResizeGeometry& letterbox);
}  // namespace mmltk::backend::data::benchmark_internal
