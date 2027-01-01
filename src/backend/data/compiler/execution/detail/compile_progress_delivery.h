#pragma once
#include "frameworks/reflection/reflected_field_policy.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace mmltk::backend::data::detail {
/// Choose how urgently the observer should receive a progress change. Dirty updates wait for a
/// deadline. Cumulative boundaries can replace older observations under pressure. Preserve
/// lifecycle transitions and treat warnings as best effort.
enum class CompileProgressDeliveryMode {
  /// Coalesce ordinary counter updates until the observation deadline.
  Dirty,
  /// Capture cumulative facts immediately, allowing replacement under saturation.
  Boundary,
  /// Preserve an ordered owner transition or fail delivery if capacity is exhausted.
  Lifecycle,
  /// Attempt immediate advisory delivery when space permits and ignore capture or observer
  /// failures.
  Warning
};

/// Summarize progress production and the work saved by coalescing.
struct CompileProgressDeliveryCounts {
  /// Count progress changes reported to the delivery owner.
  std::uint64_t produced = 0;
  /// Count captured value snapshots.
  std::uint64_t materialized = 0;
  /// Count redundant observations merged under the delivery policy.
  std::uint64_t coalesced = 0;
  /// Count observations passed to the consumer.
  std::uint64_t delivered = 0;
  /// Measure the number of observations still awaiting delivery.
  std::size_t pending = 0;
  /// Report the greatest observed pending depth.
  std::size_t high_water = 0;
};
MMLTK_REFLECT_FIELDS(CompileProgressDeliveryCounts)

/// Deliver snapshots from one compiler-owned worker without blocking producers on observer
/// capacity. The supplied mutex also guards the underlying facts. Exhausting indispensable boundary
/// capacity fails delivery.
template <class Value>
class CompileProgressDelivery final {
public:
  /// Capture current owner facts without reacquiring their shared mutex.
  using Materialize = std::function<Value()>;
  /// Consume one immutable progress snapshot on the delivery thread.
  using Observer = std::function<void(const Value&)>;
  /// Notify the owner of a terminal delivery exception.
  using Failure = std::function<void(std::exception_ptr)>;
  /// Receive optional delivery and queue statistics.
  using Diagnostic = std::function<void(const CompileProgressDeliveryCounts&)>;

  /// Borrow the owner's mutex and start a worker only when an observer is present.
  CompileProgressDelivery(std::mutex& mutex, Materialize materialize, Observer observer,
                          Failure failed = {}, Diagnostic diagnostic = {})
      : mutex_(mutex),
        materialize_(std::move(materialize)),
        observer_(std::move(observer)),
        failed_(std::move(failed)),
        diagnostic_(std::move(diagnostic)) {
    if (observer_)
      worker_ = std::jthread([this] { drain(); });
  }

