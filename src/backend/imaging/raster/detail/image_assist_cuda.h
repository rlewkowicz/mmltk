#pragma once
#include "src/frameworks/gpu/image/image_types.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include "src/backend/imaging/raster/mask_logits.h"
namespace mmltk::backend::imaging::raster::detail::assist {
struct Image {
 const std::uint8_t* pixels;
 std::size_t pitch;
 int width, height, channels;
 frameworks::gpu::ImagePlaneDescriptor descriptor{};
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
struct EdgeMap {
 const std::uint8_t* pixels{};
 Rect area{};
 bool fill_white = false;
 [[nodiscard]] __host__ __device__ explicit operator bool() const noexcept { return pixels != nullptr; }
 [[nodiscard]] __device__ std::uint8_t at(unsigned x, unsigned y) const noexcept { return pixels && area.contains(x, y) ? pixels[std::size_t(y - area.y) * area.width + x - area.x] : 0; }
 [[nodiscard]] __device__ bool barrier(unsigned x, unsigned y) const noexcept { return pixels && area.contains(x, y) && ((at(x, y) != 0) != fill_white); }
};
struct Layer {
 Image image;
 Rect domain;
 Color color;
 bool use_color;
 EdgeMap edges;
 bool connected;
 bool outside_domain = false;
 const unsigned* detections{};
 bool clip_to_domain = false;
 [[nodiscard]] __host__ __device__ bool contains(unsigned x, unsigned y) const noexcept {
  return (outside_domain != domain.contains(x, y)) && (!detections || detections[std::size_t(y) * image.width + x]);
 }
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
struct MaskOcclusion {
 Rect area;
 std::uint8_t* pixels;
 unsigned order;
 bool occludes;
};
struct MaskOcclusions {
 MaskOcclusion items[candidate_batch];
};
struct MaskBounds {
 struct Target {
  Rect area;
  const std::uint8_t* pixels;
  Rect* bounds;
 } items[candidate_batch];
};
cudaError_t occlude_masks(unsigned width, MaskOcclusions, int count, unsigned* owners, bool claim, cudaStream_t);
struct Partial {
 double mask_sum, box_sum;
 unsigned mask_count, box_count;
};
enum class MaskOperation : std::uint8_t { Add, Subtract, Intersect, Replace, None };
struct ClipRegions {
 Rect items[64];
 unsigned count{};
};
cudaError_t clip_mask(Rect area, std::uint8_t*, ClipRegions, cudaStream_t);
cudaError_t closed_components(Layer, std::uint8_t* eligible, const unsigned* labels, unsigned* open, cudaStream_t);
cudaError_t cleanup_input(Layer, Rect area, const std::uint8_t* mask, const float* field, std::uint8_t* output, cudaStream_t);
cudaError_t cleanup_threshold(Layer, Rect area, const std::uint8_t*, std::uint8_t*, unsigned threshold, cudaStream_t);
struct ComponentScratch {
 unsigned* counts;
 unsigned long long* keys;
 unsigned long long* ranked;
 void* sort;
 std::size_t sort_bytes;
};
struct HintColor {
 float rgb[3];
 unsigned count;
};
inline constexpr unsigned hint_histogram_size = 3 * 256;
cudaError_t hint_color(Layer, Rect, const std::uint8_t*, unsigned* histogram, HintColor*, cudaStream_t);
cudaError_t hint_eligibility(Layer, Rect, const std::uint8_t* envelope, const HintColor*, float tolerance, std::uint8_t*, cudaStream_t);
cudaError_t hint_components(
 Layer, Rect, const std::uint8_t* hint, const std::uint8_t* eligible, const unsigned* labels, unsigned* counts, unsigned long long* largest, bool closed, unsigned* open, cudaStream_t);
cudaError_t hint_apply(Layer, Rect, const std::uint8_t* eligible, const unsigned* labels, const unsigned* counts, const unsigned long long* largest, bool dominant, bool include_edges,
 const std::uint8_t* envelope, const HintColor*, float tolerance, std::uint8_t* output, std::uint8_t* support, cudaStream_t);
cudaError_t mask_preview(Layer, Rect, const std::uint8_t*, float weight, float* field, std::uint8_t* selection, cudaStream_t);
// Marks labels touching an existing mask (including edge/diagonal neighbors),
// then retains every pixel of each marked component, preserving soft weights.
cudaError_t touching_components(Layer, const unsigned* labels, const std::uint8_t* anchor, const float* suppression, bool eight, unsigned* touched, float* selected, cudaStream_t);
cudaError_t island_sort_storage(int count, std::size_t&, cudaStream_t);
cudaError_t cleanup_components(Layer, Rect area, std::uint8_t*, const unsigned* labels, ComponentScratch, bool holes, unsigned maximum, unsigned minimum, cudaStream_t);
cudaError_t segment_open(Rect area, std::uint8_t* mask, std::uint8_t* output, unsigned width, cudaStream_t);
cudaError_t segment_band(Layer, Rect area, const std::uint8_t* mask, unsigned* labels, unsigned* interiors, std::uint8_t* band, unsigned width, bool from_inside, cudaStream_t);
cudaError_t cleanup_apply(Layer, Rect area, const std::uint8_t*, std::uint8_t* mask, float* field, const std::uint8_t* limit, cudaStream_t);
// Called once by the workspace owner before accepting evaluations.
cudaError_t prepare_kernels();
cudaError_t black_white(int pixels, const std::uint8_t* selection, std::uint8_t* rgba, cudaStream_t);
cudaError_t detection_boxes(int width, Candidates, int count, unsigned*, cudaStream_t);
cudaError_t initialize_mask(Candidate, Rect area, std::uint8_t*, cudaStream_t);
cudaError_t mask_membership(Rect area, const std::uint8_t*, float*, cudaStream_t);
cudaError_t refine_mask(Layer, const float* selected, bool inverted, MaskOperation, Rect area, const float* local, std::uint8_t*, cudaStream_t);
cudaError_t mask_bounds(MaskBounds, int count, cudaStream_t);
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
