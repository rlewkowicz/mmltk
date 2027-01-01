#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "common/system/numa_topology.h"
#include "common/system/execution_policy.h"

/// Schedule CPU work on eligible threads and coordinate cancellation with its owner.
namespace mmltk::common::concurrency {
/// Dispatch work in FIFO order to threads with a fixed CPU placement.
///
/// Tasks can finish out of order. A detached failure closes admission while the
/// remaining accepted work drains. Destroy the pool from outside its workers.
class WorkerPool final {
public:
  /// Intrusive queue entry for owners that need bounded storage.
  ///
  /// Keep the entry alive through dispatch and its context through callback return.
  /// Dispatch unlinks the entry and copies its arguments before calling the worker
  /// function, so a continuation may submit the entry again.
  class BorrowedTask final {
  public:
    /// Bind the caller's opaque state and work index without taking ownership.
    BorrowedTask(void* context, std::size_t index, void (*call)(void*, std::size_t))
        : context_(context), index_(index), call_(call) {}

    /// Queue membership is tied to this entry's address.
    BorrowedTask(const BorrowedTask&) = delete;
    /// Prevent copying live links or a pending dispatch position.
    BorrowedTask& operator=(const BorrowedTask&) = delete;

  private:
    friend class WorkerPool;
    /// Caller-owned state forwarded unchanged to the callback.
    void* context_;
    /// The caller's work item number, independent of the assigned thread.
    std::size_t index_;
    /// Function invoked outside the queue lock.
    void (*call_)(void*, std::size_t);
    /// Next intrusive entry in submission order, or null at the tail.
    BorrowedTask* next_ = nullptr;
    /// Position among both ring-buffer and intrusive submissions.
    std::uint64_t sequence_ = 0;
    /// Guards against double insertion until the worker copies the invocation.
    bool queued_ = false;
  };

