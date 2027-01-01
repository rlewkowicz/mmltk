#include "capture_types.h"
#include <cstddef>
#include <cstdint>
#include <exception>
#include <utility>
#include <atomic>
#include "common/types/generation.h"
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
  if (const auto previous = common::types::try_increment_identity(source, 0U))
    return *previous + 1U;
  return 0U;
}

FilledCaptureSlotLease::~FilledCaptureSlotLease() noexcept {
  if (valid())
    std::terminate();
}

FilledCaptureSlotLease::FilledCaptureSlotLease(FilledCaptureSlotLease&& other) noexcept {
  *this = std::move(other);
}

FilledCaptureSlotLease& FilledCaptureSlotLease::operator=(FilledCaptureSlotLease&& other) noexcept {
  if (this == &other)
    return *this;
  if (valid())
    std::terminate();
  description_ = std::exchange(other.description_, {});
  source_ = std::exchange(other.source_, {});
  conversion_ = std::move(other.conversion_);
  return *this;
}

bool FilledCaptureSlotLease::valid() const noexcept {
  return identity().valid() && sequence() != 0U && data() != nullptr && bytes() != 0U &&
         stride_bytes() != 0U && pixel_format() != 0U && region().width != 0U &&
         region().height != 0U && region().height <= bytes() / stride_bytes();
}

FilledCaptureSlotLease FilledCaptureSlotLeaseAuthority::Create(
    FilledCaptureSlotLease::Description description, frameworks::gpu::DmaImageRead source,
    frameworks::gpu::DeviceDmaPool::Lease conversion) noexcept {
  FilledCaptureSlotLease lease;
  lease.description_ = description;
  lease.source_ = std::move(source);
  lease.conversion_ = std::move(conversion);
  return lease;
}

void FilledCaptureSlotLeaseAuthority::Consume(FilledCaptureSlotLease& lease) noexcept {
  lease.description_ = {};
  lease.source_ = {};
  lease.conversion_ = {};
}
}  // namespace mmltk::backend::media::capture
