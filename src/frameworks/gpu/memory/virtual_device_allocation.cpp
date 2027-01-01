#include "virtual_device_allocation.h"
#include "pch_std.h"

namespace mmltk::frameworks::gpu {
CUdeviceptr VirtualDeviceAllocation::CheckedAddress(CUdeviceptr base, std::size_t capacity,
                                                    std::size_t offset, std::size_t bytes,
                                                    std::size_t alignment) noexcept {
  if (!base || !bytes || offset > capacity || bytes > capacity - offset ||
      !std::has_single_bit(alignment) ||
      capacity - 1 > std::numeric_limits<CUdeviceptr>::max() - base || (base + offset) % alignment)
    return 0;
  return base + offset;
}

CUresult VirtualDeviceAllocation::Allocate(int device, std::size_t bytes) noexcept {
  return Open(device, bytes, -1, nullptr);
}

CUresult VirtualDeviceAllocation::OpenShared(int device, std::size_t bytes, int inherited,
                                             int& descriptor) noexcept {
  return Open(device, bytes, inherited, &descriptor);
}

CUresult VirtualDeviceAllocation::Open(int device, std::size_t bytes, int inherited,
                                       int* descriptor) noexcept {
  if (!empty() || !bytes || device < 0)
    return CUDA_ERROR_INVALID_VALUE;
  CUmemAllocationProp properties{};
  properties.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  properties.location = {CU_MEM_LOCATION_TYPE_DEVICE, device};
  if (descriptor)
    properties.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
  if (inherited >= 0) {
    auto status = cuMemImportFromShareableHandle(
        &backing_, reinterpret_cast<void*>(static_cast<std::intptr_t>(inherited)),
        properties.requestedHandleTypes);
    if (status != CUDA_SUCCESS)
      return status;
    status = cuMemGetAllocationPropertiesFromHandle(&properties, backing_);
    if (status != CUDA_SUCCESS)
      return status;
    if (properties.type != CU_MEM_ALLOCATION_TYPE_PINNED ||
        properties.location.type != CU_MEM_LOCATION_TYPE_DEVICE || properties.location.id != device)
      return CUDA_ERROR_INVALID_DEVICE;
  } else if (descriptor) {
    int supported{};
    if (cuDeviceGetAttribute(&supported,
                             CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WITH_CUDA_VMM_SUPPORTED,
                             device) == CUDA_SUCCESS &&
        supported)
      properties.allocFlags.gpuDirectRDMACapable = 1;
  }
  std::size_t granularity{};
  auto status =
      cuMemGetAllocationGranularity(&granularity, &properties, CU_MEM_ALLOC_GRANULARITY_MINIMUM);
  if (status != CUDA_SUCCESS)
    return status;
  if (!granularity || bytes > std::numeric_limits<std::size_t>::max() - (granularity - 1))
    return CUDA_ERROR_INVALID_VALUE;
  bytes_ = ((bytes + granularity - 1) / granularity) * granularity;
  if (inherited < 0) {
    status = cuMemCreate(&backing_, bytes_, &properties, 0);
    if (status != CUDA_SUCCESS)
      return status;
    if (descriptor)
      status =
          cuMemExportToShareableHandle(descriptor, backing_, properties.requestedHandleTypes, 0);
    if (status != CUDA_SUCCESS)
      return status;
  }
  status = cuMemAddressReserve(&address_, bytes_, 0, 0, 0);
  if (status != CUDA_SUCCESS)
    return status;
  status = cuMemMap(address_, bytes_, 0, backing_, 0);
  if (status != CUDA_SUCCESS)
    return status;
  mapped_ = true;
  CUmemAccessDesc access{properties.location, CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
  return cuMemSetAccess(address_, bytes_, &access, 1);
}

CUresult VirtualDeviceAllocation::Release() noexcept {
  if (mapped_) {
    const auto status = cuMemUnmap(address_, bytes_);
    if (status != CUDA_SUCCESS)
      return status;
    mapped_ = false;
  }
  if (address_) {
    const auto status = cuMemAddressFree(address_, bytes_);
    if (status != CUDA_SUCCESS)
      return status;
    address_ = 0;
  }
  if (backing_) {
    const auto status = cuMemRelease(backing_);
    if (status != CUDA_SUCCESS)
      return status;
    backing_ = 0;
  }
  bytes_ = 0;
  return CUDA_SUCCESS;
}
}  // namespace mmltk::frameworks::gpu
