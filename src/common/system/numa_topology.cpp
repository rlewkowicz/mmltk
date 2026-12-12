#include "src/common/system/numa_topology.h"
#include <algorithm>
#if defined(__x86_64__)
#include <cpuid.h>
#endif
#include <filesystem>
#include <fstream>
#include <map>
#include <ranges>
#include <set>
#include <stdexcept>
#include <utility>
#include "src/common/system/cpu_affinity.h"
namespace mmltk::common::system {
namespace {
std::string read(const std::filesystem::path& path) {
 std::ifstream input(path);
 if (!input) throw std::runtime_error("cannot read topology: " + path.string());
 return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
std::vector<int> status_list(const std::string& name) {
 std::ifstream input("/proc/self/status");
 std::string line;
 while (std::getline(input, line))
  if (line.starts_with(name + ":")) return parse_cpu_list(line.substr(name.size() + 1));
 throw std::runtime_error("missing permitted topology: " + name);
}
}  // namespace
NumaTopology NumaTopology::Capture() {
 NumaTopology result;
 result.permitted_cpus = allowed_cpu_set();
 result.permitted_nodes = status_list("Mems_allowed_list");
 std::ifstream performance("/sys/bus/event_source/devices/cpu_core/cpus");
 if (performance) {
  std::string cpus;
  std::getline(performance, cpus);
  if (!cpus.empty()) result.performance_cpus = parse_cpu_list(cpus);
 }
 bool hybrid = std::filesystem::exists("/sys/bus/event_source/devices/cpu_atom");
#if defined(__x86_64__)
 unsigned a{}, b{}, c{}, d{};
 if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) hybrid |= (d & (1U << 15)) != 0;
#endif
 result.verified_core_classes = !hybrid || !result.performance_cpus.empty();
 const std::filesystem::path root("/sys/devices/system");
 const auto online = parse_cpu_list(read(root / "cpu/online"));
 for (int node : parse_cpu_list(read(root / "node/online"))) {
  const auto directory = root / "node" / ("node" + std::to_string(node));
  const auto memory = read(directory / "meminfo");
  const auto begin = memory.find("MemTotal:");
  if (begin == std::string::npos) throw std::runtime_error("missing NUMA node memory size");
  result.nodes.push_back({node, std::stoull(memory.substr(begin + 9)) * 1024U});
  const auto cpu_text = read(directory / "cpulist");
  if (cpu_text.find_first_of("0123456789") == std::string::npos) continue;
  for (int cpu : parse_cpu_list(cpu_text)) {
   if (!std::ranges::binary_search(online, cpu)) continue;
   const auto topology = root / "cpu" / ("cpu" + std::to_string(cpu)) / "topology";
   result.cpus.push_back({cpu, node, std::stoi(read(topology / "physical_package_id")), std::stoi(read(topology / "core_id"))});
  }
 }
 return result;
}
std::vector<int> physical_core_order(const NumaTopology& topology, std::span<const int> eligible) {
 std::vector<int> ordered(eligible.begin(), eligible.end());
 std::ranges::sort(ordered);
 ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
 std::vector<int> first, siblings;
 first.reserve(ordered.size());
 siblings.reserve(ordered.size());
 std::set<std::pair<int, int>> cores;
 for (int cpu : ordered) {
  const auto fact = std::ranges::find(topology.cpus, cpu, &CpuTopology::cpu);
  if (fact == topology.cpus.end()) throw std::invalid_argument("CPU has no physical topology");
  (cores.emplace(fact->package, fact->core).second ? first : siblings).push_back(cpu);
 }
 first.insert(first.end(), siblings.begin(), siblings.end());
 return first;
}
std::vector<int> performance_core_cpus(const NumaTopology& topology, std::span<const int> eligible) {
 const CpuTopology* selected = nullptr;
 std::pair<bool,int> best{false,-1};
 for (const auto& cpu : topology.cpus) {
  if (!std::ranges::contains(eligible,cpu.cpu)) continue;
  // Ordinary capture can still use an eligible efficiency core.
  const std::pair rank{std::ranges::contains(topology.performance_cpus,cpu.cpu),cpu.cpu};
  if (rank>best) { selected=&cpu; best=rank; }
 }
 if (!selected) throw std::invalid_argument("ordinary capture has no eligible CPU");
 std::vector<int> result;
 for (const auto& cpu : topology.cpus)
  if (cpu.package == selected->package && cpu.core == selected->core && std::ranges::find(eligible, cpu.cpu) != eligible.end()) result.push_back(cpu.cpu);
 std::ranges::sort(result);
 return result;
}
CaptureCorePlacement select_capture_cores(const NumaTopology& topology, const ExecutionPlacement& placement) {
 if (!topology.verified_core_classes) throw std::invalid_argument("hybrid topology lacks performance-core identity");
 if (placement.numa_node < 0 || !std::ranges::contains(topology.permitted_nodes, placement.numa_node))
  throw std::invalid_argument("capture NUMA node is unavailable");
 std::map<std::pair<int, int>, std::vector<const CpuTopology*>> cores;
 for (const auto& cpu : topology.cpus) {
  if (cpu.cpu < 0 || cpu.package < 0 || cpu.core < 0) throw std::invalid_argument("capture physical topology is incomplete");
  cores[{cpu.package, cpu.core}].push_back(&cpu);
 }
 CaptureCorePlacement result{.node = placement.numa_node};
 std::size_t count = 0;
 for (const auto& siblings : cores | std::views::values | std::views::reverse) {
  if (!std::ranges::all_of(siblings, [&](const CpuTopology* fact) {
   return fact->node == placement.numa_node && std::ranges::contains(placement.cpus, fact->cpu) &&
          std::ranges::contains(topology.permitted_cpus, fact->cpu) &&
          (topology.performance_cpus.empty() || std::ranges::contains(topology.performance_cpus, fact->cpu));
  })) continue;
  result.workers[count++] = std::ranges::min(siblings | std::views::transform(&CpuTopology::cpu));
  for (const auto* sibling : siblings) result.reserved.push_back(sibling->cpu);
  if (count == result.workers.size()) break;
 }
 if (count != result.workers.size()) throw std::invalid_argument("capture requires four complete eligible physical performance cores on one NUMA node");
 if (std::ranges::all_of(placement.cpus, [&](int cpu) { return std::ranges::contains(result.reserved, cpu); }))
  throw std::invalid_argument("capture requires node-local housekeeping capacity");
 std::ranges::sort(result.reserved);
 return result;
}
void verify_online_capture_siblings(const CaptureCorePlacement& placement) {
 const std::filesystem::path root("/sys/devices/system/cpu");
 const auto online=parse_cpu_list(read(root/"online"));
 std::vector<int> observed;
 for (int cpu:placement.workers) {
  const auto siblings=parse_cpu_list(read(root/("cpu"+std::to_string(cpu))/"topology/thread_siblings_list"));
  if (!std::ranges::contains(online,cpu) || !std::ranges::contains(siblings,cpu)) throw std::runtime_error("capture worker CPU went offline");
  for (int sibling:siblings) if (std::ranges::binary_search(online,sibling)) observed.push_back(sibling);
 }
 std::ranges::sort(observed);
 if (observed!=placement.reserved) throw std::runtime_error("online physical SMT membership differs from capture reservation");
}
void exclude_reserved_cpus(ExecutionPlacement& placement, std::span<const int> reserved) {
 const auto excluded = [&](int cpu) { return std::ranges::find(reserved, cpu) != reserved.end(); };
 if (!std::ranges::all_of(placement.cpus, excluded)) std::erase_if(placement.cpus, excluded);
}
ExecutionPlacement resolve_placement(const NumaTopology& topology, int local_node, int requested_node, std::span<const int> eligible) {
 if (requested_node < -1 || local_node < -1) throw std::invalid_argument("invalid NUMA node");
 if (local_node < 0 && topology.nodes.size() == 1) local_node = topology.nodes.front().node;
 if (requested_node >= 0 && local_node >= 0 && requested_node != local_node) throw std::invalid_argument("numa_node contradicts GPU locality");
 const int node = requested_node >= 0 ? requested_node : local_node;
 if (node < 0) throw std::invalid_argument("GPU NUMA locality is unknown; select numa_node explicitly");
 const auto memory = std::ranges::find(topology.nodes, node, &MemoryNode::node);
 if (memory == topology.nodes.end() || memory->bytes == 0 || std::ranges::find(topology.permitted_nodes, node) == topology.permitted_nodes.end())
  throw std::invalid_argument("GPU NUMA memory node is unavailable or forbidden");
 std::vector<int> cpus;
 for (const auto& cpu : topology.cpus)
  if (cpu.node == node && std::ranges::find(topology.permitted_cpus, cpu.cpu) != topology.permitted_cpus.end() && (eligible.empty() || std::ranges::find(eligible, cpu.cpu) != eligible.end()))
   cpus.push_back(cpu.cpu);
 if (cpus.empty()) throw std::invalid_argument("GPU NUMA node has no eligible permitted CPU");
 return {node, physical_core_order(topology, cpus), memory->bytes};
}
}  // namespace mmltk::common::system
