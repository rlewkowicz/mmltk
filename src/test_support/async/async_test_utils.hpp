#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <concepts>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace mmltk::testsupport {
// Worker callbacks propagate fixture failures through their owner's completion.
inline void require_condition(bool condition, const char* message) {
  if (!condition)
    throw std::runtime_error(message);
}

inline void release_test_promise(std::promise<void>& promise) noexcept {
  try {
    promise.set_value();
  } catch (const std::future_error&) {
  }
}

// Admission waits require an independent worker, even before get() or wait().
template <class Work, class... Args>
[[nodiscard]] auto launch_async(Work&& work, Args&&... args) {
  return std::async(std::launch::async, std::forward<Work>(work), std::forward<Args>(args)...);
}

// The owner supplies a result probe and one blocking operation on its source
// of progress. Recheck a queued result even on the last wake. A terminal
// exception from either operation propagates immediately.
template <class Ready, class Advance>
[[nodiscard]] bool await_test_condition(std::chrono::steady_clock::time_point deadline,
                                        Ready&& ready, Advance&& advance) {
  while (!ready()) {
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    advance(deadline);
  }
  return true;
}

// The future stays with its domain owner so a deadline unwinds through that
// scenario's release/stop guard before any joining future is destroyed.
template <class T>
T await_test_future(std::future<T>& future, std::string_view name,
                    std::chrono::milliseconds timeout = std::chrono::seconds{2}) {
  if (future.wait_for(timeout) != std::future_status::ready) {
    throw std::runtime_error(std::string(name) + ": settlement deadline expired");
  }
  return future.get();
}

// Promise futures never join on destruction; their lifetime remains local.
template <class T>
T await_test_promise(std::promise<T>& promise, std::string_view name,
                     std::chrono::milliseconds timeout = std::chrono::seconds{2}) {
  auto future = promise.get_future();
  return await_test_future(future, name, timeout);
}

// Declare after the asynchronous owner/future, while everything captured by
// cleanup is still alive. Cleanup releases dependencies before that owner joins.
template <class Cleanup>
class ScopedTestCleanup final {
public:
  explicit ScopedTestCleanup(Cleanup cleanup) : cleanup_(std::move(cleanup)) {}

  ~ScopedTestCleanup() { cleanup_(); }

  ScopedTestCleanup(const ScopedTestCleanup&) = delete;
  ScopedTestCleanup& operator=(const ScopedTestCleanup&) = delete;

private:
  Cleanup cleanup_;
};

// Recheck an owner's predicate after callbacks, without missing a notification
// between observing that predicate and entering the blocking wait.
class TestNotification final {
public:
  void notify() noexcept {
    std::lock_guard lock(mutex_);
    changed_.notify_all();
  }

  static void Notify(void* context) noexcept { static_cast<TestNotification*>(context)->notify(); }

  // The callback borrows this notification through the worker's last wake.
  [[nodiscard]] auto sink() & noexcept {
    return [this](auto&&...) noexcept {
      notify();
    };
  }

  template <class Predicate>
  bool Wait(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds{2}) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, timeout, std::move(predicate));
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
};

// Stop-aware, reusable admission gate; TestGate instead models one engagement.
class StopGate final {
public:
  explicit StopGate(bool released = false) : released_(released) {}

  void Release() {
    {
      std::scoped_lock lock(mutex_);
      released_ = true;
    }
    condition_.notify_all();
  }

  void Reset() {
    std::scoped_lock lock(mutex_);
    released_ = false;
  }

