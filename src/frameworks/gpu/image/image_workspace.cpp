#include "image_workspace.h"
#include "image_workspace_access.h"
#include "image_source_binding.h"
#include "image_transfer_timer.h"
#include "common/system/time_utils.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "pch_std.h"
#include "common/io/file_memory.h"
#include "pch_linux.h"
#include "imported_image_buffer.h"
#include "image_buffer.h"
#include "image_failure.h"
#include "image_product_retirement.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "common/io/noexcept_io.h"

namespace mmltk::frameworks::gpu {
namespace {
/// Expands the existing pixel bounds to include a nonempty damaged region.
void merge_workspace_damage(ImageWorkspaceRegion& result, ImageWorkspaceRegion region) noexcept {
  if (region.x1 >= region.x2 || region.y1 >= region.y2)
    return;
  if (result.x1 >= result.x2 || result.y1 >= result.y2) {
    result = region;
    return;
  }
  result.x1 = std::min(result.x1, region.x1);
  result.y1 = std::min(result.y1, region.y1);
  result.x2 = std::max(result.x2, region.x2);
  result.y2 = std::max(result.y2, region.y2);
}
}  // namespace

void ImageWorkspaceDamage::Regions::Insert(ImageWorkspaceRegion region) noexcept {
  if (region.x1 >= region.x2 || region.y1 >= region.y2)
    return;
  if (coarsened_) {
    merge_workspace_damage(rectangles_[0U], region);
    return;
  }
  for (std::size_t index = 0U; index < count_;) {
    const auto existing = rectangles_[index];
    const bool intersects = region.x1 < existing.x2 && existing.x1 < region.x2 &&
                            region.y1 < existing.y2 && existing.y1 < region.y2;
    const bool rectangular_union = (region.x1 == existing.x1 && region.x2 == existing.x2 &&
                                    region.y1 <= existing.y2 && existing.y1 <= region.y2) ||
                                   (region.y1 == existing.y1 && region.y2 == existing.y2 &&
                                    region.x1 <= existing.x2 && existing.x1 <= region.x2);
    if (!intersects && !rectangular_union) {
      ++index;
      continue;
    }
    merge_workspace_damage(region, existing);
    rectangles_[index] = rectangles_[--count_];
    // The enlarged hull can intersect an earlier rectangle.
    index = 0U;
  }
  if (count_ == rectangles_.size()) {
    for (const auto existing : rectangles_)
      merge_workspace_damage(region, existing);
    count_ = 0U;
    coarsened_ = true;
  }
  rectangles_[count_++] = region;
}

std::span<const ImageWorkspaceRegion> ImageWorkspaceDamage::Regions::Coverage() const noexcept {
  // Preserve one empty rectangle so finalizers still validate empty work.
  return {rectangles_.data(), std::max(count_, std::size_t{1U})};
}

void ImageWorkspaceDamage::Record(ImageWorkspaceContent current,
                                  ImageWorkspaceCoverage coverage) noexcept {
  if (!current.valid() || current == newest_)
    return;
  auto& change = changes_[next_];
  change = {.before = coverage.baseline, .after = current, .full = coverage.full_image};
  for (const auto region : coverage.regions)
    change.regions.Insert(region);
  next_ = (next_ + 1U) % changes_.size();
  count_ = std::min(count_ + 1U, changes_.size());
  newest_ = current;
}

ImageWorkspaceCoverage ImageWorkspaceDamage::Since(ImageWorkspaceContent baseline,
                                                   ImageWorkspaceContent current,
                                                   std::uint64_t allocation) noexcept {
  accumulated_ = {};
  if (!baseline.valid() || baseline.owner != current.owner)
    return {};
  auto cursor = baseline;
  for (std::size_t index = 0U; index < count_ && cursor != current; ++index) {
    const auto& change = changes_[(next_ + changes_.size() - count_ + index) % changes_.size()];
    if (change.before != cursor)
      continue;
    if (change.full)
      return {};
    for (const auto region : change.regions.Coverage())
      accumulated_.Insert(region);
    cursor = change.after;
  }
  if (cursor != current)
    return {};
  return {.allocation_identity = allocation,
          .regions = accumulated_.Coverage(),
          .full_image = false,
          .baseline = baseline};
}

bool ImageWorkspaceLayout::valid() const noexcept {
  const auto maximum = std::numeric_limits<std::size_t>::max();
  return format == ImageFormat::Rgba8 && device >= 0 && device_incarnation != 0U && width != 0U &&
         height != 0U &&
         width <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) &&
         height <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) &&
         std::ranges::any_of(device_uuid, [](auto byte) { return byte != 0U; }) &&
         pitch_bytes >= static_cast<std::size_t>(width) * 4U && alignment_bytes != 0U &&
         (alignment_bytes & (alignment_bytes - 1U)) == 0U &&
         height <= (maximum - offset_bytes) / pitch_bytes &&
         required_allocation_bytes >= offset_bytes + pitch_bytes * height &&
         required_allocation_bytes <=
             static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
}

namespace {
/// Captures a stream execution error for a cleanup path that cannot throw.
[[nodiscard]] std::exception_ptr workspace_release_failure(const char* message) noexcept {
  try {
    throw ImageStreamExecutionFailure(std::make_exception_ptr(std::runtime_error(message)));
  } catch (...) {
    return std::current_exception();
  }
}

/// Imports the supplied memory descriptor and raises the importer's diagnostic on failure.
void initialize_workspace_allocation(ImportedImageBuffer& allocation, DeviceContext context,
                                     const ImageWorkspaceLayout& layout,
                                     mmltk::common::io::ScopedFd memory, std::uint64_t identity) {
  std::string error;
  if (!allocation.Import(std::move(context), std::move(memory), layout, identity, &error))
    throw std::runtime_error(error);
}
}  // namespace

void ImageWorkspace::Owner::Check() const {
  std::scoped_lock lock(mutex_);
  if (failure_)
    std::rethrow_exception(failure_);
  if (closed_)
    throw std::runtime_error("workspace owner is retired");
}

void ImageWorkspace::Owner::Failed(std::exception_ptr failure) noexcept {
  {
    std::scoped_lock lock(mutex_);
    closed_ = true;
    failure_ = combine_image_failures(failure_, std::move(failure));
  }
}

std::exception_ptr ImageWorkspace::Owner::failure() const noexcept {
  std::scoped_lock lock(mutex_);
  return failure_;
}

void ImageWorkspace::Owner::Released(ImageStreamSettlement result) noexcept {
  std::shared_ptr<ImageProductRetirement> producer;
  {
    std::scoped_lock lock(mutex_);
    release_result_ = result;
    release_complete_ = true;
    producer = std::move(responsible_producer_);
  }
  // This is the accepted allocation's direct settlement bookkeeping. Its
  // notification only wakes the producer; no product operation runs here.
  if (producer)
    producer->Released(std::move(result));
  Wake();
}

ImageWorkspace::Retirement::Result ImageWorkspace::Owner::TakeResult() noexcept {
  std::scoped_lock lock(mutex_);
  if (!release_complete_)
    return {};
  return {.complete = true,
          .claimed = !std::exchange(release_claimed_, true),
          .settlement = release_result_};
}

bool ImageWorkspace::Owner::TransferToProducer() noexcept {
  std::scoped_lock lock(mutex_);
  if (release_complete_)
    return false;
  if (responsible_producer_)
    return true;
  if (release_claimed_ || !attached_producer_)
    return false;
  attached_producer_->Acquire();
  responsible_producer_ = attached_producer_;
  release_claimed_ = true;
  return true;
}

void ImageWorkspace::Owner::SetWake(std::shared_ptr<const std::function<void()>> wake) noexcept {
  {
    std::scoped_lock lock(mutex_);
    wake_ = std::move(wake);
  }
  Wake();
}

void ImageWorkspace::Owner::Wake() const noexcept {
  std::shared_ptr<const std::function<void()>> wake;
  {
    std::scoped_lock lock(mutex_);
    if (release_complete_ || product_owner.load(std::memory_order_acquire) != 0U)
      wake = wake_;
  }
  if (wake) {
    try {
      (*wake)();
    } catch (...) {
    }
  }
}

