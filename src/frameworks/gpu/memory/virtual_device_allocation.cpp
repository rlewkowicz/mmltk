#include "virtual_device_allocation.h"
#include <limits>
#include <bit>
namespace mmltk::frameworks::gpu {
CUdeviceptr VirtualDeviceAllocation::CheckedAddress(CUdeviceptr base, std::size_t capacity, std::size_t offset, std::size_t bytes, std::size_t alignment) noexcept {
 if (!base || !bytes || offset > capacity || bytes > capacity - offset || !std::has_single_bit(alignment) ||
     capacity - 1 > std::numeric_limits<CUdeviceptr>::max() - base || (base + offset) % alignment) return 0;
 return base + offset;
}
CUresult VirtualDeviceAllocation::Allocate(int device, std::size_t bytes) noexcept {
 if (!empty() || !bytes || device < 0) return CUDA_ERROR_INVALID_VALUE;
 CUmemAllocationProp properties{};
 properties.type = CU_MEM_ALLOCATION_TYPE_PINNED;
 properties.location = {CU_MEM_LOCATION_TYPE_DEVICE, device};
 std::size_t granularity{};
 auto status = cuMemGetAllocationGranularity(&granularity, &properties, CU_MEM_ALLOC_GRANULARITY_MINIMUM);
 if (status != CUDA_SUCCESS) return status;
 if (!granularity || bytes > std::numeric_limits<std::size_t>::max() - (granularity - 1)) return CUDA_ERROR_INVALID_VALUE;
 bytes_ = ((bytes + granularity - 1) / granularity) * granularity;
 status = cuMemCreate(&backing_, bytes_, &properties, 0);
 if (status != CUDA_SUCCESS) return status;
 status = cuMemAddressReserve(&address_, bytes_, 0, 0, 0);
 if (status != CUDA_SUCCESS) return status;
 status = cuMemMap(address_, bytes_, 0, backing_, 0);
 if (status != CUDA_SUCCESS) return status;
 mapped_ = true;
 CUmemAccessDesc access{properties.location, CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
 return cuMemSetAccess(address_, bytes_, &access, 1);
}
CUresult VirtualDeviceAllocation::Release() noexcept {
 if (mapped_) {
  const auto status = cuMemUnmap(address_, bytes_);
  if (status != CUDA_SUCCESS) return status;
  mapped_ = false;
 }
 if (address_) {
  const auto status = cuMemAddressFree(address_, bytes_);
  if (status != CUDA_SUCCESS) return status;
  address_ = 0;
 }
 if (backing_) {
  const auto status = cuMemRelease(backing_);
  if (status != CUDA_SUCCESS) return status;
  backing_ = 0;
 }
 bytes_ = 0;
 return CUDA_SUCCESS;
}
}  // namespace mmltk::frameworks::gpu
