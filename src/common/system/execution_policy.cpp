#include "execution_policy.h"
#ifndef _GNU_SOURCE
/// Expose GNU pthread extensions for inspecting the current thread's stack and name.
#define _GNU_SOURCE
#endif
#include <linux/ioprio.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <cstdio>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <exception>
#include <limits>
#include <span>
#include <cerrno>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include "cpu_affinity.h"

namespace mmltk::common::system {
ExecutionPolicyRequest ExecutionPolicyRequest::compute_group(const ExecutionPlacement& placement,
                                                             std::string name) {
  // Context and model construction can start library teams. Keep the full
  // admitted mask until an individual worker selects its own CPU.
  return {.cpu_affinity = placement.cpus,
          .thread_name = std::move(name),
          .numa_node = placement.numa_node,
          .storage_worker = false,
          .affinity_scope = AffinityScope::Group};
}

namespace {
/// Report the system's online processor count, returning zero if the query fails.
int current_online_cpu_count() {
  return static_cast<int>(std::max(0L, ::sysconf(_SC_NPROCESSORS_ONLN)));
}

/// Read the calling thread's nice value, distinguishing a valid minus one from a system failure.
int get_current_nice_value() {
  errno = 0;
  const int value = ::getpriority(PRIO_PROCESS, 0);
  if (value == -1 && errno)
    throw std::system_error(errno, std::generic_category(), "getpriority failed");
  return value;
}

/// Change the caller's nice value only when necessary and throw on denial.
void set_nice(int value) {
  if (get_current_nice_value() == value)
    return;
  if (::setpriority(PRIO_PROCESS, 0, value) != 0)
    throw std::system_error(errno, std::generic_category(), "required worker nice priority denied");
}

/// Apply an encoded Linux I/O class and priority to the calling thread or throw.
void set_io(int value) {
  if (::syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, value) != 0)
    throw std::system_error(errno, std::generic_category(), "required worker I/O priority denied");
}

/// Set the caller's scheduler and static priority together, propagating the pthread error.
void set_scheduler(int policy, int priority) {
  sched_param parameter{};
  parameter.sched_priority = priority;
  const int error = ::pthread_setschedparam(::pthread_self(), policy, &parameter);
  if (error)
    throw std::system_error(error, std::generic_category(), "required worker scheduler denied");
}

/// Read the calling thread's packed I/O priority or throw on syscall failure.
int current_io() {
  const auto value = ::syscall(SYS_ioprio_get, IOPRIO_WHO_PROCESS, 0);
  if (value < 0)
    throw std::system_error(errno, std::generic_category(), "ioprio_get failed");
  return static_cast<int>(value);
}

/// Fill both scheduler outputs from the calling thread or throw if inspection fails.
void capture_scheduler(int& policy, int& priority) {
  sched_param parameter{};
  const auto error = ::pthread_getschedparam(::pthread_self(), &policy, &parameter);
  if (error)
    throw std::system_error(error, std::generic_category(), "pthread_getschedparam failed");
  priority = parameter.sched_priority;
}
}  // namespace

LockedWorkerStack::LockedWorkerStack(int numa_node) {
  pthread_attr_t attributes{};
  int error = ::pthread_getattr_np(::pthread_self(), &attributes);
  if (error)
    throw std::system_error(error, std::generic_category(), "inspect capture worker stack");
  error = ::pthread_attr_getstack(&attributes, &base_, &bytes_);
  ::pthread_attr_destroy(&attributes);
  if (error)
    throw std::system_error(error, std::generic_category(), "locate capture worker stack");
  if (::mlock(base_, bytes_) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "prefault and lock capture worker stack");
  try {
    verify_locked_numa_pages(base_, bytes_, numa_node);
  } catch (...) {
    ::munlock(base_, bytes_);
    throw;
  }
}

LockedWorkerStack::~LockedWorkerStack() {
  if (::munlock(base_, bytes_) != 0)
    std::fprintf(stderr, "capture worker stack unlock failed (errno %d)\n", errno);
}

