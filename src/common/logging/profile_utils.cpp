module;
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include "common/system/time_utils.h"
#if MMLTK_ENABLE_PROFILING
#include <nvtx3/nvToolsExt.h>
#endif
module mmltk.common.logging.profile_utils;

namespace mmltk::common::logging {
#if MMLTK_ENABLE_PROFILING
namespace {
/// Process-wide opt-in flag independent of the cached environment setting.
std::atomic<bool> explicit_profile_enabled{false};

/// Enable profiling for a nonempty MMLTK_PROFILE other than 0 or a nonempty MMLTK_PROFILE_LOG path.
bool environment_profile_enabled() noexcept {
  const char* enabled = std::getenv("MMLTK_PROFILE");
  if (enabled && enabled[0] && std::strcmp(enabled, "0") != 0) {
    return true;
  }
  const char* log_path = std::getenv("MMLTK_PROFILE_LOG");
  return log_path && log_path[0];
}

/// Duration statistics and optional unsigned samples accumulated under one name during an
/// iteration.
struct Metric {
  /// Number of elapsed-time observations contributing to the duration average.
  std::uint64_t calls = 0;
  /// Sum of observed durations in nanoseconds.
  std::uint64_t total_ns = 0;
  /// Shortest observed duration in nanoseconds, meaningful after the first timed call.
  std::uint64_t min_ns = std::numeric_limits<std::uint64_t>::max();
  /// Longest individual call in nanoseconds.
  std::uint64_t max_ns = 0;
  /// Distinguish a recorded zero from the absence of value samples.
  bool has_value = false;
  /// Number of numeric samples, independent of timed calls.
  std::uint64_t value_count = 0;
  /// Sum of all reported values in the caller's units.
  std::uint64_t value_sum = 0;
  /// Smallest sample in this iteration, valid once a value is present.
  std::uint64_t value_min = std::numeric_limits<std::uint64_t>::max();
  /// Largest sample reported for this metric during the iteration.
  std::uint64_t value_max = 0;
  /// Most recent sample used in the cross-run average of final values.
  std::uint64_t value_last = 0;
};

/// Owned copy of one nonempty profiling iteration for deferred reporting.
struct RunSnapshot {
  /// Grouping key captured before subsequent changes to the active run.
  std::string run_label;
  /// Display label for the recorded iteration, falling back to its run label.
  std::string iteration_label;
  /// Elapsed steady-clock nanoseconds from iteration start to capture.
  std::uint64_t total_ns = 0;
  /// Named metrics in lexical order, independent of subsequent registry updates.
  std::vector<std::pair<std::string, Metric>> items;
};

/// Cross-iteration statistics for one metric name within a run group or the process.
struct AggregateMetric {
  /// Number of snapshots containing this metric, including those with only numeric values.
  std::uint64_t runs = 0;
  /// Enable timing output once a contributing iteration has a timed call.
  bool has_duration = false;
  /// Total timed observations used to compute mean cost per call.
  std::uint64_t calls_total = 0;
  /// Combined duration in nanoseconds across all contributing snapshots.
  std::uint64_t total_ns_sum = 0;
  /// Smallest nonempty iteration timing total in nanoseconds.
  std::uint64_t total_ns_min_per_run = std::numeric_limits<std::uint64_t>::max();
  /// Largest single iteration's total duration in nanoseconds.
  std::uint64_t total_ns_max_per_run = 0;
  /// Indicate that at least one snapshot contributed numeric samples.
  bool has_value = false;
  /// Number of iterations contributing a final sample to the last-value average.
  std::uint64_t value_runs = 0;
  /// Total sample count used as the denominator for the value average.
  std::uint64_t value_count_total = 0;
  /// Sum of individual samples across all iterations in caller-defined units.
  std::uint64_t value_sum_total = 0;
  /// Sum of one final value per iteration that reported values.
  std::uint64_t value_last_sum = 0;
  /// Minimum individual numeric sample across the group.
  std::uint64_t value_min = std::numeric_limits<std::uint64_t>::max();
  /// Maximum individual numeric sample across the group.
  std::uint64_t value_max = 0;
};

/// Hash stored metric names and borrowed lookup strings consistently.
struct MetricNameHash {
  /// Enable heterogeneous lookup without constructing an owning string.
  using is_transparent = void;

