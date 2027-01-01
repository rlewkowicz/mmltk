#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <functional>
#include <future>
#include "test_support/async/async_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include <csignal>
#include <string>
#include <string_view>
#include <utility>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>
#include "common/io/scoped_fd.h"
#include "controller/services/diagnostics/diagnostics_client.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "controller/services/firefox/firefox_process_owner.h"

namespace mmltk::test {
class FirefoxProcessOwnerTestAccess final {
public:
  static void PreferRetainedPidWait(
      mmltk::controller::services::FirefoxProcessOwner& owner) noexcept {
    owner.prefer_retained_pid_wait_for_test();
  }
};
}  // namespace mmltk::test

namespace {
namespace services = mmltk::controller::services;
using mmltk::common::io::ScopedFd;

void await_child_readiness(const int descriptor) {
  pollfd readiness{.fd = descriptor, .events = POLLIN, .revents = 0};
  int ready = -1;
  do {
    ready = ::poll(&readiness, 1U, 5'000);
  } while (ready < 0 && errno == EINTR);
  REQUIRE(ready == 1);
  REQUIRE((readiness.revents & POLLIN) != 0);
  std::uint64_t fact = 0U;
  ssize_t received = -1;
  do {
    received = ::read(descriptor, &fact, sizeof(fact));
  } while (received < 0 && errno == EINTR);
  REQUIRE(received == static_cast<ssize_t>(sizeof(fact)));
  REQUIRE(fact == 1U);
}

struct ChildReadiness final {
  ScopedFd reader;
  ScopedFd writer;

  ChildReadiness() {
    std::array<int, 2> descriptors{};
    REQUIRE(::pipe(descriptors.data()) == 0);
    reader.reset(descriptors[0]);
    writer.reset(descriptors[1]);
  }

  void wait() {
    writer.reset();
    await_child_readiness(reader.get());
  }
};

struct FirefoxObservations final {
  pid_t process_group = -1;
  services::FirefoxProcessLifecycle terminal{};
  std::size_t terminal_count = 0U;
  services::FirefoxPhysicalObservationKind kind{};
  services::FirefoxProcessOwner* owner = nullptr;
  bool matches_owner = false;
  bool accept_install = true;
  std::size_t installations = 0U;
  std::function<bool()> restart;

  static bool Install(void* context, pid_t process_group) noexcept {
    static_cast<FirefoxObservations*>(context)->process_group = process_group;
    ++static_cast<FirefoxObservations*>(context)->installations;
    return process_group > 0 && static_cast<FirefoxObservations*>(context)->accept_install;
  }

  static bool PrepareRestart(void* context) noexcept {
    return static_cast<FirefoxObservations*>(context)->restart();
  }

  static void Publish(void* context,
                      const services::FirefoxPhysicalObservation observation) noexcept {
    auto& observations = *static_cast<FirefoxObservations*>(context);
    observations.terminal = observation.process;
    observations.kind = observation.kind;
    if (observations.owner)
      observations.matches_owner = observations.owner->lifecycle() == observation.process;
    ++observations.terminal_count;
  }

  [[nodiscard]] services::FirefoxProcessObservationTarget target() noexcept {
    return {
      .context = this,
      .install_process_group = &Install,
      .submit_observation = &Publish,
      .prepare_restart = restart ? &PrepareRestart : nullptr,
    };
  }
};

class ProcessDiagnostics final {
public:
  explicit ProcessDiagnostics(const bool enabled)
      : enabled_(enabled),
        diagnostics_(enabled ? open_trace() : ScopedFd{},
                     services::DiagnosticsExecutionPolicy::CallerDriven),
        runtime_(diagnostics_.producer()) {}

  [[nodiscard]] services::RuntimeDiagnosticTarget target() noexcept { return runtime_.target(); }

  void check(const FirefoxObservations& observations,
             const std::initializer_list<std::string_view> events) {
    diagnostics_.close();
    if (!enabled_) {
      CHECK(diagnostics_.counters().accepted == 0U);
      CHECK_FALSE(std::filesystem::exists(path_));
      return;
    }
    REQUIRE(observations.process_group > 0);
    REQUIRE(observations.terminal_count == 1U);
    CHECK(diagnostics_.counters().accepted == events.size() + 1U);
    std::ifstream input{path_};
    std::string line;
    const auto check_event = [&](const std::string_view event, const int value) {
      const auto record = mmltk::testsupport::read_json_line(input);
      CHECK(record["owner"] == "firefox_process");
      CHECK(record["sequence"] == observations.process_group);
      CHECK(record["event"] == event);
      CHECK(record["value"] == value);
    };
    for (const auto event : events)
      check_event(event, 0);
    const auto terminal = observations.terminal.terminal;
    REQUIRE((terminal == services::FirefoxProcessTerminal::Exited ||
             terminal == services::FirefoxProcessTerminal::Signaled));
    check_event(
        terminal == services::FirefoxProcessTerminal::Exited ? "child.exited" : "child.signaled",
        observations.terminal.status);
    CHECK_FALSE(static_cast<bool>(std::getline(input, line)));
  }

private:
  [[nodiscard]] ScopedFd open_trace() const {
    ScopedFd descriptor{::open(path_.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR)};
    REQUIRE(descriptor.get() >= 0);
    return descriptor;
  }

  mmltk::testsupport::ScopedTempDir temporary_{"mmltk-process-diagnostics"};
  const std::filesystem::path path_ = temporary_ / "trace.jsonl";
  const bool enabled_;
  services::DiagnosticsClient diagnostics_;
  services::RuntimeDiagnostics runtime_;
};

[[nodiscard]] services::FirefoxProcessOwner make_firefox_owner(
    FirefoxObservations& observations, std::string page_url,
    services::RuntimeDiagnosticTarget diagnostics = {}) {
  return services::FirefoxProcessOwner{
    std::filesystem::path{"/tmp/mmltk-test-import.sock"},
    {
      .executable = MMLTK_BROWSER_RUNTIME_CHILD_FIXTURE,
      .page_url = std::move(page_url),
    },
    observations.target(),
    std::move(diagnostics),
  };
}

TEST_CASE("Firefox process owner reaps a normal pidfd terminal") {
  REQUIRE(services::block_browser_runtime_signals());
  mmltk::testsupport::ScopedEnvironmentVariable inherited_origin{"MMLTK_APPLICATION_ORIGIN",
                                                                 "http://127.0.0.1:1"};
  ProcessDiagnostics diagnostics{GENERATE(false, true)};
  FirefoxObservations observations;
  auto owner =
      make_firefox_owner(observations, "http://127.0.0.1:43210/normal-exit", diagnostics.target());
  observations.owner = &owner;
  REQUIRE(owner.start() == services::FirefoxProcessStartResult::ChildInstalled);
  owner.wait();
  CHECK(observations.matches_owner);
  CHECK(observations.kind == services::FirefoxPhysicalObservationKind::ProcessTerminal);
  CHECK(observations.process_group > 0);
  CHECK(owner.lifecycle().terminal == services::FirefoxProcessTerminal::Exited);
  CHECK(owner.lifecycle().status == 0);
  CHECK(owner.lifecycle().error_code == 0);
  diagnostics.check(observations, {"child.spawned"});
}

TEST_CASE("Firefox recovery refuses unsafe replacement and honors a stop during preparation",
          "[gui][services][firefox][lifecycle]") {
  REQUIRE(services::block_browser_runtime_signals());
  const bool refuse_replacement = GENERATE(false, true);
  FirefoxObservations observations;
  std::promise<void> preparing, release;
  auto prepared = preparing.get_future();
  const auto released = release.get_future().share();
  observations.restart = [&] {
    preparing.set_value();
    released.wait();
    return !refuse_replacement;
  };
  auto owner = make_firefox_owner(observations, "segfault");
  mmltk::testsupport::ScopedTestCleanup unblock{
    [&] { mmltk::testsupport::release_test_promise(release); }};
  REQUIRE(owner.start() == services::FirefoxProcessStartResult::ChildInstalled);
  mmltk::testsupport::await_test_future(prepared, "Firefox restart preparation",
                                        std::chrono::seconds{2});
  if (!refuse_replacement)
    owner.request_stop();
  mmltk::testsupport::release_test_promise(release);
  owner.wait();
  CHECK(observations.installations == 1U);
  CHECK(observations.terminal_count == 1U);
  CHECK(owner.lifecycle().terminal == services::FirefoxProcessTerminal::Signaled);
  CHECK(owner.lifecycle().status == 128 + SIGSEGV);
  CHECK(owner.lifecycle().stop_requested == !refuse_replacement);
}

TEST_CASE("Firefox process owner stops and joins through its eventfd") {
  // CLEANUP-IGNORE: Signal admission, shared owner factory and diagnostics precede distinct eventfd and retained-PID settlement paths.
  REQUIRE(services::block_browser_runtime_signals());
  ProcessDiagnostics diagnostics{GENERATE(false, true)};
  FirefoxObservations observations;
  auto owner = make_firefox_owner(observations, "term-ack", diagnostics.target());
  REQUIRE(owner.start() == services::FirefoxProcessStartResult::ChildInstalled);
  owner.request_stop();
  owner.wait();
  CHECK(owner.lifecycle().settled());
  CHECK(owner.lifecycle().stop_requested);
  diagnostics.check(observations, {"child.spawned", "stop.term_selected"});
}

TEST_CASE("Desktop signal admission preserves unrelated blocked signals in the Firefox child") {
  sigset_t inherited{}, previous{};
  REQUIRE(::sigemptyset(&inherited) == 0);
  REQUIRE(::sigaddset(&inherited, SIGUSR1) == 0);
  REQUIRE(::pthread_sigmask(SIG_BLOCK, &inherited, &previous) == 0);
  const mmltk::testsupport::ScopedTestCleanup restore{
    [&] { (void)::pthread_sigmask(SIG_SETMASK, &previous, nullptr); }};
  sigset_t requested{};
  REQUIRE(services::browser_runtime_signal_set(requested));
  for (int signal = 1; signal < NSIG; ++signal)
    CHECK(::sigismember(&requested, signal) ==
          static_cast<int>(signal == SIGINT || signal == SIGTERM));
  REQUIRE(services::block_browser_runtime_signals());
  sigset_t current{};
  REQUIRE(::pthread_sigmask(SIG_SETMASK, nullptr, &current) == 0);
  for (int signal : {SIGINT, SIGTERM, SIGUSR1})
    CHECK(::sigismember(&current, signal) == 1);
  ChildReadiness readiness;
  FirefoxObservations observations;
  auto owner =
      make_firefox_owner(observations, "term-handler:" + std::to_string(readiness.writer.get()));
  REQUIRE(owner.start() == services::FirefoxProcessStartResult::ChildInstalled);
  readiness.wait();
  std::ifstream status("/proc/" + std::to_string(observations.process_group) + "/status");
  std::string line;
  while (std::getline(status, line) && !line.starts_with("SigBlk:")) {
  }
  REQUIRE(line.starts_with("SigBlk:"));
  const auto blocked = std::stoull(line.substr(7), nullptr, 16);
  CHECK((blocked & (1ULL << (SIGUSR1 - 1))) != 0);
  for (int signal : {SIGINT, SIGTERM})
    CHECK((blocked & (1ULL << (signal - 1))) == 0);
  owner.request_stop();
  owner.wait();
  CHECK(owner.lifecycle().status == 0);
  CHECK(observations.terminal_count == 1U);
}

TEST_CASE("Firefox process owner escalates one expired stop deadline") {
  REQUIRE(services::block_browser_runtime_signals());
  ProcessDiagnostics diagnostics{GENERATE(false, true)};
  ChildReadiness readiness;
  FirefoxObservations observations;
  services::FirefoxProcessOwner owner{
    std::filesystem::path{"/tmp/mmltk-test-import.sock"},
    {
      .executable = MMLTK_BROWSER_RUNTIME_CHILD_FIXTURE,
      .page_url = "term-refuse:" + std::to_string(readiness.writer.get()),
      .stop_grace = std::chrono::milliseconds{10},
    },
    observations.target(),
    diagnostics.target(),
  };
  REQUIRE(owner.start() == services::FirefoxProcessStartResult::ChildInstalled);
  readiness.wait();
  owner.request_stop();
  owner.wait();
  CHECK(owner.lifecycle().settled());
  CHECK(owner.lifecycle().kill_selected);
  CHECK(observations.terminal_count == 1U);
  CHECK(owner.lifecycle().terminal == services::FirefoxProcessTerminal::Signaled);
  CHECK(owner.lifecycle().status == 128 + SIGKILL);
  diagnostics.check(observations, {"child.spawned", "stop.term_selected", "stop.kill_selected"});
}

TEST_CASE("Firefox process owner settles a rejected child installation") {
  REQUIRE(services::block_browser_runtime_signals());
  FirefoxObservations observations;
  observations.accept_install = false;
  auto owner = make_firefox_owner(observations, "term-refuse");
  observations.owner = &owner;
  CHECK(owner.start() == services::FirefoxProcessStartResult::Terminal);
  owner.wait();
  CHECK(observations.process_group > 0);
  CHECK(observations.terminal_count == 1U);
  CHECK(owner.lifecycle().settled());
  CHECK(observations.matches_owner);
  CHECK(observations.kind == services::FirefoxPhysicalObservationKind::InfrastructureFailure);
  CHECK(observations.terminal.status != 0);
  errno = 0;
  CHECK(::kill(observations.process_group, 0) == -1);
  CHECK(errno == ESRCH);
}

TEST_CASE("Firefox process custody settles through its retained PID") {
  // CLEANUP-IGNORE: Signal admission, shared owner factory and diagnostics precede distinct eventfd and retained-PID settlement paths.
  REQUIRE(services::block_browser_runtime_signals());
  ProcessDiagnostics diagnostics{GENERATE(false, true)};
  FirefoxObservations observations;
  auto owner = make_firefox_owner(observations, "term-ack", diagnostics.target());
  REQUIRE(owner.start() == services::FirefoxProcessStartResult::ChildInstalled);
  mmltk::test::FirefoxProcessOwnerTestAccess::PreferRetainedPidWait(owner);
  owner.request_stop();
  owner.wait();
  CHECK(owner.lifecycle().settled());
  CHECK(observations.terminal_count == 1U);
  diagnostics.check(observations, {"child.spawned", "stop.term_selected"});
}
}  // namespace

TEST_CASE("browser runtime exit policy classifies every owned Firefox terminal",
          "[gui][services][firefox][lifecycle]") {
  using services::FirefoxProcessLifecycle;
  using services::FirefoxProcessTerminal;

  struct ExitCase final {
    FirefoxProcessLifecycle lifecycle;
    int healthy;
    int unhealthy;
  };

  const std::array cases{
    ExitCase{{.terminal = FirefoxProcessTerminal::Exited, .status = 0}, 0, 1},
    ExitCase{
      {.terminal = FirefoxProcessTerminal::Exited, .status = 0, .stop_requested = true}, 0, 1},
    ExitCase{{.terminal = FirefoxProcessTerminal::Exited, .status = 23}, 23, 23},
    ExitCase{{.terminal = FirefoxProcessTerminal::Exited, .status = 143, .stop_requested = true},
             143,
             143},
    ExitCase{
      {.terminal = FirefoxProcessTerminal::Exited, .status = 17, .stop_requested = true}, 17, 17},
    ExitCase{{.terminal = FirefoxProcessTerminal::Signaled, .status = 128 + SIGTERM},
             128 + SIGTERM,
             128 + SIGTERM},
    ExitCase{{.terminal = FirefoxProcessTerminal::Signaled,
              .status = 128 + SIGTERM,
              .stop_requested = true},
             0,
             128 + SIGTERM},
    ExitCase{{.terminal = FirefoxProcessTerminal::Signaled,
              .status = 128 + SIGTERM,
              .stop_requested = true,
              .kill_selected = true},
             128 + SIGTERM,
             128 + SIGTERM},
    ExitCase{{.terminal = FirefoxProcessTerminal::Signaled,
              .status = 128 + SIGKILL,
              .stop_requested = true,
              .kill_selected = true},
             128 + SIGKILL,
             128 + SIGKILL},
    ExitCase{{.terminal = FirefoxProcessTerminal::StartupFailed, .status = ENOENT}, ENOENT, ENOENT},
    ExitCase{{.terminal = FirefoxProcessTerminal::StartupFailed, .status = 1}, 1, 1},
    ExitCase{
      {.terminal = FirefoxProcessTerminal::StartupFailed, .status = 1, .error_code = EACCES}, 1, 1},
  };
  for (const auto& value : cases) {
    CAPTURE(value.lifecycle.status, value.lifecycle.stop_requested, value.lifecycle.kill_selected,
            value.lifecycle.error_code);
    CHECK(services::browser_runtime_exit_status(value.lifecycle, true) == value.healthy);
    CHECK(services::browser_runtime_exit_status(value.lifecycle, false) == value.unhealthy);
  }
}

TEST_CASE("Firefox startup cause is retained separately from its mapped status") {
  REQUIRE(services::block_browser_runtime_signals());
  for (const bool refused_log : {false, true}) {
    mmltk::testsupport::ScopedTempDir root{"mmltk-firefox-startup-error"};
    const auto non_executable = root / "firefox";
    mmltk::testsupport::write_text_file(
        non_executable, "fixture without execute permission\n",
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    FirefoxObservations observations;
    services::FirefoxProcessOwner owner{
      "/tmp/mmltk-test-import.sock",
      {.executable = refused_log ? std::filesystem::path{MMLTK_BROWSER_RUNTIME_CHILD_FIXTURE}
                                 : non_executable,
       .page_url = "normal-exit",
       .log_file = refused_log ? root.path() : std::filesystem::path{}},
      observations.target()};
    CHECK(owner.start() == services::FirefoxProcessStartResult::Terminal);
    owner.wait();
    const auto lifecycle = owner.lifecycle();
    CHECK(lifecycle.terminal == services::FirefoxProcessTerminal::StartupFailed);
    CHECK(lifecycle.status == 1);
    CHECK(lifecycle.error_code == (refused_log ? EISDIR : EACCES));
    CHECK(observations.kind == services::FirefoxPhysicalObservationKind::ProcessTerminal);
    CHECK(observations.terminal == lifecycle);
    CHECK(observations.terminal_count == 1U);
    CHECK(services::browser_runtime_exit_status(lifecycle, true) == 1);
    CHECK(services::browser_runtime_exit_status(lifecycle, false) == 1);
  }
}