/// Keep a prepared request and reusable storage for saving, applying and verifying one thread's
/// execution state.
struct PreparedExecutionPolicy::Impl {
  /// Validate priority bounds and prepare affinity and memory masks without applying them to the
  /// caller.
  explicit Impl(const ExecutionPolicyRequest& selected)
      : request(selected),
        previous_affinity(CpuAffinity::capture(
            static_cast<std::size_t>(std::max(1L, ::sysconf(_SC_NPROCESSORS_CONF))),
            std::numeric_limits<std::size_t>::max(), "prepare thread affinity")),
        desired_affinity(previous_affinity.capacity()),
        observed_affinity(previous_affinity.capacity()),
        previous_memory(capture_memory_policy()),
        observed_memory(previous_memory) {
    if (request.target_nice < -20 || request.target_nice > -10)
      throw std::invalid_argument("boundary worker nice priority must be -10 or better");
    if (request.realtime_priority < 0 ||
        request.realtime_priority > ::sched_get_priority_max(SCHED_RR))
      throw std::invalid_argument("invalid real-time worker priority");
    if (!request.cpu_affinity.empty()) {
      const std::span<const int> cpus(request.cpu_affinity);
      desired_affinity.assign(request.affinity_scope == ExecutionPolicyRequest::AffinityScope::Group
                                  ? cpus
                                  : cpus.subspan(request.worker_index % cpus.size(), 1));
    }
    if (request.numa_node >= 0)
      desired_memory = prepare_bound_memory_policy(request.numa_node);
  }

  /// Owned selection reused across nonoverlapping applications.
  ExecutionPolicyRequest request;
  /// CPU mask captured from the borrowing thread before any changes.
  CpuAffinity previous_affinity;
  /// Selected worker CPU or complete group prepared for the affinity update.
  CpuAffinity desired_affinity;
  /// Reusable readback mask for comparing applied and restored affinity.
  CpuAffinity observed_affinity;
  /// Memory policy saved from the current borrower for restoration.
  MemoryPolicy previous_memory;
  /// Prepared single-node binding used when the request specifies a NUMA node.
  MemoryPolicy desired_memory;
  /// Prepared storage for inspecting memory policy without allocating during application.
  MemoryPolicy observed_memory;
  /// Original Linux thread name including room for its null terminator.
  std::array<char, 16> previous_name{};
  /// Nice value to reinstate after the requested priority boost.
  int previous_nice = 0;
  /// Original packed I/O class and priority data.
  int previous_io = 0;
  /// Scheduler policy in force when this application began.
  int previous_scheduler = 0;
  /// Saved static priority paired with the previous scheduler.
  int previous_priority = 0;
  /// Guard against overlapping applications and track whether restoration remains necessary.
  bool active = false;
};

PreparedExecutionPolicy::PreparedExecutionPolicy(const ExecutionPolicyRequest& request)
    : impl_(std::make_unique<Impl>(request)) {
}

PreparedExecutionPolicy::~PreparedExecutionPolicy() {
  try {
    Restore();
  } catch (...) {
    std::terminate();
  }
}

void PreparedExecutionPolicy::Apply() {
  auto& state = *impl_;
  if (state.active)
    throw std::logic_error("prepared execution policy is already borrowed");
  state.previous_affinity.recapture();
  capture_memory_policy(state.previous_memory);
  const auto name_error = ::pthread_getname_np(::pthread_self(), state.previous_name.data(),
                                               state.previous_name.size());
  if (name_error)
    throw std::system_error(name_error, std::generic_category(), "get thread name");
  state.previous_nice = get_current_nice_value();
  state.previous_io = current_io();
  capture_scheduler(state.previous_scheduler, state.previous_priority);
  state.active = true;
  try {
    const auto& request = state.request;
    if (!request.thread_name.empty())
      set_thread_name(request.thread_name);
    if (!request.cpu_affinity.empty()) {
      state.desired_affinity.apply();
      state.observed_affinity.recapture();
      if (state.observed_affinity != state.desired_affinity)
        throw std::runtime_error("worker affinity verification failed");
    }
    if (request.numa_node >= 0) {
      restore_memory_policy(state.desired_memory);
      capture_memory_policy(state.observed_memory);
      if (bound_memory_node(state.observed_memory) != request.numa_node)
        throw std::runtime_error("worker NUMA policy verification failed");
    }
    const int requested_scheduler =
        ExecutionPolicyRequest::scheduler_for_priority(request.realtime_priority);
    set_scheduler(requested_scheduler, request.realtime_priority);
    const auto target = std::min(state.previous_nice, request.target_nice);
    set_nice(target);
    if (request.storage_worker)
      set_io(IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE, 0));
    int scheduler = 0, priority = 0;
    capture_scheduler(scheduler, priority);
    if (get_current_nice_value() != target || scheduler != requested_scheduler ||
        priority != request.realtime_priority ||
        (request.storage_worker && current_io() != IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE, 0)))
      throw std::runtime_error("required worker execution policy verification failed");
  } catch (...) {
    const auto error = std::current_exception();
    Restore();
    std::rethrow_exception(error);
  }
}

