#include "live_analysis_product.h"
#include "live_analysis_measurement.h"
#include "src/common/system/time_utils.h"
#include "detail/analysis_frame.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <algorithm>
#include <array>
#include "src/backend/imaging/raster/mask_logits.h"
#include "src/frameworks/gpu/cuda/cuda_device_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <cstring>
#include <limits>
#include <meta>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
namespace mmltk::backend::media::live {
imaging::raster::AssistInstance LiveAnalysisRegion::Instance(std::size_t i) const {
 namespace raster = imaging::raster;
 if (i >= count) throw std::out_of_range("Live candidate index is unavailable");
 const auto& region = *this;
 raster::AssistInstance item{.box = region.boxes_xyxy[i]};
 const auto& r = region.source_region;
 for (auto axis : {0, 2}) {
  item.box[axis] += static_cast<float>(r.x);
  item.box[axis + 1] += static_cast<float>(r.y);
 }
 if (region.masks_available) {
  const auto& mask = region.masks.plane;
  item.mask_bytes = mask.shape.bytes(mask.element_type, 1);
  item.mask = reinterpret_cast<const void*>(mask.address + i * item.mask_bytes);
  item.mask_extent = {mask.shape.extents[2], mask.shape.extents[1]};
  item.placement = {r.x, r.y, r.width, r.height};
  using E = ml::runtime::AnalysisElementType;
  item.format = mask.element_type == E::Uint8 ? raster::AssistMaskFormat::Binary8 : mask.element_type == E::Float16 ? raster::AssistMaskFormat::Logits16 : raster::AssistMaskFormat::Logits32;
 }
 return item;
}
namespace runtime = mmltk::backend::ml::runtime;
namespace {
// Extents are bounded by the admitted frame, region and candidate capacities.
constexpr std::size_t kMaximumBytes = std::numeric_limits<std::size_t>::max() - 7U;
// Rendering uses signed candidate indexing.
constexpr std::size_t kMaximumValues = std::numeric_limits<std::int32_t>::max();
struct PinnedPages final {
 std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> pages;
 std::shared_ptr<bool> settled;
 ~PinnedPages() {
  if (pages && *settled) static_cast<void>(pages->ReleaseSettled());
  // Unproved reads use PinnedHostBuffer's checked retirement, preserving pages
  // on failed physical settlement. Normal completion never synchronizes a context.
 }
};
std::shared_ptr<void> allocate_pages(std::size_t bytes, LiveCandidateProduct::Storage storage, const std::shared_ptr<bool>& settled) {
 if (storage == LiveCandidateProduct::Storage::Host) return {::operator new(bytes), [](void* address) { ::operator delete(address); }};
 auto owner = std::make_shared<PinnedPages>();
 owner->settled = settled;
 owner->pages = mmltk::frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
 if (!owner->pages->try_ensure_bytes(bytes)) throw std::bad_alloc{};
 return {owner, owner->pages->data()};
}
cudaError_t copy_device(void* destination, const void* source, std::size_t bytes, std::uintptr_t stream) noexcept {
 return cudaMemcpyAsync(destination, source, bytes, cudaMemcpyDeviceToHost, reinterpret_cast<cudaStream_t>(stream));
}
template <class T>
struct IsSpan : std::false_type {};
template <class T, std::size_t N>
struct IsSpan<std::span<T, N>> : std::true_type {};
// Structural projection applies only to the immutable host value view. Storage,
// copy submission, and publication remain explicit ordinary owner operations.
template <class Visitor>
void visit_spans(LiveAnalysisRegion& region, Visitor&& visitor) {
 template for (constexpr auto member : std::define_static_array(std::meta::nonstatic_data_members_of(^^LiveAnalysisRegion, std::meta::access_context::current()))) {
  if constexpr (IsSpan<typename[:std::meta::type_of(member):]>::value) visitor(region.[:member:]);
 }
}
consteval std::meta::info host_plane(std::meta::info source) {
 for (const auto member : std::meta::nonstatic_data_members_of(^^LiveAnalysisRegion, std::meta::access_context::current()))
  if (std::meta::identifier_of(member) == std::meta::identifier_of(source)) return member;
 throw "analysis plane requires a corresponding retained Live view";
}
}  // namespace
bool LiveMaskRead::contains(unsigned x, unsigned y, unsigned source_width, unsigned source_height) const noexcept {
 if (!data || x >= source_width || y >= source_height) return false;
 if (type != runtime::AnalysisElementType::Uint8) return imaging::raster::MaskLogits{data, width, height, type == runtime::AnalysisElementType::Float16}.contains(0, x, y, source_width, source_height);
 return width == source_width && height == source_height && static_cast<const std::uint8_t*>(data)[std::size_t(y) * width + x] != 0;
}
namespace {
const void* read_device_mask(int device, const void* source, std::size_t bytes, std::unique_ptr<frameworks::gpu::PinnedHostBuffer>& scratch) {
 // Repeated restoration failure must take the visual worker failure route,
 // even when a recoverable allocation refusal occurred first.
 cudaError_t device_failure = cudaSuccess;
 frameworks::gpu::CudaDeviceScope scope(frameworks::gpu::CudaDeviceOwner{device, &device_failure, [](void* context, cudaError_t status) noexcept { *static_cast<cudaError_t*>(context) = status; }});
 try {
  frameworks::gpu::ensure_cuda_ok(scope.status(), "select retained Live mask device");
  if (!scratch) scratch = frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
  if (!scratch->try_ensure_settled_bytes(bytes)) throw std::bad_alloc{};
  frameworks::gpu::ensure_cuda_ok(cudaMemcpy(scratch->data(), source, bytes, cudaMemcpyDeviceToHost), "read retained Live mask");
 } catch (...) {
  frameworks::gpu::ensure_cuda_ok(scope.Finalize(), "restore retained Live mask device");
  frameworks::gpu::ensure_cuda_ok(device_failure, "retained Live mask lost device custody");
  throw;
 }
 frameworks::gpu::ensure_cuda_ok(scope.Finalize(), "restore retained Live mask device");
 return scratch->data();
}
}  // namespace
LiveMaskRead LiveRetainedMasks::Read(std::size_t instance, std::unique_ptr<frameworks::gpu::PinnedHostBuffer>& scratch) const {
 if (instance >= count || !storage.custody) return {};
 const auto w = plane.shape.extents[2], h = plane.shape.extents[1];
 const auto bytes = plane.shape.bytes(plane.element_type, 1);
 if (plane.shape.rank != 3 || instance >= plane.shape.extents[0] || !plane.covers(runtime::AnalysisDeviceBuffer::describe(plane.shape, plane.element_type)))
  throw std::invalid_argument("Live retained mask exceeds its plane");
 const auto* source = reinterpret_cast<const void*>(plane.address + instance * bytes);
 const auto read = storage.read ? storage.read : read_device_mask;
 return {read(storage.device, source, bytes, scratch), w, h, plane.element_type};
}
LiveRetainedMasks LiveRetainedMasks::Binary(const imaging::raster::AssistRefinement& mask, std::shared_ptr<const void> custody, int device) {
 return {
  {.address = reinterpret_cast<std::uintptr_t>(mask.mask),
   .capacity_bytes = mask.mask_bytes,
   .shape = {.rank = 3, .extents = {1, mask.area.height, mask.area.width}},
   .element_type = runtime::AnalysisElementType::Uint8},
  {std::move(custody), device}, 1
 };
}
struct LiveCandidateProduct::Impl final {
 struct Transfer {
  const void* source;
  std::size_t offset, bytes;
  std::size_t slot = performance::AnalysisReadbackTotals::slot(^^runtime::AnalysisAnnotationStorage::count);
  void* view = nullptr;
  void (*materialize)(void*, void*, std::size_t) noexcept = nullptr;
 };
 struct Region {
  LiveAnalysisRegion view;
  std::size_t capacity, count_offset;
 };
 explicit Impl(Storage kind, Allocate allocator) : storage(kind), allocate(allocator) {
  plans.reserve(runtime::kMaximumAnalysisRegions * 8U);
  building.reserve(runtime::kMaximumAnalysisRegions);
  views.reserve(runtime::kMaximumAnalysisRegions);
 }
 Storage storage;
 Allocate allocate;
 std::shared_ptr<bool> settled = std::make_shared<bool>(true);
 std::shared_ptr<void> pages;
 std::size_t capacity = 0, used = 0;
 LiveFrameId frame{};
 bool ready = false, analyzed = false, prepared = false, submitted = false;
 std::vector<Transfer> plans;
 std::vector<Region> building;
 std::vector<LiveAnalysisRegion> views;
 std::size_t reserve(std::size_t bytes) {
  const auto offset = (used + 7U) & ~std::size_t{7U};
  if (offset > kMaximumBytes || bytes > kMaximumBytes - offset) throw std::invalid_argument("Live analysis payload exceeds bounded storage");
  used = offset + bytes;
  return offset;
 }
 std::shared_ptr<void> allocate_memory(std::size_t bytes) { return allocate ? allocate(bytes, storage) : allocate_pages(bytes, storage, settled); }
 void ensure() {
  if (used <= capacity) return;
  auto replacement = allocate_memory(used);
  if (!replacement) throw std::bad_alloc{};
  pages = std::move(replacement);
  capacity = used;
 }
 template <class T>
 void plane(const runtime::AnalysisDeviceBuffer& source, std::span<const T>& destination, std::size_t rows, std::size_t slot) {
  const auto bytes = source.shape.bytes(source.element_type, rows);
  const auto offset = reserve(bytes);
  plans.push_back({reinterpret_cast<const void*>(source.address), offset, bytes, slot, &destination, [](void* view, void* address, std::size_t size) noexcept {
   *static_cast<std::span<const T>*>(view) = {static_cast<const T*>(address), size / sizeof(T)};
  }});
 }
 void materialize() {
  for (const auto& plan : plans)
   if (plan.materialize) plan.materialize(plan.view, static_cast<std::byte*>(pages.get()) + plan.offset, plan.bytes);
 }
};
LiveCandidateProduct::LiveCandidateProduct(Storage storage, Allocate allocation) : impl_(std::make_unique<Impl>(storage, allocation)) {}
LiveCandidateProduct::~LiveCandidateProduct() = default;
void LiveCandidateProduct::Reset(LiveFrameId frame) noexcept {
 impl_->frame = frame;
 impl_->ready = frame.valid();
 impl_->analyzed = false;
 impl_->prepared = impl_->submitted = false;
 impl_->used = 0;
 impl_->plans.clear();
 impl_->building.clear();
 impl_->views.clear();
}
void LiveCandidateProduct::ReserveReadback(const runtime::AnalysisAnnotationStorage& output) { ReserveReadback(std::span{&output, 1}); }
void LiveCandidateProduct::ReserveReadback(std::span<const runtime::AnalysisAnnotationStorage> outputs) {
 if (!*impl_->settled) throw std::logic_error("Live analysis readback still has physical custody");
 Reset();
 for (const auto& output : outputs) {
  impl_->reserve(sizeof(std::int64_t));
  runtime::visit_analysis_planes(output, [&]<std::meta::info>(runtime::AnalysisPlaneRule rule, const runtime::AnalysisDeviceBuffer& plane) {
   if (rule.head != runtime::AnalysisPlaneHead::Masks && plane.capacity_bytes) impl_->reserve(plane.capacity_bytes);
  });
 }
 impl_->ensure();
}
void LiveCandidateProduct::PrepareDevice(LiveFrameId frame, std::uint32_t width, std::uint32_t height, std::span<const runtime::AnalysisAnnotationStorage> source, LiveMaskStorage mask_storage) {
 if (!*impl_->settled) throw std::logic_error("Live analysis readback still has physical custody");
 Reset(frame);
 impl_->ready = false;
 if (!frame.valid() || !width || !height || source.size() > runtime::kMaximumAnalysisRegions) throw std::invalid_argument("Live analysis frame/region bounds differ");
 for (const auto& annotation : source) {
  const auto& region = annotation.source_region;
  if (!region.valid() || region.width > width || region.height > height || region.x > width - region.width || region.y > height - region.height || annotation.value_capacity > kMaximumValues ||
      !annotation.count.valid(annotation.value_capacity) || !annotation.valid_planes(runtime::AnalysisPlaneUse::Initialized))
   throw std::invalid_argument("Live analysis source region/count/capacity differs");
  const auto capacity = annotation.count.pending() ? annotation.value_capacity : annotation.count.value();
  impl_->building.push_back(
   {{.source_region = region,
     .class_domain = annotation.class_domain,
     .class_catalog = annotation.class_catalog,
     .keypoint_capacity = annotation.keypoint_capacity,
     .masks_available = annotation.masks_available,
     .keypoints_available = annotation.keypoints_available},
    capacity, impl_->reserve(sizeof(std::int64_t))});
  auto& destination = impl_->building.back();
  if (annotation.count.pending()) {
   if (!annotation.count.device_view()) throw std::invalid_argument("Live pending count lacks device storage");
   impl_->plans.push_back({annotation.count.device_view(), destination.count_offset, sizeof(std::int64_t)});
  }
  if (annotation.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground && annotation.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::RawOutputSlot)
   throw std::invalid_argument("Live analysis class reference domain differs");
  if (annotation.keypoints_available && (!annotation.keypoint_capacity || !annotation.class_catalog || !annotation.class_catalog->has_keypoints() ||
                                         annotation.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground))
   throw std::invalid_argument("Live joints require their named schema");
  if (annotation.value_capacity) {
   runtime::visit_analysis_planes(annotation, [&]<std::meta::info Member>(runtime::AnalysisPlaneRule, const runtime::AnalysisDeviceBuffer& plane) {
    constexpr auto target = host_plane(Member);
    constexpr auto head = runtime::analysis_plane_rule<Member>.head;
    if constexpr (head == runtime::AnalysisPlaneHead::Masks) {
     if (annotation.masks_available) {
      if (!mask_storage.custody) throw std::invalid_argument("Live mask storage has no retained custody");
      destination.view.[:target:] = {plane, mask_storage};
     }
    } else {
     if constexpr (head == runtime::AnalysisPlaneHead::Proposals)
      if (!annotation.proposals_available) return;
     if constexpr (head == runtime::AnalysisPlaneHead::Keypoints)
      if (!annotation.keypoints_available) return;
     impl_->plane(plane, destination.view.[:target:], capacity, performance::AnalysisReadbackTotals::slot(Member));
    }
   });
  }
 }
 impl_->ensure();
 impl_->materialize();
 for (std::size_t index = 0; index < source.size(); ++index)
  if (!source[index].count.pending()) {
   const auto count = static_cast<std::int64_t>(source[index].count.value());
   std::memcpy(static_cast<std::byte*>(impl_->pages.get()) + impl_->building[index].count_offset, &count, sizeof(count));
  }
 impl_->analyzed = !source.empty();
 impl_->prepared = true;
}
LiveCandidateProduct::CopySubmission LiveCandidateProduct::EnqueueDeviceCopy(std::uintptr_t stream, DeviceCopy copy, performance::AnalysisReadbackTotals* observation) noexcept {
 if (!stream || !impl_->prepared || impl_->submitted) return {cudaErrorInvalidValue, false};
 impl_->prepared = false;
 if (!copy && impl_->plans.size() > 1) {
  // Every plane has a distinct pinned destination and immutable device source.
  // The batch observes the same producer stream and completion fence.
  constexpr auto capacity = runtime::kMaximumAnalysisRegions * performance::AnalysisReadbackTotals::members.size();
  std::array<void*, capacity> destinations;
  std::array<const void*, capacity> sources;
  std::array<std::size_t, capacity> sizes;
  std::size_t count = 0;
  for (const auto& transfer : impl_->plans) {
   if (!transfer.bytes) continue;
   destinations[count] = static_cast<std::byte*>(impl_->pages.get()) + transfer.offset;
   sources[count] = transfer.source;
   sizes[count++] = transfer.bytes;
  }
  if (count) {
   *impl_->settled = false;
   cudaMemcpyAttributes attributes{};
   attributes.srcAccessOrder = cudaMemcpySrcAccessOrderStream;
   std::size_t attribute_index = 0;
   const auto start = observation ? common::system::steady_clock_now_ns() : 0;
   const auto status = cudaMemcpyBatchAsync(destinations.data(), sources.data(), sizes.data(), count, &attributes, &attribute_index, 1, reinterpret_cast<cudaStream_t>(stream));
   if (observation) {
    const auto elapsed = common::system::steady_clock_now_ns() - start;
    // Attribute the shared submission time across the participating planes
    // so summing the existing per-plane counters yields actual batch time.
    auto remainder = elapsed % count;
    for (const auto& transfer : impl_->plans) {
     if (!transfer.bytes) continue;
     const auto share = elapsed / count + (remainder ? 1 : 0);
     if (remainder) --remainder;
     observation->record(transfer.slot, transfer.bytes, share, status == cudaSuccess);
    }
   }
   if (status != cudaSuccess) return {status, true};
  }
  impl_->submitted = true;
  return {cudaSuccess, !*impl_->settled};
 }
 if (!copy) copy = copy_device;
 for (const auto& transfer : impl_->plans)
  if (transfer.bytes) {
   *impl_->settled = false;
   const auto start = observation ? common::system::steady_clock_now_ns() : 0;
   const auto status = copy(static_cast<std::byte*>(impl_->pages.get()) + transfer.offset, transfer.source, transfer.bytes, stream);
   if (observation) {
    const auto end = common::system::steady_clock_now_ns();
    observation->record(transfer.slot, transfer.bytes, end >= start ? end - start : 0, status == cudaSuccess);
   }
   if (status != cudaSuccess) return {status, true};
  }
 impl_->submitted = true;
 return {cudaSuccess, !*impl_->settled};
}
void LiveCandidateProduct::CompleteDeviceCopy() {
 if (!impl_->submitted) throw std::logic_error("Live analysis product has no submitted readback");
 impl_->submitted = false;
 SettleDeviceCopy();
 impl_->views.clear();
 for (auto& region : impl_->building) {
  std::int64_t count = 0;
  std::memcpy(&count, static_cast<const std::byte*>(impl_->pages.get()) + region.count_offset, sizeof(count));
  if (count < 0 || static_cast<std::size_t>(count) > region.capacity) throw std::invalid_argument("Live completed analysis count exceeds capacity");
  auto& view = region.view;
  visit_spans(view, [&](auto& span) { span = span.first(region.capacity ? span.size() / region.capacity * static_cast<std::size_t>(count) : 0U); });
  view.count = static_cast<std::size_t>(count);
  if (view.count)
   view.masks.count = view.count;
  else
   view.masks = {};
  for (std::size_t index = 0; index < view.count; ++index) {
   const auto label = view.class_references[index];
   if (view.class_domain == mmltk::backend::data::catalog::ClassReferenceDomain::Foreground && (!view.class_catalog || label < 0 || static_cast<std::size_t>(label) >= view.class_catalog->size()))
    throw std::invalid_argument("Live completed class reference exceeds its catalog");
   if (view.keypoints_available && (view.keypoint_counts[index] < 0 || static_cast<std::uint32_t>(view.keypoint_counts[index]) > view.keypoint_capacity ||
                                    static_cast<std::size_t>(view.keypoint_counts[index]) != view.class_catalog->keypoints(label).names.size()))
    throw std::invalid_argument("Live completed joint count disagrees with its schema");
  }
  impl_->views.push_back(std::move(view));
 }
 impl_->building.clear();
 impl_->plans.clear();
 impl_->ready = true;
}
void LiveCandidateProduct::SettleDeviceCopy() noexcept { *impl_->settled = true; }
void LiveCandidateProduct::CopyFrom(const LiveCandidateProduct& source) {
 if (!*impl_->settled) throw std::logic_error("Live analysis readback still has physical custody");
 if (this == &source) throw std::invalid_argument("Live semantic copy requires independent storage");
 if (!source.ready()) throw std::invalid_argument("Live semantic source has not completed");
 // Finish fallible growth before replacing any published values or taking mask custody.
 const auto used = source.impl_->used;
 std::shared_ptr<void> replacement = impl_->pages;
 if (used > impl_->capacity) {
  replacement = impl_->allocate_memory(used);
  if (!replacement) throw std::bad_alloc{};
 }
 if (used) std::memcpy(replacement.get(), source.impl_->pages.get(), used);
 const auto old_base = reinterpret_cast<std::uintptr_t>(source.impl_->pages.get()), new_base = reinterpret_cast<std::uintptr_t>(replacement.get());
 // Both view arrays reserve the admitted maximum number of regions at construction.
 impl_->views.assign(source.impl_->views.begin(), source.impl_->views.end());
 for (auto& view : impl_->views)
  visit_spans(view, [&](auto& span) {
   using Element = typename std::remove_reference_t<decltype(span)>::element_type;
   if (span.data()) span = {reinterpret_cast<Element*>(new_base + (reinterpret_cast<std::uintptr_t>(span.data()) - old_base)), span.size()};
  });
 impl_->building.clear();
 impl_->plans.clear();
 impl_->prepared = impl_->submitted = false;
 impl_->frame = source.frame();
 impl_->ready = true;
 impl_->pages = std::move(replacement);
 impl_->capacity = std::max(impl_->capacity, used);
 impl_->used = used;
 impl_->analyzed = source.analyzed();
}
LiveFrameId LiveCandidateProduct::frame() const noexcept { return impl_->frame; }
bool LiveCandidateProduct::ready() const noexcept { return impl_->ready; }
bool LiveCandidateProduct::analyzed() const noexcept { return impl_->ready && impl_->analyzed; }
std::span<const LiveAnalysisRegion> LiveCandidateProduct::regions() const noexcept { return impl_->ready ? std::span<const LiveAnalysisRegion>(impl_->views) : std::span<const LiveAnalysisRegion>{}; }
std::size_t LiveCandidateProduct::capacity_bytes() const noexcept { return impl_->capacity; }
void LiveAnalysisProduct::Reset(LiveFrameId frame) noexcept {
 owned_.Reset(frame);
 values_ = &owned_;
 rendering_.reset();
}
void LiveAnalysisProduct::CopyFrom(const LiveAnalysisProduct& source) {
 if (&source == this) throw std::invalid_argument("Live receiver requires independent storage");
 if (source.rendering_ && source.completion() && source.values_ == source.completion()->candidates().get()) {
  Bind(source.rendering_);
  return;
 }
 owned_.CopyFrom(*source.values_);
 values_ = &owned_;
 rendering_ = source.completion() ? source.rendering_ : nullptr;
}
void LiveAnalysisProduct::Bind(std::shared_ptr<const LiveAnalyzedInput> input) {
 if (!input || !input->HasFinalDecisions()) throw std::invalid_argument("Live rendered analysis requires final decisions for its exact frame");
 owned_.Reset();
 values_ = input->completion->candidates().get();
 rendering_ = std::move(input);
}
const std::shared_ptr<const LiveDetectionCompletion>& LiveAnalysisProduct::completion() const noexcept {
 static const std::shared_ptr<const LiveDetectionCompletion> empty;
 return rendering_ ? rendering_->completion : empty;
}
const std::shared_ptr<const LiveFrameDecisions>& LiveAnalysisProduct::decisions() const noexcept {
 static const std::shared_ptr<const LiveFrameDecisions> empty;
 return rendering_ ? rendering_->decisions : empty;
}
}  // namespace mmltk::backend::media::live