ImageWorkspace::Retirement::Result ImageWorkspace::Retirement::TakeResult() const noexcept {
  return owner_ ? owner_->TakeResult() : Result{.complete = true};
}

bool ImageWorkspace::Retirement::TransferToProducer() const noexcept {
  return owner_ && owner_->TransferToProducer();
}

void ImageWorkspace::Retirement::SetWake(
    std::shared_ptr<const std::function<void()>> wake) const noexcept {
  if (owner_)
    owner_->SetWake(std::move(wake));
}

namespace {
/// Converts clean pixels or composites a required overlay directly into the output while recording
/// transfer observations.
void SubmitTypedOutput(const ImageSourceBinding& binding,
                       const BorrowedImageProductReadView& source, const ImagePlaneView input,
                       const ImagePlaneView destination, const std::uintptr_t stream,
                       ImageTransferTimer& timing) {
  const bool clean = source.plane_count() == 1 || binding.transparent;
  const auto row = destination.descriptor.row_bytes();
  const auto height = destination.descriptor.height;
  if (binding.probe.record) {
    const auto pixels = std::uint64_t{destination.descriptor.width} * height;
    timing.Begin(binding.probe, ImagePixelTransfer::Output, pixels * (clean ? 3 : 7), row * height,
                 stream);
  }
  if (binding.observe_transfer)
    binding.observe_transfer(ImagePixelTransfer::Output, row, height, stream, true);
  if (clean)
    binding.convert(input, destination, stream);
  else {
    if (!binding.compose)
      throw std::invalid_argument(destination.descriptor.format == ImageFormat::Rgb8
                                      ? "typed peer image has no composition operation"
                                      : "typed image has no native composition operation");
    binding.compose(input, source.plane(1).plane(), destination, stream);
  }
  if (binding.probe.record)
    timing.End(stream);
  if (binding.observe_transfer)
    binding.observe_transfer(ImagePixelTransfer::Output, row, height, stream, false);
}

// The receiver owns one ordinary pool grant per completed display image.
// Its peer mapping and sender stream persist across generations. Only the
// sender reads pixels; its fused finalizer writes the remote destination.
/// Reuses a sender mapping to draw into a single outstanding display-device pool grant.
class PeerImageOutput final {
public:
  /// Imports the destination pool in the display context and creates the receiver readiness event.
  PeerImageOutput(const DeviceDmaPool& target, const DeviceContext& context)
      : pool_(target.ImportContext(context)), ready_(context.CreateEvent()) {}

  /// Releases the readiness event through its owning display context.
  ~PeerImageOutput() { pool_->context().DestroyEvent(ready_); }

  /// Reserves a slot for aligned RGB pixels, orders sender writes and enqueues receiver
  /// observation.
  void Submit(const ImageSourceBinding& binding, const BorrowedImageProductReadView& source,
              ImageStream& receiver, std::uintptr_t completion, ImageTransferTimer& timing) {
    if (pending_)
      throw std::logic_error("peer image output already in flight");
    if (!writer_ || sender_ != binding.pool() || !sender_context_ ||
        *sender_context_ != binding.pool()->context()) {
      if (writer_ && !writer_->Close())
        throw std::runtime_error("peer image mapping did not retire");
      writer_.reset();
      issuing_.reset();
      sender_ = binding.pool();
      sender_context_ = sender_->context();
      issuing_.emplace(*sender_context_);
      pool_->context().Bind();
      writer_ = std::make_unique<DeviceDmaPool::PeerWriter>(*sender_, *pool_);
    }
    const auto input = binding.clean();
    const auto width = input.descriptor.width, height = input.descriptor.height;
    const auto pixels = std::uint64_t{width} * height * 3;
    const auto bytes = (pixels + 3U) & ~std::uint64_t{3};
    if (!pixels || bytes > kDmaSlotBytes)
      throw std::invalid_argument("peer image exceeds a source slot");
    const DmaRequest request{.key = {.generation = source.plane(0).revision(),
                                     .useful_bytes = static_cast<std::uint32_t>(bytes)},
                             .view = {{SourceLayout::Packed, SourceChannels::Rgb, SourceElement::U8,
                                       width, height, width * 3U},
                                      0,
                                      static_cast<std::uint32_t>(bytes)},
                             .padded_bytes = kDmaSlotBytes,
                             // No producer epoch or cache entry: display output is never a capture
                             // Latest candidate or a dataset cache hit.
                             .producer = DmaProducer::Cuda};
    auto retained = DmaImageRead::Retain<Read>();
    retained->pool = pool_;
    auto read = std::shared_ptr<DmaImageRead>(retained, &retained->image);
    pool_->context().Bind();
    pending_ = pool_->Reserve(request);
    if (!pending_)
      throw std::runtime_error("display GPU has no available source slot");
    output_ = {.read = read,
               .view = request.view,
               .convert = binding.convert,
               .compose = binding.compose,
               .transparent = true,
               .release_observer = binding.release_observer,
               .qualification = binding.qualification};
    read_ = std::move(read);
    read_->owner = pool_.get();
    const auto access = pending_.Submit();
    submitted_ = true;
    read_->address = access.address;
    const auto handle = reinterpret_cast<CUstream>(receiver.native_handle());
    if (bytes != pixels)
      ensure_cuda_driver_ok(cuMemsetD8Async(access.address + pixels, 0, bytes - pixels, handle),
                            "initialize peer sampling tail");
    const auto address =
        writer_->Begin(pending_, access.address, static_cast<std::uint32_t>(bytes), handle);
    receiver.Record(ready_);
    sender_->context().Bind();
    issuing_->AwaitEvent(ready_);
    issuing_->Await(source);
    const ImagePlaneView destination{address,
                                     {ImagePlaneKind::Clean, ImageFormat::Rgb8, width, height,
                                      width * 3U, 0, static_cast<std::size_t>(bytes)}};
    SubmitTypedOutput(binding, source, input, destination, issuing_->native_handle(), timing);
    writer_->Publish(reinterpret_cast<CUstream>(issuing_->native_handle()));
    pool_->context().Bind();
    writer_->Observe(handle, reinterpret_cast<CUevent>(completion));
  }

  /// Reports sender execution status, treating an unused sender stream as already complete.
  ImageStreamSettlement Settle() noexcept {
    return issuing_ ? issuing_->Settle() : ImageStreamSettlement{.completion_reached = true};
  }

  /// Publishes a successful output borrow, discards settled work or quarantines an uncertain write.
  ImageStreamSettlement Finish(bool complete, bool publish, ImageSourceBinding& result) noexcept {
    if (!pending_)
      return {.completion_reached = true};
    if (!complete) {
      if (writer_)
        writer_->Quarantine();
      pending_.Quarantine();
      return {.completion_reached = false};
    }
    try {
      pool_->context().Bind();
      if (submitted_) {
        if (publish) {
          writer_->Acknowledge();
          read_->lease = pending_.PublishAndRead(
              {.original = true,
               .visible = true,
               .valid_payload = true,
               .initialized_bytes = pending_.grant().request.key.useful_bytes});
          result = std::move(output_);
        } else {
          writer_->DiscardSettled();
          pending_.Complete({.original = true, .visible = true});
        }
      } else
        pending_ = {};
      submitted_ = false;
      output_ = {};
      read_.reset();
      return {.completion_reached = true};
    } catch (...) {
      if (writer_)
        writer_->Quarantine();
      pending_.Quarantine();
      return {.completion_reached = false, .failure = std::current_exception()};
    }
  }

  /// Releases peer mappings only when no grant remains pending.
  bool Close() noexcept { return !pending_ && (!writer_ || writer_->Close()); }

private:
  /// Couples a published display read to the imported pool's lifetime.
  struct Read final {
    /// Keeps the destination slot owner alive through the final image borrow.
    std::shared_ptr<DeviceDmaPool> pool;
    /// Exposes the published destination address and grant through an aliasing shared pointer.
    DmaImageRead image;
  };

