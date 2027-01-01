#pragma once
#include <atomic>
#include <cstdint>

namespace mmltk::frameworks::gpu {
/// Indicates that no completed image is advertised and a writer may claim the allocation.
inline constexpr std::uint64_t kWorkspaceAccessEmpty = 0U;
/// Marks exclusive producer access while pixels may change.
inline constexpr std::uint64_t kWorkspaceAccessWriting = 1U;
/// Advertises completed pixels eligible for a new reader or writer.
inline constexpr std::uint64_t kWorkspaceAccessAvailable = 2U;
/// Identifies an acquired external read that must settle before reuse.
inline constexpr std::uint64_t kWorkspaceAccessReading = 3U;
/// Extracts the physical access role from the low two bits.
inline constexpr std::uint64_t kWorkspaceAccessMask = 3U;
/// Blocks further browser acquisition while preserving an existing reader's access token.
inline constexpr std::uint64_t kWorkspaceAccessRevoked = std::uint64_t{1U} << 63U;

// The native producer owns this shared, generation-scoped physical access gate.
// Availability advertises completed pixels; it grants no reader custody.
/// Shares generation-scoped access and padding proofs between the producer and an external reader.
struct alignas(64) ImageWorkspaceAccessSignal final {
  /// Atomically packs the role, advancing write epoch and revocation flag.
  std::uint64_t access = kWorkspaceAccessEmpty;
  /// Identifies published pixels protected by the current physical access.
  std::uint64_t generation = 0U;
  /// Links this shared mapping to exactly one display allocation.
  std::uint64_t allocation_identity = 0U;
  /// Records the exact revoked read token after terminal GPU retirement until the next write claim.
  /// The next native write advances the epoch and clears the revocation.
  std::uint64_t terminal_read_complete = 0U;
  /// Identifies a sequence of compatible bounded writes, zero when a full copy is required.
  std::uint64_t padding_generation = 0U;
  /// Logical width in pixels for which existing padding may be preserved.
  std::uint32_t bounded_width = 0U;
  /// Logical row count covered by the padding preservation proof.
  std::uint32_t bounded_height = 0U;
};

static_assert(sizeof(ImageWorkspaceAccessSignal) == 64U);
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free);
}  // namespace mmltk::frameworks::gpu
