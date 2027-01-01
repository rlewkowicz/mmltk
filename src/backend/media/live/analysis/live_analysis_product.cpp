#include "live_analysis_product.h"
#include "decision/live_class_routing.h"
#include "backend/imaging/raster/class_palette.h"
#include "decision/live_detection_completion.h"
#include "live_analysis_measurement.h"
#include "common/system/time_utils.h"
#include "analysis_copy_batch.h"
#include "analysis_frame.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <algorithm>
#include <array>
#include "backend/imaging/raster/mask_logits.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <cstring>
#include <limits>
#include <meta>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace mmltk::backend::media::live {
imaging::raster::AssistInstance LiveAnalysisRegion::Instance(std::size_t i) const {
  /// Provides raster assist types for projecting one candidate and its mask.
  namespace raster = imaging::raster;
  if (i >= count)
    throw std::out_of_range("Live candidate index is unavailable");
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
    /// Selects the mask format from the analysis plane's scalar type.
    using E = ml::runtime::AnalysisElementType;
    item.format = mask.element_type == E::Uint8     ? raster::AssistMaskFormat::Binary8
                  : mask.element_type == E::Float16 ? raster::AssistMaskFormat::Logits16
                                                    : raster::AssistMaskFormat::Logits32;
  }
  return item;
}
/// Identifies the detector storage and catalog contracts used by Live.
namespace runtime = mmltk::backend::ml::runtime;

namespace {
/// Leaves room to round each byte offset up to eight-byte alignment.
constexpr std::size_t kMaximumBytes = std::numeric_limits<std::size_t>::max() - 7U;
/// Bounds candidate capacity to the signed 32-bit indices used for drawing.
constexpr std::size_t kMaximumValues = std::numeric_limits<std::int32_t>::max();

/// Couples pinned host storage to proof of physical copy completion.
struct PinnedPages final {
  /// Owns the allocation receiving the compact device readback.
  std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> pages;
  /// Shares the transfer owner's indication that physical access has ended.
  std::shared_ptr<bool> settled;

  /// Release settled pages directly and leave uncertain reads to checked retirement that preserves
  /// storage on failure.
  ~PinnedPages() {
    if (pages && *settled)
      static_cast<void>(pages->ReleaseSettled());
    // Unproved reads use PinnedHostBuffer's checked retirement, preserving pages
    // on failed physical settlement. Normal completion never synchronizes a context.
  }
};

/// Allocate ordinary or device-associated pinned pages and throw if the requested capacity cannot
/// be obtained.
std::shared_ptr<void> allocate_pages(std::size_t bytes, LiveCandidateProduct::Storage storage,
                                     const std::shared_ptr<bool>& settled) {
  if (storage == LiveCandidateProduct::Storage::Host)
    return {::operator new(bytes), [](void* address) { ::operator delete(address); }};
  auto owner = std::make_shared<PinnedPages>();
  owner->settled = settled;
  owner->pages = mmltk::frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
  if (!owner->pages->try_ensure_bytes(bytes))
    throw std::bad_alloc{};
  return {owner, owner->pages->data()};
}

/// Queue a device-to-host byte range on the supplied stream and return the CUDA status.
cudaError_t copy_device(void* destination, const void* source, std::size_t bytes,
                        std::uintptr_t stream) noexcept {
  return cudaMemcpyAsync(destination, source, bytes, cudaMemcpyDeviceToHost,
                         reinterpret_cast<cudaStream_t>(stream));
}

/// Visit only compact host spans when trimming or rebasing a region's candidate rows.
template <class Visitor>
void visit_spans(LiveAnalysisRegion& region, Visitor&& visitor) {
  detail::visit_live_planes([&]<auto binding>() {
    if constexpr (binding.compact)
      visitor(region.[:binding.host:]);
  });
}

/// Bounds batch entries across the maximum region count including each optional device counter.
constexpr auto kMaximumTransfers =
    runtime::kMaximumAnalysisRegions * detail::kLiveAnalysisPlanes.compact_transfers;
}  // namespace

