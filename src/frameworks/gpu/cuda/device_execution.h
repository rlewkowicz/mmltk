#pragma once
#include <array>
#include <cstdint>
#include <string>
#include "common/system/numa_topology.h"

namespace mmltk::frameworks::gpu {
/// Associate one visible CUDA device with its resolved host CPU and memory placement.
struct DeviceExecution final {
  /// Compare device identity, reported locality and effective placement.
  bool operator==(const DeviceExecution&) const = default;
  /// CUDA-visible ordinal, initially invalid.
  int device = -1;
  /// Lowercase PCI address used for host topology lookup.
  std::string pci_identity{};
  /// Driver or sysfs locality before resolution, negative when unknown.
  int reported_numa_node = -1;
  /// Permitted host memory node and ordered CPUs for this device.
  mmltk::common::system::ExecutionPlacement placement;
};

/// Resolve the ordinal's PCI and host placement, rejecting conflicting NUMA choices or unavailable
/// eligible CPUs.
/// @param device CUDA ordinal visible to the current process.
/// @param numa_node Requested host node. A negative value leaves placement to the resolver.
/// @param eligible_cpus Optional CPU list restricting the resolved placement.
/// @return Device identity, reported locality and effective host placement.
[[nodiscard]] DeviceExecution resolve_device_execution(int device,
                                                       const mmltk::common::system::NumaTopology&,
                                                       int numa_node = -1,
                                                       const std::string& eligible_cpus = {});
/// Find the visible ordinal matching all 16 UUID bytes or throw.
[[nodiscard]] int resolve_device_uuid(const std::array<std::uint8_t, 16U>&);
}  // namespace mmltk::frameworks::gpu
