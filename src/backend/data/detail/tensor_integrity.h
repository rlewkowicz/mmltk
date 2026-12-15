#pragma once
#include <cstdint>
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
}  // namespace mmltk::backend::data::detail
