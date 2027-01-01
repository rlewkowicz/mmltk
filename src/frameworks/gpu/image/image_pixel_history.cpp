/// Issue snapshots and restorations under per-thread CUDA default stream semantics.
#define CUDA_API_PER_THREAD_DEFAULT_STREAM
#include "image_pixel_history.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "image_buffer.h"
#include "image_failure.h"
#include "image_source_binding.h"
#include "image_transfer_timer.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/virtual_device_allocation.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "pch_std.h"

namespace mmltk::frameworks::gpu {
/// Track a serialized chain of reversible edits to one physical image.
struct ImagePixelHistory::State {
  /// Retain secondary patch storage and a reservation for unsafe release.
  struct Storage final {
    /// Virtual device allocation backing all nonroot snapshots.
    std::shared_ptr<VirtualDeviceAllocation> device = std::make_shared<VirtualDeviceAllocation>();
    /// Independent slot reserved for allocation teardown failure.
    ReservedCudaRetirement retirement;

    /// Quarantine the allocation if releasing its physical storage fails.
    ~Storage() {
      if (device && device->Release() != CUDA_SUCCESS)
        std::move(retirement.lease)
            .Install(TerminalCudaCustody::Share(std::move(device)), cudaErrorUnknown);
    }
  };

  /// Describe one reversible edit and its saved byte range.
  struct Patch {
    /// Requested pixel rectangle affected by this draw.
    ImageRegion damage;
    /// Rectangle actually saved, including earlier damage needed for restoration.
    ImageRegion coverage;
    /// Device address of the covered source pixels.
    CUdeviceptr source{};
    /// Start of the packed backup for this patch.
    CUdeviceptr saved{};
    /// Byte stride between rows in the original allocation.
    std::size_t pitch{};
    /// History byte count to reinstate when undoing this edit.
    std::size_t offset{};

    /// Count packed three-channel bytes per covered row.
    [[nodiscard]] std::size_t row() const noexcept { return std::size_t(coverage.width) * 3; }
  };

  /// Retain the device context and physical and secondary byte limits.
  explicit State(DeviceContext owner, std::size_t limit, std::size_t maximum_patches)
      : context(std::move(owner)), budget(limit), patch_limit(maximum_patches) {}

  /// Context shared with the source pool and editing stream.
  DeviceContext context;
  /// Maximum combined bytes for root storage and secondary patches.
  const std::size_t budget;
  /// Limit logical patch bytes. Resident storage can round up to device granularity within the
  /// overall budget.
  const std::size_t patch_limit;
  /// Minimum virtual memory allocation unit in bytes, queried lazily.
  std::size_t granularity{};
  /// Current resident bytes of the secondary allocation.
  std::atomic_size_t secondary{};
  /// Observe root storage accounting without extending the saved image lifetime.
  std::atomic<std::weak_ptr<const ImagePreimage>> retained_root;
  /// Keep secondary backup addresses stable throughout the patch chain.
  std::shared_ptr<Storage> storage;
  /// Retained DMA storage containing the packed original image.
  std::shared_ptr<DmaImageRead> clean;
  /// Indicate an original-image write still awaiting publication or rollback.
  bool writing_clean{};
  /// Private stream ordering backups, drawing and restoration.
  std::optional<ImageStream> stream;
  /// Preallocated custody for secondary storage after unproved execution.
  ReservedCudaRetirement retirement;
  /// Full saved original available while committed edits remain.
  std::shared_ptr<ImagePreimage> first;
  /// Track external readers after the last undo before allowing storage reuse.
  std::weak_ptr<const ImagePreimage> borrowed;
  /// Fixed storage for at most 64 reversible edits.
  std::array<Patch, 64> patches{};
  /// Number of committed snapshots in the undo chain.
  std::size_t count{};
  /// Committed root and patch bytes used for admission checks.
  std::size_t used{};
  /// Source ticket required for the next edit or undo.
  DmaTicket expected{};
  /// Borrow the mutable DMA reader through completion or rollback.
  DmaImageRead* active{};
  /// Optional observer called around individual transfer submissions.
  Observe observe{};
  /// Frame measurement information for the active edit.
  ImageTransferProbe probe{};
  /// Reusable stream events measuring completed snapshot and edit operations.
  ImageTransferTimer timer;

  /// Synchronize editing work and record timer completion or failure.
  void Settle() {
    try {
      stream->Synchronize();
    } catch (...) {
      timer.Complete(false);
      throw;
    }
    timer.Complete(true);
  }

