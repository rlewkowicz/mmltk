#pragma once
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/status.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
namespace mmltk::backend::media::capture {
struct CaptureDeviceApi;
namespace capture_internal {
// Full-frame host pages back USERPTR or USB upload staging. Registered request
// rings and GDR frame mappings have their own physical owners.
class CaptureFramePages final {
public:
 void allocate(CaptureTransport, bool registered_ring, std::uint32_t slots, std::size_t frame_bytes, std::size_t decoded_bytes = 0);
 std::size_t registered_bytes_per_slot() const noexcept;
 std::uint64_t lock_resident();
 std::uint8_t* data(std::uint32_t slot) const noexcept;
 // A decoded tail shares its slot's pin, return and quarantine. Only the
 // encoded prefix may be offered as USERPTR to the driver.
 std::uint8_t* pixels(std::uint32_t slot) const noexcept { return data(slot) + decoded_offset_; }
 std::size_t wire_bytes() const noexcept { return wire_bytes_; }
 void quarantine(std::uint32_t slot, cudaError_t) noexcept;
 void quarantine_all(cudaError_t) noexcept;
 Status release(const CaptureDeviceApi&);

private:
 struct Page {
  std::unique_ptr<frameworks::gpu::PinnedHostBuffer> storage;
  bool quarantined{};
 };
 std::vector<Page> pages_;
 std::size_t wire_bytes_{}, decoded_offset_{};
};
}  // namespace capture_internal
}  // namespace mmltk::backend::media::capture
