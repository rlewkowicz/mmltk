#pragma once
#include "analysis_frame.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include <vector>
namespace mmltk::backend::media::live {
struct LiveInstanceDrawing final {
 gpu::CudaHighWaterAllocation<void*> gate;
 std::size_t capacity{};
 std::vector<float> enabled;
 void Prepare(const LiveAnalyzedInput&);
 [[nodiscard]] static cudaError_t DrawManual(const DeviceFrameView&, const OverlayView&, CUdeviceptr, std::size_t, cudaStream_t) noexcept;
 [[nodiscard]] cudaError_t Enqueue(const LiveAnalyzedInput&, CUdeviceptr clean, std::size_t clean_pitch, CUdeviceptr semantic, std::size_t semantic_pitch, cudaStream_t) const noexcept;
};
}  // namespace mmltk::backend::media::live