  /// Display-side pool receiving one grant per output image.
  std::shared_ptr<DeviceDmaPool> pool_;
  /// Orders sender access after receiver initialization of the destination.
  std::uintptr_t ready_{};
  /// Identifies the source pool associated with the cached peer mapping.
  DeviceDmaPool* sender_{};
  /// Detects context replacement and retains the sender's execution environment.
  std::optional<DeviceContext> sender_context_;
  /// Persistent stream executing source conversion and remote writes.
  std::optional<ImageStream> issuing_;
  /// Maps receiver storage for the current sender and tracks publication boundaries.
  std::unique_ptr<DeviceDmaPool::PeerWriter> writer_;
  /// Holds the destination reservation through acknowledgment or safe discard.
  DeviceDmaPool::Lease pending_;
  /// Retains the pending image until its grant becomes readable.
  std::shared_ptr<DmaImageRead> read_;
  /// Prepares the transparent sampling binding returned on successful publication.
  ImageSourceBinding output_;
  /// Distinguishes a submitted grant from a reservation still safe to cancel.
  bool submitted_{};
};
}  // namespace

/// Owns one workspace's mappings, access arbitration and in-flight display output.
struct ImageWorkspace::State final {
  /// Selects default or injected memory operations and retains the requested layout.
  State(std::shared_ptr<Owner> lifetime, ImageWorkspaceLayout requested, const Operations* injected)
      : owner(std::move(lifetime)),
        layout(std::move(requested)),
        operations(
            injected
                ? *injected
                : Operations{&initialize_workspace_allocation,
                             [](ImportedImageBuffer& buffer) noexcept { return buffer.Release(); },
                             [](const ImportedImageBuffer& buffer, DeviceContext import_context) {
                               return buffer.ImportAlias(std::move(import_context));
                             }}) {}

  /// Validates the layout, maps a size-sealed access record and creates display execution
  /// resources.
  void Initialize(DeviceContext source, std::optional<DeviceExecution> execution) {
    identity = next_image_allocation_identity();
    if (!layout.valid())
      throw std::invalid_argument("workspace layout is invalid");
    auto descriptor = common::io::create_sized_memfd("mmltk-workspace-access",
                                                     sizeof(ImageWorkspaceAccessSignal));
    if (!descriptor)
      throw std::runtime_error("workspace access allocation failed");
    access_descriptor = std::move(*descriptor);
    auto mapping = common::io::MappedByteRegion::map_shared(access_descriptor.get(),
                                                            sizeof(ImageWorkspaceAccessSignal));
    if (!mapping)
      throw std::runtime_error("workspace access mapping failed");
    access_mapping = std::move(*mapping);
    *access_signal() = {.allocation_identity = identity};
    if (common::io::seal_memfd_size(access_descriptor.get()))
      throw std::runtime_error("workspace access sealing failed");
    context.emplace(source.OnDevice(layout.device, std::move(execution)));
    stream.emplace(*context);
    context->Bind();
    completion = context->CreateEvent();
  }

  /// Destroys the display and producer events in their respective contexts.
  ~State() {
    if (context)
      context->DestroyEvent(completion);
    if (producer_context)
      producer_context->DestroyEvent(producer_completion);
  }

  /// Keeps directly sampled pixels and their release observer alive.
  ImageSourceBinding sampled;
  /// Identifies receipts for samples containing a reversible in-place edit.
  bool sampled_edit{};
  /// Identifies samples drawn into the display pool by a peer.
  bool sampled_peer{};
  /// Defers dropping the sample until outstanding users release it.
  bool retire_sample{};
  /// Steady-clock timestamp in nanoseconds when observed composition became available.
  std::uint64_t composition_ns{};

  /// Drops sampled bindings and invalidates the local and shared generation.
  void InvalidateContent() noexcept {
    sampled = {};
    sampled_edit = sampled_peer = retire_sample = false;
    write_invalidated = true;
    content_valid = false;
    revision = 0U;
    std::atomic_ref{access_signal()->generation}.store(0U, std::memory_order_relaxed);
  }

  /// Clears proof of bounded writes for workspaces that require copying.
  void InvalidatePadding() noexcept {
    if (layout.direct_sampling)
      return;
    access_signal()->padding_generation = 0U;
    access_signal()->bounded_width = 0U;
    access_signal()->bounded_height = 0U;
  }

  /// Claims an empty or available allocation under a fresh epoch and rejects epoch exhaustion.
  bool ReservePhysicalWrite() {
    auto gate = std::atomic_ref{access_signal()->access};
    auto expected = gate.load(std::memory_order_acquire);
    const auto role = expected & kWorkspaceAccessMask;
    if (role != kWorkspaceAccessEmpty && role != kWorkspaceAccessAvailable)
      return false;
    const auto epoch = expected & ~kWorkspaceAccessMask;
    if ((epoch & ~kWorkspaceAccessRevoked) >
        kWorkspaceAccessRevoked - 2U * (kWorkspaceAccessMask + 1U))
      throw std::overflow_error("workspace physical access epoch exhausted");
    if (!gate.compare_exchange_strong(expected,
                                      epoch + kWorkspaceAccessMask + 1U + kWorkspaceAccessWriting,
                                      std::memory_order_acq_rel))
      return false;
    std::atomic_ref{access_signal()->terminal_read_complete}.store(0U, std::memory_order_release);
    write_reserved = true;
    write_invalidated = false;
    return true;
  }

  /// Publishes the next physical role while suppressing availability after withdrawal.
  void PublishAccess(std::uint64_t role) noexcept {
    if (role == kWorkspaceAccessAvailable && withdrawn.load(std::memory_order_acquire))
      role = kWorkspaceAccessEmpty;
    auto gate = std::atomic_ref{access_signal()->access};
    const auto epoch = gate.load(std::memory_order_relaxed) & ~kWorkspaceAccessMask;
    gate.store(epoch | role, std::memory_order_release);
  }

  /// Cancels an unsubmitted reservation and restores prior availability only for untouched pixels.
  bool CancelPhysicalWrite() noexcept {
    if (!write_reserved || pending_source)
      return false;
    if (write_invalidated) {
      revision = 0U;
      content = {};
      content_valid = false;
      width = height = 0U;
    }
    write_reserved = false;
    PublishAccess(revision != 0U ? kWorkspaceAccessAvailable : kWorkspaceAccessEmpty);
    return true;
  }

  /// Invokes a snapshot of the selected wake callback and contains exceptions.
  static void InvokeWake(
      const std::atomic<std::shared_ptr<const std::function<void()>>>& selected) noexcept {
    if (const auto sink = selected.load(std::memory_order_acquire)) {
      try {
        (*sink)();
      } catch (...) {
      }
    }
  }

  /// Wakes the display only when its hold has cleared and physical access allows writing.
  void NotifyDisplayAvailable() const noexcept {
    if (display_held.load(std::memory_order_acquire))
      return;
    const auto role = std::atomic_ref{access_signal()->access}.load(std::memory_order_acquire) &
                      kWorkspaceAccessMask;
    if (role != kWorkspaceAccessEmpty && role != kWorkspaceAccessAvailable)
      return;
    InvokeWake(display_availability_sink);
  }

  /// Revokes future reads and closes unconsumed backing while preserving a winning reader's
  /// custody.
  void Withdraw() noexcept {
    std::scoped_lock lock(access);
    auto gate = std::atomic_ref{access_signal()->access};
    auto expected =
        gate.fetch_or(kWorkspaceAccessRevoked, std::memory_order_acq_rel) | kWorkspaceAccessRevoked;
    if ((expected & kWorkspaceAccessMask) == kWorkspaceAccessAvailable)
      // A winning external reader retains custody through settlement.
      static_cast<void>(gate.compare_exchange_strong(
          expected, (expected & ~kWorkspaceAccessMask) | kWorkspaceAccessEmpty,
          std::memory_order_acq_rel));
    pending_memory.reset();
    withdrawn.store(true, std::memory_order_release);
  }

