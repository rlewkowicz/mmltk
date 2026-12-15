#pragma once
#include <cstdint>
#include "src/backend/data/loading/compiled_slice.h"
#include <cuda_runtime_api.h>
// The NVCC boundary carries only addresses, checked lengths and digests.
// A digest covers one complete padded extent, potentially spanning slots.
namespace mmltk::backend::data::detail {
struct IntegrityWave final {
 static constexpr unsigned capacity = 32, ranges = 64, batch = 4;
 struct Fragment final {
  const std::uint32_t* words;
  std::uint32_t bytes;
 };
 struct Job final {
  unsigned first, count;
  std::uint8_t digest[32];
 };
 Fragment fragments[ranges];
 Job jobs[capacity];
 unsigned count;
};
static_assert(sizeof(IntegrityWave) < 4096);
[[nodiscard]] cudaError_t verify_integrity(IntegrityWave, std::uint32_t* verified, cudaStream_t) noexcept;
// Calibration hashes an ordered message of arbitrary-length metadata and
// useful RGB planes. Its partial block remains on the selected CUDA device.
struct CalibrationHash final {
 std::uint32_t hash[8],block[16];
 std::uint64_t length;
 std::uint8_t digest[32];
};
struct CalibrationPrefix final { std::uint8_t bytes[192]{}; unsigned count{}; };
[[nodiscard]] cudaError_t append_calibration(CalibrationHash*,CalibrationPrefix,CompiledSlice,bool first,bool final,cudaStream_t) noexcept;
[[nodiscard]] cudaError_t check_calibration(CompiledSlice,unsigned ordinal,unsigned* first_bad,cudaStream_t) noexcept;
}  // namespace mmltk::backend::data::detail
