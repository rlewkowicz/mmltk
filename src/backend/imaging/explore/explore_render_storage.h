#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mmltk::backend::imaging::explore {
/// Carry CUDA operation results through the host storage interface.
using ExploreStorageStatus = std::int32_t;
/// Zero indicates successful allocation, release or submission.
inline constexpr ExploreStorageStatus kExploreStorageSuccess = 0;

/// Supply nonthrowing allocation and release callbacks for both memory domains.
struct ExploreCudaAllocationApi final {
  /// Opaque borrowed state passed unchanged to each callback.
  void* context = nullptr;
  /// Obtain device storage of the requested byte size.
  ExploreStorageStatus (*allocate_device)(void*, void**, std::size_t) noexcept = nullptr;
  /// Release a device address obtained through this API.
  ExploreStorageStatus (*release_device)(void*, void*) noexcept = nullptr;
  /// Obtain page-locked host storage of the requested byte size.
  ExploreStorageStatus (*allocate_pinned)(void*, void**, std::size_t) noexcept = nullptr;
  /// Return page-locked memory to its allocating owner.
  ExploreStorageStatus (*release_pinned)(void*, void*) noexcept = nullptr;

  /// Require all four callbacks, allowing a null context.
  [[nodiscard]] bool valid() const noexcept {
    return allocate_device != nullptr && release_device != nullptr && allocate_pinned != nullptr &&
           release_pinned != nullptr;
  }
};
/// Choose the allocation domain for a reusable render buffer.
enum class ExploreBufferMemory : std::uint8_t {
  /// Use page-locked host memory sized to the request.
  PinnedHost,
  /// Use device memory with growth headroom.
  Device,
};

/// Reuse storage across submissions. Reset explicitly after dependent work finishes and before
/// destruction.
class ExploreHighWaterBuffer final {
public:
  /// Choose the memory domain and create empty bookkeeping without allocating pixels.
  explicit ExploreHighWaterBuffer(ExploreBufferMemory memory = ExploreBufferMemory::Device);
  /// Destroy bookkeeping only. Release outstanding allocations with reset first.
  ~ExploreHighWaterBuffer();
  /// Prevent copying the sole owner of active and pending addresses.
  ExploreHighWaterBuffer(const ExploreHighWaterBuffer&) = delete;
  /// Disallow replacing ownership by copy assignment.
  ExploreHighWaterBuffer& operator=(const ExploreHighWaterBuffer&) = delete;
  /// Keep the buffer at a stable address throughout its lifetime.
  ExploreHighWaterBuffer(ExploreHighWaterBuffer&&) = delete;
  /// Prevent transfer of live allocation state by move assignment.
  ExploreHighWaterBuffer& operator=(ExploreHighWaterBuffer&&) = delete;
  /// Bind callbacks before use, keeping their context alive through reset. Binding while
  /// allocations remain terminates.
  void bind(ExploreCudaAllocationApi api) noexcept;
  /// Ensure at least the requested bytes, returning false on failure. Growth can invalidate
  /// borrowed pointers and contents.
  [[nodiscard]] bool ensure_bytes(std::size_t required) noexcept;
  /// Release active and pending storage, returning CUDA status. Check ownership before discarding
  /// failed releases.
  [[nodiscard]] ExploreStorageStatus reset() noexcept;
  /// Borrow the writable active address until replacement or release, or null when absent.
  [[nodiscard]] void* data() noexcept;
  /// Borrow read-only active storage until replacement or release.
  [[nodiscard]] const void* data() const noexcept;
  /// Return current reusable bytes, including device growth headroom.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept;
  /// Return the status of the latest capacity or release attempt.
  [[nodiscard]] ExploreStorageStatus last_failure() const noexcept;
  /// Include pending and candidate addresses when checking for remaining ownership.
  [[nodiscard]] bool owns_allocation() const noexcept;

private:
  struct Owner;
  /// Own allocation bookkeeping separately from the caller-provided allocator context.
  std::unique_ptr<Owner> owner_;
};
}  // namespace mmltk::backend::imaging::explore
