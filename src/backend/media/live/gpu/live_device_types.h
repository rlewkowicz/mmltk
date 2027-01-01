#pragma once
#include "backend/media/capture/capture_types.h"
#include "backend/media/live/live_frame_id.h"
#include "backend/media/live/live_capture_geometry.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/cuda/resource_owner_command_authority.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "backend/media/live/ingress/live_capture.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "common/math/checked_arithmetic.h"
#include <atomic>
#include <limits>
#include <mutex>
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include "live_slot_state.h"
#include "live_gpu_publication.h"

namespace mmltk::frameworks::gpu {
class PinnedHostBuffer;
}

namespace mmltk::backend::media::live {
/// Provides capture session identities and filled-slot metadata for device frames.
namespace capture = mmltk::backend::media::capture;
/// Supplies CUDA command authority, device bindings and retained image reads.
namespace gpu = mmltk::frameworks::gpu;

namespace detail {
/// Identifies the device selection that a nested Live command can safely reuse.
struct ActiveLiveCudaContext final {
  /// Distinguishes the resource worker that entered this scope.
  std::uintptr_t worker = 0U;
  /// Borrows the failure owner's context to distinguish physical runs.
  void* owner = nullptr;
  /// Records the selected GPU ordinal or a negative value outside a scope.
  int device = -1;
};

/// Tracks the active physical owner binding independently on each calling thread.
extern thread_local ActiveLiveCudaContext active_live_cuda_context;
}  // namespace detail

/// Preserves the first CUDA failure for commands and escaped allocations even after the run
/// detaches.
class LiveCudaReleaseStatus final {
public:
  /// Install the physical owner's callback for the first recorded failure.
  explicit LiveCudaReleaseStatus(gpu::CudaDeviceOwner owner) : owner_(owner) {}

  /// Read the first observed CUDA failure or success while none has been recorded.
  [[nodiscard]] cudaError_t status() const noexcept {
    return failure_.load(std::memory_order_acquire);
  }

  /// Lazily share the primary interoperability context and throw on a different device request.
  [[nodiscard]] std::shared_ptr<const gpu::DeviceContext> retain_context(int device);
  /// Remove the run callback while preserving the retained context and failure receipt.
  void detach() noexcept;
  /// Latch and report the first error through the attached owner or the fatal diagnostic path after
  /// detachment.
  void record(cudaError_t) noexcept;

private:
  /// Serializes context creation and failure callback access with detachment.
  std::mutex mutex_;
  /// Receives physical failure notifications only while the run remains attached.
  gpu::CudaDeviceOwner owner_;
  /// Keeps the original primary device context available to escaped allocations.
  std::shared_ptr<const gpu::DeviceContext> context_;
  /// Publishes one failure across every sharing command and retained reader.
  std::atomic<cudaError_t> failure_{cudaSuccess};
};

/// Owns device handles that can outlive the physical run and retire on an unrelated thread.
class LiveRetainedCudaStorage final {
public:
  /// Groups the allocation, synchronization handles and context for joint retirement.
  struct Handles {
    /// Retain the original context before adding device resources.
    explicit Handles(std::shared_ptr<const gpu::DeviceContext> owner) noexcept
        : context(std::move(owner)) {}

    /// Keeps the allocation's primary context alive through cleanup or terminal retention.
    std::shared_ptr<const gpu::DeviceContext> context;
    /// Optionally owns a command stream using these device resources.
    cudaStream_t stream{};
    /// Optionally marks readiness of the retained data.
    cudaEvent_t event{};
    /// Manages reusable device backing and any pending replacement cleanup.
    gpu::CudaHighWaterAllocation<void*> allocation;
  };

  /// Retain a matching device context through the required shared release owner.
  LiveRetainedCudaStorage(int device, std::shared_ptr<LiveCudaReleaseStatus> status);
  /// Release settled handles under their allocation context, restore the caller and quarantine any
  /// unresolved handles on failure.
  ~LiveRetainedCudaStorage() noexcept;

