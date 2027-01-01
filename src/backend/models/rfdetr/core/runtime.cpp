#include <ATen/Context.h>
#include <ATen/Parallel.h>
#include <atomic>
#include <mutex>
#include "frameworks/gpu/cuda/device_execution.h"
#include <torch/script.h>
#include <algorithm>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <utility>
#include "common/concurrency/worker_pool.h"
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"
#include "common/system/numa_memory.h"
#include "matching/lsap_scratch.h"
#include "matching/matcher_workspace.h"
#include "runtime.h"
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::models::rfdetr {
namespace {
/// Borrows the runtime installed for the current thread’s innermost scope.
thread_local RuntimeContext* g_runtime_context = nullptr;
/// Selects the thread’s current coordinator or training lane for matcher access.
thread_local std::size_t g_runtime_lane = 0;
/// Overrides runtime-based matcher lookup with a scoped standalone or explicit workspace.
thread_local MatcherWorkspace* g_matcher_workspace = nullptr;

/// Replaces a nonpositive worker or lane request with the supplied fallback.
int clamp_positive(int value, int fallback) {
  return value > 0 ? value : fallback;
}

/// Selects a wrapping CPU range and removes repeat IDs while preserving first occurrence order.
std::vector<int> take_cpu_slice(const std::vector<int>& cpus, size_t begin, size_t count) {
  if (cpus.empty() || count == 0) {
    return {};
  }
  std::vector<int> out;
  out.reserve(count);
  for (size_t index = 0; index < count; ++index) {
    out.push_back(cpus[(begin + index) % cpus.size()]);
  }
  std::vector<int> unique;
  for (int cpu : out)
    if (std::ranges::find(unique, cpu) == unique.end())
      unique.push_back(cpu);
  out = std::move(unique);
  return out;
}

/// Formats processor IDs as a comma-separated loader affinity argument.
std::string join_cpu_list(const std::vector<int>& cpus) {
  std::string value;
  for (size_t index = 0; index < cpus.size(); ++index) {
    if (index > 0) {
      value += ",";
    }
    value += std::to_string(cpus[index]);
  }
  return value;
}
}  // namespace

/// Owns training-only assignment scratch and transport resources separately from inference
/// scheduling.
struct RuntimeContext::TrainingWorkspaces {
  /// Allocates a matcher for the coordinator and every lane plus solver scratch per CPU worker.
  TrainingWorkspaces(const RuntimeConfig& config, const RuntimeSplit& split)
      : solver_memory(config.execution.placement.numa_node) {
    const auto matcher_count = static_cast<std::size_t>(split.lane_threads) +
                               1;  // Coordinator and physical training lanes.
    matchers.reserve(matcher_count);
    for (std::size_t lane = 0; lane < matcher_count; ++lane)
      matchers.push_back(
          std::make_unique<MatcherWorkspace>(solver_memory.node(), config.matcher_h2d));
    solvers.reserve(static_cast<std::size_t>(split.cpu_threads));
    for (int worker = 0; worker < split.cpu_threads; ++worker)
      solvers.emplace_back(&solver_memory);
  }

  /// Provides a shared NUMA-local allocation resource that outlives the solver arrays.
  mmltk::common::system::NumaMemoryResource solver_memory;
  /// Indexes independent rectangular assignment scratch by CPU worker.
  std::vector<LsapScratch> solvers;
  /// Stores the coordinator matcher followed by one workspace per physical training lane.
  std::vector<std::unique_ptr<MatcherWorkspace>> matchers;
};

ScopedRuntimeContext::ScopedRuntimeContext(RuntimeContext* const runtime, std::size_t lane,
                                           MatcherWorkspace* workspace) noexcept
    : previous_(g_runtime_context),
      previous_lane_(g_runtime_lane),
      previous_workspace_(g_matcher_workspace) {
  g_runtime_context = runtime;
  g_runtime_lane = lane;
  g_matcher_workspace = workspace;
}

ScopedRuntimeContext::~ScopedRuntimeContext() {
  g_runtime_context = previous_;
  g_runtime_lane = previous_lane_;
  g_matcher_workspace = previous_workspace_;
}

RuntimeContext* active_runtime_context() noexcept {
  return g_runtime_context;
}

MatcherWorkspace* active_matcher_workspace() {
  if (g_matcher_workspace)
    return g_matcher_workspace;
  return g_runtime_context && g_runtime_context->has_objective_workspaces()
             ? &g_runtime_context->matcher_workspace()
             : nullptr;
}

RuntimeContext::TrainingWorkspaces& RuntimeContext::require_objective_workspaces() {
  if (!workspaces_)
    throw std::logic_error("RF-DETR runtime has no objective workspaces");
  return *workspaces_;
}

MatcherWorkspace& RuntimeContext::matcher_workspace() {
  return *require_objective_workspaces().matchers.at(g_runtime_lane);
}

LsapScratch& RuntimeContext::solver_workspace() {
  return require_objective_workspaces().solvers.at(cpu_pool_->current_worker_index());
}

RuntimeConfig resolve_runtime_config(int requested_workers, int requested_lanes,
                                     int loader_prefetch_factor,
                                     const std::string& cpu_affinity_value, int device,
                                     int numa_node) {
  if (loader_prefetch_factor < 0 || loader_prefetch_factor == std::numeric_limits<int>::max()) {
    throw std::runtime_error("RF-DETR runtime loader prefetch factor is out of range");
  }
  RuntimeConfig config;
  const auto topology = mmltk::common::system::NumaTopology::Capture();
  config.library_cpus = topology.permitted_cpus;
  config.execution = mmltk::frameworks::gpu::resolve_device_execution(device, topology, numa_node,
                                                                      cpu_affinity_value);
  config.cpu_affinity = config.execution.placement.cpus;
  const int available_workers = static_cast<int>(std::max<size_t>(config.cpu_affinity.size(), 1));
  const int default_workers = available_workers;
  const int requested_total = clamp_positive(requested_workers, std::max(1, default_workers));
  if (available_workers >= 3) {
    config.workers = mmltk::common::system::clamp_worker_count_to_cpus(
        requested_total, config.cpu_affinity.size(), 0, 3);
    if (config.workers != requested_total) {
      mmltk::common::logging::warn([&](auto& logger) {
        logger.warn(
            "rfdetr.runtime worker budget clamped requested={} resolved={} cpuset={} reserved={} "
            "minimum={}",
            requested_total, config.workers,
            mmltk::common::system::format_cpu_list(config.cpu_affinity), 0, 3);
      });
    }
  } else {
    config.workers = std::max(3, requested_total);
    mmltk::common::logging::warn([&](auto& logger) {
      logger.warn(
          "rfdetr.runtime cpuset={} has fewer than 3 CPUs; runtime helper threads will overlap",
          mmltk::common::system::format_cpu_list(config.cpu_affinity));
    });
  }
  config.lanes = clamp_positive(requested_lanes, 1);
  config.loader_prefetch_factor = loader_prefetch_factor;
  return config;
}

RuntimeSplit split_runtime_workers(const RuntimeConfig& config) {
  RuntimeSplit split;
  const int total = std::max(1, config.workers);
  const int requested_lanes = std::max(1, config.lanes);
  const int requested_loader_threads =
      config.loader_prefetch_factor > 0 ? config.loader_prefetch_factor + 1 : 0;
  if (total < 3) {
    split.loader_threads = requested_loader_threads > 0 ? 1 : 0;
    split.gather_threads = split.loader_threads > 0 ? 1 : 0;
    split.lane_threads = 1;
    split.cpu_threads = 1;
    return split;
  }
  const int minimum_loader_threads = requested_loader_threads > 0 ? 1 : 0;
  split.lane_threads = std::min(requested_lanes, total - minimum_loader_threads - 1);
  const int loader_capacity = total - split.lane_threads - 1;
  split.loader_threads = std::min(requested_loader_threads, loader_capacity);
  split.gather_threads = split.loader_threads > 0 ? std::max(1, split.loader_threads - 1) : 0;
  split.cpu_threads = total - split.loader_threads - split.lane_threads;
  if (split.loader_threads != requested_loader_threads || split.lane_threads != requested_lanes) {
    mmltk::common::logging::warn([&](auto& logger) {
      logger.warn("rfdetr.runtime worker split clamped loader={}->{} lanes={}->{} cpu={} total={}",
                  requested_loader_threads, split.loader_threads, requested_lanes,
                  split.lane_threads, split.cpu_threads, total);
    });
  }
  return split;
}

RuntimeContext::RuntimeContext(const RuntimeConfig& config, ObjectiveWorkspaces objectives)
    : config_(config), split_(split_runtime_workers(config)) {
  if (objectives == ObjectiveWorkspaces::Required)
    workspaces_ = std::make_unique<TrainingWorkspaces>(config, split_);
  // Each calling thread creates its own OpenMP team. Warm it before the
  // coordinator pins itself to a lane, including on subsequent launches.
  thread_local std::once_flag initialized;
  std::call_once(initialized, [&] {
    const auto previous = mmltk::common::system::allowed_cpu_set();
    mmltk::common::system::set_thread_affinity(config_.library_cpus);
    try {
      at::init_num_threads();
      std::atomic<bool> bad_affinity{false};
      at::parallel_for(0, std::max(2, at::get_num_threads()) * 2, 1,
                       [&](std::int64_t, std::int64_t) {
                         try {
                           if (at::get_num_threads() > 1 && config_.library_cpus.size() > 1 &&
                               mmltk::common::system::allowed_cpu_set().size() == 1)
                             bad_affinity.store(true);
                         } catch (...) {
                           bad_affinity.store(true);
                         }
                       });
      if (bad_affinity.load())
        throw std::runtime_error("library helper team inherited a single creator CPU");
    } catch (...) {
      mmltk::common::system::set_thread_affinity(previous);
      throw;
    }
    mmltk::common::system::set_thread_affinity(previous);
  });
  at::globalContext().setAllowTF32CuDNN(false);
  at::globalContext().setAllowTF32CuBLAS(false);
  at::globalContext().setFlushDenormal(false);
  at::globalContext().setWarnOnAccumulateGradStreamMismatch(false);
  torch::jit::setGraphExecutorOptimize(true);
  size_t offset = 0;
  loader_cpus_ =
      take_cpu_slice(config_.cpu_affinity, offset, static_cast<size_t>(split_.loader_threads));
  offset += static_cast<size_t>(split_.loader_threads);
  lane_cpus_ =
      take_cpu_slice(config_.cpu_affinity, offset, static_cast<size_t>(split_.lane_threads));
  offset += static_cast<size_t>(split_.lane_threads);
  auto cpu_cpus =
      take_cpu_slice(config_.cpu_affinity, offset, static_cast<size_t>(split_.cpu_threads));
  if (split_.loader_threads > 0 && loader_cpus_.empty()) {
    loader_cpus_ = config_.cpu_affinity;
  }
  if (lane_cpus_.empty()) {
    lane_cpus_ = config_.cpu_affinity;
  }
  if (cpu_cpus.empty()) {
    cpu_cpus = config_.cpu_affinity;
  }
  cpu_pool_ = std::make_shared<mmltk::common::concurrency::WorkerPool>(
      static_cast<size_t>(split_.cpu_threads), std::move(cpu_cpus), "rfdetrcpu", 0U,
      &config_.execution.placement, false);
}

RuntimeContext::~RuntimeContext() = default;

std::string RuntimeContext::loader_affinity_string() const {
  return join_cpu_list(loader_cpus_);
}
}  // namespace mmltk::backend::models::rfdetr
