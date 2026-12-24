#include "image_assist.h"
#include "detail/assist_image_views.h"
#include "detail/compact_mask_read.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/common/types/exception_message.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/image/image_types.h"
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
#include <iterator>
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
VisualRegion selection_area(const AssistLayer& layer, VisualExtent extent) { return layer.domain && !layer.outside_domain ? *layer.domain : VisualRegion{0, 0, extent.width, extent.height}; }
VisualRegion filter_area(VisualRegion area, const AssistEdgeSelection& edge, VisualExtent extent) {
 const unsigned halo = edge.smoothing + edge.kernel / 2U + (edge.algorithm == AssistEdgeAlgorithm::Canny ? 1U : 0U) + 2U * edge.gap_radius;
 const auto x = area.x - std::min(area.x, halo), y = area.y - std::min(area.y, halo);
 return {x, y, std::min(extent.width, area.x + area.width + halo) - x, std::min(extent.height, area.y + area.height + halo) - y};
}
}  // namespace
AssistImage AssistImage::FromCompletedClean(gpu::BorrowedImageProductReadView read) {
 require(read.valid(), "Completed assist image is unavailable");
 const auto& clean = read.plane(0);
 const auto view = clean.plane();
 require(view.valid() && view.descriptor.kind == gpu::ImagePlaneKind::Clean, "Completed assist image requires a clean plane");
 const bool retained = view.descriptor.format != gpu::ImageFormat::Rgba8;
 const VisualExtent extent{view.descriptor.width, view.descriptor.height};
 const auto pitch = view.descriptor.pitch_bytes;
 const auto span = checked_add(checked_multiply(pitch, std::size_t(extent.height - 1), overflow), view.descriptor.row_bytes(), overflow);
 const auto* source = clean.source();
 gpu::ImagePlaneView bound{};
 require(!retained || (source && source->valid(&bound) && bound.data == view.data && span <= source->view.bytes), "Completed assist crop exceeds its retained source");
 const auto bytes = retained ? span + 2 * view.descriptor.plane_bytes : checked_multiply(pitch, std::size_t(extent.height), overflow);
 return {
  reinterpret_cast<const std::uint8_t*>(view.data), pitch, bytes, extent, {0, 0, extent.width, extent.height}, view.descriptor.format, clean.device(), 0,
  AssistLease::Read<gpu::ImageProductReadCompletion>(std::move(read)), view.descriptor.plane_bytes
 };
}
namespace detail {
device::Image plane(const AssistImage& source, int device_id) {
 require(source.device == device_id && source.custody && source.pixels && source.crop.fits_within(source.extent), "image assist source custody, device or crop is invalid");
 const gpu::ImagePlaneDescriptor descriptor{gpu::ImagePlaneKind::Clean, source.format, source.extent.width, source.extent.height, source.pitch_bytes, source.plane_bytes, source.allocation_bytes};
 require(descriptor.valid(), "unsupported image assist layout");
 const int channels = source.plane_bytes ? 1 : source.format == AssistPixelFormat::Rgba8 ? 4 : 3;
 const auto row = checked_multiply<std::size_t>(source.extent.width, channels, overflow);
 const auto before_last = checked_multiply<std::size_t>(source.extent.height - 1U, source.pitch_bytes, overflow);
 require(source.pitch_bytes >= row && checked_add(before_last, row, overflow) <= source.allocation_bytes, "image assist source exceeds its allocation");
 const auto crop = source.crop;
 // NPP takes signed byte strides. CUDA linear indices and signed seed addresses fit in int.
 require(crop.width <= std::numeric_limits<int>::max() / sizeof(unsigned) && std::uint64_t(crop.width) * crop.height <= std::numeric_limits<int>::max(), overflow);
 return {source.pixels + crop.y * source.pitch_bytes + std::size_t(crop.x) * channels, source.pitch_bytes, int(crop.width), int(crop.height), channels, descriptor};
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
 bool closed_only;
 bool operator==(const Criteria&) const = default;
};
struct Components {
 std::optional<Criteria> criteria;
 bool labeled{};
};
struct CompactResult {
 std::span<const float> evidence;
 std::span<const device::Rect> bounds;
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
 Slot compact, edge_labels, edge_strong, inclusive, feather, preview_membership;
 Slot detections, preview_sum, refined, refined_morph, refined_close, bounds;
 Slot cleanup, cleanup_smooth, cleanup_labels, component_counts, largest_component, ranked_components, sort_scratch;
 Slot edge_closed, hint_envelope, hint_candidate, hint_histogram, hint_color, hint_open;
 Slot touch_eligible, touch_labels, touch_anchor, suppression;
};
struct Buffer {
 void* data{};
 std::size_t capacity{};
 void release(cudaStream_t stream) {
  if (data) ensure_cuda_ok(cudaFreeAsync(data, stream), "release image assist device storage");
  data = nullptr;
  capacity = 0;
 }
 void allocate(std::size_t bytes, cudaStream_t stream) {
  if (!bytes) return;
  ensure_cuda_ok(cudaMallocAsync(&data, bytes, stream), "allocate image assist device storage");
  capacity = bytes;
 }
};
struct Needs {
 bool combined{}, single{}, canny{};
 unsigned smooth{}, radius{};
 bool close{}, query_only{}, inclusive{}, feather{};
 std::size_t folds{};
 bool detections{};
 bool cleanup{}, cleanup_labels{}, closed{}, rank_islands{}, cleanup_preview{};
 bool hint{};
 bool touching{}, suppression{};
 unsigned gap_radius{};
 std::size_t edge_pixels{}, cleanup_pixels{};
};
struct EdgeField {
 std::optional<VisualRegion> luma_area;
 VisualRegion area{};
 std::optional<AssistEdgeSelection> selection;
};
bool uses_membership(const AssistLayer& layer, bool combined, bool preview) {
 return layer.recipe && layer.recipe->has_criteria() && ((combined && layer.contributes_evidence && layer.signed_weight != 0) || preview);
}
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
 bool dirty{}, consuming{}, prepared{};
 NppStreamContext npp_context{};
 AssistImage source;
 device::Image image{};
 AssistLease submitted;
 std::exception_ptr terminal_failure;
 Buffer scratch, markers;
 std::unique_ptr<gpu::PinnedHostBuffer> pinned;
 std::vector<Components> components;
 int uf_bytes = -1;
 std::size_t island_sort_bytes{};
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
  if (prepared) return;
  if (!stream) stream.emplace(context);
  try {
   ensure_cuda_ok(device::prepare_kernels(), "prepare image assist kernels");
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
   prepare_filters();
   prepared = true;
  } catch (...) { fail(std::current_exception()); }
 }
 void prepare_filters() {
  // NPP owns opaque lazily loaded kernels. Exercise its filter families once
  // on a small private tile, before admitting frames. No source pixels or
  // per-frame storage are involved, and only this stream needs settlement.
  constexpr NppiSize size{32, 32};
  constexpr int pixels = size.width * size.height;
  int uf = 0;
  npp(nppiLabelMarkersUFGetBufferSize_32u_C1R(size, &uf), "prepare component scratch");
  require(uf >= 0, "invalid image assist initialization scratch size");
  Layout work;
  const auto input = work.take<float>(pixels), output = work.take<float>(pixels);
  const auto mask = work.take(9), temporary = work.take(uf);
  dirty = true;
  scratch.release(native());
  scratch.allocate(work.bytes, native());
  ensure_cuda_ok(cudaMemsetAsync(scratch.data, 0, work.bytes, native()), "initialize image assist filter preparation");
  ensure_cuda_ok(cudaMemsetAsync(mask.at(scratch.data), 1, mask.bytes, native()), "initialize image assist preparation mask");
  auto* tile = input.at(scratch.data);
  auto* destination = output.at(scratch.data);
  constexpr std::array masks{NPP_MASK_SIZE_3_X_3, NPP_MASK_SIZE_5_X_5, NPP_MASK_SIZE_7_X_7, NPP_MASK_SIZE_9_X_9, NPP_MASK_SIZE_11_X_11, NPP_MASK_SIZE_13_X_13, NPP_MASK_SIZE_15_X_15};
  for (const auto kernel : masks)
   npp(nppiFilterGaussBorder_8u_C1R_Ctx(tile, size.width, size, {}, destination, size.width, size, kernel, NPP_BORDER_REPLICATE, npp_context), "prepare Gaussian filter");
  for (const auto kernel : {NPP_MASK_SIZE_3_X_3, NPP_MASK_SIZE_5_X_5}) {
   npp(nppiFilterSobelHorizBorder_8u16s_C1R_Ctx(tile, size.width, size, {}, output.at<short>(scratch.data), size.width * sizeof(short), size, kernel, NPP_BORDER_REPLICATE, npp_context),
    "prepare horizontal Sobel filter");
   npp(nppiFilterSobelVertBorder_8u16s_C1R_Ctx(tile, size.width, size, {}, output.at<short>(scratch.data), size.width * sizeof(short), size, kernel, NPP_BORDER_REPLICATE, npp_context),
    "prepare vertical Sobel filter");
  }
  npp(nppiFilterScharrHorizBorder_8u16s_C1R_Ctx(tile, size.width, size, {}, output.at<short>(scratch.data), size.width * sizeof(short), size, NPP_BORDER_REPLICATE, npp_context),
   "prepare horizontal Scharr filter");
  npp(nppiFilterScharrVertBorder_8u16s_C1R_Ctx(tile, size.width, size, {}, output.at<short>(scratch.data), size.width * sizeof(short), size, NPP_BORDER_REPLICATE, npp_context),
   "prepare vertical Scharr filter");
  for (const auto connectivity : {nppiNormL1, nppiNormInf})
   npp(nppiLabelMarkersUF_8u32u_C1R_Ctx(tile, size.width, output.at<unsigned>(scratch.data), size.width * sizeof(unsigned), size, connectivity, temporary.at(scratch.data), npp_context),
    "prepare component labeling");
  for (const auto filter : {nppiDilateBorder_32f_C1R_Ctx, nppiErodeBorder_32f_C1R_Ctx})
   npp(filter(input.at<float>(scratch.data), size.width * sizeof(float), size, {}, output.at<float>(scratch.data), size.width * sizeof(float), size, mask.at(scratch.data), {3, 3}, {1, 1},
        NPP_BORDER_REPLICATE, npp_context),
    "prepare morphology filter");
  for (const auto filter : {nppiFilterMaxBorder_8u_C1R_Ctx, nppiFilterMinBorder_8u_C1R_Ctx})
   for (const auto shape : {NppiSize{3, 3}, NppiSize{3, 1}, NppiSize{1, 3}})
    npp(filter(tile, size.width, size, {}, destination, size.width, size, shape, {shape.width / 2, shape.height / 2}, NPP_BORDER_REPLICATE, npp_context), "prepare rectangular morphology filter");
  npp(nppiFilterBoxBorder_32f_C1R_Ctx(
       input.at<float>(scratch.data), size.width * sizeof(float), size, {}, output.at<float>(scratch.data), size.width * sizeof(float), size, {3, 3}, {1, 1}, NPP_BORDER_REPLICATE, npp_context),
   "prepare feather filter");
  scratch.release(native());
  settle();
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
  // Growth belongs to this worker stream. The legacy allocator synchronizes
  // unrelated CUDA work, including capture and workspace presentation.
  dirty = true;
  // Reclaim an inactive retained high-water buffer if the new admitted pair needs the room.
  const bool tight = checked_add(std::max(work, scratch.capacity), std::max(cache, markers.capacity), overflow) > budget;
  if (work > scratch.capacity || (tight && work < scratch.capacity)) scratch.release(native());
  if (cache > markers.capacity || (tight && cache < markers.capacity)) {
   invalidate_labels();
   markers.release(native());
  }
  if (work > scratch.capacity) scratch.allocate(work, native());
  if (cache > markers.capacity) markers.allocate(cache, native());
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
 void fit_bounds(std::size_t count, const auto& target_at, device::Rect* output) {
  device::MaskBounds batch{};
  int occupied{};
  const auto submit = [&] {
   ensure_cuda_ok(device::mask_bounds(batch, occupied, native()), "fit refined mask bounds");
   occupied = 0;
  };
  for (std::size_t i = 0; i < count; ++i) {
   const auto& target = target_at(i);
   if (!target.mask) continue;
   batch.items[occupied++] = {rect(target.area), target.mask, output + i};
   if (occupied == device::candidate_batch) submit();
  }
  if (occupied) submit();
 }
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
  const auto edge_n = needs.edge_pixels, clean_n = needs.cleanup_pixels;
  Work w;
  w.sum = w.take<float>(needs.combined ? n : 0);
  w.preview_sum = w.take<float>(preview.heatmap && !preview.layer ? n : 0);
  w.detections = w.take<unsigned>(needs.detections ? n : 0);
  w.single = w.take<float>(needs.single ? n : 0);
  w.rgba = w.take<std::uint32_t>(preview.heatmap || preview.black_white ? n : 0);
  w.selection = w.take(preview.selection ? n : 0);
  w.luma = w.take(edge_n);
  w.smooth = w.take(needs.smooth ? edge_n : 0);
  w.edge = w.take(edge_n);
  w.edge_closed = w.take(needs.gap_radius ? edge_n : 0);
  w.horiz = w.take<short>(edge_n);
  w.vert = w.take<short>(edge_n);
  w.edge_labels = w.take<unsigned>(needs.canny ? edge_n : 0);
  w.edge_strong = w.take<unsigned>(needs.canny ? edge_n + 1 : 0);
  w.selected = w.take<float>((needs.folds || needs.radius || needs.feather || needs.cleanup || needs.touching) ? n : 0);
  w.preview_membership = w.take<float>(needs.cleanup_preview ? n : 0);
  w.touch_eligible = w.take(needs.touching ? n : 0);
  w.touch_labels = w.take<unsigned>(needs.touching ? n : 0);
  w.touch_anchor = w.take(needs.touching ? n : 0);
  w.suppression = w.take<float>(needs.suppression ? n : 0);
  w.inclusive = w.take<float>(needs.inclusive ? n : 0);
  w.feather = w.take<float>(needs.feather ? n : 0);
  w.morph = w.take<float>(needs.radius ? n : 0);
  w.closing = w.take<float>(needs.close ? n : 0);
  const auto radius = needs.radius;
  const auto side = 2 * radius + 1;
  w.mask = w.take(radius ? side * side : 0);
  w.npp_scratch = w.take(needs.canny || needs.folds || needs.cleanup_labels || needs.closed || needs.touching ? query() : 0);
  w.cleanup = w.take(clean_n);
  w.cleanup_smooth = w.take(clean_n);
  w.cleanup_labels = w.take<unsigned>(needs.cleanup_labels ? clean_n : 0);
  w.component_counts = w.take<unsigned>(std::max(needs.cleanup_labels ? clean_n + 1 : 0, needs.closed || needs.touching ? n + 1 : 0));
  w.largest_component = w.take<unsigned long long>(needs.cleanup_labels ? (needs.rank_islands ? clean_n + 1 : 1) : 0);
  w.ranked_components = w.take<unsigned long long>(needs.rank_islands ? clean_n + 1 : 0);
  w.hint_envelope = w.take(needs.hint ? clean_n : 0);
  w.hint_candidate = w.take(needs.hint ? clean_n : 0);
  w.hint_histogram = w.take<unsigned>(needs.hint ? device::hint_histogram_size : 0);
  w.hint_color = w.take<device::HintColor>(needs.hint ? 1 : 0);
  w.hint_open = w.take<unsigned>(needs.hint ? clean_n + 1 : 0);
  if (needs.rank_islands && !island_sort_bytes) ensure_cuda_ok(device::island_sort_storage(pixels() + 1, island_sort_bytes, native()), "query island ranking storage");
  w.sort_scratch = w.take(needs.rank_islands ? island_sort_bytes : 0);
  if (count) {
   const auto tiles = device::evidence_tiles(pixels());
   w.partials = w.take<device::Partial>(tiles * std::min<std::size_t>(device::candidate_batch, count));
   w.evidence = w.take<float>(count);
  }
  return w;
 }
 device::EdgeMap edge_field(const AssistEdgeSelection& edge, VisualRegion requested, Work& w, EdgeField& cached) {
  if (edge.algorithm == AssistEdgeAlgorithm::Bypass) return {};
  const auto area = filter_area(requested, edge, extent());
  const auto size = NppiSize{int(area.width), int(area.height)};
  const int count = size.width * size.height;
  auto* luma = w.luma.at(scratch.data);
  auto* out = w.edge.at(scratch.data);
  if (cached.selection == edge && cached.area == area) return {out, rect(area), edge.fill_white};
  if (cached.luma_area != area) {
   auto sample = image;
   sample.pixels += std::size_t(area.y) * image.pitch + std::size_t(area.x) * image.channels;
   sample.width = size.width;
   sample.height = size.height;
   ensure_cuda_ok(device::luminance(sample, luma, native()), "image assist scoped luminance");
   cached.luma_area = area;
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
   ensure_cuda_ok(device::canny_hysteresis(count, horizontal, vertical, edge.high * scale, labels, w.edge_strong.at<unsigned>(scratch.data), out, native()), "Canny hysteresis");
  } else {
   ensure_cuda_ok(device::magnitude(count, horizontal, vertical, scale, edge.high, out, native()), "image assist gradient magnitude");
  }
  if (edge.gap_radius) {
   const int radius = edge.gap_radius, side = 2 * radius + 1;
   auto* dilated = w.edge_closed.at(scratch.data);
   // Rectangular filters avoid the arbitrary-mask morphology path's host readback.
   npp(nppiFilterMaxBorder_8u_C1R_Ctx(out, size.width, size, {}, dilated, size.width, size, {side, side}, {radius, radius}, NPP_BORDER_REPLICATE, npp_context), "close edge gaps dilation");
   npp(nppiFilterMinBorder_8u_C1R_Ctx(dilated, size.width, size, {}, out, size.width, size, {side, side}, {radius, radius}, NPP_BORDER_REPLICATE, npp_context), "close edge gaps erosion");
  }
  cached.selection = edge;
  cached.area = area;
  return {out, rect(area), edge.fill_white};
 }
 const std::uint8_t* connected_selection(
  const ImageAssistRecipe& recipe, VisualRegion domain, device::Layer& layer, std::size_t index, std::size_t marker_stride, Work& w, EdgeField& cached_edges, float* selected) {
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
  const Criteria key{recipe.color, recipe.edge, recipe.connectivity, domain, layer.outside_domain, recipe.closed_only};
  auto& cached = components[index];
  if (cached.criteria != key || selected) layer.edges = edge_field(recipe.edge, layer.outside_domain ? VisualRegion{0, 0, unsigned(image.width), unsigned(image.height)} : domain, w, cached_edges);
  if (cached.criteria != key) {
   ensure_cuda_ok(device::eligibility(layer, eligible, native()), "image assist connected eligibility");
   cached = {key, false};
  }
  if (selected || recipe.closed_only) {
   if (!cached.labeled) {
    npp(nppiLabelMarkersUF_8u32u_C1R_Ctx(eligible, image.width, labels, image.width * sizeof(unsigned), {image.width, image.height},
         recipe.connectivity == AssistConnectivity::Four ? nppiNormL1 : nppiNormInf, w.npp_scratch.at(scratch.data), npp_context),
     "union-find component labels");
    if (recipe.closed_only) ensure_cuda_ok(device::closed_components(layer, eligible, labels, w.component_counts.at<unsigned>(scratch.data), native()), "exclude open boundary components");
    cached.labeled = true;
   }
  }
  if (selected) {
   ensure_cuda_ok(
    device::fold(layer, eligible, labels,
     {positions.data(), unsigned(recipe.seeds.size()), float(recipe.brush_radius), recipe.brush_hardness, recipe.spread, recipe.color.enabled || recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass},
     selected, native()),
    "image assist ordered component selection");
  }
  return eligible;
 }
 void fill_hint(const ImageAssistRecipe& recipe, device::Layer layer, device::Rect area, std::uint8_t* pixels, Work& w, EdgeField& cached_edges) {
  layer.edges = edge_field(recipe.edge, {area.x, area.y, area.width, area.height}, w, cached_edges);
  auto* color = w.hint_color.at<device::HintColor>(scratch.data);
  ensure_cuda_ok(device::hint_color(layer, area, pixels, w.hint_histogram.at<unsigned>(scratch.data), color, native()), "sample trimmed hint color");
  const auto size = NppiSize{int(area.width), int(area.height)};
  const auto* envelope = pixels;
  if (recipe.hint.growth) {
   const int radius = recipe.hint.growth, side = 2 * radius + 1;
   auto* horizontal = w.cleanup_smooth.at(scratch.data);
   auto* grown = w.hint_envelope.at(scratch.data);
   // A separable square dilation bounds the search without a radius-squared
   // neighborhood loop, and it never downloads the current mask.
   npp(nppiFilterMaxBorder_8u_C1R_Ctx(pixels, size.width, size, {}, horizontal, size.width, size, {side, 1}, {radius, 0}, NPP_BORDER_REPLICATE, npp_context), "hint horizontal growth limit");
   npp(nppiFilterMaxBorder_8u_C1R_Ctx(horizontal, size.width, size, {}, grown, size.width, size, {1, side}, {0, radius}, NPP_BORDER_REPLICATE, npp_context), "hint vertical growth limit");
   envelope = grown;
  }
  auto* eligible = w.hint_candidate.at(scratch.data);
  auto* labels = w.cleanup_labels.at<unsigned>(scratch.data);
  auto* counts = w.component_counts.at<unsigned>(scratch.data);
  auto* largest = w.largest_component.at<unsigned long long>(scratch.data);
  ensure_cuda_ok(device::hint_eligibility(layer, area, envelope, color, recipe.hint.color_tolerance, eligible, native()), "hint color and edge eligibility");
  npp(nppiLabelMarkersUF_8u32u_C1R_Ctx(
       eligible, size.width, labels, size.width * sizeof(unsigned), size, recipe.connectivity == AssistConnectivity::Four ? nppiNormL1 : nppiNormInf, w.npp_scratch.at(scratch.data), npp_context),
   "hint connected components");
  ensure_cuda_ok(device::hint_components(layer, area, pixels, eligible, labels, counts, largest, recipe.closed_only, w.hint_open.at<unsigned>(scratch.data), native()), "hint component overlap");
  ensure_cuda_ok(device::hint_apply(layer, area, eligible, labels, counts, largest, recipe.hint.dominant_component, recipe.include_edges, envelope, color, recipe.hint.color_tolerance, pixels,
                  w.hint_envelope.at(scratch.data), native()),
   "fit mask to hint-connected color and edges");
 }
 void clean_mask(const ImageAssistRecipe& recipe, device::Layer layer, device::Rect area, std::uint8_t* mask, float* field, Work& w, EdgeField& cached_edges) {
  auto* pixels = w.cleanup.at(scratch.data);
  auto* filtered = w.cleanup_smooth.at(scratch.data);
  auto* labels = w.cleanup_labels.at<unsigned>(scratch.data);
  const NppiSize size{int(area.width), int(area.height)};
  ensure_cuda_ok(device::cleanup_input(layer, area, mask, field, pixels, native()), "prepare full-resolution mask cleanup");
  if (recipe.hint.enabled) fill_hint(recipe, layer, area, pixels, w, cached_edges);
  if (recipe.smooth_mask) {
   constexpr std::array kernels{NPP_MASK_SIZE_3_X_3, NPP_MASK_SIZE_5_X_5, NPP_MASK_SIZE_7_X_7, NPP_MASK_SIZE_9_X_9};
   npp(nppiFilterGaussBorder_8u_C1R_Ctx(pixels, size.width, size, {}, filtered, size.width, size, kernels[recipe.contour_radius - 1], NPP_BORDER_REPLICATE, npp_context), "smooth mask contour");
   ensure_cuda_ok(device::cleanup_threshold(layer, area, filtered, pixels, static_cast<unsigned>(std::lround(recipe.density_threshold * 255)), native()), "fit smoothed mask coverage");
  }
  // Prune spurs and thin bridges before ranking the surviving islands. A
  // narrower final band can still be requested independently of this width.
  if (recipe.minimum_segment_width > 1) {
   ensure_cuda_ok(device::segment_open(area, pixels, filtered, recipe.minimum_segment_width, native()), "remove narrow mask segments");
   std::swap(pixels, filtered);
  }
  const auto label_components = [&] {
   npp(nppiLabelMarkersUF_8u32u_C1R_Ctx(
        pixels, size.width, labels, size.width * sizeof(unsigned), size, recipe.connectivity == AssistConnectivity::Four ? nppiNormL1 : nppiNormInf, w.npp_scratch.at(scratch.data), npp_context),
    "mask cleanup component labels");
  };
  for (const bool holes : {false, true}) {
   if (!(holes ? recipe.fill_holes : recipe.remove_islands)) continue;
   label_components();
   const device::ComponentScratch component_scratch{
    w.component_counts.at<unsigned>(scratch.data), w.largest_component.at<unsigned long long>(scratch.data), w.ranked_components.at<unsigned long long>(scratch.data), w.sort_scratch.at(scratch.data),
    w.sort_scratch.bytes
   };
   ensure_cuda_ok(device::cleanup_components(layer, area, pixels, labels, component_scratch, holes, recipe.maximum_islands, recipe.minimum_island_area, native()), "clean mask components");
  }
  if (recipe.maximum_segment_width) {
   // Removing whole islands retains the labels of every survivor. Filling a
   // hole can merge islands, so its result needs fresh foreground labels.
   if (!recipe.remove_islands || recipe.fill_holes) label_components();
   ensure_cuda_ok(device::segment_band(layer, area, pixels, labels, w.component_counts.at<unsigned>(scratch.data), filtered, recipe.maximum_segment_width, recipe.width_from_inside, native()),
    "limit mask segment width");
   pixels = filtered;
  }
  ensure_cuda_ok(device::cleanup_apply(layer, area, pixels, mask, field, recipe.hint.enabled ? w.hint_envelope.at(scratch.data) : nullptr, native()), "apply scoped mask cleanup");
 }
 const float* morph(
  const ImageAssistRecipe& recipe, VisualRegion domain, int width, const float* selected, std::uint8_t* mask, float* intermediate, float* closed, const device::Layer* clip = nullptr) {
  if (recipe.morphology == AssistMorphology::None) return selected;
  const int radius = recipe.radius, side = 2 * radius + 1;
  ensure_cuda_ok(cudaMemsetAsync(mask, 1, side * side, native()), "initialize square image assist morphology mask");
  const NppiSize size{int(domain.width), int(domain.height)};
  const int stride = width * sizeof(float);
  const auto offset = std::size_t(domain.y) * width + domain.x;
  const auto apply = [&](bool dilate, const float* input, float* output) {
   const auto filter = dilate ? nppiDilateBorder_32f_C1R_Ctx : nppiErodeBorder_32f_C1R_Ctx;
   npp(filter(input + offset, stride, size, {}, output + offset, stride, size, mask, {side, side}, {radius, radius}, NPP_BORDER_REPLICATE, npp_context), "selection morphology");
   if (clip) ensure_cuda_ok(device::accumulate(*clip, output, false, 1, nullptr, output, nullptr, native()), "clip morphology to its domain");
  };
  apply(recipe.morphology != AssistMorphology::Shrink, selected, intermediate);
  if (recipe.morphology != AssistMorphology::Close) return intermediate;
  apply(false, intermediate, closed);
  return closed;
 }
 const float* membership(const ImageAssistRecipe& recipe, VisualRegion domain, device::Layer& layer, Work& w, EdgeField& cached_edges, float* selected) {
  if (!recipe.connected) {
   layer.edges = edge_field(recipe.edge, layer.outside_domain ? VisualRegion{0, 0, unsigned(image.width), unsigned(image.height)} : domain, w, cached_edges);
   if (recipe.morphology == AssistMorphology::None && !recipe.feather) return nullptr;
   ensure_cuda_ok(device::accumulate(layer, nullptr, false, 1, nullptr, selected, nullptr, native()), "image assist morphology input");
  }
  if (recipe.connected && recipe.include_edges && layer.edges) {
   auto* inclusive = w.inclusive.at<float>(scratch.data);
   ensure_cuda_ok(device::include_edges(layer, selected, inclusive, native()), "include connected edge boundary");
   selected = inclusive;
  }
  if (recipe.morphology == AssistMorphology::None) return selected;
  // Restrict both passes to the same domain. Replicated domain borders prevent
  // closing from bridging out of and back into a scoped layer.
  if (layer.outside_domain) domain = {0, 0, unsigned(image.width), unsigned(image.height)};
  return morph(
   recipe, domain, image.width, selected, w.mask.at(scratch.data), w.morph.at<float>(scratch.data), w.closing.at<float>(scratch.data), layer.outside_domain || layer.detections ? &layer : nullptr);
 }
 Needs inspect(std::span<const AssistLayer> layers, AssistPreview preview, bool combined, const AssistSeedQuery* seed, std::span<const AssistRefinement> targets) const {
  Needs needs{};
  const bool has_refinements = std::ranges::any_of(targets, [](const auto& target) { return target.mask != nullptr; });
  needs.suppression =
   preview.suppression || std::ranges::any_of(layers, [](const auto& layer) { return layer.recipe && layer.touching_mask_only && layer.mask_operation == AssistMaskOperation::Subtract; });
  require(std::isfinite(preview.opacity) && preview.opacity >= 0 && preview.opacity <= 1 && (!preview.edges || preview.selection) && (!preview.black_white || preview.selection) &&
           (!preview.selection || preview.layer) && (!preview.layer || *preview.layer < layers.size()),
   "invalid image assist preview");
  for (std::size_t i = 0; i < layers.size(); ++i) {
   const auto& layer = layers[i];
   const bool show = layer.visible && (wanted(preview, i) || (preview.heatmap && !preview.layer));
   const bool refine = has_refinements && layer.recipe && layer.mask_operation != AssistMaskOperation::None;
   const bool hint = refine && layer.recipe->hint.enabled;
   const bool field = !hint && uses_membership(layer, combined, (show && !preview.edges) || refine || (needs.suppression && layer.mask_operation == AssistMaskOperation::Subtract));
   if (!field && !refine && !(show && preview.edges) && !(seed && seed->layer == i)) continue;
   const auto& r = *layer.recipe;
   require(r.valid() && std::isfinite(layer.signed_weight) && std::abs(layer.signed_weight) <= 1 && (!layer.domain || layer.domain->fits_within(extent())), "invalid image assist layer or domain");
   needs.combined |= field && combined && layer.contributes_evidence && layer.signed_weight != 0;
   needs.touching |= field && layer.touching_mask_only;
   needs.detections |= layer.detections.has_value();
   needs.single |= wanted(preview, i) && preview.heatmap;
   const bool query = seed && seed->layer == i;
   if (r.connected && (field || query)) {
    needs.folds += field;
    needs.query_only |= !field;
   }
   needs.feather |= field && r.feather != 0;
   needs.cleanup |= (field || refine) && r.cleans_mask();
   needs.cleanup_labels |= (field || refine) && r.needs_cleanup_labels();
   needs.hint |= (field || refine) && r.hint.enabled;
   const auto scope = selection_area(layer, extent());
   if (r.cleans_mask()) {
    const bool cleanup_preview = field && refine && show && !preview.edges;
    needs.cleanup_preview |= cleanup_preview && (r.connected || r.feather || r.morphology != AssistMorphology::None);
    if (field && (!refine || cleanup_preview)) needs.cleanup_pixels = std::max(needs.cleanup_pixels, std::size_t(scope.width) * scope.height);
    if (refine)
     for (const auto& target : targets)
      if (target.mask) needs.cleanup_pixels = std::max(needs.cleanup_pixels, std::size_t(target.area.width) * target.area.height);
   }
   needs.rank_islands |= (field || refine) && r.remove_islands && r.maximum_islands > 1;
   needs.closed |= r.connected && r.closed_only && (field || query);
   needs.inclusive |= field && r.connected && r.include_edges && r.edge.algorithm != AssistEdgeAlgorithm::Bypass;
   needs.canny |= r.edge.algorithm == AssistEdgeAlgorithm::Canny;
   const bool edge = r.edge.algorithm != AssistEdgeAlgorithm::Bypass;
   if (edge) {
    needs.smooth = std::max<unsigned>(needs.smooth, r.edge.smoothing);
    needs.gap_radius = std::max<unsigned>(needs.gap_radius, r.edge.gap_radius);
    const auto include = [&](VisualRegion requested) {
     const auto area = filter_area(requested, r.edge, extent());
     needs.edge_pixels = std::max(needs.edge_pixels, std::size_t(area.width) * area.height);
    };
    if (!hint || (show && preview.edges)) include(scope);
    if (hint)
     for (const auto& target : targets)
      if (target.mask) include(target.area);
   }
   if ((field || refine) && r.morphology != AssistMorphology::None) needs.radius = std::max<unsigned>(needs.radius, r.radius);
   needs.close |= (field || refine) && r.morphology == AssistMorphology::Close;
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
  const auto targets = submission.refinements;
  require(targets.empty() || (targets.size() == instances.size() && custody), "image assist refinement requires one retained target per instance");
  std::size_t largest{};
  for (const auto& target : targets) {
   if (!target.mask) continue;
   const auto size = std::size_t(target.area.width) * target.area.height;
   require(target.area.fits_within(extent) && size <= target.mask_bytes, "image assist refinement target exceeds its storage");
   largest = std::max(largest, size);
  }
  const auto needs = inspect(layers, preview, !instances.empty() || (preview.heatmap && !preview.layer), seed, targets);
  const auto count = needs.combined ? instances.size() : 0;
  if (!count && !preview.heatmap && !preview.selection && !seed && !largest) return CompactResult{};
  auto w = layout(needs, preview, count);
  w.bounds = w.take<device::Rect>(largest && submission.fit_bounds ? targets.size() : 0);
  w.refined = w.take<float>(needs.radius ? largest : 0);
  w.refined_morph = w.take<float>(needs.radius ? largest : 0);
  w.refined_close = w.take<float>(needs.close ? largest : 0);
  if (compact) w.compact = w.take(compact->bytes());
  const auto stride = (checked_multiply<std::size_t>(pixels(), sizeof(unsigned) + 1, overflow) + 255) & ~std::size_t(255);
  const auto fold_bytes = checked_multiply(needs.folds, stride, overflow);
  reserve(w.bytes, checked_add(fold_bytes, needs.query_only ? (needs.closed ? stride : std::size_t(pixels())) : 0, overflow));
  const auto read_bytes = checked_add(checked_add(checked_add(w.compact.bytes, w.evidence.bytes, overflow), w.bounds.bytes, overflow), std::size_t(seed != nullptr), overflow);
  if (read_bytes) host_bytes(read_bytes);
  auto* host_evidence = read_bytes ? static_cast<std::uint8_t*>(pinned->data()) + w.compact.bytes : nullptr;
  auto* host_bounds = w.bounds.bytes ? reinterpret_cast<device::Rect*>(host_evidence + w.evidence.bytes) : nullptr;
  auto* host_eligible = seed ? host_evidence + w.evidence.bytes + w.bounds.bytes : nullptr;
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
  clear(w.preview_sum);
  clear(w.single);
  clear(w.selection);
  clear(w.bounds);
  clear(w.suppression);
  const auto clip_target = [&](std::size_t i) {
   auto& target = targets[i];
   const auto regions = instances[i].clip_regions;
   if (!target.mask || regions.empty()) return;
   device::ClipRegions clip{};
   require(regions.size() <= std::size(clip.items), "image assist clipping exceeds rectangle capacity");
   for (const auto region : regions) {
    require(region.fits_within(extent), "image assist clip rectangle exceeds the image");
    clip.items[clip.count++] = rect(region);
   }
   ensure_cuda_ok(device::clip_mask(rect(target.area), target.mask, clip, native()), "clip refined mask to allowed regions");
   target.clipped = true;
  };
  for (std::size_t i = 0; i < targets.size(); ++i)
   if (targets[i].mask) {
    ensure_cuda_ok(device::initialize_mask(candidate(instances[i], extent), rect(targets[i].area), targets[i].mask, native()), "initialize detection refinement");
    clip_target(i);
   }
  EdgeField cached_edges;
  std::size_t fold_index = 0;
  for (std::size_t i = 0; i < layers.size(); ++i) {
   if (stop.stop_requested()) return std::nullopt;
   const auto& input = layers[i];
   const bool show = input.visible && wanted(preview, i);
   const bool refine = largest && input.recipe && input.mask_operation != AssistMaskOperation::None;
   const bool hint = refine && input.recipe->hint.enabled;
   const bool subtract = input.mask_operation == AssistMaskOperation::Subtract;
   const bool field = !hint && uses_membership(input, sum != nullptr, (show && !preview.edges) || refine || (input.visible && preview.heatmap && !preview.layer) || (needs.suppression && subtract));
   const auto* click = seed && seed->layer == i ? seed : nullptr;
   if (!field && !refine && !click && !(show && preview.edges)) continue;
   const auto& recipe = *input.recipe;
   const auto& c = recipe.color;
   const auto domain = input.domain.value_or(VisualRegion{0, 0, extent.width, extent.height});
   device::Layer layer{
    image, rect(domain), {hsv(c.swatch), hsv(c.core_minus), hsv(c.core_plus), hsv(c.outer_minus), hsv(c.outer_plus)}, c.enabled, {}, recipe.connected, input.domain.has_value() && input.outside_domain
   };
   layer.clip_to_domain = input.clip_to_domain && input.domain && !input.outside_domain;
   if (input.detections) {
    clear(w.detections);
    auto* scope = w.detections.at<unsigned>(scratch.data);
    const auto boxes = *input.detections;
    for (std::size_t start = 0; start < boxes.size(); start += device::candidate_batch) {
     device::Candidates batch{};
     const auto length = std::min<std::size_t>(device::candidate_batch, boxes.size() - start);
     for (std::size_t j = 0; j < length; ++j) batch.items[j] = candidate(boxes[start + j], extent);
     ensure_cuda_ok(device::detection_boxes(image.width, batch, int(length), scope, native()), "restrict assist to detected boxes");
    }
    layer.detections = scope;
   }
   auto* selected = w.selected.at<float>(scratch.data);
   if (recipe.connected && (field || click)) {
    const auto slot = field ? fold_index++ : needs.folds;
    // Dynamic detection support can change on a held frame without replacing
    // the image or its allocation. It is not a component-cache identity.
    if (input.detections) components[slot] = {};
    const auto* eligible = connected_selection(recipe, domain, layer, slot, stride, w, cached_edges, field ? selected : nullptr);
    if (input.detections) components[slot] = {};
    if (click) enqueue_read(host_eligible, eligible + click->y * image.width + click->x, 1);
    if (!field) continue;
   }
   const auto* original_membership = field ? membership(recipe, domain, layer, w, cached_edges, selected) : nullptr;
   const auto transform = [&](float* working, bool cleanup) {
    const auto* membership_field = original_membership;
    bool inverted = input.inverted;
    if (cleanup) {
     ensure_cuda_ok(device::accumulate(layer, membership_field, inverted, 1, nullptr, working, nullptr, native()), "prepare selection cleanup");
     clean_mask(recipe, layer, rect(selection_area(input, extent)), nullptr, working, w, cached_edges);
     membership_field = working;
     inverted = false;
    }
    if (recipe.feather) {
     auto* softened = w.feather.at<float>(scratch.data);
     const int radius = recipe.feather, side = 2 * radius + 1, pitch = image.width * sizeof(float);
     const auto size = NppiSize{image.width, image.height};
     ensure_cuda_ok(device::accumulate(layer, membership_field, false, 1, nullptr, working, nullptr, native()), "clip selection before feathering");
     npp(nppiFilterBoxBorder_32f_C1R_Ctx(working, pitch, size, {}, softened, pitch, size, {side, side}, {radius, radius}, NPP_BORDER_REPLICATE, npp_context), "feather image assist selection");
     membership_field = softened;
    }
    if (input.touching_mask_only) {
     auto* eligible = w.touch_eligible.at(scratch.data);
     auto* labels = w.touch_labels.at<unsigned>(scratch.data);
     auto* anchor = w.touch_anchor.at(scratch.data);
     // Components are labeled in the active ROI after inversion.
     ensure_cuda_ok(device::accumulate(layer, membership_field, inverted, 1, nullptr, working, eligible, native()), "prepare touching mask components");
     const auto scope = selection_area(input, extent);
     const auto offset = std::size_t(scope.y) * extent.width + scope.x;
     npp(nppiLabelMarkersUF_8u32u_C1R_Ctx(eligible + offset, image.width, labels + offset, image.width * sizeof(unsigned), {int(scope.width), int(scope.height)},
          recipe.connectivity == AssistConnectivity::Eight ? nppiNormInf : nppiNormL1, w.npp_scratch.at(scratch.data), npp_context),
      "label touching mask components");
     if (!subtract) {
      clear(w.touch_anchor);
      for (std::size_t t = 0; t < targets.size(); ++t) {
       const auto& target = targets[t];
       const auto& box = instances[t].box;
       if (!target.mask || (box[2] > box[0] && box[3] > box[1] && input.require_containment && input.domain && !input.outside_domain && !input.domain->contains(box))) continue;
       ensure_cuda_ok(device::mask_preview(layer, rect(target.area), target.mask, 1, nullptr, anchor, native()), "gather prior mask support");
      }
     }
     ensure_cuda_ok(device::touching_components(layer, labels, anchor, subtract ? w.suppression.at<float>(scratch.data) : nullptr, recipe.connectivity == AssistConnectivity::Eight,
                     w.component_counts.at<unsigned>(scratch.data), working, native()),
      "retain touching mask islands");
     membership_field = working;
     inverted = false;
    }
    return std::pair{membership_field, inverted};
   };
   const auto accumulate_fields = [&](const float* member, bool inverted, bool evidence, bool display) {
    auto* evidence_sum = evidence && input.contributes_evidence ? sum : nullptr;
    auto* shown_field = display && show ? single : nullptr;
    auto* shown_selection = display && show && !preview.edges ? selection : nullptr;
    if (evidence_sum || shown_field || shown_selection)
     ensure_cuda_ok(
      device::accumulate(layer, member, inverted, input.signed_weight, evidence_sum, shown_field, shown_selection, native(), preview.monochrome), "accumulate signed image assist membership");
    if (display && input.visible && w.preview_sum.bytes)
     ensure_cuda_ok(device::accumulate(layer, member, inverted, input.signed_weight, w.preview_sum.at<float>(scratch.data), nullptr, nullptr, native()), "accumulate visible assist layers");
   };
   // Selection previews always show the cleaned field. Detection refinement
   // applies cleanup to the edited detection mask, so keep its input intact.
   // Simple color and edge criteria can reuse selected; materialized inputs
   // that alias it need independent scratch while computing the preview.
   const bool separate_preview = field && refine && recipe.cleans_mask() && !preview.edges && (show || (input.visible && w.preview_sum.bytes));
   if (separate_preview) {
    auto* preview_scratch = original_membership == selected ? w.preview_membership.at<float>(scratch.data) : selected;
    const auto [member, inverted] = transform(preview_scratch, true);
    accumulate_fields(member, inverted, false, true);
   }
   const auto [membership_field, inverted] = field ? transform(selected, !refine && recipe.cleans_mask()) : std::pair{original_membership, input.inverted};
   if (field && subtract && needs.suppression)
    ensure_cuda_ok(device::accumulate(layer, membership_field, inverted, -1, w.suppression.at<float>(scratch.data), nullptr, nullptr, native()), "accumulate suppression mask");
   if (field) accumulate_fields(membership_field, inverted, true, !separate_preview);
   if (refine) {
    const auto operation = [&] {
     switch (input.mask_operation) {
      case AssistMaskOperation::Add: return device::MaskOperation::Add;
      case AssistMaskOperation::Subtract: return device::MaskOperation::Subtract;
      case AssistMaskOperation::Intersect: return device::MaskOperation::Intersect;
      case AssistMaskOperation::Replace: return device::MaskOperation::Replace;
      case AssistMaskOperation::None: break;
     }
     throw std::invalid_argument("invalid mask refinement operation");
    }();
    for (std::size_t target_index = 0; target_index < targets.size(); ++target_index) {
     auto& target = targets[target_index];
     const auto& box = instances[target_index].box;
     const bool has_instance = box[2] > box[0] && box[3] > box[1];
     if (has_instance && input.require_containment && input.domain && !input.outside_domain && !input.domain->contains(box)) continue;
     if (has_instance && layer.clip_to_domain && (box[0] >= double(domain.x) + domain.width || box[1] >= double(domain.y) + domain.height || box[2] <= double(domain.x) || box[3] <= double(domain.y)))
      continue;
     const bool selection_edit = !hint && (field || recipe.morphology != AssistMorphology::None);
     if (!target.mask || (!selection_edit && !layer.clip_to_domain && !recipe.cleans_mask())) continue;
     const float* local = nullptr;
     if (!hint && !field && recipe.morphology != AssistMorphology::None) {
      auto* original = w.refined.at<float>(scratch.data);
      ensure_cuda_ok(device::mask_membership(rect(target.area), target.mask, original, native()), "read detection mask for morphology");
      local = morph(recipe, {0, 0, target.area.width, target.area.height}, int(target.area.width), original, w.mask.at(scratch.data), w.refined_morph.at<float>(scratch.data),
       w.refined_close.at<float>(scratch.data));
     }
     ensure_cuda_ok(
      device::refine_mask(layer, membership_field, inverted, selection_edit ? operation : device::MaskOperation::None, rect(target.area), local, target.mask, native()), "refine detection mask");
     target.clipped |= layer.clip_to_domain;
     if (recipe.cleans_mask()) clean_mask(recipe, layer, rect(target.area), target.mask, nullptr, w, cached_edges);
     clip_target(target_index);
     if (!field && !preview.edges) {
      // Cleanup and morphology can operate directly on the incoming mask.
      // These layers have no color/edge membership field to display.
      if (show) ensure_cuda_ok(device::mask_preview(layer, rect(target.area), target.mask, preview.monochrome ? 1.F : input.signed_weight, single, selection, native()), "preview refined mask");
      if (input.visible && w.preview_sum.bytes)
       ensure_cuda_ok(device::mask_preview(layer, rect(target.area), target.mask, input.signed_weight, w.preview_sum.at<float>(scratch.data), nullptr, native()), "preview refined layer");
     }
    }
   }
   if (show && preview.edges && recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass) {
    layer.edges = edge_field(recipe.edge, selection_area(input, extent), w, cached_edges);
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
  if (preview.black_white)
   ensure_cuda_ok(device::black_white(pixels(), selection, rgba, native()), "render black and white edge map");
  else if (rgba)
   ensure_cuda_ok(device::heatmap(pixels(),
                   preview.suppression ? w.suppression.at<float>(scratch.data)
                   : preview.layer     ? single
                                       : w.preview_sum.at<float>(scratch.data),
                   preview.opacity, preview.monochrome, rgba, native()),
    "render image assist heatmap");
  if (count) enqueue_read(host_evidence, evidence, w.evidence.bytes);
  if (w.bounds.bytes) {
   auto* bounds = w.bounds.at<device::Rect>(scratch.data);
   fit_bounds(targets.size(), [&](std::size_t i) -> const auto& { return targets[i]; }, bounds);
   enqueue_read(host_bounds, bounds, w.bounds.bytes);
  }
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
  } else if (count || seed || w.bounds.bytes)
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
  if (w.bounds.bytes) result.bounds = {host_bounds, targets.size()};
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
   impl_->dirty = true;
   impl_->scratch.release(impl_->native());
   impl_->markers.release(impl_->native());
   impl_->settle();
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
  if (image.width != impl_->image.width || image.height != impl_->image.height) {
   impl_->uf_bytes = -1;
   impl_->island_sort_bytes = 0;
  }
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
 for (std::size_t i = 0; i < delivered->bounds.size(); ++i) {
  const auto b = delivered->bounds[i];
  submission.refinements[i].bounds = b.width > b.x && b.height > b.y ? VisualRegion{b.x, b.y, b.width - b.x, b.height - b.y} : VisualRegion{};
 }
 if (submission.compact_selection) submission.compact_selection->runs = std::move(delivered->runs);
 return true;
}
bool ImageAssistWorkspace::Occlude(const AssistFrame& frame, std::span<AssistMaskOcclusion> masks, AssistLease custody, std::stop_token stop) {
 check_frame(frame);
 if (stop.stop_requested()) return false;
 if (masks.empty()) return true;
 return impl_->run([&] {
  try {
   require(bool(custody), "mask occlusion requires retained storage");
   for (const auto& item : masks) {
    const auto& m = item.mask;
    require(!m.mask || (m.area.fits_within(impl_->extent()) && std::size_t(m.area.width) * m.area.height <= m.mask_bytes), "mask occlusion exceeds its storage");
   }
   Layout layout;
   const auto owners = layout.take<unsigned>(impl_->pixels());
   const auto bounds = layout.take<device::Rect>(masks.size());
   impl_->reserve(layout.bytes, 0);
   impl_->host_bytes(bounds.bytes);
   if (impl_->submitted && impl_->submitted != custody) impl_->settle();
   impl_->submitted = std::move(custody);
   impl_->dirty = true;
   auto* map = owners.at<unsigned>(impl_->scratch.data);
   auto* boxes = bounds.at<device::Rect>(impl_->scratch.data);
   ensure_cuda_ok(cudaMemsetAsync(map, 0, owners.bytes, impl_->native()), "clear mask occlusion ownership");
   // Two linear sweeps of compact mask support, without pairwise intersections.
   for (const bool claim : {true, false})
    for (std::size_t start = 0; start < masks.size(); start += device::candidate_batch) {
     device::MaskOcclusions batch{};
     const int count = int(std::min<std::size_t>(device::candidate_batch, masks.size() - start));
     for (int i = 0; i < count; ++i) {
      const auto& m = masks[start + i];
      batch.items[i] = {rect(m.mask.area), m.mask.mask, m.order, m.occludes};
     }
     ensure_cuda_ok(device::occlude_masks(unsigned(impl_->image.width), batch, count, map, claim, impl_->native()), "resolve mask occlusion");
    }
   impl_->fit_bounds(masks.size(), [&](std::size_t i) -> const auto& { return masks[i].mask; }, boxes);
   impl_->enqueue_read(impl_->pinned->data(), boxes, bounds.bytes);
   impl_->settle();
   const auto* read = static_cast<const device::Rect*>(impl_->pinned->data());
   for (std::size_t i = 0; i < masks.size(); ++i) {
    if (!masks[i].mask.mask) continue;
    const auto b = read[i];
    masks[i].mask.bounds = b.width > b.x && b.height > b.y ? VisualRegion{b.x, b.y, b.width - b.x, b.height - b.y} : VisualRegion{};
   }
   return true;
  } catch (...) { impl_->fail(std::current_exception()); }
 });
}
void ImageAssistWorkspace::Wait() {
 impl_->run([&] { impl_->settle(); });
}
std::size_t ImageAssistWorkspace::device_capacity_bytes() const noexcept { return impl_->scratch.capacity + impl_->markers.capacity; }
}  // namespace mmltk::backend::imaging::raster