  /// Borrow mutable resource handles for setup and use within this owner's lifetime.
  Handles& handles() noexcept { return *handles_; }

private:
  /// Carries the run's first failure beyond owner detachment.
  std::shared_ptr<LiveCudaReleaseStatus> status_;
  /// Preallocates custody for handles whose cleanup cannot be proved.
  gpu::ReservedCudaRetirement retirement_;
  /// Keeps dependent handles together if release must transfer to terminal ownership.
  std::shared_ptr<Handles> handles_;
};
class LivePhysicalCudaContext;

/// Scopes a resource owner's CUDA command, reusing an identical nested selection and recording
/// restoration errors.
class LiveCudaCommandScope final {
public:
  /// Prevent duplicate restoration of an entered command by copy construction.
  LiveCudaCommandScope(const LiveCudaCommandScope&) = delete;
  /// Disallow replacement of an active device selection by copy assignment.
  LiveCudaCommandScope& operator=(const LiveCudaCommandScope&) = delete;
  /// Keep callback targets and thread-local context ownership fixed for the scope's lifetime.
  LiveCudaCommandScope(LiveCudaCommandScope&&) = delete;
  /// Prevent move assignment from displacing an obligation to restore the calling thread.
  LiveCudaCommandScope& operator=(LiveCudaCommandScope&&) = delete;
  /// Restore an outer device selection and report the first command or restoration failure.
  ~LiveCudaCommandScope() noexcept;
  /// Require valid command authority, a matching device scope and no recorded local error.
  [[nodiscard]] explicit operator bool() const noexcept;
  /// Return the supplied CUDA status and propagate only this scope's first failure.
  [[nodiscard]] cudaError_t Record(cudaError_t status) noexcept;
  /// Record a numeric runtime status using the same first-failure policy.
  [[nodiscard]] cudaError_t Record(std::int32_t status) noexcept;
  /// Throw allocation refusal during permitted crop preparation and otherwise record the CUDA
  /// status.
  [[nodiscard]] cudaError_t Allocation(cudaError_t status);
  /// Treat only new allocation failure as potentially recoverable and record teardown or
  /// replacement errors normally.
  [[nodiscard]] cudaError_t RecordReplacement(gpu::CudaReleaseReceipt receipt);
  /// Grow an already settled pinned buffer, returning false on refusal and recording CUDA
  /// exceptions.
  [[nodiscard]] bool TryPrepareSettledPinned(gpu::PinnedHostBuffer&, std::size_t bytes);

  /// Read this scope's earliest recorded command status.
  [[nodiscard]] cudaError_t status() const noexcept { return first_status_; }

  /// Return the first error or require both a valid scope and proven settlement for success.
  [[nodiscard]] cudaError_t completion(bool settled) const noexcept {
    if (first_status_ != cudaSuccess)
      return first_status_;
    return settled && *this ? cudaSuccess : cudaErrorUnknown;
  }

private:
  /// Enter the borrowed command context and select its device unless a matching scope is active.
  explicit LiveCudaCommandScope(const LivePhysicalCudaContext& context) noexcept;
  /// Borrows the physical run's command and failure authority for the scope lifetime.
  const LivePhysicalCudaContext* context_ = nullptr;
  /// Retains command access while the device is selected.
  gpu::ResourceOwnerCommandScope command_{};
  /// Prevents later cleanup errors from masking an earlier command failure.
  cudaError_t first_status_ = cudaSuccess;
  /// Allows a matching worker, owner and device to reuse the outer device selection.
  bool nested_ = false;
  /// Ensures restoration retries cannot replace the original failure reported on scope exit.
  bool finalizing_ = false;
  /// Owns the device selection and restoration for a nonnested command.
  gpu::CudaDeviceScope device_{gpu::CudaDeviceOwner{}};
  /// Requires clearing the thread-local identity when the installing scope ends.
  bool owns_active_context_ = false;
  friend class LivePhysicalCudaContext;
};

/// Keeps partially created RGBA slot resources visible until the owner settles submitting and
/// borrowing streams.
struct LiveRgbaTarget final {
  /// Runs producer commands for the target on a nonblocking stream.
  cudaStream_t stream{};
  /// Signals completion of queued target writes without recording elapsed time.
  cudaEvent_t ready{};
  /// Holds the optional pitched device allocation for color and alpha bytes.
  CUdeviceptr rgba{};
  /// Measures the target row stride in bytes including device padding.
  std::size_t pitch{};
  /// Create the stream then readiness event, retaining partial handles for cleanup on failure.
  void Create(LiveCudaCommandScope&, const char* stream_error, const char* event_error);
  /// Allocate pitched RGBA storage once or return true for existing storage without checking its
  /// dimensions.
  [[nodiscard]] bool Allocate(LiveCudaCommandScope&, std::uint32_t width, std::uint32_t height);
  /// Destroy synchronization handles and free pixels after producer and reader completion is
  /// established.
  void ReleaseSettled(LiveCudaCommandScope&) noexcept;
};

/// Shares one physical owner's command identity, CUDA ordinal and failure authority with dependent
/// workers.
class LivePhysicalCudaContext final {
public:
  /// Create an unbound context that cannot authorize valid device work.
  LivePhysicalCudaContext() noexcept = default;
  /// Bind a resource worker and device API, optionally sharing an existing release status.
  LivePhysicalCudaContext(gpu::ResourceOwnerCommandBinding command, gpu::CudaDeviceOwner device,
                          gpu::CudaDeviceApi api,
                          std::shared_ptr<LiveCudaReleaseStatus> release = {});

