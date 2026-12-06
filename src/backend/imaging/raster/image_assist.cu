#include "detail/image_assist_cuda.h"
#include "detail/raster_math.cuh"
#include "src/frameworks/gpu/cuda/cuda_launch.cuh"
#include <cub/block/block_reduce.cuh>
#include <algorithm>
#include <cmath>

namespace mmltk::backend::imaging::raster::detail::assist {
namespace {
constexpr int threads = frameworks::gpu::launch::kDefaultLinearThreads;
constexpr int max_partials = 128;
static_assert(max_partials <= threads, "one final block must reduce every partial");
constexpr unsigned seed_packet_capacity = 32;
static_assert(seed_packet_capacity <= threads, "one thread must load each seed in a packet");
int blocks(int n) { return frameworks::gpu::launch::linear_blocks_for(n, threads); }
__device__ unsigned pixel_index() { return blockIdx.x * blockDim.x + threadIdx.x; }
__device__ uchar3 rgb(Image image, unsigned x, unsigned y) {
 if (image.channels == 4) {
  const auto p = math::load_rgba_pixel(image.pixels, image.pitch, x, y);
  return make_uchar3(p.r, p.g, p.b);
 }
 const auto p = math::load_rgb_pixel<math::RgbByteOrder::Bgr>(image.pixels, image.pitch, x, y);
 return make_uchar3(p.r, p.g, p.b);
}
__device__ Hsv hsv(uchar3 pixel) {
 const float r = pixel.x, g = pixel.y, b = pixel.z;
 const float v = fmaxf(r, fmaxf(g, b)), delta = v - fminf(r, fminf(g, b));
 if (!delta) return {0, 0, v / 255};
 float h = v == r ? (g - b) / delta : v == g ? 2 + (b - r) / delta : 4 + (r - g) / delta;
 return {(h < 0 ? h + 6 : h) * 60, delta / v, v / 255};
}
__device__ float ramp(float distance, float core, float outer) {
 if (distance <= core) return 1;
 return distance < outer ? (outer - distance) / (outer - core) : 0;
}
__device__ float axis(float delta, float inner_minus, float inner_plus, float outer_minus, float outer_plus) {
 return delta < 0 ? ramp(-delta, inner_minus, outer_minus) : ramp(delta, inner_plus, outer_plus);
}
__device__ float color_membership(const Color& c, Hsv sample) {
 // Neutral samples have no hue. The S/V intervals still apply in full.
 float hue = 1;
 if (sample.saturation > 0 && c.swatch.saturation > 0) {
  const float distance = remainderf(sample.hue - c.swatch.hue, 360.F);
  // Both representations of the antipode use the positive-side tolerance.
  hue = axis(distance == -180.F ? 180.F : distance, c.core_minus.hue, c.core_plus.hue, c.outer_minus.hue, c.outer_plus.hue);
 }
 return fminf(hue, fminf(axis(sample.saturation - c.swatch.saturation, c.core_minus.saturation, c.core_plus.saturation, c.outer_minus.saturation, c.outer_plus.saturation),
                         axis(sample.value - c.swatch.value, c.core_minus.value, c.core_plus.value, c.outer_minus.value, c.outer_plus.value)));
}
__device__ bool inside(Rect r, unsigned x, unsigned y) { return x >= r.x && y >= r.y && x - r.x < r.width && y - r.y < r.height; }
__device__ float criteria(const Layer& layer, unsigned i, unsigned x, unsigned y) {
 const float color = layer.use_color ? color_membership(layer.color, hsv(rgb(layer.image, x, y))) : 1;
 if (!layer.edges) return color;
 const float edge = layer.edges[i] / 255.F;
 return layer.connected ? (edge > 0 ? 0 : color) : fminf(color, edge);
}
__global__ void pick_kernel(Image image, int x, int y, Hsv* out) { *out = hsv(rgb(image, x, y)); }
__global__ void luma_kernel(Image image, std::uint8_t* out) {
 const unsigned i = pixel_index();
 if (i >= image.width * image.height) return;
 const auto p = rgb(image, i % image.width, i / image.width);
 out[i] = static_cast<std::uint8_t>((77U * p.x + 150U * p.y + 29U * p.z + 128U) >> 8);
}
__global__ void magnitude_kernel(int pixels, const short* h, const short* v, float scale, float threshold, std::uint8_t* out) {
 const unsigned i = pixel_index();
 if (i >= pixels) return;
 const float m = fminf(1.F, hypotf(h[i], v[i]) / scale);
 out[i] = m > 0 && m >= threshold ? max(1U, __float2uint_rn(255 * m)) : 0;
}
__global__ void eligibility_kernel(Layer layer, std::uint8_t* out) {
 const unsigned i = pixel_index();
 if (i >= layer.image.width * layer.image.height) return;
 const unsigned x = i % layer.image.width, y = i / layer.image.width;
 out[i] = inside(layer.domain, x, y) && criteria(layer, i, x, y) > 0 ? 255 : 0;
}
struct SeedPacket { int positions[seed_packet_capacity]; };
__global__ void fold_kernel(int pixels, const std::uint8_t* eligible, const unsigned* labels, SeedPacket packet, int count, bool first, float* selected) {
 __shared__ unsigned clicked[seed_packet_capacity];
 __shared__ int actions[seed_packet_capacity];
 if (threadIdx.x < count) {
  const int position = packet.positions[threadIdx.x], i = abs(position) - 1;
  actions[threadIdx.x] = eligible[i] ? position : 0;
  clicked[threadIdx.x] = labels[i];
 }
 __syncthreads();
 const unsigned i = pixel_index();
 if (i >= pixels) return;
 bool member = !first && selected[i] != 0;
 if (eligible[i]) {
  for (int seed = count - 1; seed >= 0; --seed) {
   if (actions[seed] && clicked[seed] == labels[i]) {
    member = actions[seed] > 0;
    break;
   }
  }
 } else member = false;
 selected[i] = member ? 1 : 0;
}
__global__ void accumulate_kernel(Layer layer, const float* selected, bool inverted, float weight, float* sum, float* preview, std::uint8_t* selection) {
 const unsigned i = pixel_index();
 if (i >= layer.image.width * layer.image.height) return;
 const unsigned x = i % layer.image.width, y = i / layer.image.width;
 float membership = 0;
 if (inside(layer.domain, x, y)) {
  membership = selected ? selected[i] : criteria(layer, i, x, y);
  if (inverted) membership = 1 - membership;
 }
 const float signed_value = membership * weight;
 if (sum) sum[i] += signed_value;
 if (preview) preview[i] = signed_value;
 if (selection) selection[i] = membership > 0 ? 255 : 0;
}
__global__ void heatmap_kernel(int pixels, const float* field, float opacity, uchar4* out) {
 const unsigned i = pixel_index();
 if (i >= pixels) return;
 const float e = field ? field[i] : 0;
 const unsigned char a = __float2uint_rn(255 * opacity * fminf(1.F, fabsf(e)));
 out[i] = e < 0 ? make_uchar4(0, 100, 255, a) : make_uchar4(255, 80, 0, a);
}
struct AddPartial {
 __device__ Partial operator()(Partial a, Partial b) const {
  return {a.mask_sum + b.mask_sum, a.box_sum + b.box_sum, a.mask_count + b.mask_count, a.box_count + b.box_count};
 }
};
__device__ Partial reduce(Partial value) {
 using Reduce = cub::BlockReduce<Partial, threads>;
 __shared__ typename Reduce::TempStorage scratch;
 return Reduce(scratch).Reduce(value, AddPartial{});
}
__global__ void partial_kernel(Image image, const float* field, const __grid_constant__ Candidates candidates, Partial* partials) {
 const auto& candidate = candidates.items[blockIdx.y];
 Partial p{};
 const auto scan = candidate.scan;
 const unsigned size = scan.width * scan.height;
 for (unsigned pidx = pixel_index(); pidx < size; pidx += gridDim.x * threads) {
  const unsigned x = scan.x + pidx % scan.width, y = scan.y + pidx / scan.width, i = y * image.width + x;
  const float e = fminf(1.F, fmaxf(-1.F, field[i]));
  if (inside(candidate.box, x, y)) {
   p.box_sum += e;
   ++p.box_count;
  }
  const auto r = candidate.placement;
  if (inside(r, x, y)) {
   const unsigned px = x - r.x, py = y - r.y;
   const bool member = candidate.binary ? candidate.binary[std::size_t(py) * r.width + px] != 0 : candidate.logits.contains(0, px, py, r.width, r.height);
   if (member) { p.mask_sum += e; ++p.mask_count; }
  }
 }
 const auto result = reduce(p);
 if (threadIdx.x == 0) partials[blockIdx.y * gridDim.x + blockIdx.x] = result;
}
__global__ void finish_kernel(const Partial* partials, unsigned stride, float* out) {
 const auto total = reduce(threadIdx.x < stride ? partials[blockIdx.x * stride + threadIdx.x] : Partial{});
 if (threadIdx.x == 0) out[blockIdx.x] = total.mask_count ? total.mask_sum / total.mask_count : total.box_count ? total.box_sum / total.box_count : 0;
}
} // namespace
int evidence_tiles(int support) { return std::min(max_partials, blocks(support)); }
cudaError_t pick(Image image, int x, int y, Hsv* out, cudaStream_t stream) {
 pick_kernel<<<1, 1, 0, stream>>>(image, x, y, out);
 return cudaGetLastError();
}
cudaError_t luminance(Image image, std::uint8_t* out, cudaStream_t stream) {
 luma_kernel<<<blocks(image.width * image.height), threads, 0, stream>>>(image, out);
 return cudaGetLastError();
}
cudaError_t magnitude(int n, const short* h, const short* v, float scale, float threshold, std::uint8_t* out, cudaStream_t stream) {
 magnitude_kernel<<<blocks(n), threads, 0, stream>>>(n, h, v, scale, threshold, out);
 return cudaGetLastError();
}
cudaError_t eligibility(Layer layer, std::uint8_t* out, cudaStream_t stream) {
 eligibility_kernel<<<blocks(layer.image.width * layer.image.height), threads, 0, stream>>>(layer, out);
 return cudaGetLastError();
}
cudaError_t fold(int n, const std::uint8_t* eligible, const unsigned* labels, Seeds seeds, float* out, cudaStream_t stream) {
 for (unsigned start = 0; start < seeds.count; start += seed_packet_capacity) {
  SeedPacket packet{};
  const unsigned count = std::min(seed_packet_capacity, seeds.count - start);
  std::copy_n(seeds.positions + start, count, packet.positions);
  fold_kernel<<<blocks(n), threads, 0, stream>>>(n, eligible, labels, packet, count, start == 0, out);
  if (const auto status = cudaGetLastError(); status != cudaSuccess) return status;
 }
 return seeds.count ? cudaSuccess : cudaMemsetAsync(out, 0, std::size_t(n) * sizeof(float), stream);
}
cudaError_t accumulate(Layer layer, const float* selected, bool inverted, float weight, float* sum, float* preview, std::uint8_t* selection, cudaStream_t stream) {
 accumulate_kernel<<<blocks(layer.image.width * layer.image.height), threads, 0, stream>>>(layer, selected, inverted, weight, sum, preview, selection);
 return cudaGetLastError();
}
cudaError_t heatmap(int n, const float* field, float opacity, std::uint8_t* out, cudaStream_t stream) {
 heatmap_kernel<<<blocks(n), threads, 0, stream>>>(n, field, opacity, reinterpret_cast<uchar4*>(out));
 return cudaGetLastError();
}
cudaError_t evidence(Image image, const float* field, const Candidates& candidates, int count, Partial* partials, float* out, cudaStream_t stream) {
 int maximum_support = 0;
 for (int i = 0; i < count; ++i) {
  const auto scan = candidates.items[i].scan;
  maximum_support = std::max(maximum_support, int(scan.width * scan.height));
 }
 if (maximum_support == 0) return cudaMemsetAsync(out, 0, std::size_t(count) * sizeof(float), stream);
 const int tiles = evidence_tiles(maximum_support);
 partial_kernel<<<dim3(tiles, count), threads, 0, stream>>>(image, field, candidates, partials);
 if (const auto status = cudaGetLastError(); status != cudaSuccess) return status;
 finish_kernel<<<count, threads, 0, stream>>>(partials, tiles, out);
 return cudaGetLastError();
}
} // namespace mmltk::backend::imaging::raster::detail::assist
