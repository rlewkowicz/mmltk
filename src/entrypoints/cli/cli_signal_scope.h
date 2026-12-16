#pragma once
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <signal.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <system_error>
#include <thread>
#include <poll.h>
#include <stop_token>
#include <unistd.h>
#include "src/common/concurrency/event_cancellation.h"
#include "src/common/io/scoped_fd.h"
namespace mmltk::entrypoints::cli {
inline std::atomic<int> cli_cancel_descriptor{-1};
inline std::atomic<unsigned> cli_signal_users{0};
static_assert(std::atomic<int>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free);
inline void request_cli_cancel(int) noexcept {
 const int saved_errno = errno;
 cli_signal_users.fetch_add(1, std::memory_order_seq_cst);
 const int descriptor = cli_cancel_descriptor.load(std::memory_order_seq_cst);
 if (descriptor >= 0) {
  const std::uint64_t requested = 1;
  while (::write(descriptor, &requested, sizeof(requested)) < 0 && errno == EINTR) {}
 }
 cli_signal_users.fetch_sub(1, std::memory_order_seq_cst);
 errno = saved_errno;
}
class CliSignalScope final {
public:
 explicit CliSignalScope(int cancellation = -1)
     : descriptor_(cancellation < 0 ? ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK) : mmltk::common::concurrency::detail::duplicate_cancellation_descriptor(cancellation, "CLI acquisition")) {
  if (descriptor_.get() < 0) throw std::system_error(errno, std::generic_category(), "cannot create CLI operation signal event");
  int unused = -1;
  if (!cli_cancel_descriptor.compare_exchange_strong(unused, descriptor_.get())) throw std::logic_error("CLI operation signal owner already exists");
  struct sigaction action{};
  action.sa_handler = &request_cli_cancel;
  ::sigemptyset(&action.sa_mask);
  if (::sigaction(SIGINT, &action, &previous_interrupt_) != 0) {
   const int failure = errno;
   retire_descriptor();
   throw std::system_error(failure, std::generic_category(), "cannot install CLI operation signal handler");
  }
  if (::sigaction(SIGTERM, &action, &previous_terminate_) != 0) {
   const int failure = errno;
   (void)::sigaction(SIGINT, &previous_interrupt_, nullptr);
   retire_descriptor();
   throw std::system_error(failure, std::generic_category(), "cannot install CLI operation signal handler");
  }
 }
 ~CliSignalScope() {
  if (observer_.joinable()) {
   observer_.request_stop();
   observer_.join();
  }
  (void)::sigaction(SIGTERM, &previous_terminate_, nullptr);
  (void)::sigaction(SIGINT, &previous_interrupt_, nullptr);
  retire_descriptor();
 }
 [[nodiscard]] std::stop_token token() {
  if (!observer_.joinable())
   observer_ = std::jthread([this](std::stop_token done) {
    std::stop_callback wake(done, [] { request_cli_cancel(0); });
    pollfd event{descriptor(), POLLIN, 0};
    while (::poll(&event, 1, -1) < 0 && errno == EINTR) {}
    if (!done.stop_requested()) operation_.request_stop();
   });
  return operation_.get_token();
 }
 [[nodiscard]] bool cancelled() const noexcept { return mmltk::common::concurrency::detail::cancellation_descriptor_requested(descriptor_.get()); }
 [[nodiscard]] int descriptor() const noexcept { return descriptor_.get(); }
 CliSignalScope(const CliSignalScope&) = delete;
 CliSignalScope& operator=(const CliSignalScope&) = delete;

private:
 void retire_descriptor() noexcept {
  cli_cancel_descriptor.store(-1, std::memory_order_seq_cst);
  while (cli_signal_users.load(std::memory_order_seq_cst)) std::this_thread::yield();
 }
 mmltk::common::io::ScopedFd descriptor_;
 std::stop_source operation_;
 std::jthread observer_;
 struct sigaction previous_interrupt_{};
 struct sigaction previous_terminate_{};
};
}  // namespace mmltk::entrypoints::cli
