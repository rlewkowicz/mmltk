#include "src/backend/media/capture/capture_types.h"
#include <cstddef>
#include <cstdint>
#include <exception>
#include <utility>
#include <atomic>
#include <limits>
#include "detail/v4l2_formats.h"
namespace mmltk::backend::media::capture {
CaptureFormatInfo::Pixels CaptureFormatInfo::pixels() const noexcept {
 if (pixel_format == V4L2_PIX_FMT_MJPEG) {
  const auto stride = std::size_t{width} * capture_internal::kBgr3BytesPerPixel;
  return {stride * height, stride, V4L2_PIX_FMT_BGR24};
 }
 return {size_image, bytes_per_line, pixel_format};
}
std::uint64_t allocate_capture_session_id() noexcept {
 static std::atomic<std::uint64_t> source{0};
 std::uint64_t current = source.load(std::memory_order_relaxed);
 while (current != std::numeric_limits<std::uint64_t>::max()) {
  if (source.compare_exchange_weak(current, current + 1U, std::memory_order_relaxed, std::memory_order_relaxed)) { return current + 1U; }
 }
 return 0U;
}
FilledCaptureSlotLease::FilledCaptureSlotLease(const CaptureSessionIdentity identity, const std::uint32_t slot, const std::uint64_t sequence, const std::uint8_t* const data, const std::size_t bytes,
 const std::size_t stride_bytes, const std::uint32_t pixel_format, const CaptureRegion region, const std::uint64_t capture_ns_in, const bool short_frame_in, const std::uint64_t produced_ns,
 SourceArrival arrival, CaptureTransport transport) noexcept
    : identity_(identity),
      slot_(slot),
      sequence_(sequence),
      data_(data),
      bytes_(bytes),
      stride_bytes_(stride_bytes),
      pixel_format_(pixel_format),
      region_(region),
      capture_ns_(capture_ns_in),
      produced_ns_(produced_ns),
      arrival_(arrival),
      short_frame_(short_frame_in),
      transport_(transport) {}
FilledCaptureSlotLease::~FilledCaptureSlotLease() noexcept {
 if (valid()) std::terminate();
}
FilledCaptureSlotLease::FilledCaptureSlotLease(FilledCaptureSlotLease&& other) noexcept { *this = std::move(other); }
FilledCaptureSlotLease& FilledCaptureSlotLease::operator=(FilledCaptureSlotLease&& other) noexcept {
 if (this == &other) return *this;
 if (valid()) std::terminate();
 identity_ = other.identity_;
 slot_ = other.slot_;
 sequence_ = other.sequence_;
 data_ = other.data_;
 bytes_ = other.bytes_;
 stride_bytes_ = other.stride_bytes_;
 pixel_format_ = other.pixel_format_;
 region_ = other.region_;
 capture_ns_ = other.capture_ns_;
 produced_ns_ = other.produced_ns_;
 arrival_ = other.arrival_;
 short_frame_ = other.short_frame_;
 transport_ = other.transport_;
 source_ = std::move(other.source_);
 conversion_ = std::move(other.conversion_);
 other.reset();
 return *this;
}
bool FilledCaptureSlotLease::valid() const noexcept {
 return identity_.valid() && sequence_ != 0U && data_ != nullptr && bytes_ != 0U && stride_bytes_ != 0U && pixel_format_ != 0U && region_.width != 0U && region_.height != 0U &&
        region_.height <= bytes_ / stride_bytes_;
}
void FilledCaptureSlotLease::reset() noexcept {
 identity_ = {};
 slot_ = 0U;
 sequence_ = 0U;
 data_ = nullptr;
 bytes_ = 0U;
 stride_bytes_ = 0U;
 pixel_format_ = 0U;
 region_ = {};
 capture_ns_ = 0U;
 produced_ns_ = 0U;
 arrival_ = {};
 short_frame_ = false;
 transport_ = CaptureTransport::V4l2;
 source_ = {};
 conversion_ = {};
}
FilledCaptureSlotLease FilledCaptureSlotLeaseAuthority::Create(const CaptureSessionIdentity identity, const std::uint32_t slot, const std::uint64_t sequence, const std::uint8_t* const data,
 const std::size_t bytes, const std::size_t stride_bytes, const std::uint32_t pixel_format, const CaptureRegion region, const std::uint64_t capture_ns, const bool short_frame,
 const std::uint64_t produced_ns, SourceArrival arrival, CaptureTransport transport) noexcept {
 return FilledCaptureSlotLease{identity, slot, sequence, data, bytes, stride_bytes, pixel_format, region, capture_ns, short_frame, produced_ns, arrival, transport};
}
void FilledCaptureSlotLeaseAuthority::Consume(FilledCaptureSlotLease& lease) noexcept { lease.reset(); }
}  // namespace mmltk::backend::media::capture
