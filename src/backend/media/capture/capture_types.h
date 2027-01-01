#pragma once
#include "capture_transport.h"
#include "source_rate.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "video_device_link.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <functional>
#include <optional>
#include <utility>

namespace mmltk::backend::media::capture {
/// Identifies an image available to the application before rate limiting or slot admission.
struct SourceArrival final {
  /// Capture session that observed the image.
  std::uint64_t session{};
  /// Source order within the run, including images later filtered out.
  std::uint64_t ordinal{};
  /// Steady-clock time of image availability in nanoseconds.
  std::uint64_t monotonic_ns{};
  /// Earliest recorded input time in nanoseconds, zero when unavailable.
  std::uint64_t ingress_ns{};
  /// Compare the source identity, ordering and both observation times.
  constexpr bool operator==(const SourceArrival&) const noexcept = default;
};

/// Receive one availability observation by value, independently of later publication.
using SourceArrivalListener = std::function<void(SourceArrival)>;
/// Observes both arrivals and the displaced producer time in nanoseconds, with publication zero for
/// supersession in one drain.
using SourceReplacementListener = void (*)(SourceArrival prior, std::uint64_t producer_ns,
                                           std::uint64_t publication, SourceArrival newer) noexcept;

/// Rectangular selection in source pixels.
struct CaptureRegion final {
  /// Horizontal offset from the image’s left edge.
  std::uint32_t x = 0U;
  /// Vertical offset from the top of the image.
  std::uint32_t y = 0U;
  /// Horizontal span in pixels, with zero requesting the remaining width.
  std::uint32_t width = 0U;
  /// Vertical span in pixels, with zero requesting the remaining height.
  std::uint32_t height = 0U;
  /// Check that position and both dimensions match.
  [[nodiscard]] bool operator==(const CaptureRegion&) const noexcept = default;
};

/// Allocate a process-wide capture identity, returning zero on exhaustion.
[[nodiscard]] std::uint64_t allocate_capture_session_id() noexcept;

/// Distinguishes successive runs of the same capture session.
struct CaptureSessionIdentity {
  /// Session identifier retained across starts.
  std::uint64_t session = 0;
  /// Run identifier renewed on each admitted start.
  std::uint64_t generation = 0;

  /// Require nonzero session and generation values.
  [[nodiscard]] bool valid() const noexcept { return session != 0U && generation != 0U; }

  /// Compare both the owning session and its run generation.
  [[nodiscard]] bool operator==(const CaptureSessionIdentity&) const noexcept = default;
};

/// Describes the signal arriving at the capture device.
struct CaptureInputTiming final {
  /// Horizontal input resolution in pixels.
  std::uint32_t width{};
  /// Number of input scan lines.
  std::uint32_t height{};
  /// Measured input frame frequency as a rational rate.
  SourceRate rate{};
};

/// Reports the negotiated driver format alongside the actual lease and transport properties.
struct CaptureFormatInfo {
  /// Admitted camera path after resolving automatic selection.
  CaptureTransport transport{};
  /// Capacity of each bulk transfer request in bytes, zero for V4L2.
  std::uint32_t usb_request_bytes{};
  /// Bulk request ring depth when using direct USB acquisition.
  std::uint32_t usb_request_depth{};
  /// Whether the USB path uses a persistent DMA mapping.
  bool usb_dma_mapping{};
  /// Whether USB transfer storage was registered with CUDA.
  bool usb_cuda_registered{};
  /// Marks direct capture performed for route qualification.
  bool qualification_run{};
  /// Marks the automatically admitted VRAM route.
  bool route_verified{};
  /// Indicates an active HDMI input during negotiation.
  bool active_hdmi{};
  /// Source timing observed independently of the output mode.
  CaptureInputTiming input_timing{};
  /// Reason for declining the preferred direct path, when supplied.
  std::string transport_refusal;
  /// Negotiated output width in pixels.
  std::uint32_t width = 0;
  /// Negotiated output height in pixels.
  std::uint32_t height = 0;
  /// Driver-reported row pitch in bytes.
  std::uint32_t bytes_per_line = 0;
  /// V4L2 four-character code of the acquired image.
  std::uint32_t pixel_format = 0;
  /// Whether leased rows run from bottom to top after transport normalization.
  bool bottom_up = false;
  /// Driver color space identifier for interpreting pixel values.
  std::uint32_t colorspace = 0;
  /// Driver matrix encoding for luma and chroma conversion.
  std::uint32_t ycbcr_encoding = 0;
  /// V4L2 sample range convention.
  std::uint32_t quantization = 0;
  /// Driver transfer curve identifier for the negotiated image.
  std::uint32_t transfer_function = 0;
  /// Reported source frequency and the frame rate negotiated with the producer.
  SourceCadence cadence{};
  /// Bus location and connection speed associated with the device.
  VideoDeviceLink link{};
  /// Count of host-backed capture slots, zero for direct VRAM.
  std::uint32_t host_slots{};
  /// Number of capture slots exposed to the lease pool.
  std::uint32_t lease_slots{};
  /// Driver buffer capacity in bytes, including compressed storage.
  std::size_t size_image{};
  /// Bytes of host storage registered with CUDA for each slot.
  std::size_t registered_bytes_per_slot{};

