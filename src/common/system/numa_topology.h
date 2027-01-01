#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace mmltk::common::system {
/// Physical location of one online logical CPU.
struct CpuTopology final {
  /// Linux logical CPU identifier used in affinity masks.
  int cpu = -1;
  /// Memory locality node containing this logical CPU.
  int node = -1;
  /// Physical package identifier that scopes the core number.
  int package = -1;
  /// Core identifier shared by sibling threads within the same package.
  int core = -1;
};

/// Installed memory capacity observed for one online NUMA node.
struct MemoryNode final {
  /// Kernel node identifier, initially unknown.
  int node = -1;
  /// Total memory on this node in bytes, independent of current free space.
  std::uint64_t bytes = 0;
};

/// Snapshot host topology and the owner's permissions before worker affinity is narrowed. Pass the
/// resolved values to child runtimes so they need no access to the creator's original mask.
struct NumaTopology final {
  /// Logical CPUs allowed to the capturing thread.
  std::vector<int> permitted_cpus;
  /// Memory nodes allowed by the process status mask.
  std::vector<int> permitted_nodes;
  /// Online CPU locations including siblings outside the permitted affinity mask.
  std::vector<CpuTopology> cpus;
  /// Online memory nodes including nodes with no online CPUs.
  std::vector<MemoryNode> nodes;
  /// Performance-core CPU identifiers reported by Linux when a separate core mask exists. Empty if
  /// the mask is absent.
  std::vector<int> performance_cpus{};
  /// False when a hybrid processor was detected without a usable performance-core mask.
  bool verified_core_classes = true;
  /// Read current permissions, online CPUs, package and core identities and per-node capacity,
  /// throwing if required topology data is unavailable.
  [[nodiscard]] static NumaTopology Capture();
};

/// Resolved memory locality and ordered worker CPUs for one execution context.
struct ExecutionPlacement final {
  /// Compare the memory node, ordered CPU list and reported capacity.
  bool operator==(const ExecutionPlacement&) const = default;
  /// Selected GPU-local or explicitly admitted memory node.
  int numa_node = -1;
  /// Eligible logical CPUs ordered to use distinct physical cores before their siblings.
  std::vector<int> cpus;
  /// Total capacity of the selected memory node in bytes.
  std::uint64_t node_bytes = 0;
};

/// Select permitted CPUs and memory on the GPU's local node. If locality is unknown, use the sole
/// node or require an explicit choice. Reject conflicts. Empty eligibility leaves the CPU list
/// unrestricted by that filter.
[[nodiscard]] ExecutionPlacement resolve_placement(const NumaTopology&, int local_node,
                                                   int requested_node = -1,
                                                   std::span<const int> eligible_cpus = {});
/// Deduplicate and order eligible CPUs by taking one per physical core first, rejecting CPU
/// identifiers missing from the topology.
[[nodiscard]] std::vector<int> physical_core_order(const NumaTopology&,
                                                   std::span<const int> eligible);
/// Return eligible siblings of the highest-numbered eligible performance CPU, falling back to
/// another core or throwing when no CPU qualifies.
[[nodiscard]] std::vector<int> performance_core_cpus(const NumaTopology&,
                                                     std::span<const int> eligible);
/// Remove reserved CPUs without reordering survivors, retaining the original placement if the
/// exclusion would leave it empty.
void exclude_reserved_cpus(ExecutionPlacement&, std::span<const int> reserved);
}  // namespace mmltk::common::system
