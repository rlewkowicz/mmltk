#pragma once
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <signal.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <system_error>
#include <thread>
#include "common/io/poll.h"
#include <stop_token>
#include <unistd.h>
#include "common/concurrency/event_cancellation.h"
#include "common/io/scoped_fd.h"

namespace mmltk::entrypoints::cli {

/// Process-wide eventfd visible to signal handlers. A negative value disables writes.
inline std::atomic<int> cli_cancel_descriptor{-1};
/// Number of active handlers that could still write to a retiring eventfd.
inline std::atomic<unsigned> cli_signal_users{0};
static_assert(std::atomic<int>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free);

/// Wake cancellation waiters from a signal handler without disturbing errno. Retry interrupted
/// writes and tolerate an already full counter.
inline void request_cli_cancel(int) noexcept {
  const int saved_errno = errno;
  cli_signal_users.fetch_add(1, std::memory_order_seq_cst);
  const int descriptor = cli_cancel_descriptor.load(std::memory_order_seq_cst);
  if (descriptor >= 0) {
    const std::uint64_t requested = 1;
    while (::write(descriptor, &requested, sizeof(requested)) < 0 && errno == EINTR) {
    }
  }
  cli_signal_users.fetch_sub(1, std::memory_order_seq_cst);
  errno = saved_errno;
}

/// Translate SIGINT and SIGTERM into one latched cancellation event for the active command. Only
/// one scope may own the process handlers.
class CliSignalScope final {
public:
  /// Claim the eventfd and install both handlers.
  /// @throws std::logic_error if a scope is already active.
  /// @throws std::system_error if event creation or handler installation fails.
  CliSignalScope() : descriptor_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    if (descriptor_.get() < 0)
      throw std::system_error(errno, std::generic_category(),
                              "cannot create CLI operation signal event");
    int unused = -1;
    if (!cli_cancel_descriptor.compare_exchange_strong(unused, descriptor_.get()))
      throw std::logic_error("CLI operation signal owner already exists");
    struct sigaction action{};
    action.sa_handler = &request_cli_cancel;
    ::sigemptyset(&action.sa_mask);
    if (::sigaction(SIGINT, &action, &previous_interrupt_) != 0) {
      const int failure = errno;
      retire_descriptor();
      throw std::system_error(failure, std::generic_category(),
                              "cannot install CLI operation signal handler");
    }
    if (::sigaction(SIGTERM, &action, &previous_terminate_) != 0) {
      const int failure = errno;
      (void)::sigaction(SIGINT, &previous_interrupt_, nullptr);
      retire_descriptor();
      throw std::system_error(failure, std::generic_category(),
                              "cannot install CLI operation signal handler");
    }
  }

  /// Join the observer, restore the saved handlers and drain pending signal writers before closing
  /// the eventfd.
  ~CliSignalScope() {
    if (observer_.joinable()) {
      observer_.request_stop();
      observer_.join();
    }
    (void)::sigaction(SIGTERM, &previous_terminate_, nullptr);
    (void)::sigaction(SIGINT, &previous_interrupt_, nullptr);
    retire_descriptor();
  }

  /// Start an observer on first use from the owning thread. All returned tokens share the
  /// operation's stop state.
  [[nodiscard]] std::stop_token token() {
    if (!observer_.joinable())
      observer_ = std::jthread([this](std::stop_token done) {
        std::stop_callback wake(done, [] { request_cli_cancel(0); });
        pollfd event{descriptor(), POLLIN, 0};
        static_cast<void>(mmltk::common::io::poll_descriptors({&event, 1U}));
        if (!done.stop_requested())
          operation_.request_stop();
      });
    return operation_.get_token();
  }

  /// Check event readiness without consuming the cancellation signal or starting a thread.
  [[nodiscard]] bool cancelled() const noexcept {
    return mmltk::common::concurrency::detail::cancellation_descriptor_requested(descriptor_.get());
  }

  /// Borrow the eventfd for polling until scope exit. Reading it clears the shared signal.
  [[nodiscard]] int descriptor() const noexcept { return descriptor_.get(); }

  /// A second owner would restore the same signal handlers twice.
  CliSignalScope(const CliSignalScope&) = delete;
  /// Active process handlers must stay paired with their original eventfd.
  CliSignalScope& operator=(const CliSignalScope&) = delete;

private:
  /// Unpublish the descriptor, then drain writers before allowing descriptor reuse.
  void retire_descriptor() noexcept {
    cli_cancel_descriptor.store(-1, std::memory_order_seq_cst);
    while (cli_signal_users.load(std::memory_order_seq_cst))
      std::this_thread::yield();
  }

  /// Own the nonblocking event counter shared by direct pollers and the optional observer.
  mmltk::common::io::ScopedFd descriptor_;
  /// Publish cancellation to consumers that accept a stop token.
  std::stop_source operation_;
  /// Wait for event readiness only when a token consumer needs notification.
  std::jthread observer_;
  /// SIGINT disposition to restore on teardown or partial installation failure.
  struct sigaction previous_interrupt_{};
  /// SIGTERM disposition saved for normal teardown.
  struct sigaction previous_terminate_{};
};
}  // namespace mmltk::entrypoints::cli
