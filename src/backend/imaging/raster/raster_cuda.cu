#include <cuda_runtime.h>
#include <device_launch_parameters.h>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <algorithm>
#include <limits>
#include "backend/imaging/sampling.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "detail/raster_math.cuh"
#include "class_palette.h"
#include "detail/raster_cuda_abi.h"

namespace mmltk::backend::imaging::raster::detail {
/// Use shared pitched pixel access and color arithmetic in drawing kernels.
namespace raster_math = mmltk::backend::imaging::raster::math;
/// Compute thread coordinates and grid sizes with the common CUDA launch helpers.
namespace cuda_launch = mmltk::frameworks::gpu::launch;
/// Define each launcher with the declared parameter convention and CUDA result type.
#define MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(name) \
  cudaError_t name(draw_launch::Launcher<decltype(name)>::Parameter launch) noexcept

/// Pack 25 RGBA samples into words with red in the least significant byte.
__global__ void probe_rgba_kernel(const draw_launch::ProbeRgbaLaunch launch) {
  const auto index = static_cast<std::size_t>(threadIdx.x);
  if (index >= 25U)
    return;
  const auto x = launch.coordinates[index * 2U];
  const auto y = launch.coordinates[index * 2U + 1U];
  const auto* pixel = launch.source.pixels +
                      static_cast<std::size_t>(y) * launch.source.pitch_bytes +
                      static_cast<std::size_t>(x) * 4U;
  launch.samples[index] =
      static_cast<std::uint32_t>(pixel[0]) | (static_cast<std::uint32_t>(pixel[1]) << 8U) |
      (static_cast<std::uint32_t>(pixel[2]) << 16U) | (static_cast<std::uint32_t>(pixel[3]) << 24U);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_probe_rgba) {
  probe_rgba_kernel<<<1, 32, 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

/// Device bitmap rows for decimal digits in numeric labels.
__constant__ unsigned char d_font5x7[10][7] = {
  {0x70, 0x88, 0x98, 0xA8, 0xC8, 0x88, 0x70},  // 0
  {0x20, 0x60, 0x20, 0x20, 0x20, 0x20, 0x70},  // 1
  {0x70, 0x88, 0x08, 0x30, 0x40, 0x80, 0xF8},  // 2
  {0x70, 0x88, 0x08, 0x30, 0x08, 0x88, 0x70},  // 3
  {0x10, 0x30, 0x50, 0x90, 0xF8, 0x10, 0x10},  // 4
  {0xF8, 0x80, 0xF0, 0x08, 0x08, 0x88, 0x70},  // 5
  {0x30, 0x40, 0x80, 0xF0, 0x88, 0x88, 0x70},  // 6
  {0xF8, 0x08, 0x10, 0x20, 0x40, 0x40, 0x40},  // 7
  {0x70, 0x88, 0x88, 0x70, 0x88, 0x88, 0x70},  // 8
  {0x70, 0x88, 0x88, 0x78, 0x08, 0x10, 0x60}   // 9
};

/// Choose the shared two-dimensional drawing block shape.
inline dim3 draw_kernel_block() {
  return dim3(16, 16, 1);
}

/// Compute enough drawing blocks to cover a pixel rectangle.
inline dim3 draw_kernel_grid(const int width, const int height) {
  return cuda_launch::make_2d_grid(width, height, draw_kernel_block());
}

/// Check the required box, color and label arrays for device drawing.
template <class Inputs>
[[nodiscard]] bool has_valid_box_label_inputs(const Inputs& inputs) noexcept {
  return inputs.boxes != nullptr && inputs.colors != nullptr && inputs.labels != nullptr &&
         inputs.instance_count > 0;
}

/// Offset threads into the clipped rectangle and reject positions beyond the surface.
__device__ bool clipped_pixel_xy_in_bounds(const draw_launch::MutableSurfaceU8& surface,
                                           const draw_launch::IntRect& clip, int& x, int& y) {
  const auto [dx, dy] = cuda_launch::global_pixel<int>();
  x = clip.x1 + dx;
  y = clip.y1 + dy;
  return x < clip.x2 && y < clip.y2 && x < surface.width && y < surface.height;
}

/// Read a foreground sample only within bounds and report whether it contributes opacity.
__device__ bool load_visible_rgba_overlay(const draw_launch::MutableSurfaceU8& base,
                                          const draw_launch::ConstSurfaceU8& overlay, int& x,
                                          int& y, raster_math::RgbaPixelU8& pixel) {
  if (!cuda_launch::pixel_xy_in_bounds(base.width, base.height, x, y))
    return false;
  pixel = raster_math::load_rgba_pixel(overlay.pixels, overlay.pitch_bytes, x, y);
  return pixel.a != 0U;
}

/// Convert each zero-based label to the shared class palette, falling back to class zero.
__global__ void build_instance_colors_from_labels_kernel(
    const draw_launch::InstanceColorBuildLaunch launch) {
  const int index = cuda_launch::global_pixel<int>().x;
  const int count = static_cast<int>(launch.count);
  if (index >= count) {
    return;
  }
  const int safe_class_count = color::safe_class_count(launch.num_classes);
  int label = color::normalize_label(launch.labels[index], safe_class_count);
  const auto color_offset = static_cast<std::size_t>(index) * 3;
  color::class_color(label, safe_class_count, launch.colors_rgb[color_offset],
                     launch.colors_rgb[color_offset + 1], launch.colors_rgb[color_offset + 2]);
}

/// Map target coordinates to nearest or bilinear samples using the source channel layout.
__global__ void scale_rgba_kernel(const draw_launch::ScaleRgbaLaunch launch) {
  int x, y;
  if (!cuda_launch::pixel_xy_in_bounds(launch.target.width, launch.target.height, x, y))
    return;
  if (launch.bilinear) {
    const float sx =
        fmaxf(0.0F, (static_cast<float>(x) + 0.5F) * static_cast<float>(launch.source.width) /
                            static_cast<float>(launch.target.width) -
                        0.5F);
    const float sy =
        fmaxf(0.0F, (static_cast<float>(y) + 0.5F) * static_cast<float>(launch.source.height) /
                            static_cast<float>(launch.target.height) -
                        0.5F);
    const auto [x0, x1, fx] = sampling::bilinear_axis(
        sx, min(static_cast<int>(sx), launch.source.width - 1), launch.source.width);
    const auto [y0, y1, fy] = sampling::bilinear_axis(
        sy, min(static_cast<int>(sy), launch.source.height - 1), launch.source.height);
    auto* target = launch.target.pixels + static_cast<std::size_t>(y) * launch.target.pitch_bytes +
                   static_cast<std::size_t>(x) * 4U;
    auto input = launch.input;
    input.pitch_bytes = launch.source.pitch_bytes;
    for (unsigned channel = 0; channel < 4; ++channel) {
      const auto sample = [&](int col, int row) {
        return static_cast<float>(input.channel(launch.source.pixels, col, row, channel));
      };
      const float top = sample(x0, y0) * (1.0F - fx) + sample(x1, y0) * fx;
      const float bottom = sample(x0, y1) * (1.0F - fx) + sample(x1, y1) * fx;
      target[channel] = static_cast<std::uint8_t>(roundf(top * (1.0F - fy) + bottom * fy));
    }
    return;
  }
  const auto sx =
      static_cast<int>(static_cast<std::uint64_t>(x) * launch.source.width / launch.target.width);
  const auto sy =
      static_cast<int>(static_cast<std::uint64_t>(y) * launch.source.height / launch.target.height);
  if (launch.input.format != frameworks::gpu::ImageFormat::Rgba8) {
    auto* out =
        launch.target.pixels + y * launch.target.pitch_bytes + static_cast<std::size_t>(x) * 4U;
    for (unsigned c = 0; c < 4; ++c)
      out[c] = launch.input.channel(launch.source.pixels, sx, sy, c);
    return;
  }
  const auto pixel =
      raster_math::load_rgba_pixel(launch.source.pixels, launch.source.pitch_bytes, sx, sy);
  raster_math::store_rgba_pixel(launch.target.pixels, launch.target.pitch_bytes, x, y, pixel);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_scale_rgba) {
  const bool typed = launch.input.format != frameworks::gpu::ImageFormat::Rgba8;
  if ((typed && !launch.input.valid()) || !launch.source.valid(launch.input.pixel_stride()) ||
      !launch.target.valid(4U))
    return cudaErrorInvalidValue;
  scale_rgba_kernel<<<draw_kernel_grid(launch.target.width, launch.target.height),
                      draw_kernel_block(), 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

/// Test exterior border coverage around inclusive pixel corners.
__device__ bool pixel_hits_box_edge(int x, int y, int x1, int y1, int x2, int y2,
                                    int box_thickness) {
  if (x < x1 - box_thickness || x > x2 + box_thickness || y < y1 - box_thickness ||
      y > y2 + box_thickness) {
    return false;
  }
  return x < x1 || x > x2 || y < y1 || y > y2;
}

/// Translate local coordinates into the permitted rectangle union or accept unrestricted coverage.
__device__ bool pixel_allowed(int x, int y, const draw_launch::RegionClip& regions) {
  if (!regions.count)
    return true;
  x += regions.origin_x;
  y += regions.origin_y;
  for (unsigned i = 0; i < regions.count; ++i) {
    const auto r = regions.rectangles[i];
    if (x >= r.x1 && x < r.x2 && y >= r.y1 && y < r.y2)
      return true;
  }
  return false;
}

/// Test the inward stroke against half-open rectangle edges.
__device__ bool pixel_hits_inner_box_edge(int x, int y, int x1, int y1, int x2, int y2,
                                          int thickness) {
  return x >= x1 && x < x2 && y >= y1 && y < y2 &&
         (x < x1 + thickness || x >= x2 - thickness || y < y1 + thickness || y >= y2 - thickness);
}

/// Test a doubled bitmap digit above the box, using at most the final two decimal digits.
__device__ bool pixel_hits_label_digit(int x, int y, int x1, int y1, int label) {
  if (label < 0) {
    return false;
  }
  const int tx = x - x1;
  const int ty = y - (y1 - 16);
  if (ty < 0 || ty >= 14 || tx < 0 || tx >= 24) {
    return false;
  }
  int digits[2];
  int num_digits = 0;
  if (label == 0) {
    digits[0] = 0;
    num_digits = 1;
  } else {
    int temp = label;
    while (temp > 0 && num_digits < 2) {
      digits[num_digits++] = temp % 10;
      temp /= 10;
    }
  }
  for (int d = 0; d < num_digits; ++d) {
    const int char_idx = num_digits - 1 - d;
    const int digit = digits[d];
    const int char_start_x = char_idx * 12;
    if (tx < char_start_x || tx >= char_start_x + 10) {
      continue;
    }
    const int font_x = (tx - char_start_x) / 2;
    const int font_y = ty / 2;
    if (font_x < 5 && font_y < 7 && (d_font5x7[digit][font_y] & (0x80 >> font_x))) {
      return true;
    }
  }
  return false;
}

/// Dispatch palette lookup according to the destination pixel representation.
template <typename PixelT>
__device__ void apply_box_color(PixelT& pixel, const uint8_t* colors, std::size_t offset);

/// Promote three palette bytes into the floating-point RGB destination.
template <>
__device__ void apply_box_color<raster_math::RgbPixelFloat>(raster_math::RgbPixelFloat& pixel,
                                                            const uint8_t* colors,
                                                            std::size_t offset) {
  raster_math::apply_rgb(&pixel, colors, offset);
}

/// Copy palette channels into RGBA and make the stroke opaque.
template <>
__device__ void apply_box_color<raster_math::RgbaPixelU8>(raster_math::RgbaPixelU8& pixel,
                                                          const uint8_t* colors,
                                                          std::size_t offset) {
  raster_math::apply_rgb(&pixel.r, &pixel.g, &pixel.b, colors, offset);
  pixel.a = 255U;
}

/// Search in reverse painting order for the first permitted box or digit hit.
template <typename PixelT>
__device__ void apply_boxes_and_labels(
    int x, int y, const float* boxes, const uint8_t* colors, const int* labels, int num_instances,
    int box_thickness, PixelT& pixel, bool labels_enabled = true,
    const float* confidences = nullptr, float confidence_threshold = 0.0F,
    const std::uint32_t* indices = nullptr, unsigned capacity = 0,
    const draw_launch::RegionClip* allowed_regions = nullptr,
    const std::uint32_t* source_indices = nullptr, unsigned source_count = 0) {
  if (box_thickness <= 0 && !labels_enabled)
    return;
  for (int order = num_instances; order-- > 0;) {
    if (indices && indices[order] >= capacity)
      continue;
    const int i = indices ? static_cast<int>(indices[order]) : order;
    const unsigned source = source_indices ? source_indices[i] : static_cast<unsigned>(i);
    if (source_indices && source >= source_count)
      continue;
    if (confidences && !(confidences[source] >= confidence_threshold))
      continue;
    if (allowed_regions && !pixel_allowed(x, y, allowed_regions[i]))
      continue;
    const int x1 = static_cast<int>(boxes[i * 4 + 0]);
    const int y1 = static_cast<int>(boxes[i * 4 + 1]);
    const int x2 = static_cast<int>(boxes[i * 4 + 2]);
    const int y2 = static_cast<int>(boxes[i * 4 + 3]);
    const bool is_edge =
        box_thickness > 0 && (allowed_regions && allowed_regions[i].count
                                  ? pixel_hits_inner_box_edge(x, y, x1, y1, x2, y2, box_thickness)
                                  : pixel_hits_box_edge(x, y, x1, y1, x2, y2, box_thickness));
    const bool is_label = labels_enabled && pixel_hits_label_digit(x, y, x1, y1, labels[source]);
    if (is_edge || is_label) {
      apply_box_color(pixel, colors, static_cast<std::size_t>(source) * 3);
      break;
    }
  }
}

/// Clamp an optional device count to the available prefix, otherwise use the full count.
template <typename InstancesT>
__device__ int resolved_instance_count(const InstancesT& instances) {
  const auto requested = instances.device_instance_count
                             ? *instances.device_instance_count
                             : static_cast<std::int64_t>(instances.instance_count);
  return requested <= 0                          ? 0
         : requested >= instances.instance_count ? instances.instance_count
                                                 : static_cast<int>(requested);
}

/// Cache one pixel center and its distance threshold across segment tests.
struct SegmentCoverage {
  /// Horizontal pixel-center coordinate.
  float x;
  /// Vertical pixel-center coordinate.
  float y;
  /// Maximum squared distance in pixel units for a stroke hit.
  float distance_sq;

  /// Offset the integer pixel by half a pixel and square the stroke extent.
  __device__ SegmentCoverage(int pixel_x, int pixel_y, int thickness)
      : x(static_cast<float>(pixel_x) + 0.5f),
        y(static_cast<float>(pixel_y) + 0.5f),
        distance_sq(fmaxf(1.0f, static_cast<float>(thickness * thickness))) {}
};

/// Paint an opaque segment hit and report whether the center is close enough.
__device__ bool store_segment_hit_rgba_pixel(const draw_launch::MutableSurfaceU8& overlay,
                                             const int x, const int y,
                                             const SegmentCoverage coverage, const int* points_xy,
                                             const int first, const int second,
                                             const draw_launch::RgbColorU8& color) {
  const auto first_offset = static_cast<std::ptrdiff_t>(first) * 2;
  const auto second_offset = static_cast<std::ptrdiff_t>(second) * 2;
  const auto ax = static_cast<float>(points_xy[first_offset]);
  const auto ay = static_cast<float>(points_xy[first_offset + 1]);
  const auto bx = static_cast<float>(points_xy[second_offset]);
  const auto by = static_cast<float>(points_xy[second_offset + 1]);
  if (raster_math::point_to_segment_distance_sq(coverage.x, coverage.y, ax, ay, bx, by) >
      coverage.distance_sq) {
    return false;
  }
  raster_math::store_rgba_pixel(overlay.pixels, overlay.pitch_bytes, x, y,
                                raster_math::RgbaPixelU8{color.r, color.g, color.b, 255U});
  return true;
}

/// Blend all covering instance colors sequentially before adding outlines and digits.
__global__ void draw_masks_and_boxes_kernel(const draw_launch::MaskBoxLabelRgbLaunch launch) {
  const auto& image = launch.image;
  int x, y;
  if (!cuda_launch::pixel_xy_in_bounds(image.width, image.height, x, y))
    return;
  auto pixel = raster_math::load_rgb_pixel<raster_math::RgbByteOrder::Rgb>(
      image.pixels, static_cast<std::size_t>(image.width) * 3U, x, y);
  const auto& instances = launch.instances;
  const int count = resolved_instance_count(instances);
  const auto image_area = static_cast<std::size_t>(image.width) * image.height;
  const auto pixel_index = static_cast<std::size_t>(y) * image.width + x;
  for (int i = 0; i < count; ++i) {
    if (!instances.masks[i * image_area + pixel_index])
      continue;
    const auto* rgb = instances.colors + static_cast<std::size_t>(i) * 3U;
    pixel = raster_math::blend_rgb(pixel, rgb[0], rgb[1], rgb[2], launch.mask_alpha);
  }
  apply_boxes_and_labels(x, y, instances.boxes, instances.colors, instances.labels, count,
                         launch.box_thickness, pixel);
  raster_math::store_rgb_pixel<raster_math::RgbByteOrder::Rgb>(
      image.pixels, static_cast<std::size_t>(image.width) * 3U, x, y, pixel);
}

/// Resolve projected coverage, confidence, clipping and priorities before blending one completed
/// analysis layer.
__global__ void draw_analysis_overlay_rgba_pitched_kernel(
    const draw_launch::AnalysisOverlayRgbaPitchedLaunch launch) {
  const auto& overlay = launch.overlay;
  const auto& instances = launch.instances;
  const int count = launch.indices ? launch.index_count : resolved_instance_count(instances);
  const auto [dx, dy] = cuda_launch::global_pixel<int>();
  const int x = dx + launch.region.x1;
  const int y = dy + launch.region.y1;
  if (x >= launch.region.x2 || y >= launch.region.y2) {
    return;
  }
  raster_math::RgbaPixelU8 pixel{};
  unsigned mask_order{};
  if (instances.masks || launch.mask_logits.values || launch.mask_projection.patches) {
    for (int order = count; order-- > 0;) {
      if (launch.indices &&
          launch.indices[order] >= static_cast<unsigned>(instances.instance_count))
        continue;
      const int i = launch.indices ? static_cast<int>(launch.indices[order]) : order;
      const unsigned source =
          launch.source_indices ? launch.source_indices[i] : static_cast<unsigned>(i);
      if (launch.source_indices && source >= static_cast<unsigned>(launch.source_count))
        continue;
      if (launch.confidences && !(launch.confidences[source] >= launch.confidence_threshold))
        continue;
      if (launch.allowed_regions && !pixel_allowed(x, y, launch.allowed_regions[i]))
        continue;
      auto mx = static_cast<float>(x), my = static_cast<float>(y);
      auto width = static_cast<unsigned>(overlay.width),
           height = static_cast<unsigned>(overlay.height);
      if (const auto* transforms = launch.mask_projection.inverse_affines) {
        const auto* transform = transforms + std::size_t(i) * 4;
        mx = (mx + .5F) * transform[0] + transform[2] - .5F;
        my = (my + .5F) * transform[1] + transform[3] - .5F;
        width = launch.mask_projection.width;
        height = launch.mask_projection.height;
        if (!(mx >= -.5F && my >= -.5F && mx + .5F < static_cast<float>(width) &&
              my + .5F < static_cast<float>(height)))
          continue;
      }
      const auto* patch =
          launch.mask_projection.patches ? launch.mask_projection.patches + i : nullptr;
      const auto px = static_cast<unsigned>(floorf(mx + .5F)),
                 py = static_cast<unsigned>(floorf(my + .5F));
      const bool covered =
          patch && patch->pixels
              ? px >= patch->x && py >= patch->y && px - patch->x < patch->width &&
                    py - patch->y < patch->height &&
                    patch->pixels[(py - patch->y) * patch->width + px - patch->x]
          : launch.mask_logits.values
              ? launch.mask_logits.contains_at(source, mx, my, width, height)
              : instances.masks &&
                    instances.masks[(static_cast<std::size_t>(source) * height + py) * width + px];
      if (!covered)
        continue;
      const auto priority = launch.mask_stack.orders ? launch.mask_stack.orders[i] : 0;
      if (pixel.a && priority <= mask_order)
        continue;
      mask_order = priority;
      if (launch.uniform_mask_color) {
        pixel.r = launch.mask_color.r;
        pixel.g = launch.mask_color.g;
        pixel.b = launch.mask_color.b;
      } else
        raster_math::apply_rgb(&pixel.r, &pixel.g, &pixel.b, instances.colors,
                               static_cast<std::size_t>(source) * 3);
      pixel.a = launch.mask_alpha;
      if (!launch.mask_stack.orders)
        break;
    }
  }
  apply_boxes_and_labels(x, y, instances.boxes, instances.colors, instances.labels, count,
                         launch.box_thickness, pixel, launch.labels, launch.confidences,
                         launch.confidence_threshold, launch.indices,
                         static_cast<unsigned>(instances.instance_count), launch.allowed_regions,
                         launch.source_indices, static_cast<unsigned>(launch.source_count));
  if (launch.mask_stack.owners || launch.blend != draw_launch::OverlayBlend::Replace) {
    const auto existing = raster_math::load_rgba_pixel(overlay.pixels, overlay.pitch_bytes, x, y);
    if (launch.mask_stack.owners && pixel.a) {
      auto& owner = launch.mask_stack.owners[std::size_t(y) * launch.mask_stack.stride + x];
      if (existing.a && owner >= mask_order)
        pixel = existing;
      else
        owner = mask_order;
    } else if (launch.blend == draw_launch::OverlayBlend::MaximumAlpha) {
      if (existing.a >= pixel.a)
        pixel = existing;
    } else
      pixel = launch.blend == draw_launch::OverlayBlend::AddRgb
                  ? raster_math::add_layer_rgb(existing, pixel)
                  : raster_math::composite_rgba_over_rgba(existing, pixel, true);
  }
  raster_math::store_rgba_pixel(overlay.pixels, overlay.pitch_bytes, x, y, pixel);
}

/// Update visible foreground positions in a blue-first base image.
__global__ void composite_rgba_over_bgr_pitched_kernel(
    const draw_launch::CompositeRgbaOverBgrPitchedLaunch launch) {
  const auto& base_bgr = launch.base_bgr;
  int x, y;
  raster_math::RgbaPixelU8 overlay_pixel{};
  if (!load_visible_rgba_overlay(base_bgr, launch.overlay_rgba, x, y, overlay_pixel)) {
    return;
  }
  const auto base_pixel = raster_math::load_rgb_pixel<raster_math::RgbByteOrder::Bgr>(
      base_bgr.pixels, base_bgr.pitch_bytes, x, y);
  raster_math::store_rgb_pixel<raster_math::RgbByteOrder::Bgr>(
      base_bgr.pixels, base_bgr.pitch_bytes, x, y,
      raster_math::composite_rgba_over_bgr(base_pixel, overlay_pixel));
}

/// Copy the selected clean rectangle and blend only nontransparent semantic samples.
__global__ void finalize_rgba_kernel(const draw_launch::FinalizeRgbaLaunch launch) {
  const auto [dx, dy] = mmltk::frameworks::gpu::launch::global_pixel();
  if (dx >= static_cast<unsigned>(launch.region.x2 - launch.region.x1) ||
      dy >= static_cast<unsigned>(launch.region.y2 - launch.region.y1))
    return;
  const int x = launch.region.x1 + static_cast<int>(dx);
  const int y = launch.region.y1 + static_cast<int>(dy);
  auto pixel = raster_math::load_rgba_pixel(launch.clean.pixels, launch.clean.pitch_bytes, x, y);
  if (launch.semantic.pixels) {
    const auto overlay =
        raster_math::load_rgba_pixel(launch.semantic.pixels, launch.semantic.pitch_bytes, x, y);
    if (overlay.a != 0U)
      pixel = raster_math::composite_rgba_over_rgba(pixel, overlay);
  }
  raster_math::store_rgba_pixel(launch.destination.pixels, launch.destination.pitch_bytes, x, y,
                                pixel);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_finalize_rgba) {
  if (!launch.clean.valid(4U) || !launch.destination.valid(4U) || launch.region.x1 < 0 ||
      launch.region.y1 < 0 || launch.region.x2 <= launch.region.x1 ||
      launch.region.y2 <= launch.region.y1 || launch.region.x2 > launch.clean.width ||
      launch.region.y2 > launch.clean.height || launch.destination.width != launch.clean.width ||
      launch.destination.height != launch.clean.height ||
      (launch.semantic.pixels &&
       (!launch.semantic.valid(4U) || launch.semantic.width != launch.clean.width ||
        launch.semantic.height != launch.clean.height)))
    return cudaErrorInvalidValue;
  finalize_rgba_kernel<<<draw_kernel_grid(launch.region.x2 - launch.region.x1,
                                          launch.region.y2 - launch.region.y1),
                         draw_kernel_block(), 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

/// Composite visible RGBA samples with optional preservation of base translucency.
__global__ void composite_rgba_over_rgba_pitched_kernel(
    const draw_launch::CompositeRgbaOverRgbaPitchedLaunch launch) {
  const auto& base_rgba = launch.base_rgba;
  int x, y;
  raster_math::RgbaPixelU8 overlay_pixel{};
  if (!load_visible_rgba_overlay(base_rgba, launch.overlay_rgba, x, y, overlay_pixel))
    return;
  const auto base_pixel =
      raster_math::load_rgba_pixel(base_rgba.pixels, base_rgba.pitch_bytes, x, y);
  raster_math::store_rgba_pixel(
      base_rgba.pixels, base_rgba.pitch_bytes, x, y,
      raster_math::composite_rgba_over_rgba(base_pixel, overlay_pixel, launch.preserve_alpha));
}

/// Store nonzero permitted foreground where existing priority allows replacement.
__global__ void draw_manual_mask_rgba_pitched_kernel(
    const draw_launch::ManualMaskRgbaPitchedLaunch launch) {
  const auto& overlay_region = launch.overlay_region;
  int x, y;
  if (!cuda_launch::pixel_xy_in_bounds(overlay_region.width, overlay_region.height, x, y))
    return;
  if (!pixel_allowed(x, y, launch.allowed_regions))
    return;
  if (launch.mask[y * overlay_region.width + x] == 0U) {
    return;
  }
  if (launch.mask_stack.owners) {
    auto& owner = launch.mask_stack.owners[std::size_t(y) * launch.mask_stack.stride + x];
    if (owner > launch.mask_stack.order)
      return;
    owner = launch.mask_stack.order;
  }
  raster_math::store_rgba_pixel(
      overlay_region.pixels, overlay_region.pitch_bytes, x, y,
      raster_math::RgbaPixelU8{launch.color.r, launch.color.g, launch.color.b, launch.color.a});
}

/// Clip flattened runs directly or atomically unite overlapping projected intervals without
/// uploading transformed runs.
__global__ void draw_manual_mask_runs_rgba_pitched_kernel(
    const draw_launch::ManualMaskRunsRgbaPitchedLaunch launch) {
  const std::uint32_t run_index = blockIdx.x;
  if (run_index >= launch.run_count) {
    return;
  }
  const std::uint64_t pixel_count = static_cast<std::uint64_t>(launch.overlay_region.width) *
                                    static_cast<std::uint64_t>(launch.overlay_region.height);
  // CLEANUP-IGNORE: Binary mask search and parallel run rasterization read the same wire pair but implement distinct traversal and clipping algorithms.
  const std::size_t pair_index = static_cast<std::size_t>(run_index) * 2U;
  const std::uint64_t start = launch.run_pairs[pair_index];
  const std::uint64_t length = launch.run_pairs[pair_index + 1U];
  if (start >= pixel_count) {
    return;
  }
  if (launch.scale_x != 1 || launch.scale_y != 1 || launch.source_x != launch.target_x ||
      launch.source_y != launch.target_y) {
    if (launch.scale_x <= 0 || launch.scale_y <= 0 || length == 0)
      return;
    const auto width = static_cast<std::uint64_t>(launch.overlay_region.width);
    // NOLINTNEXTLINE(bugprone-integer-division): A linear pixel index selects an integer row before geometric projection.
    const auto x = static_cast<float>(start % width), y = static_cast<float>(start / width);
    /// Map a source pixel boundary around the supplied origin and scale.
    using sampling::project_pixel_edge;
    const int first =
        max(max(0, launch.clip.x1), static_cast<int>(floorf(project_pixel_edge(
                                        x, launch.source_x, launch.target_x, launch.scale_x))));
    const int last = min(
        min(launch.overlay_region.width, launch.clip.x2),
        static_cast<int>(ceilf(project_pixel_edge(x + static_cast<float>(length), launch.source_x,
                                                  launch.target_x, launch.scale_x))));
    const int top =
        max(max(0, launch.clip.y1), static_cast<int>(floorf(project_pixel_edge(
                                        y, launch.source_y, launch.target_y, launch.scale_y))));
    const int bottom = min(min(launch.overlay_region.height, launch.clip.y2),
                           static_cast<int>(ceilf(project_pixel_edge(
                               y + 1, launch.source_y, launch.target_y, launch.scale_y))));
    if (first >= last || top >= bottom)
      return;
    const auto count =
        static_cast<std::uint64_t>(last - first) * static_cast<std::uint64_t>(bottom - top);
    for (auto pixel = static_cast<std::uint64_t>(threadIdx.x); pixel < count; pixel += blockDim.x) {
      const auto px = first + static_cast<int>(pixel % static_cast<std::uint64_t>(last - first));
      const auto py = top + static_cast<int>(pixel / static_cast<std::uint64_t>(last - first));
      // Scaling can map disjoint base intervals onto the same destination
      // pixel. A single atomic RGBA store preserves canonical union
      // coverage without a conflicting write or transformed-run upload.
      const auto color = static_cast<unsigned>(launch.color.r) |
                         (static_cast<unsigned>(launch.color.g) << 8U) |
                         (static_cast<unsigned>(launch.color.b) << 16U) |
                         (static_cast<unsigned>(launch.color.a) << 24U);
      auto* destination = reinterpret_cast<unsigned*>(launch.overlay_region.pixels +
                                                      static_cast<std::size_t>(py) *
                                                          launch.overlay_region.pitch_bytes +
                                                      static_cast<std::size_t>(px) * 4U);
      atomicExch(destination, color);
    }
    return;
  }
  const std::uint64_t unclamped_end = start > UINT64_MAX - length ? UINT64_MAX : start + length;
  const std::uint64_t end = unclamped_end < pixel_count ? unclamped_end : pixel_count;
  const auto width = static_cast<std::uint64_t>(launch.overlay_region.width);
  const int left = max(0, launch.clip.x1), right = min(launch.overlay_region.width, launch.clip.x2);
  const auto top = static_cast<std::uint64_t>(max(0, launch.clip.y1));
  const auto bottom =
      static_cast<std::uint64_t>(min(launch.overlay_region.height, max(0, launch.clip.y2)));
  if (left >= right || top >= bottom || start >= end)
    return;
  const auto first_row = max(top, start / width);
  const auto last_row = min(bottom, (end - 1U) / width + 1U);
  if (first_row >= last_row)
    return;
  const auto clipped_width = static_cast<std::uint64_t>(right - left);
  const auto first_row_left = first_row * width + static_cast<std::uint64_t>(left);
  const auto last_row_left = (last_row - 1U) * width + static_cast<std::uint64_t>(left);
  // Flatten only the clipped rectangle. Clamping each endpoint also removes
  // a horizontally missed endpoint row without visiting any of its pixels.
  const auto first =
      min(max(start, first_row_left), first_row_left + clipped_width) - first_row_left;
  const auto last = (last_row - first_row - 1U) * clipped_width +
                    (min(max(end, last_row_left), last_row_left + clipped_width) - last_row_left);
  if (first >= last)
    return;
  for (auto pixel = first + threadIdx.x; pixel < last; pixel += blockDim.x) {
    const int x = left + static_cast<int>(pixel % clipped_width),
              y = static_cast<int>(first_row + pixel / clipped_width);
    raster_math::store_rgba_pixel(
        launch.overlay_region.pixels, launch.overlay_region.pitch_bytes, x, y,
        raster_math::RgbaPixelU8{launch.color.r, launch.color.g, launch.color.b, launch.color.a});
  }
}

/// Use interior coverage for restricted boxes and exterior coverage otherwise.
__global__ void draw_box_outline_rgba_pitched_kernel(
    const draw_launch::BoxOutlineRgbaPitchedLaunch launch) {
  const auto& overlay = launch.overlay;
  const auto& box = launch.box;
  int x = 0;
  int y = 0;
  if (!clipped_pixel_xy_in_bounds(overlay, launch.clip, x, y)) {
    return;
  }
  if (!pixel_allowed(x, y, launch.allowed_regions))
    return;
  if (!(launch.allowed_regions.count
            ? pixel_hits_inner_box_edge(x, y, box.x1, box.y1, box.x2, box.y2, launch.thickness)
            : pixel_hits_box_edge(x, y, box.x1, box.y1, box.x2 - 1, box.y2 - 1, launch.thickness)))
    return;
  raster_math::store_rgba_pixel(
      overlay.pixels, overlay.pitch_bytes, x, y,
      raster_math::RgbaPixelU8{launch.color.r, launch.color.g, launch.color.b, 255U});
}

/// Fill clipped squares centered on the four included box corners.
__global__ void draw_selection_handles_rgba_pitched_kernel(
    const draw_launch::SelectionHandlesRgbaPitchedLaunch launch) {
  const auto& overlay = launch.overlay;
  const auto& box = launch.box;
  int x = 0;
  int y = 0;
  if (!clipped_pixel_xy_in_bounds(overlay, launch.clip, x, y)) {
    return;
  }
  const int corners_x[4] = {box.x1, box.x2 - 1, box.x1, box.x2 - 1};
  const int corners_y[4] = {box.y1, box.y1, box.y2 - 1, box.y2 - 1};
  for (int i = 0; i < 4; ++i) {
    if (x < corners_x[i] - launch.handle_radius || x > corners_x[i] + launch.handle_radius ||
        y < corners_y[i] - launch.handle_radius || y > corners_y[i] + launch.handle_radius) {
      continue;
    }
    raster_math::store_rgba_pixel(
        overlay.pixels, overlay.pitch_bytes, x, y,
        raster_math::RgbaPixelU8{launch.color.r, launch.color.g, launch.color.b, launch.color.a});
    return;
  }
}

/// Test ordered segments and optionally wrap the last vertex to the first.
__global__ void draw_polyline_rgba_pitched_kernel(
    const draw_launch::PolylineRgbaPitchedLaunch launch) {
  const auto& overlay = launch.overlay;
  const auto& points = launch.points;
  int x = 0;
  int y = 0;
  if (!clipped_pixel_xy_in_bounds(overlay, launch.clip, x, y) || points.points_xy == nullptr ||
      points.point_count < 2) {
    return;
  }
  const int segment_count = launch.closed ? points.point_count : points.point_count - 1;
  const SegmentCoverage coverage{x, y, launch.thickness};
  for (int segment_index = 0; segment_index < segment_count; ++segment_index) {
    if (store_segment_hit_rgba_pixel(overlay, x, y, coverage, points.points_xy, segment_index,
                                     (segment_index + 1) % points.point_count, launch.color)) {
      return;
    }
  }
}

/// Detect membership in any protected origin-and-size rectangle.
__device__ bool pixel_excluded(draw_launch::ExcludedRects areas, int x, int y) {
  for (unsigned i = 0; i < areas.count; ++i) {
    const auto* r = areas.xywh + std::size_t{4} * i;
    if (unsigned(x) - r[0] < r[2] && unsigned(y) - r[1] < r[3])
      return true;
  }
  return false;
}

/// Draw circular pixel-center coverage outside protected rectangles.
__global__ void draw_points_rgba_pitched_kernel(const draw_launch::PointsRgbaPitchedLaunch launch) {
  const auto& overlay = launch.overlay;
  const auto& points = launch.points;
  int x = 0;
  int y = 0;
  if (!clipped_pixel_xy_in_bounds(overlay, launch.clip, x, y) ||
      pixel_excluded(launch.excluded, x, y) || points.points_xy == nullptr ||
      points.point_count <= 0) {
    return;
  }
  const float px = static_cast<float>(x) + 0.5f;
  const float py = static_cast<float>(y) + 0.5f;
  const auto max_distance_sq = static_cast<float>(launch.radius * launch.radius);
  for (int point_index = 0; point_index < points.point_count; ++point_index) {
    const int xy_index = point_index * 2;
    const auto qx = static_cast<float>(points.points_xy[xy_index + 0]);
    const auto qy = static_cast<float>(points.points_xy[xy_index + 1]);
    if (raster_math::point_distance_sq(px, py, qx, qy) > max_distance_sq) {
      continue;
    }
    raster_math::store_rgba_pixel(
        overlay.pixels, overlay.pitch_bytes, x, y,
        raster_math::RgbaPixelU8{launch.color.r, launch.color.g, launch.color.b, launch.color.a});
    return;
  }
}

/// Ignore invalid endpoint indices and draw the first segment covering each permitted pixel.
__global__ void draw_skeleton_rgba_pitched_kernel(
    const draw_launch::SkeletonRgbaPitchedLaunch launch) {
  const auto& overlay = launch.overlay;
  const auto& points = launch.points;
  const auto& edges = launch.edges;
  int x = 0;
  int y = 0;
  if (!clipped_pixel_xy_in_bounds(overlay, launch.clip, x, y) ||
      pixel_excluded(launch.excluded, x, y) || points.points_xy == nullptr ||
      edges.edge_indices == nullptr || points.point_count <= 0 || edges.edge_count <= 0) {
    return;
  }
  const SegmentCoverage coverage{x, y, launch.thickness};
  for (int edge_index = 0; edge_index < edges.edge_count; ++edge_index) {
    const int pair_index = edge_index * 2;
    const std::uint32_t source_index = edges.edge_indices[pair_index + 0];
    const std::uint32_t target_index = edges.edge_indices[pair_index + 1];
    if (source_index >= static_cast<std::uint32_t>(points.point_count) ||
        target_index >= static_cast<std::uint32_t>(points.point_count)) {
      continue;
    }
    if (store_segment_hit_rgba_pixel(overlay, x, y, coverage, points.points_xy,
                                     static_cast<int>(source_index), static_cast<int>(target_index),
                                     launch.color)) {
      return;
    }
  }
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_masks_boxes) {
  if (!draw_launch::is_valid(launch.image) || !launch.instances.masks ||
      !has_valid_box_label_inputs(launch.instances))
    return cudaErrorInvalidValue;
  auto draw = launch;
  draw.box_thickness = draw_launch::normalized_positive_size(launch.box_thickness);
  const auto grid = draw_kernel_grid(launch.image.width, launch.image.height);
  const auto block = draw_kernel_block();
  draw_masks_and_boxes_kernel<<<grid, block, 0, launch.stream>>>(draw);
  return cudaGetLastError();
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_build_instance_colors_from_zero_based_labels) {
  if (launch.labels == nullptr || launch.colors_rgb == nullptr || launch.count == 0U) {
    return cudaErrorInvalidValue;
  }
  if (launch.count > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    return cudaErrorInvalidValue;
  constexpr int threads = 128;
  const int blocks = cuda_launch::linear_blocks_for(launch.count, threads);
  build_instance_colors_from_labels_kernel<<<blocks, threads, 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_analysis_overlay_rgba_pitched) {
  if (!draw_launch::is_valid(launch.overlay) || !has_valid_box_label_inputs(launch.instances) ||
      launch.box_thickness < 0)
    return cudaErrorInvalidValue;
  const dim3 block = draw_kernel_block();
  const dim3 grid =
      draw_kernel_grid(launch.region.x2 - launch.region.x1, launch.region.y2 - launch.region.y1);
  draw_analysis_overlay_rgba_pitched_kernel<<<grid, block, 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_composite_rgba_over_bgr_pitched) {
  if (!draw_launch::is_valid(launch.base_bgr) || !draw_launch::is_valid(launch.overlay_rgba)) {
    return cudaErrorInvalidValue;
  }
  const dim3 block = draw_kernel_block();
  const dim3 grid = draw_kernel_grid(launch.base_bgr.width, launch.base_bgr.height);
  composite_rgba_over_bgr_pitched_kernel<<<grid, block, 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_composite_rgba_over_rgba_pitched) {
  if (!draw_launch::is_valid(launch.base_rgba) || !draw_launch::is_valid(launch.overlay_rgba)) {
    return cudaErrorInvalidValue;
  }
  const dim3 block = draw_kernel_block();
  const dim3 grid = draw_kernel_grid(launch.base_rgba.width, launch.base_rgba.height);
  composite_rgba_over_rgba_pitched_kernel<<<grid, block, 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_manual_mask_rgba_pitched) {
  if (!draw_launch::is_valid(launch.overlay_region) || launch.mask == nullptr) {
    return cudaErrorInvalidValue;
  }
  const dim3 block = draw_kernel_block();
  const dim3 grid = draw_kernel_grid(launch.overlay_region.width, launch.overlay_region.height);
  draw_manual_mask_rgba_pitched_kernel<<<grid, block, 0, launch.stream>>>(launch);
  return cudaGetLastError();
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_manual_mask_runs_rgba_pitched) {
  if (!draw_launch::is_valid(launch.overlay_region) || launch.run_pairs == nullptr ||
      launch.run_count == 0U) {
    return cudaErrorInvalidValue;
  }
  constexpr unsigned int kThreadsPerRun = 256U;
  draw_manual_mask_runs_rgba_pitched_kernel<<<launch.run_count, kThreadsPerRun, 0, launch.stream>>>(
      launch);
  return cudaGetLastError();
}

/// Check required geometry, clip to the destination and normalize brush size before dispatch. Empty
/// intersections succeed.
template <auto Kernel, class Launch>
cudaError_t launch_editor_shape(Launch& launch, int& size) noexcept {
  if (!draw_launch::is_valid(launch.overlay))
    return cudaErrorInvalidValue;
  if constexpr (requires { launch.points; }) {
    const int minimum = requires { launch.closed; } ? 2 : 1;
    if (!launch.points.points_xy || launch.points.point_count < minimum)
      return cudaErrorInvalidValue;
  }
  if constexpr (requires { launch.edges; })
    if (!launch.edges.edge_indices || launch.edges.edge_count <= 0)
      return cudaErrorInvalidValue;
  launch.clip.x1 = std::max(0, launch.clip.x1);
  launch.clip.y1 = std::max(0, launch.clip.y1);
  launch.clip.x2 = std::min(launch.overlay.width, launch.clip.x2);
  launch.clip.y2 = std::min(launch.overlay.height, launch.clip.y2);
  if (launch.clip.x1 >= launch.clip.x2 || launch.clip.y1 >= launch.clip.y2)
    return cudaSuccess;
  size = draw_launch::normalized_positive_size(size);
  const dim3 block = draw_kernel_block();
  const dim3 grid =
      draw_kernel_grid(launch.clip.x2 - launch.clip.x1, launch.clip.y2 - launch.clip.y1);
  void* arguments[] = {&launch};
  return cudaLaunchKernel(reinterpret_cast<const void*>(Kernel), grid, block, arguments, 0U,
                          launch.stream);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_box_outline_rgba_pitched) {
  auto normalized = launch;
  return launch_editor_shape<draw_box_outline_rgba_pitched_kernel>(normalized,
                                                                   normalized.thickness);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_selection_handles_rgba_pitched) {
  auto normalized = launch;
  return launch_editor_shape<draw_selection_handles_rgba_pitched_kernel>(normalized,
                                                                         normalized.handle_radius);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_polyline_rgba_pitched) {
  auto normalized = launch;
  return launch_editor_shape<draw_polyline_rgba_pitched_kernel>(normalized, normalized.thickness);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_points_rgba_pitched) {
  auto normalized = launch;
  return launch_editor_shape<draw_points_rgba_pitched_kernel>(normalized, normalized.radius);
}

MMLTK_DRAW_CUDA_DEFINE_LAUNCHER(launch_draw_skeleton_rgba_pitched) {
  auto normalized = launch;
  return launch_editor_shape<draw_skeleton_rgba_pitched_kernel>(normalized, normalized.thickness);
}

#undef MMLTK_DRAW_CUDA_DEFINE_LAUNCHER
}  // namespace mmltk::backend::imaging::raster::detail
