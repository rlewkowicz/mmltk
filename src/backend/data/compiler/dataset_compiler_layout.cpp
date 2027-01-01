#include <spdlog/spdlog.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"
// CLEANUP-IGNORE: This layout implementation imports the concrete data and system owners used by its independent unit.
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
#include "detail/dataset_compiler_internal.h"

namespace mmltk::backend::data::compiler_internal {
/// Cap explicit worker requests to the available execution domain.
using mmltk::common::system::clamp_worker_count_to_cpus;

int resolve_num_workers(int configured_workers, const std::span<const int> worker_cpus) {
  if (worker_cpus.empty()) {
    throw std::runtime_error("dataset compilation requires a non-empty CPU execution domain");
  }
  const std::vector<int> allowed(worker_cpus.begin(), worker_cpus.end());
  if (configured_workers > 0) {
    const int clamped = clamp_worker_count_to_cpus(configured_workers, allowed.size(), 0, 1);
    if (configured_workers != clamped) {
      mmltk::common::logging::warn([&](spdlog::logger& log) {
        log.warn("compile workers clamped {}->{} for cpuset={} (reserved=0 minimum=1)",
                 configured_workers, clamped, mmltk::common::system::format_cpu_list(allowed));
      });
    }
    return clamped;
  }
  return static_cast<int>(allowed.size());
}
}  // namespace mmltk::backend::data::compiler_internal