  /// Tracks product attachment, failures and eventual release independently of the physical state.
  std::shared_ptr<Owner> owner;
  /// Execution context bound to the display device.
  std::optional<DeviceContext> context;
  /// Immutable geometry and import requirements of this allocation.
  const ImageWorkspaceLayout layout;
  /// Memory import, alias and release functions selected at construction.
  const Operations operations;
  /// Display stream for backing initialization and local finalization.
  std::optional<ImageStream> stream;
  /// Retains the primary import of the display allocation.
  std::shared_ptr<ImportedImageBuffer> allocation = std::make_shared<ImportedImageBuffer>();
  /// Optional alternate producer context on the same device.
  std::optional<DeviceContext> producer_context;
  /// Alias exposing the display allocation in the producer context.
  std::shared_ptr<ImportedImageBuffer> producer_allocation;
  /// Orders drawing through the alternate producer mapping.
  std::optional<ImageStream> producer_stream;
  /// Event recorded after producer-context writes.
  std::uintptr_t producer_completion = 0U;
  /// Reuses display transfer buffers for clean-only and two-plane products.
  std::array<std::unique_ptr<ImageProductBuffer>, 2U> transfers;
  /// Optional path for direct writes from another device into display pool storage.
  std::unique_ptr<PeerImageOutput> peer_output;
  /// Retains a quarantined input after submission failure with uncertain completion.
  std::optional<BorrowedImageProductReadView> unsettled_source;
  /// Counts source access until all finalization work has settled.
  std::optional<ImageProductReadCompletion> pending_source;
  /// Identifies which owned stream must settle the current draw.
  ImageStream* pending_execution = nullptr;
  /// Defers transfer measurement until successful completion is known.
  ImageTransferTimer transfer_timer;
  /// Product identity to publish if the outstanding draw succeeds.
  ImageWorkspaceContent pending_content{};
  /// Logical width in pixels awaiting publication.
  std::uint32_t pending_width = 0U;
  /// Logical height in rows awaiting publication.
  std::uint32_t pending_height = 0U;
  /// Signals that the stream callback has reached the owner notification point.
  std::atomic_bool completion_notified{false};

  /// Combines peer settlement with local results, publishing valid pixels or quarantining
  /// unresolved reads.
  void FinishPending(ImageStreamSettlement& settled, bool publish) noexcept {
    if (peer_output) {
      settled.Join(peer_output->Settle());
      settled.Join(peer_output->Finish(settled.completion_reached,
                                       publish && !settled.failure && !retire_sample, sampled));
    }
    transfer_timer.Complete(settled.completion_reached && !settled.failure && publish);
    if (!pending_source)
      return;
    if (!settled.completion_reached) {
      InvalidatePadding();
      pending_source->Quarantine();
      owner->Failed(settled.failure
                        ? settled.failure
                        : workspace_release_failure("workspace completion was not established"));
      return;
    }
    if (publish && !settled.failure && !retire_sample) {
      width = pending_width;
      height = pending_height;
      content = pending_content;
      if (sampled.release_observer)
        composition_ns = common::system::steady_clock_now_ns();
      content_valid = true;
      revision = content.revision;
      std::atomic_ref{access_signal()->generation}.store(content.revision,
                                                         std::memory_order_relaxed);
    } else {
      InvalidatePadding();
      if (sampled.read)
        InvalidateContent();
      content = {};
      content_valid = false;
      revision = 0U;
      width = height = 0U;
    }
    write_invalidated = false;
    write_reserved = false;
    PublishAccess(content_valid ? kWorkspaceAccessAvailable : kWorkspaceAccessEmpty);
    pending_execution = nullptr;
    pending_source->Complete();
    pending_source.reset();
  }

  /// Display-context event for ordering readers after local writes.
  std::uintptr_t completion = 0U;
  /// Event selected for the latest submitted output in either context.
  std::uintptr_t completed_event = 0U;
  /// Stable allocation identifier shared with importers.
  std::uint64_t identity = 0U;
  /// Owns the file descriptor exported for access coordination.
  mmltk::common::io::ScopedFd access_descriptor;
  /// Holds queued backing until producer admission or withdrawal.
  mmltk::common::io::ScopedFd pending_memory;
  /// Maps the shared access record for the lifetime of this allocation.
  common::io::MappedByteRegion access_mapping;

  /// Borrows the access record from the live shared mapping.
  [[nodiscard]] ImageWorkspaceAccessSignal* access_signal() const noexcept {
    return static_cast<ImageWorkspaceAccessSignal*>(access_mapping.address());
  }

  /// Keeps the allocation reserved for display even after physical writing finishes.
  std::atomic_bool display_held{false};
  /// Tracks exclusive physical write ownership.
  bool write_reserved = false;
  /// Prevents restoring overwritten content when a writer cancels.
  bool write_invalidated = false;
  /// Wakes the producer when completion or a physical release permits progress.
  std::atomic<std::shared_ptr<const std::function<void()>>> availability_sink;
  /// Notifies display scheduling when the allocation may be reused.
  std::atomic<std::shared_ptr<const std::function<void()>>> display_availability_sink;
  /// Published generation visible to observers, zero without usable pixels.
  std::atomic<std::uint64_t> revision{0U};
  /// Identifies the product and revision associated with the stored pixels.
  ImageWorkspaceContent content{};
  /// Guards sampling and reuse of the recorded content.
  bool content_valid = false;
  /// Serializes local mapping, write and publication transitions.
  mutable std::mutex access;
  /// Logical width of the finished image in pixels.
  std::uint32_t width = 0U;
  /// Logical height of the finished image in pixels.
  std::uint32_t height = 0U;
  /// Indicates that backing import and initial pixel clearing succeeded.
  std::atomic_bool admitted{false};
  /// Records revocation of the workspace for future use.
  std::atomic_bool withdrawn{false};
  /// Retains all dependent resources if physical release cannot be proved.
  ReservedCudaRetirement terminal;
};

ImageWorkspace::ImageWorkspace(DeviceContext source, ImageWorkspaceLayout layout,
                               std::optional<DeviceExecution> execution,
                               const Operations* operations)
    : state_(std::make_shared<State>(std::make_shared<Owner>(), std::move(layout), operations)) {
  try {
    state_->Initialize(std::move(source), std::move(execution));
  } catch (...) {
    std::rethrow_exception(Release(std::current_exception()));
  }
}

ImageWorkspace::~ImageWorkspace() noexcept {
  static_cast<void>(Release());
}

std::shared_ptr<ImageWorkspace> ImageWorkspace::Create(DeviceContext context,
                                                       ImageWorkspaceLayout layout,
                                                       std::optional<DeviceExecution> execution) {
  return Create(std::move(context), std::move(layout), std::move(execution), nullptr);
}

std::shared_ptr<ImageWorkspace> ImageWorkspace::Create(DeviceContext context,
                                                       ImageWorkspaceLayout layout,
                                                       std::optional<DeviceExecution> execution,
                                                       const Operations* operations) {
  auto result = std::shared_ptr<ImageWorkspace>(
      new ImageWorkspace(std::move(context), std::move(layout), std::move(execution), operations));
  return result;
}

