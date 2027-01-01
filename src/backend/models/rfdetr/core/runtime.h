#pragma once
#include <memory>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "common/concurrency/worker_pool.h"
#include "frameworks/gpu/cuda/device_execution.h"

namespace mmltk::backend::models::rfdetr {
struct LsapScratch;
class MatcherWorkspace;

/// Collects worker budgets, device placement and matcher transport choices for one execution
/// context.
struct RuntimeConfig {
  /// Uses explicit host-to-device assignment copies by default, allowing mapped writes when
  /// disabled.
  bool matcher_h2d = true;
  /// Sets the total helper thread budget resolved against the permitted CPUs.
  int workers = 0;
  /// Requests parallel execution lanes subject to loader and CPU work capacity.
  int lanes = 1;
  /// Requests loader prefetch depth, with zero reserving no asynchronous loader threads.
  int loader_prefetch_factor = 2;
  /// Lists CPUs selected for runtime helper threads by device placement.
  std::vector<int> cpu_affinity;
  /// Retains the selected GPU and local NUMA placement for worker and storage allocation.
  mmltk::frameworks::gpu::DeviceExecution execution;
  /// Provides the broader permitted CPU set used when initializing Torch helper threads.
  std::vector<int> library_cpus;
};

/// Partitions the available helper budget across data loading, execution and CPU work.
struct RuntimeSplit {
  /// Counts loader workers reserved for nonzero prefetch.
  int loader_threads = 3;
  /// Sets the gather worker count derived from loader capacity, zero without prefetch.
  int gather_threads = 2;
  /// Counts physical execution lanes left after reserving essential helper capacity.
  int lane_threads = 1;
  /// Specifies the CPU worker pool size for assignment and other host tasks.
  int cpu_threads = 1;
};

/// Resolves GPU-local CPU placement and worker defaults and rejects negative or overflowing loader
/// prefetch factors.
RuntimeConfig resolve_runtime_config(int requested_workers, int requested_lanes,
                                     int loader_prefetch_factor,
                                     const std::string& cpu_affinity_value, int device,
                                     int numa_node = -1);
/// Clamps requested lanes and loader workers while preserving at least one execution lane and one
/// CPU worker.
RuntimeSplit split_runtime_workers(const RuntimeConfig& config);
class RuntimeContext;

/// Temporarily installs borrowed runtime and matcher state on the calling thread.
class ScopedRuntimeContext final {
public:
  /// Saves the enclosing thread bindings and selects a runtime lane with an optional explicit
  /// matcher override.
  explicit ScopedRuntimeContext(RuntimeContext* runtime, std::size_t lane = 0,
                                MatcherWorkspace* workspace = nullptr) noexcept;
  /// Restores the previous runtime, lane ordinal and matcher pointer on scope exit.
  ~ScopedRuntimeContext();
  /// Prevents two scopes from restoring the same saved runtime bindings.
  ScopedRuntimeContext(const ScopedRuntimeContext&) = delete;
  /// Disallows replacement of thread-local restoration state by assignment.
  ScopedRuntimeContext& operator=(const ScopedRuntimeContext&) = delete;

private:
  /// Retains the prior borrowed runtime until the nested scope unwinds.
  RuntimeContext* previous_ = nullptr;
  /// Remembers the enclosing coordinator or worker lane index.
  std::size_t previous_lane_ = 0;
  /// Remembers any outer explicit matcher override for scope restoration.
  MatcherWorkspace* previous_workspace_ = nullptr;
};

/// Returns the current thread’s borrowed runtime or null outside an installed context.
[[nodiscard]] RuntimeContext* active_runtime_context() noexcept;
/// Prefers the scoped matcher override, then the active runtime’s lane matcher, otherwise returns
/// null.
[[nodiscard]] MatcherWorkspace* active_matcher_workspace();
/// Controls allocation of objective resources independently of general runtime workers.
enum class ObjectiveWorkspaces : std::uint8_t {
  /// Allocates per-lane matchers and per-worker assignment scratch.
  Required,
  /// Skips matcher and solver storage for passes without an objective.
  Omitted
};

/// Owns resolved execution placement, a CPU pool and optional lane-specific objective resources.
class RuntimeContext {
public:
  /// Initializes Torch helper affinity and execution settings, then allocates workers and requested
  /// objective storage.
  RuntimeContext(const RuntimeConfig& config, ObjectiveWorkspaces objectives);
  /// Releases runtime-owned workers and workspaces after borrowing scopes and tasks have finished.
  ~RuntimeContext();

  /// Reports whether this runtime can supply objective matching and solver buffers.
  [[nodiscard]] bool has_objective_workspaces() const noexcept {
    return static_cast<bool>(workspaces_);
  }

  /// Borrows the active lane’s matcher and fails if the lane or objective inventory is unavailable.
  [[nodiscard]] MatcherWorkspace& matcher_workspace();
  /// Borrows solver scratch for the calling CPU pool worker and requires objective resources.
  [[nodiscard]] LsapScratch& solver_workspace();

  /// Borrows the resolved worker and transport settings retained by this context.
  [[nodiscard]] const RuntimeConfig& config() const { return config_; }

  /// Borrows the context’s GPU and NUMA execution placement.
  [[nodiscard]] const mmltk::frameworks::gpu::DeviceExecution& execution() const {
    return config_.execution;
  }

  /// Returns the actual thread allocation after budget clamping.
  [[nodiscard]] const RuntimeSplit& split() const { return split_; }

  /// Borrows the runtime-owned worker pool for scheduling CPU tasks.
  [[nodiscard]] mmltk::common::concurrency::WorkerPool& cpu_pool() const { return *cpu_pool_; }

  /// Lists processor IDs reserved for this context’s loader workers.
  [[nodiscard]] const std::vector<int>& loader_cpus() const { return loader_cpus_; }

  /// Lists processor IDs assigned to physical model execution lanes.
  [[nodiscard]] const std::vector<int>& lane_cpus() const { return lane_cpus_; }

  /// Returns loader CPU IDs in comma-separated configuration syntax.
  [[nodiscard]] std::string loader_affinity_string() const;

private:
  struct TrainingWorkspaces;
  /// Accesses the training scratch owner or throws when objectives were omitted.
  [[nodiscard]] TrainingWorkspaces& require_objective_workspaces();
  /// Owns a copy of the resolved runtime configuration.
  RuntimeConfig config_;
  /// Stores the effective partition of the configured worker budget.
  RuntimeSplit split_;
  /// Retains unique loader processor IDs selected from the affinity list.
  std::vector<int> loader_cpus_;
  /// Retains unique execution lane processor IDs following the loader allocation.
  std::vector<int> lane_cpus_;
  /// Keeps objective-specific scratch absent from contexts that omitted it.
  std::unique_ptr<TrainingWorkspaces> workspaces_;
  /// Retains the CPU worker team bound to the remaining processor allocation.
  std::shared_ptr<mmltk::common::concurrency::WorkerPool> cpu_pool_;
};
}  // namespace mmltk::backend::models::rfdetr
