#pragma once
#include <sched.h>
#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace mmltk::common::system {
/// Own a dynamically sized CPU mask reusable for reading and applying calling-thread affinity.
class CpuAffinity final {
public:
  /// Allocate a cleared mask for at least one CPU slot, throwing on allocation or rounding failure.
  explicit CpuAffinity(std::size_t requested);
  /// Read the current affinity, doubling an undersized mask while the next size fits the growth
  /// limit and throwing on failure.
  [[nodiscard]] static CpuAffinity capture(std::size_t initial = CPU_SETSIZE,
                                           std::size_t limit = std::numeric_limits<int>::max(),
                                           const char* operation = "sched_getaffinity");
  /// Attempt a single affinity read into existing storage, returning zero on success or errno on
  /// failure.
  [[nodiscard]] int try_capture() noexcept;
  /// Refresh the current mask in place or throw if the existing allocation cannot capture it.
  void recapture();
  /// Replace the mask after verifying every CPU index fits the requested slot count.
  void assign(std::span<const int> cpus);
  /// Set the calling thread's affinity from the stored bits or throw the pthread error.
  void apply() const;
  /// Return the allocated bit count including word padding, which may exceed the requested count.
  [[nodiscard]] std::size_t capacity() const noexcept;
  /// Count selected logical CPUs across the full allocated mask.
  [[nodiscard]] std::size_t count() const noexcept;
  /// Copy the selected CPU identifiers in ascending order.
  [[nodiscard]] std::vector<int> cpus() const;
  /// Require identical allocated byte lengths and matching affinity bits.
  [[nodiscard]] bool operator==(const CpuAffinity& other) const noexcept;

private:
  /// Pair the dynamic CPU mask allocation with its scheduler-specific release operation.
  struct Deleter {
    /// Return a dynamically allocated CPU set to the scheduler allocator.
    void operator()(cpu_set_t* mask) const noexcept;
  };

  /// Logical slot count used to reject out-of-range assignments.
  std::size_t requested_;
  /// Word-rounded storage size in bytes passed to scheduler operations.
  std::size_t bytes_;
  /// Exclusively own the native mask used for all affinity reads and updates.
  std::unique_ptr<cpu_set_t, Deleter> mask_;
};

/// Return the calling thread's allowed CPUs in ascending order or throw if the set cannot be read
/// or is empty.
std::vector<int> allowed_cpu_set();
/// Expand comma-separated CPU numbers and inclusive ranges into a sorted unique set, rejecting
/// descending ranges and empty results.
std::vector<int> parse_cpu_list(const std::string& spec);
/// Use the allowed set for an empty specification and reject explicitly requested CPUs outside it.
std::vector<int> resolve_cpu_affinity(const std::string& spec);
/// Format consecutive ascending CPU identifiers as inclusive ranges, preserving input order and
/// returning empty text for no CPUs.
std::string format_cpu_list(const std::vector<int>& cpus);
/// Apply a nonempty list of nonnegative CPUs and throw if the effective affinity differs after the
/// change.
void set_thread_affinity(const std::vector<int>& cpus);
/// Pin the calling worker round-robin by index, falling back to its allowed CPUs when no targets
/// are supplied.
void pin_thread_to_cpu(const std::vector<int>& cpus, size_t worker_index);
/// Set the calling thread's name using at most 15 bytes, ignoring empty names and propagating
/// pthread errors.
void set_thread_name(const std::string& name);
}  // namespace mmltk::common::system
