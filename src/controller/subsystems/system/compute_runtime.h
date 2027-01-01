#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>
#include "backend/models/rfdetr/contract/execution_plan.h"
#include <functional>
#include <optional>
#include "common/system/execution_policy.h"
#include "controller/contracts/compute.h"
#include "frameworks/gpu/cuda/device_execution.h"

namespace mmltk::controller {
namespace direct {
class LocalRun;
}

/// Captures the selected GPU's worker placement and the requested NUMA preference.
struct DirectComputeConfiguration final {
  /// Holds resolved device and CPU placement when execution has been assigned.
  std::optional<mmltk::frameworks::gpu::DeviceExecution> execution{};
  /// Requested NUMA node, with negative one selecting automatic placement.
  int numa_node = -1;
  /// Compares both resolved execution and the original locality preference.
  bool operator==(const DirectComputeConfiguration&) const = default;

  /// Requires a nonnegative device and NUMA node with a nonempty CPU set.
  [[nodiscard]] bool valid() const noexcept {
    return execution && execution->device >= 0 && execution->placement.numa_node >= 0 &&
           !execution->placement.cpus.empty();
  }

  /// Derives the compute worker policy or returns empty when execution is absent.
  [[nodiscard]] std::optional<mmltk::common::system::ExecutionPolicyRequest> worker_policy() const;
};

/// Resolves placement from current topology and reports unavailable hardware through the
/// application boundary.
[[nodiscard]] DirectComputeConfiguration resolve_compute_configuration(int device, int numa_node);
/// Selects a device and NUMA placement before launching a compute worker.
using DirectComputeResolver = std::function<DirectComputeConfiguration(int device, int numa_node)>;
/// Receives the filesystem path of a published compute artifact.
using ComputeArtifactSink = std::function<void(const std::filesystem::path&)>;
/// Receives progress snapshots during synchronous execution.
using ComputeProgressSink = std::function<void(const contracts::ComputeProgress&)>;
/// Rejects a new operation while the local worker remains active.
void require_compute_idle(const direct::LocalRun&);
/// Requests generation-aware cancellation and returns the synchronized UI snapshot.
[[nodiscard]] contracts::ComputeUiState stop_compute(direct::LocalRun&, std::mutex&,
                                                     contracts::ComputeUiState&) noexcept;
/// Advances progress under the supplied lock and returns empty when no update was accepted.
[[nodiscard]] std::optional<contracts::ComputeUiState> observe_compute_progress(
    std::mutex&, contracts::ComputeUiState&, const contracts::ComputeProgress&);
/// Associates execution facts with the settings revision and operation generation.
void stamp_execution(backend::models::rfdetr::ExecutionFacts&, std::uint64_t revision,
                     std::uint64_t generation) noexcept;
/// Requires external serialization. Returns false for stale or identical admissions and throws on a
/// conflicting capacity-bearing record.
[[nodiscard]] bool admit_execution_facts(const contracts::ComputeUiState&, std::uint64_t generation,
                                         backend::models::rfdetr::ExecutionFacts&,
                                         backend::models::rfdetr::ExecutionFacts admitted,
                                         const char* conflict);
/// Validates synchronous progress and one terminal, mapping exceptions and invalid output to
/// failure. The caller owns cancellation and publication.
[[nodiscard]] contracts::ComputeTerminal run_checked_compute(
    std::function_ref<contracts::ComputeTerminal(const ComputeProgressSink&)> work,
    std::function_ref<void(const contracts::ComputeProgress&)> progress);
}  // namespace mmltk::controller