std::exception_ptr ImageWorkspace::Release(std::exception_ptr initiating) noexcept {
  if (!state_)
    return initiating;
  auto settled = Settle();
  auto failure = combine_image_failures(initiating, settled.failure);
  bool safe = settled.completion_reached;
  if (safe) {
    try {
      if (state_->context)
        state_->context->Bind();
      for (auto& transfer : state_->transfers)
        transfer.reset();
      if (state_->peer_output && !state_->peer_output->Close())
        throw std::runtime_error("workspace peer output release failed");
      state_->peer_output.reset();
      if (state_->producer_allocation) {
        const auto released = state_->operations.release(*state_->producer_allocation);
        if (released != cudaSuccess ||
            state_->producer_allocation->release_failure() != cudaSuccess)
          throw std::runtime_error("workspace producer mapping release failed");
        state_->producer_allocation.reset();
      }
      state_->producer_stream.reset();
      if (state_->producer_context)
        state_->producer_context->DestroyEvent(std::exchange(state_->producer_completion, 0U));
      const auto released = state_->allocation.use_count() == 1U
                                ? state_->operations.release(*state_->allocation)
                                : cudaSuccess;
      safe = released == cudaSuccess && state_->allocation->release_failure() == cudaSuccess;
      if (!safe)
        failure = combine_image_failures(
            failure, workspace_release_failure("workspace allocation release failed"));
    } catch (...) {
      safe = false;
      failure = combine_image_failures(failure, std::current_exception());
    }
  }
  auto owner = state_->owner;
  if (!safe) {
    if (!failure)
      failure = workspace_release_failure("workspace completion was not established");
    // Retain display context, producer mappings, streams, transfers and reads.
    owner->Failed(failure);
    auto retention = std::move(state_->terminal.lease);
    std::move(retention).Install(TerminalCudaCustody::Share(std::move(state_)), cudaErrorUnknown);
  } else {
    state_.reset();
  }
  owner->Released({.completion_reached = safe, .failure = failure});
  return failure;
}

void ImageWorkspace::CheckOwner() const {
  state_->owner->Check();
}

ImageWorkspace::Retirement ImageWorkspace::ObserveRetirement() const noexcept {
  return Retirement{state_->owner};
}

const ImageWorkspaceLayout& ImageWorkspace::layout() const noexcept {
  return state_->layout;
}

std::uint64_t ImageWorkspace::identity() const noexcept {
  return state_->identity;
}

std::size_t ImageWorkspace::allocation_bytes() const noexcept {
  return layout().required_allocation_bytes;
}

ImageStorageFootprint ImageWorkspace::StorageFootprint() const noexcept {
  std::scoped_lock lock(state_->access);
  ImageStorageFootprint result;
  for (const auto& transfer : state_->transfers) {
    if (!transfer)
      continue;
    const auto storage = transfer->StorageFootprint();
    result.device_bytes += storage.device_bytes;
    result.pinned_bytes += storage.pinned_bytes;
  }
  if (!state_->transfers[0U])
    result.device_bytes += state_->allocation->allocation_size();
  return result;
}

void ImageWorkspace::Attach(std::uint64_t product_owner,
                            std::shared_ptr<ImageProductRetirement> producer) {
  CheckOwner();
  bool changed;
  {
    std::scoped_lock lock(state_->access);
    std::scoped_lock owner_lock(state_->owner->mutex_);
    if (product_owner == 0U ||
        (state_->owner->product_owner != 0U && state_->owner->product_owner != product_owner))
      throw std::invalid_argument("workspace allocation already belongs to another product slot");
    changed = state_->owner->product_owner.exchange(product_owner, std::memory_order_acq_rel) !=
              product_owner;
    state_->owner->attached_producer_ = std::move(producer);
  }
  if (changed)
    state_->owner->Wake();
}

bool ImageWorkspace::admitted() const noexcept {
  return state_->admitted.load(std::memory_order_acquire);
}

bool ImageWorkspace::retired() const noexcept {
  if (state_->withdrawn.load(std::memory_order_acquire))
    return true;
  {
    std::scoped_lock lock(state_->owner->mutex_);
    if (!state_->owner->closed_)
      return false;
  }
  // Failure retirement resolves the same physical race as replacement.
  state_->Withdraw();
  return true;
}

void ImageWorkspace::Withdraw() noexcept {
  state_->Withdraw();
}

std::uint64_t ImageWorkspace::revision() const noexcept {
  return state_->revision.load(std::memory_order_acquire);
}

bool ImageWorkspace::Contains(ImageWorkspaceContent content) const noexcept {
  std::scoped_lock lock(state_->access);
  return content.valid() && state_->content_valid && state_->content == content;
}

ImageWorkspaceContent ImageWorkspace::Content() const noexcept {
  std::scoped_lock lock(state_->access);
  return state_->content;
}

ImagePlaneView ImageWorkspace::plane(std::uint32_t width, std::uint32_t height) const {
  if (!admitted() || state_->allocation->empty() || width == 0U || height == 0U ||
      width > layout().width || height > layout().height)
    throw std::invalid_argument("workspace logical extent exceeds capacity");
  return {state_->allocation->data(),
          {ImagePlaneKind::Clean, ImageFormat::Rgba8, width, height, layout().pitch_bytes},
          {identity(), layout().width, layout().height, identity()}};
}

mmltk::common::io::ScopedFd ImageWorkspace::ExportAccessDescriptor() const {
  mmltk::common::io::ScopedFd descriptor(
      ::fcntl(state_->access_descriptor.get(), F_DUPFD_CLOEXEC, 0));
  if (descriptor.get() < 0)
    throw std::runtime_error("workspace access descriptor duplication failed");
  return descriptor;
}

ImagePlaneView ImageWorkspace::ProducerPlane(const DeviceContext& context, std::uint32_t width,
                                             std::uint32_t height) {
  std::scoped_lock lock(state_->access);
  state_->InvalidatePadding();
  return ProducerPlaneLocked(context, width, height);
}

void ImageWorkspace::InvalidatePadding() noexcept {
  if (layout().direct_sampling)
    return;
  std::scoped_lock lock(state_->access);
  state_->InvalidatePadding();
}

ImagePlaneView ImageWorkspace::ProducerPlaneLocked(const DeviceContext& context,
                                                   std::uint32_t width, std::uint32_t height) {
  auto result = plane(width, height);
  if (context == *state_->context)
    return result;
  if (context.device() != layout().device)
    throw std::invalid_argument("workspace producer belongs to another device");
  if (!state_->producer_context || *state_->producer_context != context ||
      !state_->producer_stream || state_->producer_completion == 0U) {
    std::exception_ptr completed_failure;
    if (state_->producer_allocation) {
      const auto settled = state_->producer_stream
                               ? state_->producer_stream->Settle()
                               : ImageStreamSettlement{.completion_reached = true};
      if (!settled.completion_reached) {
        const auto failure = combine_image_failures(
            workspace_release_failure("workspace producer mapping is unsettled"), settled.failure);
        state_->owner->Failed(failure);
        std::rethrow_exception(failure);
      }
      completed_failure = settled.failure;
      const auto released = state_->operations.release(*state_->producer_allocation);
      if (released != cudaSuccess ||
          state_->producer_allocation->release_failure() != cudaSuccess) {
        const auto failure = combine_image_failures(
            completed_failure,
            workspace_release_failure("workspace producer mapping release failed"));
        state_->owner->Failed(failure);
        std::rethrow_exception(failure);
      }
      // CLEANUP-IGNORE: Producer rebinding and final detach release under different settlement/failure policies and context lifetimes.
      state_->producer_allocation.reset();
    }
    state_->producer_stream.reset();
    if (state_->producer_context)
      state_->producer_context->DestroyEvent(std::exchange(state_->producer_completion, 0U));
    state_->producer_context.reset();
    if (completed_failure)
      std::rethrow_exception(completed_failure);
    state_->producer_allocation = state_->operations.alias(*state_->allocation, context);
    state_->producer_context = context;
    state_->producer_stream.emplace(context);
    state_->producer_completion = context.CreateEvent();
  }
  result.data = state_->producer_allocation->data();
  return result;
}

bool ImageWorkspace::WriteAvailable() const noexcept {
  if (!admitted() || state_->display_held.load(std::memory_order_acquire))
    return false;
  const auto access =
      std::atomic_ref{state_->access_signal()->access}.load(std::memory_order_acquire);
  return (access & kWorkspaceAccessMask) == kWorkspaceAccessEmpty ||
         (access & kWorkspaceAccessMask) == kWorkspaceAccessAvailable;
}

bool ImageWorkspace::FinalizationPending() const noexcept {
  std::scoped_lock lock(state_->access);
  return bool(state_->pending_source);
}

