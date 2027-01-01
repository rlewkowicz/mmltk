#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mmltk::frameworks::gpu {
/// Maximum number of visible devices accepted by inventory discovery.
inline constexpr std::size_t kCudaDeviceCapacity = 64U;

/// Driver-reported identity and total memory of one visible GPU.
struct CudaDeviceFact final {
  /// Zero-based index within the current CUDA visibility set.
  int ordinal = 0;
  /// Device name returned through the driver's 256-byte buffer.
  MMLTK_MAX_BYTES(256U) std::string name;
  /// Total device memory in bytes at discovery.
  std::uint64_t total_vram = 0U;
  /// Compare all reported inventory fields including ordinal.
  bool operator==(const CudaDeviceFact&) const = default;
};
MMLTK_REFLECT_FIELDS(CudaDeviceFact)
/// Enumerate visible devices in ordinal order, throwing on driver errors or excess capacity.
[[nodiscard]] std::vector<CudaDeviceFact> discover_cuda_devices();
}  // namespace mmltk::frameworks::gpu
