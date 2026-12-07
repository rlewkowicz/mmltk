#include "image_assist.h"
#include "detail/assist_image_views.h"
#include "detail/compact_mask_read.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/common/types/exception_message.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include <cuda.h>
#include <nppi_filtering_functions.h>
#include <nppi_morphological_operations.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
namespace mmltk::backend::imaging::raster {
namespace gpu = frameworks::gpu;
namespace device = detail::assist;
namespace {
using common::math::checked_add;
using common::math::checked_multiply;
using gpu::ensure_cuda_ok;
constexpr char overflow[] = "image assist extent exceeds addressable storage";
void require(bool condition, const char* reason) {
 if (!condition) throw std::invalid_argument(reason);
}
void npp(NppStatus status, const char* operation) {
 if (status != NPP_SUCCESS) throw std::runtime_error(std::string("image assist ") + operation + " NPP status " + std::to_string(static_cast<int>(status)));
}
device::Hsv hsv(AnnotationColor v) { return {v.hue, v.saturation, v.value}; }
device::Rect rect(VisualRegion r) { return {r.x, r.y, r.width, r.height}; }
}  // namespace
AssistImage AssistImage::FromCompletedRgba(gpu::BorrowedImageProductReadView read) {
 require(read.valid(), "Completed assist image is unavailable");
 const auto& clean = read.plane(0);
 const auto view = clean.plane();
 require(view.valid() && view.descriptor.kind == gpu::ImagePlaneKind::Clean, "Completed assist image requires a clean RGBA plane");
 const VisualExtent extent{view.descriptor.width, view.descriptor.height};
 const auto pitch = view.descriptor.pitch_bytes;
 const auto bytes = checked_multiply(pitch, std::size_t(extent.height), overflow);
 return {
  reinterpret_cast<const std::uint8_t*>(view.data), pitch, bytes, extent, {0, 0, extent.width, extent.height}, AssistPixelFormat::Rgba8, clean.device(), 0,
  AssistLease::Read<gpu::ImageProductReadCompletion>(std::move(read))
 };
}
namespace detail {
device::Image plane(const AssistImage& source, int device_id) {
 require(source.device == device_id && source.custody && source.pixels && source.crop.fits_within(source.extent), "image assist source custody, device or crop is invalid");
 require(source.format == AssistPixelFormat::Bgr8 || source.format == AssistPixelFormat::Rgba8, "unsupported image assist pixel format");
 const int channels = source.format == AssistPixelFormat::Bgr8 ? 3 : 4;
 const auto row = checked_multiply<std::size_t>(source.extent.width, channels, overflow);
 const auto before_last = checked_multiply<std::size_t>(source.extent.height - 1U, source.pitch_bytes, overflow);
 require(source.pitch_bytes >= row && checked_add(before_last, row, overflow) <= source.allocation_bytes, "image assist source exceeds its allocation");
 const auto crop = source.crop;
 // NPP takes signed byte strides. CUDA linear indices and signed seed addresses fit in int.
 require(crop.width <= std::numeric_limits<int>::max() / sizeof(unsigned) && std::uint64_t(crop.width) * crop.height <= std::numeric_limits<int>::max(), overflow);
 return {source.pixels + crop.y * source.pitch_bytes + std::size_t(crop.x) * channels, source.pitch_bytes, int(crop.width), int(crop.height), channels};
}
device::Candidate candidate(const AssistInstance& instance, VisualExtent extent) {
 device::Candidate c{};
 if (std::ranges::all_of(instance.box, [](float v) { return std::isfinite(v); })) {
  const auto& box = instance.box;
  const auto boundary = [](float v, unsigned limit) { return static_cast<unsigned>(std::clamp(std::ceil(double(v) - .5), 0., double(limit))); };
  const unsigned x = boundary(box[0], extent.width), y = boundary(box[1], extent.height);
  c.box = {x, y, std::max(x, boundary(box[2], extent.width)) - x, std::max(y, boundary(box[3], extent.height)) - y};
  c.scan = c.box;
 }
 if (!instance.mask) {
  require(instance.mask_bytes == 0, "image assist missing candidate mask address");
  return c;
 }
 require(instance.placement.fits_within(extent) && instance.mask_extent.valid(), "image assist mask placement is invalid");
 std::size_t element_bytes{};
 switch (instance.format) {
  case AssistMaskFormat::Binary8:
   require(instance.mask_extent == VisualExtent{instance.placement.width, instance.placement.height}, "image assist binary mask differs from source resolution");
   element_bytes = 1;
   c.binary = static_cast<const std::uint8_t*>(instance.mask);
   break;
  case AssistMaskFormat::Logits16:
  case AssistMaskFormat::Logits32:
   element_bytes = instance.format == AssistMaskFormat::Logits16 ? 2 : 4;
   c.logits = {instance.mask, instance.mask_extent.width, instance.mask_extent.height, element_bytes == 2};
   break;
  default: throw std::invalid_argument("unsupported image assist mask format");
 }
 const auto samples = checked_multiply<std::size_t>(instance.mask_extent.width, instance.mask_extent.height, overflow);
 require(reinterpret_cast<std::uintptr_t>(instance.mask) % element_bytes == 0 && checked_multiply(samples, element_bytes, overflow) <= instance.mask_bytes, "image assist mask exceeds its storage");
 c.placement = rect(instance.placement);
 const auto r = c.placement;
 if (c.scan.width && c.scan.height) {
  const auto x = std::min(r.x, c.scan.x), y = std::min(r.y, c.scan.y);
  c.scan = {x, y, std::max(c.scan.x + c.scan.width, r.x + r.width) - x, std::max(c.scan.y + c.scan.height, r.y + r.height) - y};
 } else
  c.scan = r;
 return c;
}
}  // namespace detail
namespace {
using detail::candidate;
using detail::plane;
struct Criteria {
 AssistColorSelection color;
 AssistEdgeSelection edge;
 AssistConnectivity connectivity;
 VisualRegion domain;
 bool outside_domain;
 bool operator==(const Criteria&) const = default;
};
struct Components {
 std::optional<Criteria> criteria;
 bool labeled{};
};
struct CompactResult {
 std::span<const float> evidence;
 bool seed_eligible{};
 std::vector<data::RLEPair> runs;
};
struct Slot {
 std::size_t offset = 0, bytes = 0;
 template <class T = std::uint8_t>
 T* at(void* base) const {
  return bytes ? reinterpret_cast<T*>(static_cast<std::uint8_t*>(base) + offset) : nullptr;
 }
};
struct Layout {
 std::size_t bytes{};
 template <class T = std::uint8_t>
 Slot take(std::size_t n) {
  if (!n) return {};
  const auto offset = checked_add(bytes, std::size_t(255), overflow) & ~std::size_t(255);
  const auto size = checked_multiply(n, sizeof(T), overflow);
  bytes = checked_add(offset, size, overflow);
  return {offset, size};
 }
};
struct Work : Layout {
 Slot luma, smooth, edge, horiz, vert, npp_scratch, selected, morph, closing, mask, sum, single, selection, rgba, partials, evidence;
 Slot compact, edge_labels, edge_strong, inclusive, feather;
};
struct Buffer {
 void* data{};
 std::size_t capacity{};
 void release() {
  if (data) ensure_cuda_ok(cudaFree(data), "release image assist device storage");
  data = nullptr;
  capacity = 0;
 }
 void allocate(std::size_t bytes) {
  if (!bytes) return;
  ensure_cuda_ok(cudaMalloc(&data, bytes), "allocate image assist device storage");
  capacity = bytes;
 }
};
struct Needs {
 bool combined{}, single{}, canny{}, edges{};
 unsigned smooth{}, radius{};
 bool close{}, query_only{}, inclusive{}, feather{};
 std::size_t folds{};
};
bool uses_membership(const AssistLayer& layer, bool combined, bool preview) { return layer.recipe && layer.recipe->has_criteria() && ((combined && layer.signed_weight != 0) || preview); }
bool wanted(const AssistPreview& preview, std::size_t i) { return preview.layer == i && (preview.heatmap || preview.selection); }
}  // namespace
struct ImageAssistWorkspace::Impl : std::enable_shared_from_this<Impl> {
 Impl(gpu::DeviceContext ctx, std::size_t limit) : context(std::move(ctx)), budget(limit) { require(limit > 0, "image assist device budget must be positive"); }
 gpu::DeviceContext context;
 std::optional<gpu::ImageStream> stream;
 const std::size_t budget;
 gpu::TerminalCudaRetirementOwner terminal{1};
 gpu::TerminalCudaRetirementLease lease = gpu::ReserveTerminalCudaLease(terminal);
 std::uint64_t revision{};
 bool dirty{}, consuming{};
 NppStreamContext npp_context{};
 AssistImage source;
 device::Image image{};
 AssistLease submitted;
 std::exception_ptr terminal_failure;
 Buffer scratch, markers;
 std::unique_ptr<gpu::PinnedHostBuffer> pinned;
 std::vector<Components> components;
 int uf_bytes = -1;
 cudaStream_t native() const { return reinterpret_cast<cudaStream_t>(stream->native_handle()); }
 int pixels() const { return image.width * image.height; }
 VisualExtent extent() const { return {unsigned(image.width), unsigned(image.height)}; }
 void seal(std::exception_ptr failure = {}) noexcept {
  if (!lease) return;
  auto reservation = std::move(lease);
  terminal_failure = failure;
  source.custody.Quarantine();
  submitted.Quarantine();
  const auto reason = common::types::exception_message(failure, "CUDA context or completion unavailable", "unknown failure");
  std::fprintf(stderr, "image assist CUDA retirement failed: %.*s\n", int(std::min<std::size_t>(reason.size(), 512)), reason.data());
  std::move(reservation).Install(gpu::TerminalCudaCustody::Share(shared_from_this()), cudaErrorUnknown);
 }
 template <class F>
 decltype(auto) run(F&& f) {
  if (!lease) {
   if (terminal_failure) std::rethrow_exception(terminal_failure);
   throw std::runtime_error("image assist CUDA custody is sealed");
  }
  if (consuming) throw std::logic_error("image assist consumer reentered its workspace");
  gpu::CudaContextScope scope({this, [](void* owner) noexcept { static_cast<Impl*>(owner)->seal(); }});
  return scope.Run([&]() -> decltype(auto) {
   context.Bind();
   return f();
  });
 }
 void open() {
  if (stream) return;
  stream.emplace(context);
  try {
   cudaDeviceProp prop{};
   ensure_cuda_ok(cudaGetDeviceProperties(&prop, context.device()), "query image assist NPP device");
   npp_context.hStream = native();
   npp_context.nCudaDeviceId = context.device();
   npp_context.nMultiProcessorCount = prop.multiProcessorCount;
   npp_context.nMaxThreadsPerMultiProcessor = prop.maxThreadsPerMultiProcessor;
   npp_context.nMaxThreadsPerBlock = prop.maxThreadsPerBlock;
   npp_context.nSharedMemPerBlock = prop.sharedMemPerBlock;
   npp_context.nCudaDevAttrComputeCapabilityMajor = prop.major;
   npp_context.nCudaDevAttrComputeCapabilityMinor = prop.minor;
   ensure_cuda_ok(cudaStreamGetFlags(native(), &npp_context.nStreamFlags), "query image assist NPP stream");
  } catch (...) {
   stream.reset();
   throw;
  }
 }
 void settle(bool keep_submission = false) {
  if (!dirty) return;
  const auto outcome = stream->Settle();
  if (!outcome.completion_reached) seal(outcome.failure);
  if (outcome.completion_reached && (!keep_submission || outcome.failure)) {
   dirty = false;
   submitted = {};
  }
  if (outcome.failure) std::rethrow_exception(outcome.failure);
  if (!outcome.completion_reached) throw std::runtime_error("image assist CUDA completion unproved");
 }
 void invalidate_labels() { components.clear(); }
 [[noreturn]] void fail(std::exception_ptr cause) {
  invalidate_labels();
  // An inner settlement may already have quarantined the aggregate. A consumer
  // can also report loss of its context after enqueuing work. Another CUDA
  // operation cannot establish safe reuse in either case.
  if (!lease) std::rethrow_exception(cause);
  try {
   std::rethrow_exception(cause);
  } catch (const gpu::CudaContextFailure& error) {
   if (error.terminal()) {
    seal(cause);
    throw;
   }
  } catch (...) {}
  try {
   settle();
  } catch (...) { std::rethrow_exception(gpu::combine_image_failures(cause, std::current_exception())); }
  std::rethrow_exception(cause);
 }
 void reserve(std::size_t work, std::size_t cache) {
  if (checked_add(work, cache, overflow) > budget) throw std::length_error("image assist request exceeds device byte budget");
  if (work <= scratch.capacity && cache <= markers.capacity) return;
  settle();
  // Reclaim an inactive retained high-water buffer if the new admitted pair needs the room.
  const bool tight = checked_add(std::max(work, scratch.capacity), std::max(cache, markers.capacity), overflow) > budget;
  if (work > scratch.capacity || (tight && work < scratch.capacity)) scratch.release();
  if (cache > markers.capacity || (tight && cache < markers.capacity)) {
   invalidate_labels();
   markers.release();
  }
  if (work > scratch.capacity) scratch.allocate(work);
  if (cache > markers.capacity) markers.allocate(cache);
 }
 void host_bytes(std::size_t bytes) {
  if (!pinned) {
   if (const auto* execution = context.execution()) {
    CUcontext current{};
    gpu::ensure_cuda_driver_ok(cuCtxGetCurrent(&current), "locate image assist transfer context");
    pinned = std::make_unique<gpu::PinnedHostBuffer>(current, execution->placement);
   } else
    pinned = gpu::PinnedHostBuffer::ForCurrentDevice();
  }
  if (bytes > pinned->capacity_bytes()) {
   settle();
   if (!pinned->try_ensure_settled_bytes(bytes)) throw std::bad_alloc{};
  }
 }
 void enqueue_read(void* dest, const void* src, std::size_t bytes) { ensure_cuda_ok(cudaMemcpyAsync(dest, src, bytes, cudaMemcpyDeviceToHost, native()), "copy compact image assist result"); }
 int query() {
  auto& bytes = uf_bytes;
  if (bytes < 0) {
   int value = 0;
   const NppiSize size{image.width, image.height};
   npp(nppiLabelMarkersUFGetBufferSize_32u_C1R(size, &value), "scratch size query");
   require(value >= 0, "invalid image assist NPP scratch size");
   bytes = value;
  }
  return bytes;
 }
 Work layout(Needs needs, const AssistPreview& preview, std::size_t count) {
  const auto n = std::size_t(pixels());
  Work w;
  w.sum = w.take<float>(needs.combined ? n : 0);
  w.single = w.take<float>(needs.single ? n : 0);
  w.rgba = w.take<std::uint32_t>(preview.heatmap ? n : 0);
  w.selection = w.take(preview.selection ? n : 0);
  w.luma = w.take(needs.edges ? n : 0);
  w.smooth = w.take(needs.smooth ? n : 0);
  w.edge = w.take(needs.edges ? n : 0);
  w.horiz = w.take<short>(needs.edges ? n : 0);
  w.vert = w.take<short>(needs.edges ? n : 0);
  w.edge_labels = w.take<unsigned>(needs.canny ? n : 0);
  w.edge_strong = w.take<unsigned>(needs.canny ? n + 1 : 0);
  w.selected = w.take<float>((needs.folds || needs.radius || needs.feather) ? n : 0);
  w.inclusive = w.take<float>(needs.inclusive ? n : 0);
  w.feather = w.take<float>(needs.feather ? n : 0);
  w.morph = w.take<float>(needs.radius ? n : 0);
  w.closing = w.take<float>(needs.close ? n : 0);
  const auto side = 2 * needs.radius + 1;
  w.mask = w.take(needs.radius ? side * side : 0);
  w.npp_scratch = w.take(needs.canny || needs.folds ? query() : 0);
  if (count) {
   const auto tiles = device::evidence_tiles(pixels());
   w.partials = w.take<device::Partial>(tiles * std::min<std::size_t>(device::candidate_batch, count));
   w.evidence = w.take<float>(count);
  }
  return w;
 }
 const std::uint8_t* edge_field(const AssistEdgeSelection& edge, Work& w, bool& luma_ready) {
  if (edge.algorithm == AssistEdgeAlgorithm::Bypass) return nullptr;
  const auto size = NppiSize{image.width, image.height};
  auto* luma = w.luma.at(scratch.data);
  auto* out = w.edge.at(scratch.data);
  if (!luma_ready) {
   ensure_cuda_ok(device::luminance(image, luma, native()), "image assist luminance");
   luma_ready = true;
  }
  const Npp8u* input = luma;
  if (edge.smoothing) {
   constexpr std::array masks{NPP_MASK_SIZE_3_X_3, NPP_MASK_SIZE_5_X_5, NPP_MASK_SIZE_7_X_7, NPP_MASK_SIZE_9_X_9, NPP_MASK_SIZE_11_X_11, NPP_MASK_SIZE_13_X_13, NPP_MASK_SIZE_15_X_15};
   auto gauss = [&](Npp8u* dest, std::size_t radius) {
    npp(nppiFilterGaussBorder_8u_C1R_Ctx(input, size.width, size, {}, dest, size.width, size, masks[radius - 1], NPP_BORDER_REPLICATE, npp_context), "Gaussian smoothing");
    input = dest;
   };
   // NPP's fixed Gaussian stops at 15x15. Two passes cover radius eight.
   if (edge.smoothing > masks.size()) gauss(out, edge.smoothing - masks.size());
   gauss(w.smooth.at(scratch.data), std::min<std::size_t>(edge.smoothing, masks.size()));
  }
  const auto kernel = edge.kernel == 3 ? NPP_MASK_SIZE_3_X_3 : NPP_MASK_SIZE_5_X_5;
  // Full contrast axial step responses: Sobel 3x3 = 4*255, Sobel 5x5 = 48*255, Scharr = 16*255.
  const float scale = 255.F * (edge.algorithm == AssistEdgeAlgorithm::Scharr ? 16 : edge.kernel == 5 ? 48 : 4);
  auto* horizontal = w.horiz.at<short>(scratch.data);
  auto* vertical = w.vert.at<short>(scratch.data);
  const int stride = size.width * sizeof(short);
  if (edge.algorithm == AssistEdgeAlgorithm::Scharr) {
   npp(nppiFilterScharrHorizBorder_8u16s_C1R_Ctx(input, size.width, size, {}, horizontal, stride, size, NPP_BORDER_REPLICATE, npp_context), "horizontal Scharr");
   npp(nppiFilterScharrVertBorder_8u16s_C1R_Ctx(input, size.width, size, {}, vertical, stride, size, NPP_BORDER_REPLICATE, npp_context), "vertical Scharr");
  } else {
   npp(nppiFilterSobelHorizBorder_8u16s_C1R_Ctx(input, size.width, size, {}, horizontal, stride, size, kernel, NPP_BORDER_REPLICATE, npp_context), "horizontal Sobel");
   npp(nppiFilterSobelVertBorder_8u16s_C1R_Ctx(input, size.width, size, {}, vertical, stride, size, kernel, NPP_BORDER_REPLICATE, npp_context), "vertical Sobel");
  }
  if (edge.algorithm == AssistEdgeAlgorithm::Canny) {
   // NPP Canny accepts adjacent weak pixels without a strong component and
   // retains tied ridges. Share its Sobel derivatives and union-find instead:
   // nonmaximum suppression, then eight-connected components with a strong seed.
   auto* labels = w.edge_labels.at<unsigned>(scratch.data);
   ensure_cuda_ok(device::canny_maxima(size.width, size.height, horizontal, vertical, edge.low * scale, out, native()), "Canny nonmaximum suppression");
   npp(nppiLabelMarkersUF_8u32u_C1R_Ctx(out, size.width, labels, size.width * sizeof(unsigned), size, nppiNormInf, w.npp_scratch.at(scratch.data), npp_context), "Canny edge components");
   ensure_cuda_ok(device::canny_hysteresis(pixels(), horizontal, vertical, edge.high * scale, labels, w.edge_strong.at<unsigned>(scratch.data), out, native()), "Canny hysteresis");
  } else {
   ensure_cuda_ok(device::magnitude(pixels(), horizontal, vertical, scale, edge.high, out, native()), "image assist gradient magnitude");
  }
  return out;
 }
 const std::uint8_t* connected_selection(
  const ImageAssistRecipe& recipe, VisualRegion domain, device::Layer& layer, std::size_t index, std::size_t marker_stride, Work& w, bool& luma_ready, float* selected) {
  std::array<device::Seed, kAssistSeedCapacity> positions{};
  for (std::size_t i = 0; i < recipe.seeds.size(); ++i) {
   const auto seed = recipe.seeds[i];
   require(seed.x < unsigned(image.width) && seed.y < unsigned(image.height), "image assist seed is outside the bound crop");
   const auto position = int(seed.y * image.width + seed.x + 1);
   positions[i] = {seed.operation == AssistSeedOperation::Add ? position : -position, seed.shape == AssistSeedShape::Brush};
  }
  const auto offset = index * marker_stride;
  auto* base = static_cast<std::uint8_t*>(markers.data) + offset;
  auto* labels = reinterpret_cast<unsigned*>(base);
  // A complete slot keeps labels followed by eligibility. A query can use
  // that same cached plane, or one byte per pixel in the short final slot.
  // Its address depends only on the retained allocation and bound geometry.
  auto* eligible = markers.capacity - offset >= marker_stride ? reinterpret_cast<std::uint8_t*>(labels + pixels()) : base;
  const Criteria key{recipe.color, recipe.edge, recipe.connectivity, domain, layer.outside_domain};
  auto& cached = components[index];
  if (cached.criteria != key || selected) layer.edges = edge_field(recipe.edge, w, luma_ready);
  if (cached.criteria != key) {
   ensure_cuda_ok(device::eligibility(layer, eligible, native()), "image assist connected eligibility");
   cached = {key, false};
  }
  if (selected) {
   if (!cached.labeled) {
    npp(nppiLabelMarkersUF_8u32u_C1R_Ctx(eligible, image.width, labels, image.width * sizeof(unsigned), {image.width, image.height},
         recipe.connectivity == AssistConnectivity::Four ? nppiNormL1 : nppiNormInf, w.npp_scratch.at(scratch.data), npp_context),
     "union-find component labels");
    cached.labeled = true;
   }
   ensure_cuda_ok(
    device::fold(layer, eligible, labels,
     {positions.data(), unsigned(recipe.seeds.size()), float(recipe.brush_radius), recipe.brush_hardness, recipe.spread, recipe.color.enabled || recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass},
     selected, native()),
    "image assist ordered component selection");
  }
  return eligible;
 }
 const float* membership(const ImageAssistRecipe& recipe, VisualRegion domain, device::Layer& layer, Work& w, bool& luma_ready, float* selected) {
  if (!recipe.connected) {
   layer.edges = edge_field(recipe.edge, w, luma_ready);
   if (recipe.morphology == AssistMorphology::None && !recipe.feather) return nullptr;
   ensure_cuda_ok(device::accumulate(layer, nullptr, false, 1, nullptr, selected, nullptr, native()), "image assist morphology input");
  }
  if (recipe.connected && recipe.include_edges && layer.edges) {
   auto* inclusive = w.inclusive.at<float>(scratch.data);
   ensure_cuda_ok(device::include_edges(layer, selected, inclusive, native()), "include connected edge boundary");
   selected = inclusive;
  }
  if (recipe.morphology == AssistMorphology::None) return selected;
  const int radius = recipe.radius, side = 2 * radius + 1;
  auto* mask = w.mask.at(scratch.data);
  ensure_cuda_ok(cudaMemsetAsync(mask, 1, side * side, native()), "initialize square image assist morphology mask");
  // Restrict both passes to the same domain. Replicated domain borders prevent
  // closing from bridging out of and back into a scoped layer.
  if (layer.outside_domain) domain = {0, 0, unsigned(image.width), unsigned(image.height)};
  const auto size = NppiSize{int(domain.width), int(domain.height)};
  const int stride = image.width * sizeof(float);
  const auto offset = std::size_t(domain.y) * image.width + domain.x;
  const auto apply = [&](bool dilate, const float* input, float* output) {
   const auto filter = dilate ? nppiDilateBorder_32f_C1R_Ctx : nppiErodeBorder_32f_C1R_Ctx;
   npp(filter(input + offset, stride, size, {}, output + offset, stride, size, mask, {side, side}, {radius, radius}, NPP_BORDER_REPLICATE, npp_context), "selection morphology");
   if (layer.outside_domain) ensure_cuda_ok(device::accumulate(layer, output, false, 1, nullptr, output, nullptr, native()), "clip exterior morphology to its domain");
  };
  auto* morph = w.morph.at<float>(scratch.data);
  apply(recipe.morphology != AssistMorphology::Shrink, selected, morph);
  if (recipe.morphology != AssistMorphology::Close) return morph;
  auto* closed = w.closing.at<float>(scratch.data);
  apply(false, morph, closed);
  return closed;
 }
 Needs inspect(std::span<const AssistLayer> layers, AssistPreview preview, bool combined, const AssistSeedQuery* seed) const {
  Needs needs{};
  require(std::isfinite(preview.opacity) && preview.opacity >= 0 && preview.opacity <= 1 && (!preview.edges || preview.selection) && (!preview.selection || preview.layer) &&
           (!preview.layer || *preview.layer < layers.size()),
   "invalid image assist preview");
  for (std::size_t i = 0; i < layers.size(); ++i) {
   const auto& layer = layers[i];
   const bool show = wanted(preview, i);
   const bool field = uses_membership(layer, combined, show);
   if (!field && !(seed && seed->layer == i)) continue;
   const auto& r = *layer.recipe;
   require(r.valid() && std::isfinite(layer.signed_weight) && std::abs(layer.signed_weight) <= 1 && (!layer.domain || layer.domain->fits_within(extent())), "invalid image assist layer or domain");
   needs.combined |= combined && layer.signed_weight != 0;
   needs.single |= show && preview.heatmap;
   if (r.connected) {
    needs.folds += field;
    needs.query_only |= !field;
   }
   needs.feather |= field && r.feather != 0;
   needs.inclusive |= field && r.connected && r.include_edges && r.edge.algorithm != AssistEdgeAlgorithm::Bypass;
   needs.canny |= r.edge.algorithm == AssistEdgeAlgorithm::Canny;
   const bool edge = r.edge.algorithm != AssistEdgeAlgorithm::Bypass;
   needs.edges |= edge;
   if (edge) needs.smooth = std::max<unsigned>(needs.smooth, r.edge.smoothing);
   if (field && r.morphology != AssistMorphology::None) needs.radius = std::max<unsigned>(needs.radius, r.radius);
   needs.close |= field && r.morphology == AssistMorphology::Close;
  }
  return needs;
 }
 std::optional<CompactResult> evaluate(
  std::span<const AssistLayer> layers, std::span<const AssistInstance> instances, AssistPreview preview, const AssistSubmission& submission, const Consumer& consume, std::stop_token stop) {
  const auto& custody = submission.custody;
  require(!(preview.heatmap || preview.selection) || consume, "image assist device preview requires a consumer");
  require(!consume || custody, "image assist device consumer requires submission custody");
  if (stop.stop_requested()) return std::nullopt;
  const auto extent = this->extent();
  const bool device_selection = preview.selection;
  std::optional<detail::CompactMaskRead> compact;
  const device::Rect full{0, 0, extent.width, extent.height};
  if (submission.compact_selection) {
   preview.selection = true;
   compact.emplace(device::Canvas{extent.width, extent.height, full});
  }
  const auto* seed = submission.seed;
  if (seed) {
   require(seed->layer < layers.size() && seed->x < extent.width && seed->y < extent.height, "image assist seed query refers to an invalid layer or crop pixel");
   const auto* recipe = layers[seed->layer].recipe;
   if (!recipe || !recipe->connected || (!recipe->color.enabled && recipe->edge.algorithm == AssistEdgeAlgorithm::Bypass)) seed = nullptr;
  }
  const auto needs = inspect(layers, preview, !instances.empty() || (preview.heatmap && !preview.layer), seed);
  const auto count = needs.combined ? instances.size() : 0;
  if (!count && !preview.heatmap && !preview.selection && !seed) return CompactResult{};
  auto w = layout(needs, preview, count);
  if (compact) w.compact = w.take(compact->bytes());
  const auto stride = (checked_multiply<std::size_t>(pixels(), sizeof(unsigned) + 1, overflow) + 255) & ~std::size_t(255);
  const auto fold_bytes = checked_multiply(needs.folds, stride, overflow);
  reserve(w.bytes, checked_add(fold_bytes, needs.query_only ? std::size_t(pixels()) : 0, overflow));
  const auto read_bytes = checked_add(checked_add(w.compact.bytes, w.evidence.bytes, overflow), std::size_t(seed != nullptr), overflow);
  if (read_bytes) host_bytes(read_bytes);
  auto* host_evidence = read_bytes ? static_cast<std::uint8_t*>(pinned->data()) + w.compact.bytes : nullptr;
  auto* host_eligible = seed ? host_evidence + w.evidence.bytes : nullptr;
  if (submitted && submitted != custody) settle();
  const auto slots = needs.folds + needs.query_only;
  if (components.size() < slots) components.resize(slots);
  submitted = custody;
  dirty = true;
  if (submission.ready_event) {
   require(bool(submitted), "image assist dependency event requires submission custody");
   stream->AwaitEvent(submission.ready_event);
  }
  const auto clear = [&](Slot slot) {
   if (slot.bytes) ensure_cuda_ok(cudaMemsetAsync(slot.at(scratch.data), 0, slot.bytes, native()), "clear image assist field");
  };
  // A selected inactive layer publishes empty support, including with inversion.
  auto* sum = w.sum.at<float>(scratch.data);
  auto* single = w.single.at<float>(scratch.data);
  auto* selection = w.selection.at(scratch.data);
  clear(w.sum);
  clear(w.selection);
  bool luma_ready = false;
  std::size_t fold_index = 0;
  for (std::size_t i = 0; i < layers.size(); ++i) {
   if (stop.stop_requested()) return std::nullopt;
   const auto& input = layers[i];
   const bool show = wanted(preview, i);
   const bool field = uses_membership(input, sum != nullptr, show);
   const auto* click = seed && seed->layer == i ? seed : nullptr;
   if (!field && !click) continue;
   const auto& recipe = *input.recipe;
   const auto& c = recipe.color;
   const auto domain = input.domain.value_or(VisualRegion{0, 0, extent.width, extent.height});
   device::Layer layer{
    image, rect(domain), {hsv(c.swatch), hsv(c.core_minus), hsv(c.core_plus), hsv(c.outer_minus), hsv(c.outer_plus)}, c.enabled, nullptr, recipe.connected,
    input.domain.has_value() && input.outside_domain
   };
   auto* selected = w.selected.at<float>(scratch.data);
   if (recipe.connected) {
    const auto slot = field ? fold_index++ : needs.folds;
    const auto* eligible = connected_selection(recipe, domain, layer, slot, stride, w, luma_ready, field ? selected : nullptr);
    if (click) enqueue_read(host_eligible, eligible + click->y * image.width + click->x, 1);
    if (!field) continue;
   }
   const auto* membership_field = membership(recipe, domain, layer, w, luma_ready, selected);
   if (recipe.feather) {
    auto* softened = w.feather.at<float>(scratch.data);
    const int radius = recipe.feather, side = 2 * radius + 1, pitch = image.width * sizeof(float);
    const auto size = NppiSize{image.width, image.height};
    ensure_cuda_ok(device::accumulate(layer, membership_field, false, 1, nullptr, selected, nullptr, native()), "clip selection before feathering");
    npp(nppiFilterBoxBorder_32f_C1R_Ctx(selected, pitch, size, {}, softened, pitch, size, {side, side}, {radius, radius}, NPP_BORDER_REPLICATE, npp_context), "feather image assist selection");
    membership_field = softened;
   }
   ensure_cuda_ok(
    device::accumulate(layer, membership_field, input.inverted, input.signed_weight, sum, show ? single : nullptr, show && !preview.edges ? selection : nullptr, native(), preview.monochrome),
    "accumulate signed image assist membership");
   if (show && preview.edges && recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass) {
    layer.edges = edge_field(recipe.edge, w, luma_ready);
    layer.use_color = false;
    layer.connected = false;
    ensure_cuda_ok(device::accumulate(layer, nullptr, false, 1, nullptr, nullptr, selection, native()), "preview image assist edges");
   }
  }
  auto* evidence = w.evidence.at<float>(scratch.data);
  for (std::size_t start = 0; start < count; start += device::candidate_batch) {
   if (stop.stop_requested()) return std::nullopt;
   device::Candidates batch{};
   const int length = int(std::min<std::size_t>(device::candidate_batch, count - start));
   for (int j = 0; j < length; ++j) {
    const auto& instance = instances[start + j];
    require(!instance.mask || submitted, "image assist candidate mask requires submission custody");
    batch.items[j] = candidate(instance, extent);
   }
   ensure_cuda_ok(device::evidence(image, sum, batch, length, w.partials.at<device::Partial>(scratch.data), evidence + start, native()), "reduce signed image assist evidence");
  }
  auto* rgba = w.rgba.at(scratch.data);
  if (rgba) ensure_cuda_ok(device::heatmap(pixels(), preview.layer ? single : sum, preview.opacity, preview.monochrome, rgba, native()), "render image assist heatmap");
  if (count) enqueue_read(host_evidence, evidence, w.evidence.bytes);
  CompactResult result;
  if (compact) {
   device::Candidate selected{};
   selected.binary = selection;
   selected.placement = full;
   result.runs =
    compact->Read(selected, extent.width, extent.height, native(), [this] { settle(true); }, w.compact.at(scratch.data), pinned->data(), submission.compact_selection->maximum_runs, "Image assist");
   // The count and all occupied words have completed on this stream.
   dirty = false;
   submitted = {};
  } else if (count || seed)
   settle();
  if (stop.stop_requested()) return std::nullopt;
  if (consume) {
   submitted = custody;
   dirty = true;
   consuming = true;
   try {
    consume({extent, rgba, device_selection ? selection : nullptr}, stream->native_handle());
   } catch (...) {
    consuming = false;
    throw;
   }
   consuming = false;
   if (compact) settle();
  }
  if (count) result.evidence = {reinterpret_cast<const float*>(host_evidence), count};
  result.seed_eligible = host_eligible && *host_eligible;
  return result;
 }
};
ImageAssistWorkspace::ImageAssistWorkspace(gpu::DeviceContext ctx, std::size_t bytes) : impl_(std::make_shared<Impl>(std::move(ctx), bytes)) {}
ImageAssistWorkspace::~ImageAssistWorkspace() {
 if (!impl_->lease || !impl_->stream) return;
 try {
  impl_->run([&] {
   impl_->settle();
   impl_->scratch.release();
   impl_->markers.release();
   if (impl_->pinned) gpu::ensure_cuda_driver_ok(impl_->pinned->ReleaseSettled(), "release image assist compact transfer pages");
   impl_->stream.reset();
  });
 } catch (...) { impl_->seal(std::current_exception()); }
}
AssistFrame ImageAssistWorkspace::Bind(AssistImage source) {
 const auto image = plane(source, impl_->context.device());
 if (impl_->revision == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("image assist binding revision exhausted");
 impl_->run([&] {
  impl_->open();
  impl_->settle();
  if (source.ready_event) {
   impl_->submitted = source.custody;
   impl_->dirty = true;
   try {
    impl_->stream->AwaitEvent(source.ready_event);
   } catch (...) { impl_->fail(std::current_exception()); }
  }
  if (image.width != impl_->image.width || image.height != impl_->image.height) impl_->uf_bytes = -1;
  impl_->invalidate_labels();
  impl_->source = std::move(source);
  impl_->submitted = {};
  impl_->image = image;
  ++impl_->revision;
 });
 AssistFrame binding;
 binding.workspace_ = impl_;
 binding.revision_ = impl_->revision;
 return binding;
}
void ImageAssistWorkspace::check_frame(const AssistFrame& frame) const {
 require(impl_->source.custody && frame.revision_ == impl_->revision && frame.workspace_.lock() == impl_, "image assist input refers to a replaced frame");
}
void ImageAssistWorkspace::ReleaseFrame(const AssistFrame& frame) {
 check_frame(frame);
 impl_->run([&] {
  impl_->settle();
  impl_->source = {};
  impl_->image.pixels = nullptr;
  impl_->invalidate_labels();
 });
}
AnnotationColor ImageAssistWorkspace::Pick(const AssistFrame& frame, unsigned x, unsigned y) {
 check_frame(frame);
 require(impl_->source.custody && x < unsigned(impl_->image.width) && y < unsigned(impl_->image.height), "image assist pick is outside the bound crop");
 return impl_->run([&] {
  try {
   impl_->reserve(sizeof(device::Hsv), 0);
   impl_->host_bytes(sizeof(device::Hsv));
   impl_->dirty = true;
   ensure_cuda_ok(device::pick(impl_->image, x, y, static_cast<device::Hsv*>(impl_->scratch.data), impl_->native()), "pick image assist HSV swatch");
   impl_->enqueue_read(impl_->pinned->data(), impl_->scratch.data, sizeof(device::Hsv));
   impl_->settle();
   const auto color = *static_cast<const device::Hsv*>(impl_->pinned->data());
   return AnnotationColor{color.hue, color.saturation, color.value};
  } catch (...) { impl_->fail(std::current_exception()); }
 });
}
bool ImageAssistWorkspace::Evaluate(const AssistFrame& frame, std::span<const AssistLayer> layers, std::span<const AssistInstance> instances, std::span<float> result, AssistPreview preview,
 AssistSubmission submission, const Consumer& consume, std::stop_token stop) {
 check_frame(frame);
 auto delivered = impl_->run([&] {
  try {
   require(instances.size() == result.size(), "image assist requires bound pixels and one evidence value per candidate");
   return impl_->evaluate(layers, instances, preview, submission, consume, stop);
  } catch (...) { impl_->fail(std::current_exception()); }
 });
 if (!delivered || (submission.compact_selection && stop.stop_requested())) return false;
 if (delivered->evidence.empty())
  std::ranges::fill(result, 0.F);
 else
  std::memcpy(result.data(), delivered->evidence.data(), delivered->evidence.size_bytes());
 if (submission.seed) submission.seed->eligible = delivered->seed_eligible;
 if (submission.compact_selection) submission.compact_selection->runs = std::move(delivered->runs);
 return true;
}
void ImageAssistWorkspace::Wait() {
 impl_->run([&] { impl_->settle(); });
}
std::size_t ImageAssistWorkspace::device_capacity_bytes() const noexcept { return impl_->scratch.capacity + impl_->markers.capacity; }
}  // namespace mmltk::backend::imaging::raster
