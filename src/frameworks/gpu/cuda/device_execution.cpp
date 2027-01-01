#include "device_inventory.h"
#include "device_execution.h"
#include <cuda.h>
#include "pch_std.h"
#include "common/system/cpu_affinity.h"
#include "cuda_error.h"

namespace mmltk::frameworks::gpu {
std::vector<CudaDeviceFact> discover_cuda_devices() {
  ensure_cuda_driver_ok(cuInit(0), "initialize CUDA device inventory");
  int count = 0;
  ensure_cuda_driver_ok(cuDeviceGetCount(&count), "enumerate CUDA devices");
  if (count < 0 || static_cast<std::size_t>(count) > kCudaDeviceCapacity)
    throw std::runtime_error("CUDA device inventory exceeds capacity");
  std::vector<CudaDeviceFact> result;
  result.reserve(static_cast<std::size_t>(count));
  for (int ordinal = 0; ordinal < count; ++ordinal) {
    CUdevice device;
    std::array<char, 256U> name{};
    std::size_t bytes = 0U;
    ensure_cuda_driver_ok(cuDeviceGet(&device, ordinal), "resolve CUDA device ordinal");
    ensure_cuda_driver_ok(cuDeviceGetName(name.data(), name.size(), device),
                          "read CUDA device name");
    ensure_cuda_driver_ok(cuDeviceTotalMem(&bytes, device), "read CUDA device memory");
    result.push_back({ordinal, name.data(), bytes});
  }
  return result;
}

int resolve_device_uuid(const std::array<std::uint8_t, 16U>& expected) {
  ensure_cuda_driver_ok(cuInit(0), "initialize graphics device discovery");
  int count = 0;
  ensure_cuda_driver_ok(cuDeviceGetCount(&count), "enumerate CUDA-visible graphics devices");
  for (int ordinal = 0; ordinal < count; ++ordinal) {
    CUdevice device;
    CUuuid uuid{};
    ensure_cuda_driver_ok(cuDeviceGet(&device, ordinal), "resolve CUDA-visible graphics device");
    ensure_cuda_driver_ok(cuDeviceGetUuid(&uuid, device), "read graphics device UUID");
    if (std::memcmp(uuid.bytes, expected.data(), expected.size()) == 0)
      return ordinal;
  }
  throw std::runtime_error("workspace graphics device UUID is not visible to CUDA");
}

DeviceExecution resolve_device_execution(int ordinal,
                                         const mmltk::common::system::NumaTopology& topology,
                                         int numa_node, const std::string& eligible_cpus) {
  const auto eligible = eligible_cpus.empty()
                            ? std::vector<int>{}
                            : mmltk::common::system::resolve_cpu_affinity(eligible_cpus);
  ensure_cuda_driver_ok(cuInit(0), "initialize GPU placement discovery");
  CUdevice device;
  ensure_cuda_driver_ok(cuDeviceGet(&device, ordinal), "resolve actual CUDA-visible device");
  DeviceExecution result;
  result.device = ordinal;
  std::array<char, 32> address{};
  ensure_cuda_driver_ok(cuDeviceGetPCIBusId(address.data(), address.size(), device),
                        "resolve GPU PCI identity");
  result.pci_identity = address.data();
  std::ranges::transform(result.pci_identity, result.pci_identity.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#if CUDA_VERSION >= 12040
  const auto attribute =
      cuDeviceGetAttribute(&result.reported_numa_node, CU_DEVICE_ATTRIBUTE_HOST_NUMA_ID, device);
  if (attribute != CUDA_SUCCESS && attribute != CUDA_ERROR_INVALID_VALUE &&
      attribute != CUDA_ERROR_NOT_SUPPORTED)
    ensure_cuda_driver_ok(attribute, "resolve GPU host NUMA identity");
  if (attribute != CUDA_SUCCESS)
    result.reported_numa_node = -1;
#endif
  if (result.reported_numa_node < 0) {
    std::ifstream input("/sys/bus/pci/devices/" + result.pci_identity + "/numa_node");
    if (!(input >> result.reported_numa_node))
      result.reported_numa_node = -1;
  }
  try {
    result.placement = mmltk::common::system::resolve_placement(topology, result.reported_numa_node,
                                                                numa_node, eligible);
  } catch (const std::invalid_argument& error) {
    throw std::invalid_argument("CUDA device " + std::to_string(ordinal) + " (PCI " +
                                result.pci_identity + ") placement: " + error.what() +
                                "; select --numa-node <GPU-local permitted node>");
  }
  return result;
}
}  // namespace mmltk::frameworks::gpu