  /// Current backup stage exposed to the rendering owner.
  Snapshot status = Snapshot::Unavailable;
  /// Request cancellation of the pending snapshot before drawing.
  bool cancel = false;
  /// Block further editing after safe rollback becomes impossible.
  bool terminal = false;
  /// Mark a recoverable operation failure whose original contents were restored.
  bool rolled_back = false;

  /// Copy a covered region between pitched source and packed backup on the editing stream.
  void Transfer(const Patch& patch, bool restore, ImageRegion region) {
    const auto y = region.y - patch.coverage.y;
    const auto x = (region.x - patch.coverage.x) * 3U;
    const auto device = patch.source + y * patch.pitch + x;
    const auto backup = patch.saved + y * patch.row() + x;
    const auto bytes = std::size_t(region.width) * 3;
    const auto kind = restore ? ImagePixelTransfer::Restore : ImagePixelTransfer::Snapshot;
    if (probe.record)
      timer.Begin(probe, kind, bytes * region.height, bytes * region.height,
                  stream->native_handle(), clean ? clean->lease.grant().request.padded_bytes : 0,
                  static_cast<std::uint32_t>(secondary.load()));
    if (observe)
      observe(kind, bytes, region.height, stream->native_handle(), true);
    const auto result = cudaMemcpy2DAsync(
        reinterpret_cast<void*>(restore ? device : backup), restore ? patch.pitch : patch.row(),
        reinterpret_cast<const void*>(restore ? backup : device),
        restore ? patch.row() : patch.pitch, bytes, region.height, cudaMemcpyDeviceToDevice,
        reinterpret_cast<cudaStream_t>(stream->native_handle()));
    ensure_cuda_ok(result, restore ? "restore image patch" : "snapshot image patch");
    if (probe.record)
      timer.End(stream->native_handle());
    if (observe)
      observe(kind, bytes, region.height, stream->native_handle(), false);
  }

  /// Restore intersecting saved regions newest first to reconstruct clean pixels.
  void RestoreClean(ImageRegion region) {
    for (std::size_t i = count; i > 0; --i) {
      const auto& patch = patches[i - 1];
      const auto old = patch.coverage;
      const auto x = std::max(old.x, region.x), y = std::max(old.y, region.y);
      const auto right = std::min(old.x + old.width, region.x + region.width);
      const auto bottom = std::min(old.y + old.height, region.y + region.height);
      if (x < right && y < bottom)
        Transfer(patch, true, {x, y, right - x, bottom - y});
    }
  }

  /// Completion evidence used when restoring an edit lease after rollback.
  static constexpr DmaCompletion completed{
    .original = true, .visible = true, .valid_payload = true};

  /// Mark history failed and quarantine affected leases and storage exactly once.
  void Poison() noexcept {
    if (terminal)
      return;
    terminal = true;
    status = Snapshot::Failed;
    if (active) {
      active->lease.Quarantine();
      active = nullptr;
    }
    if (clean && writing_clean)
      clean->lease.Quarantine();
    if (storage)
      std::move(retirement.lease)
          .Install(TerminalCudaCustody::Share(std::move(storage)), cudaErrorUnknown);
  }

