#pragma once
#include <cuda.h>
#include <cstddef>

namespace mmltk::frameworks::gpu {
// Device-local storage accessible from every context on its device. The physical
// owner calls Release only after readers settle, retaining this complete state
// when release fails, just as for ordinary CUDA allocation handles.
/// Explicitly release this virtual mapping after readers settle, including partial state left by
/// failed setup. Destruction performs no driver cleanup.
class VirtualDeviceAllocation final {
public:
  /// Starts with neither a reserved address nor physical backing.
  VirtualDeviceAllocation() = default;
  /// Prevents two objects from releasing the same driver handles.
  VirtualDeviceAllocation(const VirtualDeviceAllocation&) = delete;
  /// Disallows copying over a potentially live virtual mapping.
  VirtualDeviceAllocation& operator=(const VirtualDeviceAllocation&) = delete;
  /// Creates local read-write storage rounded to the device granularity and returns CUDA status.
  [[nodiscard]] CUresult Allocate(int device, std::size_t bytes) noexcept;
  // Shareable mappings retain their own driver handle until explicit release.
  /// Borrow an inherited descriptor for import, or pass a negative value to export a caller-owned
  /// descriptor. Export can precede a later mapping failure.
  [[nodiscard]] CUresult OpenShared(int device, std::size_t bytes, int inherited,
                                    int& descriptor) noexcept;
  /// Unmaps, frees the address and releases backing in order, preserving unfinished steps on error.
  [[nodiscard]] CUresult Release() noexcept;
  /// Returns zero for an empty, overflowing, out-of-bounds or incorrectly aligned byte range.
  [[nodiscard]] static CUdeviceptr CheckedAddress(CUdeviceptr base, std::size_t capacity,
                                                  std::size_t offset, std::size_t bytes,
                                                  std::size_t alignment = 1) noexcept;

  /// Reports rounded physical bytes while the backing handle remains owned.
  [[nodiscard]] std::size_t resident_bytes() const noexcept { return backing_ ? bytes_ : 0; }

  /// Returns the reservation base, usable after successful mapping and access setup.
  [[nodiscard]] CUdeviceptr data() const noexcept { return address_; }

  /// Checks that both address reservation and physical backing have been relinquished.
  [[nodiscard]] bool empty() const noexcept { return !address_ && !backing_; }

private:
  /// Validates the device and extent, acquires backing and installs a read-write virtual mapping.
  [[nodiscard]] CUresult Open(int, std::size_t, int, int*) noexcept;
  /// Reserved GPU address retained until the address range is freed.
  CUdeviceptr address_{};
  /// Driver handle for created or imported physical memory.
  CUmemGenericAllocationHandle backing_{};
  /// Extent rounded up to the device's minimum allocation granularity in bytes.
  std::size_t bytes_{};
  /// Tracks whether unmapping must precede address release.
  bool mapped_{};
};
}  // namespace mmltk::frameworks::gpu
