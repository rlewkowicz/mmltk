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
};
struct Hsv { float hue, saturation, value; };
struct Color { Hsv swatch, core_minus, core_plus, outer_minus, outer_plus; };
struct Seeds {
 // Positive indices add, negative subtract. Store one plus the linear pixel index.
 const int* positions;
 unsigned count;
};
struct Layer {
 Image image;
 Rect domain;
 Color color;
 bool use_color;
 const std::uint8_t* edges;
 bool connected;
};
struct Candidate {
 Rect box;
 const std::uint8_t* binary;
 MaskLogits logits;
 Rect placement, scan;
};
// Small by-value packets avoid host descriptor DMA and frame-sized partial
// reductions. Each block reduces a disjoint stride for one candidate.
inline constexpr int candidate_batch = 16;
int evidence_tiles(int support);
struct Candidates { Candidate items[candidate_batch]; };
struct Partial { double mask_sum, box_sum; unsigned mask_count, box_count; };
cudaError_t pick(Image, int x, int y, Hsv*, cudaStream_t);
cudaError_t luminance(Image, std::uint8_t*, cudaStream_t);
cudaError_t magnitude(int pixels, const short* horizontal, const short* vertical, float scale, float threshold, std::uint8_t*, cudaStream_t);
cudaError_t eligibility(Layer, std::uint8_t*, cudaStream_t);
cudaError_t fold(int pixels, const std::uint8_t* eligible, const unsigned* labels, Seeds, float* selected, cudaStream_t);
cudaError_t accumulate(Layer, const float* selected, bool inverted, float weight, float* sum, float* preview, std::uint8_t* selection, cudaStream_t);
cudaError_t heatmap(int pixels, const float* field, float opacity, std::uint8_t* rgba, cudaStream_t);
cudaError_t evidence(Image, const float* field, const Candidates&, int count, Partial*, float* result, cudaStream_t);
} // namespace mmltk::backend::imaging::raster::detail::assist
