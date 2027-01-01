#include <poll.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/process/linux_process_test_utils.hpp"
#include "common/io/file_memory.h"
#include "common/io/scoped_fd.h"
#include "toolkit/xre/MinimalFaultRecord.h"

namespace {
using mmltk::common::io::FileHandle;
using mmltk::common::io::ScopedFd;
using mmltk::testsupport::arm_timerfd;
using mmltk::testsupport::consume_timerfd;
using mmltk::testsupport::reap_pidfd;
using mmltk::testsupport::ScopedTempDir;
constexpr auto kEntryDeadline = std::chrono::seconds{10};
constexpr auto kForcedReapDeadline = std::chrono::seconds{1};
enum class EntryTerminal : std::uint8_t {
  Reaped,
  DeadlineExpired,
  ReapDeadlineExpired,
  WaitFailed,
};

struct EntryResult final {
  EntryTerminal terminal = EntryTerminal::WaitFailed;
  int status = -1;

  [[nodiscard]] bool exited() const noexcept {
    return terminal == EntryTerminal::Reaped && WIFEXITED(status);
  }

  [[nodiscard]] int exit_code() const noexcept { return exited() ? WEXITSTATUS(status) : -1; }
};

class TemporaryFirefoxLog final {
public:
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  [[nodiscard]] const std::filesystem::path& directory() const noexcept {
    return directory_.path();
  }

private:
  ScopedTempDir directory_{"mmltk-browser-runtime-entry"};
  std::filesystem::path path_ = directory_ / "firefox.log";
};

[[nodiscard]] EntryResult reap_entry(const int pidfd, const pid_t child) noexcept {
  const auto terminal = reap_pidfd(pidfd, child);
  if (!terminal.reaped)
    return {.terminal = EntryTerminal::WaitFailed};
  return {.terminal = EntryTerminal::Reaped, .status = terminal.status};
}

void terminate_and_reap(const pid_t child, const int pidfd) noexcept {
  if (pidfd < 0 ||
      (::syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, nullptr, 0U) != 0 && errno != ESRCH)) {
    static_cast<void>(::kill(child, SIGKILL));
  }
  int status = 0;
  while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
  }
}