ImageWorkspace::AccessObservation ImageWorkspace::ObserveAccess() const noexcept {
  std::scoped_lock lock(state_->access);
  return {
    .access = std::atomic_ref{state_->access_signal()->access}.load(std::memory_order_acquire),
    .generation =
        std::atomic_ref{state_->access_signal()->generation}.load(std::memory_order_relaxed),
    .display_held = state_->display_held.load(std::memory_order_acquire),
    .write_reserved = state_->write_reserved,
    .completion_pending = bool(state_->pending_source),
  };
}

bool ImageWorkspace::ReserveWrite() {
  if (!admitted())
    return false;
  std::unique_lock lock(state_->access, std::try_to_lock);
  if (!lock.owns_lock() || state_->display_held.load(std::memory_order_acquire))
    return false;
  return state_->ReservePhysicalWrite();
}

void ImageWorkspace::InvalidateWrite() noexcept {
  std::scoped_lock lock(state_->access);
  if (!state_->write_reserved)
    return;
  state_->InvalidateContent();
}

void ImageWorkspace::CancelWrite() noexcept {
  ImageWorkspaceContent expired;
  {
    std::scoped_lock lock(state_->access);
    if (!state_->CancelPhysicalWrite())
      return;
    if (state_->retire_sample)
      expired = state_->content;
  }
  if (expired.valid())
    RetireSample(expired);
  State::InvokeWake(state_->availability_sink);
  state_->NotifyDisplayAvailable();
}

bool ImageWorkspace::ReserveDisplayWrite() {
  std::scoped_lock lock(state_->access);
  if (!admitted() || state_->display_held.load(std::memory_order_acquire))
    return false;
  if (!state_->ReservePhysicalWrite())
    return false;
  state_->display_held.store(true, std::memory_order_release);
  return true;
}

ImageWorkspace::DisplayWriteState ImageWorkspace::DisplayWriteFor(
    ImageWorkspaceContent content) const noexcept {
  std::scoped_lock lock(state_->access);
  if (!state_->display_held.load(std::memory_order_acquire))
    return DisplayWriteState::Unreserved;
  if (!content.valid())
    return DisplayWriteState::Mismatched;
  if (state_->pending_source && state_->pending_content == content)
    return DisplayWriteState::Finalizing;
  if (state_->content_valid && state_->content == content)
    return DisplayWriteState::Complete;
  return DisplayWriteState::Mismatched;
}

void ImageWorkspace::CancelDisplayWrite() noexcept {
  bool held, cancelled;
  {
    std::scoped_lock lock(state_->access);
    held = state_->display_held.load(std::memory_order_acquire);
    cancelled = held && state_->CancelPhysicalWrite();
  }
  // Physical cancellation wakes its producer while the display still holds
  // the slot. Releasing that hold publishes availability to both owners.
  if (cancelled)
    State::InvokeWake(state_->availability_sink);
  if (held)
    state_->display_held.store(false, std::memory_order_release);
  if (held) {
    ImageWorkspaceContent expired;
    {
      std::scoped_lock lock(state_->access);
      if (state_->retire_sample)
        expired = state_->content;
    }
    if (expired.valid())
      RetireSample(expired);
  }
  State::InvokeWake(state_->availability_sink);
  state_->NotifyDisplayAvailable();
}

std::uint64_t ImageWorkspace::product_owner() const noexcept {
  return state_->owner->product_owner.load(std::memory_order_acquire);
}

void ImageWorkspace::SetDisplayAvailabilitySink(
    std::shared_ptr<const std::function<void()>> sink) noexcept {
  state_->display_availability_sink.store(std::move(sink), std::memory_order_release);
}

void ImageWorkspace::Detach(std::uint64_t product_owner) {
  {
    std::scoped_lock lock(state_->access);
    std::scoped_lock owner_lock(state_->owner->mutex_);
    if (state_->owner->product_owner == product_owner) {
      state_->owner->product_owner = 0U;
      state_->owner->attached_producer_.reset();
    } else if (state_->owner->product_owner != 0U)
      throw std::invalid_argument("workspace detachment owner mismatch");
  }
  State::InvokeWake(state_->display_availability_sink);
}

bool ImageWorkspace::Acquired(std::uint64_t generation) const noexcept {
  return generation != 0U &&
         (std::atomic_ref{state_->access_signal()->access}.load(std::memory_order_acquire) &
          kWorkspaceAccessMask) == kWorkspaceAccessReading &&
         std::atomic_ref{state_->access_signal()->generation}.load(std::memory_order_relaxed) ==
             generation;
}

bool ImageWorkspace::TerminalReadComplete(std::uint64_t generation) const noexcept {
  const auto complete = std::atomic_ref{state_->access_signal()->terminal_read_complete}.load(
      std::memory_order_acquire);
  return (complete & kWorkspaceAccessRevoked) != 0U && Acquired(generation) &&
         complete ==
             std::atomic_ref{state_->access_signal()->access}.load(std::memory_order_acquire);
}

ImageSourceBinding ImageWorkspace::SampledSource() const {
  std::scoped_lock lock(state_->access);
  if (!state_->content_valid)
    throw std::logic_error("image workspace has no completed physical product");
  return state_->sampled;
}

void ImageWorkspace::RetireSample(ImageWorkspaceContent requested) noexcept {
  ImageSourceBinding released;
  std::scoped_lock lock(state_->access);
  if (!state_->sampled.read ||
      (state_->pending_source ? state_->pending_content : state_->content) != requested)
    return;
  state_->retire_sample = true;
  if (state_->pending_source || state_->write_reserved ||
      state_->display_held.load(std::memory_order_acquire))
    return;
  auto access = std::atomic_ref{state_->access_signal()->access};
  auto expected = access.load(std::memory_order_acquire);
  if ((expected & kWorkspaceAccessMask) == kWorkspaceAccessAvailable &&
      !access.compare_exchange_strong(expected,
                                      (expected & ~kWorkspaceAccessMask) | kWorkspaceAccessEmpty,
                                      std::memory_order_acq_rel))
    return;
  if ((expected & kWorkspaceAccessMask) == kWorkspaceAccessReading)
    return;
  released = std::move(state_->sampled);
  state_->InvalidateContent();
}

ImageReadReceipt ImageWorkspace::ReadReceipt(std::uint64_t transfer,
                                             std::uint64_t publication) const {
  const auto& binding = state_->sampled;
  ImageReadReceipt receipt{state_->content.revision,    identity(),
                           allocation_bytes(),          bool(binding.read),
                           state_->sampled_edit,        state_->composition_ns,
                           layout().device_incarnation, transfer};
  receipt.publication = publication;
  receipt.peer = state_->sampled_peer;
  if (binding.read) {
    const auto& grant = binding.read->lease.grant();
    receipt.sampled_epoch = grant.ticket.epoch;
    receipt.sampled_generation = grant.ticket.generation;
    receipt.sampled_revision = grant.revision;
    receipt.sampled_slot = grant.ticket.slot;
    receipt.sampled_offset = grant.offset + binding.view.offset;
    receipt.sampled_span = binding.view.covered_bytes(grant.request.key.useful_bytes);
  }
  return receipt;
}

void ImageWorkspace::ObserveSubmission(std::uint64_t generation, std::uint64_t transfer,
                                       std::uint64_t publication) noexcept {
  try {
    ImageReadObserver observer;
    ImageReadReceipt receipt{};
    {
      std::scoped_lock lock(state_->access);
      observer = state_->sampled.release_observer;
      if (!observer || !Acquired(generation))
        return;
      receipt = ReadReceipt(transfer, publication);
      receipt.submission = true;
    }
    (*observer)(receipt);
  } catch (...) {
  }
}

