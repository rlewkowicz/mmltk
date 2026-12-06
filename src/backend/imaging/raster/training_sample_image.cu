#include "detail/training_sample_image_cuda.h"
#include "detail/raster_math.cuh"
#include <cmath>
namespace mmltk::backend::imaging::raster::detail {
namespace {
__global__ void pack_rgb(assist::Image input, assist::Canvas output, std::uint8_t* rgb) {
 const auto index = blockIdx.x * blockDim.x + threadIdx.x;
 if (index >= output.width * output.height) return;
 const auto x = index % output.width, y = index / output.width;
 auto* dst = rgb + 3ULL * index;
 const auto r = output.content;
 if (!r.contains(x, y)) {
  dst[0] = dst[1] = dst[2] = 0;
  return;
 }
 const auto load = [&](int sx, int sy, int c) { return math::pitched_pixel_ptr(input.pixels, input.pitch, sx, sy, input.channels)[input.channels == 3 ? 2 - c : c]; };
 if (r.width == input.width && r.height == input.height) {
  for (int c = 0; c < 3; ++c) dst[c] = load(static_cast<int>(x - r.x), static_cast<int>(y - r.y), c);
  return;
 }
 const float sx = fminf(float(input.width - 1), fmaxf(0.f, (float(x - r.x) + .5f) * float(input.width) / float(r.width) - .5f));
 const float sy = fminf(float(input.height - 1), fmaxf(0.f, (float(y - r.y) + .5f) * float(input.height) / float(r.height) - .5f));
 const int left = int(sx), top = int(sy), right = min(left + 1, input.width - 1), bottom = min(top + 1, input.height - 1);
 for (int c = 0; c < 3; ++c) {
  const auto top_left = static_cast<float>(load(left, top, c));
  const auto bottom_left = static_cast<float>(load(left, bottom, c));
  const float a = top_left + (sx - float(left)) * (float(load(right, top, c)) - top_left);
  const float b = bottom_left + (sx - float(left)) * (float(load(right, bottom, c)) - bottom_left);
  dst[c] = static_cast<std::uint8_t>(roundf(a + (sy - float(top)) * (b - a)));
 }
}
}  // namespace
cudaError_t pack_training_rgb(assist::Image src, assist::Canvas dst, std::uint8_t* rgb, cudaStream_t stream) {
 pack_rgb<<<(dst.width * dst.height + 255) / 256, 256, 0, stream>>>(src, dst, rgb);
 return cudaGetLastError();
}
}  // namespace mmltk::backend::imaging::raster::detail