[[nodiscard]] EntryResult run_entry(
    const std::filesystem::path& executable, const std::filesystem::path& firefox_log,
    const std::filesystem::path& working_directory, const std::filesystem::path& firefox_root,
    const int tracing = 0, const bool integration = false, const char* mode = "healthy",
    const char* logging_level = nullptr, const char* studio_values = nullptr) {
  const std::string executable_path = executable.string();
  const std::string diagnostics_path = (working_directory / "trace.jsonl").string();
  std::array<int, 2U> control{-1, -1};
  if (integration && ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, control.data()) != 0)
    throw std::runtime_error("cannot create entry integration control socket");
  ScopedFd control_child{control[0]};
  ScopedFd control_parent{control[1]};
  const std::string control_text = std::to_string(control_child.get());
  const auto native_output = working_directory / "native-output.txt";
  const pid_t child = ::fork();
  if (child < 0) {
    throw std::runtime_error(std::string{"failed to fork browser entry fixture: "} +
                             std::strerror(errno));
  }
  if (child == 0) {
    control_parent.reset();
    ScopedFd output{::open(native_output.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
    if (output.get() < 0 || ::dup2(output.get(), STDOUT_FILENO) < 0 ||
        ::dup2(output.get(), STDERR_FILENO) < 0 || ::unsetenv("MMLTK_LOG_LEVEL") != 0 ||
        ::unsetenv("MMLTK_LOG_FILE") != 0 || ::unsetenv("MMLTK_LOG_DIR") != 0 ||
        ::setenv("MMLTK_RUN_WORKSPACE_WAYLAND_INTEGRATION", integration ? "1" : "0", 1) != 0)
      std::_Exit(126);
    if (::setenv("MMLTK_ENTRY_FIXTURE_MODE", mode, 1) != 0 ||
        (logging_level != nullptr && ::setenv("MMLTK_LOG_LEVEL", logging_level, 1) != 0))
      std::_Exit(126);
    if ((studio_values ? ::setenv("MMLTK_STUDIO_VALUES", studio_values, 1)
                       : ::unsetenv("MMLTK_STUDIO_VALUES")) != 0)
      std::_Exit(126);
    if (integration &&
        (::fcntl(control_child.get(), F_SETFD, 0) != 0 ||
         ::setenv("MMLTK_RUN_WORKSPACE_WAYLAND_EXPLORE_CONTROL_FD", control_text.c_str(), 1) != 0 ||
         ::setenv("MMLTK_RUN_WORKSPACE_WAYLAND_DATASET_SOURCE", working_directory.c_str(), 1) !=
             0 ||
         ::setenv("MMLTK_RUN_WORKSPACE_WAYLAND_COMPILED_DIRECTORY", working_directory.c_str(), 1) !=
             0 ||
         ::setenv("MMLTK_RUN_WORKSPACE_WAYLAND_RESOLUTION", "512", 1) != 0))
      std::_Exit(126);
    if (::chdir(working_directory.c_str()) != 0)
      std::_Exit(126);
    if ((tracing == 0 ? ::unsetenv("MMLTK_GUI_TRACE_FILE")
                      : ::setenv("MMLTK_GUI_TRACE_FILE", diagnostics_path.c_str(), 1)) != 0 ||
        ::setenv("MMLTK_GUI_PIXEL_TRACE", tracing == 2 ? "1" : "0", 1) != 0)
      std::_Exit(126);
    if (firefox_log.empty()) {
      static_cast<void>(::unsetenv("MMLTK_FIREFOX_LOG_FILE"));
    } else if (::setenv("MMLTK_FIREFOX_LOG_FILE", firefox_log.c_str(), 1) != 0) {
      std::_Exit(126);
    }
    if (::setenv("MMLTK_BROWSER_APP_ASSET_ROOT_OVERRIDE", MMLTK_BROWSER_RUNTIME_ENTRY_ASSET_ROOT,
                 1) != 0 ||
        ::setenv("MMLTK_FIREFOX_RUNTIME_ROOT_OVERRIDE", firefox_root.c_str(), 1) != 0) {
      std::_Exit(126);
    }
    if (std::string_view{mode} == "invalid-assets")
      static_cast<void>(
          ::setenv("MMLTK_BROWSER_APP_ASSET_ROOT_OVERRIDE", "/nonexistent/mmltk-assets", 1));
    if (std::string_view{mode} == "invalid-option")
      ::execl(executable_path.c_str(), executable_path.c_str(), "--unknown-option", nullptr);
    else
      ::execl(executable_path.c_str(), executable_path.c_str(), nullptr);
    std::_Exit(127);
  }
  control_child.reset();
  int cleanup_pidfd = -1;
  try {
    ScopedFd pidfd{static_cast<int>(::syscall(SYS_pidfd_open, child, 0U))};
    cleanup_pidfd = pidfd.get();
    if (pidfd.get() < 0) {
      throw std::runtime_error(std::string{"failed to open browser entry pidfd: "} +
                               std::strerror(errno));
    }
    ScopedFd deadline{::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC)};
    if (deadline.get() < 0) {
      throw std::runtime_error(std::string{"failed to create browser entry deadline: "} +
                               std::strerror(errno));
    }
    arm_timerfd(deadline.get(),
                std::chrono::duration_cast<std::chrono::nanoseconds>(kEntryDeadline),
                "browser entry deadline");
    bool forced_stop_selected = false;
    // Each turn blocks for one kernel terminal or deadline event; this never
    // samples child state or relies on a sleep-based retry interval.
    for (;;) {
      pollfd descriptors[] = {
        {.fd = pidfd.get(), .events = POLLIN, .revents = 0},
        {.fd = deadline.get(), .events = POLLIN, .revents = 0},
      };
      int ready = -1;
      do {
        ready = ::poll(descriptors, 2U, -1);
      } while (ready < 0 && errno == EINTR);
      if (ready < 0) {
        throw std::runtime_error(std::string{"failed to await browser entry terminal: "} +
                                 std::strerror(errno));
      }
      if ((descriptors[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        const EntryResult reaped = reap_entry(pidfd.get(), child);
        if (reaped.terminal != EntryTerminal::Reaped) {
          terminate_and_reap(child, pidfd.get());
        }
        return reaped;
      }
      if ((descriptors[1].revents & (POLLIN | POLLHUP | POLLERR)) == 0 ||
          !consume_timerfd(deadline.get())) {
        continue;
      }
      if (forced_stop_selected) {
        const EntryResult reaped = reap_entry(pidfd.get(), child);
        if (reaped.terminal == EntryTerminal::Reaped) {
          return {.terminal = EntryTerminal::DeadlineExpired, .status = reaped.status};
        }
        terminate_and_reap(child, pidfd.get());
        return {.terminal = EntryTerminal::ReapDeadlineExpired};
      }
      static_cast<void>(::syscall(SYS_pidfd_send_signal, pidfd.get(), SIGKILL, nullptr, 0U));
      forced_stop_selected = true;
      arm_timerfd(deadline.get(),
                  std::chrono::duration_cast<std::chrono::nanoseconds>(kForcedReapDeadline),
                  "browser forced-reap deadline");
    }
  } catch (...) {
    terminate_and_reap(child, cleanup_pidfd);
    throw;
  }
}

[[nodiscard]] std::string native_output(const std::filesystem::path& directory) {
  return mmltk::testsupport::read_text_file(directory / "native-output.txt");
}

void check_no_routine_logs(const std::filesystem::path& directory) {
  CHECK_FALSE(std::filesystem::exists(directory / "trace.jsonl"));
  CHECK_FALSE(std::filesystem::exists(directory / ".mmltk-data" / "logs"));
}

void check_fatal_output(const std::filesystem::path& directory, const std::string_view expected) {
  const auto text = native_output(directory);
  CHECK(text.starts_with("fatal: "));
  CHECK(text.contains(expected));
  CHECK(text.size() <= 1024U);
  CHECK(text.find("fatal: ", 1U) == std::string::npos);
}

TEST_CASE("browser runtime entry redirects Firefox logs and returns startup failures",
          "[gui][browser-runtime][entry]") {
  const std::filesystem::path entry{MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE};
  const std::filesystem::path healthy_firefox{MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT};
  const std::filesystem::path invalid_firefox{MMLTK_BROWSER_RUNTIME_ENTRY_INVALID_FIREFOX_ROOT};
  TemporaryFirefoxLog firefox_log;
  const EntryResult healthy =
      run_entry(entry, firefox_log.path(), firefox_log.directory(), healthy_firefox);
  REQUIRE(healthy.terminal == EntryTerminal::Reaped);
  REQUIRE(healthy.exited());
  CHECK(healthy.exit_code() == 0);
  CHECK(native_output(firefox_log.directory()).empty());
  const FileHandle log = FileHandle::open_readonly(firefox_log.path().string());
  std::string log_text(log.size(), '\0');
  if (!log_text.empty()) {
    log.pread_all(log_text.data(), log_text.size(), 0U);
  }
  CHECK(log_text.contains("mmltk fake Firefox stdout\n"));
  CHECK(log_text.contains("mmltk fake Firefox stderr\n"));
  for (const bool refuse_settings : {false, true}) {
    CAPTURE(refuse_settings);
    TemporaryFirefoxLog refusal;
    if (refuse_settings)
      std::filesystem::create_directories(refusal.directory() / ".mmltk-data" / "gui.json");
    const EntryResult refused = run_entry(entry, {}, refusal.directory(),
                                          refuse_settings ? healthy_firefox : invalid_firefox);
    REQUIRE(refused.terminal == EntryTerminal::Reaped);
    REQUIRE(refused.exited());
    CHECK(refused.exit_code() != 0);
    check_fatal_output(refusal.directory(), refuse_settings ? "exception" : "Firefox");
    if (!refuse_settings) {
      CHECK(refused.exit_code() == 1);
      CHECK_FALSE(native_output(refusal.directory()).contains("errno="));
      CHECK(native_output(refusal.directory()).contains("status=1"));
    }
  }
}

TEST_CASE("Firefox retains the instruction mapping beyond the general map prefix",
          "[gui][browser-runtime][entry]") {
  TemporaryFirefoxLog fixture;
  const std::string target = "80000000-80001000 r-xp 00020000 08:01 42 /opt/firefox/libxul.so";
  std::string maps;
  for (unsigned page = 1; page < 2048; ++page) {
    maps += std::format("{:x}-{:x} rw-s 00000000 00:01 1 /dev/dri/renderD128\n", page * 4096,
                        (page + 1) * 4096);
  }
  REQUIRE(maps.size() > 65536U);
  maps += target + '\n';
  mmltk::testsupport::write_text_file(fixture.path(), maps);
  const auto output = fixture.directory() / "record.json";
  for (const std::size_t prefix : {0U, 65536U}) {
    for (const std::uintptr_t address : {0x80000000U, 0x80000fffU, 0x80001000U}) {
      const auto input = FileHandle::open_readonly(fixture.path().string());
      const ScopedFd record{::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
      REQUIRE(record.get() >= 0);
      REQUIRE(mozilla::minimal_fault::WriteMapFooter(record.get(), input.get(), address, prefix));
      const auto footer = mmltk::testsupport::read_text_file(output);
      REQUIRE(footer.size() < 400U * 1024U);
      const auto fields = nlohmann::json::parse("{\"memory_map\":\"" + footer);
      CHECK(fields.at("memory_map") == maps.substr(0, prefix));
      if (prefix == 0)
        CHECK(footer.size() < 1024U);
      CHECK(fields.at("memory_map_complete") == false);
      if (address < 0x80001000U)
        CHECK(fields.at("instruction_mapping") == target);
      else
        CHECK(fields.at("instruction_mapping").is_null());
    }
  }
}

TEST_CASE(
    "desktop consumes Studio values before launching Firefox and keeps relaunches independent",
    "[gui][browser-runtime][entry][studio]") {
  TemporaryFirefoxLog output;
  const auto launch = [&](const char* values) {
    return run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, output.path(), output.directory(),
                     MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT, 0, false,
                     values ? "studio" : "healthy", nullptr, values);
  };
  const std::string oversized(65'538U, 'f');
  for (const char* value : {"", "0", "AA", "\"><script>", oversized.c_str()}) {
    REQUIRE(launch(value).exit_code() == 1);
    check_fatal_output(output.directory(), "MMLTK_STUDIO_VALUES");
    CHECK_FALSE(std::filesystem::exists(output.path()));
  }
  for (const char* values : std::array<const char*, 2>{"0012abcd", nullptr}) {
    const auto result = launch(values);
    INFO("Studio overrides active: " << (values != nullptr)
                                     << ", desktop output: " << native_output(output.directory()));
    REQUIRE(result.exit_code() == 0);
  }
  CHECK(native_output(output.directory()).empty());
  check_no_routine_logs(output.directory());
}

TEST_CASE("desktop pixel probes require explicit opt-in beyond lifecycle tracing",
          "[gui][browser-runtime][entry][pixel]") {
  for (int tracing = 0; tracing != 3; ++tracing) {
    TemporaryFirefoxLog output;
    const auto result =
        run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, output.path(), output.directory(),
                  MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT, tracing);
    REQUIRE(result.exited());
    REQUIRE(result.exit_code() == 0);
    const auto text = mmltk::testsupport::read_text_file(output.path());
    const std::string expected =
        "mmltk fake Firefox tracing lifecycle=" + std::to_string(tracing != 0) +
        " pixels=" + std::to_string(tracing == 2) + " environment=" + std::to_string(tracing == 2);
    CHECK(text.contains(expected));
  }
}

TEST_CASE("integration entry selects explicit complete evidence without forcing ordinary logging",
          "[gui][browser-runtime][entry]") {
  for (const int tracing : {0, 1}) {
    TemporaryFirefoxLog output;
    const auto result =
        run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, output.path(), output.directory(),
                  MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT, tracing, true);
    REQUIRE(result.exited());
    CHECK(result.exit_code() == 0);
    CHECK(std::filesystem::file_size(output.directory() / "native-output.txt") == 0U);
    CHECK(std::filesystem::exists(output.directory() / "trace.jsonl") == (tracing != 0));
  }
  TemporaryFirefoxLog refused;
  std::filesystem::create_directory(refused.directory() / "trace.jsonl");
  const auto result =
      run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, refused.path(), refused.directory(),
                MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT, 1, true);
  REQUIRE(result.exited());
  CHECK(result.exit_code() != 0);
  check_fatal_output(refused.directory(), "exception");
  CHECK_FALSE(std::filesystem::exists(refused.path()));
}
}  // namespace