void ImageWorkspace::CompleteRead(std::uint64_t generation, std::uint64_t transfer,
                                  std::uint64_t publication) {
  ImageSourceBinding released;
  ImageReadObserver observer;
  ImageReadReceipt receipt{};
  {
    std::scoped_lock lock(state_->access);
    if (!Acquired(generation))
      throw std::runtime_error("workspace read settlement generation mismatch");
    auto access = std::atomic_ref{state_->access_signal()->access};
    auto expected = access.load(std::memory_order_acquire);
    const auto role = state_->retire_sample || (expected & kWorkspaceAccessRevoked) != 0U
                          ? kWorkspaceAccessEmpty
                          : kWorkspaceAccessAvailable;
    if ((expected & kWorkspaceAccessMask) != kWorkspaceAccessReading ||
        !access.compare_exchange_strong(expected, (expected & ~kWorkspaceAccessMask) | role,
                                        std::memory_order_release))
      throw std::runtime_error("workspace read settlement lost physical custody");
    state_->display_held.store(false, std::memory_order_release);
    if (state_->sampled.qualification)
      state_->sampled.qualification->released(
          state_->content.revision, state_->content_valid &&
                                        !(expected & kWorkspaceAccessRevoked) && transfer &&
                                        publication);
    observer = state_->sampled.release_observer;
    if (observer) {
      try {
        receipt = ReadReceipt(transfer, publication);
      } catch (...) {
        observer.reset();
      }
    }
    if (state_->sampled.read && role == kWorkspaceAccessEmpty) {
      released = std::move(state_->sampled);
      state_->InvalidateContent();
    }
  }
  if (observer) {
    try {
      (*observer)(receipt);
    } catch (...) {
    }
  }
  State::InvokeWake(state_->availability_sink);
}

void ImageWorkspace::SetAvailabilitySink(
    std::shared_ptr<const std::function<void()>> sink) noexcept {
  state_->availability_sink.store(std::move(sink), std::memory_order_release);
}

bool ImageWorkspace::QueueAllocation(mmltk::common::io::ScopedFd memory) {
  std::scoped_lock lock(state_->access);
  std::scoped_lock owner_lock(state_->owner->mutex_);
  if (state_->owner->closed_ || state_->withdrawn.load(std::memory_order_acquire))
    return false;
  if (memory.get() < 0 || state_->pending_memory.get() >= 0 || admitted())
    throw std::invalid_argument("workspace allocation descriptor is unavailable or duplicated");
  state_->pending_memory = std::move(memory);
  return true;
}

void ImageWorkspace::Admit(std::uint64_t allocation_identity, std::uint64_t device_incarnation) {
  std::unique_lock lock(state_->access);
  std::unique_lock owner_lock(state_->owner->mutex_);
  if (state_->owner->failure_)
    std::rethrow_exception(state_->owner->failure_);
  if (state_->owner->closed_ || state_->withdrawn.load(std::memory_order_acquire))
    throw std::runtime_error("workspace owner is retired");
  if (allocation_identity != identity() || device_incarnation != layout().device_incarnation ||
      state_->admitted)
    throw std::invalid_argument("workspace admission identity mismatch or duplicate");
  bool initializing_pixels = false;
  try {
    state_->context->Bind();
    state_->operations.initialize(*state_->allocation, *state_->context, layout(),
                                  std::move(state_->pending_memory), identity());
    // Both direct and copied WebGPU views expose every capacity texel. Initialize
    // once, before producers receive an alias; pitched byte padding is not a texel.
    initializing_pixels = true;
    state_->stream->ClearPlane({state_->allocation->data(),
                                {ImagePlaneKind::Clean, ImageFormat::Rgba8, layout().width,
                                 layout().height, layout().pitch_bytes}});
    state_->stream->Synchronize();
    state_->admitted = true;
  } catch (...) {
    auto failure = std::current_exception();
    state_->withdrawn.store(true, std::memory_order_release);
    if (initializing_pixels) {
      const auto settled = state_->stream->Settle();
      failure = combine_image_failures(failure, settled.failure);
      if (!settled.completion_reached) {
        owner_lock.unlock();
        state_->owner->Failed(failure);
        std::rethrow_exception(failure);
      }
    }
    const auto released = state_->operations.release(*state_->allocation);
    owner_lock.unlock();
    lock.unlock();
    if (released != cudaSuccess || state_->allocation->release_failure() != cudaSuccess) {
      failure = combine_image_failures(
          failure, workspace_release_failure("workspace import cleanup failed"));
      state_->owner->Failed(failure);
    }
    std::rethrow_exception(failure);
  }
}

ImageStreamSettlement ImageWorkspace::Settle() noexcept {
  if (!state_)
    return {.completion_reached = true};
  std::unique_lock lock(state_->access);
  const bool pending = bool(state_->pending_source);
  auto settled =
      state_->stream ? state_->stream->Settle() : ImageStreamSettlement{.completion_reached = true};
  if (state_->producer_stream) {
    const auto producer = state_->producer_stream->Settle();
    settled.Join(producer);
  }
  state_->FinishPending(settled, true);
  if (const auto failure = state_->owner->failure()) {
    settled.completion_reached = false;
    settled.failure = combine_image_failures(settled.failure, failure);
  }
  settled.completion_reached = settled.completion_reached && !state_->unsettled_source;
  if (!settled.completion_reached) {
    if (!settled.failure)
      settled.failure = workspace_release_failure("workspace completion was not established");
    state_->owner->Failed(settled.failure);
  }
  const bool available = pending && !state_->pending_source;
  lock.unlock();
  if (available)
    state_->NotifyDisplayAvailable();
  return settled;
}

void ImageWorkspace::Complete() {
  CheckOwner();
  std::unique_lock lock(state_->access);
  if (!state_->pending_source || !state_->completion_notified.load(std::memory_order_acquire))
    return;
  // The notification executes before CUDA returns from the host callback.
  // Settlement on the execution owner proves that physical return as well.
  auto settled = state_->pending_execution->Settle();
  state_->FinishPending(settled, true);
  const bool available = !state_->pending_source;
  lock.unlock();
  // CUDA's callback wakes the producer to settle its work. Presentation
  // independently waits for the resulting writable, completed workspace.
  if (available)
    state_->NotifyDisplayAvailable();
  if (settled.failure)
    std::rethrow_exception(settled.failure);
  if (!settled.completion_reached)
    CheckOwner();
}

void ImageWorkspace::ConfigurePeerOutput(const DeviceDmaPool& pool) {
  std::scoped_lock lock(state_->access);
  if (admitted() || state_->peer_output || pool.backing().uuid != layout().device_uuid ||
      !layout().direct_sampling)
    throw std::invalid_argument(
        "peer image output requires an unadmitted local sampling allocation");
  state_->peer_output = std::make_unique<PeerImageOutput>(pool, *state_->context);
}