  /// Pixel layout accessible through a filled slot after any decoding. Compressed format and
  /// capacity remain driver properties.
  struct Pixels {
    /// Available bytes for a complete decoded image.
    std::size_t bytes;
    /// Byte distance between adjacent pixel rows.
    std::size_t stride;
    /// Four-character code describing the leased bytes.
    std::uint32_t format;
  };

  /// Return the lease layout, expanding MJPEG into tightly packed BGR24.
  [[nodiscard]] Pixels pixels() const noexcept;
};
/// Categories for attributing bytes and time to USB acquisition work.
enum class UsbWork : std::uint8_t {
  /// Payload bytes returned on request completion.
  Reaped,
  /// Pixel bytes moved to staging memory before upload.
  Staged,
  /// Staged pixel bytes transferred to the GPU.
  Uploaded,
  /// Bytes written through the mapped GPU aperture.
  MappedStore,
  /// Bytes copied between device buffers.
  DeviceCopy,
  /// Bytes copied by the kernel while returning a completed request.
  KernelReapCopy,
  /// Unused transfer capacity measured against actual USB payload length.
  WirePadding,
  /// Protocol header bytes removed during frame assembly.
  UvcHeaders,
  /// Image bytes packed together on the GPU.
  PixelCompaction,
  /// Assembly state sent to the compaction kernel.
  LedgerUpload,
  /// Updated assembly state copied back to the owner.
  LedgerReadback
};
MMLTK_REFLECT_ENUM(UsbWork)

/// Per-frame USB transfer, assembly and timing evidence collected when observation is enabled.
struct UsbFrameObservation {
  /// Monotonic timestamp in nanoseconds for the first contributing request.
  std::uint64_t first_chunk_ns{};
  /// First observed writer or assembly submission timestamp in nanoseconds.
  std::uint64_t first_write_ns{};
  /// Timestamp of the latest contributing request in nanoseconds.
  std::uint64_t last_request_ns{};
  /// Steady-clock time in nanoseconds when the assembled frame became available.
  std::uint64_t ready_ns{};
  /// Total pixel bytes dispatched for assembly.
  std::uint64_t dispatched_bytes{};
  /// First observed completion of writer work in nanoseconds.
  std::uint64_t first_settled_ns{};
  /// Marks a frame that failed USB payload validation.
  bool corrupt{};
  /// Indicates loss before delivery to a consumer.
  bool dropped{};
  /// Number of damaged frame boundaries discarded during resynchronization.
  std::uint32_t discarded{};
  /// Optional presentation timestamp in device clock ticks.
  std::optional<std::uint32_t> device_pts{};
  /// Optional source clock reference from the UVC header.
  std::optional<std::uint32_t> device_scr{};
  /// USB start-of-frame number associated with the source clock reference.
  std::uint16_t device_sof{};
  /// Timestamp in nanoseconds immediately before the first observed mapped store.
  std::uint64_t first_mapped_store_begin_ns{};
  /// Availability record used to correlate this frame with source delivery.
  SourceArrival arrival{};
  /// Accumulated nanoseconds between the preceding reap and each new batch submission.
  std::uint64_t queue_gap_ns{};
  /// Nanoseconds spent reaping completed USB batches after readiness.
  std::uint64_t reap_ns{};
  /// Time in nanoseconds spent making DMA writes visible to the GPU.
  std::uint64_t visibility_ns{};
  /// Host-observed assembly latency in nanoseconds across all rounds.
  std::uint64_t assembly_ns{};
  /// Cumulative CUDA event duration in nanoseconds for timed assembly rounds.
  std::uint64_t assembly_gpu_ns{};
  /// Whether the GPU assembly timing sample is usable.
  bool assembly_timed{};
  /// Number of request batches submitted for this observation.
  std::uint32_t batches{};
  /// Number of device compaction passes performed.
  std::uint32_t rounds{};
  /// Largest number of requests queued in one batch.
  std::uint32_t peak_queued{};
};

/// Limits simultaneous host reads to one below the slot grant when the grant exceeds one.
[[nodiscard]] constexpr std::uint32_t maximum_host_reads(std::uint32_t granted_slots) noexcept {
  return granted_slots > 1U ? granted_slots - 1U : granted_slots;
}

/// Exclusive capture read that must be returned or explicitly retired before destruction.
class FilledCaptureSlotLease final {
public:
  /// Identifies the published slot, its pixel storage and source timing for one read.
  struct Description final {
    /// Run authorized to accept the lease back.
    CaptureSessionIdentity identity{};
    /// Zero-based index in the owner’s slot pool.
    std::uint32_t slot{};
    /// Nonzero publication sequence distinguishing successive uses of this slot.
    std::uint64_t sequence{};
    /// Borrowed address valid while the slot and its storage remain leased.
    const std::uint8_t* data{};
    /// Accessible byte span, row pitch and decoded format.
    CaptureFormatInfo::Pixels pixels{};
    /// Source rectangle attached at publication.
    CaptureRegion region{};
    /// Source availability time in monotonic nanoseconds.
    std::uint64_t capture_ns{};
    /// Validated producer time in monotonic nanoseconds, or zero when unknown.
    std::uint64_t produced_ns{};
    /// Original source observation associated with this publication.
    SourceArrival arrival{};
    /// Whether missing image bytes required padding.
    bool short_frame{};
    /// Route determining how consumers can access the address.
    CaptureTransport transport{CaptureTransport::V4l2};
  };