TEST_CASE("desktop trace retains the first shutdown reason and one terminal record",
          "[gui][browser-runtime][entry]") {
  struct ShutdownCase {
    const char* mode;
    int status;
    unsigned reason;
  };

  for (const auto& entry :
       {ShutdownCase{"healthy", 0, 0}, ShutdownCase{"exit-failure", 23, 1},
        ShutdownCase{"request-int", 0, 2}, ShutdownCase{"request-term", 0, 3}}) {
    CAPTURE(entry.mode);
    TemporaryFirefoxLog output;
    const auto result =
        run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, output.path(), output.directory(),
                  MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT, 1, true, entry.mode);
    REQUIRE(result.exited());
    CHECK(result.exit_code() == entry.status);
    std::ifstream trace(output.directory() / "trace.jsonl");
    REQUIRE(trace.is_open());
    unsigned requests = 0, terminals = 0;
    for (std::string line; std::getline(trace, line);) {
      const auto record = nlohmann::json::parse(line);
      const auto event = record.value("event", "");
      if (event == "shutdown.requested") {
        CHECK(record.at("detail") == entry.reason);
        ++requests;
      } else if (event == "shutdown.complete") {
        CHECK(requests == 1U);
        ++terminals;
      }
      CHECK(event != "shutdown.incomplete");
    }
    CHECK(requests == 1U);
    CHECK(terminals == 1U);
  }
}

