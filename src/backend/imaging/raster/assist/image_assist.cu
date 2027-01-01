#include "image_assist_cuda.h"
#include "detail/raster_math.cuh"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cub/block/block_reduce.cuh>
#include <cub/device/device_radix_sort.cuh>
#include <algorithm>
#include <cmath>

namespace mmltk::backend::imaging::raster::detail::assist {
namespace {
/// Threads in a standard linear assist block.
constexpr int threads = frameworks::gpu::launch::kDefaultLinearThreads;
/// Limit evidence partials so one block can finish each candidate.
constexpr int max_partials = 128;
static_assert(max_partials <= threads, "one final block must reduce every partial");
/// Maximum seeds copied into a single by-value kernel launch.
constexpr unsigned seed_packet_capacity = 32;
static_assert(seed_packet_capacity <= threads, "one thread must load each seed in a packet");
/// Compute the blocks required to cover a linear pixel range.
using frameworks::gpu::launch::linear_blocks_for;

/// Return the current thread’s flattened pixel position.
__device__ unsigned pixel_index() {
  return blockIdx.x * blockDim.x + threadIdx.x;
}

/// Pair a local storage index with crop-relative coordinates.
struct AreaPixel {
  /// Linear position within the processed rectangle.
  unsigned index;
  /// Column measured from the crop origin.
  unsigned x;
  /// Row measured from the crop origin.
  unsigned y;
  /// Whether this thread owns a pixel in the area.
  bool valid;
};

/// Skip excess threads and masked-out pixels before computing image coordinates.
__device__ AreaPixel area_pixel(Rect area, const std::uint8_t* mask = nullptr) {
  const auto i = pixel_index();
  if (i >= area.width * area.height || (mask && !mask[i]))
    return {i, 0, 0, false};
  return {i, area.x + i % area.width, area.y + i / area.width, true};
}

/// Fetch RGB bytes through the bound plane’s channel layout.
__device__ uchar3 rgb(Image image, unsigned x, unsigned y) {
  return make_uchar3(image.descriptor.channel(image.pixels, x, y, 0),
                     image.descriptor.channel(image.pixels, x, y, 1),
                     image.descriptor.channel(image.pixels, x, y, 2));
}

/// Convert a byte triplet to circular hue and normalized saturation and brightness.
__device__ AnnotationColor hsv(uchar3 pixel) {
  const float r = pixel.x, g = pixel.y, b = pixel.z;
  const float v = fmaxf(r, fmaxf(g, b)), delta = v - fminf(r, fminf(g, b));
  if (delta == 0.F)
    return {0, 0, v / 255};
  float h = v == r ? (g - b) / delta : v == g ? 2 + (b - r) / delta : 4 + (r - g) / delta;
  return {(h < 0 ? h + 6 : h) * 60, delta / v, v / 255};
}

/// Keep full weight through the core and decrease linearly toward the outer limit.
__device__ float ramp(float distance, float core, float outer) {
  if (distance <= core)
    return 1;
  return distance < outer ? (outer - distance) / (outer - core) : 0;
}

/// Choose positive or negative tolerances from the sign of the channel difference.
__device__ float axis(float delta, float inner_minus, float inner_plus, float outer_minus,
                      float outer_plus) {
  return delta < 0 ? ramp(-delta, inner_minus, outer_minus) : ramp(delta, inner_plus, outer_plus);
}

/// Combine channels by minimum weight, ignoring hue for achromatic comparisons.
__device__ float color_membership(const AssistColorSelection& c, AnnotationColor sample) {
  // Neutral samples have no hue. The S/V intervals still apply in full.
  float hue = 1;
  if (sample.saturation > 0 && c.swatch.saturation > 0) {
    const float distance = remainderf(sample.hue - c.swatch.hue, 360.F);
    // Both representations of the antipode use the positive-side tolerance.
    hue = axis(distance == -180.F ? 180.F : distance, c.core_minus.hue, c.core_plus.hue,
               c.outer_minus.hue, c.outer_plus.hue);
  }
  return fminf(
      hue, fminf(axis(sample.saturation - c.swatch.saturation, c.core_minus.saturation,
                      c.core_plus.saturation, c.outer_minus.saturation, c.outer_plus.saturation),
                 axis(sample.value - c.swatch.value, c.core_minus.value, c.core_plus.value,
                      c.outer_minus.value, c.outer_plus.value)));
}

/// Combine color and edge weights or exclude barriers during connected traversal.
__device__ float criteria(const Layer& layer, unsigned x, unsigned y) {
  const float color =
      layer.color.enabled ? color_membership(layer.color, hsv(rgb(layer.image, x, y))) : 1;
  if (!layer.edges)
    return color;
  const float edge = static_cast<float>(layer.edges.at(x, y)) / 255.F;
  return layer.connected ? (layer.edges.barrier(x, y) ? 0 : color) : fminf(color, edge);
}

/// Write the HSV sample from one requested pixel.
__global__ void pick_kernel(Image image, int x, int y, AnnotationColor* out) {
  *out = hsv(rgb(image, x, y));
}

/// Calculate rounded byte luminance from weighted RGB channels.
__global__ void luma_kernel(Image image, std::uint8_t* out) {
  const unsigned i = pixel_index();
  if (i >= image.width * image.height)
    return;
  const auto p = rgb(image, i % image.width, i / image.width);
  out[i] = static_cast<std::uint8_t>((77U * p.x + 150U * p.y + 29U * p.z + 128U) >> 8);
}

/// Normalize derivative magnitude, retaining nonzero byte responses above the cutoff.
__global__ void magnitude_kernel(int pixels, const short* h, const short* v, float scale,
                                 float threshold, std::uint8_t* out) {
  const unsigned i = pixel_index();
  if (i >= pixels)
    return;
  const float m = fminf(1.F, hypotf(h[i], v[i]) / scale);
  out[i] = m > 0 && m >= threshold ? max(1U, __float2uint_rn(255 * m)) : 0;
}

/// Sum squared derivatives for ridge comparisons without a square root.
__device__ float gradient_squared(const short* h, const short* v, unsigned i) {
  const float x = v[i], y = h[i];
  return x * x + y * y;
}

/// Suppress nonmaximal Canny responses along the quantized gradient direction.
__global__ void canny_maxima_kernel(int width, int height, const short* h, const short* v,
                                    float threshold, std::uint8_t* out) {
  const unsigned i = pixel_index();
  if (i >= width * height)
    return;
  const int x = static_cast<int>(i % width), y = static_cast<int>(i / width);
  const float dx = v[i], dy = h[i], ax = fabsf(dx), ay = fabsf(dy);
  const int sx = ay > 2.41421356F * ax ? 0 : 1;
  const int sy = ay < .41421356F * ax ? 0 : (dx * dy < 0 ? -1 : 1);
  const auto before =
      static_cast<unsigned>(max(0, min(height - 1, y - sy)) * width + max(0, x - sx));
  const auto after =
      static_cast<unsigned>(max(0, min(height - 1, y + sy)) * width + min(width - 1, x + sx));
  const float m = gradient_squared(h, v, i);
  // An asymmetric tie retains one pixel of a flat gradient ridge.
  out[i] = m > 0 && m >= threshold * threshold && m >= gradient_squared(h, v, before) &&
                   m > gradient_squared(h, v, after)
               ? 255
               : 0;
}

/// Mark component labels containing a surviving strong response.
__global__ void canny_strong_kernel(int pixels, const short* h, const short* v, float threshold,
                                    const unsigned* labels, unsigned* strong,
                                    const std::uint8_t* out) {
  const unsigned i = pixel_index();
  if (i < pixels && out[i] && gradient_squared(h, v, i) >= threshold * threshold)
    atomicOr(strong + labels[i], 1U);
}

/// Discard ridge pixels with no strong response in their component.
__global__ void canny_connected_kernel(int pixels, const unsigned* labels, const unsigned* strong,
                                       std::uint8_t* out) {
  const unsigned i = pixel_index();
  if (i < pixels)
    out[i] = out[i] && strong[labels[i]] ? 255 : 0;
}

// CLEANUP-IGNORE: Independent kernels share only launch-index bounds and coordinates; eligibility and accumulation have different outputs and membership semantics.
/// Mark traversable pixels inside the active selection domain.
__global__ void eligibility_kernel(Layer layer, std::uint8_t* out) {
  const unsigned i = pixel_index();
  if (i >= layer.image.width * layer.image.height)
    return;
  const unsigned x = i % layer.image.width, y = i / layer.image.width;
  out[i] = layer.contains(x, y) && criteria(layer, x, y) > 0 ? 255 : 0;
}

/// Detect contact with the area boundary or neighboring excluded pixels.
__device__ bool domain_border(Layer layer, Rect area, unsigned x, unsigned y) {
  return x == area.x || y == area.y || x + 1 == area.x + area.width ||
         y + 1 == area.y + area.height || !layer.contains(x - 1, y) || !layer.contains(x + 1, y) ||
         !layer.contains(x, y - 1) || !layer.contains(x, y + 1);
}

/// Group equal labels within the active warp before updating shared counts.
__device__ void count_warp_label(unsigned* counts, unsigned label) {
  const unsigned peers = __match_any_sync(__activemask(), label);
  if ((threadIdx.x & 31U) == static_cast<unsigned>(__ffs(static_cast<int>(peers)) - 1))
    atomicAdd(counts + label, static_cast<unsigned>(__popc(peers)));
}

/// Count foreground populations or mark background labels open to the boundary.
__global__ void component_stats_kernel(Layer layer, Rect area, const std::uint8_t* input,
                                       const unsigned* labels, unsigned* counts, bool holes) {
  const unsigned i = pixel_index();
  if (i >= area.width * area.height || (input[i] != 0) == holes)
    return;
  const unsigned x = area.x + i % area.width, y = area.y + i / area.width;
  if (holes) {
    if (!layer.contains(x, y) || domain_border(layer, area, x, y))
      atomicExch(counts + labels[i], 1U);
  } else {
    // Neighboring pixels usually belong to the same component. Aggregate by
    // label within the active warp before touching its shared global counter.
    count_warp_label(counts, labels[i]);
  }
}

/// Combine packed component keys while preserving deterministic tie order.
struct MaximumComponent {
  /// Return the larger packed area and inverted-label key.
  __device__ unsigned long long operator()(unsigned long long a, unsigned long long b) const {
    return max(a, b);
  }
};

/// Select the largest nonempty component, favoring smaller labels on ties.
__global__ void largest_component_kernel(unsigned count, const unsigned* counts,
                                         unsigned long long* largest) {
  const unsigned i = pixel_index();
  const auto key = i <= count && counts[i]
                       ? (static_cast<unsigned long long>(counts[i]) << 32) | (0xffffffffU - i)
                       : 0ULL;
  /// Reduce packed component priorities within one block.
  using Reduce = cub::BlockReduce<unsigned long long, threads>;
  __shared__ typename Reduce::TempStorage scratch;
  const auto best = Reduce(scratch).Reduce(key, MaximumComponent{});
  if (!threadIdx.x && best)
    atomicMax(largest, best);
}

/// Pack each positive population above its inverted label for descending ranking.
__global__ void component_keys_kernel(unsigned count, const unsigned* counts,
                                      unsigned long long* keys) {
  const unsigned i = pixel_index();
  if (i <= count)
    keys[i] =
        counts[i] ? (static_cast<unsigned long long>(counts[i]) << 32) | (0xffffffffU - i) : 0;
}

/// Fill enclosed holes or discard foreground below the area or rank cutoff.
__global__ void component_apply_kernel(unsigned count, std::uint8_t* mask, const unsigned* labels,
                                       const unsigned* counts, const unsigned long long* ranked,
                                       bool holes, unsigned maximum, unsigned minimum) {
  const unsigned i = pixel_index();
  if (i >= count)
    return;
  if (holes) {
    if (!mask[i] && !counts[labels[i]])
      mask[i] = 255;
  } else if (mask[i]) {
    const auto label = labels[i];
    const auto key = (static_cast<unsigned long long>(counts[label]) << 32) | (0xffffffffU - label);
    if (counts[label] < minimum || key < ranked[min(maximum, count + 1) - 1])
      mask[i] = 0;
  }
}

/// Describe one pixel’s position in a horizontal or vertical scan.
struct SegmentLine {
  /// Element stride to the next pixel along the line.
  unsigned step;
  /// Zero-based distance from the line start.
  unsigned position;
  /// Number of pixels in this row or column.
  unsigned length;

