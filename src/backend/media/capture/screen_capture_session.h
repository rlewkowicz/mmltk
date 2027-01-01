#pragma once
#include <array>
#include "frameworks/gpu/memory/dma_capability.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>
#include <utility>
#include "capture_types.h"
#include "capture_transport.h"
#include "status.h"

namespace mmltk::backend::media::capture {
namespace detail {
struct ScreenBuffer;
class PipeWireStream;
}  // namespace detail

/// Identifies one importable DRM pixel layout for a desktop buffer.
struct ScreenDmaFormat final {
  /// Four-character code identifying the packed pixel format.
  std::uint32_t fourcc{};
  /// DRM modifier describing the buffer’s memory layout.
  std::uint64_t modifier{};
  /// Require matching pixel code and modifier.
  bool operator==(const ScreenDmaFormat&) const = default;
};

/// Describes the captured extent and its oriented visible rectangle.
struct ScreenGeometry final {
  /// Session and geometry generation shared by frames with a stable layout.
  CaptureSessionIdentity identity{};
  /// Width of the untransformed producer buffer in pixels.
  std::uint32_t buffer_width{};
  /// Height of the untransformed producer buffer in pixels.
  std::uint32_t buffer_height{};
  /// Validated crop within the untransformed source buffer.
  CaptureRegion visible{};
  /// SPA orientation applying an optional horizontal flip followed by counterclockwise rotation.
  std::uint32_t transform{};

  /// Return the displayed width in pixels after accounting for rotation.
  std::uint32_t width() const noexcept { return (transform & 1U) ? visible.height : visible.width; }

  /// Return the displayed height in pixels after accounting for rotation.
  std::uint32_t height() const noexcept {
    return (transform & 1U) ? visible.width : visible.height;
  }
};

/// Borrows one image plane for the duration of a screen frame lease.
struct ScreenPlane final {
  /// Plane descriptor owned by the backing buffer, invalid when negative.
  int fd = -1;
  /// File-relative byte position of the plane payload.
  std::uint32_t offset{};
  /// Signed byte distance between successive logical rows.
  std::int32_t stride{};
  /// First logical row of validated shared memory, adjusted for a negative pitch.
  const std::uint8_t* first_row{};
};

/// Metadata and borrowed plane views for one delivered screen image.
struct ScreenFrame final {
  /// Image bounds, orientation and current geometry identity.
  ScreenGeometry geometry{};
  /// Increasing delivery number used to request newer images.
  std::uint64_t sequence{};
  /// Positive producer timestamp or local steady-clock fallback in nanoseconds.
  std::uint64_t capture_ns{};
  /// Original positive presentation timestamp in nanoseconds, zero when unavailable.
  std::uint64_t produced_ns{};
  /// Observation linking this screen image to its ingress time and source order.
  SourceArrival arrival{};
  /// Determines whether the consumer reads shared memory or imports DMA-BUF planes.
  ScreenStorage storage{};
  /// Negotiation generation used to qualify transfer feedback.
  std::uint64_t format_epoch{};
  /// Packed DRM code and modifier associated with the delivered image.
  ScreenDmaFormat format{};
  /// Original SPA format identifier retained for conversion and mode validation.
  std::uint32_t spa_format{};
  /// SPA color range, primaries, transfer curve and matrix in that order.
  std::array<std::uint32_t, 4> color{};
  /// Frame rate associated with the producer’s image layout.
  SourceRate rate{};
  /// Packed storage width of one source pixel in bytes.
  std::uint8_t bytes_per_pixel{};
  /// Indicates blue-first ordering of the packed color channels.
  bool bgr{};
  /// Marks a gap or empty image whose planes need no pixel read.
  bool neutral{};
  /// Number of valid plane descriptions, up to four.
  std::uint32_t plane_count{};
  /// Fixed storage for borrowed descriptors and row views.
  std::array<ScreenPlane, 4> planes{};
  /// Signals invalidation of this frame’s DMA format epoch.
  std::stop_token withdrawn;
  /// Signals withdrawal of the external DMA capture route.
  std::stop_token route_withdrawn;
  /// Optional evidence tying a DMA read to its current exporter and graphics owner.
  std::optional<frameworks::gpu::CaptureDmaProof> proof;
};

/// Move-only borrow preventing the producer from recycling the screen buffer during a read.
class ScreenFrameLease final {
public:
  /// Represent an unavailable image without claiming a reader slot.
  ScreenFrameLease() = default;
  /// Release the borrow and wake the owner, including shutdown waiting on the last reader.
  ~ScreenFrameLease();
  /// Transfer a frame borrow without acquiring another reader slot.
  ScreenFrameLease(ScreenFrameLease&&) noexcept;
  /// Replace the current borrow, settling the outgoing one.
  ScreenFrameLease& operator=(ScreenFrameLease&&) noexcept;
  /// Disallow duplication of an accounted screen read.
  ScreenFrameLease(const ScreenFrameLease&) = delete;
  /// Prevent assignment from creating an untracked additional reader.
  ScreenFrameLease& operator=(const ScreenFrameLease&) = delete;