  /// Start workers and wait for their execution policies to take effect.
  ///
  /// @param worker_count Positive thread count, clamped to eligible CPUs without explicit placement.
  /// @param cpu_affinity Eligible CPUs. An empty list accepts the resolved placement or permitted set.
  /// @param thread_name_prefix Prefix for indexed Linux thread names. Empty disables naming.
  /// @param queued_capacity Initial ring capacity, raised to the worker count. The ring can grow.
  /// @param placement Optional resolved NUMA node and CPU ordering for this pool.
  /// @param storage_worker Whether to apply the storage worker execution policy.
  /// @throws std::invalid_argument The placement is unresolved or the CPU selection is invalid.
  WorkerPool(size_t worker_count, std::vector<int> cpu_affinity = {},
             std::string thread_name_prefix = "fastworker", std::size_t queued_capacity = 0U,
             const mmltk::common::system::ExecutionPlacement* placement = nullptr,
             bool storage_worker = true);
  /// Stop admission, finish queued callbacks and join every worker.
  ~WorkerPool();
  /// A pool exclusively owns its worker threads.
  WorkerPool(const WorkerPool&) = delete;
  /// Preserve the pool identity used by running workers.
  WorkerPool& operator=(const WorkerPool&) = delete;
  /// Return the number of started workers after placement constraints.
  [[nodiscard]] size_t size() const noexcept;
  /// Return the calling thread's stable index within this pool.
  /// @throws std::logic_error The caller is outside this pool.
  [[nodiscard]] std::size_t current_worker_index() const;
  /// Look up the applied startup policy by worker index.
  /// @throws std::out_of_range The index is outside the pool.
  [[nodiscard]] const mmltk::common::system::ExecutionPolicySnapshot& policy(
      std::size_t worker) const;
  /// Sample whether all submitted tasks have returned, including tasks in flight.
  [[nodiscard]] bool idle() const;
  /// Wait until no work remains or rethrow the first pool failure.
  ///
  /// On failure other callbacks may still be running. Keep borrowed state alive
  /// until those callbacks return or the pool has joined its threads.
  void wait_idle();
  /// Queue an owned callback without a future. An uncaught exception closes
  /// admission and is reported through wait_idle().
  void enqueue_detached(std::function<void()> task);
  /// Copy a function pointer and its arguments into the ordinary queue.
  /// The caller owns the context until the invocation returns.
  /// @throws std::invalid_argument The callback is null.
  void enqueue_borrowed(void* context, std::size_t index, void (*call)(void*, std::size_t));
  /// Link a caller-owned entry into the same FIFO without growing the ring.
  /// @throws std::logic_error The entry is already queued in this pool.
  /// @throws std::invalid_argument The callback is null.
  void enqueue_borrowed(BorrowedTask&);
  /// Schedule a nullary callable and return a future owning its result or exception.
  /// @param func Callable retained by the task until execution.
  /// @return A future that propagates the callable's result or exception. A callable
  /// failure leaves the pool available for additional submissions.
  template <typename Func>
  auto enqueue(Func&& func) -> std::future<typename std::invoke_result_t<Func>>;
  /// Invoke the shared callable on disjoint half-open chunks of [begin, end).
  ///
  /// A nonpositive limit uses the full pool. Nested calls from this pool run
  /// inline. An empty range makes no calls. All submitted chunks finish before
  /// a submission or task exception propagates to the caller.
  /// @param begin First index in the range.
  /// @param end Exclusive upper bound.
  /// @param max_workers Upper bound on parallel tasks. Use zero for the entire pool.
  /// @param func Callback accepting the first and past-the-end index of a chunk.
  template <typename Index, typename Func>
  void parallel_for(Index begin, Index end, int max_workers, Func&& func);

private:
  /// Wake waiting threads and join them after they have drained accepted work.
  void shutdown() noexcept;
  /// Detect nested calls that would otherwise block on this same pool.
  [[nodiscard]] bool running_on_worker_thread() const noexcept;
  /// Shared scheduling state and startup results for a single set of threads.
  struct Impl;
  /// Keeps the worker state alive through the final join.
  std::unique_ptr<Impl> impl_;
};

template <typename Func>
auto WorkerPool::enqueue(Func&& func) -> std::future<typename std::invoke_result_t<Func>> {
  /// Retain the callable's exact result type, including references and void, in its future.
  using Result = typename std::invoke_result_t<Func>;
  auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<Func>(func));
  std::future<Result> future = task->get_future();
  enqueue_detached([task]() { (*task)(); });
  return future;
}

template <typename Index, typename Func>
void WorkerPool::parallel_for(Index begin, Index end, int max_workers, Func&& func) {
  static_assert(std::is_integral_v<Index>, "parallel_for index type must be integral");
  if (begin >= end) {
    return;
  }
  if (running_on_worker_thread()) {
    func(begin, end);
    return;
  }
  const Index total = end - begin;
  const int pool_workers = static_cast<int>(size());
  if (pool_workers <= 0) {
    func(begin, end);
    return;
  }
  const int requested_workers = max_workers > 0 ? max_workers : pool_workers;
  const int worker_count = std::max(
      1, std::min<int>(std::min<int>(requested_workers, pool_workers), static_cast<int>(total)));
  const Index chunk =
      (total + static_cast<Index>(worker_count) - 1) / static_cast<Index>(worker_count);
  std::vector<std::future<void>> futures;
  futures.reserve(static_cast<size_t>(worker_count));
  std::exception_ptr failure;
  try {
    for (int worker = 0; worker < worker_count; ++worker) {
      const Index chunk_begin = begin + static_cast<Index>(worker) * chunk;
      if (chunk_begin >= end)
        break;
      const Index chunk_end = std::min(end, chunk_begin + chunk);
      futures.push_back(enqueue([&, chunk_begin, chunk_end] { func(chunk_begin, chunk_end); }));
    }
  } catch (...) {
    failure = std::current_exception();
  }
  // All borrowed captures finish before an enqueue or task exception escapes.
  for (auto& future : futures) {
    try {
      future.get();
    } catch (...) {
      if (!failure)
        failure = std::current_exception();
    }
  }
  if (failure)
    std::rethrow_exception(failure);
}
}  // namespace mmltk::common::concurrency