void PreparedExecutionPolicy::Restore() {
  auto& state = *impl_;
  if (!state.active)
    return;
  int scheduler = 0, priority = 0;
  capture_scheduler(scheduler, priority);
  if (scheduler != state.previous_scheduler || priority != state.previous_priority)
    set_scheduler(state.previous_scheduler, state.previous_priority);
  state.observed_affinity.recapture();
  if (state.observed_affinity != state.previous_affinity) {
    state.previous_affinity.apply();
    state.observed_affinity.recapture();
    if (state.observed_affinity != state.previous_affinity)
      throw std::runtime_error("restored thread affinity differs from request");
  }
  capture_memory_policy(state.observed_memory);
  if (state.observed_memory.mode != state.previous_memory.mode ||
      state.observed_memory.mask != state.previous_memory.mask)
    restore_memory_policy(state.previous_memory);
  set_nice(state.previous_nice);
  if (current_io() != state.previous_io)
    set_io(state.previous_io);
  std::array<char, 16> name{};
  auto name_error = ::pthread_getname_np(::pthread_self(), name.data(), name.size());
  if (name_error)
    throw std::system_error(name_error, std::generic_category(), "get thread name");
  if (name != state.previous_name) {
    name_error = ::pthread_setname_np(::pthread_self(), state.previous_name.data());
    if (name_error)
      throw std::system_error(name_error, std::generic_category(), "restore thread name");
  }
  state.active = false;
}

ExecutionPolicySnapshot capture_execution_policy_snapshot() {
  ExecutionPolicySnapshot snapshot;
  snapshot.affinity = allowed_cpu_set();
  std::array<char, 16> name{};
  const auto name_error = ::pthread_getname_np(::pthread_self(), name.data(), name.size());
  if (name_error)
    throw std::system_error(name_error, std::generic_category(), "get thread name");
  snapshot.thread_name = name.data();
  snapshot.online_cpu_count = current_online_cpu_count();
  snapshot.nice_value = get_current_nice_value();
  snapshot.memory_policy = capture_memory_policy();
  snapshot.numa_node = bound_memory_node(snapshot.memory_policy);
  capture_scheduler(snapshot.scheduler_policy, snapshot.scheduler_priority);
  const auto io_value = current_io();
  snapshot.io_class = IOPRIO_PRIO_CLASS(io_value);
  snapshot.io_priority_data = IOPRIO_PRIO_DATA(io_value);
  return snapshot;
}

ScopedExecutionPolicy::ScopedExecutionPolicy(const ExecutionPolicyRequest& request)
    : owned_(std::make_unique<PreparedExecutionPolicy>(request)), policy_(owned_.get()) {
  policy_->Apply();
}

ScopedExecutionPolicy::ScopedExecutionPolicy(PreparedExecutionPolicy& policy) : policy_(&policy) {
  policy_->Apply();
}

ScopedExecutionPolicy::~ScopedExecutionPolicy() noexcept {
  try {
    Restore();
  } catch (...) {
    std::terminate();
  }
}

void ScopedExecutionPolicy::Restore() {
  if (!policy_)
    return;
  policy_->Restore();
  policy_ = nullptr;
}

ExecutionPolicySnapshot apply_process_execution_policy() {
  return apply_worker_execution_policy(ExecutionPolicyRequest{});
}

ExecutionPolicySnapshot apply_worker_execution_policy(const ExecutionPolicyRequest& request) {
  PreparedExecutionPolicy policy(request);
  policy.Apply();
  auto result = capture_execution_policy_snapshot();
  policy.impl_->active = false;
  return result;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
int clamp_worker_count_to_cpus(int requested_workers, size_t cpu_count, int reserved_cpus,
                               int minimum_workers) {
  if (requested_workers <= 0) {
    throw std::invalid_argument("requested_workers must be positive");
  }
  if (minimum_workers < 0) {
    throw std::invalid_argument("minimum_workers must be non-negative");
  }
  const size_t reserved = reserved_cpus > 0 ? static_cast<size_t>(reserved_cpus) : 0U;
  const size_t minimum = minimum_workers > 0 ? static_cast<size_t>(minimum_workers) : 0U;
  size_t usable = cpu_count > reserved ? cpu_count - reserved : 0U;
  if (usable < minimum) {
    usable = minimum;
  }
  if (usable == 0) {
    usable = 1;
  }
  return std::max(1, std::min(requested_workers, static_cast<int>(usable)));
}

// NOLINTEND(bugprone-easily-swappable-parameters)
}  // namespace mmltk::common::system