  /// Borrow the shared physical failure receipt used by retained allocations.
  [[nodiscard]] const std::shared_ptr<LiveCudaReleaseStatus>& release_status() const noexcept {
    return release_;
  }

  /// Require a command binding, nonnegative device, failure callback and device access functions.
  [[nodiscard]] bool valid() const noexcept;
  /// Read the GPU ordinal fixed by the physical run.
  [[nodiscard]] int device() const noexcept;
  /// Enter a command scope that must finish before this context is destroyed.
  [[nodiscard]] LiveCudaCommandScope scope() const noexcept;

  /// Copy the binding with recoverable allocation refusal enabled for tentative crop resources.
  [[nodiscard]] LivePhysicalCudaContext for_crop_preparation() const noexcept {
    auto preparation = *this;
    preparation.permit_capacity_refusal_ = true;
    return preparation;
  }

  /// Enter delegated access under the supplied primary worker binding.
  [[nodiscard]] gpu::ResourceOwnerCommandScope delegate(
      const gpu::ResourceOwnerCommandBinding& primary) const noexcept {
    return command_.EnterDelegated(primary);
  }

  /// Forward a device status through the shared run failure channel when attached.
  void Record(cudaError_t status) const noexcept;

private:
  /// Enter as an authorized worker or request the mandated owner thread scope.
  [[nodiscard]] gpu::ResourceOwnerCommandScope EnterCommand() const noexcept;
  /// Identifies the worker permitted to issue resource operations.
  gpu::ResourceOwnerCommandBinding command_{};
  /// Binds CUDA device selection to the physical run's reporting context.
  gpu::CudaDeviceOwner device_{};
  /// Provides the device query and selection operations used by command scopes.
  gpu::CudaDeviceApi api_{};
  /// Shares first-failure tracking with every dependent binding and escaped allocation.
  std::shared_ptr<LiveCudaReleaseStatus> release_;
  /// Allows a refused crop allocation to leave the previous configuration intact.
  bool permit_capacity_refusal_ = false;
  friend class LiveCudaCommandScope;
};

/// Synchronize upload work and claim eligible slots for retirement, leaving acquired readers
/// responsible for their own return.
[[nodiscard]] inline std::optional<SlotState> retire_live_slot(LiveCudaCommandScope& scope,
                                                               std::atomic<std::uint32_t>& state,
                                                               const cudaStream_t stream) noexcept {
  bool synchronized = static_cast<bool>(scope);
  if (scope && stream != nullptr)
    synchronized = scope.Record(cudaStreamSynchronize(stream)) == cudaSuccess;
  // The composing stream belongs to the acquired reader. Settling the upload
  // stream permits that reader to return its slot after admission closes.
  if (slot_state_is(state, SlotState::Acquired))
    return std::nullopt;
  if (!claim_live_slot_retirement(state))
    return std::nullopt;
  return synchronized ? SlotState::Free : SlotState::Terminal;
}

/// Retire each claimable slot and publish its free or terminal disposition.
template <class Slot, class Publish>
void retire_live_slots(LiveCudaCommandScope& scope, Slot* const slots, const std::uint32_t count,
                       Publish&& publish) noexcept {
  for (std::uint32_t index = 0U; index < count; ++index) {
    Slot& slot = slots[index];
    if (const auto state = retire_live_slot(scope, slot.state, slot.target.stream))
      std::forward<Publish>(publish)(slot, *state);
  }
}

/// Claim a reader-owned slot for completion or record a CUDA failure on missing or invalid
/// ownership.
[[nodiscard]] inline bool claim_acquired_live_slot(std::atomic<std::uint32_t>* const state,
                                                   const LivePhysicalCudaContext& cuda) noexcept {
  if (state != nullptr && claim_live_slot(*state, SlotState::Acquired))
    return true;
  cuda.Record(cudaErrorUnknown);
  return false;
}

/// Wait for a nonnull stream and record any synchronization failure in the current command scope.
void synchronize_live_cuda_stream(LiveCudaCommandScope& scope, cudaStream_t stream) noexcept;
/// Destroy an event and retain its handle on failure for later retirement.
void destroy_live_cuda_event(LiveCudaCommandScope& scope, cudaEvent_t& event) noexcept;
/// Destroy a stream, recording failure without clearing an unreleased handle.
void destroy_live_cuda_stream(LiveCudaCommandScope& scope, cudaStream_t& stream) noexcept;
/// Free device memory and clear its address only on successful release.
void free_live_cuda_allocation(LiveCudaCommandScope& scope, CUdeviceptr& allocation) noexcept;
struct DeviceFrameView;

/// Carries frame provenance and source geometry independently of device pixel pointers.
struct DeviceFrameMetadata {
  /// Identifies this processed frame even when reusing an earlier capture.
  LiveFrameId frame{};
  /// Preserves the original camera or screen sequence through crop reprocessing.
  std::uint64_t capture_sequence{};
  /// Identifies the physical capture session and generation that supplied the pixels.
  capture::CaptureSessionIdentity capture_identity{};
  /// Indexes the original capture slot independently of the processing slot.
  std::uint32_t capture_slot = 0U;
  /// Carries the source pixel format before conversion to clean channels.
  std::uint32_t capture_pixel_format = 0U;
  /// Describes the actual red and blue ordering in clean device storage.
  gpu::SourceChannels clean_order = gpu::SourceChannels::Bgr;
  /// Selects the channel order requested for downstream source conversion.
  gpu::SourceChannels requested_order = gpu::SourceChannels::Bgr;
  /// Specifies the visible pixel region used for processing and manual overlay sampling.
  capture::CaptureRegion region{};
  /// Maps sampled pixels and active crops back to the full source.
  LiveFrameGeometry capture{};
  /// Records the original capture timestamp in nanoseconds.
  std::uint64_t captured_ns = 0U;
  /// Records source production time in nanoseconds.
  std::uint64_t produced_ns = 0U;
  /// Preserves the validated source arrival for freshness and timing decisions.
  capture::SourceArrival arrival{};
  /// Flags an incomplete captured frame carried through processing.
  bool short_frame = false;
  /// Identifies direct physical input eligible for capture reporting.
  bool physical_capture{};