  /// Create an empty destination for a future read.
  FilledCaptureSlotLease() = default;
  /// Terminate if a valid read is abandoned without settlement.
  ~FilledCaptureSlotLease() noexcept;
  /// Prevent two consumers from claiming the same slot.
  FilledCaptureSlotLease(const FilledCaptureSlotLease&) = delete;
  /// Disallow copying the obligation to return a read.
  FilledCaptureSlotLease& operator=(const FilledCaptureSlotLease&) = delete;
  /// Transfer the outstanding read and empty the source lease.
  FilledCaptureSlotLease(FilledCaptureSlotLease&& other) noexcept;
  /// Move into an empty destination, terminating on overwrite of another valid read.
  FilledCaptureSlotLease& operator=(FilledCaptureSlotLease&& other) noexcept;
  /// Check identity, publication, address and basic layout including room for the selected row
  /// count.
  [[nodiscard]] bool valid() const noexcept;

  /// Identify the session and generation to which this read belongs.
  [[nodiscard]] CaptureSessionIdentity identity() const noexcept { return description_.identity; }

  /// Return the physical slot index for completion tracking.
  [[nodiscard]] std::uint32_t slot() const noexcept { return description_.slot; }

  /// Return the publication number used to detect stale reads.
  [[nodiscard]] std::uint64_t sequence() const noexcept { return description_.sequence; }

  /// Identify the acquisition path backing this read.
  [[nodiscard]] CaptureTransport transport() const noexcept { return description_.transport; }

  /// Borrow host pixels for V4L2 or device pixels for direct USB until the read is settled.
  [[nodiscard]] const std::uint8_t* data() const noexcept { return description_.data; }

  /// Return the accessible image size in bytes.
  [[nodiscard]] std::size_t bytes() const noexcept { return description_.pixels.bytes; }

  /// Return the byte pitch to use between source rows.
  [[nodiscard]] std::size_t stride_bytes() const noexcept { return description_.pixels.stride; }

  /// Return the decoded V4L2 format code.
  [[nodiscard]] std::uint32_t pixel_format() const noexcept { return description_.pixels.format; }

