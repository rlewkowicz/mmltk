#include "frameworks/process/subprocess_utils.h"
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace {
namespace process = mmltk::frameworks::process;
static_assert(!std::is_copy_constructible_v<process::CapturedChildProcess>);
static_assert(!std::is_copy_assignable_v<process::CapturedChildProcess>);
static_assert(std::is_nothrow_move_constructible_v<process::CapturedChildProcess>);
static_assert(std::is_nothrow_move_assignable_v<process::CapturedChildProcess>);

[[nodiscard]] bool write_exact(const int fd, const std::string_view payload) {
  return ::write(fd, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size());
}

[[noreturn]] void exit_after_writing_stdout(const std::string_view payload) {
  std::_Exit(write_exact(STDOUT_FILENO, payload) ? 0 : 127);
}

TEST_CASE("child_setup_failure_round_trips", "[frameworks][process]") {
  std::array<int, 2> pipe_fds{-1, -1};
  REQUIRE(::pipe2(pipe_fds.data(), O_CLOEXEC) == 0);
  const process::ChildSetupFailure expected{process::ChildSetupStage::Exec, ENOENT};
  REQUIRE(::write(pipe_fds[1], &expected, sizeof(expected)) ==
          static_cast<ssize_t>(sizeof(expected)));
  ::close(std::exchange(pipe_fds[1], -1));
  const auto failure = process::read_child_setup_failure(pipe_fds[0]);
  REQUIRE(failure.has_value());
  CHECK(failure->stage == process::ChildSetupStage::Exec);
  CHECK(failure->error_number == ENOENT);
  ::close(std::exchange(pipe_fds[0], -1));
}

TEST_CASE("captured_child_process_owns_descriptors_and_moves_exactly_once",
          "[frameworks][process]") {
  auto child = process::spawn_captured_child_process(
      "test child", [](const int output_fd, const int setup_fd) {
        process::prepare_captured_output_child(output_fd, setup_fd);
        exit_after_writing_stdout("spawned output\n");
      });
  REQUIRE(child.pid() > 0);
  REQUIRE(child.pidfd() >= 0);
  REQUIRE(child.stdout_fd() >= 0);
  REQUIRE(child.setup_error_fd() >= 0);
  process::CapturedChildProcess moved = std::move(child);
  CHECK(child.pid() < 0);
  CHECK(child.pidfd() < 0);
  CHECK(child.stdout_fd() < 0);
  CHECK(child.setup_error_fd() < 0);
  const pid_t pid = moved.pid();
  int status{};
  SECTION("transfer the PID to an external waiter") {
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    CHECK(moved.release_pid() == pid);
  }
  SECTION("wait through the owner") {
    status = moved.wait();
    REQUIRE(status >= 0);
  }
  CHECK(moved.pid() == -1);
  CHECK(process::wait_child_process(pid) == -1);
  CHECK(errno == ECHILD);
  std::array<char, 128U> output{};
  const ssize_t output_size = ::read(moved.stdout_fd(), output.data(), output.size());
  REQUIRE(output_size >= 0);
  const auto setup_failure = process::read_child_setup_failure(moved.setup_error_fd());
  moved.close();
  CHECK(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
  CHECK(std::string_view(output.data(), static_cast<std::size_t>(output_size)) ==
        "spawned output\n");
  CHECK_FALSE(setup_failure.has_value());
}

TEST_CASE("captured_child_runner_collects_output", "[frameworks][process]") {
  const auto result = process::run_captured_child_process(
      "test child",
      "failed to read test child output: ", [](const int output_fd, const int setup_fd) {
        process::prepare_captured_output_child(output_fd, setup_fd);
        exit_after_writing_stdout("captured output\n");
      });
  CHECK(result.output == "captured output\n");
  REQUIRE(WIFEXITED(result.status));
  CHECK(WEXITSTATUS(result.status) == 0);
  CHECK_FALSE(result.setup_failure.has_value());
}

TEST_CASE("captured children receive termination independently of the parent signal mask",
          "[frameworks][process]") {
  sigset_t blocked, previous;
  REQUIRE(::sigemptyset(&blocked) == 0);
  for (const int signal : {SIGINT, SIGTERM, SIGUSR1})
    REQUIRE(::sigaddset(&blocked, signal) == 0);
  REQUIRE(::pthread_sigmask(SIG_BLOCK, &blocked, &previous) == 0);

  struct RestoreMask final {
    sigset_t previous;

    ~RestoreMask() {
      if (::pthread_sigmask(SIG_SETMASK, &previous, nullptr) != 0)
        std::terminate();
    }
  } restore{previous};

  const auto result = process::run_captured_child_process(
      "signal child", "signal child output: ", process::captured_exec([](int) noexcept {
        sigset_t current;
        if (::sigprocmask(SIG_SETMASK, nullptr, &current) != 0 ||
            ::sigismember(&current, SIGINT) != 0 || ::sigismember(&current, SIGTERM) != 0 ||
            ::sigismember(&current, SIGUSR1) != 1)
          std::_Exit(126);
        ::execl("/bin/sh", "sh", "-c", "kill -TERM $$", static_cast<char*>(nullptr));
      }),
      {}, std::chrono::seconds(5));
  CHECK_FALSE(result.setup_failure);
  REQUIRE(WIFSIGNALED(result.status));
  CHECK(WTERMSIG(result.status) == SIGTERM);
  const auto signalled = process::decode_child_exit(result.status);
  CHECK(signalled.signal == SIGTERM);
  CHECK(signalled.code == 143);
  sigset_t current;
  REQUIRE(::pthread_sigmask(SIG_SETMASK, nullptr, &current) == 0);
  for (const int signal : {SIGINT, SIGTERM, SIGUSR1})
    CHECK(::sigismember(&current, signal) == 1);
}

TEST_CASE("captured_child_runner_reports_setup_failure", "[frameworks][process]") {
  const process::ArgvBuffer command({"/proc/self/missing-program"});
  const auto result = process::run_captured_child_process(
      "test child", "failed to read test child output: ", process::captured_exec([&](int) noexcept {
        ::execv(command.program(), command.data());
      }));
  CHECK(result.output.empty());
  REQUIRE(WIFEXITED(result.status));
  CHECK(WEXITSTATUS(result.status) == 127);
  REQUIRE(result.setup_failure.has_value());
  CHECK(result.setup_failure->stage == process::ChildSetupStage::Exec);
  CHECK(result.setup_failure->error_number == ENOENT);
}

TEST_CASE("Captured exec preserves mixed output and an ordinary numeric signal code",
          "[frameworks][process]") {
  const process::ArgvBuffer command(
      {"/bin/sh", "-c", "printf 'first\\n'; printf 'second\\n' >&2; exit 143"});
  const auto result = process::run_captured_child_process(
      "mixed", "read mixed: ", process::captured_exec([&](int) noexcept {
        ::execv(command.program(), command.data());
      }));
  REQUIRE_FALSE(result.setup_failure);
  CHECK(result.output == "first\nsecond\n");
  const auto terminal = process::decode_child_exit(result.status);
  CHECK(terminal.status == result.status);
  CHECK(terminal.signal == 0);
  CHECK(terminal.code == 143);
}

TEST_CASE("Captured registration failure settles the direct child before unwinding",
          "[frameworks][process]") {
  int pid = -1;
  const auto started = [&](int child) {
    pid = child;
    throw std::logic_error("registration failed");
  };
  CHECK_THROWS_AS(process::run_captured_child_process(
                      "registration", "read: ",
                      [](int, int) noexcept {
                        for (;;)
                          ::pause();
                      },
                      {}, {}, -1, true, 128, started),
                  std::logic_error);
  REQUIRE(pid > 0);
  CHECK(::waitpid(pid, nullptr, WNOHANG) == -1);
  CHECK(errno == ECHILD);
}

TEST_CASE("Captured exec reports the first descriptor setup failure", "[frameworks][process]") {
  const auto result = process::run_captured_child_process(
      "descriptor", "read descriptor: ", process::captured_exec([](int setup) noexcept {
        process::require_child_setup_step(::fcntl(-1, F_SETFD, 0) == 0, setup,
                                          process::ChildSetupStage::PreserveDescriptor);
      }));
  REQUIRE(result.setup_failure);
  CHECK(result.setup_failure->stage == process::ChildSetupStage::PreserveDescriptor);
  CHECK(result.setup_failure->error_number == EBADF);
  CHECK(process::decode_child_exit(result.status).code == 127);
}

TEST_CASE("captured_child_runner_enforces_output_bound", "[frameworks][process]") {
  CHECK_THROWS_AS(process::run_captured_child_process(
                      "test child", "failed to read test child output: ",
                      [](const int output_fd, const int setup_fd) {
                        process::prepare_captured_output_child(output_fd, setup_fd);
                        exit_after_writing_stdout("too much output");
                      },
                      {}, std::chrono::milliseconds{0}, -1, false, 4U),
                  std::runtime_error);
}

TEST_CASE("captured child timeout retains diagnostics and reaps its child",
          "[frameworks][process]") {
  try {
    static_cast<void>(process::run_captured_child_process(
        "waiting child", "failed to read waiting child output: ",
        [](const int output_fd, const int setup_fd) {
          process::prepare_captured_output_child(output_fd, setup_fd);
          if (!write_exact(STDERR_FILENO, "waiting for peer\n"))
            std::_Exit(127);
          for (;;)
            ::pause();
        },
        {}, std::chrono::seconds(1)));
    FAIL("waiting child escaped its deadline");
  } catch (const process::CapturedChildAborted& error) {
    CHECK(error.reason() == process::CapturedChildAbortReason::TimedOut);
    CHECK(std::string_view(error.what()).find("waiting for peer") != std::string_view::npos);
  }
  int status = 0;
  CHECK(::waitpid(-1, &status, WNOHANG) == -1);
  CHECK(errno == ECHILD);
}
}  // namespace