  /// Derive stride, position and line extent from the area and traversal direction.
  __device__ SegmentLine(Rect area, unsigned i, bool vertical)
      : step(vertical ? area.width : 1U),
        position(vertical ? i / area.width : i % area.width),
        length(vertical ? area.height : area.width) {}
};
// Exact square opening in three linear passes. First mark the start of
// every width-wide horizontal span, then keep only starts shared by at
// least width consecutive rows. Restoring each surviving span recovers
// all covered pixels without shifting even widths or padding crop edges.
/// Stage of the separable minimum-width opening.
enum class OpeningPass : std::uint8_t {
  /// Mark row positions where a full-width segment starts.
  Starts,
  /// Keep starts spanning the required vertical distance.
  Columns,
  /// Restore retained horizontal coverage from surviving starts.
  Restore
};

/// Apply one opening pass to remove thin bridges and narrow features.
__global__ void segment_open_kernel(Rect area, const std::uint8_t* input, std::uint8_t* output,
                                    unsigned width, OpeningPass pass) {
  // CLEANUP-IGNORE: Only the thread index and bounds guard match segment_extend_kernel. Square opening and edge expansion use distinct mask operations.
  const unsigned i = pixel_index();
  if (i >= area.width * area.height)
    return;
  if (pass == OpeningPass::Restore) {
    if (!input[i])
      return;
    // Stop at the next surviving start so overlapping spans have one
    // writer per pixel and empty rows need no serial scan.
    output[i] = 255;
    for (unsigned k = 1; k < width && !input[i + k]; ++k)
      output[i + k] = 255;
    return;
  }
  if (!input[i]) {
    output[i] = 0;
    return;
  }
  const SegmentLine line{area, i, pass == OpeningPass::Columns};
  if (line.position && input[i - line.step])
    return;
  unsigned n = 1;
  while (n < line.length - line.position && input[i + n * line.step])
    ++n;
  const unsigned keep = n < width ? 0 : (pass == OpeningPass::Starts ? n - width + 1 : n);
  for (unsigned k = 0; k < n; ++k)
    output[i + k * line.step] = k < keep ? 255 : 0;
}

/// Associate bounded gaps with their surrounding component and mark available interiors. An open
/// gap between arms of the same island faces inward. Preserve the foreground IDs for the next axis.
__global__ void segment_gaps_kernel(Layer layer, Rect area, const std::uint8_t* mask,
                                    unsigned* labels, unsigned* interiors, bool vertical) {
  const unsigned i = pixel_index();
  if (i >= area.width * area.height || mask[i])
    return;
  const SegmentLine line{area, i, vertical};
  if (!line.position || !mask[i - line.step])
    return;
  const unsigned owner = labels[i - line.step];
  for (unsigned k = 0, j = i; k < line.length - line.position; ++k, j += line.step) {
    if (mask[j]) {
      if (labels[j] != owner)
        return;
      if (interiors)
        atomicExch(interiors + owner, 1U);
      for (unsigned at = i; at < j; at += line.step)
        labels[at] = owner;
      return;
    }
    if (!layer.contains(area.x + j % area.width, area.y + j / area.width))
      return;
  }
}

/// Find the requested contour, falling back to outer edges for solid islands.
__global__ void segment_edges_kernel(Rect area, const std::uint8_t* mask, const unsigned* labels,
                                     const unsigned* interiors, std::uint8_t* edges) {
  const unsigned i = pixel_index();
  if (i >= area.width * area.height)
    return;
  edges[i] = 0;
  if (!mask[i])
    return;
  const unsigned x = i % area.width, y = i / area.width, owner = labels[i];
  // A solid island has no inner side. Its only contour is the outer one.
  const bool inside = interiors && interiors[owner];
  for (int dy = -1; dy <= 1; ++dy) {
    for (int dx = -1; dx <= 1; ++dx) {
      const unsigned nx = x + dx, ny = y + dy;
      if (nx < area.width && ny < area.height) {
        const unsigned j = ny * area.width + nx;
        if (mask[j] || (labels[j] == owner) != inside)
          continue;
      } else if (inside)
        continue;
      edges[i] = 255;
      return;
    }
  }
}

/// Extend contour support along foreground runs to the requested band width. Two perpendicular
/// passes stay within connected foreground and cost linear time in mask area regardless of width.
__global__ void segment_extend_kernel(Rect area, const std::uint8_t* mask,
                                      const std::uint8_t* edges, std::uint8_t* result,
                                      unsigned width, bool vertical) {
  const unsigned i = pixel_index();
  if (i >= area.width * area.height)
    return;
  if (!mask[i] || edges[i]) {
    result[i] = edges[i];
    return;
  }
  const SegmentLine line{area, i, vertical};
  if (line.position && mask[i - line.step] && !edges[i - line.step])
    return;
  const bool left = line.position && edges[i - line.step];
  unsigned n = 1;
  const unsigned remaining = line.length - line.position;
  while (n < remaining && mask[i + n * line.step] && !edges[i + n * line.step])
    ++n;
  const bool right = n < remaining && edges[i + n * line.step];
  for (unsigned k = 0; k < n; ++k)
    result[i + k * line.step] = (left && k + 1 < width) || (right && n - k < width) ? 255 : 0;
}

/// Flag eligible labels that reach the active boundary.
__global__ void mark_open_kernel(Layer layer, const std::uint8_t* input, const unsigned* labels,
                                 unsigned* open) {
  const unsigned i = pixel_index(), width = layer.image.width, height = layer.image.height;
  if (i < width * height && input[i] &&
      domain_border(layer, {0, 0, width, height}, i % width, i / width))
    atomicExch(open + labels[i], 1U);
}

/// Clear traversal eligibility for every marked open component.
__global__ void exclude_open_kernel(unsigned count, std::uint8_t* input, const unsigned* labels,
                                    const unsigned* open) {
  const unsigned i = pixel_index();
  if (i < count && open[labels[i]])
    input[i] = 0;
}

/// Threshold mask bytes or positive membership into scoped binary support.
__global__ void cleanup_input_kernel(Layer layer, Rect area, const std::uint8_t* mask,
                                     const float* field, std::uint8_t* output, unsigned threshold) {
  const auto [i, x, y, valid] = area_pixel(area);
  if (!valid)
    return;
  output[i] = layer.contains(x, y) && (mask ? mask[i] >= threshold
                                            : field[std::size_t(y) * layer.image.width + x] > 0)
                  ? 255
                  : 0;
}

/// Apply cleaned coverage within the domain and optional hint envelope.
__global__ void cleanup_apply_kernel(Layer layer, Rect area, const std::uint8_t* input,
                                     std::uint8_t* mask, float* field, const std::uint8_t* limit) {
  const auto [i, x, y, valid] = area_pixel(area);
  if (!valid)
    return;
  const auto value = limit && !limit[i] ? std::uint8_t{0} : input[i];
  if (field)
    field[std::size_t(y) * layer.image.width + x] = layer.contains(x, y) && value ? 1.F : 0.F;
  if (mask && layer.contains(x, y))
    mask[i] = value;
}

/// Accumulate per-channel histograms from active hint pixels using block-local bins.
__global__ void hint_histogram_kernel(Layer layer, Rect area, const std::uint8_t* hint,
                                      unsigned* histogram) {
  __shared__ unsigned local[hint_histogram_size];
  for (unsigned i = threadIdx.x; i < hint_histogram_size; i += blockDim.x)
    local[i] = 0;
  __syncthreads();
  for (unsigned i = pixel_index(); i < area.width * area.height; i += gridDim.x * blockDim.x) {
    const auto x = area.x + i % area.width, y = area.y + i / area.width;
    if (!hint[i] || !layer.contains(x, y))
      continue;
    const auto p = rgb(layer.image, x, y);
    count_warp_label(local, p.x);
    count_warp_label(local, 256U + p.y);
    count_warp_label(local, 512U + p.z);
  }
  __syncthreads();
  for (unsigned i = threadIdx.x; i < hint_histogram_size; i += blockDim.x)
    if (local[i])
      atomicAdd(histogram + i, local[i]);
}

/// Fix the growth reference at the channel means after trimming ten percent from each tail.
__global__ void hint_color_kernel(const unsigned* histogram, HintColor* color) {
  const unsigned channel = threadIdx.x;
  if (channel >= 3)
    return;
  histogram += std::size_t(channel) * 256;
  unsigned count = 0;
  for (unsigned i = 0; i < 256; ++i)
    count += histogram[i];
  // A channel-wise 10% trimmed mean rejects small dark/bright mask fringes.
  // Fixed-range matching uses this one reference, so color cannot drift as it grows.
  const unsigned trim = count / 10, end = count - trim;
  unsigned cumulative = 0;
  float sum = 0;
  for (unsigned i = 0; i < 256; ++i) {
    const unsigned next = cumulative + histogram[i];
    const unsigned first = max(cumulative, trim), last = min(next, end);
    if (last > first)
      sum += static_cast<float>(last - first) * static_cast<float>(i);
    cumulative = next;
  }
  color->rgb[channel] = count ? sum / static_cast<float>(count - 2 * trim) : 0.F;
  if (!channel)
    color->count = count;
}

/// Require a sampled color and all channel differences within tolerance.
__device__ bool hint_color_matches(Layer layer, unsigned x, unsigned y, const HintColor* color,
                                   float tolerance) {
  const auto p = rgb(layer.image, x, y);
  return color->count && fabsf(float(p.x) - color->rgb[0]) <= tolerance &&
         fabsf(float(p.y) - color->rgb[1]) <= tolerance &&
         fabsf(float(p.z) - color->rgb[2]) <= tolerance;
}

/// Restrict hint growth to matching non-barrier pixels inside the search envelope.
__global__ void hint_eligibility_kernel(Layer layer, Rect area, const std::uint8_t* envelope,
                                        const HintColor* color, float tolerance,
                                        std::uint8_t* eligible) {
  const auto [i, x, y, valid] = area_pixel(area);
  if (!valid)
    return;
  eligible[i] = envelope[i] && layer.contains(x, y) && !layer.edges.barrier(x, y) &&
                        hint_color_matches(layer, x, y, color, tolerance)
                    ? 255
                    : 0;
}

/// Count overlap with the hint by component and optionally flag open boundaries.
__global__ void hint_overlap_kernel(Layer layer, Rect area, const std::uint8_t* hint,
                                    const std::uint8_t* eligible, const unsigned* labels,
                                    unsigned* counts, unsigned* open) {
  const unsigned i = pixel_index();
  if (i >= area.width * area.height || !eligible[i])
    return;
  if (open && domain_border(layer, area, area.x + i % area.width, area.y + i / area.width))
    atomicExch(open + labels[i], 1U);
  if (hint[i])
    count_warp_label(counts, labels[i]);
}

/// Discard overlap counts belonging to open components.
__global__ void hint_close_kernel(unsigned count, const unsigned* open, unsigned* counts) {
  const unsigned i = pixel_index();
  if (i <= count && open[i])
    counts[i] = 0;
}

/// Require eligible overlap and optionally membership in the dominant component.
__device__ bool hint_selected(unsigned i, const std::uint8_t* eligible, const unsigned* labels,
                              const unsigned* counts, const unsigned long long* largest,
                              bool dominant) {
  if (!eligible[i])
    return false;
  const auto label = labels[i];
  return counts[label] && (!dominant || static_cast<unsigned>(*largest) == 0xffffffffU - label);
}

/// Apply selected hint components and optionally include matching adjacent boundary pixels.
__global__ void hint_apply_kernel(Layer layer, Rect area, const std::uint8_t* eligible,
                                  const unsigned* labels, const unsigned* counts,
                                  const unsigned long long* largest, bool dominant,
                                  bool include_edges, const std::uint8_t* envelope,
                                  const HintColor* color, float tolerance, std::uint8_t* output,
                                  std::uint8_t* support) {
  const auto [i, x, y, valid] = area_pixel(area);
  if (!valid)
    return;
  bool selected = hint_selected(i, eligible, labels, counts, largest, dominant);
  if (!selected && include_edges && envelope[i] && layer.contains(x, y) &&
      layer.edges.barrier(x, y) && hint_color_matches(layer, x, y, color, tolerance)) {
    for (int dy = -1; dy <= 1; ++dy)
      for (int dx = -1; dx <= 1; ++dx) {
        const int xx = int(i % area.width) + dx, yy = int(i / area.width) + dy;
        if (xx >= 0 && yy >= 0 && xx < int(area.width) && yy < int(area.height))
          selected |= hint_selected(unsigned(yy) * area.width + unsigned(xx), eligible, labels,
                                    counts, largest, dominant);
      }
  }
  output[i] = selected ? 255 : 0;
  support[i] = output[i];
}

/// Write active mask pixels into the requested weighted field or binary preview.
__global__ void mask_preview_kernel(Layer layer, Rect area, const std::uint8_t* mask, float weight,
                                    float* field, std::uint8_t* selection) {
  const auto pixel = area_pixel(area, mask);
  if (!pixel.valid || !layer.contains(pixel.x, pixel.y))
    return;
  const auto at = std::size_t(pixel.y) * layer.image.width + pixel.x;
  if (field)
    field[at] = weight < 0 ? fminf(field[at], weight) : fmaxf(field[at], weight);
  if (selection)
    selection[at] = 255;
}

/// Render binary selection as opaque black and white pixels.
__global__ void black_white_kernel(unsigned count, const std::uint8_t* selection, uchar4* output) {
  const unsigned i = pixel_index();
  if (i < count) {
    const auto value = selection[i];
    output[i] = make_uchar4(value, value, value, 255);
  }
}

/// Mark selected components touching eligible anchor pixels under the chosen adjacency.
__global__ void touching_labels_kernel(Layer layer, const unsigned* labels,
                                       const std::uint8_t* anchor, const float* suppression,
                                       bool eight, unsigned* touched, const float* selected) {
  const unsigned i = pixel_index();
  if (i >= layer.image.width * layer.image.height || selected[i] <= 0)
    return;
  const int x = int(i % layer.image.width), y = int(i / layer.image.width);
  for (int dy = -1; dy <= 1; ++dy)
    for (int dx = -1; dx <= 1; ++dx) {
      if (!eight && dx && dy)
        continue;
      const int nx = x + dx, ny = y + dy;
      if (nx < 0 || ny < 0 || nx >= layer.image.width || ny >= layer.image.height)
        continue;
      const auto at = std::size_t(ny) * layer.image.width + nx;
      if (suppression ? suppression[at] < 0 : anchor[at] != 0) {
        atomicOr(touched + labels[i], 1U);
        return;
      }
    }
}

/// Zero untouched components while preserving the remaining soft weights.
__global__ void touching_apply_kernel(unsigned count, const unsigned* labels,
                                      const unsigned* touched, float* selected) {
  const unsigned i = pixel_index();
  if (i < count && selected[i] > 0 && !touched[labels[i]])
    selected[i] = 0;
}

/// Carry one bounded subset of the ordered seed edits by value.
struct SeedPacket {
  /// Seed positions and footprint flags copied for this launch.
  Seed values[seed_packet_capacity];
};

/// Apply signed component and brush edits in order, continuing previous packets.
__global__ void fold_kernel(Layer layer, const std::uint8_t* eligible, const unsigned* labels,
                            SeedPacket packet, int count, bool first, float radius, float hardness,
                            float spread, bool criteria_enabled, float* selected) {
  __shared__ unsigned clicked[seed_packet_capacity];
  __shared__ int actions[seed_packet_capacity];
  if (threadIdx.x < count) {
    const int position = packet.values[threadIdx.x].position, i = abs(position) - 1;
    actions[threadIdx.x] = eligible[i] ? position : 0;
    clicked[threadIdx.x] = labels[i];
  }
  __syncthreads();
  // CLEANUP-IGNORE: Launch bounds and coordinates precede distinct seed-fold, edge-expansion and accumulation kernels; their algorithms are independent.
  const unsigned i = pixel_index();
  if (i >= layer.image.width * layer.image.height)
    return;
  const unsigned x = i % layer.image.width, y = i / layer.image.width;
  float member = first ? 0 : selected[i];
  if (eligible[i]) {
    const float match = criteria(layer, x, y);
    const float fuzzy = spread >= 1 ? 1 : fminf(1.F, match / fmaxf(1e-6F, 1 - spread));
    for (int n = 0; n < count; ++n) {
      const auto seed = packet.values[n];
      if (!actions[n] || clicked[n] != labels[i])
        continue;
      float coverage = 0;
      if (seed.brush) {
        const unsigned origin = abs(seed.position) - 1;
        const unsigned sx = origin % layer.image.width, sy = origin / layer.image.width;
        const float dx = float(x) - float(sx), dy = float(y) - float(sy);
        const float distance = sqrtf(dx * dx + dy * dy);
        coverage = distance <= radius * hardness
                       ? 1
                       : fmaxf(0.F, (radius - distance) / fmaxf(1e-6F, radius * (1 - hardness)));
        coverage *= fuzzy;
      } else if (criteria_enabled)
        coverage = fuzzy;
      member = actions[n] > 0 ? fmaxf(member, coverage) : fminf(member, 1 - coverage);
    }
  } else
    member = 0;
  selected[i] = member;
}

// CLEANUP-IGNORE: The signature tail and pixel-coordinate guard precede an independent edge-expansion algorithm.
/// Extend neighboring coverage to barrier pixels in the active domain.
__global__ void include_edges_kernel(Layer layer, const float* input, float* output) {
  // CLEANUP-IGNORE: Only pixel-index bounds/coordinates match the independent membership kernels.
  const unsigned i = pixel_index();
  if (i >= layer.image.width * layer.image.height)
    return;
  const unsigned x = i % layer.image.width, y = i / layer.image.width;
  float value = input[i];
  if (layer.edges.barrier(x, y) && layer.contains(x, y)) {
    for (int dy = -1; dy <= 1; ++dy)
      for (int dx = -1; dx <= 1; ++dx) {
        const int nx = int(x) + dx, ny = int(y) + dy;
        if (nx >= 0 && ny >= 0 && nx < layer.image.width && ny < layer.image.height &&
            layer.contains(nx, ny))
          value = fmaxf(value, input[ny * layer.image.width + nx]);
      }
  }
  output[i] = value;
}

/// Apply domain, inversion and signed weight, writing optional sums and selection support.
__global__ void accumulate_kernel(Layer layer, const float* selected, bool inverted, float weight,
                                  float* sum, float* preview, std::uint8_t* selection,
                                  bool neutral) {
  const unsigned i = pixel_index();
  if (i >= layer.image.width * layer.image.height)
    return;
  const unsigned x = i % layer.image.width, y = i / layer.image.width;
  float membership = 0;
  if (layer.contains(x, y)) {
    membership = selected ? selected[i] : criteria(layer, x, y);
    if (inverted)
      membership = 1 - membership;
  }
  const float signed_value = membership * weight;
  if (sum)
    sum[i] += signed_value;
  if (preview)
    preview[i] = neutral ? membership : signed_value;
  if (selection)
    selection[i] = membership > 0 ? 255 : 0;
}

/// Render signed or monochrome evidence with alpha proportional to clamped magnitude.
__global__ void heatmap_kernel(int pixels, const float* field, float opacity, bool monochrome,
                               uchar4* out) {
  const unsigned i = pixel_index();
  if (i >= pixels)
    return;
  const float e = field ? field[i] : 0;
  const unsigned char a = __float2uint_rn(255 * opacity * fminf(1.F, fabsf(e)));
  out[i] = monochrome ? make_uchar4(255, 255, 255, a)
           : e < 0    ? make_uchar4(0, 100, 255, a)
                      : make_uchar4(255, 80, 0, a);
}

/// Combine per-candidate statistics for parallel reduction.
struct AddPartial {
  /// Add mask and box sums and their sample counts independently.
  __device__ Partial operator()(Partial a, Partial b) const {
    return {a.mask_sum + b.mask_sum, a.box_sum + b.box_sum, a.mask_count + b.mask_count,
            a.box_count + b.box_count};
  }
};

/// Reduce evidence statistics from one thread block.
__device__ Partial reduce(Partial value) {
  /// Block-wide accumulator for the four candidate statistics.
  using Reduce = cub::BlockReduce<Partial, threads>;
  __shared__ typename Reduce::TempStorage scratch;
  return Reduce(scratch).Reduce(value, AddPartial{});
}

/// Clamp each pixel’s signed field to the interval from minus one to one before summing box and
/// mask contributions separately.
__global__ void partial_kernel(Image image, const float* field,
                               const __grid_constant__ Candidates candidates, Partial* partials) {
  const auto& candidate = candidates.items[blockIdx.y];
  Partial p{};
  const auto scan = candidate.scan;
  const unsigned size = scan.width * scan.height;
  for (unsigned pidx = pixel_index(); pidx < size; pidx += gridDim.x * threads) {
    const unsigned x = scan.x + pidx % scan.width, y = scan.y + pidx / scan.width,
                   i = y * image.width + x;
    const float e = fminf(1.F, fmaxf(-1.F, field[i]));
    if (candidate.box.contains(x, y)) {
      p.box_sum += e;
      ++p.box_count;
    }
    if (candidate.mask_contains(x, y)) {
      p.mask_sum += e;
      ++p.mask_count;
    }
  }
  const auto result = reduce(p);
  if (threadIdx.x == 0)
    partials[blockIdx.y * gridDim.x + blockIdx.x] = result;
}

/// Average mask evidence first, falling back to the box mean or zero.
__global__ void finish_kernel(const Partial* partials, unsigned stride, float* out) {
  const auto total =
      reduce(threadIdx.x < stride ? partials[blockIdx.x * stride + threadIdx.x] : Partial{});
  if (threadIdx.x == 0)
    out[blockIdx.x] = static_cast<float>(total.mask_count  ? total.mask_sum / total.mask_count
                                         : total.box_count ? total.box_sum / total.box_count
                                                           : 0);
}

/// Mark the union of candidate rectangles in a shared crop-sized plane.
__global__ void boxes_kernel(int width, const __grid_constant__ Candidates candidates,
                             unsigned* output) {
  const auto box = candidates.items[blockIdx.y].box;
  const unsigned i = pixel_index();
  if (i < box.width * box.height)
    atomicExch(output + std::size_t(box.y + i / box.width) * width + box.x + i % box.width, 1U);
}

/// Seed a binary area from mask support or box coverage when no mask exists.
__global__ void initialize_mask_kernel(Candidate input, Rect area, std::uint8_t* output) {
  const auto [i, x, y, valid] = area_pixel(area);
  if (!valid)
    return;
  output[i] =
      (input.binary || input.logits.values ? input.mask_contains(x, y) : input.box.contains(x, y))
          ? 255
          : 0;
}

/// Claim maximum covering order or remove pixels covered by strictly higher orders.
template <bool Claim>
__global__ void occlude_masks_kernel(unsigned width, const __grid_constant__ MaskOcclusions masks,
                                     unsigned* owners) {
  const auto m = masks.items[blockIdx.y];
  const unsigned i = pixel_index();
  if (!m.pixels || i >= m.area.width * m.area.height || !m.pixels[i])
    return;
  auto* owner =
      owners + std::size_t(m.area.y + i / m.area.width) * width + m.area.x + i % m.area.width;
  if constexpr (Claim) {
    if (m.occludes && m.order)
      atomicMax(owner, m.order);
  } else if (*owner > m.order)
    m.pixels[i] = 0;
}

/// Expand binary bytes into floating-point membership weights.
__global__ void mask_membership_kernel(unsigned size, const std::uint8_t* input, float* output) {
  const unsigned i = pixel_index();
  if (i < size)
    output[i] = input[i] ? 1.F : 0.F;
}

/// Apply inversion and the requested Boolean mask edit within the layer’s scope.
__global__ void refine_mask_kernel(Layer layer, const float* selected, bool inverted,
                                   MaskOperation operation, Rect area, const float* local,
                                   std::uint8_t* output) {
  const auto [i, x, y, valid] = area_pixel(area);
  if (!valid)
    return;
  if (layer.clip_to_domain && !layer.domain.contains(x, y)) {
    output[i] = 0;
    return;
  }
  if (!layer.contains(x, y))
    return;
  const auto at = y * layer.image.width + x;
  float value = local ? local[i] : selected ? selected[at] : criteria(layer, x, y);
  if (inverted)
    value = 1 - value;
  const bool selection = value > 0, original = output[i] != 0;
  bool result{};
  switch (operation) {
    case MaskOperation::Add:
      result = original || selection;
      break;
    case MaskOperation::Subtract:
      result = original && !selection;
      break;
    case MaskOperation::Intersect:
      result = original && selection;
      break;
    case MaskOperation::Replace:
      result = selection;
      break;
    case MaskOperation::None:
      result = original;
      break;
  }
  output[i] = result ? 255 : 0;
}

/// Erase foreground outside the supplied union of clip rectangles.
__global__ void clip_mask_kernel(Rect area, std::uint8_t* output,
                                 const __grid_constant__ ClipRegions regions) {
  const auto [i, x, y, valid] = area_pixel(area, output);
  if (!valid)
    return;
  for (unsigned n = 0; n < regions.count; ++n)
    if (regions.items[n].contains(x, y))
      return;
  output[i] = 0;
}

/// Combine foreground extrema represented by minimum and exclusive maximum coordinates.
struct UnionBounds {
  /// Take the smaller origins and larger upper edges across two partial bounds.
  __device__ Rect operator()(Rect a, Rect b) const {
    return {min(a.x, b.x), min(a.y, b.y), max(a.width, b.width), max(a.height, b.height)};
  }
};

/// Seed empty bounds with maximum origins and zero upper edges.
__global__ void initialize_bounds_kernel(const __grid_constant__ MaskBounds masks, int count) {
  if (threadIdx.x < count)
    *masks.items[threadIdx.x].bounds = {~0U, ~0U, 0, 0};
}

/// Merge per-block nonzero extents into crop-local output corners using atomic updates.
__global__ void mask_bounds_kernel(const __grid_constant__ MaskBounds masks) {
  const auto& target = masks.items[blockIdx.y];
  const auto area = target.area;
  if (blockIdx.x * blockDim.x >= area.width * area.height)
    return;
  const auto* input = target.pixels;
  auto* bounds = target.bounds;
  const unsigned i = pixel_index();
  Rect point{~0U, ~0U, 0, 0};
  if (i < area.width * area.height && input[i]) {
    const auto x = area.x + i % area.width, y = area.y + i / area.width;
    point = {x, y, x + 1, y + 1};
  }
  /// Reduce per-pixel corners before issuing global bounds updates.
  using Reduce = cub::BlockReduce<Rect, threads>;
  __shared__ typename Reduce::TempStorage scratch;
  const auto result = Reduce(scratch).Reduce(point, UnionBounds{});
  if (!threadIdx.x && result.width) {
    atomicMin(&bounds->x, result.x);
    atomicMin(&bounds->y, result.y);
    atomicMax(&bounds->width, result.width);
    atomicMax(&bounds->height, result.height);
  }
}
}  // namespace

cudaError_t prepare_kernels() {
  // First-use loading can synchronize unrelated streams. Load this workspace's
  // entry points at initialization, leaving model libraries on their own policy.
  cudaFuncAttributes attributes{};
  cudaError_t status = cudaSuccess;
  const auto prepare = [&](auto... kernel) {
    (
        [&] {
          if (status == cudaSuccess)
            status = cudaFuncGetAttributes(&attributes, kernel);
        }(),
        ...);
  };
  prepare(pick_kernel, luma_kernel, magnitude_kernel, canny_maxima_kernel, canny_strong_kernel,
          canny_connected_kernel, eligibility_kernel, component_stats_kernel,
          largest_component_kernel, component_keys_kernel, component_apply_kernel, mark_open_kernel,
          exclude_open_kernel, cleanup_input_kernel, cleanup_apply_kernel, black_white_kernel,
          fold_kernel, include_edges_kernel, accumulate_kernel, heatmap_kernel, partial_kernel,
          finish_kernel, boxes_kernel, initialize_mask_kernel, occlude_masks_kernel<true>,
          occlude_masks_kernel<false>, mask_membership_kernel, refine_mask_kernel, clip_mask_kernel,
          initialize_bounds_kernel, mask_bounds_kernel);
  prepare(hint_histogram_kernel, hint_color_kernel, hint_eligibility_kernel, hint_overlap_kernel,
          hint_close_kernel, hint_apply_kernel, mask_preview_kernel);
  prepare(touching_labels_kernel, touching_apply_kernel, segment_open_kernel, segment_gaps_kernel,
          segment_edges_kernel, segment_extend_kernel);
  return status;
}

cudaError_t detection_boxes(int width, Candidates boxes, int count, unsigned* output,
                            cudaStream_t stream) {
  unsigned maximum{};
  for (int i = 0; i < count; ++i)
    maximum = std::max(maximum, boxes.items[i].box.width * boxes.items[i].box.height);
  if (!maximum)
    return cudaSuccess;
  boxes_kernel<<<dim3(linear_blocks_for(maximum, threads), count), threads, 0, stream>>>(
      width, boxes, output);
  return cudaGetLastError();
}

cudaError_t initialize_mask(Candidate input, Rect area, std::uint8_t* output, cudaStream_t stream) {
  initialize_mask_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0,
                           stream>>>(input, area, output);
  return cudaGetLastError();
}

cudaError_t mask_membership(Rect area, const std::uint8_t* input, float* output,
                            cudaStream_t stream) {
  mask_membership_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0,
                           stream>>>(area.width * area.height, input, output);
  return cudaGetLastError();
}

cudaError_t refine_mask(Layer layer, const float* selected, bool inverted, MaskOperation operation,
                        Rect area, const float* local, std::uint8_t* output, cudaStream_t stream) {
  refine_mask_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0, stream>>>(
      layer, selected, inverted, operation, area, local, output);
  return cudaGetLastError();
}

cudaError_t clip_mask(Rect area, std::uint8_t* output, ClipRegions regions, cudaStream_t stream) {
  clip_mask_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0, stream>>>(
      area, output, regions);
  return cudaGetLastError();
}

cudaError_t mask_bounds(MaskBounds masks, int count, cudaStream_t stream) {
  if (count <= 0 || count > candidate_batch)
    return cudaErrorInvalidValue;
  unsigned maximum{};
  for (int i = 0; i < count; ++i)
    maximum = std::max(maximum, masks.items[i].area.width * masks.items[i].area.height);
  if (!maximum)
    return cudaErrorInvalidValue;
  initialize_bounds_kernel<<<1, candidate_batch, 0, stream>>>(masks, count);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  mask_bounds_kernel<<<dim3(linear_blocks_for(maximum, threads), count), threads, 0, stream>>>(
      masks);
  return cudaGetLastError();
}

int evidence_tiles(int support) {
  return std::min(max_partials, linear_blocks_for(support, threads));
}

cudaError_t pick(Image image, int x, int y, AnnotationColor* out, cudaStream_t stream) {
  pick_kernel<<<1, 1, 0, stream>>>(image, x, y, out);
  return cudaGetLastError();
}

cudaError_t luminance(Image image, std::uint8_t* out, cudaStream_t stream) {
  luma_kernel<<<linear_blocks_for(image.width * image.height, threads), threads, 0, stream>>>(image,
                                                                                              out);
  return cudaGetLastError();
}

cudaError_t magnitude(int n, const short* h, const short* v, float scale, float threshold,
                      std::uint8_t* out, cudaStream_t stream) {
  magnitude_kernel<<<linear_blocks_for(n, threads), threads, 0, stream>>>(n, h, v, scale, threshold,
                                                                          out);
  return cudaGetLastError();
}

cudaError_t canny_maxima(int width, int height, const short* h, const short* v, float threshold,
                         std::uint8_t* out, cudaStream_t stream) {
  canny_maxima_kernel<<<linear_blocks_for(width * height, threads), threads, 0, stream>>>(
      width, height, h, v, threshold, out);
  return cudaGetLastError();
}

cudaError_t canny_hysteresis(int n, const short* h, const short* v, float threshold,
                             const unsigned* labels, unsigned* strong, std::uint8_t* out,
                             cudaStream_t stream) {
  if (const auto status =
          cudaMemsetAsync(strong, 0, (std::size_t(n) + 1) * sizeof(unsigned), stream);
      status != cudaSuccess)
    return status;
  canny_strong_kernel<<<linear_blocks_for(n, threads), threads, 0, stream>>>(n, h, v, threshold,
                                                                             labels, strong, out);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  canny_connected_kernel<<<linear_blocks_for(n, threads), threads, 0, stream>>>(n, labels, strong,
                                                                                out);
  return cudaGetLastError();
}

cudaError_t eligibility(Layer layer, std::uint8_t* out, cudaStream_t stream) {
  eligibility_kernel<<<linear_blocks_for(layer.image.width * layer.image.height, threads), threads,
                       0, stream>>>(layer, out);
  return cudaGetLastError();
}

cudaError_t closed_components(Layer layer, std::uint8_t* eligible, const unsigned* labels,
                              unsigned* open, cudaStream_t stream) {
  const unsigned count = layer.image.width * layer.image.height;
  if (const auto status =
          cudaMemsetAsync(open, 0, (std::size_t(count) + 1) * sizeof(unsigned), stream);
      status != cudaSuccess)
    return status;
  mark_open_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(layer, eligible,
                                                                              labels, open);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  exclude_open_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(count, eligible,
                                                                                 labels, open);
  return cudaGetLastError();
}

cudaError_t cleanup_input(Layer layer, Rect area, const std::uint8_t* mask, const float* field,
                          std::uint8_t* output, cudaStream_t stream) {
  cleanup_input_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0,
                         stream>>>(layer, area, mask, field, output, 1);
  return cudaGetLastError();
}

cudaError_t cleanup_threshold(Layer layer, Rect area, const std::uint8_t* input,
                              std::uint8_t* output, unsigned threshold, cudaStream_t stream) {
  cleanup_input_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0,
                         stream>>>(layer, area, input, nullptr, output, threshold);
  return cudaGetLastError();
}

cudaError_t island_sort_storage(int count, std::size_t& bytes, cudaStream_t stream) {
  return cub::DeviceRadixSort::SortKeysDescending(
      nullptr, bytes, static_cast<const unsigned long long*>(nullptr),
      static_cast<unsigned long long*>(nullptr), count, 0, 64, stream);
}

cudaError_t cleanup_components(Layer layer, Rect area, std::uint8_t* mask, const unsigned* labels,
                               ComponentScratch scratch, bool holes, unsigned maximum,
                               unsigned minimum, cudaStream_t stream) {
  const unsigned count = area.width * area.height;
  auto* counts = scratch.counts;
  auto* ranked = scratch.keys;
  if (const auto status =
          cudaMemsetAsync(counts, 0, (std::size_t(count) + 1) * sizeof(unsigned), stream);
      status != cudaSuccess)
    return status;
  if (!holes && maximum == 1) {
    if (const auto status = cudaMemsetAsync(ranked, 0, sizeof(*ranked), stream);
        status != cudaSuccess)
      return status;
  }
  component_stats_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(
      layer, area, mask, labels, counts, holes);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  if (!holes) {
    if (maximum == 1) {
      largest_component_kernel<<<linear_blocks_for(count + 1, threads), threads, 0, stream>>>(
          count, counts, ranked);
    } else {
      component_keys_kernel<<<linear_blocks_for(count + 1, threads), threads, 0, stream>>>(
          count, counts, scratch.keys);
      if (const auto status = cudaGetLastError(); status != cudaSuccess)
        return status;
      if (const auto status = cub::DeviceRadixSort::SortKeysDescending(
              scratch.sort, scratch.sort_bytes, scratch.keys, scratch.ranked,
              static_cast<int>(count + 1), 0, 64, stream);
          status != cudaSuccess)
        return status;
      ranked = scratch.ranked;
    }
    if (const auto status = cudaGetLastError(); status != cudaSuccess)
      return status;
  }
  component_apply_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(
      count, mask, labels, counts, ranked, holes, maximum, minimum);
  return cudaGetLastError();
}

cudaError_t segment_open(Rect area, std::uint8_t* mask, std::uint8_t* output, unsigned width,
                         cudaStream_t stream) {
  const auto count = area.width * area.height;
  if (width > area.width || width > area.height)
    return cudaMemsetAsync(output, 0, count, stream);
  const int grid = linear_blocks_for(count, threads);
  for (const auto pass : {OpeningPass::Starts, OpeningPass::Columns, OpeningPass::Restore}) {
    if (pass == OpeningPass::Restore) {
      if (const auto status = cudaMemsetAsync(output, 0, count, stream); status != cudaSuccess)
        return status;
    }
    const bool vertical = pass == OpeningPass::Columns;
    segment_open_kernel<<<grid, threads, 0, stream>>>(area, vertical ? output : mask,
                                                      vertical ? mask : output, width, pass);
    if (const auto status = cudaGetLastError(); status != cudaSuccess)
      return status;
  }
  return cudaSuccess;
}

cudaError_t segment_band(Layer layer, Rect area, const std::uint8_t* mask, unsigned* labels,
                         unsigned* interiors, std::uint8_t* band, unsigned width, bool from_inside,
                         cudaStream_t stream) {
  const auto count = area.width * area.height;
  const int grid = linear_blocks_for(count, threads);
  if (!from_inside)
    interiors = nullptr;
  else if (const auto status =
               cudaMemsetAsync(interiors, 0, (std::size_t(count) + 1) * sizeof(unsigned), stream);
           status != cudaSuccess)
    return status;
  for (const bool vertical : {false, true}) {
    segment_gaps_kernel<<<grid, threads, 0, stream>>>(layer, area, mask, labels, interiors,
                                                      vertical);
    if (const auto status = cudaGetLastError(); status != cudaSuccess)
      return status;
  }
  segment_edges_kernel<<<grid, threads, 0, stream>>>(area, mask, labels, interiors, band);
  if (const auto status = cudaGetLastError(); status != cudaSuccess || width == 1)
    return status;
  auto* horizontal = reinterpret_cast<std::uint8_t*>(labels);
  segment_extend_kernel<<<grid, threads, 0, stream>>>(area, mask, band, horizontal, width, false);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  segment_extend_kernel<<<grid, threads, 0, stream>>>(area, mask, horizontal, band, width, true);
  return cudaGetLastError();
}

cudaError_t cleanup_apply(Layer layer, Rect area, const std::uint8_t* input, std::uint8_t* mask,
                          float* field, const std::uint8_t* limit, cudaStream_t stream) {
  cleanup_apply_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0,
                         stream>>>(layer, area, input, mask, field, limit);
  return cudaGetLastError();
}

cudaError_t hint_color(Layer layer, Rect area, const std::uint8_t* hint, unsigned* histogram,
                       HintColor* color, cudaStream_t stream) {
  if (const auto status =
          cudaMemsetAsync(histogram, 0, hint_histogram_size * sizeof(unsigned), stream);
      status != cudaSuccess)
    return status;
  hint_histogram_kernel<<<std::min(linear_blocks_for(area.width * area.height, threads),
                                   max_partials),
                          threads, 0, stream>>>(layer, area, hint, histogram);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  hint_color_kernel<<<1, 32, 0, stream>>>(histogram, color);
  return cudaGetLastError();
}

cudaError_t hint_eligibility(Layer layer, Rect area, const std::uint8_t* envelope,
                             const HintColor* color, float tolerance, std::uint8_t* eligible,
                             cudaStream_t stream) {
  hint_eligibility_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0,
                            stream>>>(layer, area, envelope, color, tolerance * 255.F, eligible);
  return cudaGetLastError();
}

cudaError_t hint_components(Layer layer, Rect area, const std::uint8_t* hint,
                            const std::uint8_t* eligible, const unsigned* labels, unsigned* counts,
                            unsigned long long* largest, bool closed, unsigned* open,
                            cudaStream_t stream) {
  const unsigned count = area.width * area.height;
  const auto bytes = (std::size_t(count) + 1) * sizeof(unsigned);
  if (const auto status = cudaMemsetAsync(counts, 0, bytes, stream); status != cudaSuccess)
    return status;
  if (const auto status = cudaMemsetAsync(largest, 0, sizeof(*largest), stream);
      status != cudaSuccess)
    return status;
  if (closed)
    if (const auto status = cudaMemsetAsync(open, 0, bytes, stream); status != cudaSuccess)
      return status;
  hint_overlap_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(
      layer, area, hint, eligible, labels, counts, closed ? open : nullptr);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  if (closed) {
    hint_close_kernel<<<linear_blocks_for(count + 1, threads), threads, 0, stream>>>(count, open,
                                                                                     counts);
    if (const auto status = cudaGetLastError(); status != cudaSuccess)
      return status;
  }
  largest_component_kernel<<<linear_blocks_for(count + 1, threads), threads, 0, stream>>>(
      count, counts, largest);
  return cudaGetLastError();
}

cudaError_t hint_apply(Layer layer, Rect area, const std::uint8_t* eligible, const unsigned* labels,
                       const unsigned* counts, const unsigned long long* largest, bool dominant,
                       bool include_edges, const std::uint8_t* envelope, const HintColor* color,
                       float tolerance, std::uint8_t* output, std::uint8_t* support,
                       cudaStream_t stream) {
  hint_apply_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0, stream>>>(
      layer, area, eligible, labels, counts, largest, dominant, include_edges, envelope, color,
      tolerance * 255.F, output, support);
  return cudaGetLastError();
}

cudaError_t mask_preview(Layer layer, Rect area, const std::uint8_t* mask, float weight,
                         float* field, std::uint8_t* selection, cudaStream_t stream) {
  mask_preview_kernel<<<linear_blocks_for(area.width * area.height, threads), threads, 0, stream>>>(
      layer, area, mask, weight, field, selection);
  return cudaGetLastError();
}

cudaError_t touching_components(Layer layer, const unsigned* labels, const std::uint8_t* anchor,
                                const float* suppression, bool eight, unsigned* touched,
                                float* selected, cudaStream_t stream) {
  const int count = layer.image.width * layer.image.height;
  if (const auto status =
          cudaMemsetAsync(touched, 0, (std::size_t(count) + 1) * sizeof(unsigned), stream);
      status != cudaSuccess)
    return status;
  touching_labels_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(
      layer, labels, anchor, suppression, eight, touched, selected);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  touching_apply_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(
      unsigned(count), labels, touched, selected);
  return cudaGetLastError();
}

cudaError_t black_white(int count, const std::uint8_t* selection, std::uint8_t* rgba,
                        cudaStream_t stream) {
  black_white_kernel<<<linear_blocks_for(count, threads), threads, 0, stream>>>(
      count, selection, reinterpret_cast<uchar4*>(rgba));
  return cudaGetLastError();
}

cudaError_t fold(Layer layer, const std::uint8_t* eligible, const unsigned* labels, Seeds seeds,
                 float* out, cudaStream_t stream) {
  const int n = layer.image.width * layer.image.height;
  for (unsigned start = 0; start < seeds.count; start += seed_packet_capacity) {
    SeedPacket packet{};
    const unsigned count = std::min(seed_packet_capacity, seeds.count - start);
    std::copy_n(seeds.values + start, count, packet.values);
    fold_kernel<<<linear_blocks_for(n, threads), threads, 0, stream>>>(
        layer, eligible, labels, packet, static_cast<int>(count), start == 0, seeds.radius,
        seeds.hardness, seeds.spread, seeds.criteria, out);
    if (const auto status = cudaGetLastError(); status != cudaSuccess)
      return status;
  }
  return seeds.count ? cudaSuccess
                     : cudaMemsetAsync(out, 0, std::size_t(n) * sizeof(float), stream);
}

cudaError_t include_edges(Layer layer, const float* input, float* output, cudaStream_t stream) {
  include_edges_kernel<<<linear_blocks_for(layer.image.width * layer.image.height, threads),
                         threads, 0, stream>>>(layer, input, output);
  return cudaGetLastError();
}

cudaError_t accumulate(Layer layer, const float* selected, bool inverted, float weight, float* sum,
                       float* preview, std::uint8_t* selection, cudaStream_t stream, bool neutral) {
  accumulate_kernel<<<linear_blocks_for(layer.image.width * layer.image.height, threads), threads,
                      0, stream>>>(layer, selected, inverted, weight, sum, preview, selection,
                                   neutral);
  return cudaGetLastError();
}

cudaError_t heatmap(int n, const float* field, float opacity, bool monochrome, std::uint8_t* out,
                    cudaStream_t stream) {
  heatmap_kernel<<<linear_blocks_for(n, threads), threads, 0, stream>>>(
      n, field, opacity, monochrome, reinterpret_cast<uchar4*>(out));
  return cudaGetLastError();
}

cudaError_t evidence(Image image, const float* field, const Candidates& candidates, int count,
                     Partial* partials, float* out, cudaStream_t stream) {
  int maximum_support = 0;
  for (int i = 0; i < count; ++i) {
    const auto scan = candidates.items[i].scan;
    maximum_support = std::max(maximum_support, int(scan.width * scan.height));
  }
  if (maximum_support == 0)
    return cudaMemsetAsync(out, 0, std::size_t(count) * sizeof(float), stream);
  const int tiles = evidence_tiles(maximum_support);
  partial_kernel<<<dim3(tiles, count), threads, 0, stream>>>(image, field, candidates, partials);
  if (const auto status = cudaGetLastError(); status != cudaSuccess)
    return status;
  finish_kernel<<<count, threads, 0, stream>>>(partials, tiles, out);
  return cudaGetLastError();
}

cudaError_t occlude_masks(unsigned width, MaskOcclusions masks, int count, unsigned* owners,
                          bool claim, cudaStream_t stream) {
  unsigned largest{};
  for (int i = 0; i < count; ++i)
    if (masks.items[i].pixels)
      largest = std::max(largest, masks.items[i].area.width * masks.items[i].area.height);
  if (!largest)
    return cudaSuccess;
  const dim3 grid(linear_blocks_for(largest, threads), count);
  if (claim)
    occlude_masks_kernel<true><<<grid, threads, 0, stream>>>(width, masks, owners);
  else
    occlude_masks_kernel<false><<<grid, threads, 0, stream>>>(width, masks, owners);
  return cudaGetLastError();
}
}  // namespace mmltk::backend::imaging::raster::detail::assist
