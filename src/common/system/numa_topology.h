#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>
namespace mmltk::common::system {
struct CpuTopology final {
 int cpu = -1;
 int node = -1;
 int package = -1;
 int core = -1;
};
struct MemoryNode final {
 int node = -1;
 std::uint64_t bytes = 0;
};
// Captured by the runtime owner before narrowing any of its workers. Child
// runtimes receive resolved values; they never rediscover the creator's mask.
struct NumaTopology final {
 std::vector<int> permitted_cpus;
 std::vector<int> permitted_nodes;
 std::vector<CpuTopology> cpus;
 std::vector<MemoryNode> nodes;
 // Linux's hybrid performance-core PMU mask; empty on machines without it.
 std::vector<int> performance_cpus{};
 bool verified_core_classes = true;
 [[nodiscard]] static NumaTopology Capture();
};
enum class CaptureWorkerRole : std::uint8_t { Readiness, Writer0, Writer1, Writer2 };
struct CaptureCorePlacement final {
 int node = -1;
 std::array<int, 4> workers{};
 std::vector<int> reserved;
};
struct ExecutionPlacement final {
 bool operator==(const ExecutionPlacement&) const = default;
 int numa_node = -1;
 std::vector<int> cpus;
 std::uint64_t node_bytes = 0;
};
[[nodiscard]] ExecutionPlacement resolve_placement(const NumaTopology&, int local_node, int requested_node = -1, std::span<const int> eligible_cpus = {});
[[nodiscard]] std::vector<int> physical_core_order(const NumaTopology&, std::span<const int> eligible);
// Select one physical core and its eligible SMT siblings, preferring the
// performance-core mask when Linux exposes it. Eligibility is already admitted.
[[nodiscard]] std::vector<int> performance_core_cpus(const NumaTopology&, std::span<const int> eligible);
// Each selected core contributes one worker and every online SMT sibling. The
// remaining node-local CPUs service CUDA, kernel completions and housekeeping.
[[nodiscard]] CaptureCorePlacement select_capture_cores(const NumaTopology&, const ExecutionPlacement&);
void verify_online_capture_siblings(const CaptureCorePlacement&);
// Preserve the admitted order and the original placement when a core is all that is available.
void exclude_reserved_cpus(ExecutionPlacement&, std::span<const int> reserved);
}  // namespace mmltk::common::system
