#include "worker_pool.h"
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"

namespace mmltk::common::concurrency {
struct WorkerPool::Impl final {
  /// Protects both queues, lifecycle transitions and completion counts.
  mutable std::mutex mutex;
  /// Wakes a worker for new work or all workers on shutdown.
  std::condition_variable work_cv;
  /// Wakes waiters when pending work reaches zero or a failure is recorded.
  std::condition_variable idle_cv;
  /// Releases construction when worker initialization finishes or fails.
  std::condition_variable startup_cv;

  /// Invocation copied or moved out of the queue before releasing its lock.
  struct Task {
    /// Owns the callable when no borrowed callback is present.
    std::function<void()> owned{};
    /// State supplied by the owner of a borrowed callback.
    void* context = nullptr;
    /// Work item identifier passed alongside the borrowed state.
    std::size_t index = 0;
    /// Non-null selects the non-owning invocation path.
    void (*borrowed)(void*, std::size_t) = nullptr;

    /// Dispatch the active callable and propagate failures to the worker loop.
    void operator()() {
      if (borrowed)
        borrowed(context, index);
      else
        owned();
    }
  };

  /// Ring storage for owned callbacks and copied borrowed invocations.
  std::vector<Task> tasks;
  /// Physical position of the next ring entry.
  std::size_t task_head = 0U;
  /// Number of occupied ring slots, excluding intrusive entries.
  std::size_t task_count = 0U;
  /// Oldest queued caller-owned record, compared against the next FIFO position.
  BorrowedTask* borrowed_head = nullptr;
  /// Last linked record for constant-time insertion.
  BorrowedTask* borrowed_tail = nullptr;
  /// Ordinal assigned to the next submission across both queues.
  std::uint64_t submitted = 0;
  /// Next FIFO ordinal to dispatch, with the same unsigned wrap as submissions.
  std::uint64_t dispatched = 0;

  /// Check for queued work under the lock, ignoring callbacks already in flight.
  [[nodiscard]] bool empty() const noexcept { return task_count == 0U && borrowed_head == nullptr; }

  /// Append to the ring under the lock, preserving FIFO order across growth.
  void push(Task task) {
    if (task_count == tasks.size()) {
      if (tasks.size() > tasks.max_size() / 2U)
        throw std::length_error("worker task queue capacity exhausted");
      std::vector<Task> grown(std::max<std::size_t>(1U, tasks.size() * 2U));
      for (std::size_t index = 0U; index < task_count; ++index)
        grown[index] = std::move(tasks[(task_head + index) % tasks.size()]);
      tasks = std::move(grown);
      task_head = 0U;
    }
    tasks[(task_head + task_count) % tasks.size()] = std::move(task);
    ++task_count;
    ++submitted;
  }

  /// Remove the oldest invocation from either queue while holding the lock.
  /// Exact ordinal equality keeps the merge valid through unsigned wraparound.
  Task pop() noexcept {
    if (borrowed_head && borrowed_head->sequence_ == dispatched) {
      auto& record = *borrowed_head;
      borrowed_head = record.next_;
      if (!borrowed_head)
        borrowed_tail = nullptr;
      record.queued_ = false;
      record.next_ = nullptr;
      ++dispatched;
      return {.context = record.context_, .index = record.index_, .borrowed = record.call_};
    }
    auto task = std::move(tasks[task_head]);
    task_head = (task_head + 1U) % tasks.size();
    --task_count;
    ++dispatched;
    return task;
  }

  /// Threads joined before this state is released.
  std::vector<std::thread> workers;
  /// Eligible CPU order after placement and affinity filtering.
  std::vector<int> cpu_affinity;
  /// Base name used to distinguish workers in Linux thread listings.
  std::string thread_name_prefix;
  /// NUMA node for each eligible CPU, indexed cyclically by worker number.
  std::vector<int> worker_nodes;
  /// One applied policy per worker, published at startup.
  std::vector<mmltk::common::system::ExecutionPolicySnapshot> policies;
  /// Selects storage-specific scheduling during policy application.
  bool storage_worker = true;
  /// Accepted invocations that have yet to return, including queued work.
  std::size_t pending_tasks = 0U;
  /// Threads that have reported a startup outcome to the constructor.
  std::size_t started_workers = 0U;
  /// Closes admission while allowing accepted invocations to drain.
  bool shutdown = false;
  /// First uncaught startup, callback or accounting failure seen by the pool.
  std::exception_ptr startup_error;

