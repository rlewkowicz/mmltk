#pragma once
#include <cuda_runtime.h>
#include "common/types/cuda_qualifiers.h"
#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

/// Compute CUDA launch dimensions and per-thread coordinates.
namespace mmltk::frameworks::gpu::launch {
#ifdef __CUDACC__
/// Zero-based image coordinates assigned to one CUDA thread.
template <class Coordinate = unsigned int>
struct PixelThread {
  /// Horizontal pixel index across all blocks.
  Coordinate x;
  /// Vertical pixel index across all blocks.
  Coordinate y;
};

/// Compute the calling thread's global pixel coordinates without clipping.
template <class Coordinate = unsigned int>
__device__ PixelThread<Coordinate> global_pixel() noexcept {
  return {static_cast<Coordinate>(blockIdx.x * blockDim.x + threadIdx.x),
          static_cast<Coordinate>(blockIdx.y * blockDim.y + threadIdx.y)};
}

/// Write both coordinates and report whether they fall inside the image.
template <class Coordinate>
[[nodiscard]] __device__ bool pixel_xy_in_bounds(Coordinate width, Coordinate height, Coordinate& x,
                                                 Coordinate& y) noexcept {
  const auto pixel = global_pixel<Coordinate>();
  x = pixel.x;
  y = pixel.y;
  return x < width && y < height;
}
#endif
/// Default number of threads per one-dimensional launch block.
inline constexpr int kDefaultLinearThreads = 256;

/// Round the quotient upward, returning zero for nonpositive counts and treating nonpositive
/// divisors as one.
template <std::integral Count, std::integral Divisor>
[[nodiscard]] MMLTK_HOST_DEVICE constexpr auto ceil_div(Count count, Divisor divisor) noexcept {
  /// Common arithmetic type retaining the quotient before launch limits apply.
  using Wide = std::common_type_t<int, Count, Divisor>;
  if (count <= 0)
    return Wide{0};
  const auto items = static_cast<Wide>(count);
  const auto stride = divisor > 0 ? static_cast<Wide>(divisor) : Wide{1};
  return items / stride + static_cast<Wide>(items % stride != 0);
}

/// Multiply positive dimensions into a signed 64-bit count, returning zero on invalid input or
/// overflow.
template <std::integral... Dimensions>
[[nodiscard]] constexpr std::int64_t linear_item_count(Dimensions... dimensions) noexcept {
  std::int64_t items = 1;
  const auto append = [&](std::int64_t extent) {
    if (extent <= 0 || items > std::numeric_limits<std::int64_t>::max() / extent)
      return false;
    items *= extent;
    return true;
  };
  return ((std::in_range<std::int64_t>(dimensions) &&
           append(static_cast<std::int64_t>(dimensions))) &&
          ...)
             ? items
             : 0;
}

/// Return the required block count or zero for empty or unrepresentable launches.
template <std::integral Result = int, std::integral Count, std::integral Threads = int>
[[nodiscard]] constexpr Result linear_blocks_for(Count count,
                                                 Threads threads = kDefaultLinearThreads) noexcept {
  const auto blocks = ceil_div(count, threads);
  return std::in_range<Result>(blocks) ? static_cast<Result>(blocks) : 0;
}

/// Cover an image and slice count using 16-by-16 blocks and one slice by default.
template <std::integral Width, std::integral Height, std::integral Slices = unsigned>
[[nodiscard]] inline dim3 make_2d_grid(Width width, Height height, dim3 block = dim3(16, 16, 1),
                                       Slices slices = 1U) noexcept {
  return {linear_blocks_for<unsigned>(width, block.x), linear_blocks_for<unsigned>(height, block.y),
          linear_blocks_for<unsigned>(slices, 1)};
}
}  // namespace mmltk::frameworks::gpu::launch
