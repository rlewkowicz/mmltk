#include "training_sample_image_cuda.h"
#include "backend/imaging/sampling.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cmath>

namespace mmltk::backend::imaging::raster::detail {
namespace {
/// Write packed RGB with black padding, using direct copies at native size and center-aligned
/// bilinear sampling otherwise.
__global__ void pack_rgb(assist::Image input, assist::Canvas output, std::uint8_t* rgb) {
  const auto index = blockIdx.x * blockDim.x + threadIdx.x;
  if (index >= output.width * output.height)
    return;
  const auto x = index % output.width, y = index / output.width;
  auto* dst = rgb + 3ULL * index;
  const auto r = output.content;
  if (!r.contains(x, y)) {
    dst[0] = dst[1] = dst[2] = 0;
    return;
  }
  const auto load = [&](int sx, int sy, int c) {
    return input.descriptor.channel(input.pixels, sx, sy, c);
  };
  if (r.width == input.width && r.height == input.height) {
    for (int c = 0; c < 3; ++c)
      dst[c] = load(static_cast<int>(x - r.x), static_cast<int>(y - r.y), c);
    return;
  }
  const float sx =
      fminf(float(input.width - 1),
            fmaxf(0.f, (float(x - r.x) + .5f) * float(input.width) / float(r.width) - .5f));
  const float sy =
      fminf(float(input.height - 1),
            fmaxf(0.f, (float(y - r.y) + .5f) * float(input.height) / float(r.height) - .5f));
  const auto [left, right, fx] = sampling::bilinear_axis(sx, int(sx), input.width);
  const auto [top, bottom, fy] = sampling::bilinear_axis(sy, int(sy), input.height);
  for (int c = 0; c < 3; ++c) {
    const auto top_left = static_cast<float>(load(left, top, c));
    const auto bottom_left = static_cast<float>(load(left, bottom, c));
    const float a = top_left + fx * (float(load(right, top, c)) - top_left);
    const float b = bottom_left + fx * (float(load(right, bottom, c)) - bottom_left);
    dst[c] = static_cast<std::uint8_t>(roundf(a + fy * (b - a)));
  }
}
}  // namespace

cudaError_t pack_training_rgb(assist::Image src, assist::Canvas dst, std::uint8_t* rgb,
                              cudaStream_t stream) {
  constexpr int threads = frameworks::gpu::launch::kDefaultLinearThreads;
  const auto pixels = std::uint64_t{dst.width} * dst.height;
  if (pixels > UINT32_MAX)
    return cudaErrorInvalidValue;
  pack_rgb<<<frameworks::gpu::launch::linear_blocks_for(pixels, threads), threads, 0, stream>>>(
      src, dst, rgb);
  return cudaGetLastError();
}
}  // namespace mmltk::backend::imaging::raster::detail