  /// Hash the exact bytes of a metric name through its string view.
  std::size_t operator()(const std::string_view name) const noexcept {
    return std::hash<std::string_view>{}(name);
  }
};

/// Own one set of statistics per distinct metric name for the active iteration.
using MetricMap = std::unordered_map<std::string, Metric, MetricNameHash, std::equal_to<>>;

/// Include a metric if it has any duration or value observation, even when its total is zero.
bool has_metric_data(const Metric& metric) {
  return metric.calls > 0 || metric.has_value;
}

/// Copy populated metrics into ascending name order for deterministic reporting.
std::vector<std::pair<std::string, Metric>> sorted_metric_items(const MetricMap& metrics) {
  std::vector<std::pair<std::string, Metric>> items;
  items.reserve(metrics.size());
  for (const auto& entry : metrics) {
    if (has_metric_data(entry.second)) {
      items.emplace_back(entry.first, entry.second);
    }
  }
  std::ranges::sort(items, [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  return items;
}

/// Attempt to create the profiles directory and derive a log filename from Unix time in seconds.
std::string default_log_path() {
  ::mkdir("profiles", 0755);
  std::array<char, 64> path{};
  std::snprintf(path.data(), path.size(), "profiles/%lld.log",
                static_cast<long long>(std::time(nullptr)));
  return path.data();
}

/// Write one metric's available timing statistics in milliseconds and numeric samples in their
/// original units.
void write_metric_line(FILE* out, const std::string& name, const Metric& metric) {
  std::fprintf(out, "%s", name.c_str());
  if (metric.calls > 0) {
    const double total_ms = static_cast<double>(metric.total_ns) / 1.0e6;
    const double avg_ms = total_ms / static_cast<double>(metric.calls);
    const double min_ms = static_cast<double>(metric.min_ns) / 1.0e6;
    const double max_ms = static_cast<double>(metric.max_ns) / 1.0e6;
    std::fprintf(out, " calls=%llu total_ms=%.3f avg_ms=%.3f min_ms=%.3f max_ms=%.3f",
                 static_cast<unsigned long long>(metric.calls), total_ms, avg_ms, min_ms, max_ms);
  }
  if (metric.has_value) {
    std::fprintf(out,
                 " value_count=%llu value_sum=%llu value_last=%llu value_min=%llu value_max=%llu",
                 static_cast<unsigned long long>(metric.value_count),
                 static_cast<unsigned long long>(metric.value_sum),
                 static_cast<unsigned long long>(metric.value_last),
                 static_cast<unsigned long long>(metric.value_min),
                 static_cast<unsigned long long>(metric.value_max));
  }
  std::fputc('\n', out);
}

/// Write the labeled iteration header, elapsed milliseconds and individual metric lines to the
/// borrowed stream.
void write_run_block(FILE* out, const RunSnapshot& run) {
  std::fprintf(out, "=== mmltk profile build=%s pid=%d run=%s iteration=%s total_ms=%.3f ===\n",
               MMLTK_BUILD_CONFIG, static_cast<int>(::getpid()), run.run_label.c_str(),
               run.iteration_label.c_str(), static_cast<double>(run.total_ns) / 1.0e6);
  for (const auto& entry : run.items) {
    write_metric_line(out, entry.first, entry.second);
  }
  std::fputc('\n', out);
}

/// Fold a snapshot's statistics into group totals, counting its final value once when present.
void accumulate_aggregate_metric(const Metric& metric, AggregateMetric& aggregate) {
  ++aggregate.runs;
  if (metric.calls > 0) {
    aggregate.has_duration = true;
    aggregate.calls_total += metric.calls;
    aggregate.total_ns_sum += metric.total_ns;
    aggregate.total_ns_min_per_run = std::min(aggregate.total_ns_min_per_run, metric.total_ns);
    aggregate.total_ns_max_per_run = std::max(aggregate.total_ns_max_per_run, metric.total_ns);
  }
  if (metric.has_value) {
    aggregate.has_value = true;
    ++aggregate.value_runs;
    aggregate.value_count_total += metric.value_count;
    aggregate.value_sum_total += metric.value_sum;
    aggregate.value_last_sum += metric.value_last;
    aggregate.value_min = std::min(aggregate.value_min, metric.value_min);
    aggregate.value_max = std::max(aggregate.value_max, metric.value_max);
  }
}

/// Group snapshots by metric name and emit sorted totals, per-call and per-run averages and process
/// duration.
void write_aggregate_block(FILE* out, const std::string& run_label,
                           const std::vector<RunSnapshot>& runs, std::uint64_t process_total_ns) {
  std::unordered_map<std::string, AggregateMetric> aggregate_metrics;
  for (const RunSnapshot& run : runs) {
    for (const auto& entry : run.items) {
      accumulate_aggregate_metric(entry.second, aggregate_metrics[entry.first]);
    }
  }
  std::vector<std::pair<std::string, AggregateMetric>> items;
  items.reserve(aggregate_metrics.size());
  for (const auto& entry : aggregate_metrics) {
    items.emplace_back(entry.first, entry.second);
  }
  std::ranges::sort(items, [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  std::fprintf(
      out,
      "=== mmltk profile aggregate build=%s pid=%d run=%s runs=%zu process_total_ms=%.3f ===\n",
      MMLTK_BUILD_CONFIG, static_cast<int>(::getpid()), run_label.c_str(), runs.size(),
      static_cast<double>(process_total_ns) / 1.0e6);
  for (const auto& entry : items) {
    const AggregateMetric& metric = entry.second;
    std::fprintf(out, "%s runs=%llu", entry.first.c_str(),
                 static_cast<unsigned long long>(metric.runs));
    if (metric.has_duration) {
      const double total_ms_avg_per_run =
          static_cast<double>(metric.total_ns_sum) / (1.0e6 * static_cast<double>(metric.runs));
      const double avg_ms_per_call = static_cast<double>(metric.total_ns_sum) /
                                     (1.0e6 * static_cast<double>(metric.calls_total));
      const double total_ms_min_per_run = static_cast<double>(metric.total_ns_min_per_run) / 1.0e6;
      const double total_ms_max_per_run = static_cast<double>(metric.total_ns_max_per_run) / 1.0e6;
      std::fprintf(
          out,
          " calls_total=%llu calls_avg_per_run=%.3f total_ms_avg_per_run=%.3f avg_ms_per_call=%.3f "
          "total_ms_min_per_run=%.3f total_ms_max_per_run=%.3f",
          static_cast<unsigned long long>(metric.calls_total),
          static_cast<double>(metric.calls_total) / static_cast<double>(metric.runs),
          total_ms_avg_per_run, avg_ms_per_call, total_ms_min_per_run, total_ms_max_per_run);
    }
    if (metric.has_value) {
      std::fprintf(
          out,
          " value_count_total=%llu value_avg=%.3f value_last_avg=%.3f value_min=%llu "
          "value_max=%llu",
          static_cast<unsigned long long>(metric.value_count_total),
          static_cast<double>(metric.value_sum_total) /
              static_cast<double>(metric.value_count_total),
          static_cast<double>(metric.value_last_sum) / static_cast<double>(metric.value_runs),
          static_cast<unsigned long long>(metric.value_min),
          static_cast<unsigned long long>(metric.value_max));
    }
    std::fputc('\n', out);
  }
  std::fputc('\n', out);
}

/// Coordinate process-wide timing and value samples with serialized updates and a single output
/// attempt.
class ProfileRegistry {
public:
  /// Obtain the process registry, constructed lazily on the first request.
  static ProfileRegistry& instance() {
    static ProfileRegistry registry;
    return registry;
  }

  /// Under the registry lock, count one timed call and update its nanosecond total and extrema.
  void record_duration(const char* name, std::uint64_t elapsed_ns) {
    std::lock_guard<std::mutex> lock(mtx_);
    Metric& metric = metric_for(name);
    ++metric.calls;
    metric.total_ns += elapsed_ns;
    metric.min_ns = std::min(metric.min_ns, elapsed_ns);
    metric.max_ns = std::max(metric.max_ns, elapsed_ns);
  }

  /// Record a delta as a distinct sample, updating the running sum, range and most recent
  /// observation.
  void add_value(const char* name, std::uint64_t delta) {
    std::lock_guard<std::mutex> lock(mtx_);
    Metric& metric = metric_for(name);
    metric.has_value = true;
    ++metric.value_count;
    metric.value_sum += delta;
    metric.value_min = std::min(metric.value_min, delta);
    metric.value_max = std::max(metric.value_max, delta);
    metric.value_last = delta;
  }

  /// Accumulate an absolute observation in the same statistics as other numeric samples.
  void set_value(const char* name, std::uint64_t value) { add_value(name, value); }

  /// Copy the overall aggregate prefix under lock, clearing it for a null or empty label.
  void set_process_label(const char* label) {
    std::lock_guard<std::mutex> lock(mtx_);
    process_label_ = (label && label[0]) ? label : std::string();
  }

  /// Discard only the active metrics and restart the steady-clock interval.
  void reset_iteration() {
    std::lock_guard<std::mutex> lock(mtx_);
    metrics_.clear();
    iteration_start_ns_ = mmltk::common::system::steady_clock_now_ns();
  }

  /// Save a sorted snapshot when data exists, then clear the active metrics and restart timing even
  /// for empty captures.
  void capture_iteration(const char* label) {
    std::lock_guard<std::mutex> lock(mtx_);
    const std::uint64_t captured_ns = mmltk::common::system::steady_clock_now_ns();
    const auto items = sorted_metric_items(metrics_);
    if (!items.empty()) {
      runs_.push_back(RunSnapshot{
        run_label_,
        (label && label[0]) ? label : run_label_,
        captured_ns - iteration_start_ns_,
        items,
      });
    }
    metrics_.clear();
    iteration_start_ns_ = captured_ns;
  }

  /// Set the group for subsequent captures, using unnamed for a null or empty label.
  void set_run_label(const char* label) {
    std::lock_guard<std::mutex> lock(mtx_);
    run_label_ = (label && label[0]) ? label : "unnamed";
  }

  /// Attempt output once, including pending samples and aggregates when snapshots exist. A failed
  /// file open consumes the attempt.
  void flush() {
    bool expected = false;
    if (!flush_started_.compare_exchange_strong(expected, true)) {
      return;
    }
    const char* env_path = std::getenv("MMLTK_PROFILE_LOG");
    std::string fallback_path;
    const char* log_path = env_path;
    if (!log_path || !log_path[0]) {
      fallback_path = default_log_path();
      log_path = fallback_path.c_str();
    }
    const char* append_env = std::getenv("MMLTK_PROFILE_APPEND");
    const bool append = append_env && std::strcmp(append_env, "0") != 0;
    FILE* out = std::fopen(log_path, append ? "a" : "w");
    if (!out) {
      return;
    }
    std::vector<RunSnapshot> runs;
    std::string process_label;
    bool had_captured_runs = false;
    const std::uint64_t captured_ns = mmltk::common::system::steady_clock_now_ns();
    const std::uint64_t process_total_ns = captured_ns - process_start_ns_;
    {
      std::lock_guard<std::mutex> lock(mtx_);
      runs = runs_;
      had_captured_runs = !runs_.empty();
      const auto current_items = sorted_metric_items(metrics_);
      if (!current_items.empty()) {
        runs.push_back(RunSnapshot{
          run_label_,
          run_label_,
          captured_ns - iteration_start_ns_,
          current_items,
        });
      }
      process_label = process_label_;
    }
    for (const RunSnapshot& run : runs) {
      write_run_block(out, run);
    }
    if (had_captured_runs) {
      std::unordered_map<std::string, std::vector<RunSnapshot>> grouped_runs;
      grouped_runs.reserve(runs.size());
      for (const auto& run : runs) {
        grouped_runs[run.run_label].push_back(run);
      }
      std::vector<std::string> group_labels;
      group_labels.reserve(grouped_runs.size());
      for (const auto& entry : grouped_runs) {
        group_labels.push_back(entry.first);
      }
      std::ranges::sort(group_labels);
      for (const auto& label : group_labels) {
        write_aggregate_block(out, label, grouped_runs.at(label), process_total_ns);
      }
      const std::string overall_label =
          process_label.empty() ? "overall" : process_label + ".overall";
      write_aggregate_block(out, overall_label, runs, process_total_ns);
    }
    std::fclose(out);
  }

private:
  /// Find a metric under the caller's lock and allocate its owned name only on first insertion.
  Metric& metric_for(const std::string_view name) {
    const auto found = metrics_.find(name);
    if (found != metrics_.end())
      return found->second;
    return metrics_.try_emplace(std::string{name}).first->second;
  }

  /// Arrange an automatic output attempt at normal process exit.
  ProfileRegistry() { std::atexit(&ProfileRegistry::flush_atexit); }

  /// Use the same one-shot output path for exit processing as for explicit flushes.
  static void flush_atexit() { ProfileRegistry::instance().flush(); }

  /// Protect active measurements, captured runs, labels and iteration start time.
  std::mutex mtx_;
  /// Accumulate observations since construction or the last reset or capture.
  MetricMap metrics_;
  /// Retain completed nonempty snapshots in capture order.
  std::vector<RunSnapshot> runs_;
  /// Optional prefix used only when naming the overall aggregate.
  std::string process_label_;
  /// Current snapshot grouping key, initially unnamed.
  std::string run_label_ = "unnamed";
  /// Allow only the first thread to attempt opening and writing the log.
  std::atomic<bool> flush_started_{false};
  /// Steady-clock timestamp in nanoseconds at registry construction for the process duration
  /// report.
  const std::uint64_t process_start_ns_ = mmltk::common::system::steady_clock_now_ns();
  /// Nanosecond timestamp from which the active iteration's elapsed time is measured.
  std::uint64_t iteration_start_ns_ = process_start_ns_;
};
}  // namespace

/// Cache the environment opt-in on first use and recheck explicit enablement on later calls.
bool profile_enabled() noexcept {
  static const bool enabled_by_environment = environment_profile_enabled();
  return enabled_by_environment || explicit_profile_enabled.load(std::memory_order_relaxed);
}

/// Set the explicit process flag with relaxed ordering, independently of environment configuration.
void profile_enable() noexcept {
  explicit_profile_enabled.store(true, std::memory_order_relaxed);
}

/// Check enablement once and read the start clock only for an active scope.
ScopedProfile::ScopedProfile(const char* name) noexcept : name_(name), active_(profile_enabled()) {
  if (active_) {
    start_ns_ = mmltk::common::system::steady_clock_now_ns();
  }
}

/// Submit the elapsed steady-clock interval under the borrowed metric name if timing began on
/// entry.
ScopedProfile::~ScopedProfile() {
  if (active_) {
    ProfileRegistry::instance().record_duration(
        name_, mmltk::common::system::steady_clock_now_ns() - start_ns_);
  }
}

/// Avoid creating the registry or looking up the delta's metric when profiling is disabled.
void profile_add_value(const char* name, std::uint64_t delta) {
  if (profile_enabled()) {
    ProfileRegistry::instance().add_value(name, delta);
  }
}

/// Forward an enabled gauge reading without clearing prior samples.
void profile_set_value(const char* name, std::uint64_t value) {
  if (profile_enabled()) {
    ProfileRegistry::instance().set_value(name, value);
  }
}

/// Add externally measured elapsed nanoseconds only when runtime profiling is active.
void profile_record_duration_ns(const char* name, std::uint64_t elapsed_ns) {
  if (profile_enabled()) {
    ProfileRegistry::instance().record_duration(name, elapsed_ns);
  }
}

/// Forward the overall aggregate label only for an enabled profiling session.
void profile_set_process_label(const char* label) {
  if (profile_enabled()) {
    ProfileRegistry::instance().set_process_label(label);
  }
}

/// Leave the registry untouched when a run label is supplied before profiling is enabled.
void profile_set_run_label(const char* label) {
  if (profile_enabled()) {
    ProfileRegistry::instance().set_run_label(label);
  }
}

/// Gate both the metric reset and the start-clock read on runtime enablement.
void profile_reset_iteration() {
  if (profile_enabled()) {
    ProfileRegistry::instance().reset_iteration();
  }
}

/// Skip snapshot allocation and iteration changes while profiling is disabled.
void profile_capture_iteration(const char* label) {
  if (profile_enabled()) {
    ProfileRegistry::instance().capture_iteration(label);
  }
}

/// Enter the registry's one-shot writer only for an enabled process.
void profile_flush() {
  if (profile_enabled()) {
    ProfileRegistry::instance().flush();
  }
}
#else
bool profile_enabled() noexcept {
  return false;
}

void profile_enable() noexcept {
}

ScopedProfile::ScopedProfile(const char*) noexcept {
}

ScopedProfile::~ScopedProfile() = default;

void profile_add_value(const char*, std::uint64_t) {
}

void profile_set_value(const char*, std::uint64_t) {
}

void profile_record_duration_ns(const char*, std::uint64_t) {
}

void profile_set_process_label(const char*) {
}

void profile_set_run_label(const char*) {
}

void profile_reset_iteration() {
}

void profile_capture_iteration(const char*) {
}

void profile_flush() {
}
#endif
ScopedNvtxRange::ScopedNvtxRange(const char* name, const std::uint32_t color) noexcept {
#if MMLTK_ENABLE_PROFILING
  if (!profile_enabled())
    return;
  nvtxEventAttributes_t attributes{};
  attributes.version = NVTX_VERSION;
  attributes.size = NVTX_EVENT_ATTRIB_STRUCT_SIZE;
  attributes.colorType = NVTX_COLOR_ARGB;
  attributes.color = color;
  attributes.messageType = NVTX_MESSAGE_TYPE_ASCII;
  attributes.message.ascii = name;
  nvtxRangePushEx(&attributes);
  active_ = true;
#else
  static_cast<void>(name);
  static_cast<void>(color);
#endif
}

ScopedNvtxRange::~ScopedNvtxRange() {
#if MMLTK_ENABLE_PROFILING
  if (active_)
    nvtxRangePop();
#endif
}
}  // namespace mmltk::common::logging