void ImageWorkspace::Finalize(BorrowedImageProductReadView source, ImageWorkspaceCoverage coverage,
                              const ImageWorkspaceFinalize& finalize,
                              ImageSourceBinding presentation) {
  CheckOwner();
  std::unique_lock lock(state_->access);
  if (state_->pending_source)
    return;
  if (!admitted() || !source.valid() || state_->unsettled_source)
    throw std::invalid_argument("workspace source is unavailable");
  const auto clean = source.plane(0U).plane();
  const bool edited = bool(presentation.read);
  const auto binding = presentation.read ? std::move(presentation) : source.plane(0U).binding();
  const bool peer = binding.typed() && source.plane(0).device() != layout().device;
  if (binding.typed() &&
      (!binding.valid() || !layout().direct_sampling ||
       (peer ? !state_->peer_output : binding.pool()->backing().uuid != layout().device_uuid)))
    throw std::invalid_argument("typed source requires an admitted graphics sampling route");
  const ImageWorkspaceContent content{clean.allocation.owner, source.plane(0U).revision()};
  const bool expands_initialized =
      clean.descriptor.width > state_->width || clean.descriptor.height > state_->height;
  if (!coverage.baseline.valid() || coverage.baseline != state_->content ||
      coverage.baseline.owner != content.owner || expands_initialized ||
      coverage.allocation_identity != identity())
    coverage.full_image = true;
  if (!state_->write_reserved && !state_->ReservePhysicalWrite())
    throw std::runtime_error("workspace physical generation is acquired");
  state_->InvalidateContent();
  const auto& descriptor = clean.descriptor;
  auto* signal = state_->access_signal();
  std::uint64_t padding = 0U;
  if (!layout().direct_sampling) {
    // Suspend the old proof before any operation can touch this allocation.
    // Matching bounded work may restore it only under this exclusive write.
    if (signal->bounded_width == descriptor.width && signal->bounded_height == descriptor.height)
      padding = signal->padding_generation;
    state_->InvalidatePadding();
  }
  ImageStream* execution = &*state_->stream;
  std::uintptr_t completion = state_->completion;
  try {
    auto destination = plane(clean.descriptor.width, clean.descriptor.height);
    bool bounded_transfer = false;
    const bool aliases_destination =
        source.plane_count() == 1U && clean.allocation.identity == identity();
    if (source.plane(0U).device() == layout().device) {
      const auto context = source.plane(0U).context();
      destination = ProducerPlaneLocked(context, clean.descriptor.width, clean.descriptor.height);
      if (state_->producer_context && *state_->producer_context == context) {
        execution = &*state_->producer_stream;
        completion = state_->producer_completion;
      }
      context.Bind();
      execution->Await(source);
    } else if (!peer) {
      const auto index = source.plane_count() - 1U;
      auto& transfer = state_->transfers[index];
      if (!transfer) {
        auto storage = std::make_unique<ImageProductBuffer>(
            *state_->context,
            index == 0U ? ImageProductLayout::Clean : ImageProductLayout::CleanAndSemantic);
        if (index == 0U)
          storage->AdoptExternalPlane(state_->allocation, allocation_bytes(), destination);
        transfer = std::move(storage);
      }
      source = transfer->CopyDisplayFrom(*execution, std::move(source), coverage);
      bounded_transfer = index == 0U;
      state_->context->Bind();
    }
    const auto input = source.plane(0U).plane();
    ImageWorkspaceFinalizeCoverage finalization{coverage};
    state_->sampled.release_observer = binding.release_observer;
    state_->sampled.qualification = binding.qualification;
    if (peer) {
      state_->context->Bind();
      state_->peer_output->Submit(binding, source, *execution, completion, state_->transfer_timer);
      state_->sampled_peer = true;
    } else if (binding.typed()) {
      if (!binding.pool()->current_context())
        throw std::runtime_error("typed finalization lost its CUDA context");
      if (binding.sampleable() && (binding.transparent || source.plane_count() == 1)) {
        // The external timeline protects the immutable buffer itself. There
        // is no semantic image or converted clean copy on this path.
        state_->sampled = binding;
        state_->sampled_edit = edited;
      } else {
        if (edited)
          throw std::logic_error("an edited source lost its graphics range");
        SubmitTypedOutput(binding, source, input, destination, execution->native_handle(),
                          state_->transfer_timer);
      }
    } else if (!aliases_destination && input.data != destination.data) {
      if (!finalize)
        throw std::invalid_argument("workspace finalization policy is unavailable");
      finalize(input, source.plane_count() == 2U ? source.plane(1U).plane() : ImagePlaneView{},
               destination, finalization, execution->native_handle());
    } else {
      // CopyDisplayFrom writes bounded 2D descriptors. An aliased raw writer
      // can use the complete pitched allocation.
      finalization.writes_within_extent = bounded_transfer;
    }
    if (!layout().direct_sampling && finalization.writes_within_extent) {
      const auto gate = std::atomic_ref{signal->access}.load(std::memory_order_relaxed);
      signal->padding_generation =
          padding ? padding : (gate & ~(kWorkspaceAccessMask | kWorkspaceAccessRevoked));
      signal->bounded_width = descriptor.width;
      signal->bounded_height = descriptor.height;
    }
    state_->pending_source.emplace(std::move(source));
    state_->pending_execution = execution;
    state_->pending_content = content;
    state_->pending_width = clean.descriptor.width;
    state_->pending_height = clean.descriptor.height;
    state_->completion_notified.store(false, std::memory_order_release);
    // The event covers GPU writes. Recording it before the host callback keeps
    // their completion independent of the callback's scheduling and return.
    // Publication and read retirement still require the owner to settle both.
    execution->Record(completion);
    execution->Notify([state = state_.get()] {
      state->completion_notified.store(true, std::memory_order_release);
      State::InvokeWake(state->availability_sink);
    });
    state_->completed_event = completion;
  } catch (...) {
    const auto failure = std::current_exception();
    state_->InvalidatePadding();
    state_->content = {};
    state_->width = state_->height = 0U;
    auto settled = execution->Settle();
    state_->FinishPending(settled, false);
    if (!settled.completion_reached) {
      if (source.valid()) {
        source.Quarantine();
        state_->unsettled_source.emplace(std::move(source));
      }
      state_->owner->Failed(combine_image_failures(failure, settled.failure));
    } else {
      state_->write_reserved = false;
      state_->PublishAccess(kWorkspaceAccessEmpty);
    }
    execution->RethrowAfterSettlement(failure);
  }
  lock.unlock();
  Complete();
}

/// Pairs the captured display view with its workspace and source read lifetime.
struct BorrowedImageWorkspace::Lease final {
  /// Pins the product generation from which the display output was made.
  BorrowedImageProductReadView source;
  /// Retains the physical allocation and its execution contexts.
  std::shared_ptr<ImageWorkspace> workspace;
  /// Captures the sampled or imported pixels chosen at borrow time.
  ImagePlaneView plane;
  /// Records the completed workspace generation seen by this reader.
  std::uint64_t revision = 0U;
};

BorrowedImageWorkspace::BorrowedImageWorkspace() noexcept = default;
BorrowedImageWorkspace::~BorrowedImageWorkspace() = default;
BorrowedImageWorkspace::BorrowedImageWorkspace(BorrowedImageWorkspace&&) noexcept = default;
BorrowedImageWorkspace& BorrowedImageWorkspace::operator=(BorrowedImageWorkspace&&) noexcept =
    default;

BorrowedImageWorkspace::BorrowedImageWorkspace(BorrowedImageProductReadView source,
                                               std::shared_ptr<ImageWorkspace> workspace) {
  if (!source.valid() || !workspace ||
      !workspace->Contains(
          {source.plane(0U).plane().allocation.owner, source.plane(0U).revision()}))
    return;
  const auto descriptor = source.plane(0U).plane().descriptor;
  const auto sampled = workspace->SampledSource();
  const auto plane =
      sampled.typed() ? sampled.clean() : workspace->plane(descriptor.width, descriptor.height);
  const auto revision = workspace->revision();
  lease_ = std::make_unique<Lease>(std::move(source), std::move(workspace), plane, revision);
}

bool BorrowedImageWorkspace::valid() const noexcept {
  return lease_ && lease_->source.valid();
}

ImagePlaneView BorrowedImageWorkspace::plane() const noexcept {
  return valid() ? lease_->plane : ImagePlaneView{};
}

const ImageWorkspaceLayout& BorrowedImageWorkspace::layout() const {
  if (!valid())
    throw std::invalid_argument("workspace borrow is unavailable");
  return lease_->workspace->layout();
}

std::uint64_t BorrowedImageWorkspace::identity() const noexcept {
  return valid() ? lease_->workspace->identity() : 0U;
}

std::uint64_t BorrowedImageWorkspace::revision() const noexcept {
  return valid() ? lease_->revision : 0U;
}

std::size_t BorrowedImageWorkspace::allocation_bytes() const noexcept {
  return valid() ? lease_->workspace->allocation_bytes() : 0U;
}

std::unique_ptr<ImageProductReadCompletion> BorrowedImageWorkspace::TakeCompletion() && {
  if (!valid())
    throw std::invalid_argument("workspace borrow is unavailable");
  return std::make_unique<ImageProductReadCompletion>(std::move(lease_->source));
}

void ImageStream::Await(const BorrowedImageWorkspace& source) {
  if (!source.valid())
    throw std::invalid_argument("workspace borrow is unavailable");
  AwaitEvent(source.lease_->workspace->state_->completed_event);
}
}  // namespace mmltk::frameworks::gpu
