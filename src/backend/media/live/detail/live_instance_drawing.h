#pragma once
#include "analysis_frame.h"
#include "live_device_types.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "src/backend/imaging/visual_geometry.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <optional>
#include <array>
#include <cstddef>
#include <memory>
#include <vector>
namespace mmltk::backend::media::live {
struct LiveDetectionGroup;
struct LiveInstanceDrawing final {
 [[nodiscard]] static gpu::ImageSourceBinding RetainSource(const DeviceFrameLease&);
 [[nodiscard]] cudaError_t Release() noexcept;
 void Prepare(const LiveAnalyzedInput&);
 [[nodiscard]] static cudaError_t DrawManual(const DeviceFrameView&, const OverlayView&, CUdeviceptr, std::size_t, cudaStream_t) noexcept;
 [[nodiscard]] cudaError_t Enqueue(const LiveAnalyzedInput&, CUdeviceptr clean, std::size_t clean_pitch, CUdeviceptr semantic, std::size_t semantic_pitch, cudaStream_t,
  imaging::VisualExtent* transparent_extent = nullptr, std::size_t* semantic_clear_bytes = nullptr) noexcept;

private:
 gpu::CudaHighWaterAllocation<void*> indices_;
 std::unique_ptr<gpu::PinnedHostBuffer> staging_;
 std::size_t capacity_{};
 std::size_t upload_bytes_{}, draw_count_{}, mask_indices_offset_{}, source_indices_offset_{}, boxes_offset_{}, transforms_offset_{}, patches_offset_{}, clips_offset_{}, clip_rectangles_offset_{},
  orders_offset_{};
 std::weak_ptr<const LiveDetectionCompletion> source_;
 std::weak_ptr<const LiveFrameDecisions> decisions_;
 std::optional<std::size_t> visible_;
 struct RegionDraw {
  std::size_t offset{}, count{}, masks{}, mask_count{}, boxes{}, instances{};
  std::array<float, 4> mask_bounds{}, box_bounds{};
 };
 std::vector<RegionDraw> regions_;
 struct DrawCandidate {
  std::size_t ordinal, source;
  bool box, mask;
 };
 std::vector<DrawCandidate> draw_candidates_;
 std::vector<const LiveDetectionGroup*> groups_;
 bool upload_{};
 bool stacked_{};
};
}  // namespace mmltk::backend::media::live