  /// Rethrow a recorded failure before checking for ordinary closure under the lock.
  void check_borrowed_admission() const {
    if (startup_error)
      std::rethrow_exception(startup_error);
    if (shutdown)
      throw std::runtime_error("worker pool is shut down");
  }
};

namespace {
/// The running worker's owning pool for nested execution and index checks.
thread_local const WorkerPool* current_worker_pool = nullptr;
/// Stable worker slot, meaningful only while the thread belongs to a pool.
thread_local std::size_t current_pool_index = 0U;

/// Append the worker index to a nonempty prefix and truncate to Linux's 15-byte limit.
std::string worker_name_for_index(const std::string& prefix, const std::size_t index) {
  if (prefix.empty()) {
    return {};
  }
  std::string name = prefix + std::to_string(index);
  if (name.size() > 15U) {
    name.resize(15U);
  }
  return name;
}
}  // namespace

WorkerPool::WorkerPool(const std::size_t worker_count, std::vector<int> cpu_affinity,
                       std::string thread_name_prefix, const std::size_t queued_capacity,
                       const mmltk::common::system::ExecutionPlacement* placement,
                       const bool storage_worker)
    : impl_(std::make_unique<Impl>()) {
  if (worker_count == 0U ||
      worker_count > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    throw std::runtime_error("worker_count must be greater than zero");
  }
  if (placement) {
    if (placement->numa_node < 0 || placement->cpus.empty())
      throw std::invalid_argument("worker placement is unresolved");
    for (int cpu : placement->cpus)
      if (cpu_affinity.empty() || std::ranges::find(cpu_affinity, cpu) != cpu_affinity.end())
        impl_->cpu_affinity.push_back(cpu);
    if (impl_->cpu_affinity.empty())
      throw std::invalid_argument("worker CPU eligibility excludes resolved placement");
    impl_->worker_nodes.assign(impl_->cpu_affinity.size(), placement->numa_node);
  } else {
    const auto topology = mmltk::common::system::NumaTopology::Capture();
    impl_->cpu_affinity = mmltk::common::system::physical_core_order(
        topology, cpu_affinity.empty() ? topology.permitted_cpus : cpu_affinity);
    for (int cpu : impl_->cpu_affinity) {
      if (std::ranges::find(topology.permitted_cpus, cpu) == topology.permitted_cpus.end())
        throw std::invalid_argument("worker CPU is outside permitted cpuset");
      impl_->worker_nodes.push_back(
          std::ranges::find(topology.cpus, cpu, &mmltk::common::system::CpuTopology::cpu)->node);
    }
  }
  impl_->storage_worker = storage_worker;
  impl_->thread_name_prefix = std::move(thread_name_prefix);
  const auto actual_worker_count =
      placement ? worker_count
                : static_cast<std::size_t>(mmltk::common::system::clamp_worker_count_to_cpus(
                      static_cast<int>(worker_count), impl_->cpu_affinity.size(), 0, 1));
  impl_->tasks.resize(std::max(queued_capacity, actual_worker_count));
  impl_->workers.reserve(actual_worker_count);
  impl_->policies.resize(actual_worker_count);
  try {
    for (std::size_t worker_index = 0U; worker_index < actual_worker_count; ++worker_index) {
      impl_->workers.emplace_back([this, worker_index] {
        try {
          impl_->policies[worker_index] = mmltk::common::system::apply_worker_execution_policy(
              mmltk::common::system::ExecutionPolicyRequest{
                impl_->cpu_affinity,
                worker_name_for_index(impl_->thread_name_prefix, worker_index),
                worker_index,
                impl_->worker_nodes[worker_index % impl_->worker_nodes.size()],
                -10,
                impl_->storage_worker,
              });
        } catch (...) {
          std::lock_guard lock(impl_->mutex);
          if (impl_->startup_error == nullptr) {
            impl_->startup_error = std::current_exception();
          }
          impl_->shutdown = true;
          ++impl_->started_workers;
          impl_->startup_cv.notify_all();
          impl_->work_cv.notify_all();
          impl_->idle_cv.notify_all();
          return;
        }
        {
          std::lock_guard lock(impl_->mutex);
          ++impl_->started_workers;
        }
        impl_->startup_cv.notify_all();
        current_worker_pool = this;
        current_pool_index = worker_index;
        while (true) {
          Impl::Task task;
          {
            std::unique_lock lock(impl_->mutex);
            impl_->work_cv.wait(lock, [this] { return impl_->shutdown || !impl_->empty(); });
            if (impl_->shutdown && impl_->empty()) {
              current_worker_pool = nullptr;
              return;
            }
            task = impl_->pop();
          }
          try {
            task();
          } catch (...) {
            std::lock_guard lock(impl_->mutex);
            impl_->shutdown = true;
            if (impl_->startup_error == nullptr) {
              impl_->startup_error = std::current_exception();
            }
            impl_->work_cv.notify_all();
            impl_->idle_cv.notify_all();
            impl_->startup_cv.notify_all();
          }
          {
            std::lock_guard lock(impl_->mutex);
            if (impl_->pending_tasks == 0U) {
              impl_->shutdown = true;
              if (impl_->startup_error == nullptr) {
                impl_->startup_error = std::make_exception_ptr(
                    std::runtime_error("worker pool internal task accounting underflow"));
              }
              impl_->work_cv.notify_all();
              impl_->idle_cv.notify_all();
              impl_->startup_cv.notify_all();
              current_worker_pool = nullptr;
              return;
            }
            --impl_->pending_tasks;
            if (impl_->pending_tasks == 0U) {
              impl_->idle_cv.notify_all();
            }
          }
        }
      });
    }
    std::unique_lock lock(impl_->mutex);
    impl_->startup_cv.wait(lock, [this, actual_worker_count] {
      return impl_->started_workers == actual_worker_count || impl_->startup_error != nullptr;
    });
    if (impl_->startup_error != nullptr)
      std::rethrow_exception(impl_->startup_error);
  } catch (...) {
    shutdown();
    throw;
  }
}

WorkerPool::~WorkerPool() {
  shutdown();
}

void WorkerPool::shutdown() noexcept {
  {
    std::lock_guard lock(impl_->mutex);
    impl_->shutdown = true;
  }
  impl_->work_cv.notify_all();
  impl_->idle_cv.notify_all();
  impl_->startup_cv.notify_all();
  for (auto& worker : impl_->workers)
    if (worker.joinable())
      worker.join();
}

std::size_t WorkerPool::size() const noexcept {
  return impl_->workers.size();
}

const mmltk::common::system::ExecutionPolicySnapshot& WorkerPool::policy(std::size_t worker) const {
  return impl_->policies.at(worker);
}

bool WorkerPool::idle() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->pending_tasks == 0U;
}