TEST_CASE("desktop terminal reports preserve process status and quiet requested shutdown",
          "[gui][browser-runtime][entry]") {
  struct Case {
    const char* mode;
    int status;
    const char* detail;
  };

  const std::array cases{Case{"healthy", 0, ""},
                         Case{"exit-failure", 23, "status=23"},
                         Case{"signal-failure", 128 + SIGKILL, "terminated by signal (status=9)"},
                         Case{"request-int", 0, ""},
                         Case{"request-term", 0, ""},
                         Case{"invalid-option", 1, "unknown"},
                         Case{"invalid-assets", 1, "browser host"}};
  for (const auto& entry : cases) {
    for (const char* level : {static_cast<const char*>(nullptr), "off"}) {
      CAPTURE(entry.mode, level == nullptr ? "default" : level);
      TemporaryFirefoxLog output;
      const auto result =
          run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, output.path(), output.directory(),
                    MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT, 0, false, entry.mode, level);
      REQUIRE(result.exited());
      CHECK(result.exit_code() == entry.status);
      if (entry.status == 0)
        CHECK(native_output(output.directory()).empty());
      else
        check_fatal_output(output.directory(), entry.detail);
      check_no_routine_logs(output.directory());
      CHECK_FALSE(
          std::filesystem::exists(output.directory() / ".mmltk-data" / "firefox-crash.jsonl"));
    }
  }
  TemporaryFirefoxLog output;
  const auto result = run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, output.path(),
                                output.directory(), MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT,
                                0, false, "healthy", "invalid-level");
  REQUIRE(result.exited());
  CHECK(result.exit_code() == 1);
  check_fatal_output(output.directory(), "invalid MMLTK log level");
  for (const char* mode : {"segfault-once", "segfault-always", "segfault-fifo", "segfault-link",
                           "segfault-malformed", "segfault-oversized"}) {
    for (const bool refuse_record : {false, true}) {
      if (refuse_record && std::string_view{mode} != "segfault-once" &&
          std::string_view{mode} != "segfault-always")
        continue;
      CAPTURE(mode, refuse_record);
      TemporaryFirefoxLog crash;
      const auto record_path = crash.directory() / ".mmltk-data" / "firefox-crash.jsonl";
      if (refuse_record)
        std::filesystem::create_directories(record_path);
      const auto recovered =
          run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, crash.path(), crash.directory(),
                    MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT, 0, false, mode, "off");
      INFO("entry terminal=" << static_cast<unsigned>(recovered.terminal)
                             << ", status=" << recovered.status
                             << "; output: " << native_output(crash.directory()));
      REQUIRE(recovered.exited());
      const bool repeated = std::string_view{mode} == "segfault-always";
      CHECK(recovered.exit_code() == (repeated ? 128 + SIGSEGV : 0));
      const auto message = native_output(crash.directory());
      CHECK(message.contains("SIGSEGV"));
      CHECK(message.contains("one UI restart pending safe graphics retirement"));
      CHECK(std::ranges::count(message, '\n') == (repeated ? 2 : 1));
      if (refuse_record) {
        CHECK(message.contains("crash record"));
        CHECK(message.contains("failed"));
        CHECK(std::filesystem::is_directory(record_path));
      } else {
        const auto encoded = mmltk::testsupport::read_text_file(record_path);
        CHECK(std::ranges::count(encoded, '\n') == 1);
        const auto record = nlohmann::json::parse(encoded);
        CHECK(record.contains("fault_report_error"));
        CHECK_FALSE(record.contains("fault"));
        CHECK(record.at("event") == "firefox.crash");
        CHECK(record.at("signal") == SIGSEGV);
        CHECK(record.at("status") == 128 + SIGSEGV);
        CHECK(record.at("process").get<pid_t>() > 0);
        CHECK(record.at("process") == record.at("process_group"));
        CHECK(record.at("parent_process").get<pid_t>() > 0);
        CHECK(record.at("restart_selected") == !repeated);
        CHECK(record.at("restart_attempt") == (repeated ? 1 : 0));
        CHECK(std::filesystem::file_size(record_path) < 2048U);
      }
      CHECK_FALSE(std::filesystem::exists(record_path.string() + ".tmp"));
      check_no_routine_logs(crash.directory());
    }
  }
}

TEST_CASE("desktop startup reports exact errno without changing its exit status",
          "[gui][browser-runtime][entry]") {
  for (const bool refused_log : {false, true}) {
    TemporaryFirefoxLog output;
    std::filesystem::path firefox_root{MMLTK_BROWSER_RUNTIME_ENTRY_FAKE_FIREFOX_ROOT};
    if (refused_log) {
      std::filesystem::create_directory(output.path());
    } else {
      firefox_root = output.directory() / "non-executable";
      std::filesystem::create_directory(firefox_root);
      const auto executable = firefox_root / "firefox";
      mmltk::testsupport::write_text_file(
          executable, "fixture without execute permission\n",
          std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    }
    const auto result = run_entry(MMLTK_BROWSER_RUNTIME_ENTRY_FIXTURE, output.path(),
                                  output.directory(), firefox_root, 0, false, "healthy", "off");
    REQUIRE(result.exited());
    CHECK(result.exit_code() == 1);
    check_fatal_output(output.directory(), "Firefox process start failed");
    const auto text = native_output(output.directory());
    CHECK(text.contains("errno=" + std::to_string(refused_log ? EISDIR : EACCES)));
    CHECK(text.contains("status=1"));
  }
}
