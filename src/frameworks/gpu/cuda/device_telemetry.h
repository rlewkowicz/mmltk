#pragma once
#include <memory>
#include <optional>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::frameworks::gpu {
/// Optional device-wide readings, preserving unavailable values as absent.
struct CudaDeviceTelemetry {
  /// Observed GPU activity from zero through 100 percent.
  std::optional<double> gpu_utilization_percent;
  /// Reported occupied device memory in bytes when consistent with total capacity.
  std::optional<double> gpu_memory_used_bytes;
  /// Reported device capacity in bytes, absent for invalid memory readings.
  std::optional<double> gpu_memory_total_bytes;
  /// GPU sensor measurement in degrees Celsius.
  std::optional<double> gpu_temperature_celsius;
  /// Compare both presence and numeric value of every reading.
  bool operator==(const CudaDeviceTelemetry&) const = default;
};
MMLTK_REFLECT_FIELDS(CudaDeviceTelemetry)

// One retained NVML session/physical-device handle, resolved by CUDA PCI identity.
// Call from an existing background owner. No threads, CUDA context, stream wait,
// or subprocess; samples are cached for one second across bursty publications.
/// Sample one device from an existing background owner without starting monitoring threads.
class CudaDeviceMonitor final {
public:
  /// Attempt to bind the CUDA ordinal to NVML, tolerating missing support.
  explicit CudaDeviceMonitor(int cuda_ordinal) noexcept;
  /// Release the monitor's retained management session.
  ~CudaDeviceMonitor() noexcept;
  /// Prevent duplicate ownership of the monitoring session.
  CudaDeviceMonitor(const CudaDeviceMonitor&) = delete;
  /// Keep cached counters associated with their original device.
  CudaDeviceMonitor& operator=(const CudaDeviceMonitor&) = delete;
  /// Return the cached one-second sample or empty observations when monitoring is unavailable.
  [[nodiscard]] CudaDeviceTelemetry Sample() noexcept;

private:
  struct Impl;
  /// Owned provider and sample cache, optionally absent after initialization failure.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::frameworks::gpu