  /// Read the capture rectangle attached to this image.
  [[nodiscard]] CaptureRegion region() const noexcept { return description_.region; }

  /// Get the steady-clock availability timestamp in nanoseconds.
  [[nodiscard]] std::uint64_t capture_ns() const noexcept { return description_.capture_ns; }

  /// Get the producer timestamp in nanoseconds, with zero indicating no validated sample.
  [[nodiscard]] std::uint64_t produced_ns() const noexcept { return description_.produced_ns; }

  /// Recover the source identity and timing preceding publication.
  [[nodiscard]] SourceArrival arrival() const noexcept { return description_.arrival; }

  /// Borrow the direct image pool while this lease retains a source read, otherwise return null.
  [[nodiscard]] frameworks::gpu::DeviceDmaPool* source_pool() const noexcept {
    return source_ ? source_.owner : nullptr;
  }

  /// Transfer the optional direct image read without settling the capture slot.
  [[nodiscard]] frameworks::gpu::DmaImageRead take_source() noexcept { return std::move(source_); }

  /// Move out any destination window reserved for pixel conversion.
  [[nodiscard]] frameworks::gpu::DeviceDmaPool::Lease take_conversion() noexcept {
    return std::move(conversion_);
  }

  /// Check whether the driver supplied less data than the complete image layout.
  [[nodiscard]] bool short_frame() const noexcept { return description_.short_frame; }

private:
  /// Records the slot and publication until the owner consumes this read.
  Description description_{};
  /// Keeps a directly captured DMA image readable pending transfer or settlement.
  frameworks::gpu::DmaImageRead source_{};
  /// Optional device window held for a downstream conversion.
  frameworks::gpu::DeviceDmaPool::Lease conversion_;
  friend class FilledCaptureSlotLeaseAuthority;
};

/// Creates and invalidates lease records on behalf of the slot owner.
class FilledCaptureSlotLeaseAuthority final {
public:
  /// Bind the supplied publication to any direct read and conversion reservation.
  [[nodiscard]] static FilledCaptureSlotLease Create(
      FilledCaptureSlotLease::Description description, frameworks::gpu::DmaImageRead source = {},
      frameworks::gpu::DeviceDmaPool::Lease conversion = {}) noexcept;
  /// Clear the description and remaining device ownership after the read has been accounted for.
  static void Consume(FilledCaptureSlotLease& lease) noexcept;
};

/// Cumulative acquisition and delivery counters for one capture run.
struct CaptureStats {
  /// Successful submissions of buffers to the V4L2 capture queue.
  std::uint64_t queued_v4l2_buffers = 0;
  /// Buffers returned by the driver, including those subsequently rejected.
  std::uint64_t dequeued_v4l2_buffers = 0;
  /// Payload bytes reported by the acquisition path before downstream processing.
  std::uint64_t bytes_captured = 0;
  /// Frames offered through the filled slot pool.
  std::uint64_t filled_frames_published = 0;
  /// Published slots checked out for consumer reads.
  std::uint64_t h2d_frames_admitted = 0;
  /// Read completions accepted for normal slot recycling.
  std::uint64_t h2d_frames_completed = 0;
  /// Frames counted as lost during acquisition or delivery.
  std::uint64_t frames_dropped = 0;
  /// Rejected frames with no image payload.
  std::uint64_t empty_frames_dropped = 0;
  /// Frames rejected for malformed or incomplete USB data.
  std::uint64_t usb_corrupt_frames = 0;
  /// Unread publications displaced by newer frames and stale completions rejected after a newer
  /// publication.
  std::uint64_t replaced_filled_frames = 0;
  /// Frames lost because active consumer reads occupied the available slots.
  std::uint64_t active_occupancy_drops = 0;
  /// Short unflagged V4L2 frames observed during acquisition.
  std::uint64_t short_frames = 0;
  /// Missing sequence numbers between advancing driver reports.
  std::uint64_t sequence_gaps = 0;
  /// Failed attempts to return capture buffers to the driver.
  std::uint64_t requeue_failures = 0;
  /// Whether capture was running when the counters were sampled.
  bool running = false;
};
MMLTK_REFLECT_FIELDS(CaptureStats)
}  // namespace mmltk::backend::media::capture