  [[nodiscard]] bool Wait(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    return condition_.wait(lock, stop, [this] { return released_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable_any condition_;
  bool released_ = false;
};

// One object is one named engagement. Copies of the receipt retain its storage,
// never reset a previous engagement, and never assert from a worker thread.
class TestGate final {
  struct State {
    explicit State(std::string gate_name) : name(std::move(gate_name)) {}

    std::string name;
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t entered = 0;
    std::size_t settled = 0;
    bool released = false;
  };

public:
  class Receipt final {
  public:
    void operator()(auto&&...) const { ArriveAndWait(); }

    void ArriveAndWait() const {
      std::unique_lock lock(state_->mutex);
      ++state_->entered;
      state_->changed.notify_all();
      state_->changed.wait(lock, [&] { return state_->released; });
      ++state_->settled;
      state_->changed.notify_all();
    }

  private:
    friend class TestGate;

    explicit Receipt(std::shared_ptr<State> state) : state_(std::move(state)) {}

    std::shared_ptr<State> state_;
  };

  explicit TestGate(std::string name) : state_(std::make_shared<State>(std::move(name))) {}

  ~TestGate() { Release(); }

  TestGate(const TestGate&) = delete;
  TestGate& operator=(const TestGate&) = delete;

  [[nodiscard]] Receipt receipt() const { return Receipt{state_}; }

  void ArriveAndWait() const { receipt().ArriveAndWait(); }

  [[nodiscard]] auto borrowed_wait() const& {
    return [this](auto&&...) {
      ArriveAndWait();
    };
  }

  void borrowed_wait() const&& = delete;

  template <bool NoThrow = false, class... Observations>
  static void WaitCallback(void* context, Observations...) noexcept(NoThrow) {
    static_cast<TestGate*>(context)->ArriveAndWait();
  }

  [[nodiscard]] const std::string& name() const noexcept { return state_->name; }

  [[nodiscard]] bool WaitEntered(std::chrono::milliseconds timeout, std::size_t count = 1) const {
    std::unique_lock lock(state_->mutex);
    return state_->changed.wait_for(lock, timeout, [&] { return state_->entered >= count; });
  }

  [[nodiscard]] bool WaitSettled(std::chrono::milliseconds timeout, std::size_t count = 1) const {
    std::unique_lock lock(state_->mutex);
    return state_->changed.wait_for(lock, timeout, [&] { return state_->settled >= count; });
  }

  // Sample before unblocking the worker, and release even if the probe throws.
  template <class T>
  [[nodiscard]] std::future_status StatusBeforeRelease(const std::future<T>& result) const {
    const ScopedTestCleanup release([this] { Release(); });
    return result.wait_for(std::chrono::seconds{0});
  }

  void Release() const noexcept {
    {
      std::scoped_lock lock(state_->mutex);
      state_->released = true;
    }
    state_->changed.notify_all();
  }

private:
  std::shared_ptr<State> state_;
};

template <class... Gates>
  requires(sizeof...(Gates) > 0 && (std::same_as<std::remove_const_t<Gates>, TestGate> && ...))
[[nodiscard]] auto release_on_exit(Gates&... gates) {
  return ScopedTestCleanup{[&gates...]() noexcept { (gates.Release(), ...); }};
}

// Declare after the asynchronous work: failure and scope exit release the gate
// before a joining future is destroyed, including a failed admission wait.
class AwaitedTestGate final {
  const TestGate& gate_;
  std::atomic<bool>* cancellation_;

  void Release() const noexcept {
    if (cancellation_)
      cancellation_->store(true);
    gate_.Release();
  }

public:
  AwaitedTestGate(const TestGate& gate, std::chrono::milliseconds timeout, std::size_t count = 1,
                  std::atomic<bool>* cancellation = nullptr)
      : gate_(gate), cancellation_(cancellation) {
    try {
      if (!gate_.WaitEntered(timeout, count))
        throw std::runtime_error(gate_.name() + ": admission deadline expired");
    } catch (...) {
      Release();
      throw;
    }
  }

  ~AwaitedTestGate() { Release(); }

  AwaitedTestGate(const AwaitedTestGate&) = delete;
  AwaitedTestGate& operator=(const AwaitedTestGate&) = delete;
};
}  // namespace mmltk::testsupport
