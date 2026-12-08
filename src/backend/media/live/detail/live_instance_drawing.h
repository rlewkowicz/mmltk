#pragma once
#include "analysis_frame.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <optional>
namespace mmltk::backend::media::live {
struct LiveInstanceDrawing final {
 [[nodiscard]] cudaError_t Release() noexcept;
 void Prepare(const LiveAnalyzedInput&);
 [[nodiscard]] static cudaError_t DrawManual(const DeviceFrameView&, const OverlayView&, CUdeviceptr, std::size_t, cudaStream_t) noexcept;
 [[nodiscard]] cudaError_t Enqueue(const LiveAnalyzedInput&, CUdeviceptr clean, std::size_t clean_pitch, CUdeviceptr semantic, std::size_t semantic_pitch, cudaStream_t) noexcept;

private:
 gpu::CudaHighWaterAllocation<void*> indices_;
 std::unique_ptr<gpu::PinnedHostBuffer> staging_;
 std::size_t capacity_{};
 std::weak_ptr<const LiveDetectionCompletion> source_;
 std::weak_ptr<const LiveFrameDecisions> decisions_;
 std::optional<std::size_t> visible_;
 bool upload_{};
};
}  // namespace mmltk::backend::media::live