  /// Check that this lease currently holds a buffer.
  explicit operator bool() const noexcept { return static_cast<bool>(buffer_); }

  /// Borrow image metadata through a nonempty lease until release or move.
  const ScreenFrame& frame() const noexcept;
  /// Returns a weak import-cache identity that neither borrows the frame nor delays its return, so
  /// every read still requires a lease.
  std::weak_ptr<const void> storage_identity() const noexcept;
  /// Confirm an exactly completed non-neutral transfer to establish that the replacement layout
  /// works.
  void confirm_transfer() const noexcept;
  /// Read the first unresolved DMA refusal before confirming a fallback shared-memory transfer.
  [[nodiscard]] std::string dma_refusal() const;
  /// Mark a diagnostic transfer attempt without changing reader ownership or admission.
  void observe_transfer_attempt() const noexcept;
  /// Accepts an unsupported-layout rejection only for a leased DMA-BUF while the issuing reader
  /// state remains open.
  bool reject_dma(Status import_failure) const;
  /// Consumes the lease when device retirement cannot be proved. The failure closes the source
  /// and the buffer is never requeued. The terminal GPU owner must retain the returned backing
  /// storage to keep the descriptors and mapping alive. An empty lease returns null.
  std::shared_ptr<const void> quarantine(Status) &&;

private:
  /// Adopt a buffer whose reader count the stream has already incremented.
  explicit ScreenFrameLease(std::shared_ptr<detail::ScreenBuffer>);
  /// Keeps frame metadata, plane resources and settlement bookkeeping alive for this read.
  std::shared_ptr<detail::ScreenBuffer> buffer_;
  friend class detail::PipeWireStream;
};

/// Configures one authorized monitor and its frame delivery and admission callbacks.
struct ScreenCaptureOptions final {
  /// Maximum requested frame rate, zero for producer-controlled cadence.
  SourceRate rate_cap{};
  /// Ordered DRM format and modifier pairs available for DMA import.
  std::vector<ScreenDmaFormat> dma_formats;
  /// Wake the consumer on state or frame changes. This callback must only signal.
  std::function<void()> changed;
  /// Optional private desktop bus address, empty to select the session bus.
  std::string bus_address;
  /// Observe usable source images before the delivery rate limit.
  SourceArrivalListener arrival{};
  /// Require DMA-BUF delivery and retain the admitted direct layout.
  bool require_dma{};
  /// Receive the negotiated layout identity when binding the first non-neutral direct image.
  std::function<void(std::string)> bind_dma{};
  /// External stop token passed to reads that depend on the selected route.
  std::stop_token withdrawn{};
  /// Optional DMA admission evidence retained for protected frame reads.
  std::optional<frameworks::gpu::CaptureDmaProof> proof{};
  /// Optional predicate enabling detailed observations of the screen path.
  std::function<bool()> observing{};
  /// Report candidate images displaced before a transfer was attempted.
  SourceReplacementListener observe_replacement{};
};

/// Asynchronously authorizes and captures one monitor on a dedicated owner thread. The listener may
/// only signal its consumer. A zero sequence reacquires the retained image for an updated crop or
/// preview on a stationary desktop.
class ScreenCaptureSession final {
public:
  /// Begin authorization immediately and connect the optional stop token to shutdown.
  explicit ScreenCaptureSession(ScreenCaptureOptions options, std::stop_token stop = {});
  /// Signals shutdown and joins the worker, which requires every borrowed frame to be released.
  ~ScreenCaptureSession();
  /// Prevent duplicate control of the capture worker and portal session.
  ScreenCaptureSession(const ScreenCaptureSession&) = delete;
  /// Disallow assignment of a running screen session.
  ScreenCaptureSession& operator=(const ScreenCaptureSession&) = delete;
  /// Read the stable stream identity shared across monitor format changes.
  CaptureSessionIdentity identity() const noexcept;
  /// Check whether permission was granted, independently of remote readiness.
  bool authorized() const noexcept;
  /// Request an updated frame ceiling through the owner’s event loop.
  void set_rate_cap(SourceRate);
  /// Read the most recently inspected source and negotiated rates.
  SourceCadence rates() const;
  /// Copy delivered geometry when available, including the source generation and crop.
  std::optional<ScreenGeometry> geometry() const;
  /// Borrows an available newer image unless stopping, with zero allowing another read of the
  /// retained stationary frame.
  ScreenFrameLease acquire(std::uint64_t after_sequence = 0) const;
  /// Check whether shutdown has begun before physical retirement completes.
  bool stopping() const noexcept;
  /// Report the first source fault while readers settle, treating locally induced cancellation as
  /// success.
  [[nodiscard]] Status operation_status() const;
  /// Signal shutdown without waiting for frame release or portal closure.
  void request_stop() noexcept;
  /// Return the final result only after all leases have settled and sharing has closed.
  std::optional<Status> terminal() const;

private:
  struct Impl;
  /// Owns the worker, stream, cancellation hooks and synchronized operation results.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::capture
