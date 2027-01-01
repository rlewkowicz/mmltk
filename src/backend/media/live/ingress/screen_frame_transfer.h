#pragma once
#include "backend/media/capture/status.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/media/capture/screen_capture_session.h"
#include <cuda_runtime_api.h>
#include "frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

namespace mmltk::frameworks::gpu {
class DeviceDmaPool;
}

namespace mmltk::backend::media::live {
class LiveCudaReleaseStatus;

/// Observe a single desktop submission through ingress settlement using steady-clock nanoseconds
/// and optional GPU intervals.
struct ScreenTransferTiming final {
  /// Identify compute writes into exported source storage for timing interpretation.
  bool direct_pool{};
  /// Identify successful queueing of a shared-memory upload.
  bool host_upload{};
  /// Mark the start of producer image lookup or import in steady nanoseconds.
  std::uint64_t import_begin{};
  /// Mark entry into EGL image creation, coinciding with the other image markers on reuse.
  std::uint64_t image_begin{};
  /// Record return from the EGL import call or the cached binding time.
  std::uint64_t image_created{};
  /// Record completion of the texture binding step or the cached binding time.
  std::uint64_t image_bound{};
  /// Mark when the producer texture became available for drawing.
  std::uint64_t imported{};
  /// Record submission of the packing draw or direct compute dispatch.
  std::uint64_t drawn{};
  /// Record return from CUDA mapping of the ordinary image or direct ordering gate.
  std::uint64_t mapped{};
  /// Mark access to the mapped CUDA array on the private transfer path.
  std::uint64_t arrayed{};
  /// Mark queueing of the pitched device copy from the packed array.
  std::uint64_t copied{};
  /// Mark successful submission of the ordinary image unmap.
  std::uint64_t unmapped{};
  /// Record return from the scoped graphics and CUDA operation.
  std::uint64_t restored{};
  /// Mark the receiver's attempt to join the issuing work on the destination stream.
  std::uint64_t joined{};
  /// Record the host checkpoint after establishing or attempting final completion signaling.
  std::uint64_t recorded{};
  /// Mark ingress entry into transfer settlement in steady nanoseconds.
  std::uint64_t settling{};
  /// Record return from ingress settlement before publication in steady nanoseconds.
  std::uint64_t settled{};
  /// Give map, sample and unmap durations in milliseconds, leaving unavailable stages negative and
  /// measuring only sampling including GL ordering for direct writes.
  std::array<float, 3> cuda_ms{-1, -1, -1};
};

/// Pair a retained destination allocation with the requested pixel dimensions and optional pool
/// write grant.
struct ScreenCopyTarget final {
  /// Alias an immutable slot descriptor whose owner keeps private memory and stream resources alive
  /// independently of the session.
  struct Allocation final {
    /// Address ordinary three-channel device storage, with direct writes supplied separately.
    std::uint8_t* const bgr;
    /// Stride between output rows in bytes, at least three times the active width.
    const std::size_t pitch;
    /// Bound the active output width in pixels by this slot's allocation.
    const unsigned width;
    /// Bound the active output height in rows by this slot's allocation.
    const unsigned height;
    /// Order destination reuse, transfer completion and subsequent consumers on this stream.
    const cudaStream_t stream;
    /// Provide the slot's reusable event for downstream readiness signaling.
    const cudaEvent_t ready;
  };

