#pragma once
#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>

namespace mmltk::common::system {
/// Linux thread memory policy represented by its mode and native NUMA node mask.
struct MemoryPolicy final {
  /// Memory placement mode including any static or relative node flags.
  int mode = 0;
  /// Native words holding one bit per selected NUMA node.
  std::vector<unsigned long> mask;
};

/// Read the caller's memory policy into a newly sized mask covering possible host nodes.
[[nodiscard]] MemoryPolicy capture_memory_policy();
/// Refresh a previously prepared, nonempty mask in place, throwing if the kernel rejects the
/// supplied capacity. The operation neither allocates nor changes mask extent.
void capture_memory_policy(MemoryPolicy& prepared);
/// Construct a static single-node binding without applying it, rejecting out-of-range or forbidden
/// nodes.
[[nodiscard]] MemoryPolicy prepare_bound_memory_policy(int node);
/// Apply the supplied mode and node mask to the calling thread, throwing if the kernel rejects
/// them.
void restore_memory_policy(const MemoryPolicy&);
/// Bind future allocations on the calling thread to one permitted node and verify the effective
/// policy.
void bind_memory_node(int node);
/// Return the single selected node of a bind policy or minus one for any other mode, empty mask or
/// multiple nodes.
[[nodiscard]] int bound_memory_node(const MemoryPolicy&);
/// Return the cached host page size in bytes, throwing if it cannot be determined.
[[nodiscard]] std::size_t host_page_size();
/// Round a byte count up to whole host pages and throw on arithmetic overflow.
[[nodiscard]] std::size_t page_rounded_bytes(std::size_t);
/// Verify NUMA placement of every page touched by a caller-locked byte range without acquiring the
/// lock.
void verify_locked_numa_pages(void* address, std::size_t bytes, int node);

/// Own page-rounded working storage on one NUMA node, retaining capacity until growth, reset or
/// destruction. Bind anonymous pages before prefault and verify placement before publishing a new
/// extent.
class NumaMemory final {
public:
  /// Select whether prepared pages must stay resident after allocation.
  enum class Lock {
    /// Prefault and verify the pages without requesting a residency lock.
    None,
    /// Require a successful page lock before admitting the mapping.
    Pages
  };
  /// Validate the target memory node and remember the optional lock requirement without allocating
  /// pages.
  explicit NumaMemory(int node, Lock = Lock::None);
  /// Release any retained page lock and mapping.
  ~NumaMemory();
  /// Prevent another owner from freeing the same NUMA allocation.
  NumaMemory(const NumaMemory&) = delete;
  /// Disallow sharing cleanup responsibility by copying a mapping.
  NumaMemory& operator=(const NumaMemory&) = delete;
  /// Take the existing mapping and its placement and lock settings without copying bytes.
  NumaMemory(NumaMemory&&) noexcept;
  /// Release current storage before taking the source's mapping and settings.
  NumaMemory& operator=(NumaMemory&&) noexcept;
  /// Grow only when needed and retain the old mapping on failure. Successful growth discards the
  /// previous contents.
  void ensure_bytes(std::size_t);

  /// Ensure the requested minimum and borrow the full retained byte capacity until growth, reset or
  /// release. Failed growth leaves the existing allocation intact.
  [[nodiscard]] std::span<std::byte> ensure_storage(std::size_t bytes) {
    ensure_bytes(bytes);
    return {static_cast<std::byte*>(data_), bytes_};
  }

  /// Unlock and unmap retained storage while preserving placement and locking preferences for
  /// reuse.
  void reset() noexcept;
  /// Check every allocated page against the selected node, doing nothing when empty.
  void verify() const;
  /// Require an existing allocation, lock it if necessary and verify placement, retaining the lock
  /// preference for future growth.
  void lock_pages();

  /// Borrow the mapping's base address or obtain null when no storage is allocated.
  [[nodiscard]] void* data() const noexcept { return data_; }

  /// Return the page-rounded allocated byte count, which can exceed the last request.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept { return bytes_; }

  /// Return the node selected for current and future allocations.
  [[nodiscard]] int node() const noexcept { return node_; }

  /// Test for both an active allocation and a retained page lock.
  [[nodiscard]] bool locked() const noexcept { return data_ && lock_ == Lock::Pages; }

private:
  /// Required NUMA node for allocation and placement checks.
  int node_;
  /// Residency requirement carried across replacements and resets.
  Lock lock_;
  /// Owned anonymous mapping, initially null.
  void* data_ = nullptr;
  /// Current mapped extent in bytes used for verification, unlocking and unmapping.
  std::size_t bytes_ = 0;
};

/// Polymorphic allocator that binds and verifies each independent allocation on one NUMA node.
class NumaMemoryResource final : public std::pmr::memory_resource {
public:
  /// Validate a permitted node and select whether each allocation requires page locking.
  explicit NumaMemoryResource(int node, NumaMemory::Lock = NumaMemory::Lock::None);

  /// Return the NUMA node used by this resource's allocations.
  [[nodiscard]] int node() const noexcept { return node_; }

private:
  /// Allocate aligned page-rounded storage, reserving at least one page even for a zero-byte
  /// request.
  void* do_allocate(std::size_t, std::size_t) override;
  /// Unmap the extent computed from the original byte request, releasing any page lock with the
  /// mapping.
  void do_deallocate(void*, std::size_t, std::size_t) override;
  /// Treat only the same resource instance as interchangeable for deallocation.
  bool do_is_equal(const std::pmr::memory_resource&) const noexcept override;
  /// Node required for every allocation served by this resource.
  int node_;
  /// Page residency policy applied before returning each allocation.
  NumaMemory::Lock lock_;
};
}  // namespace mmltk::common::system