  /// Settle outstanding work, restore changed pixels and return the original lease, quarantining on
  /// failure.
  void Rollback(bool dirty) {
    if (!active)
      return;
    try {
      if (stream)
        Settle();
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

  /// Attempt rollback and rethrow the initiating error, combining any unsafe restoration failure.
  [[noreturn]] void Fail(bool dirty) {
    auto cause = std::current_exception();
    timer.Complete(false);
    status = Snapshot::Failed;
    const bool owned = active != nullptr;
    try {
      Rollback(dirty);
    } catch (...) {
      throw ImageStreamExecutionFailure(combine_image_failures(cause, std::current_exception()));
    }
    if (owned && !terminal && !is_image_execution_failure(cause) &&
        !find_image_failure<CudaContextFailure>(cause)) {
      rolled_back = true;
      if (auto cuda = find_image_failure<CudaError>(cause)) {
        try {
          std::rethrow_exception(cuda);
        } catch (const CudaError& error) {
          rolled_back = !error.shared_failure();
        }
      }
    }
    std::rethrow_exception(cause);
  }
};

bool ImagePixelHistory::rolled_back() const noexcept {
  return state_->rolled_back;
}

ImagePixelHistory::ImagePixelHistory(DeviceContext owner, std::size_t bytes,
                                     std::size_t patch_limit) {
  if (!bytes || bytes > kDmaSlotBytes)
    throw std::invalid_argument("invalid image preimage budget");
  state_ = std::make_unique<State>(std::move(owner), bytes, patch_limit);
}

ImagePixelHistory::~ImagePixelHistory() noexcept {
  if (state_->count && state_->first)
    state_->first->pool->Quarantine();
  if (state_->active) {
    try {
      state_->Rollback(false);
    } catch (...) {
      state_->Poison();
    }
  }
}

bool ImagePixelHistory::Reset() noexcept {
  auto& s = *state_;
  if (s.terminal || s.active || s.count != 0 || !s.borrowed.expired() || s.first.use_count() > 1)
    return false;
  s.first.reset();
  s.clean.reset();
  s.count = s.used = 0;
  s.expected = {};
  s.status = Snapshot::Unavailable;
  return true;
}

ImagePixelHistory::Snapshot ImagePixelHistory::status() const noexcept {
  return state_->status;
}

std::size_t ImagePixelHistory::reserved_bytes() const noexcept {
  const auto retained = state_->retained_root.load().lock();
  if (!retained)
    return 0;
  const auto& d = retained->saved.descriptor;
  return (d.pitch_bytes * d.height + 4095U) & ~std::size_t{4095U};
}

std::size_t ImagePixelHistory::patch_bytes() const noexcept {
  return state_->secondary.load();
}

std::size_t ImagePixelHistory::resident_bytes() const noexcept {
  return patch_bytes() + reserved_bytes();
}

std::shared_ptr<const ImagePreimage> ImagePixelHistory::Original() const noexcept {
  return state_->count ? state_->first : nullptr;
}

bool ImagePixelHistory::Begin(DmaImageRead& image, ImageRegion damage, std::uintptr_t source_ready,
                              Observe observer, ImageTransferProbe probe) {
  auto& s = *state_;
  s.rolled_back = false;
  if (s.active || s.terminal || (!s.count && (!s.borrowed.expired() || s.first.use_count() > 1)))
    return false;
  s.status = Snapshot::Unavailable;
  if (!image || !image.owner->current_context() ||
      !s.context.SharesCudaContext(image.owner->context()) || s.count == s.patches.size() ||
      !damage.valid())
    return false;
  const auto grant = image.lease.grant();
  const auto& root = grant.request.view;
  const auto bytes = grant.request.key.useful_bytes;
  const auto format = ImagePlaneDescriptor::u8_format(root.shape.layout, root.shape.channels);
  if ((s.count && grant.ticket != s.expected) || !format ||
      root.shape.layout != SourceLayout::Packed || root.shape.element != SourceElement::U8 ||
      !root.crop(damage, bytes))
    return false;
  auto area = damage;
  if (s.count) {
    const auto old = s.patches[s.count - 1].damage;
    const auto x = std::min(area.x, old.x), y = std::min(area.y, old.y);
    area = {x, y, std::max(area.x + area.width, old.x + old.width) - x,
            std::max(area.y + area.height, old.y + old.height) - y};
  }
  const auto crop = root.crop(area, bytes);
  const auto length = std::size_t(area.width) * area.height * 3;
  const auto root_bytes = std::size_t(root.shape.width) * root.shape.height * 3;
  const auto padded = (root_bytes + 4095U) & ~std::size_t{4095U};
  if (!crop || padded > s.budget)
    return false;
  const auto remaining = s.budget - padded;
  const auto capacity = std::min(remaining, s.patch_limit);
  if (s.count &&
      (s.used < padded || s.used - padded > capacity || length > capacity - (s.used - padded)))
    return false;
  // The old root and all of its borrowers have retired before replacement.
  if (!s.count && s.storage && s.storage->device->resident_bytes() > remaining) {
    ensure_cuda_driver_ok(s.storage->device->Release(), "retire incompatible patch allocation",
                          "unknown CUDA error");
    s.storage.reset();
    s.secondary = 0;
  }
  if (!image.lease.TryEdit())
    return false;
  s.active = &image;
  s.cancel = false;
  s.observe = observer;
  s.probe = probe;
  try {
    if (!s.stream)
      s.stream.emplace(s.context);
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
        ensure_cuda_driver_ok(cuMemGetAllocationGranularity(&s.granularity, &properties,
                                                            CU_MEM_ALLOC_GRANULARITY_MINIMUM),
                              "query patch allocation granularity");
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
      const auto allocation =
          storage->device->Allocate(s.context.device(), std::min(available, capacity));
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
      s.first.reset(new ImagePreimage{
        s.clean,
        image.owner,
        grant,
        root,
        {patch.saved,
         {ImagePlaneKind::Clean, *format, full.width, full.height, row, 0, packed},
         {next_image_allocation_identity(), full.width, full.height, 0}}});
      s.retained_root.store(s.first);
    } else
      patch = {damage,
               area,
               image.address + crop->offset,
               s.storage->device->data() + s.used - padded,
               root.shape.row_bytes,
               s.used};
    const auto access = image.lease.TrySubmitDeferred();
    if (!access) {
      s.Rollback(false);
      return false;
    }
    if (access->address != image.address)
      throw std::invalid_argument("image edit does not match the exact source address");
    if (source_ready)
      s.stream->AwaitEvent(source_ready);
    s.Transfer(patch, false, patch.coverage);
    s.status = Snapshot::Pending;
    return true;
  } catch (...) {
    s.Fail(false);
  }
}

bool ImagePixelHistory::Finish(DmaImageRead& image, const Draw& draw, std::stop_token cancel) {
  auto& s = *state_;
  if (s.active != &image || s.status != Snapshot::Pending)
    throw std::logic_error("image edit has no pending snapshot");
  auto& patch = s.patches[s.count];
  bool dirty = false;
  try {
    // A failed backup can never be followed by a destructive submission.
    s.Settle();
    if (s.writing_clean) {
      s.clean->lease = s.clean->lease.PublishAndRead({.original = true,
                                                      .visible = true,
                                                      .valid_payload = true,
                                                      .provenance = s.first->original.ticket});
      s.writing_clean = false;
    }
    if (s.cancel || cancel.stop_requested()) {
      s.Rollback(false);
      s.status = s.count ? Snapshot::Ready : Snapshot::Unavailable;
      return false;
    }
    if (!draw)
      throw std::invalid_argument("missing image edit operation");
    dirty = true;
    s.RestoreClean(patch.coverage);
    const auto draw_area = s.count ? patch.coverage : patch.damage;
    const auto address = patch.source + (draw_area.y - patch.coverage.y) * patch.pitch +
                         (draw_area.x - patch.coverage.x) * 3U;
    const ImagePlaneView target{address,
                                {ImagePlaneKind::Clean, s.first->saved.descriptor.format,
                                 draw_area.width, draw_area.height, patch.pitch},
                                {image.lease.grant().ticket.generation, draw_area.width,
                                 draw_area.height, image.lease.grant().ticket.epoch}};
    if (s.probe.record) {
      const auto pixels = std::uint64_t{draw_area.width} * draw_area.height;
      s.timer.Begin(s.probe, ImagePixelTransfer::InPlace, 7 * pixels, 3 * pixels,
                    s.stream->native_handle(), s.clean->lease.grant().request.padded_bytes,
                    static_cast<std::uint32_t>(s.secondary.load()));
    }
    if (s.observe)
      s.observe(ImagePixelTransfer::InPlace, draw_area.width * 3UL, draw_area.height,
                s.stream->native_handle(), true);
    draw(target, s.stream->native_handle());
    if (s.observe)
      s.observe(ImagePixelTransfer::InPlace, draw_area.width * 3UL, draw_area.height,
                s.stream->native_handle(), false);
    if (s.probe.record)
      s.timer.End(s.stream->native_handle());
    s.Settle();
    if (cancel.stop_requested()) {
      s.Rollback(true);
      s.status = s.count ? Snapshot::Ready : Snapshot::Unavailable;
      return false;
    }
    image.lease = image.lease.PublishAndRead({.original = true,
                                              .visible = true,
                                              .valid_payload = true,
                                              .presentation_only = true,
                                              .provenance = s.first->original.ticket,
                                              .clean = s.clean->lease.grant().ticket});
    s.expected = image.lease.grant().ticket;
    s.used += s.count ? draw_area.width * 3UL * draw_area.height
                      : s.clean->lease.grant().request.padded_bytes;
    ++s.count;
    s.active = nullptr;
    s.status = Snapshot::Ready;
    return true;
  } catch (...) {
    s.Fail(dirty);
  }
}

bool ImagePixelHistory::Undo(DmaImageRead& image) {
  auto& s = *state_;
  if (s.active) {
    if (s.active != &image || s.status != Snapshot::Pending)
      return false;
    s.cancel = true;
    return true;
  }
  if (!s.count || !image || !image.owner->current_context() ||
      image.lease.grant().ticket != s.expected || s.terminal || !image.lease.TryEdit())
    return false;
  s.active = &image;
  try {
    const auto& patch = s.patches[s.count - 1];
    // Restoration has no asynchronous handoff. The retained owner settles
    // this stream before returning the ticket even when callbacks are full.
    const auto access = image.lease.Submit();
    if (access.address != image.address)
      throw std::invalid_argument("undo source address changed");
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
