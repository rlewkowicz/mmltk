#pragma once
#include <atomic>
#include <cstdint>
namespace mmltk::frameworks::gpu {
inline constexpr std::uint64_t kWorkspaceAccessEmpty = 0U;
inline constexpr std::uint64_t kWorkspaceAccessWriting = 1U;
inline constexpr std::uint64_t kWorkspaceAccessAvailable = 2U;
inline constexpr std::uint64_t kWorkspaceAccessReading = 3U;
inline constexpr std::uint64_t kWorkspaceAccessMask = 3U;
inline constexpr std::uint64_t kWorkspaceAccessRevoked = std::uint64_t{1U} << 63U;
// The native producer owns this shared, generation-scoped physical access gate.
// Availability advertises completed pixels; it grants no reader custody.
struct alignas(64) ImageWorkspaceAccessSignal final {
 std::uint64_t access = kWorkspaceAccessEmpty;
 std::uint64_t generation = 0U;
 std::uint64_t allocation_identity = 0U;
 // Exact revoked Reading access token, published only after terminal GPU
 // retirement. Revocation forbids another browser read of this token;
 // reserving a subsequent native write clears it and advances the epoch.
 std::uint64_t terminal_read_complete = 0U;
 // An acquired reader may preserve padding from this physical allocation
 // across bounded writes of exactly this extent. Zero requires a full copy.
 std::uint64_t padding_generation = 0U;
 std::uint32_t bounded_width = 0U;
 std::uint32_t bounded_height = 0U;
};
static_assert(sizeof(ImageWorkspaceAccessSignal) == 64U);
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free);
}  // namespace mmltk::frameworks::gpu
