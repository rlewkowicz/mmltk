#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>

namespace mmltk::frameworks::gpu {
/// Classify resource release by whether completion or further cleanup can be established.
enum class CudaFailureDisposition : std::uint8_t {
  /// The release operation completed successfully.
  Released,
  /// An ordinary failure leaves cleanup eligible for another attempt.
  Retryable,
  /// Context loss or runtime shutdown prevents establishing resource release.
  Unproved,
};

/// Map a CUDA result to successful, retryable or unprovable release.
[[nodiscard]] constexpr CudaFailureDisposition cuda_failure_disposition(
    const cudaError_t status) noexcept {
  if (status == cudaSuccess)
    return CudaFailureDisposition::Released;
  if (status == cudaErrorContextIsDestroyed || status == cudaErrorCudartUnloading)
    return CudaFailureDisposition::Unproved;
  return CudaFailureDisposition::Retryable;
}

/// Test specifically for context destruction or runtime unloading.
[[nodiscard]] constexpr bool cuda_custody_unproved(const cudaError_t status) noexcept {
  return cuda_failure_disposition(status) == CudaFailureDisposition::Unproved;
}
}  // namespace mmltk::frameworks::gpu
