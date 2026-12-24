// Keep snapshot and restore submissions on the issuing thread's CUDA stream.
#define CUDA_API_PER_THREAD_DEFAULT_STREAM
#include "src/frameworks/gpu/image/image_pixel_history.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/image/image_transfer_timer.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/gpu/memory/virtual_device_allocation.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
namespace mmltk::frameworks::gpu {
struct ImagePixelHistory::State {
 struct Storage final {
  std::shared_ptr<VirtualDeviceAllocation> device = std::make_shared<VirtualDeviceAllocation>();
  TerminalCudaRetirementOwner retirement{1};
  TerminalCudaRetirementLease custody = ReserveTerminalCudaLease(retirement);
  ~Storage() {
   if (device && device->Release() != CUDA_SUCCESS) std::move(custody).Install(TerminalCudaCustody::Share(std::move(device)), cudaErrorUnknown);
  }
 };
 struct Patch {
  ImageRegion damage, coverage;
  CUdeviceptr source{}, saved{};
  std::size_t pitch{}, offset{};
  [[nodiscard]] std::size_t row() const noexcept { return std::size_t(coverage.width) * 3; }
 };
 explicit State(DeviceContext owner, std::size_t limit, std::size_t maximum_patches) : context(std::move(owner)), budget(limit), patch_limit(maximum_patches) {}
 DeviceContext context;
 const std::size_t budget, patch_limit;
 std::size_t granularity{};
 std::atomic_size_t secondary{};
 std::atomic<std::weak_ptr<const ImagePreimage>> retained_root;
 std::shared_ptr<Storage> storage;
 std::shared_ptr<DmaImageRead> clean;
 bool writing_clean{};
 std::optional<ImageStream> stream;
 TerminalCudaRetirementOwner retirement{1};
 TerminalCudaRetirementLease custody = ReserveTerminalCudaLease(retirement);
 std::shared_ptr<ImagePreimage> first;
 std::weak_ptr<const ImagePreimage> borrowed;
 std::array<Patch, 64> patches{};
 std::size_t count{}, used{};
 DmaTicket expected{};
 DmaImageRead* active{};
 Observe observe{};
 ImageTransferProbe probe{};
 ImageTransferTimer timer;
 void Settle() {
  try {
   stream->Synchronize();
  } catch (...) {
   timer.Complete(false);
   throw;
  }
  timer.Complete(true);
 }
 Snapshot status = Snapshot::Unavailable;
 bool cancel = false;
 bool terminal = false;
 bool rolled_back = false;
 void Transfer(const Patch& patch, bool restore, ImageRegion region) {
  const auto y = region.y - patch.coverage.y;
  const auto x = (region.x - patch.coverage.x) * 3U;
  const auto device = patch.source + y * patch.pitch + x;
  const auto backup = patch.saved + y * patch.row() + x;
  const auto bytes = std::size_t(region.width) * 3;
  const auto kind = restore ? ImagePixelTransfer::Restore : ImagePixelTransfer::Snapshot;
  if (probe.record)
   timer.Begin(probe, kind, bytes * region.height, bytes * region.height, stream->native_handle(), clean ? clean->lease.grant().request.padded_bytes : 0, static_cast<std::uint32_t>(secondary.load()));
  if (observe) observe(kind, bytes, region.height, stream->native_handle(), true);
  const auto result = cudaMemcpy2DAsync(reinterpret_cast<void*>(restore ? device : backup), restore ? patch.pitch : patch.row(), reinterpret_cast<const void*>(restore ? backup : device),
   restore ? patch.row() : patch.pitch, bytes, region.height, cudaMemcpyDeviceToDevice, reinterpret_cast<cudaStream_t>(stream->native_handle()));
  ensure_cuda_ok(result, restore ? "restore image patch" : "snapshot image patch");
  if (probe.record) timer.End(stream->native_handle());
  if (observe) observe(kind, bytes, region.height, stream->native_handle(), false);
 }
 void RestoreClean(ImageRegion region) {
  for (std::size_t i = count; i > 0; --i) {
   const auto& patch = patches[i - 1];
   const auto old = patch.coverage;
   const auto x = std::max(old.x, region.x), y = std::max(old.y, region.y);
   const auto right = std::min(old.x + old.width, region.x + region.width);
   const auto bottom = std::min(old.y + old.height, region.y + region.height);
   if (x < right && y < bottom) Transfer(patch, true, {x, y, right - x, bottom - y});
  }
 }
 static constexpr DmaCompletion completed{.original = true, .visible = true, .valid_payload = true};
 void Poison() noexcept {
  if (terminal) return;
  terminal = true;
  status = Snapshot::Failed;
  if (active) {
   active->lease.Quarantine();
   active = nullptr;
  }
  if (clean && writing_clean) clean->lease.Quarantine();
  if (storage) std::move(custody).Install(TerminalCudaCustody::Share(std::move(storage)), cudaErrorUnknown);
 }
 void Rollback(bool dirty) {
  if (!active) return;
  try {
   if (stream) Settle();
   if (dirty) {
    Transfer(patches[count], true, patches[count].coverage);
    Settle();
   }
   if (writing_clean) {
    clean->lease.Complete({.original = true, .visible = true, .valid_payload = false});
    clean.reset();
    writing_clean = false;
   }
   if (!count) {
    first.reset();
    clean.reset();
   }
   active->lease.RestoreEdit(completed);
   active = nullptr;
  } catch (...) {
   Poison();
   throw;
  }
 }
 [[noreturn]] void Fail(bool dirty) {
  auto cause = std::current_exception();
  timer.Complete(false);
  status = Snapshot::Failed;
  const bool owned = active != nullptr;
  try {
   Rollback(dirty);
  } catch (...) { throw ImageStreamExecutionFailure(combine_image_failures(cause, std::current_exception())); }
  if (owned && !terminal && !is_image_execution_failure(cause) && !find_image_failure<CudaContextFailure>(cause)) {
   rolled_back = true;
   if (auto cuda = find_image_failure<CudaError>(cause)) {
    try {
     std::rethrow_exception(cuda);
    } catch (const CudaError& error) { rolled_back = !error.shared_failure(); }
   }
  }
  std::rethrow_exception(cause);
 }
};
bool ImagePixelHistory::rolled_back() const noexcept { return state_->rolled_back; }
ImagePixelHistory::ImagePixelHistory(DeviceContext owner, std::size_t bytes, std::size_t patch_limit) {
 if (!bytes || bytes > kDmaSlotBytes) throw std::invalid_argument("invalid image preimage budget");
 state_ = std::make_unique<State>(std::move(owner), bytes, patch_limit);
}
ImagePixelHistory::~ImagePixelHistory() noexcept {
 if (state_->count && state_->first) state_->first->pool->Quarantine();
 if (state_->active) {
  try {
   state_->Rollback(false);
  } catch (...) { state_->Poison(); }
 }
}
bool ImagePixelHistory::Reset() noexcept {
 auto& s = *state_;
 if (s.terminal || s.active || s.count != 0 || !s.borrowed.expired() || s.first.use_count() > 1) return false;
 s.first.reset();
 s.clean.reset();
 s.count = s.used = 0;
 s.expected = {};
 s.status = Snapshot::Unavailable;
 return true;
}
ImagePixelHistory::Snapshot ImagePixelHistory::status() const noexcept { return state_->status; }
std::size_t ImagePixelHistory::reserved_bytes() const noexcept {
 const auto retained = state_->retained_root.load().lock();
 if (!retained) return 0;
 const auto& d = retained->saved.descriptor;
 return (d.pitch_bytes * d.height + 4095U) & ~std::size_t{4095U};
}
std::size_t ImagePixelHistory::patch_bytes() const noexcept { return state_->secondary.load(); }
std::size_t ImagePixelHistory::resident_bytes() const noexcept { return patch_bytes() + reserved_bytes(); }
std::shared_ptr<const ImagePreimage> ImagePixelHistory::Original() const noexcept { return state_->count ? state_->first : nullptr; }
bool ImagePixelHistory::Begin(DmaImageRead& image, ImageRegion damage, std::uintptr_t source_ready, Observe observer, ImageTransferProbe probe) {
 auto& s = *state_;
 s.rolled_back = false;
 if (s.active || s.terminal || (!s.count && (!s.borrowed.expired() || s.first.use_count() > 1))) return false;
 s.status = Snapshot::Unavailable;
 if (!image || !image.owner->current_context() || !s.context.SharesCudaContext(image.owner->context()) || s.count == s.patches.size() || !damage.valid()) return false;
 const auto grant = image.lease.grant();
 const auto& root = grant.request.view;
 const auto bytes = grant.request.key.useful_bytes;
 if ((s.count && grant.ticket != s.expected) || root.shape.layout != SourceLayout::Packed || (root.shape.channels != SourceChannels::Bgr && root.shape.channels != SourceChannels::Rgb) ||
     root.shape.element != SourceElement::U8 || !root.crop(damage, bytes))
  return false;
 auto area = damage;
 if (s.count) {
  const auto old = s.patches[s.count - 1].damage;
  const auto x = std::min(area.x, old.x), y = std::min(area.y, old.y);
  area = {x, y, std::max(area.x + area.width, old.x + old.width) - x, std::max(area.y + area.height, old.y + old.height) - y};
 }
 const auto crop = root.crop(area, bytes);
 const auto length = std::size_t(area.width) * area.height * 3;
 const auto root_bytes = std::size_t(root.shape.width) * root.shape.height * 3;
 const auto padded = (root_bytes + 4095U) & ~std::size_t{4095U};
 if (!crop || padded > s.budget) return false;
 const auto remaining = s.budget - padded;
 const auto capacity = std::min(remaining, s.patch_limit);
 if (s.count && (s.used < padded || s.used - padded > capacity || length > capacity - (s.used - padded))) return false;
 // The old root and all of its borrowers have retired before replacement.
 if (!s.count && s.storage && s.storage->device->resident_bytes() > remaining) {
  ensure_cuda_driver_ok(s.storage->device->Release(), "retire incompatible patch allocation", "unknown CUDA error");
  s.storage.reset();
  s.secondary = 0;
 }
 if (!image.lease.TryEdit()) return false;
 s.active = &image;
 s.cancel = false;
 s.observe = observer;
 s.probe = probe;
 try {
  if (!s.stream) s.stream.emplace(s.context);
  if (s.count && s.secondary.load() < s.used - padded + length) {
   // Existing secondary pixels cannot move during a patch chain.
   if (s.used != padded) {
    s.Rollback(false);
    return false;
   }
   if (!s.granularity) {
    CUmemAllocationProp properties{};
    properties.type = CU_MEM_ALLOCATION_TYPE_PINNED;
    properties.location = {CU_MEM_LOCATION_TYPE_DEVICE, s.context.device()};
    ensure_cuda_driver_ok(cuMemGetAllocationGranularity(&s.granularity, &properties, CU_MEM_ALLOC_GRANULARITY_MINIMUM), "query patch allocation granularity");
   }
   const auto available = s.granularity ? remaining / s.granularity * s.granularity : 0;
   if (available < length) {
    s.Rollback(false);
    return false;
   }
   if (s.storage) {
    ensure_cuda_driver_ok(s.storage->device->Release(), "resize patch allocation");
    s.storage.reset();
    s.secondary = 0;
   }
   auto storage = std::make_shared<State::Storage>();
   const auto allocation = storage->device->Allocate(s.context.device(), std::min(available, capacity));
   if (allocation == CUDA_ERROR_OUT_OF_MEMORY) {
    s.Rollback(false);
    return false;
   }
   ensure_cuda_driver_ok(allocation, "reserve bounded image preimages");
   const auto resident = storage->device->resident_bytes();
   if (resident > remaining || resident < length) {
    s.Rollback(false);
    return false;
   }
   s.storage = std::move(storage);
   s.secondary = resident;
  }
  auto& patch = s.patches[s.count];
  if (!s.count) {
   s.first.reset();
   const auto row = root.shape.width * 3U;
   const auto packed = row * root.shape.height;
   auto request = grant.request;
   request.producer = DmaProducer::Cuda;
   request.producer_epoch = 0;
   request.cache = false;
   request.view = {root.shape, 0, packed};
   request.view.shape.row_bytes = row;
   request.key.useful_bytes = packed;
   request.alignment = 4096;
   request.padded_bytes = (packed + 4095U) & ~4095U;
   {
    s.clean.reset();
    auto lease = image.owner->Reserve(request);
    if (!lease) {
     s.Rollback(false);
     return false;
    }
    s.clean = DmaImageRead::Retain<DmaImageRead>(image.owner, std::move(lease), 0);
   }
   const auto backup = s.clean->lease.TrySubmitDeferred();
   if (!backup) {
    s.clean.reset();
    s.Rollback(false);
    return false;
   }
   s.writing_clean = true;
   s.clean->address = backup->address;
   const ImageRegion full{0, 0, root.shape.width, root.shape.height};
   patch = {damage, full, image.address + root.offset, backup->address, root.shape.row_bytes, 0};
   const auto format = root.shape.channels == SourceChannels::Rgb ? ImageFormat::Rgb8 : ImageFormat::Bgr8;
   s.first.reset(new ImagePreimage{
    s.clean, image.owner, grant, root, {patch.saved, {ImagePlaneKind::Clean, format, full.width, full.height, row, 0, packed}, {next_image_allocation_identity(), full.width, full.height, 0}}
   });
   s.retained_root.store(s.first);
  } else
   patch = {damage, area, image.address + crop->offset, s.storage->device->data() + s.used - padded, root.shape.row_bytes, s.used};
  const auto access = image.lease.TrySubmitDeferred();
  if (!access) {
   s.Rollback(false);
   return false;
  }
  if (access->address != image.address) throw std::invalid_argument("image edit does not match the exact source address");
  if (source_ready) s.stream->AwaitEvent(source_ready);
  s.Transfer(patch, false, patch.coverage);
  s.status = Snapshot::Pending;
  return true;
 } catch (...) { s.Fail(false); }
}
bool ImagePixelHistory::Finish(DmaImageRead& image, const Draw& draw, std::stop_token cancel) {
 auto& s = *state_;
 if (s.active != &image || s.status != Snapshot::Pending) throw std::logic_error("image edit has no pending snapshot");
 auto& patch = s.patches[s.count];
 bool dirty = false;
 try {
  // A failed backup can never be followed by a destructive submission.
  s.Settle();
  if (s.writing_clean) {
   s.clean->lease = s.clean->lease.PublishAndRead({.original = true, .visible = true, .valid_payload = true, .provenance = s.first->original.ticket});
   s.writing_clean = false;
  }
  if (s.cancel || cancel.stop_requested()) {
   s.Rollback(false);
   s.status = s.count ? Snapshot::Ready : Snapshot::Unavailable;
   return false;
  }
  if (!draw) throw std::invalid_argument("missing image edit operation");
  dirty = true;
  s.RestoreClean(patch.coverage);
  const auto draw_area = s.count ? patch.coverage : patch.damage;
  const auto address = patch.source + (draw_area.y - patch.coverage.y) * patch.pitch + (draw_area.x - patch.coverage.x) * 3U;
  const ImagePlaneView target{
   address, {ImagePlaneKind::Clean, s.first->saved.descriptor.format, draw_area.width, draw_area.height, patch.pitch},
   {image.lease.grant().ticket.generation, draw_area.width, draw_area.height, image.lease.grant().ticket.epoch}
  };
  if (s.probe.record) {
   const auto pixels = std::uint64_t{draw_area.width} * draw_area.height;
   s.timer.Begin(s.probe, ImagePixelTransfer::InPlace, 7 * pixels, 3 * pixels, s.stream->native_handle(), s.clean->lease.grant().request.padded_bytes, static_cast<std::uint32_t>(s.secondary.load()));
  }
  if (s.observe) s.observe(ImagePixelTransfer::InPlace, draw_area.width * 3UL, draw_area.height, s.stream->native_handle(), true);
  draw(target, s.stream->native_handle());
  if (s.observe) s.observe(ImagePixelTransfer::InPlace, draw_area.width * 3UL, draw_area.height, s.stream->native_handle(), false);
  if (s.probe.record) s.timer.End(s.stream->native_handle());
  s.Settle();
  if (cancel.stop_requested()) {
   s.Rollback(true);
   s.status = s.count ? Snapshot::Ready : Snapshot::Unavailable;
   return false;
  }
  image.lease =
   image.lease.PublishAndRead({.original = true, .visible = true, .valid_payload = true, .presentation_only = true, .provenance = s.first->original.ticket, .clean = s.clean->lease.grant().ticket});
  s.expected = image.lease.grant().ticket;
  s.used += s.count ? draw_area.width * 3UL * draw_area.height : s.clean->lease.grant().request.padded_bytes;
  ++s.count;
  s.active = nullptr;
  s.status = Snapshot::Ready;
  return true;
 } catch (...) { s.Fail(dirty); }
}
bool ImagePixelHistory::Undo(DmaImageRead& image) {
 auto& s = *state_;
 if (s.active) {
  if (s.active != &image || s.status != Snapshot::Pending) return false;
  s.cancel = true;
  return true;
 }
 if (!s.count || !image || !image.owner->current_context() || image.lease.grant().ticket != s.expected || s.terminal || !image.lease.TryEdit()) return false;
 s.active = &image;
 try {
  const auto& patch = s.patches[s.count - 1];
  // Restoration has no asynchronous handoff. The retained owner settles
  // this stream before returning the ticket even when callbacks are full.
  const auto access = image.lease.Submit();
  if (access.address != image.address) throw std::invalid_argument("undo source address changed");
  s.Transfer(patch, true, patch.coverage);
  s.Settle();
  image.lease = image.lease.PublishAndRead(
   {.original = true,
    .visible = true,
    .valid_payload = true,
    .presentation_only = s.count > 1,
    .provenance = s.first->original.ticket,
    .clean = s.count > 1 ? s.clean->lease.grant().ticket : DmaTicket{}});
  s.expected = image.lease.grant().ticket;
  s.used = patch.offset;
  --s.count;
  if (!s.count) {
   s.borrowed = s.first;
   s.first.reset();
   s.clean.reset();
  }
  s.active = nullptr;
  s.status = s.count ? Snapshot::Ready : Snapshot::Unavailable;
  return true;
 } catch (...) {
  s.Poison();
  throw;
 }
}
}  // namespace mmltk::frameworks::gpu