  /// Attempt a final flush and join the delivery worker before releasing callbacks.
  ~CompileProgressDelivery() {
    try {
      flush();
    } catch (...) {
    }
    {
      const std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    changed_.notify_all();
    if (worker_.joinable())
      worker_.join();
  }

  /// Prevent a second queue from sharing the delivery thread's state.
  CompileProgressDelivery(const CompileProgressDelivery&) = delete;
  /// Keep the queue and mutex binding stable throughout delivery.
  CompileProgressDelivery& operator=(const CompileProgressDelivery&) = delete;

  /// Record changes under the owner's mutex, scheduling ordinary capture after 100 milliseconds and
  /// throwing when a required update cannot fit.
  void changed(CompileProgressDeliveryMode mode = CompileProgressDeliveryMode::Dirty) {
    const bool boundary = mode != CompileProgressDeliveryMode::Dirty;
    const bool nonfatal = mode == CompileProgressDeliveryMode::Warning;
    if (!observer_)
      return;
    if (failure_) {
      if (!nonfatal)
        std::rethrow_exception(failure_);
      return;
    }
    if (diagnostic_)
      ++counts_.produced;
    if (boundary && nonfatal && size_ == pending_.size()) {
      if (diagnostic_)
        ++counts_.coalesced;
      return;
    }
    const auto sequence = ++submitted_;
    if (diagnostic_ && dirty_)
      ++counts_.coalesced;
    if (boundary) {
      if (size_ == pending_.size()) {
        // Cumulative repair/source facts and warnings cannot consume lifecycle capacity.
        for (std::size_t offset = 0; offset < size_; ++offset) {
          if (pending_[(read_ + offset) % pending_.size()]->mode ==
              CompileProgressDeliveryMode::Lifecycle)
            continue;
          for (std::size_t next = offset + 1; next < size_; ++next)
            pending_[(read_ + next - 1) % pending_.size()] =
                std::move(pending_[(read_ + next) % pending_.size()]);
          pending_[(read_ + size_ - 1) % pending_.size()].reset();
          --size_;
          if (diagnostic_)
            ++counts_.coalesced;
          break;
        }
      }
      if (size_ == pending_.size()) {
        failure_ = std::make_exception_ptr(
            std::runtime_error("compile progress lifecycle capacity exhausted"));
        changed_.notify_all();
        std::rethrow_exception(failure_);
      }
      try {
        pending_[(read_ + size_) % pending_.size()].emplace(Item{materialize_(), sequence, mode});
      } catch (...) {
        if (nonfatal) {
          --submitted_;
          return;
        }
        failure_ = std::current_exception();
        changed_.notify_all();
        throw;
      }
      ++size_;
      dirty_ = false;
      if (diagnostic_) {
        ++counts_.materialized;
      }
    } else if (!dirty_) {
      dirty_ = true;
      deadline_ = Clock::now() + std::chrono::milliseconds{100};
    }
    if (diagnostic_)
      counts_.high_water = std::max(counts_.high_water, size_ + static_cast<std::size_t>(dirty_));
    changed_.notify_all();
  }

  /// Wait at a lifecycle boundary for all earlier changes or rethrow the reported delivery failure.
  void flush() {
    if (!observer_)
      return;
    std::unique_lock lock(mutex_);
    const auto through = submitted_;
    flush_through_ = through;
    changed_.notify_all();
    changed_.wait(lock, [&] { return failure_ ? failure_notified_ : delivered_ >= through; });
    if (failure_)
      std::rethrow_exception(failure_);
  }

private:
  /// Use monotonic time to bound the delay of replaceable observations.
  using Clock = std::chrono::steady_clock;

  /// Bind an immediately captured value to a delivery position and policy.
  struct Item {
    /// Retain exact facts from the time of the boundary.
    Value value;
    /// Identify the submission frontier covered by this value.
    std::uint64_t sequence;
    /// Determine whether this queued observation can be replaced under pressure.
    CompileProgressDeliveryMode mode;
  };

  /// Materialize due changes and deliver them in order while isolating observer calls from the
  /// owner lock.
  void drain() noexcept {
    std::unique_lock lock(mutex_);
    for (;;) {
      if (failure_) {
        const auto failure = failure_;
        lock.unlock();
        if (failed_) {
          try {
            failed_(failure);
          } catch (...) {
          }
        }
        lock.lock();
        failure_notified_ = true;
        changed_.notify_all();
        return;
      }
      if (!size_ && !dirty_) {
        if (stopping_)
          return;
        changed_.wait(lock, [&] { return stopping_ || failure_ || size_ || dirty_; });
        continue;
      }
      if (!size_ && dirty_ && flush_through_ <= delivered_) {
        if (changed_.wait_until(lock, deadline_,
                                [&] { return failure_ || size_ || flush_through_ > delivered_; }))
          continue;
      }
      std::optional<Item> item;
      try {
        if (size_) {
          item = std::move(pending_[read_]);
          pending_[read_].reset();
          read_ = (read_ + 1) % pending_.size();
          --size_;
        } else {
          item.emplace(Item{materialize_(), submitted_, CompileProgressDeliveryMode::Dirty});
          dirty_ = false;
          if (diagnostic_)
            ++counts_.materialized;
        }
      } catch (...) {
        failure_ = std::current_exception();
        continue;
      }
      lock.unlock();
      std::exception_ptr failure;
      try {
        observer_(item->value);
      } catch (...) {
        if (item->mode != CompileProgressDeliveryMode::Warning)
          failure = std::current_exception();
      }
      lock.lock();
      delivered_ = item->sequence;
      if (failure)
        failure_ = failure;
      if (diagnostic_) {
        ++counts_.delivered;
        counts_.pending = size_ + static_cast<std::size_t>(dirty_);
        const auto counts = counts_;
        lock.unlock();
        try {
          diagnostic_(counts);
        } catch (...) {
        }
        lock.lock();
      }
      changed_.notify_all();
    }
  }

  /// Borrow the lock already guarding the compiler's observable facts.
  std::mutex& mutex_;
  /// Capture snapshots directly from synchronized owner state.
  Materialize materialize_;
  /// Hold the consumer that receives captured progress outside the mutex.
  Observer observer_;
  /// Retain the optional failure notification until delivery settles.
  Failure failed_;
  /// Report optional queue statistics independently of progress values.
  Diagnostic diagnostic_;
  /// Wake the worker or a caller awaiting a delivery barrier.
  std::condition_variable changed_;
  /// Keep up to 64 immediate snapshots, allowing mandatory arrivals to displace the oldest
  /// non-lifecycle entry. Flush between runs so lifecycle entries remain bounded.
  std::array<std::optional<Item>, 64> pending_{};
  /// Identify the next queued observation to deliver.
  std::size_t read_ = 0;
  /// Count occupied entries in the bounded ring.
  std::size_t size_ = 0;
  /// Advance the sequence of accepted progress updates.
  std::uint64_t submitted_ = 0;
  /// Track the latest submission covered by delivered observations.
  std::uint64_t delivered_ = 0;
  /// Force delivery up to the most recent explicit flush request.
  std::uint64_t flush_through_ = 0;
  /// Accumulate diagnostic counts only when requested.
  CompileProgressDeliveryCounts counts_{};
  /// Schedule the next deferred materialization using the monotonic clock.
  Clock::time_point deadline_{};
  /// Remember that a replaceable snapshot still needs to be taken.
  bool dirty_ = false;
  /// Request termination after the owner finishes delivery.
  bool stopping_ = false;
  /// Allow flush waiters to leave once terminal failure reporting has finished.
  bool failure_notified_ = false;
  /// Retain the delivery exception for later synchronization points.
  std::exception_ptr failure_;
  /// Own the thread responsible for materialization and observer calls.
  std::jthread worker_;
};
}  // namespace mmltk::backend::data::detail
