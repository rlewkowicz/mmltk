#pragma once
#include <cstddef>
#include <memory>
#include <sched.h>
#include <string>
#include <vector>
#include "numa_memory.h"
#include "numa_topology.h"

namespace mmltk::common::system {
/// Requested calling-thread placement, scheduler and I/O settings, verified when applied.
struct ExecutionPolicyRequest {
  /// Choose whether a worker uses an individual CPU or the entire admitted mask.
  enum class AffinityScope {
    /// Select one CPU by the worker index modulo the supplied list size.
    Worker,
    /// Apply the full CPU list so newly started helper threads can inherit its placement.
    Group
  };
  /// Candidate logical CPU identifiers, with an empty list retaining current affinity.
  std::vector<int> cpu_affinity;
  /// Optional Linux thread name, shortened to the first 15 bytes when applied.
  std::string thread_name;
  /// Zero-based round-robin position used for individual worker affinity.
  size_t worker_index = 0;
  /// Bind future allocations to this memory node, retaining existing policy for a negative value.
  int numa_node = -1;
  /// Requested nice value from minus 20 through minus 10, preserving any already higher priority.
  int target_nice = -10;
  /// Request best-effort I/O at priority level zero by default.
  bool storage_worker = true;
  /// Use zero for ordinary scheduling or a positive supported round-robin priority.
  int realtime_priority = 0;
  /// Select individual worker placement by default when an affinity list is supplied. Context
  /// helpers can inherit the local group instead.
  AffinityScope affinity_scope = AffinityScope::Worker;
  /// Prepare the complete placement for compute helpers without requesting the storage I/O boost.
  [[nodiscard]] static ExecutionPolicyRequest compute_group(const ExecutionPlacement& placement,
                                                            std::string name = {});

  /// Map a validated priority to ordinary scheduling at zero or round-robin scheduling otherwise.
  [[nodiscard]] static constexpr int scheduler_for_priority(int priority) noexcept {
    return priority ? SCHED_RR : SCHED_OTHER;
  }
};

/// Observed scheduling, memory and CPU configuration of one calling thread.
struct ExecutionPolicySnapshot {
  /// Effective allowed logical CPUs in ascending order.
  std::vector<int> affinity;
  /// System-wide online processor count, which can exceed the size of this thread's mask.
  int online_cpu_count = 0;
  /// Current nice value, with lower values indicating greater priority.
  int nice_value = 0;
  /// Linux scheduling policy reported by the thread library.
  int scheduler_policy = 0;
  /// Static priority associated with the observed scheduling policy.
  int scheduler_priority = 0;
  /// Linux I/O scheduling class extracted from the current priority.
  int io_class = 0;
  /// Class-specific priority bits from the calling thread's I/O policy.
  int io_priority_data = 0;
  /// Single bound memory node or minus one for other policies and ambiguous masks.
  int numa_node = -1;
  /// Complete memory mode and node mask, retaining bindings that cannot be expressed as one node.
  MemoryPolicy memory_policy;
  /// Name currently reported for the calling thread.
  std::string thread_name;
};

/// Prepare reusable policy storage for serial borrowing across threads. Each simultaneous borrower
/// needs a separate instance. Applying and restoring use the prepared storage without allocating.
class PreparedExecutionPolicy final {
public:
  /// Copy the request and prepare masks, rejecting unsupported priorities or an unavailable
  /// requested memory node.
  explicit PreparedExecutionPolicy(const ExecutionPolicyRequest&);
  /// Restore any active borrow and terminate if restoration fails during destruction.
  ~PreparedExecutionPolicy();
  /// Keep mutable save and verification storage private to one prepared policy.
  PreparedExecutionPolicy(const PreparedExecutionPolicy&) = delete;
  /// Disallow replacement of storage that may still hold a borrower's saved state.
  PreparedExecutionPolicy& operator=(const PreparedExecutionPolicy&) = delete;

private:
  friend class ScopedExecutionPolicy;
  friend ExecutionPolicySnapshot apply_worker_execution_policy(const ExecutionPolicyRequest&);
  /// Save the calling thread's state, apply and verify the request and attempt rollback on failure,
  /// rejecting overlapping borrows.
  void Apply();
  /// Reinstate the borrowing thread's saved settings and release the borrow only after successful
  /// restoration.
  void Restore();
  struct Impl;
  /// Exclusively own the prepared masks, request and saved thread state.
  std::unique_ptr<Impl> impl_;
};

/// Keep the calling worker's existing stack resident under an admitted NUMA placement.
class LockedWorkerStack final {
public:
  /// Lock the complete pthread stack and verify its page placement, unlocking it if verification
  /// fails.
  explicit LockedWorkerStack(int numa_node);
  /// Unlock the retained stack region and report failure on standard error.
  ~LockedWorkerStack();
  /// Ensure only one owner is responsible for unlocking this stack.
  LockedWorkerStack(const LockedWorkerStack&) = delete;
  /// Prevent replacing an outstanding stack lock with a copied range.
  LockedWorkerStack& operator=(const LockedWorkerStack&) = delete;

  /// Return the full stack size in bytes for locked working-set accounting.
  [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }

private:
  /// Lowest address of the pthread stack retained for unlocking.
  void* base_{};
  /// Extent in bytes covered by the stack lock.
  std::size_t bytes_{};
};

/// Apply a policy for the lifetime of a scope and restore it on the same thread.
class ScopedExecutionPolicy final {
public:
  /// Prepare private storage and immediately apply the supplied request to the caller.
  explicit ScopedExecutionPolicy(const ExecutionPolicyRequest&);
  /// Borrow and apply an idle prepared policy, which must outlive the scope.
  explicit ScopedExecutionPolicy(PreparedExecutionPolicy&);
  /// Restore an active policy at scope exit and terminate on restoration failure.
  ~ScopedExecutionPolicy() noexcept;
  /// Assign a single scope to each active policy borrow.
  ScopedExecutionPolicy(const ScopedExecutionPolicy&) = delete;
  /// Keep an active scope's restoration obligation from being overwritten.
  ScopedExecutionPolicy& operator=(const ScopedExecutionPolicy&) = delete;
  /// Restore the caller's previous state early, propagating errors and becoming a no-op after
  /// success.
  void Restore();

private:
  /// Private preparation retained only when the scope was constructed from a request.
  std::unique_ptr<PreparedExecutionPolicy> owned_;
  /// Active owned or borrowed policy, cleared once restoration succeeds.
  PreparedExecutionPolicy* policy_;
};

/// Apply the default execution settings to the calling thread at process startup and return the
/// observed settings.
[[nodiscard]] ExecutionPolicySnapshot apply_process_execution_policy();
/// Apply and verify the request on the current thread and leave the resulting policy in effect
/// after a successful snapshot.
[[nodiscard]] ExecutionPolicySnapshot apply_worker_execution_policy(
    const ExecutionPolicyRequest& request);
/// Read the caller's effective placement, priorities and name, throwing if required observations
/// fail.
[[nodiscard]] ExecutionPolicySnapshot capture_execution_policy_snapshot();
/// Cap a positive worker request by unreserved CPUs, raising the cap to at least one and the
/// nonnegative minimum without exceeding the request.
int clamp_worker_count_to_cpus(
    int requested_workers, size_t cpu_count,
    int reserved_cpus = 0,  // NOLINT(bugprone-easily-swappable-parameters)
    int minimum_workers = 1);
}  // namespace mmltk::common::system
