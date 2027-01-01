#include "detail/postprocess_select_cuda.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <c10/cuda/CUDAException.h>
#include <cuda_runtime.h>

namespace mmltk::backend::models::rfdetr::detail {
namespace {
/// Combines ordered float bits with inverted row ordinals so equal probabilities favor earlier
/// positions, including signed zeros.
__global__ void pack(const float* probabilities, std::int64_t* keys, std::int64_t elements,
                     std::uint32_t width) {
  const auto index = static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  if (index >= elements)
    return;
  auto bits = __float_as_uint(probabilities[index]);
  if ((bits << 1U) == 0)
    bits = 0;
  // CUB's ascending float radix order rebased for a signed key, with earlier ordinals first.
  const auto high = (bits & 0x80000000U) ? (bits ^ 0x7fffffffU) : bits;
  const auto ordinal = static_cast<std::uint32_t>(index) % width;
  keys[index] = static_cast<std::int64_t>((std::uint64_t{high} << 32U) | ~ordinal);
}
}  // namespace

void pack_selection_keys(const float* probabilities, std::int64_t* keys, std::int64_t elements,
                         std::uint32_t row_width, cudaStream_t stream) {
  constexpr int threads = 256;
  pack<<<frameworks::gpu::launch::linear_blocks_for<unsigned>(elements, threads), threads, 0,
         stream>>>(probabilities, keys, elements, row_width);
  C10_CUDA_KERNEL_LAUNCH_CHECK();
}
}  // namespace mmltk::backend::models::rfdetr::detail