bool LiveMaskRead::contains(unsigned x, unsigned y, unsigned source_width,
                            unsigned source_height) const noexcept {
  if (!data || x >= source_width || y >= source_height)
    return false;
  if (type != runtime::AnalysisElementType::Uint8)
    return imaging::raster::MaskLogits{data, width, height,
                                       type == runtime::AnalysisElementType::Float16}
        .contains(0, x, y, source_width, source_height);
  return width == source_width && height == source_height &&
         static_cast<const std::uint8_t*>(data)[std::size_t(y) * width + x] != 0;
}

namespace {
/// Copy a mask into reusable pinned scratch and propagate device restoration failure even after
/// allocation refusal.
const void* read_device_mask(int device, const void* source, std::size_t bytes,
                             std::unique_ptr<frameworks::gpu::PinnedHostBuffer>& scratch) {
  // Repeated restoration failure must take the visual worker failure route,
  // even when a recoverable allocation refusal occurred first.
  cudaError_t device_failure = cudaSuccess;
  frameworks::gpu::CudaDeviceScope scope(frameworks::gpu::CudaDeviceOwner{
    device, &device_failure, [](void* context, cudaError_t status) noexcept {
      *static_cast<cudaError_t*>(context) = status;
    }});
  try {
    frameworks::gpu::ensure_cuda_ok(scope.status(), "select retained Live mask device");
    if (!scratch)
      scratch = frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
    if (!scratch->try_ensure_settled_bytes(bytes))
      throw std::bad_alloc{};
    frameworks::gpu::ensure_cuda_ok(
        cudaMemcpy(scratch->data(), source, bytes, cudaMemcpyDeviceToHost),
        "read retained Live mask");
  } catch (...) {
    frameworks::gpu::ensure_cuda_ok(scope.Finalize(), "restore retained Live mask device");
    frameworks::gpu::ensure_cuda_ok(device_failure, "retained Live mask lost device custody");
    throw;
  }
  frameworks::gpu::ensure_cuda_ok(scope.Finalize(), "restore retained Live mask device");
  return scratch->data();
}
}  // namespace

LiveMaskRead LiveRetainedMasks::Read(
    std::size_t instance, std::unique_ptr<frameworks::gpu::PinnedHostBuffer>& scratch) const {
  if (instance >= count || !storage.custody)
    return {};
  const auto w = plane.shape.extents[2], h = plane.shape.extents[1];
  const auto bytes = plane.shape.bytes(plane.element_type, 1);
  if (plane.shape.rank != 3 || instance >= plane.shape.extents[0] ||
      !plane.covers(runtime::AnalysisDeviceBuffer::describe(plane.shape, plane.element_type)))
    throw std::invalid_argument("Live retained mask exceeds its plane");
  const auto* source = reinterpret_cast<const void*>(plane.address + instance * bytes);
  const auto read = storage.read ? storage.read : read_device_mask;
  return {read(storage.device, source, bytes, scratch), w, h, plane.element_type};
}

LiveRetainedMasks LiveRetainedMasks::Binary(const imaging::raster::AssistRefinement& mask,
                                            std::shared_ptr<const void> custody, int device) {
  return {{.address = reinterpret_cast<std::uintptr_t>(mask.mask),
           .capacity_bytes = mask.mask_bytes,
           .shape = {.rank = 3, .extents = {1, mask.area.height, mask.area.width}},
           .element_type = runtime::AnalysisElementType::Uint8},
          {std::move(custody), device},
          1};
}

/// Manages reusable host pages, readback plans and the transition to immutable candidate views.
struct LiveCandidateProduct::Impl final {
  /// Describes a device byte range and its assigned location in the compact host allocation.
  struct Transfer {
    /// Borrows the device data until the readback stream settles.
    const void* source;
    /// Locates the destination in bytes from the start of the host pages.
    std::size_t offset;
    /// Sizes the transfer independently of any eventual trimming to the survivor count.
    std::size_t bytes;
    /// Attributes bytes and submission time to the measured plane or count.
    std::size_t slot =
        performance::AnalysisReadbackTotals::slot(^^runtime::AnalysisAnnotationStorage::count);
    /// Points to the span awaiting binding or remains null for a scalar count.
    void* view = nullptr;
    /// Builds the typed destination span once allocation has fixed its base address.
    void (*materialize)(void*, void*, std::size_t) noexcept = nullptr;
  };

