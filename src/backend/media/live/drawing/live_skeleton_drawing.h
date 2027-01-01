#pragma once
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/live_display_settings.h"
#include "backend/imaging/raster/skeleton_projection.h"
#include "live_drawing_storage.h"
#include "frameworks/gpu/image/image_types.h"
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <memory>
#include <vector>

namespace mmltk::backend::media::live {
/// Caches visible skeletal geometry and optional joint uncertainty for semantic overlays.
class LiveSkeletonDrawing final {
public:
  /// Queue joint drawing on the supplied stream, returning false when disabled or no eligible
  /// geometry exists.
  bool Draw(frameworks::gpu::ImagePlaneView, std::uintptr_t, const LiveAnalysisProduct&,
            LiveDisplaySettings);
  /// After drawing settles release both geometry allocations and report whether both succeeded.
  [[nodiscard]] bool Release() noexcept;

private:
  /// Packs projected joint data and trailing clip rectangles as 32-bit words.
  std::vector<std::uint32_t> words_;
  /// Holds per-instance projection ranges and display colors.
  std::vector<mmltk::backend::imaging::raster::SkeletonProjection> skeletons_;
  /// Retains pinned and device copies of the packed projection.
  LiveDrawingStorage geometry_;
  /// Keys reuse by completion and decisions without keeping either alive.
  LiveDrawingIdentity prepared_;
  /// Indexes the start of trailing clip rectangles in words.
  std::size_t clip_offset_{};
  /// Caches candidate visibility for reuse after equivalent decision revisions.
  std::vector<std::uint8_t> displayed_;
  /// Preserves the skeleton and uncertainty flags used to prepare geometry.
  LiveDisplaySettings display_{};
  /// Validate joint counts against class schemas and upload visible projections unless compatible
  /// cached geometry can be reused.
  void Prepare(const LiveAnalysisProduct&, LiveDisplaySettings, cudaStream_t);
};
}  // namespace mmltk::backend::media::live