void WorkerPool::wait_idle() {
  std::unique_lock lock(impl_->mutex);
  impl_->idle_cv.wait(
      lock, [this] { return impl_->pending_tasks == 0U || impl_->startup_error != nullptr; });
  if (impl_->startup_error != nullptr) {
    std::rethrow_exception(impl_->startup_error);
  }
}

void WorkerPool::enqueue_detached(std::function<void()> task) {
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->shutdown) {
      throw std::runtime_error("worker pool is shut down");
    }
    if (impl_->startup_error != nullptr) {
      std::rethrow_exception(impl_->startup_error);
    }
    impl_->push({.owned = std::move(task)});
    ++impl_->pending_tasks;
  }
  impl_->work_cv.notify_one();
}

void WorkerPool::enqueue_borrowed(void* context, std::size_t index,
                                  void (*call)(void*, std::size_t)) {
  if (!call)
    throw std::invalid_argument("borrowed worker task is empty");
  {
    std::lock_guard lock(impl_->mutex);
    impl_->check_borrowed_admission();
    impl_->push({.context = context, .index = index, .borrowed = call});
    ++impl_->pending_tasks;
  }
  impl_->work_cv.notify_one();
}

void WorkerPool::enqueue_borrowed(BorrowedTask& record) {
  if (!record.call_)
    throw std::invalid_argument("borrowed worker task is empty");
  {
    const std::lock_guard lock(impl_->mutex);
    impl_->check_borrowed_admission();
    if (record.queued_)
      throw std::logic_error("borrowed worker task is already queued");
    record.sequence_ = impl_->submitted++;
    record.queued_ = true;
    record.next_ = nullptr;
    if (impl_->borrowed_tail)
      impl_->borrowed_tail->next_ = &record;
    else
      impl_->borrowed_head = &record;
    impl_->borrowed_tail = &record;
    ++impl_->pending_tasks;
  }
  impl_->work_cv.notify_one();
}

std::size_t WorkerPool::current_worker_index() const {
  if (!running_on_worker_thread())
    throw std::logic_error("worker index requested outside its owning pool");
  return current_pool_index;
}

bool WorkerPool::running_on_worker_thread() const noexcept {
  return current_worker_pool == this;
}
}  // namespace mmltk::common::concurrency