  /// Holds one unpublished crop while validating its count, catalog and routing.
  struct Region {
    /// Accumulates the region metadata and borrowed compact plane spans.
    LiveAnalysisRegion view;
    /// Bounds the accepted count by the planned number of rows.
    std::size_t capacity;
    /// Locates the signed 64-bit survivor count in the host allocation by byte offset.
    std::size_t count_offset;
    /// Allows class remapping on the owned page before publication.
    std::span<std::int32_t> labels{};
    /// Receives display colors recomputed for routed foreground labels.
    std::span<std::array<std::uint8_t, 3>> colors{};
    /// Defers a class or joint schema rejection until the owning slot is known.
    const char* invalid{};

    /// Select writable staging for labels and colors and otherwise bind the region's host span
    /// directly.
    template <std::meta::info Target>
    auto& host_span() {
      if constexpr (Target == ^^LiveAnalysisRegion::class_references)
        return labels;
      else if constexpr (Target == ^^LiveAnalysisRegion::colors_rgb)
        return colors;
      else
        return view.[:Target:];
    }
  };

  /// Reserve enough transfer records and stable view slots for every admitted region.
  explicit Impl(Storage kind, Allocate allocator) : storage(kind), allocate(allocator) {
    plans.reserve(kMaximumTransfers);
    building.reserve(runtime::kMaximumAnalysisRegions);
    views.reserve(runtime::kMaximumAnalysisRegions);
  }

  /// Chooses pageable or pinned memory for the compact readback.
  Storage storage;
  /// Optionally replaces the default page allocation routine.
  Allocate allocate;
  /// Prevents reallocation or reuse while submitted device reads may still be active.
  std::shared_ptr<bool> settled = std::make_shared<bool>(true);
  /// Owns the compact byte ranges borrowed by all host views.
  std::shared_ptr<void> pages;
  /// Tracks reusable page capacity in bytes across frames.
  std::size_t capacity = 0;
  /// Counts planned host bytes including alignment padding.
  std::size_t used = 0;
  /// Identifies the frame being staged or already published.
  LiveFrameId frame{};
  /// Retains routing and expected class meaning through settlement.
  Admission admission{};
  /// Permits access to region views after publication or reset to a valid empty frame.
  bool ready = false;
  /// Distinguishes a nonempty submitted region set from a raw frame.
  bool analyzed = false;
  /// Allows one enqueue of the currently built readback plan.
  bool prepared = false;
  /// Permits completion only after a successful copy submission.
  bool submitted = false;
  /// Orders count and compact plane transfers across all crops.
  std::vector<Transfer> plans;
  /// Keeps unfinished views private until sibling failures have been resolved.
  std::vector<Region> building;
  /// Exposes only settled, trimmed regions in source order.
  std::vector<LiveAnalysisRegion> views;

  /// Reserve an eight-byte-aligned slice and reject unrepresentable offsets or lengths.
  std::size_t reserve(std::size_t bytes) {
    const auto offset = (used + 7U) & ~std::size_t{7U};
    if (offset > kMaximumBytes || bytes > kMaximumBytes - offset)
      throw std::invalid_argument("Live analysis payload exceeds bounded storage");
    used = offset + bytes;
    return offset;
  }

  /// Obtain a page owner through the configured allocator or the default storage policy.
  std::shared_ptr<void> allocate_memory(std::size_t bytes) {
    return allocate ? allocate(bytes, storage) : allocate_pages(bytes, storage, settled);
  }

  /// Grow the allocation only when needed and reject an empty replacement.
  void ensure() {
    if (used <= capacity)
      return;
    auto replacement = allocate_memory(used);
    if (!replacement)
      throw std::bad_alloc{};
    pages = std::move(replacement);
    capacity = used;
  }

  /// Schedule a typed row prefix and defer span binding until storage growth is complete.
  template <class T>
  void plane(const runtime::AnalysisDeviceBuffer& source, std::span<T>& destination,
             std::size_t rows, std::size_t slot) {
    const auto bytes = source.shape.bytes(source.element_type, rows);
    const auto offset = reserve(bytes);
    plans.push_back({reinterpret_cast<const void*>(source.address), offset, bytes, slot,
                     &destination, [](void* view, void* address, std::size_t size) noexcept {
                       *static_cast<std::span<T>*>(view) = {static_cast<T*>(address),
                                                            size / sizeof(T)};
                     }});
  }

