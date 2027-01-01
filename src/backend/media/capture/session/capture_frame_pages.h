#pragma once
#include "backend/media/capture/capture_types.h"
#include "backend/media/capture/status.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace mmltk::backend::media::capture {
struct CaptureDeviceApi;

namespace capture_internal {
/// Owns pinned full-frame pages for driver input or upload staging, including optional decoded
/// tails. Registered request rings and frame mappings have separate owners.
class CaptureFramePages final {
public:
  /// Allocates a page per USERPTR or unregistered upload slot with any decoded tail aligned to 64
  /// bytes, skipping registered USB rings and direct mappings.
  void allocate(CaptureTransport, bool registered_ring, std::uint32_t slots,
                std::size_t frame_bytes, std::size_t decoded_bytes = 0);
  /// Return the pinned capacity of a slot in bytes, or zero when no pages are allocated.
  std::size_t registered_bytes_per_slot() const noexcept;
  /// Lock all allocated pages into resident memory and return their combined capacity in bytes.
  std::uint64_t lock_resident();
  /// Borrow the wire or staging base for an allocated slot until release or quarantine.
  std::uint8_t* data(std::uint32_t slot) const noexcept;

  /// Borrows decoded pixels within an allocated slot, sharing its pin, return and quarantine with
  /// the encoded prefix. Offer only the encoded prefix to the driver.
  std::uint8_t* pixels(std::uint32_t slot) const noexcept { return data(slot) + decoded_offset_; }

  /// Return the byte limit safe to offer to the driver without exposing a decoded tail.
  std::size_t wire_bytes() const noexcept { return wire_bytes_; }

  /// Quarantine an affected slot once when CUDA settlement cannot be proved.
  void quarantine(std::uint32_t slot, cudaError_t) noexcept;
  /// Retain every allocation when queue retirement cannot be established.
  void quarantine_all(cudaError_t) noexcept;
  /// Release settled pages, notify the device for successful releases and return the first failure.
  Status release(const CaptureDeviceApi&);

private:
  /// Tracks one pinned allocation and whether ordinary release is safe.
  struct Page {
    /// Owns the slot’s pinned wire and decoded storage together.
    std::unique_ptr<frameworks::gpu::PinnedHostBuffer> storage;
    /// Prevents normal release after transfer ownership has become uncertain.
    bool quarantined{};
  };

  /// One page per host-backed slot in physical index order.
  std::vector<Page> pages_;
  /// Number of bytes available to the device at the start of each page.
  std::size_t wire_bytes_{};
  /// Byte displacement to decoded pixels, zero for a shared wire and pixel layout.
  std::size_t decoded_offset_{};
};
}  // namespace capture_internal
}  // namespace mmltk::backend::media::capture
