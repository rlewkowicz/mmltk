#pragma once
#include "live_analysis_product.h"
#include "live_display_settings.h"
#include "src/backend/imaging/raster/skeleton_projection.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <memory>
#include <vector>
namespace mmltk::backend::media::live {
class LiveSkeletonDrawing final {
public:
 void Draw(frameworks::gpu::ImagePlaneView, std::uintptr_t, const LiveAnalysisProduct&, LiveDisplaySettings);
 [[nodiscard]] bool Release() noexcept;

private:
 std::vector<std::uint32_t> words_;
 std::vector<mmltk::backend::imaging::raster::SkeletonProjection> skeletons_;
 frameworks::gpu::CudaHighWaterAllocation<void*> geometry_device_;
 std::unique_ptr<frameworks::gpu::PinnedHostBuffer> geometry_host_;
 std::size_t geometry_capacity_ = 0, clip_offset_ = 0;
 std::weak_ptr<const LiveDetectionCompletion> source_;
 std::weak_ptr<const LiveFrameDecisions> decisions_;
 std::vector<std::uint8_t> displayed_;
 LiveDisplaySettings display_{};
 void Prepare(const LiveAnalysisProduct&, LiveDisplaySettings, cudaStream_t);
};
}  // namespace mmltk::backend::media::live