  /// Bind every planned plane span to the final address of its host slice.
  void materialize() {
    for (const auto& plan : plans)
      if (plan.materialize)
        plan.materialize(plan.view, static_cast<std::byte*>(pages.get()) + plan.offset, plan.bytes);
  }
};

LiveCandidateProduct::LiveCandidateProduct(Storage storage, Allocate allocation)
    : impl_(std::make_unique<Impl>(storage, allocation)) {
}

LiveCandidateProduct::~LiveCandidateProduct() = default;

void LiveCandidateProduct::Reset(LiveFrameId frame) noexcept {
  impl_->frame = frame;
  impl_->ready = frame.valid();
  impl_->analyzed = false;
  impl_->admission = {};
  impl_->prepared = impl_->submitted = false;
  impl_->used = 0;
  impl_->plans.clear();
  impl_->building.clear();
  impl_->views.clear();
}

void LiveCandidateProduct::ReserveReadback(const runtime::AnalysisAnnotationStorage& output) {
  ReserveReadback(std::span{&output, 1});
}

void LiveCandidateProduct::ReserveReadback(
    std::span<const runtime::AnalysisAnnotationStorage> outputs) {
  if (!*impl_->settled)
    throw std::logic_error("Live analysis readback still has physical custody");
  Reset();
  for (const auto& output : outputs) {
    impl_->reserve(sizeof(std::int64_t));
    detail::visit_live_planes([&]<auto binding>() {
      if constexpr (binding.compact) {
        const auto bytes = output.[:binding.device:].capacity_bytes;
        if (bytes)
          impl_->reserve(bytes);
      }
    });
  }
  impl_->ensure();
}

void LiveCandidateProduct::PrepareDevice(LiveFrameId frame, std::uint32_t width,
                                         std::uint32_t height,
                                         std::span<const runtime::AnalysisAnnotationStorage> source,
                                         LiveMaskStorage mask_storage, Admission admission) {
  if (!*impl_->settled)
    throw std::logic_error("Live analysis readback still has physical custody");
  Reset(frame);
  impl_->ready = false;
  if (!frame.valid() || !width || !height || source.size() > runtime::kMaximumAnalysisRegions)
    throw std::invalid_argument("Live analysis frame/region bounds differ");
  if (admission.routing && admission.routing->size() != source.size())
    throw std::invalid_argument("Live crop assignments changed during analysis");
  impl_->admission = std::move(admission);
  for (const auto& annotation : source) {
    const auto& region = annotation.source_region;
    if (!region.valid() || region.width > width || region.height > height ||
        region.x > width - region.width || region.y > height - region.height ||
        annotation.value_capacity > kMaximumValues ||
        !annotation.count.valid(annotation.value_capacity) ||
        !annotation.valid_planes(runtime::AnalysisPlaneUse::Initialized))
      throw std::invalid_argument("Live analysis source region/count/capacity differs");
    const auto capacity =
        annotation.count.pending() ? annotation.value_capacity : annotation.count.value();
    impl_->building.push_back({{.source_region = region,
                                .class_domain = annotation.class_domain,
                                .class_catalog = annotation.class_catalog,
                                .keypoint_capacity = annotation.keypoint_capacity,
                                .masks_available = annotation.masks_available,
                                .keypoints_available = annotation.keypoints_available},
                               capacity,
                               impl_->reserve(sizeof(std::int64_t))});
    auto& destination = impl_->building.back();
    if (annotation.count.pending()) {
      if (!annotation.count.device_view())
        throw std::invalid_argument("Live pending count lacks device storage");
      impl_->plans.push_back(
          {annotation.count.device_view(), destination.count_offset, sizeof(std::int64_t)});
    }
    if (annotation.class_domain !=
            mmltk::backend::data::catalog::ClassReferenceDomain::Foreground &&
        annotation.class_domain !=
            mmltk::backend::data::catalog::ClassReferenceDomain::RawOutputSlot)
      destination.invalid = "Live analysis class reference domain differs";
    else if (annotation.keypoints_available &&
             (!annotation.keypoint_capacity || !annotation.class_catalog ||
              !annotation.class_catalog->has_keypoints() ||
              annotation.class_domain !=
                  mmltk::backend::data::catalog::ClassReferenceDomain::Foreground))
      destination.invalid = "Live joints require their named schema";
    if (destination.invalid && !impl_->admission.routing)
      throw std::invalid_argument(destination.invalid);
    detail::visit_live_planes([&]<auto binding>() {
      if (!annotation.initialized(runtime::analysis_plane_rule<binding.device>.head))
        return;
      const auto& plane = annotation.[:binding.device:];
      if constexpr (binding.compact) {
        impl_->plane(plane, destination.host_span<binding.host>(), capacity,
                     performance::AnalysisReadbackTotals::slot(binding.device));
      } else {
        if (!mask_storage.custody)
          throw std::invalid_argument("Live mask storage has no retained custody");
        destination.view.[:binding.host:] = {plane, mask_storage};
      }
    });
  }
  impl_->ensure();
  impl_->materialize();
  for (std::size_t index = 0; index < source.size(); ++index)
    if (!source[index].count.pending()) {
      const auto count = static_cast<std::int64_t>(source[index].count.value());
      std::memcpy(static_cast<std::byte*>(impl_->pages.get()) + impl_->building[index].count_offset,
                  &count, sizeof(count));
    }
  impl_->analyzed = !source.empty();
  impl_->prepared = true;
}

