#pragma once
#include "backend/media/live/analysis/analysis_frame.h"
#include "backend/media/live/gpu/live_device_types.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "backend/imaging/visual_geometry.h"
#include "backend/media/live/drawing/live_drawing_storage.h"
#include <optional>
#include <array>
#include <cstddef>
#include <memory>
#include <vector>

namespace mmltk::backend::media::live {
struct LiveDetectionGroup;

/// Packs reusable candidate geometry and draws clean and semantic planes on a caller-owned stream.
struct LiveInstanceDrawing final {
  /// Retain a direct frame grant as a checked cropped binding, returning empty without a direct
  /// source and rejecting expired or misaligned views.
  [[nodiscard]] static gpu::ImageSourceBinding RetainSource(const DeviceFrameLease&);
  /// Release settled device and host geometry, returning the device failure first if both fail.
  [[nodiscard]] cudaError_t Release() noexcept;
  /// Require final decisions for analyzed input and prepare or reuse packed geometry for matching
  /// candidate membership.
  void Prepare(const LiveAnalyzedInput&);
  /// Wait for manual readiness and blend the source crop into the semantic plane, rejecting
  /// out-of-bounds sampling.
  [[nodiscard]] static cudaError_t DrawManual(const DeviceFrameView&, const OverlayView&,
                                              CUdeviceptr, std::size_t, cudaStream_t) noexcept;
  /// Queue source preparation, mask pieces, boxes and preview drawing with byte pitches, rejecting
  /// mismatched prepared inputs.
  [[nodiscard]] cudaError_t Enqueue(const LiveAnalyzedInput&, CUdeviceptr clean,
                                    std::size_t clean_pitch, CUdeviceptr semantic,
                                    std::size_t semantic_pitch, cudaStream_t,
                                    imaging::VisualExtent* transparent_extent = nullptr,
                                    std::size_t* semantic_clear_bytes = nullptr) noexcept;

private:
  /// Owns packed upload ranges and optional per-pixel mask ordering scratch.
  LiveDrawingStorage geometry_;
  /// Measures the host-to-device payload in bytes before any device-only scratch.
  std::size_t upload_bytes_{};
  /// Counts compact candidate rows needed by box or mask drawing.
  std::size_t draw_count_{};
  /// Locates the mask pass index list by byte offset.
  std::size_t mask_indices_offset_{};
  /// Locates per-row original candidate indices within the packed bytes.
  std::size_t source_indices_offset_{};
  /// Locates aligned four-coordinate display boxes in bytes.
  std::size_t boxes_offset_{};
  /// Locates display-to-observed mask transforms in the packed allocation.
  std::size_t transforms_offset_{};
  /// Addresses refined mask patch descriptors by byte offset.
  std::size_t patches_offset_{};
  /// Locates clipping descriptors for both detections and authored masks.
  std::size_t clips_offset_{};
  /// Locates the packed pixel rectangles referenced by clip descriptors.
  std::size_t clip_rectangles_offset_{};
  /// Locates per-row priority values for overlapping mask layers.
  std::size_t orders_offset_{};
  /// Locates routed RGB bytes or stays zero when drawing from provider colors.
  std::size_t colors_offset_{};
  /// Tracks immutable frame and decision owners without extending their lifetime.
  LiveDrawingIdentity prepared_;
  /// Caches the visible candidate count and distinguishes prepared empty geometry from missing
  /// preparation.
  std::optional<std::size_t> visible_;

  /// Describes the compact draw ranges and pixel coverage for one crop.
  struct RegionDraw {
    /// Indexes the first entry in the representative box index list.
    std::size_t offset{};
    /// Counts box indices to rasterize in this crop.
    std::size_t count{};
    /// Indexes the first selected mask piece for this crop.
    std::size_t masks{};
    /// Counts mask members including pieces of merged detections.
    std::size_t mask_count{};
    /// Locates the crop's first compact geometry row.
    std::size_t boxes{};
    /// Counts compact geometry rows needed across both passes.
    std::size_t instances{};
    /// Locates this crop's first original candidate in joined color storage.
    std::size_t color_row{};
    /// Bounds projected support with a pixel of sampling tolerance.
    std::array<float, 4> mask_bounds{};
    /// Bounds raster edges including line thickness and the inclusive far edge.
    std::array<float, 4> box_bounds{};
  };

  /// Stores per-crop draw plans in annotation order.
  std::vector<RegionDraw> regions_;

  /// Selects a source row for box drawing, mask drawing or both.
  struct DrawCandidate {
    /// Indexes the decision in the frame-wide candidate list.
    std::size_t ordinal;
    /// Indexes the original device plane row within its crop.
    std::size_t source;
    /// Includes this row in the representative box pass.
    bool box;
    /// Preserves mask support for visible groups including nonrepresentative members.
    bool mask;
  };

  /// Maps compact geometry rows back to original candidate positions.
  std::vector<DrawCandidate> draw_candidates_;
  /// Borrows group membership while preparing candidate transforms.
  std::vector<const LiveDetectionGroup*> groups_;
  /// Requires submission of newly packed geometry before drawing.
  bool upload_{};
  /// Requests per-pixel ownership scratch for policy-ordered masks.
  bool stacked_{};
};
}  // namespace mmltk::backend::media::live
