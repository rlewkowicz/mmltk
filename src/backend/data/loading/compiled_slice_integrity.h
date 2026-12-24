#pragma once
#include <cstdint>
#include <cuda_runtime_api.h>
#include "src/backend/data/loading/compiled_slice.h"
namespace mmltk::backend::data {
// SHA-256 continues on the same device stream across ordered slices. Each
// prefix precedes the useful bytes of its slice, excluding physical padding.
// The first call initializes the state and the final call writes the digest.
struct CalibrationHash final {
 std::uint32_t hash[8], block[16];
 std::uint64_t length;
 std::uint8_t digest[32];
};
struct CalibrationPrefix final {
 std::uint8_t bytes[192]{};
 unsigned count{};
};
[[nodiscard]] cudaError_t append_calibration(CalibrationHash*, CalibrationPrefix, CompiledSlice, bool first, bool final, cudaStream_t) noexcept;
// Initialize first_bad to UINT_MAX before submitting the batch on this stream.
[[nodiscard]] cudaError_t check_calibration(CompiledSlice, unsigned ordinal, unsigned* first_bad, cudaStream_t) noexcept;
}  // namespace mmltk::backend::data
