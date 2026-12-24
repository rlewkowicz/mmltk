#include "training_sample_image.h"
#include "src/backend/data/sample_geometry.h"
#include "detail/assist_image_views.h"
#include "detail/compact_mask_read.h"
#include "detail/training_sample_image_cuda.h"
#include "src/backend/imaging/resample/image_resize_cuda.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/common/io/checked_png.h"
#include "src/common/system/execution_policy.h"
#include <algorithm>
#include <tuple>
#include <cstdio>
#include <utility>
namespace mmltk::backend::imaging::raster {
namespace gpu = frameworks::gpu;
namespace {
using gpu::ensure_cuda_ok;
bool shrink_only(const data::SampleGeometry& g) {
 const auto r = g.content;
 return r.resized_width <= g.source.width && r.resized_height <= g.source.height && (r.resized_width < g.source.width || r.resized_height < g.source.height);
}
detail::assist::Canvas sample_canvas(const data::SampleGeometry& geometry) {
 const auto& [width, height] = geometry.target;
 const auto& r = geometry.content;
 return {width, height, {r.offset_x, r.offset_y, r.resized_width, r.resized_height}};
}
struct Allocation {
 std::uint8_t* bytes{};
 std::size_t size{};
 void Release() {
  if (bytes) ensure_cuda_ok(cudaFree(bytes), "release training sample CUDA allocation");
  bytes = nullptr;
  size = 0;
 }
 void Reserve(std::size_t requested) {
  if (requested <= size) return;
  Release();
  ensure_cuda_ok(cudaMalloc(reinterpret_cast<void**>(&bytes), requested), "allocate training sample storage");
  size = requested;
 }
};
}  // namespace
struct TrainingSampleImage::Impl final : std::enable_shared_from_this<Impl> {
 explicit Impl(gpu::DeviceContext owner, std::size_t worker) : context(std::move(owner)) {
  if (const auto* execution = context.execution()) {
   const auto& placement = execution->placement;
   policy.emplace(common::system::ExecutionPolicyRequest{placement.cpus, "live-sample-gpu", worker, placement.numa_node, -10, false});
  }
 }
 gpu::DeviceContext context;
 std::optional<common::system::PreparedExecutionPolicy> policy;
 std::optional<std::tuple<VisualExtent, VisualExtent, resample::ImageResizeMode>> geometry;
 std::optional<gpu::ImageStream> stream;
 gpu::TerminalCudaRetirementOwner retirement{2};
 gpu::TerminalCudaRetirementLease lease = gpu::ReserveTerminalCudaLease(retirement);
 std::optional<resample::GpuPerceptualDownscaler> scale;
 std::unique_ptr<gpu::PinnedHostBuffer> pinned, compact;
 Allocation target, converted, words;
 AssistLease pixels, masks;
 void Seal() noexcept {
  if (!lease) return;
  pixels.Quarantine();
  masks.Quarantine();
  std::fputs("Training sample CUDA resources could not settle\n", stderr);
  std::move(lease).Install(gpu::TerminalCudaCustody::Share(shared_from_this()), cudaErrorUnknown);
 }
 template <class F>
 decltype(auto) Bound(F&& operation) {
  if (!lease) throw std::runtime_error("Training sample device is retired");
  gpu::CudaContextScope scope({this, [](void* ptr) noexcept { static_cast<Impl*>(ptr)->Seal(); }});
  return scope.Run([&]() -> decltype(auto) {
   context.Bind();
   return operation();
  });
 }
 void ReleaseWorkspace() {
  scale.reset();
  target.Release();
  converted.Release();
  words.Release();
  if (pinned) gpu::ensure_cuda_driver_ok(pinned->ReleaseSettled(), "release training RGB pages");
  if (compact) gpu::ensure_cuda_driver_ok(compact->ReleaseSettled(), "release training mask pages");
 }
 std::unique_ptr<gpu::PinnedHostBuffer> NewPinned() const {
  if (const auto* execution = context.execution()) {
   CUcontext active{};
   gpu::ensure_cuda_driver_ok(cuCtxGetCurrent(&active), "resolve training page registration context");
   return std::make_unique<gpu::PinnedHostBuffer>(active, execution->placement, true);
  }
  return gpu::PinnedHostBuffer::ForCurrentDevice();
 }
 void Open() {
  if (!stream) stream.emplace(context);
 }
};
std::size_t TrainingSampleImage::MaskWorkspaceBytes(const data::SampleGeometry& g) { return 2 * detail::CompactMaskRead(sample_canvas(g)).bytes() + 2 * 65536U; }
std::size_t TrainingSampleImage::WorkspaceBytes(const data::SampleGeometry& g) {
 const auto pixels = std::size_t(g.target.width) * g.target.height;
 common::io::validate_png_extent(g.target.width, g.target.height, 3, 0, "training sample");
 const auto rgb = pixels * 3;
 // The same geometry can gain masks later. Reserve both device and pinned
 // high-water buffers at their possible size, plus page rounding.
 auto bytes = 2 * rgb + MaskWorkspaceBytes(g) + 4 * 65536U;
 if (shrink_only(g)) {
  bytes += std::size_t(g.source.width) * g.source.height * 3;
  bytes += resample::GpuPerceptualDownscaler::WorkspaceBytes(g.content.resized_width, g.content.resized_height);
 }
 return bytes;
}
TrainingSampleImage::TrainingSampleImage(gpu::DeviceContext context, std::size_t worker) : impl_(std::make_shared<Impl>(std::move(context), worker)) {}
TrainingSampleImage::~TrainingSampleImage() {
 auto& s = *impl_;
 if (!s.lease || !s.stream) return;
 try {
  s.Bound([&] {
   s.ReleaseWorkspace();
   s.stream.reset();
  });
 } catch (...) { s.Seal(); }
}
TrainingSampleImage::Read TrainingSampleImage::Prepare(AssistImage image, const data::SampleGeometry& geometry, std::span<const AssistInstance> masks, AssistLease custody) {
 return Prepare(std::move(image), geometry, masks, std::move(custody), true, maximum_mask_runs);
}
TrainingSampleImage::Masks TrainingSampleImage::PrepareMasks(
 AssistImage image, const data::SampleGeometry& geometry, std::span<const AssistInstance> masks, AssistLease custody, std::size_t maximum_runs) {
 return Prepare(std::move(image), geometry, masks, std::move(custody), false, std::min(maximum_mask_runs, maximum_runs)).masks;
}
TrainingSampleImage::Read TrainingSampleImage::Prepare(
 AssistImage image, const data::SampleGeometry& geometry, std::span<const AssistInstance> masks, AssistLease custody, bool rgb, std::size_t maximum_runs) {
 auto& s = *impl_;
 std::optional<common::system::ScopedExecutionPolicy> placement;
 if (s.policy) placement.emplace(*s.policy);
 return s.Bound([&] {
  const auto key = std::tuple{geometry.source, geometry.target, geometry.mode};
  if (s.geometry != key) {
   s.ReleaseWorkspace();
   s.geometry = key;
  }
  s.Open();
  const auto plane = detail::plane(image, s.context.device());
  if (geometry.source != VisualExtent{unsigned(plane.width), unsigned(plane.height)}) throw std::invalid_argument("Training crop differs from image");
  const auto t = geometry.target;
  const auto g = geometry.content;
  common::io::validate_png_extent(t.width, t.height, 3, 0, "training sample");
  const auto pixels = std::size_t(t.width) * t.height, bytes = pixels * 3;
  const auto from = geometry.source;
  const auto canvas = sample_canvas(geometry);
  const detail::CompactMaskRead compact(canvas);
  const auto native = reinterpret_cast<cudaStream_t>(s.stream->native_handle());
  Read result;
  if (rgb) {
   s.target.Reserve(bytes);
   if (!s.pinned) s.pinned = s.NewPinned();
   s.pinned->ensure_bytes(bytes);
   result.rgb = {static_cast<const std::uint8_t*>(s.pinned->data()), bytes};
  }
  result.masks.reserve(masks.size());
  const bool shrink = rgb && shrink_only(geometry);
  if (shrink) {
   if (!s.scale) s.scale.emplace(s.context, s.retirement);
   s.converted.Reserve(std::size_t(from.width) * from.height * 3);
  }
  s.pixels = std::move(image.custody);
  s.masks = std::move(custody);
  try {
   if (image.ready_event) s.stream->AwaitEvent(image.ready_event);
   if (shrink) {
    ensure_cuda_ok(detail::pack_training_rgb(plane, {from.width, from.height, {0, 0, from.width, from.height}}, s.converted.bytes, native), "pack perceptual training source");
    const auto pitch = std::size_t(t.width) * 3;
    const auto offset = pitch * g.offset_y + std::size_t(g.offset_x) * 3;
    if (g.resized_width != t.width || g.resized_height != t.height) ensure_cuda_ok(cudaMemsetAsync(s.target.bytes, 0, bytes, native), "clear training letterbox");
    s.scale->downscale({s.converted.bytes, {from.width, from.height, std::size_t(from.width) * 3, 0, s.converted.size}},
     {s.target.bytes + offset, {g.resized_width, g.resized_height, pitch, 0, bytes - offset}}, native, impl_, impl_);
   } else if (rgb)
    ensure_cuda_ok(detail::pack_training_rgb(plane, canvas, s.target.bytes, native), "prepare clean training RGB");
   if (rgb) ensure_cuda_ok(cudaMemcpyAsync(s.pinned->data(), s.target.bytes, bytes, cudaMemcpyDeviceToHost, native), "download clean training RGB");
   std::size_t total_runs{};
   for (const auto& instance : masks) {
    auto& runs = result.masks.emplace_back();
    if (!instance.mask) continue;
    if (!s.masks) throw std::invalid_argument("Training mask custody is missing");
    const auto mask = detail::candidate(instance, from);
    s.words.Reserve(compact.bytes());
    if (!s.compact) s.compact = s.NewPinned();
    s.compact->ensure_bytes(compact.bytes());
    const auto remaining = std::min<std::size_t>(UINT16_MAX, maximum_runs - total_runs);
    runs = compact.Read(mask, from.width, from.height, native, [&] { s.stream->Synchronize(); }, s.words.bytes, s.compact->data(), remaining, "Training");
    total_runs += runs->size();
   }
   s.stream->Synchronize();
   if (shrink) s.scale->finish();
  } catch (...) {
   const auto failure = std::current_exception();
   if (!s.stream->Settle().completion_reached) {
    s.Seal();
   } else {
    s.pixels = {};
    s.masks = {};
    if (shrink) s.scale->finish();
   }
   std::rethrow_exception(failure);
  }
  s.pixels = {};
  s.masks = {};
  return result;
 });
}
}  // namespace mmltk::backend::imaging::raster
