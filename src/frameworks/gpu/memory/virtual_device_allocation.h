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
 [[nodiscard]] CUresult Release() noexcept;
 [[nodiscard]] CUdeviceptr data() const noexcept { return address_; }
 [[nodiscard]] bool empty() const noexcept { return !address_ && !backing_; }

private:
 CUdeviceptr address_{};
 CUmemGenericAllocationHandle backing_{};
 std::size_t bytes_{};
 bool mapped_{};
};
}  // namespace mmltk::frameworks::gpu
