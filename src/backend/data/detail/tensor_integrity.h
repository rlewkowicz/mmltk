#pragma once
#include <cstdint>
#include <cuda_runtime_api.h>

// The NVCC boundary carries only addresses, checked lengths and digests.
// A digest covers one complete padded extent, potentially spanning slots.
namespace mmltk::backend::data::detail {
/// Group complete padded extents for device verification using only addresses, checked lengths and
/// expected digests.
struct IntegrityWave final {
  /// Bound a single launch to 32 independent integrity checks.
  static constexpr unsigned capacity = 32;
  /// Reserve space for up to 64 source fragments across all checks.
  static constexpr unsigned ranges = 64;
  /// Group ready jobs in fours for incremental verification and timing.
  static constexpr unsigned batch = 4;

  /// Describe one contiguous part of an extent that may span several slots.
  struct Fragment final {
    /// Borrow the device word sequence until verification completes.
    const std::uint32_t* words;
    /// Measure the nonempty fragment in whole 64-byte blocks, expressed in bytes.
    std::uint32_t bytes;
  };

  /// Associate a sequence of adjacent fragment descriptors with one expected checksum.
  struct Job final {
    /// Index the first fragment of this extent in the wave.
    unsigned first;
    /// Count consecutive fragments covered by this check.
    unsigned count;
    /// Store the expected 32-byte SHA-256 value for the whole padded extent.
    std::uint8_t digest[32];
  };

  /// Collect the bounded device ranges referenced by jobs.
  Fragment fragments[ranges];
  /// Keep one descriptor per independently verified payload.
  Job jobs[capacity];
  /// Select the populated prefix of the job array.
  unsigned count;
};

static_assert(sizeof(IntegrityWave) < 4096);
/// Queue verification on a nonzero stream and return CUDA argument or launch status. Retain input
/// fragments and one device result word per job through completion.
[[nodiscard]] cudaError_t verify_integrity(IntegrityWave, std::uint32_t* verified,
                                           cudaStream_t) noexcept;
}  // namespace mmltk::backend::data::detail
