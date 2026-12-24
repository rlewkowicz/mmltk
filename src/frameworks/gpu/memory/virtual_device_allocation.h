#pragma once
#include <cuda.h>
#include <cstddef>
namespace mmltk::frameworks::gpu {
// Device-local storage accessible from every context on its device. The physical
// owner calls Release only after readers settle, retaining this complete state
// when release fails, just as for ordinary CUDA allocation handles.
class VirtualDeviceAllocation final {
public:
 VirtualDeviceAllocation() = default;
 VirtualDeviceAllocation(const VirtualDeviceAllocation&) = delete;
 VirtualDeviceAllocation& operator=(const VirtualDeviceAllocation&) = delete;
 [[nodiscard]] CUresult Allocate(int device, std::size_t bytes) noexcept;
 // Shareable mappings retain their own driver handle until explicit release.
 [[nodiscard]] CUresult OpenShared(int device, std::size_t bytes, int inherited, int& descriptor) noexcept;
 [[nodiscard]] CUresult Release() noexcept;
 [[nodiscard]] static CUdeviceptr CheckedAddress(CUdeviceptr base, std::size_t capacity, std::size_t offset, std::size_t bytes, std::size_t alignment = 1) noexcept;
 [[nodiscard]] std::size_t resident_bytes() const noexcept { return backing_ ? bytes_ : 0; }
 [[nodiscard]] CUdeviceptr data() const noexcept { return address_; }
 [[nodiscard]] bool empty() const noexcept { return !address_ && !backing_; }

private:
 [[nodiscard]] CUresult Open(int, std::size_t, int, int*) noexcept;
 CUdeviceptr address_{};
 CUmemGenericAllocationHandle backing_{};
 std::size_t bytes_{};
 bool mapped_{};
};
}  // namespace mmltk::frameworks::gpu
