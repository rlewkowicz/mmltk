#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include "src/backend/imaging/raster/mask_logits.h"
namespace mmltk::backend::imaging::raster::detail::assist {
struct Image {
 const std::uint8_t* pixels;
 std::size_t pitch;
 int width, height, channels;
};
struct Rect {
 unsigned x, y, width, height;
 [[nodiscard]] __host__ __device__ bool contains(unsigned px, unsigned py) const noexcept { return px >= x && py >= y && px - x < width && py - y < height; }
};
struct Canvas {
 unsigned width, height;
 Rect content;
};
struct Hsv {
 float hue, saturation, value;
};
struct Color {
 Hsv swatch, core_minus, core_plus, outer_minus, outer_plus;
};
struct Seed {
 int position;
 bool brush;
};
struct Seeds {
 const Seed* values;
 unsigned count;
 float radius, hardness, spread;
 bool criteria;
};
struct Layer {
 Image image;
 Rect domain;
 Color color;
 bool use_color;
 const std::uint8_t* edges;
 bool connected;
 bool outside_domain = false;
 [[nodiscard]] __host__ __device__ bool contains(unsigned x, unsigned y) const noexcept { return outside_domain != domain.contains(x, y); }
};
struct Candidate {
 Rect box;
 const std::uint8_t* binary;
 MaskLogits logits;
 Rect placement, scan;
 [[nodiscard]] __host__ __device__ bool mask_contains(unsigned x, unsigned y) const noexcept {
  if (!placement.contains(x, y)) return false;
  const unsigned px = x - placement.x, py = y - placement.y;
  return binary ? binary[std::size_t(py) * placement.width + px] != 0 : logits.contains(0, px, py, placement.width, placement.height);
 }
};
// Small by-value packets avoid host descriptor DMA and frame-sized partial
// reductions. Each block reduces a disjoint stride for one candidate.
inline constexpr int candidate_batch = 16;
int evidence_tiles(int support);
struct Candidates {
 Candidate items[candidate_batch];
};
struct Partial {
 double mask_sum, box_sum;
 unsigned mask_count, box_count;
};
cudaError_t pick(Image, int x, int y, Hsv*, cudaStream_t);
cudaError_t luminance(Image, std::uint8_t*, cudaStream_t);
cudaError_t magnitude(int pixels, const short* horizontal, const short* vertical, float scale, float threshold, std::uint8_t*, cudaStream_t);
cudaError_t canny_maxima(int width, int height, const short* horizontal, const short* vertical, float threshold, std::uint8_t*, cudaStream_t);
cudaError_t canny_hysteresis(int pixels, const short* horizontal, const short* vertical, float threshold, const unsigned* labels, unsigned* strong, std::uint8_t*, cudaStream_t);
cudaError_t eligibility(Layer, std::uint8_t*, cudaStream_t);
cudaError_t fold(Layer, const std::uint8_t* eligible, const unsigned* labels, Seeds, float* selected, cudaStream_t);
cudaError_t include_edges(Layer, const float*, float*, cudaStream_t);
cudaError_t accumulate(Layer, const float* selected, bool inverted, float weight, float* sum, float* preview, std::uint8_t* selection, cudaStream_t, bool neutral = false);
cudaError_t heatmap(int pixels, const float* field, float opacity, bool monochrome, std::uint8_t* rgba, cudaStream_t);
cudaError_t evidence(Image, const float* field, const Candidates&, int count, Partial*, float* result, cudaStream_t);
}  // namespace mmltk::backend::imaging::raster::detail::assist