  /// Retain the view and its underlying context and resources through pending work.
  std::shared_ptr<const Allocation> allocation;
  /// Request a positive output width of at most 32768 pixels within the slot.
  unsigned width{};
  /// Request a positive output height of at most 32768 rows within the slot.
  unsigned height{};
  /// Point into the authorized pool range for direct sampling only.
  std::uint8_t* direct{};
  /// Select packed BGR by default or RGB for consumers requiring reversed channels.
  frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr;
  /// Borrow the grant authorizing the direct destination and its pitched byte range.
  const frameworks::gpu::DeviceDmaPool::Lease* writer{};
};
/// Describe whether the caller can reclaim, must settle or must retain the destination.
enum class ScreenDisposition : std::uint8_t {
  /// No outstanding write was submitted against the supplied destination.
  Untouched,
  /// The failed submission has retired sufficiently for safe destination reuse.
  Settled,
  /// The transfer owns outstanding work requiring settlement before reuse.
  Pending,
  /// Retain the grant in terminal custody because physical safety is unproved.
  Uncertain
};

/// Pair transfer acceptance or failure with the caller's remaining custody obligation.
struct ScreenSubmission final {
  /// Report transfer validation, cancellation, negotiation or execution outcome.
  capture::Status status;
  /// Distinguish a safely reusable grant from one awaiting completion or terminal retention.
  ScreenDisposition disposition = ScreenDisposition::Untouched;
};

/// Identify a setup refusal eligible for retry only after partial resources retire.
class ScreenDmaUnavailable final : public std::runtime_error {
public:
  /// Preserve the device or transport reason in the setup exception.
  using std::runtime_error::runtime_error;
};

/// Describe the last successfully settled nonneutral producer frame.
struct ScreenTransferFormat final {
  /// Identify the completed transport backing, remaining absent before the first real frame.
  std::optional<capture::ScreenStorage> storage{};
  /// Preserve the producer's four-character pixel format code.
  std::uint32_t fourcc{};
  /// Compare both storage choice and pixel format for transport changes.
  bool operator==(const ScreenTransferFormat&) const = default;
};

/// Own transfers for one source in the Live device scope, restoring caller context after private
/// copies or direct writes ordered by a separate GL and CUDA control image. Direct sampling writes
/// into the checked source-pool region. The control image carries no payload. Destination readiness
/// follows the supplied stream. Settlement releases the exact source lease for the preceding
/// submission.
class ScreenFrameTransfer final {
public:
  /// Probe the active device, reserving direct capacity when requested and distinguishing retryable
  /// setup refusal from unsafe retirement.
  ScreenFrameTransfer(int cuda_device, frameworks::gpu::TerminalCudaRetirementAuthority& retirement,
                      std::shared_ptr<LiveCudaReleaseStatus> release,
                      capture::DesktopTransport route = capture::DesktopTransport::PipeWire,
                      std::uint32_t windows = 3, std::uint32_t independent = 1);
  /// Attempt final settlement and transfer unresolved resources into reserved custody.
  ~ScreenFrameTransfer();
  /// Keep a single owner for outstanding graphics work and producer leases.
  ScreenFrameTransfer(const ScreenFrameTransfer&) = delete;
  /// Prevent replacement of a transfer while its resources may still be active.
  ScreenFrameTransfer& operator=(const ScreenFrameTransfer&) = delete;
  /// Borrow tested producer format combinations while open or an empty list after closure.
  const std::vector<capture::ScreenDmaFormat>& dma_formats() const;
  /// Borrow the receiving device pool on a live direct route or return null.
  [[nodiscard]] frameworks::gpu::DeviceDmaPool* direct_pool() const noexcept;

  /// Tell ingress whether a refused direct import permits an ordinary PipeWire retry.
  [[nodiscard]] bool automatic_direct() const noexcept { return automatic_; }

  /// Snapshot the most recent real frame format after successful settlement.
  [[nodiscard]] ScreenTransferFormat completed_format() const noexcept { return completed_; }

  /// Borrow the recorded DMA refusal associated with switching to shared memory.
  [[nodiscard]] const std::string& import_refusal() const noexcept { return import_refusal_; }

  /// Return the current receiver generation or zero without a live pool producer.
  [[nodiscard]] std::uint64_t producer_epoch() const noexcept;
  /// Check both receiving pool availability and any cached peer publication.
  [[nodiscard]] bool publication_current() const noexcept;
  /// Allocate a positive extent with a checked byte stride and retain its execution context across
  /// escaped readers.
  [[nodiscard]] std::shared_ptr<const ScreenCopyTarget::Allocation> allocate(imaging::VisualExtent,
                                                                             std::size_t pitch);
  /// Settle the previous submission and reserve the negotiated output extent unless the crop is
  /// withdrawn.
  [[nodiscard]] capture::Status prepare(capture::ScreenStorage, imaging::VisualExtent,
                                        std::stop_token withdrawn = {});
  /// Consume a frame lease for an in-bounds crop, reporting grant disposition and safe
  /// cancellation, ordinary renegotiation or automatic fallback on the same DMA buffer. Physical
  /// retirement failure is terminal. Only an uncertain disposition requires retaining the grant in
  /// terminal custody.
  [[nodiscard]] ScreenSubmission submit(capture::ScreenFrameLease, imaging::VisualRegion,
                                        ScreenCopyTarget, std::stop_token stop = {});
  /// Finish the issuing transfer, release its exact source lease and optionally return measured
  /// timings.
  capture::Status settle(ScreenTransferTiming* timing = nullptr);
  /// Retire peer and local state in the Live CUDA scope and preserve the outcome for repeated
  /// calls.
  [[nodiscard]] capture::Status close();
  /// Transfer uncertain resources into terminal custody without driver calls when device scope
  /// entry fails.
  [[nodiscard]] capture::Status lose_authority(cudaError_t failure);

private:
  struct Impl;
  /// Reserve a terminal handoff before constructing any device resources.
  frameworks::gpu::TerminalCudaRetirementLease retirement_;
  /// Retain the active transfer state until successful retirement or a custody handoff.
  std::shared_ptr<Impl> impl_;
  /// Preserve the terminal result for callers arriving after closure.
  capture::Status failure_{};
  /// Remember whether direct import failure allows fallback with the same producer buffer.
  bool automatic_{};
  /// Keep neutral fills from overwriting the last observed source format.
  ScreenTransferFormat completed_{};
  /// Retain the fallback reason across subsequent shared-memory frames.
  std::string import_refusal_;
  /// Validate dimensions through 32768 per axis and check direct pool availability and packed slot
  /// capacity or prepare reusable private storage.
  capture::Status reserve(capture::ScreenStorage, imaging::VisualExtent, std::stop_token);
  /// Preserve unresolved source reads, publication state and device resources under terminal
  /// ownership.
  void quarantine(capture::Status);
};
}  // namespace mmltk::backend::media::live
