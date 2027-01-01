#pragma once
#include <cstdint>
#include <cuda_runtime_api.h>
#include "compiled_slice.h"

namespace mmltk::backend::data {
/// Continue a calibration digest across ordered slices on one CUDA stream, excluding physical
/// padding. Each prefix comes before its slice. The first call initializes the state and the final
/// call emits the result.
struct CalibrationHash final {
  /// Retain the running checksum words between image submissions.
  std::uint32_t hash[8];
  /// Collect partial input blocks across successive slices.
  std::uint32_t block[16];
  /// Track bytes processed so far, including final digest padding once the last slice is appended.
  std::uint64_t length;
  /// Receive the final 32-byte digest after the last slice.
  std::uint8_t digest[32];
};

/// Supply a bounded sequence of metadata bytes before one calibration image.
struct CalibrationPrefix final {
  /// Hold up to 192 prefix bytes inline for submission.
  std::uint8_t bytes[192]{};
  /// Select the populated byte range at the start of the prefix.
  unsigned count{};
};

/// Append the prefix and useful slice bytes in stream order, initializing on the first call and
/// writing the digest on the final call.
[[nodiscard]] cudaError_t append_calibration(CalibrationHash*, CalibrationPrefix, CompiledSlice,
                                             bool first, bool final, cudaStream_t) noexcept;
/// Queue a finite-pixel check that records the earliest bad ordinal. Initialize the device result
/// to UINT_MAX before submitting the batch on this stream.
[[nodiscard]] cudaError_t check_calibration(CompiledSlice, unsigned ordinal, unsigned* first_bad,
                                            cudaStream_t) noexcept;
}  // namespace mmltk::backend::data
