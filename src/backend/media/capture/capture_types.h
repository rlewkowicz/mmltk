#pragma once
#include "capture_transport.h"
#include "source_rate.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "video_device_link.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <functional>
#include <optional>
#include <utility>
namespace mmltk::backend::media::capture {
// Application availability of one usable source image, before optional rate or slot admission.
struct SourceArrival final {
 std::uint64_t session{}, ordinal{}, monotonic_ns{}, ingress_ns{};
 constexpr bool operator==(const SourceArrival&) const noexcept = default;
};
using SourceArrivalListener = std::function<void(SourceArrival)>;
// A zero publication means that a newer buffer was available within the same drain.
using SourceReplacementListener = void (*)(SourceArrival prior, std::uint64_t producer_ns, std::uint64_t publication, SourceArrival newer) noexcept;
struct CaptureRegion final {
 std::uint32_t x = 0U;
 std::uint32_t y = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 [[nodiscard]] bool operator==(const CaptureRegion&) const noexcept = default;
};
[[nodiscard]] std::uint64_t allocate_capture_session_id() noexcept;
struct CaptureSessionIdentity {
 std::uint64_t session = 0;
 std::uint64_t generation = 0;
 [[nodiscard]] bool valid() const noexcept { return session != 0U && generation != 0U; }
 [[nodiscard]] bool operator==(const CaptureSessionIdentity&) const noexcept = default;
};
struct CaptureInputTiming final {
 std::uint32_t width{}, height{};
 SourceRate rate{};
};
struct CaptureFormatInfo {
 CaptureTransport transport{};
 std::uint32_t usb_request_bytes{}, usb_request_depth{};
 bool usb_dma_mapping{}, usb_cuda_registered{};
 bool qualification_run{}, route_verified{}, active_hdmi{};
 CaptureInputTiming input_timing{};
 std::string transport_refusal;
 std::uint32_t width = 0;
 std::uint32_t height = 0;
 std::uint32_t bytes_per_line = 0;
 std::uint32_t pixel_format = 0;
 // Row order of leased pixels; direct DMA normalizes before publication.
 bool bottom_up = false;
 std::uint32_t colorspace = 0;
 std::uint32_t ycbcr_encoding = 0;
 std::uint32_t quantization = 0;
 std::uint32_t transfer_function = 0;
 SourceCadence cadence{};
 VideoDeviceLink link{};
 std::uint32_t host_slots{}, lease_slots{};
 std::size_t size_image{}, registered_bytes_per_slot{};
 // The driver facts above retain compressed formats and their capacity.
 // Leases describe the complete pixels available to downstream readers.
 struct Pixels {
  std::size_t bytes, stride;
  std::uint32_t format;
 };
 [[nodiscard]] Pixels pixels() const noexcept;
};
enum class UsbWork : std::uint8_t { Reaped, Staged, Uploaded, MappedStore, DeviceCopy, KernelReapCopy, WirePadding, UvcHeaders, PixelCompaction, LedgerUpload, LedgerReadback };
MMLTK_REFLECT_ENUM(UsbWork)
struct UsbFrameObservation {
 std::uint64_t first_chunk_ns{}, first_write_ns{}, last_request_ns{}, ready_ns{};
 std::uint64_t dispatched_bytes{}, first_settled_ns{};
 bool corrupt{}, dropped{};
 std::uint32_t discarded{};
 std::optional<std::uint32_t> device_pts{}, device_scr{};
 std::uint16_t device_sof{};
 std::uint64_t first_mapped_store_begin_ns{};
 SourceArrival arrival{};
 std::uint64_t queue_gap_ns{}, reap_ns{}, visibility_ns{}, assembly_ns{}, assembly_gpu_ns{};
 bool assembly_timed{};
 std::uint32_t batches{}, rounds{}, peak_queued{};
};
[[nodiscard]] constexpr std::uint32_t maximum_host_reads(std::uint32_t granted_slots) noexcept { return granted_slots > 1U ? granted_slots - 1U : granted_slots; }
class FilledCaptureSlotLease final {
public:
 FilledCaptureSlotLease() = default;
 ~FilledCaptureSlotLease() noexcept;
 FilledCaptureSlotLease(const FilledCaptureSlotLease&) = delete;
 FilledCaptureSlotLease& operator=(const FilledCaptureSlotLease&) = delete;
 FilledCaptureSlotLease(FilledCaptureSlotLease&& other) noexcept;
 FilledCaptureSlotLease& operator=(FilledCaptureSlotLease&& other) noexcept;
 [[nodiscard]] bool valid() const noexcept;
 [[nodiscard]] CaptureSessionIdentity identity() const noexcept { return identity_; }
 [[nodiscard]] std::uint32_t slot() const noexcept { return slot_; }
 [[nodiscard]] std::uint64_t sequence() const noexcept { return sequence_; }
 [[nodiscard]] CaptureTransport transport() const noexcept { return transport_; }
 // V4L2 leases expose host storage. Direct USB leases expose device storage.
 [[nodiscard]] const std::uint8_t* data() const noexcept { return data_; }
 [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }
 [[nodiscard]] std::size_t stride_bytes() const noexcept { return stride_bytes_; }
 [[nodiscard]] std::uint32_t pixel_format() const noexcept { return pixel_format_; }
 [[nodiscard]] CaptureRegion region() const noexcept { return region_; }
 [[nodiscard]] std::uint64_t capture_ns() const noexcept { return capture_ns_; }
 [[nodiscard]] std::uint64_t produced_ns() const noexcept { return produced_ns_; }
 [[nodiscard]] SourceArrival arrival() const noexcept { return arrival_; }
 [[nodiscard]] frameworks::gpu::DeviceDmaPool* source_pool() const noexcept { return source_ ? source_.owner : nullptr; }
 [[nodiscard]] frameworks::gpu::DmaImageRead take_source() noexcept { return std::move(source_); }
 [[nodiscard]] frameworks::gpu::DeviceDmaPool::Lease take_conversion() noexcept { return std::move(conversion_); }
 [[nodiscard]] bool short_frame() const noexcept { return short_frame_; }

private:
 FilledCaptureSlotLease(CaptureSessionIdentity identity, std::uint32_t slot, std::uint64_t sequence, const std::uint8_t* data, std::size_t bytes, std::size_t stride_bytes, std::uint32_t pixel_format,
  CaptureRegion region, std::uint64_t capture_ns, bool short_frame, std::uint64_t produced_ns = 0, SourceArrival arrival = {}, CaptureTransport transport = CaptureTransport::V4l2) noexcept;
 void reset() noexcept;
 CaptureSessionIdentity identity_{};
 std::uint32_t slot_ = 0;
 std::uint64_t sequence_ = 0;
 const std::uint8_t* data_ = nullptr;
 std::size_t bytes_ = 0;
 std::size_t stride_bytes_ = 0;
 std::uint32_t pixel_format_ = 0;
 CaptureRegion region_{};
 std::uint64_t capture_ns_ = 0U;
 std::uint64_t produced_ns_ = 0U;
 SourceArrival arrival_{};
 bool short_frame_ = false;
 CaptureTransport transport_{};
 frameworks::gpu::DmaImageRead source_{};
 frameworks::gpu::DeviceDmaPool::Lease conversion_;
 friend class FilledCaptureSlotLeaseAuthority;
};
class FilledCaptureSlotLeaseAuthority final {
public:
 [[nodiscard]] static FilledCaptureSlotLease Create(CaptureSessionIdentity identity, std::uint32_t slot, std::uint64_t sequence, const std::uint8_t* data, std::size_t bytes, std::size_t stride_bytes,
  std::uint32_t pixel_format, CaptureRegion region, std::uint64_t capture_ns, bool short_frame, std::uint64_t produced_ns = 0, SourceArrival arrival = {},
  CaptureTransport transport = CaptureTransport::V4l2) noexcept;
 static void Attach(FilledCaptureSlotLease& lease, frameworks::gpu::DmaImageRead source, frameworks::gpu::DeviceDmaPool::Lease conversion) noexcept {
  lease.source_ = std::move(source);
  lease.conversion_ = std::move(conversion);
 }
 static void Consume(FilledCaptureSlotLease& lease) noexcept;
};
struct CaptureStats {
 std::uint64_t queued_v4l2_buffers = 0;
 std::uint64_t dequeued_v4l2_buffers = 0;
 std::uint64_t bytes_captured = 0;
 std::uint64_t filled_frames_published = 0;
 std::uint64_t h2d_frames_admitted = 0;
 std::uint64_t h2d_frames_completed = 0;
 std::uint64_t frames_dropped = 0;
 std::uint64_t empty_frames_dropped = 0;
 std::uint64_t usb_corrupt_frames = 0;
 std::uint64_t replaced_filled_frames = 0;
 std::uint64_t active_occupancy_drops = 0;
 std::uint64_t short_frames = 0;
 std::uint64_t sequence_gaps = 0;
 std::uint64_t requeue_failures = 0;
 bool running = false;
};
}  // namespace mmltk::backend::media::capture