  /// Mark desktop input physical only for direct, nonneutral transfers outside preview mode.
  void desktop_transfer(bool direct, bool neutral) noexcept {
    physical_capture = direct && !neutral && !capture.preview;
  }

  /// Copy identity, timestamps and format from a filled lease, recognizing complete USB VRAM
  /// transfers as physical.
  [[nodiscard]] static DeviceFrameMetadata Captured(
      const capture::FilledCaptureSlotLease& lease) noexcept;
  /// Extract value metadata without retaining the view's pixel or event pointers.
  [[nodiscard]] static DeviceFrameMetadata From(const DeviceFrameView& view) noexcept;
  /// Attach borrowed storage, byte pitch and synchronization to metadata using the region size as
  /// the initialized extent.
  [[nodiscard]] DeviceFrameView View(std::uint32_t slot, CUdeviceptr pixels,
                                     std::size_t pitch_bytes, VisualExtent allocation,
                                     std::size_t bytes, cudaEvent_t ready,
                                     cudaStream_t stream) const noexcept;
};

/// Borrows clean byte pixels from a pitched allocation whose initialized image starts at its top
/// left.
struct DeviceFrameView final : DeviceFrameMetadata {
  /// Counts the three color components of a clean image.
  static constexpr std::size_t channels = 3;
  /// Identifies the processing buffer independently of the original capture slot.
  std::uint32_t slot = 0U;
  /// Points to the first visible device pixel after any crop offset.
  CUdeviceptr pixels = 0U;
  /// Measures the distance between device rows in bytes.
  std::size_t pitch_bytes = 0U;
  /// Counts visible pixel columns.
  std::uint32_t width = 0U;
  /// Counts visible pixel rows.
  std::uint32_t height = 0U;
  /// Borrows the event that consumers must observe before reading the pixels.
  cudaEvent_t ready = nullptr;
  /// Identifies the producer stream associated with this view.
  cudaStream_t stream = nullptr;
  /// Borrows the exact pool-backed reader retained by the enclosing lease and any cropped aliases.
  const gpu::DmaImageRead* source{};
  /// Points to the retained producer generation when this frame has a matching device publication.
  const detail::DeviceFrameGeneration* publication{};
  /// Borrows the shared device admission state used to arm a consumer.
  detail::DeviceFrameAdmission* admission{};
  /// Keeps publication state alive while an independent reader can still use it.
  std::shared_ptr<const void> admission_owner;
  /// Borrows the producer's device visibility timestamp for optional correlation.
  const std::uint64_t* visibility_stamp{};
  /// Locates the top-left pixel of the initialized image in device memory.
  CUdeviceptr allocation_base{};
  /// Bounds available storage dimensions in pixels before selecting a visible crop.
  VisualExtent allocation_extent{};
  /// Limits valid reads to pixel dimensions already populated by the producer.
  VisualExtent initialized_extent{};
  /// Measures accessible storage from the allocation base in bytes.
  std::size_t allocation_bytes{};