LiveCandidateProduct::CopySubmission LiveCandidateProduct::EnqueueDeviceCopy(
    std::uintptr_t stream, DeviceCopy copy,
    performance::AnalysisReadbackTotals* observation) noexcept {
  if (!stream || !impl_->prepared || impl_->submitted)
    return {cudaErrorInvalidValue, false};
  impl_->prepared = false;
  if (!copy && impl_->plans.size() > 1) {
    // Every plane has a distinct pinned destination and immutable device source.
    // The batch observes the same producer stream and completion fence.
    detail::AnalysisCopyBatch<kMaximumTransfers> batch;
    for (const auto& transfer : impl_->plans) {
      if (!transfer.bytes)
        continue;
      batch.Stage(transfer.source, transfer.bytes);
      batch.Bind(static_cast<std::byte*>(impl_->pages.get()) + transfer.offset);
    }
    if (!batch.ready())
      return {cudaErrorInvalidValue, false};
    if (const auto count = batch.size()) {
      *impl_->settled = false;
      const auto start = observation ? common::system::steady_clock_now_ns() : 0;
      const auto status = batch.Submit(reinterpret_cast<cudaStream_t>(stream));
      if (observation) {
        const auto elapsed = common::system::steady_clock_now_ns() - start;
        // Attribute the shared submission time across the participating planes
        // so summing the existing per-plane counters yields actual batch time.
        auto remainder = elapsed % count;
        for (const auto& transfer : impl_->plans) {
          if (!transfer.bytes)
            continue;
          const auto share = elapsed / count + (remainder ? 1 : 0);
          if (remainder)
            --remainder;
          observation->record(transfer.slot, transfer.bytes, share, status == cudaSuccess);
        }
      }
      if (status != cudaSuccess)
        return {status, true};
    }
    impl_->submitted = true;
    return {cudaSuccess, !*impl_->settled};
  }
  if (!copy)
    copy = copy_device;
  for (const auto& transfer : impl_->plans)
    if (transfer.bytes) {
      *impl_->settled = false;
      const auto start = observation ? common::system::steady_clock_now_ns() : 0;
      const auto status = copy(static_cast<std::byte*>(impl_->pages.get()) + transfer.offset,
                               transfer.source, transfer.bytes, stream);
      if (observation) {
        const auto end = common::system::steady_clock_now_ns();
        observation->record(transfer.slot, transfer.bytes, end >= start ? end - start : 0,
                            status == cudaSuccess);
      }
      if (status != cudaSuccess)
        return {status, true};
    }
  impl_->submitted = true;
  return {cudaSuccess, !*impl_->settled};
}

