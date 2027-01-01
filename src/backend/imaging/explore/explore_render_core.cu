#include "backend/imaging/raster/image_containment.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include "detail/explore_render_cuda_launch.h"
#include "mask_sample.h"
#include "backend/imaging/sampling.h"
#include "backend/models/rfdetr/augmentation/detail/compiled_annotation_cuda.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "backend/models/rfdetr/augmentation/spatial_erasure.h"

namespace mmltk::backend::imaging::explore::detail {
namespace {
/// Reuse the training projection rules for compiled instance geometry.
namespace projection = models::rfdetr::compiled_annotation;

// CLEANUP-IGNORE: Kernel setup precedes independent Explore and training projections with different outputs.
/// Project bounds and landmarks, retaining inverse mapping and exact runs for transformed mask
/// edges.
__global__ void project_annotation_kernel(models::rfdetr::TargetProjection p,
                                          CompiledAnnotationOutput output) {
  const auto label = p.source().instance(p.ordinal);
  const auto span = p.source().joint_span(p.ordinal, p.joint_capacity);
  projection::support(p, label, [&](projection::Box box, float) {
    ExploreRenderAnnotationDescriptorAbi item{};
    item.box_xyxy[0] = box.x0;
    item.box_xyxy[1] = box.y0;
    item.box_xyxy[2] = box.x1;
    item.box_xyxy[3] = box.y1;
    // The inverse and exact source runs decide mask support. Avoid rounding
    // away transformed edge samples in this optional coarse rejection test.
    item.mask_bounds[2] = item.mask_bounds[3] = 1.F;
    item.mask_present = (label.flags & data::kAnnotationMask) && (!p.donor || p.paste_masked);
    for (unsigned i = 0; i < models::rfdetr::kAugmentationTransformSize; ++i)
      item.inverse[i] = p.inverse[i];
    item.rle_offset = output.run_offset;
    item.rle_count = min(output.run_count, static_cast<unsigned>(label.mask_rle_pairs));
    item.joint_offset = output.joint_offset;
    item.joint_count = span.count;
    item.card_index = output.card;
    item.class_id = label.class_id;
    item.occluder_index = static_cast<int>(p.occluder);
    *output.annotation = item;
  });
  for (unsigned i = threadIdx.x; i < output.run_count; i += blockDim.x)
    output.runs[output.run_offset + i] = p.source().run(label, i);
  for (unsigned i = threadIdx.x; i < p.joint_capacity; i += blockDim.x)
    output.joints[output.joint_offset + i] = {};
  __syncthreads();
  projection::joints(
      p,
      [&](unsigned target, float x, float y, data::catalog::KeypointVisibility visibility) {
        output.joints[output.joint_offset + target] = {x, y, visibility};
      },
      label, span);
}

/// Copy category connections, marking unreadable endpoints with maximum unsigned 16-bit indices.
__global__ void project_edges_kernel(data::SemanticSlice slice, unsigned category, unsigned count,
                                     ExploreRenderEdgeAbi* edges) {
  for (unsigned i = threadIdx.x; i < count; i += blockDim.x) {
    std::uint16_t first{}, second{};
    edges[i] = slice.edge(category, count, i, first, second)
                   ? ExploreRenderEdgeAbi{first, second}
                   : ExploreRenderEdgeAbi{UINT16_MAX, UINT16_MAX};
  }
}
}  // namespace

cudaError_t project_compiled_annotation_cuda(const models::rfdetr::TargetProjection& p,
                                             CompiledAnnotationOutput output, cudaStream_t stream) {
  if (!p.valid() || !output.annotation || (p.joint_capacity && !output.joints) ||
      (output.run_count && !output.runs))
    return cudaErrorInvalidValue;
  project_annotation_kernel<<<1, 256, 0, stream>>>(p, output);
  return cudaGetLastError();
}

cudaError_t project_compiled_edges_cuda(const data::SemanticSlice& slice, unsigned category,
                                        unsigned count, ExploreRenderEdgeAbi* edges,
                                        cudaStream_t stream) {
  if (!slice.valid_edges(category, count) || (count && !edges))
    return cudaErrorInvalidValue;
  project_edges_kernel<<<1, 128, 0, stream>>>(slice, category, count, edges);
  return cudaGetLastError();
}

namespace {
// Translation-unit syntax only: conversion operands are evaluated once, with
// standard cast semantics and CUDA qualifiers visible in their one expansion.
/// Mark local device helpers for forced inlining and checked return use.
#define MMLTK_DEVICE_FN [[nodiscard]] __device__ __forceinline__
/// Convert one evaluated operand to floating point with standard cast semantics.
#define MMLTK_FLOAT(...) static_cast<float>(__VA_ARGS__)
/// Convert one evaluated operand to an integer with standard cast semantics.
#define MMLTK_INT(...) static_cast<int>(__VA_ARGS__)
/// Shared fill color outside contained gallery images.
using mmltk::backend::imaging::raster::kAtlasPadding;
/// Test normalized image samples against augmentation cutouts.
using mmltk::backend::models::rfdetr::augment_math::erases_sample;

/// Borrow four-byte pixels starting at the indicated row offset in bytes.
MMLTK_DEVICE_FN const uchar4* rgba_row(const std::uint8_t* data,
                                       const std::size_t byte_offset) noexcept {
  return reinterpret_cast<const uchar4*>(data + byte_offset);
}

/// Device view of one instance’s projected bounds and mask location.
using ExploreRenderAnnotationDescriptor = ExploreRenderAnnotationDescriptorAbi;
/// Card count and base-plane controls shared across tile kernels.
using ExploreRenderAtlasView = ExploreRenderAtlasViewAbi;
/// Thumbnail source and placement used by tile threads.
using ExploreRenderCardDescriptor = ExploreRenderCardDescriptorAbi;
/// Palette, visibility and skeleton topology accessed by class.
using ExploreRenderClassDescriptor = ExploreRenderClassDescriptorAbi;
/// Source crop supplied to dedicated image kernels.
using ExploreRenderDetailView = ExploreRenderDetailViewAbi;
/// Packed start and length pair searched for mask membership.
using ExploreRenderRlePair = ExploreRenderRlePairAbi;
/// Borrowed device arrays and their element limits.
using ExploreRenderScratchView = ExploreRenderScratchViewAbi;
/// Live descriptor counts and enabled overlay passes.
using ExploreRenderSemanticView = ExploreRenderSemanticViewAbi;
/// Pitched output surface passed by value at launch.
using ExploreRenderTargetView = ExploreRenderTargetViewAbi;
/// Viewport generation and launch bounds for tile work.
using ExploreRenderTileBatchView = ExploreRenderTileBatchViewAbi;
/// Destination patch and source index for one card.
using ExploreRenderTileDescriptor = ExploreRenderTileDescriptorAbi;

/// Kernel-local representation of a writable RGBA surface.
struct Target final {
  /// Address of the first destination byte.
  std::uint8_t* data = nullptr;
  /// Byte spacing between destination rows.
  std::size_t pitch = 0U;
  /// Active pixel columns excluding padding.
  std::uint32_t width = 0U;
  /// Active destination scanlines.
  std::uint32_t height = 0U;
};

/// Copy surface geometry and address without transferring ownership.
MMLTK_DEVICE_FN Target target_view(const ExploreRenderTargetView view) noexcept {
  return {view.data, view.pitch_bytes, view.width, view.height};
}

/// Compute a linear pixel index and report whether it lies inside the target.
template <class Index>
MMLTK_DEVICE_FN bool target_thread_index(const Target target, Index& index) noexcept {
  index = static_cast<Index>(blockIdx.x) * blockDim.x + threadIdx.x;
  return index < static_cast<Index>(target.width) * target.height;
}

/// Convert an in-range thread index to destination column and row.
MMLTK_DEVICE_FN bool target_thread_pixel(const Target target, std::uint32_t& x,
                                         std::uint32_t& y) noexcept {
  std::uint64_t index;
  if (!target_thread_index(target, index))
    return false;
  x = static_cast<std::uint32_t>(index % target.width);
  y = static_cast<std::uint32_t>(index / target.width);
  return true;
}

/// Apply the signed row offset for the annotation plane only.
MMLTK_DEVICE_FN ExploreRenderTileDescriptor
tile_for_plane(ExploreRenderTileDescriptor tile, const ExploreRenderAtlasView view) noexcept {
  if (view.draw_base == 0U)
    tile.destination_y = static_cast<std::uint32_t>(static_cast<std::int64_t>(tile.destination_y) +
                                                    tile.semantic_y_offset);
  return tile;
}

/// Require a nonempty patch wholly within the target.
MMLTK_DEVICE_FN bool tile_fits(const ExploreRenderTileDescriptor& tile,
                               const Target target) noexcept {
  return tile.destination_width && tile.destination_height && tile.destination_x < target.width &&
         tile.destination_y < target.height &&
         tile.destination_width <= target.width - tile.destination_x &&
         tile.destination_height <= target.height - tile.destination_y;
}

/// Expand the indexed RGB triplet to opaque device color.
MMLTK_DEVICE_FN uchar4 class_colour(const ExploreRenderClassDescriptor* classes,
                                    const std::uint16_t class_id) noexcept {
  const auto& color = classes[class_id].color;
  return make_uchar4(color[0], color[1], color[2], 255U);
}

/// Check class storage, index bounds and the visibility flag.
MMLTK_DEVICE_FN bool class_visible(const ExploreRenderClassDescriptor* classes,
                                   const std::uint32_t class_count,
                                   const std::uint16_t class_id) noexcept {
  return classes != nullptr && class_id < class_count && classes[class_id].visible != 0U;
}

/// Clamp a unit sample and round it to an eight-bit channel.
MMLTK_DEVICE_FN unsigned char to_byte(const float value) noexcept {
  return static_cast<unsigned char>(__float2int_rn(fminf(1.0F, fmaxf(0.0F, value)) * 255.0F));
}

/// Read a planar channel from compiled backing or the direct float buffer.
MMLTK_DEVICE_FN float read_nchw(const float* pixels, const data::CompiledSlice& slice,
                                const std::uint32_t width, const std::uint32_t height,
                                const std::uint32_t channel, const int x, const int y) noexcept {
  const int clamped_x = max(0, min(MMLTK_INT(width) - 1, x));
  const int clamped_y = max(0, min(MMLTK_INT(height) - 1, y));
  const std::size_t plane = static_cast<std::size_t>(width) * height;
  const auto index = static_cast<std::size_t>(channel) * plane +
                     static_cast<std::size_t>(clamped_y) * width +
                     static_cast<std::size_t>(clamped_x);
  return slice.bytes ? slice.pixel(static_cast<unsigned>(index)) : pixels[index];
}

/// Interpolate four neighboring samples of one planar channel.
MMLTK_DEVICE_FN float sample_nchw(const float* pixels, const data::CompiledSlice& slice,
                                  const std::uint32_t width, const std::uint32_t height,
                                  const std::uint32_t channel, const float x,
                                  const float y) noexcept {
  const auto [x0, x1, fx] = sampling::bilinear_axis(x, MMLTK_INT(floorf(x)), MMLTK_INT(width));
  const auto [y0, y1, fy] = sampling::bilinear_axis(y, MMLTK_INT(floorf(y)), MMLTK_INT(height));
  const float a = read_nchw(pixels, slice, width, height, channel, x0, y0);
  const float b = read_nchw(pixels, slice, width, height, channel, x1, y0);
  const float c = read_nchw(pixels, slice, width, height, channel, x0, y1);
  const float d = read_nchw(pixels, slice, width, height, channel, x1, y1);
  const float top = fmaf(fx, b - a, a);
  const float bottom = fmaf(fx, d - c, c);
  return fmaf(fy, bottom - top, top);
}

/// Write one RGBA pixel using the destination byte pitch.
__device__ __forceinline__ void store(const Target target, const int x, const int y,
                                      const uchar4 value) noexcept {
  auto* row = reinterpret_cast<uchar4*>(target.data + static_cast<std::size_t>(y) * target.pitch);
  row[x] = value;
}

/// Test transformed foreground support within the available run capacity.
MMLTK_DEVICE_FN bool rle_contains(const ExploreRenderRlePair* pairs,
                                  const ExploreRenderAnnotationDescriptor& annotation,
                                  const std::uint32_t rle_capacity, const std::uint32_t width,
                                  const std::uint32_t height, const float x,
                                  const float y) noexcept {
  return sample_annotation_mask(pairs, annotation, rle_capacity, width, height, x, y);
}

/// Blend the class tint into normalized color at 36 percent opacity.
__device__ __forceinline__ void blend_mask(float& red, float& green, float& blue,
                                           const uchar4 colour) noexcept {
  constexpr float alpha = 0.36F;
  constexpr float scale = 1.0F / 255.0F;
  red = fmaf(alpha, MMLTK_FLOAT(colour.x) * scale - red, red);
  green = fmaf(alpha, MMLTK_FLOAT(colour.y) * scale - green, green);
  blue = fmaf(alpha, MMLTK_FLOAT(colour.z) * scale - blue, blue);
}

/// Composite visible mask hits in order, skipping pixels covered by an occluder.
MMLTK_DEVICE_FN bool apply_masks(
    float& red, float& green, float& blue, float& alpha,
    const ExploreRenderAnnotationDescriptor* annotations, const ExploreRenderRlePair* pairs,
    const ExploreRenderClassDescriptor* classes, const std::uint32_t annotation_offset,
    const std::uint32_t annotation_count, const std::uint32_t annotation_capacity,
    const std::uint32_t rle_capacity, const std::uint32_t class_count, const std::uint32_t width,
    const std::uint32_t height, const float x, const float y) noexcept {
  if (annotations == nullptr || annotation_offset > annotation_capacity ||
      annotation_count > annotation_capacity - annotation_offset) {
    return false;
  }
  bool applied = false;
  for (std::uint32_t local = 0U; local < annotation_count; ++local) {
    const auto& annotation = annotations[annotation_offset + local];
    if (!class_visible(classes, class_count, annotation.class_id) ||
        !rle_contains(pairs, annotation, rle_capacity, width, height, x, y)) {
      continue;
    }
    if (annotation.occluder_index >= 0 &&
        static_cast<std::uint32_t>(annotation.occluder_index) < annotation_capacity) {
      const auto& occluder = annotations[annotation.occluder_index];
      if (sample_annotation_support(pairs, occluder, rle_capacity, width, height, x, y))
        continue;
    }
    blend_mask(red, green, blue, class_colour(classes, annotation.class_id));
    alpha = 0.36F + alpha * 0.64F;
    applied = true;
  }
  return applied;
}

/// Convert accumulated coverage back to straight RGBA when any mask contributes.
__device__ __forceinline__ void apply_pixel_masks(
    uchar4& output, const ExploreRenderAnnotationDescriptor* annotations,
    const ExploreRenderRlePair* pairs, const ExploreRenderClassDescriptor* classes,
    const std::uint32_t annotation_offset, const std::uint32_t annotation_count,
    const std::uint32_t annotation_capacity, const ExploreRenderSemanticView semantics,
    const std::uint32_t width, const std::uint32_t height, const float x, const float y) noexcept {
  float red = MMLTK_FLOAT(output.x) / 255.0F;
  float green = MMLTK_FLOAT(output.y) / 255.0F;
  float blue = MMLTK_FLOAT(output.z) / 255.0F;
  float alpha = MMLTK_FLOAT(output.w) / 255.0F;
  const bool mask_applied = apply_masks(
      red, green, blue, alpha, annotations, pairs, classes, annotation_offset, annotation_count,
      annotation_capacity, semantics.rle_count, semantics.class_count, width, height, x, y);
  if (mask_applied && alpha > 0.0F) {
    output = make_uchar4(to_byte(red / alpha), to_byte(green / alpha), to_byte(blue / alpha),
                         to_byte(alpha));
  }
}

/// Sample contained crops and masks for current tiles, filling placeholders and padding
/// deterministically.
__global__ void atlas_tile_base_kernel(
    const ExploreRenderTargetView target_view_value, const ExploreRenderCardDescriptor* cards,
    const ExploreRenderAnnotationDescriptor* annotations, const ExploreRenderRlePair* pairs,
    const ExploreRenderClassDescriptor* classes, const ExploreRenderTileDescriptor* tiles,
    const ExploreRenderAtlasView view, const ExploreRenderTileBatchView batch,
    const ExploreRenderSemanticView semantics, const std::uint32_t annotation_capacity) {
  const Target target = target_view(target_view_value);
  const std::uint32_t tile_index = blockIdx.z;
  if (tile_index >= batch.tile_count)
    return;
  const auto tile = tile_for_plane(tiles[tile_index], view);
  if (tile.generation.viewport != batch.viewport_generation || !tile_fits(tile, target)) {
    return;
  }
  unsigned local_x, local_y;
  if (!frameworks::gpu::launch::pixel_xy_in_bounds(tile.destination_width, tile.destination_height,
                                                   local_x, local_y))
    return;
  const std::uint32_t x = tile.destination_x + local_x;
  const std::uint32_t y = tile.destination_y + local_y;
  if (x >= target.width || y >= target.height)
    return;
  uchar4 output = view.draw_base != 0U ? make_uchar4(kAtlasPadding.r, kAtlasPadding.g,
                                                     kAtlasPadding.b, kAtlasPadding.a)
                                       : make_uchar4(0U, 0U, 0U, 0U);
  if (tile.placeholder != 0U || tile.card_index >= view.card_count ||
      cards[tile.card_index].placeholder != 0U) {
    store(target, MMLTK_INT(x), MMLTK_INT(y), output);
    return;
  }
  const auto card = cards[tile.card_index];
  if (card.source_width == 0U || card.source_height == 0U || card.crop_width == 0U ||
      card.crop_height == 0U || card.crop_x >= card.source_width ||
      card.crop_y >= card.source_height || card.crop_width > card.source_width - card.crop_x ||
      card.crop_height > card.source_height - card.crop_y) {
    store(target, MMLTK_INT(x), MMLTK_INT(y), output);
    return;
  }
  const std::uint32_t image_x = tile.destination_x + card.image_x;
  const std::uint32_t image_y = tile.destination_y + card.image_y;
  if (x < image_x || y < image_y || x >= image_x + card.image_width ||
      y >= image_y + card.image_height) {
    store(target, MMLTK_INT(x), MMLTK_INT(y), output);
    return;
  }
  const float source_x = MMLTK_FLOAT(card.crop_x) + (MMLTK_FLOAT(x - image_x) + 0.5F) *
                                                        MMLTK_FLOAT(card.crop_width) /
                                                        MMLTK_FLOAT(card.image_width);
  const float source_y = MMLTK_FLOAT(card.crop_y) + (MMLTK_FLOAT(y - image_y) + 0.5F) *
                                                        MMLTK_FLOAT(card.crop_height) /
                                                        MMLTK_FLOAT(card.image_height);
  const float normalized_x = source_x / MMLTK_FLOAT(card.source_width);
  const float normalized_y = source_y / MMLTK_FLOAT(card.source_height);
  if (view.draw_base != 0U && (card.pixels != nullptr || card.slice.bytes)) {
    const float sample_x = fminf(MMLTK_FLOAT(card.crop_x + card.crop_width - 1U),
                                 fmaxf(MMLTK_FLOAT(card.crop_x), source_x - 0.5F));
    const float sample_y = fminf(MMLTK_FLOAT(card.crop_y + card.crop_height - 1U),
                                 fmaxf(MMLTK_FLOAT(card.crop_y), source_y - 0.5F));
    output = make_uchar4(to_byte(sample_nchw(card.pixels, card.slice, card.source_width,
                                             card.source_height, 0U, sample_x, sample_y)),
                         to_byte(sample_nchw(card.pixels, card.slice, card.source_width,
                                             card.source_height, 1U, sample_x, sample_y)),
                         to_byte(sample_nchw(card.pixels, card.slice, card.source_width,
                                             card.source_height, 2U, sample_x, sample_y)),
                         255U);
  }
  if (semantics.show_masks != 0U && card.annotation_count != 0U &&
      !erases_sample(card.erasure, normalized_x, normalized_y, card.source_width,
                     card.source_height)) {
    apply_pixel_masks(output, annotations, pairs, classes, card.annotation_offset,
                      card.annotation_count, annotation_capacity, semantics, card.source_width,
                      card.source_height, normalized_x, normalized_y);
  }
  store(target, MMLTK_INT(x), MMLTK_INT(y), output);
}

/// Sample the selected crop and its unerased mask coverage across the detail target.
__global__ void detail_base_kernel(const ExploreRenderTargetView target_view_value,
                                   const ExploreRenderDetailView view,
                                   const ExploreRenderAnnotationDescriptor* annotations,
                                   const ExploreRenderRlePair* pairs,
                                   const ExploreRenderClassDescriptor* classes,
                                   const ExploreRenderSemanticView semantics,
                                   const std::uint32_t annotation_capacity) {
  const Target target = target_view(target_view_value);
  std::uint32_t x, y;
  if (!target_thread_pixel(target, x, y))
    return;
  uchar4 output =
      view.draw_base != 0U ? make_uchar4(0U, 0U, 0U, 255U) : make_uchar4(0U, 0U, 0U, 0U);
  const float normalized_x = (MMLTK_FLOAT(x) + 0.5F) / MMLTK_FLOAT(target.width);
  const float normalized_y = (MMLTK_FLOAT(y) + 0.5F) / MMLTK_FLOAT(target.height);
  const float source_x =
      MMLTK_FLOAT(view.crop_x) + normalized_x * MMLTK_FLOAT(view.crop_width) - 0.5F;
  const float source_y =
      MMLTK_FLOAT(view.crop_y) + normalized_y * MMLTK_FLOAT(view.crop_height) - 0.5F;
  if (view.draw_base != 0U && (view.pixels != nullptr || view.slice.bytes)) {
    output = make_uchar4(to_byte(sample_nchw(view.pixels, view.slice, view.source_width,
                                             view.source_height, 0U, source_x, source_y)),
                         to_byte(sample_nchw(view.pixels, view.slice, view.source_width,
                                             view.source_height, 1U, source_x, source_y)),
                         to_byte(sample_nchw(view.pixels, view.slice, view.source_width,
                                             view.source_height, 2U, source_x, source_y)),
                         255U);
  }
  const float mask_x = (source_x + 0.5F) / MMLTK_FLOAT(view.source_width);
  const float mask_y = (source_y + 0.5F) / MMLTK_FLOAT(view.source_height);
  if (semantics.show_masks != 0U && semantics.annotation_count != 0U &&
      !erases_sample(view.erasure, mask_x, mask_y, view.source_width, view.source_height)) {
    apply_pixel_masks(output, annotations, pairs, classes, 0U, semantics.annotation_count,
                      annotation_capacity, semantics, view.source_width, view.source_height, mask_x,
                      mask_y);
  }
  store(target, MMLTK_INT(x), MMLTK_INT(y), output);
}

/// Round half-open bounds outward and clip a one-pixel exterior stroke without moving it onto
/// foreground.
__device__ __forceinline__ void draw_box_edges(
    const Target target, const ExploreRenderAnnotationDescriptor annotation,
    const std::uint32_t offset_x, const std::uint32_t offset_y, const float scale_x,
    const float scale_y, const float source_origin_x, const float source_origin_y,
    const float source_extent_x, const float source_extent_y, const std::uint32_t clip_x,
    const std::uint32_t clip_y, const std::uint32_t clip_width, const std::uint32_t clip_height,
    const ExploreRenderClassDescriptor* classes, const std::uint32_t class_count) noexcept {
  if (!class_visible(classes, class_count, annotation.class_id))
    return;
  const float x0_normalized =
      fmaxf(0.0F, fminf(1.0F, (annotation.box_xyxy[0] - source_origin_x) / source_extent_x));
  const float y0_normalized =
      fmaxf(0.0F, fminf(1.0F, (annotation.box_xyxy[1] - source_origin_y) / source_extent_y));
  const float x1_normalized =
      fmaxf(0.0F, fminf(1.0F, (annotation.box_xyxy[2] - source_origin_x) / source_extent_x));
  const float y1_normalized =
      fmaxf(0.0F, fminf(1.0F, (annotation.box_xyxy[3] - source_origin_y) / source_extent_y));
  if (x1_normalized <= x0_normalized || y1_normalized <= y0_normalized)
    return;
  // Object bounds are half-open pixel edges. Round the projected support
  // outward, then put the one-pixel stroke wholly outside it. Clipping below
  // discards an off-image stroke instead of moving it onto foreground.
  const int x0 = MMLTK_INT(floorf(MMLTK_FLOAT(offset_x) + x0_normalized * scale_x)) - 1;
  const int y0 = MMLTK_INT(floorf(MMLTK_FLOAT(offset_y) + y0_normalized * scale_y)) - 1;
  const int x1 = MMLTK_INT(ceilf(MMLTK_FLOAT(offset_x) + x1_normalized * scale_x));
  const int y1 = MMLTK_INT(ceilf(MMLTK_FLOAT(offset_y) + y1_normalized * scale_y));
  const auto width = static_cast<std::uint32_t>(max(1, x1 - x0 + 1));
  const auto height = static_cast<std::uint32_t>(max(1, y1 - y0 + 1));
  const std::uint32_t edge_pixels = 2U * width + 2U * height;
  for (std::uint32_t edge_index = threadIdx.x; edge_index < edge_pixels; edge_index += blockDim.x) {
    int x = 0;
    int y = 0;
    if (edge_index < width) {
      x = x0 + MMLTK_INT(edge_index);
      y = y0;
    } else if (edge_index < 2U * width) {
      x = x0 + MMLTK_INT(edge_index - width);
      y = y1;
    } else if (edge_index < 2U * width + height) {
      x = x0;
      y = y0 + MMLTK_INT(edge_index - 2U * width);
    } else {
      x = x1;
      y = y0 + MMLTK_INT(edge_index - 2U * width - height);
    }
    if (x >= MMLTK_INT(clip_x) && y >= MMLTK_INT(clip_y) && x < MMLTK_INT(clip_x + clip_width) &&
        y < MMLTK_INT(clip_y + clip_height) && x < MMLTK_INT(target.width) &&
        y < MMLTK_INT(target.height)) {
      store(target, x, y, class_colour(classes, annotation.class_id));
    }
  }
}

/// Draw class-visible outlines for current non-placeholder atlas tiles.
__global__ void atlas_tile_box_kernel(
    const ExploreRenderTargetView target_view_value, const ExploreRenderCardDescriptor* cards,
    const ExploreRenderAnnotationDescriptor* annotations,
    const ExploreRenderClassDescriptor* classes, const ExploreRenderTileDescriptor* tiles,
    const ExploreRenderAtlasView view, const ExploreRenderTileBatchView batch,
    const ExploreRenderSemanticView semantics, const std::uint32_t annotation_capacity) {
  const Target target = target_view(target_view_value);
  const std::uint32_t tile_index = blockIdx.z;
  if (tile_index >= batch.tile_count || semantics.show_boxes == 0U)
    return;
  const auto tile = tile_for_plane(tiles[tile_index], view);
  if (tile.generation.viewport != batch.viewport_generation || tile.placeholder != 0U ||
      tile.card_index >= view.card_count || !tile_fits(tile, target) ||
      cards[tile.card_index].placeholder != 0U) {
    return;
  }
  const auto card = cards[tile.card_index];
  if (card.source_width == 0U || card.source_height == 0U || card.crop_width == 0U ||
      card.crop_height == 0U || card.annotation_offset > annotation_capacity ||
      card.annotation_count > annotation_capacity - card.annotation_offset) {
    return;
  }
  const std::uint32_t image_x = tile.destination_x + card.image_x;
  const std::uint32_t image_y = tile.destination_y + card.image_y;
  for (std::uint32_t local = 0U; local < card.annotation_count; ++local) {
    const auto annotation = annotations[card.annotation_offset + local];
    draw_box_edges(
        target, annotation, image_x, image_y, MMLTK_FLOAT(card.image_width),
        MMLTK_FLOAT(card.image_height), MMLTK_FLOAT(card.crop_x) / MMLTK_FLOAT(card.source_width),
        MMLTK_FLOAT(card.crop_y) / MMLTK_FLOAT(card.source_height),
        MMLTK_FLOAT(card.crop_width) / MMLTK_FLOAT(card.source_width),
        MMLTK_FLOAT(card.crop_height) / MMLTK_FLOAT(card.source_height), image_x, image_y,
        min(card.image_width, tile.destination_width - min(card.image_x, tile.destination_width)),
        min(card.image_height,
            tile.destination_height - min(card.image_y, tile.destination_height)),
        classes, semantics.class_count);
    __syncthreads();
  }
}

/// Map full-canvas boxes through the crop, completing each outline before overlapping writes from
/// the next instance.
__global__ void detail_box_kernel(const ExploreRenderTargetView target_view_value,
                                  const ExploreRenderAnnotationDescriptor* annotations,
                                  const ExploreRenderClassDescriptor* classes,
                                  const ExploreRenderDetailView view,
                                  const ExploreRenderSemanticView semantics) {
  const Target target = target_view(target_view_value);
  if (semantics.show_boxes == 0U)
    return;
  // Detail annotations are expressed in the full model-image coordinate
  // space; map them into the selected letterboxed crop before drawing.
  const auto source_width = MMLTK_FLOAT(view.source_width);
  const auto source_height = MMLTK_FLOAT(view.source_height);
  // One block owns the detail overlay. Keep each outline parallel, but
  // finish its writes before a later annotation paints overlapping pixels.
  for (std::uint32_t annotation_index = 0U; annotation_index < semantics.annotation_count;
       ++annotation_index) {
    draw_box_edges(target, annotations[annotation_index], 0U, 0U, MMLTK_FLOAT(target.width),
                   MMLTK_FLOAT(target.height), MMLTK_FLOAT(view.crop_x) / source_width,
                   MMLTK_FLOAT(view.crop_y) / source_height,
                   MMLTK_FLOAT(view.crop_width) / source_width,
                   MMLTK_FLOAT(view.crop_height) / source_height, 0U, 0U, target.width,
                   target.height, classes, semantics.class_count);
    __syncthreads();
  }
}

/// Project annotated joints and valid connections, distinguishing solid visible markers from
/// occluded rings.
__device__ void draw_skeleton(const Target target,
                              const ExploreRenderAnnotationDescriptor& annotation,
                              const ExploreRenderScratchView scratch,
                              const ExploreRenderSemanticView semantics, const float origin_x,
                              const float origin_y, const float extent_x, const float extent_y,
                              const std::uint32_t destination_x, const std::uint32_t destination_y,
                              const std::uint32_t width, const std::uint32_t height) {
  if (!class_visible(scratch.classes, semantics.class_count, annotation.class_id) ||
      !scratch.joints || annotation.joint_count == 0 ||
      annotation.joint_offset > scratch.capacities.joints ||
      annotation.joint_count > scratch.capacities.joints - annotation.joint_offset)
    return;
  const auto* joints =
      static_cast<const ExploreRenderJointAbi*>(scratch.joints) + annotation.joint_offset;
  const auto category = scratch.classes[annotation.class_id];
  if (category.edge_offset > scratch.capacities.edges ||
      category.edge_count > scratch.capacities.edges - category.edge_offset)
    return;
  const auto color = class_colour(scratch.classes, annotation.class_id);
  const auto active = [&](const ExploreRenderJointAbi point) {
    return point.visibility != 0 && isfinite(point.x) && isfinite(point.y) && point.x >= origin_x &&
           point.y >= origin_y && point.x <= origin_x + extent_x && point.y <= origin_y + extent_y;
  };
  const auto pixel = [&](const ExploreRenderJointAbi point) {
    return make_int2(__float2int_rn(MMLTK_FLOAT(destination_x) +
                                    (point.x - origin_x) * MMLTK_FLOAT(width) / extent_x),
                     __float2int_rn(MMLTK_FLOAT(destination_y) +
                                    (point.y - origin_y) * MMLTK_FLOAT(height) / extent_y));
  };
  const auto write = [&](int x, int y) {
    if (x >= MMLTK_INT(destination_x) && y >= MMLTK_INT(destination_y) &&
        x < MMLTK_INT(destination_x + width) && y < MMLTK_INT(destination_y + height) &&
        x < MMLTK_INT(target.width) && y < MMLTK_INT(target.height))
      store(target, x, y, color);
  };
  for (std::uint32_t joint = threadIdx.x; joint < annotation.joint_count; joint += blockDim.x) {
    if (!active(joints[joint]))
      continue;
    const auto point = pixel(joints[joint]);
    for (int y = -2; y <= 2; ++y)
      for (int x = -2; x <= 2; ++x)
        if (x * x + y * y <= 4 && (joints[joint].visibility == 2 || x * x + y * y >= 2))
          write(point.x + x, point.y + y);
  }
  for (std::uint32_t edge = threadIdx.x; edge < category.edge_count; edge += blockDim.x) {
    const auto indices = scratch.edges[category.edge_offset + edge];
    if (indices.first >= annotation.joint_count || indices.second >= annotation.joint_count ||
        !active(joints[indices.first]) || !active(joints[indices.second]))
      continue;
    const auto first = pixel(joints[indices.first]), second = pixel(joints[indices.second]);
    const int steps = max(abs(second.x - first.x), abs(second.y - first.y));
    for (int step = 0; step <= steps; ++step) {
      const float amount = steps == 0 ? 0.0F : MMLTK_FLOAT(step) / MMLTK_FLOAT(steps);
      write(__float2int_rn(MMLTK_FLOAT(first.x) + amount * MMLTK_FLOAT(second.x - first.x)),
            __float2int_rn(MMLTK_FLOAT(first.y) + amount * MMLTK_FLOAT(second.y - first.y)));
    }
  }
}

/// Draw skeletons for current tiles with valid source and crop geometry.
__global__ void atlas_skeleton_kernel(const ExploreRenderTargetView target_value,
                                      const ExploreRenderScratchView scratch,
                                      const ExploreRenderAtlasView view,
                                      const ExploreRenderTileBatchView batch,
                                      const ExploreRenderSemanticView semantics) {
  const auto index = blockIdx.x;
  if (index >= batch.tile_count)
    return;
  const auto target = target_view(target_value);
  const auto tile = tile_for_plane(scratch.tiles[index], view);
  if (tile.placeholder || tile.generation.viewport != batch.viewport_generation ||
      tile.card_index >= scratch.capacities.cards)
    return;
  const auto card = scratch.cards[tile.card_index];
  if (card.placeholder || card.crop_width == 0 || card.crop_height == 0 ||
      card.annotation_offset > scratch.capacities.annotations ||
      card.annotation_count > scratch.capacities.annotations - card.annotation_offset)
    return;
  for (std::uint32_t instance = 0; instance < card.annotation_count; ++instance) {
    draw_skeleton(
        target, scratch.annotations[card.annotation_offset + instance], scratch, semantics,
        MMLTK_FLOAT(card.crop_x), MMLTK_FLOAT(card.crop_y), MMLTK_FLOAT(card.crop_width),
        MMLTK_FLOAT(card.crop_height), tile.destination_x + card.image_x,
        tile.destination_y + card.image_y,
        min(card.image_width, tile.destination_width - min(card.image_x, tile.destination_width)),
        min(card.image_height,
            tile.destination_height - min(card.image_y, tile.destination_height)));
    __syncthreads();
  }
}

/// Overlay selected-image poses in the displayed crop.
__global__ void detail_skeleton_kernel(const ExploreRenderTargetView target_value,
                                       const ExploreRenderScratchView scratch,
                                       const ExploreRenderDetailView view,
                                       const ExploreRenderSemanticView semantics) {
  for (std::uint32_t instance = 0U; instance < semantics.annotation_count; ++instance) {
    draw_skeleton(target_view(target_value), scratch.annotations[instance], scratch, semantics,
                  MMLTK_FLOAT(view.crop_x), MMLTK_FLOAT(view.crop_y), MMLTK_FLOAT(view.crop_width),
                  MMLTK_FLOAT(view.crop_height), 0, 0, target_value.width, target_value.height);
    __syncthreads();
  }
}

/// Atomically add one for each active pixel whose alpha is nonzero.
__global__ void count_nonzero_alpha_kernel(const ExploreRenderTargetView target_view_value,
                                           unsigned long long* count) {
  const Target target = target_view(target_view_value);
  std::uint64_t index;
  if (!target_thread_index(target, index))
    return;
  const auto* row = rgba_row(target.data, (index / target.width) * target.pitch);
  if (row[index % target.width].w != 0U)
    atomicAdd(count, 1ULL);
}

/// Accumulate packed RGBA multiplied by the one-based row-major index.
__global__ void checksum_pixels_kernel(const ExploreRenderTargetView target_view_value,
                                       unsigned long long* checksum) {
  const Target target = target_view(target_view_value);
  unsigned long long index;
  if (!target_thread_index(target, index))
    return;
  const auto* row = rgba_row(target.data, (index / target.width) * target.pitch);
  const uchar4 pixel = row[index % target.width];
  const unsigned long long packed = static_cast<unsigned long long>(pixel.x) |
                                    (static_cast<unsigned long long>(pixel.y) << 8U) |
                                    (static_cast<unsigned long long>(pixel.z) << 16U) |
                                    (static_cast<unsigned long long>(pixel.w) << 24U);
  atomicAdd(checksum, packed * (index + 1ULL));
}

/// Check nonblack content, expected padding and both sides of reference transitions, then count
/// semantic alpha on box edges and inside the box.
__global__ void probe_rendered_card_kernel(const ExploreRenderTargetView clean_view,
                                           const ExploreRenderTargetView semantic_view,
                                           const ExploreRenderedCardProbeAbi probe,
                                           unsigned long long* counts) {
  const Target clean = target_view(clean_view);
  const Target semantic = target_view(semantic_view);
  std::uint32_t x, y;
  if (!target_thread_pixel(clean, x, y))
    return;
  const auto* clean_row = rgba_row(clean.data, static_cast<std::size_t>(y) * clean.pitch);
  const auto* semantic_row = rgba_row(semantic.data, static_cast<std::size_t>(y) * semantic.pitch);
  const uchar4 clean_pixel = clean_row[x];
  const uchar4 semantic_pixel = semantic_row[x];
  const std::uint32_t content_right = probe.content_x + probe.content_width;
  const std::uint32_t content_bottom = probe.content_y + probe.content_height;
  const bool in_content =
      x >= probe.content_x && y >= probe.content_y && x < content_right && y < content_bottom;
  if (in_content && (clean_pixel.x != 0U || clean_pixel.y != 0U || clean_pixel.z != 0U))
    atomicAdd(counts, 1ULL);
  const bool content_column = x >= probe.content_x && x < content_right;
  const bool content_row = y >= probe.content_y && y < content_bottom;
  // Atlas padding is written independently of the sampled source crop.
  // Check each band and both sides of its exact geometric transition against
  // the retained physical-copy reference.
  const std::uint32_t padding_count =
      (probe.content_y != 0U && content_column && y == (probe.content_y - 1U) / 2U ? 1U : 0U) +
      (content_bottom < clean.height && content_column &&
               y == content_bottom + (clean.height - content_bottom) / 2U
           ? 1U
           : 0U) +
      (probe.content_x != 0U && content_row && x == (probe.content_x - 1U) / 2U ? 1U : 0U) +
      (content_right < clean.width && content_row &&
               x == content_right + (clean.width - content_right) / 2U
           ? 1U
           : 0U);
  constexpr auto padding = kAtlasPadding;
  if (padding_count != 0U && clean_pixel.x == padding.r && clean_pixel.y == padding.g &&
      clean_pixel.z == padding.b && clean_pixel.w == padding.a)
    atomicAdd(counts + 1U, static_cast<unsigned long long>(padding_count));
  const bool on_content_edge = x == probe.content_x || y == probe.content_y ||
                               x + 1U == content_right || y + 1U == content_bottom;
  if (in_content && on_content_edge) {
    const auto matches_reference = [&](const std::uint32_t column, const std::uint32_t row) {
      const auto* actual_row = rgba_row(clean.data, static_cast<std::size_t>(row) * clean.pitch);
      const auto* reference_row = rgba_row(
          probe.reference.data, static_cast<std::size_t>(row) * probe.reference.pitch_bytes);
      const auto actual = actual_row[column];
      const auto expected = reference_row[column];
      return actual.x == expected.x && actual.y == expected.y && actual.z == expected.z &&
             actual.w == expected.w;
    };
    if (matches_reference(x, y)) {
      const std::uint32_t matching_transitions =
          (probe.content_y != 0U && y == probe.content_y && matches_reference(x, y - 1U) ? 1U
                                                                                         : 0U) +
          (content_bottom < clean.height && y + 1U == content_bottom && matches_reference(x, y + 1U)
               ? 1U
               : 0U) +
          (probe.content_x != 0U && x == probe.content_x && matches_reference(x - 1U, y) ? 1U
                                                                                         : 0U) +
          (content_right < clean.width && x + 1U == content_right && matches_reference(x + 1U, y)
               ? 1U
               : 0U);
      if (matching_transitions != 0U)
        atomicAdd(counts + 4U, static_cast<unsigned long long>(matching_transitions));
    }
  }
  const bool in_box = x >= probe.box_x && y >= probe.box_y && x < probe.box_x + probe.box_width &&
                      y < probe.box_y + probe.box_height;
  if (!in_box || semantic_pixel.w == 0U)
    return;
  const bool on_edge = x == probe.box_x || y == probe.box_y ||
                       x + 1U == probe.box_x + probe.box_width ||
                       y + 1U == probe.box_y + probe.box_height;
  atomicAdd(counts + (on_edge ? 2U : 3U), 1ULL);
}

/// Pack relative clean, semantic and optional reference samples into two words per grid point.
__global__ void sample_rendered_card_kernel(const ExploreRenderTargetView clean,
                                            const ExploreRenderTargetView semantic,
                                            const ExploreRenderTargetView reference,
                                            const ExploreRenderedCardSampleGridAbi grid,
                                            std::uint64_t* samples) {
  const auto index = static_cast<std::size_t>(threadIdx.x);
  if (index >= grid.kSampleCount)
    return;
  const auto x_percent = grid.percent[index % grid.kAxisCount];
  const auto y_percent = grid.percent[index / grid.kAxisCount];
  const auto sample = [&](const ExploreRenderTargetView target) -> std::uint64_t {
    if (target.data == nullptr)
      return 0U;
    const auto x =
        static_cast<std::uint32_t>(static_cast<std::uint64_t>(x_percent) * target.width / 100U);
    const auto y =
        static_cast<std::uint32_t>(static_cast<std::uint64_t>(y_percent) * target.height / 100U);
    const auto* row = rgba_row(target.data, static_cast<std::size_t>(y) * target.pitch_bytes);
    const auto pixel = row[x];
    return static_cast<std::uint64_t>(pixel.x) | (static_cast<std::uint64_t>(pixel.y) << 8U) |
           (static_cast<std::uint64_t>(pixel.z) << 16U) |
           (static_cast<std::uint64_t>(pixel.w) << 24U);
  };
  samples[index * grid.kWordsPerSample] = sample(clean) | (sample(semantic) << 32U);
  samples[index * grid.kWordsPerSample + 1U] = sample(reference);
}

/// Threads per block for linear diagnostic launches.
constexpr auto threads = frameworks::gpu::launch::kDefaultLinearThreads;

/// Compute the linear launch size covering every active target pixel.
unsigned pixel_blocks(const ExploreRenderTargetView& target) noexcept {
  return frameworks::gpu::launch::linear_blocks_for<unsigned>(
      std::uint64_t{target.width} * target.height, threads);
}
}  // namespace

cudaError_t render_explore_atlas_tiles_cuda(const ExploreRenderAtlasView& view,
                                            const ExploreRenderTileBatchView& tiles,
                                            const ExploreRenderSemanticView& semantics,
                                            const ExploreRenderScratchView& scratch,
                                            const ExploreRenderTargetView& target,
                                            const cudaStream_t stream,
                                            const ExploreRenderDemand demand) noexcept {
  const auto* cards = scratch.cards;
  const auto* annotations = scratch.annotations;
  const auto* pairs = static_cast<const ExploreRenderRlePair*>(scratch.rle_pairs);
  const auto* classes = scratch.classes;
  const auto* tile_descriptors = scratch.tiles;
  const dim3 tile_block{16U, 16U, 1U};
  const auto tile_grid = frameworks::gpu::launch::make_2d_grid(
      tiles.max_tile_width, tiles.max_tile_height, tile_block, tiles.tile_count);
  const dim3 tile_box_grid{1U, 1U, tiles.tile_count};
  if (!demand.valid())
    return cudaSuccess;
  atlas_tile_base_kernel<<<tile_grid, tile_block, 0U, stream>>>(
      target, cards, annotations, pairs, classes, tile_descriptors, view, tiles, semantics,
      scratch.capacities.annotations);
  if (demand.valid() && semantics.show_boxes != 0U && semantics.annotation_count != 0U) {
    atlas_tile_box_kernel<<<tile_box_grid, threads, 0U, stream>>>(
        target, cards, annotations, classes, tile_descriptors, view, tiles, semantics,
        scratch.capacities.annotations);
  }
  if (demand.valid() && semantics.show_keypoints && semantics.annotation_count)
    atlas_skeleton_kernel<<<tiles.tile_count, threads, 0U, stream>>>(target, scratch, view, tiles,
                                                                     semantics);
  return cudaPeekAtLastError();
}

cudaError_t render_explore_detail_cuda(const ExploreRenderDetailView& view,
                                       const ExploreRenderSemanticView& semantics,
                                       const ExploreRenderScratchView& scratch,
                                       const ExploreRenderTargetView& target,
                                       const cudaStream_t stream,
                                       const ExploreRenderDemand demand) noexcept {
  const auto* annotations = scratch.annotations;
  const auto* pairs = static_cast<const ExploreRenderRlePair*>(scratch.rle_pairs);
  const auto* classes = scratch.classes;
  if (!demand.valid())
    return cudaSuccess;
  detail_base_kernel<<<pixel_blocks(target), threads, 0U, stream>>>(
      target, view, annotations, pairs, classes, semantics, scratch.capacities.annotations);
  if (demand.valid() && semantics.show_boxes != 0U && semantics.annotation_count != 0U) {
    detail_box_kernel<<<1U, threads, 0U, stream>>>(target, annotations, classes, view, semantics);
  }
  if (demand.valid() && semantics.show_keypoints && semantics.annotation_count)
    detail_skeleton_kernel<<<1U, threads, 0U, stream>>>(target, scratch, view, semantics);
  return cudaPeekAtLastError();
}

cudaError_t count_explore_nonzero_alpha_cuda(const ExploreRenderTargetView& target,
                                             std::uint64_t* const count,
                                             const cudaStream_t stream) noexcept {
  count_nonzero_alpha_kernel<<<pixel_blocks(target), threads, 0U, stream>>>(
      target, reinterpret_cast<unsigned long long*>(count));
  return cudaPeekAtLastError();
}

cudaError_t checksum_explore_pixels_cuda(const ExploreRenderTargetView& target,
                                         std::uint64_t* const checksum,
                                         const cudaStream_t stream) noexcept {
  checksum_pixels_kernel<<<pixel_blocks(target), threads, 0U, stream>>>(
      target, reinterpret_cast<unsigned long long*>(checksum));
  return cudaPeekAtLastError();
}

cudaError_t probe_explore_rendered_card_cuda(const ExploreRenderTargetView& clean,
                                             const ExploreRenderTargetView& semantic,
                                             const ExploreRenderedCardProbeAbi& probe,
                                             std::uint64_t* const counts,
                                             const cudaStream_t stream) noexcept {
  probe_rendered_card_kernel<<<pixel_blocks(clean), threads, 0U, stream>>>(
      clean, semantic, probe, reinterpret_cast<unsigned long long*>(counts));
  return cudaPeekAtLastError();
}

cudaError_t sample_explore_rendered_card_cuda(const ExploreRenderTargetView& clean,
                                              const ExploreRenderTargetView& semantic,
                                              const ExploreRenderTargetView& reference,
                                              std::uint64_t* const samples,
                                              const cudaStream_t stream) noexcept {
  sample_rendered_card_kernel<<<1U, 32U, 0U, stream>>>(clean, semantic, reference,
                                                       ExploreRenderedCardSampleGridAbi{}, samples);
  return cudaPeekAtLastError();
}
}  // namespace mmltk::backend::imaging::explore::detail

#undef MMLTK_INT
#undef MMLTK_FLOAT
#undef MMLTK_DEVICE_FN
