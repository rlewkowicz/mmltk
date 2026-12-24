#pragma once
#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>
namespace mmltk::common::system {
struct MemoryPolicy final {
 int mode = 0;
 std::vector<unsigned long> mask;
};
[[nodiscard]] MemoryPolicy capture_memory_policy();
// Capture on the calling thread into storage prepared by an earlier capture.
// This overload neither allocates nor changes the mask extent.
void capture_memory_policy(MemoryPolicy& prepared);
[[nodiscard]] MemoryPolicy prepare_bound_memory_policy(int node);
void restore_memory_policy(const MemoryPolicy&);
void bind_memory_node(int node);
[[nodiscard]] int bound_memory_node(const MemoryPolicy&);
[[nodiscard]] std::size_t host_page_size();
[[nodiscard]] std::size_t page_rounded_bytes(std::size_t);
void verify_locked_numa_pages(void* address, std::size_t bytes, int node);
// No allocator-cache pages: each extent is anonymous, bound before prefault,
// and verified before publication. Growth is transactional and high-water.
class NumaMemory final {
public:
 enum class Lock { None, Pages };
 explicit NumaMemory(int node, Lock = Lock::None);
 ~NumaMemory();
 NumaMemory(const NumaMemory&) = delete;
 NumaMemory& operator=(const NumaMemory&) = delete;
 NumaMemory(NumaMemory&&) noexcept;
 NumaMemory& operator=(NumaMemory&&) noexcept;
 void ensure_bytes(std::size_t);
 // Grow transactionally if needed and borrow the complete retained extent.
 [[nodiscard]] std::span<std::byte> ensure_storage(std::size_t bytes) {
  ensure_bytes(bytes);
  return {static_cast<std::byte*>(data_), bytes_};
 }
 void reset() noexcept;
 void verify() const;
 void lock_pages();
 [[nodiscard]] void* data() const noexcept { return data_; }
 [[nodiscard]] std::size_t capacity_bytes() const noexcept { return bytes_; }
 [[nodiscard]] int node() const noexcept { return node_; }
 [[nodiscard]] bool locked() const noexcept { return data_ && lock_ == Lock::Pages; }

private:
 int node_;
 Lock lock_;
 void* data_ = nullptr;
 std::size_t bytes_ = 0;
};
class NumaMemoryResource final : public std::pmr::memory_resource {
public:
 explicit NumaMemoryResource(int node, NumaMemory::Lock = NumaMemory::Lock::None);
 [[nodiscard]] int node() const noexcept { return node_; }

private:
 void* do_allocate(std::size_t, std::size_t) override;
 void do_deallocate(void*, std::size_t, std::size_t) override;
 bool do_is_equal(const std::pmr::memory_resource&) const noexcept override;
 int node_;
 NumaMemory::Lock lock_;
};
}  // namespace mmltk::common::system