LiveCandidateProduct::Settlement LiveCandidateProduct::CompleteDeviceCopy() {
  if (!impl_->submitted)
    throw std::logic_error("Live analysis product has no submitted readback");
  impl_->submitted = false;
  SettleDeviceCopy();
  const auto admission = std::exchange(impl_->admission, {});
  const auto& routing = admission.routing;
  Settlement result;
  for (std::size_t i = 0; i < impl_->building.size(); ++i) {
    auto& region = impl_->building[i];
    auto& view = region.view;
    const auto slot = routing ? routing->assignment(i).slot : 0;
    view.model_slot = slot;
    view.executed = !routing || (routing->Valid(i) && admission.active[slot]);
    if (!view.executed || result.failed[slot])
      continue;
    const auto reject = [&](const char* cause) {
      if (!routing)
        throw std::invalid_argument(cause);
      result.failed[slot] = cause;
    };
    if (region.invalid) {
      reject(region.invalid);
      continue;
    }
    std::int64_t count{};
    std::memcpy(&count, static_cast<const std::byte*>(impl_->pages.get()) + region.count_offset,
                sizeof(count));
    if (count < 0 || static_cast<std::size_t>(count) > region.capacity) {
      reject("Live completed analysis count exceeds capacity");
      continue;
    }
    view.count = static_cast<std::size_t>(count);
    visit_spans(view, [&](auto& span) {
      span = span.first(region.capacity ? span.size() / region.capacity * view.count : 0U);
    });
    if (view.count)
      view.masks.count = view.count;
    else
      view.masks = {};
    const auto* expected = routing              ? &routing->model(slot)
                           : admission.admitted ? &*admission.admitted
                                                : nullptr;
    if (expected && (view.class_domain != expected->domain ||
                     (view.class_catalog != expected->catalog &&
                      (!view.class_catalog || !expected->catalog ||
                       !view.class_catalog->ordered_equal(*expected->catalog))))) {
      if (routing) {
        reject("Live crop class meaning differs from its assigned model");
        continue;
      }
      result.refusal = "Live candidate class meaning differs from the admitted model";
    }
    const bool named = view.class_domain == data::catalog::ClassReferenceDomain::Foreground;
    const auto indices = routing ? routing->indices(slot) : std::span<const std::int32_t>{};
    for (std::size_t index = 0; index < view.count; ++index) {
      auto& label = region.labels[index];
      if (named && (!view.class_catalog || label < 0 ||
                    static_cast<std::size_t>(label) >= view.class_catalog->size())) {
        reject("Live completed class reference exceeds its catalog");
        break;
      }
      if (view.keypoints_available &&
          (view.keypoint_counts[index] < 0 ||
           static_cast<std::uint32_t>(view.keypoint_counts[index]) > view.keypoint_capacity ||
           static_cast<std::size_t>(view.keypoint_counts[index]) !=
               view.class_catalog->keypoints(label).names.size())) {
        reject("Live completed joint count disagrees with its schema");
        break;
      }
      // Only the owned settled page changes. Candidate ordinals still address
      // the provider's original mask, proposal and joint rows.
      if (routing && named) {
        label = indices[label];
        auto& [r, g, b] = region.colors[index];
        imaging::raster::color::class_color(
            label, static_cast<int>(routing->catalog().catalog->size()), r, g, b);
      }
    }
    view.class_references = region.labels.first(view.count);
    view.colors_rgb = region.colors.first(view.count);
  }
  // A late rejection invalidates earlier siblings before any view escapes.
  for (std::size_t i = 0; i < impl_->building.size(); ++i) {
    auto& view = impl_->building[i].view;
    if (!view.executed || result.failed[view.model_slot])
      view = {
        .source_region = view.source_region, .class_catalog = {}, .model_slot = view.model_slot};
    if (routing) {
      view.class_domain = routing->catalog().domain;
      view.class_catalog = routing->catalog().catalog;
      view.excluded = routing->excluded(i);
    }
    impl_->views.push_back(std::move(view));
  }
  impl_->building.clear();
  impl_->plans.clear();
  impl_->ready = true;
  return result;
}

void LiveCandidateProduct::SettleDeviceCopy() noexcept {
  *impl_->settled = true;
}

