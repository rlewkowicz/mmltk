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
 const auto* pixel = math::pitched_pixel_ptr(image.pixels, image.pitch, static_cast<int>(x), static_cast<int>(y), image.channels);
 return image.channels == 4 ? make_uchar3(pixel[0], pixel[1], pixel[2]) : make_uchar3(pixel[2], pixel[1], pixel[0]);
}
__device__ Hsv hsv(uchar3 pixel) {
 const float r = pixel.x, g = pixel.y, b = pixel.z;
 const float v = fmaxf(r, fmaxf(g, b)), delta = v - fminf(r, fminf(g, b));
 if (delta == 0.F) return {0, 0, v / 255};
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
__device__ float criteria(const Layer& layer, unsigned i, unsigned x, unsigned y) {
 const float color = layer.use_color ? color_membership(layer.color, hsv(rgb(layer.image, x, y))) : 1;
 if (!layer.edges) return color;
 const float edge = static_cast<float>(layer.edges[i]) / 255.F;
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
__device__ float gradient_squared(const short* h, const short* v, unsigned i) {
 const float x = v[i], y = h[i];
 return x * x + y * y;
}
__global__ void canny_maxima_kernel(int width, int height, const short* h, const short* v, float threshold, std::uint8_t* out) {
 const unsigned i = pixel_index();
 if (i >= width * height) return;
 const int x = static_cast<int>(i % width), y = static_cast<int>(i / width);
 const float dx = v[i], dy = h[i], ax = fabsf(dx), ay = fabsf(dy);
 const int sx = ay > 2.41421356F * ax ? 0 : 1;
 const int sy = ay < .41421356F * ax ? 0 : (dx * dy < 0 ? -1 : 1);
 const auto before = static_cast<unsigned>(max(0, min(height - 1, y - sy)) * width + max(0, x - sx));
 const auto after = static_cast<unsigned>(max(0, min(height - 1, y + sy)) * width + min(width - 1, x + sx));
 const float m = gradient_squared(h, v, i);
 // An asymmetric tie retains one pixel of a flat gradient ridge.
 out[i] = m > 0 && m >= threshold * threshold && m >= gradient_squared(h, v, before) && m > gradient_squared(h, v, after) ? 255 : 0;
}
__global__ void canny_strong_kernel(int pixels, const short* h, const short* v, float threshold, const unsigned* labels, unsigned* strong, const std::uint8_t* out) {
 const unsigned i = pixel_index();
 if (i < pixels && out[i] && gradient_squared(h, v, i) >= threshold * threshold) atomicOr(strong + labels[i], 1U);
}
__global__ void canny_connected_kernel(int pixels, const unsigned* labels, const unsigned* strong, std::uint8_t* out) {
 const unsigned i = pixel_index();
 if (i < pixels) out[i] = out[i] && strong[labels[i]] ? 255 : 0;
}
// CLEANUP-IGNORE: Independent kernels share only launch-index bounds and coordinates; eligibility and accumulation have different outputs and membership semantics.
__global__ void eligibility_kernel(Layer layer, std::uint8_t* out) {
 const unsigned i = pixel_index();
 if (i >= layer.image.width * layer.image.height) return;
 const unsigned x = i % layer.image.width, y = i / layer.image.width;
 out[i] = layer.contains(x, y) && criteria(layer, i, x, y) > 0 ? 255 : 0;
}
struct SeedPacket {
 Seed values[seed_packet_capacity];
};
__global__ void fold_kernel(
 Layer layer, const std::uint8_t* eligible, const unsigned* labels, SeedPacket packet, int count, bool first, float radius, float hardness, float spread, bool criteria_enabled, float* selected) {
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
 if (i >= layer.image.width * layer.image.height) return;
 const unsigned x = i % layer.image.width, y = i / layer.image.width;
 float member = first ? 0 : selected[i];
 if (eligible[i]) {
  const float match = criteria(layer, i, x, y);
  const float fuzzy = spread >= 1 ? 1 : fminf(1.F, match / fmaxf(1e-6F, 1 - spread));
  for (int n = 0; n < count; ++n) {
   const auto seed = packet.values[n];
   if (!actions[n] || clicked[n] != labels[i]) continue;
   float coverage = 0;
   if (seed.brush) {
    const unsigned origin = abs(seed.position) - 1;
    const unsigned sx = origin % layer.image.width, sy = origin / layer.image.width;
    const float dx = float(x) - float(sx), dy = float(y) - float(sy);
    const float distance = sqrtf(dx * dx + dy * dy);
    coverage = distance <= radius * hardness ? 1 : fmaxf(0.F, (radius - distance) / fmaxf(1e-6F, radius * (1 - hardness)));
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
__global__ void include_edges_kernel(Layer layer, const float* input, float* output) {
 // CLEANUP-IGNORE: Only pixel-index bounds/coordinates match the independent membership kernels.
 const unsigned i = pixel_index();
 if (i >= layer.image.width * layer.image.height) return;
 const unsigned x = i % layer.image.width, y = i / layer.image.width;
 float value = input[i];
 if (layer.edges && layer.edges[i] && layer.contains(x, y)) {
  for (int dy = -1; dy <= 1; ++dy)
   for (int dx = -1; dx <= 1; ++dx) {
    const int nx = int(x) + dx, ny = int(y) + dy;
    if (nx >= 0 && ny >= 0 && nx < layer.image.width && ny < layer.image.height && layer.contains(nx, ny)) value = fmaxf(value, input[ny * layer.image.width + nx]);
   }
 }
 output[i] = value;
}
__global__ void accumulate_kernel(Layer layer, const float* selected, bool inverted, float weight, float* sum, float* preview, std::uint8_t* selection, bool neutral) {
 const unsigned i = pixel_index();
 if (i >= layer.image.width * layer.image.height) return;
 const unsigned x = i % layer.image.width, y = i / layer.image.width;
 float membership = 0;
 if (layer.contains(x, y)) {
  membership = selected ? selected[i] : criteria(layer, i, x, y);
  if (inverted) membership = 1 - membership;
 }
 const float signed_value = membership * weight;
 if (sum) sum[i] += signed_value;
 if (preview) preview[i] = neutral ? membership : signed_value;
 if (selection) selection[i] = membership > 0 ? 255 : 0;
}
__global__ void heatmap_kernel(int pixels, const float* field, float opacity, bool monochrome, uchar4* out) {
 const unsigned i = pixel_index();
 if (i >= pixels) return;
 const float e = field ? field[i] : 0;
 const unsigned char a = __float2uint_rn(255 * opacity * fminf(1.F, fabsf(e)));
 out[i] = monochrome ? make_uchar4(255, 255, 255, a) : e < 0 ? make_uchar4(0, 100, 255, a) : make_uchar4(255, 80, 0, a);
}
struct AddPartial {
 __device__ Partial operator()(Partial a, Partial b) const { return {a.mask_sum + b.mask_sum, a.box_sum + b.box_sum, a.mask_count + b.mask_count, a.box_count + b.box_count}; }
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
 if (threadIdx.x == 0) partials[blockIdx.y * gridDim.x + blockIdx.x] = result;
}
__global__ void finish_kernel(const Partial* partials, unsigned stride, float* out) {
 const auto total = reduce(threadIdx.x < stride ? partials[blockIdx.x * stride + threadIdx.x] : Partial{});
 if (threadIdx.x == 0) out[blockIdx.x] = static_cast<float>(total.mask_count ? total.mask_sum / total.mask_count : total.box_count ? total.box_sum / total.box_count : 0);
}
}  // namespace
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
cudaError_t canny_maxima(int width, int height, const short* h, const short* v, float threshold, std::uint8_t* out, cudaStream_t stream) {
 canny_maxima_kernel<<<blocks(width * height), threads, 0, stream>>>(width, height, h, v, threshold, out);
 return cudaGetLastError();
}
cudaError_t canny_hysteresis(int n, const short* h, const short* v, float threshold, const unsigned* labels, unsigned* strong, std::uint8_t* out, cudaStream_t stream) {
 if (const auto status = cudaMemsetAsync(strong, 0, (std::size_t(n) + 1) * sizeof(unsigned), stream); status != cudaSuccess) return status;
 canny_strong_kernel<<<blocks(n), threads, 0, stream>>>(n, h, v, threshold, labels, strong, out);
 if (const auto status = cudaGetLastError(); status != cudaSuccess) return status;
 canny_connected_kernel<<<blocks(n), threads, 0, stream>>>(n, labels, strong, out);
 return cudaGetLastError();
}
cudaError_t eligibility(Layer layer, std::uint8_t* out, cudaStream_t stream) {
 eligibility_kernel<<<blocks(layer.image.width * layer.image.height), threads, 0, stream>>>(layer, out);
 return cudaGetLastError();
}
cudaError_t fold(Layer layer, const std::uint8_t* eligible, const unsigned* labels, Seeds seeds, float* out, cudaStream_t stream) {
 const int n = layer.image.width * layer.image.height;
 for (unsigned start = 0; start < seeds.count; start += seed_packet_capacity) {
  SeedPacket packet{};
  const unsigned count = std::min(seed_packet_capacity, seeds.count - start);
  std::copy_n(seeds.values + start, count, packet.values);
  fold_kernel<<<blocks(n), threads, 0, stream>>>(layer, eligible, labels, packet, static_cast<int>(count), start == 0, seeds.radius, seeds.hardness, seeds.spread, seeds.criteria, out);
  if (const auto status = cudaGetLastError(); status != cudaSuccess) return status;
 }
 return seeds.count ? cudaSuccess : cudaMemsetAsync(out, 0, std::size_t(n) * sizeof(float), stream);
}
cudaError_t include_edges(Layer layer, const float* input, float* output, cudaStream_t stream) {
 include_edges_kernel<<<blocks(layer.image.width * layer.image.height), threads, 0, stream>>>(layer, input, output);
 return cudaGetLastError();
}
cudaError_t accumulate(Layer layer, const float* selected, bool inverted, float weight, float* sum, float* preview, std::uint8_t* selection, cudaStream_t stream, bool neutral) {
 accumulate_kernel<<<blocks(layer.image.width * layer.image.height), threads, 0, stream>>>(layer, selected, inverted, weight, sum, preview, selection, neutral);
 return cudaGetLastError();
}
cudaError_t heatmap(int n, const float* field, float opacity, bool monochrome, std::uint8_t* out, cudaStream_t stream) {
 heatmap_kernel<<<blocks(n), threads, 0, stream>>>(n, field, opacity, monochrome, reinterpret_cast<uchar4*>(out));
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
}  // namespace mmltk::backend::imaging::raster::detail::assist