  /// Return the horizontal byte step of one for planar storage or three for packed pixels.
  [[nodiscard]] std::size_t pixel_stride() const noexcept {
    return source && source->lease.grant().request.view.shape.layout == gpu::SourceLayout::Planar
               ? 1U
               : channels;
  }

  /// Return bytes remaining from the visible pointer or zero outside the backing allocation.
  [[nodiscard]] std::size_t remaining_bytes() const noexcept {
    if (pixels < allocation_base || pixels - allocation_base >= allocation_bytes)
      return 0;
    return allocation_bytes - static_cast<std::size_t>(pixels - allocation_base);
  }

  /// Check identities, channel layout, presence of a readiness event and overflow-safe pitched
  /// bounds within initialized storage.
  [[nodiscard]] bool valid() const noexcept {
    const auto stride = pixel_stride();
    if ((requested_order != gpu::SourceChannels::Rgb &&
         requested_order != gpu::SourceChannels::Bgr) ||
        (clean_order != gpu::SourceChannels::Rgb && clean_order != gpu::SourceChannels::Bgr) ||
        (source && (!*source || source->lease.grant().request.view.shape.channels != clean_order)))
      return false;
    if (!frame.valid() || !capture_identity.valid() || !allocation_base || !ready || !pitch_bytes ||
        !width || !height || !capture.sampled.fits_within(capture.source_extent) ||
        initialized_extent.width > allocation_extent.width ||
        initialized_extent.height > allocation_extent.height ||
        std::size_t{allocation_extent.width} * stride > pitch_bytes)
      return false;
    const auto span =
        common::math::pitched_span_bytes(height, pitch_bytes, std::size_t{width} * stride);
    if (!span || span > remaining_bytes() ||
        span - 1 > std::numeric_limits<CUdeviceptr>::max() - pixels)
      return false;
    const auto offset = pixels - allocation_base;
    const auto col = offset % pitch_bytes;
    return col % stride == 0 && col / stride + width <= initialized_extent.width &&
           offset / pitch_bytes + height <= initialized_extent.height;
  }
};

/// Shares immutable device frame access through the last consumer, including cropped aliases.
using DeviceFrameLease = std::shared_ptr<const DeviceFrameView>;

/// Alias an unscaled compatible subregion without copying, returning empty for invalid mappings or
/// preview requests.
[[nodiscard]] inline DeviceFrameLease crop_device_frame(DeviceFrameLease source,
                                                        const LiveFrameGeometry& geometry) {
  if (!source || !source->valid())
    return {};
  const auto sampled = geometry.sampled;
  if (geometry.preview || geometry.identity != source->capture.identity ||
      geometry.source_extent != source->capture.source_extent ||
      geometry.source != source->capture.source)
    return {};
  const auto parent = source->capture.sampled;
  if (parent.width != source->width || parent.height != source->height || sampled.x < parent.x ||
      sampled.y < parent.y)
    return {};
  const VisualRegion local{sampled.x - parent.x, sampled.y - parent.y, sampled.width,
                           sampled.height};
  if (!local.fits_within({source->width, source->height}))
    return {};
  if (geometry == source->capture)
    return source;

  /// Pairs a cropped view with the parent lease that prevents slot reuse.
  struct Read {
    /// Adjusts the visible pointer and geometry without inventing a new producer generation.
    DeviceFrameView view;
    /// Pins the original frame and its exact underlying read grant.
    DeviceFrameLease source;
  };

  auto cropped = std::make_shared<Read>(Read{*source, source});
  auto& view = cropped->view;
  view.pixels += local.y * view.pitch_bytes + std::size_t{local.x} * view.pixel_stride();
  // A stationary alias has no matching producer generation of its own.
  view.publication = nullptr;
  view.capture = geometry;
  view.region = {0, 0, local.width, local.height};
  view.width = local.width;
  view.height = local.height;
  return {std::move(cropped), &view};
}

inline DeviceFrameMetadata DeviceFrameMetadata::Captured(
    const capture::FilledCaptureSlotLease& lease) noexcept {
  return {.frame = {lease.identity().session, lease.sequence()},
          .capture_sequence = lease.sequence(),
          .capture_identity = lease.identity(),
          .capture_slot = lease.slot(),
          .capture_pixel_format = lease.pixel_format(),
          .region = lease.region(),
          .captured_ns = lease.capture_ns(),
          .produced_ns = lease.produced_ns(),
          .arrival = lease.arrival(),
          .short_frame = lease.short_frame(),
          .physical_capture =
              lease.transport() == capture::CaptureTransport::UsbVramDma && !lease.short_frame()};
}

inline DeviceFrameMetadata DeviceFrameMetadata::From(const DeviceFrameView& view) noexcept {
  return static_cast<const DeviceFrameMetadata&>(view);
}

inline DeviceFrameView DeviceFrameMetadata::View(const std::uint32_t slot, const CUdeviceptr pixels,
                                                 const std::size_t pitch_bytes,
                                                 VisualExtent allocation, std::size_t bytes,
                                                 const cudaEvent_t ready,
                                                 const cudaStream_t stream) const noexcept {
  DeviceFrameView view;
  static_cast<DeviceFrameMetadata&>(view) = *this;
  view.slot = slot;
  view.pixels = view.allocation_base = pixels;
  view.allocation_extent = allocation;
  view.allocation_bytes = bytes;
  view.initialized_extent = {region.width, region.height};
  view.pitch_bytes = pitch_bytes;
  view.width = region.width;
  view.height = region.height;
  view.ready = ready;
  view.stream = stream;
  return view;
}

/// Describes an optional RGBA overlay with producer synchronization and retained ownership.
struct OverlayView final {
  /// Keeps a leased overlay allocation alive through downstream use.
  std::shared_ptr<const void> custody;
  /// Distinguishes published layer revisions even when slot indices recur.
  std::uint64_t generation{};
  /// Identifies the producer slot to release after consumption.
  std::uint32_t slot = 0U;
  /// Associates the layer with a specific frame when supplied.
  LiveFrameId frame{};
  /// Borrows the device address of the first overlay pixel.
  CUdeviceptr rgba = 0U;
  /// Measures the overlay stride between rows in bytes.
  std::size_t pitch_bytes = 0U;
  /// Bounds horizontal overlay sampling in pixels.
  std::uint32_t width = 0U;
  /// Bounds vertical overlay sampling in pixels.
  std::uint32_t height = 0U;
  /// Signals that overlay writes are available to a consuming stream.
  cudaEvent_t ready = nullptr;
  /// Borrows the stream producing the layer.
  cudaStream_t stream = nullptr;
  /// Allows consumers to skip blending when the layer contributes no pixels.
  bool has_content = false;
};
}  // namespace mmltk::backend::media::live