void LiveCandidateProduct::CopyFrom(const LiveCandidateProduct& source) {
  if (!*impl_->settled)
    throw std::logic_error("Live analysis readback still has physical custody");
  if (this == &source)
    throw std::invalid_argument("Live semantic copy requires independent storage");
  if (!source.ready())
    throw std::invalid_argument("Live semantic source has not completed");
  // Finish fallible growth before replacing any published values or taking mask custody.
  const auto used = source.impl_->used;
  std::shared_ptr<void> replacement = impl_->pages;
  if (used > impl_->capacity) {
    replacement = impl_->allocate_memory(used);
    if (!replacement)
      throw std::bad_alloc{};
  }
  if (used)
    std::memcpy(replacement.get(), source.impl_->pages.get(), used);
  const auto old_base = reinterpret_cast<std::uintptr_t>(source.impl_->pages.get()),
             new_base = reinterpret_cast<std::uintptr_t>(replacement.get());
  // Both view arrays reserve the admitted maximum number of regions at construction.
  impl_->views.assign(source.impl_->views.begin(), source.impl_->views.end());
  for (auto& view : impl_->views)
    visit_spans(view, [&](auto& span) {
      /// Preserves element type and constness while relocating a copied span.
      using Element = typename std::remove_reference_t<decltype(span)>::element_type;
      if (span.data())
        span = {reinterpret_cast<Element*>(
                    new_base + (reinterpret_cast<std::uintptr_t>(span.data()) - old_base)),
                span.size()};
    });
  impl_->building.clear();
  impl_->plans.clear();
  impl_->admission = {};
  impl_->prepared = impl_->submitted = false;
  impl_->frame = source.frame();
  impl_->ready = true;
  impl_->pages = std::move(replacement);
  impl_->capacity = std::max(impl_->capacity, used);
  impl_->used = used;
  impl_->analyzed = source.analyzed();
}

void LiveCandidateProduct::Detach(const LiveCandidateProduct& source,
                                  std::span<const runtime::AnalysisAnnotationStorage> annotations,
                                  LiveMaskStorage masks) {
  if (annotations.size() != source.regions().size() || !masks.custody)
    throw std::invalid_argument("Live playback mask custody is incomplete");
  CopyFrom(source);
  for (std::size_t i = 0; i < annotations.size(); ++i) {
    auto& region = impl_->views[i];
    if (region.masks_available && region.count)
      region.masks = {annotations[i].masks, masks, region.count};
  }
}

LiveFrameId LiveCandidateProduct::frame() const noexcept {
  return impl_->frame;
}

bool LiveCandidateProduct::ready() const noexcept {
  return impl_->ready;
}

bool LiveCandidateProduct::analyzed() const noexcept {
  return impl_->ready && impl_->analyzed;
}

std::span<const LiveAnalysisRegion> LiveCandidateProduct::regions() const noexcept {
  return impl_->ready ? std::span<const LiveAnalysisRegion>(impl_->views)
                      : std::span<const LiveAnalysisRegion>{};
}

std::size_t LiveCandidateProduct::capacity_bytes() const noexcept {
  return impl_->capacity;
}

void LiveAnalysisProduct::Reset(LiveFrameId frame) noexcept {
  owned_.Reset(frame);
  values_ = &owned_;
  rendering_.reset();
}

void LiveAnalysisProduct::CopyFrom(const LiveAnalysisProduct& source) {
  if (&source == this)
    throw std::invalid_argument("Live receiver requires independent storage");
  if (source.rendering_ && source.completion() &&
      source.values_ == source.completion()->candidates().get()) {
    Bind(source.rendering_);
    return;
  }
  owned_.CopyFrom(*source.values_);
  values_ = &owned_;
  rendering_ = source.completion() ? source.rendering_ : nullptr;
}

void LiveAnalysisProduct::Bind(std::shared_ptr<const LiveAnalyzedInput> input) {
  if (!input || !input->HasFinalDecisions())
    throw std::invalid_argument(
        "Live rendered analysis requires final decisions for its exact frame");
  owned_.Reset();
  values_ = input->completion->candidates().get();
  rendering_ = std::move(input);
}

const std::shared_ptr<const LiveDetectionCompletion>& LiveAnalysisProduct::completion()
    const noexcept {
  static const std::shared_ptr<const LiveDetectionCompletion> empty;
  return rendering_ ? rendering_->completion : empty;
}

const std::shared_ptr<const LiveFrameDecisions>& LiveAnalysisProduct::decisions() const noexcept {
  static const std::shared_ptr<const LiveFrameDecisions> empty;
  return rendering_ ? rendering_->decisions : empty;
}
}  // namespace mmltk::backend::media::live
