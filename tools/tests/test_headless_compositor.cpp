module;
#include "common/io/poll.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "driver/native_test_batch.h"
#include "driver/native_test_program.h"
// Native counterpart of test_headless_compositor.py; no GPU is required.
// Link tools/wayland/headless_compositor.cpp with MMLTK_HEADLESS_COMPOSITOR_NO_MAIN
// and the existing third_party/json/include include directory. The wrapper
// must retain core=1:1 for this executable and its self-executed fixtures.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
export module mmltk.tools.tests.test_headless_compositor;
import std;
import mmltk.tools.tool_command;
import mmltk.tools.container_commands;
import mmltk.tools.cpp_linux;
import mmltk.tools.cpp_support;
import mmltk.tools.cpp_text;
import mmltk.tools.headless_compositor;
import mmltk.tools.tests.cpp_test_support;

namespace {
namespace native = mmltk::tools;
namespace runner = native::headless;
namespace fs = std::filesystem;
using native::json;
using namespace std::chrono_literals;
constexpr std::string_view HARDWARE_LOG =
    "EGL vendor: NVIDIA\nGL vendor: NVIDIA Corporation\n"
    "GL renderer: NVIDIA GeForce RTX\n    dmabuf support: modifiers\n";
constexpr std::string_view PROTOCOLS =
    "interface: 'wl_compositor', version: 4, name: 1\n"
    "interface: 'wl_output', version: 4, name: 1\n"
    "interface: 'xdg_wm_base', version: 4, name: 1\n"
    "interface: 'zwp_linux_dmabuf_v1', version: 4, name: 1\n"
    "interface: 'wl_seat', version: 7, name: 5\n"
    "\tname: default\n\tcapabilities: pointer keyboard";

void require(bool condition, std::string_view message) {
  if (!condition)
    throw std::runtime_error(std::string(message));
}

void system_check(bool condition, std::string_view operation) {
  if (!condition)
    throw std::system_error(errno, std::generic_category(), std::string(operation));
}

template <class Callable>
void requires_session_failure(Callable&& callable) {
  try {
    std::forward<Callable>(callable)();
  } catch (const runner::SessionFailure&) {
    return;
  }
  throw std::runtime_error("expected SessionFailure");
}

std::string replaced(std::string_view text, std::string_view old, std::string_view value) {
  std::string result(text);
  const auto position = result.find(old);
  require(position != std::string::npos, "replacement fixture text is missing");
  result.replace(position, old.size(), value);
  return result;
}

runner::Command fixture_command(std::initializer_list<std::string> arguments) {
  runner::Command result = native::command::self_invocation(
      native::command::Command::test_headless_compositor, {"--fixture"});
  result.insert(result.end(), arguments.begin(), arguments.end());
  return result;
}

void exit_cleanly(int) {
  ::_exit(0);
}

void exit_compositor_lost(int) {
  ::_exit(73);
}

void install_handler(int number, void (*handler)(int)) {
  struct sigaction action{};
  action.sa_handler = handler;
  ::sigemptyset(&action.sa_mask);
  system_check(::sigaction(number, &action, nullptr) == 0, "fixture sigaction");
}

[[noreturn]] void await_signal() {
  for (;;)
    ::pause();
}

int compositor_fixture(const runner::Command& arguments) {
  require(arguments.size() >= 3, "compositor fixture requires mode and hardware log");
  require(std::find(arguments.begin(), arguments.end(),
                    "--modules=/usr/lib/weston/mmltk-headless-seat.so,systemd-notify.so") !=
              arguments.end(),
          "Weston command did not load the seat and readiness modules");
  const auto log_argument = std::find_if(arguments.begin(), arguments.end(), [](const auto& value) {
    return value.starts_with("--log=");
  });
  require(log_argument != arguments.end(), "Weston command has no log path");
  install_handler(SIGTERM, exit_cleanly);
  install_handler(SIGUSR1, exit_compositor_lost);
  native::write_text(fs::path(native::env("XDG_RUNTIME_DIR")) / "compositor.pid",
                     std::to_string(::getpid()));
  native::write_text(log_argument->substr(6), arguments[2]);
  if (arguments[1] == "fail")
    return 19;
  if (arguments[1] != "silent") {
    native::FileDescriptor ready(::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    system_check(ready.get() >= 0, "fixture readiness socket");
    const auto notification = native::env("NOTIFY_SOCKET");
    const native::UnixAddress address(notification, "fixture notify path too long");
    constexpr std::string_view message = "READY=1";
    system_check(::sendto(ready.get(), message.data(), message.size(), 0, address.get(),
                          address.length) == static_cast<ssize_t>(message.size()),
                 "fixture readiness notification");
  }
  await_signal();
}

int descendant_fixture(const runner::Command& arguments) {
  require(arguments.size() == 4, "descendant fixture requires mode, PID path and leader outcome");
  int descriptors[2];
  system_check(::pipe2(descriptors, O_CLOEXEC) == 0, "fixture descendant pipe");
  native::FileDescriptor read_end(descriptors[0]);
  native::FileDescriptor write_end(descriptors[1]);
  const pid_t child = ::fork();
  system_check(child >= 0, "fixture fork descendant");
  if (child == 0) {
    read_end.reset();
    install_handler(SIGTERM, arguments[1] == "stubborn" ? SIG_IGN : exit_cleanly);
    constexpr char ready = 'R';
    ssize_t count;
    do {
      count = ::write(write_end.get(), &ready, 1);
    } while (count < 0 && errno == EINTR);
    if (count != 1)
      ::_exit(92);
    write_end.reset();
    await_signal();
  }
  write_end.reset();
  char ready = 0;
  ssize_t count;
  do {
    count = ::read(read_end.get(), &ready, 1);
  } while (count < 0 && errno == EINTR);
  read_end.reset();
  require(count == 1 && ready == 'R', "descendant did not install its signal handler");
  native::write_text(arguments[2], std::to_string(child));
  if (arguments[3] == "signal")
    system_check(::kill(::getpid(), SIGKILL) == 0, "fixture kill leader");
  return std::stoi(
      arguments[3]);  // Leave the live descendant in the exited leader's process group.
}

int run_fixture(const runner::Command& arguments) {
  require(!arguments.empty(), "fixture mode is required");
  const auto& mode = arguments.front();
  if (mode == "compositor")
    return compositor_fixture(arguments);
  if (mode == "probe") {
    require(arguments.size() == 2, "probe fixture requires a protocol report");
    std::cout << arguments[1] << '\n';
    return 0;
  }
  if (mode == "exit") {
    require(arguments.size() == 2, "exit fixture requires a status");
    return std::stoi(arguments[1]);
  }
  if (mode == "abort")
    std::abort();
  if (mode == "kill-self") {
    system_check(::kill(::getpid(), SIGKILL) == 0, "fixture kill self");
    await_signal();
  }
  if (mode == "lose-compositor") {
    const auto pid = static_cast<pid_t>(
        std::stol(native::read_text(fs::path(native::env("XDG_RUNTIME_DIR")) / "compositor.pid")));
    system_check(::kill(pid, SIGUSR1) == 0, "fixture kill compositor");
    await_signal();
  }
  if (mode == "cancel" || mode == "stubborn-cancel") {
    if (mode == "stubborn-cancel")
      install_handler(SIGTERM, SIG_IGN);
    system_check(::kill(::getppid(), SIGTERM) == 0, "fixture cancel supervisor");
    await_signal();
  }
  if (mode == "descendant")
    return descendant_fixture(arguments);
  throw std::runtime_error("unknown fixture mode: " + mode);
}

class SessionFixture {
public:
  SessionFixture() : artifacts(temporary.path() / "artifacts") { fs::create_directory(artifacts); }

  int run(const runner::Command& command) {
    runner::SessionOptions options;
    options.environment["XDG_RUNTIME_DIR"] = temporary.path().string();
    options.runtime_parent = temporary.path();
    options.weston_config = repository() / "tools/wayland/headless-weston.ini";
    options.weston_command = fixture_command({"compositor", mode, log});
    options.probe_command = fixture_command({"probe", protocols});
    options.startup_timeout = 300ms;
    options.shutdown_timeout = 300ms;
    session = std::make_unique<runner::HeadlessSession>(artifacts, std::move(options));
    const int result = session->run(command);
    children = session->children();
    // Preserve asyncTearDown's checks for every session case, including
    // failed startup, cancellation, and failed command spawning.
    for (const auto& child : children)
      require(child.returncode.has_value(), "unreaped child " + std::to_string(child.pid));
    for (const auto& entry : fs::directory_iterator(temporary.path()))
      require(!entry.path().filename().string().starts_with("headless-"),
              "runtime directory leaked");
    events.clear();
    for (const auto& line : native::lines(native::read_text(artifacts / "supervisor.jsonl")))
      events.push_back(json::parse(line));
    require(!events.empty() && events.back().at("event") == "headless.finished",
            "missing terminal session record");
    require(events.back().at("exit_code") == result, "finished event lost session status");
    return result;
  }

  int run_fixture(std::initializer_list<std::string> arguments) {
    return run(fixture_command(arguments));
  }

  std::vector<json> events;

  bool has_event(std::string_view name) const {
    return std::ranges::any_of(events,
                               [&](const auto& record) { return record.at("event") == name; });
  }

  std::string failure_message() const {
    for (const auto& event : events)
      if (event.at("event") == "headless.failed")
        return event.at("message").get<std::string>();
    throw std::runtime_error("headless.failed event is missing");
  }

  static fs::path repository() {
    if (const auto root = native::optional_env("MMLTK_REPO_ROOT"))
      return *root;
    return native::repository_root({}, __FILE__);
  }

  native::TemporaryDirectory temporary{"mmltk-headless-test-"};
  fs::path artifacts;
  std::string mode = "ready";
  std::string log{HARDWARE_LOG};
  std::string protocols{PROTOCOLS};
  std::vector<runner::ChildStatus> children;

private:
  std::unique_ptr<runner::HeadlessSession> session;
};

using NativeBatch = native::NativeTestBatch;
using mmltk::frameworks::reflection::enum_name;
using native::NativeTestProgram;

struct BatchFixture {
  native::TemporaryDirectory directory;
  const fs::path path = directory.path();
  const fs::path report = path / "suite results.tsv";
  const fs::path logs = report.string() + ".logs";
  NativeBatch::Outcomes outcomes;

  [[nodiscard]] native::FileDescriptor rendezvous(const NativeBatch::Arguments& names,
                                                  std::string_view purpose) const {
    for (const auto& name : names)
      fs::create_symlink("/bin/bash", path / name);
    const auto ready = path / "ready";
    const auto create_label = std::format("create {} rendezvous", purpose);
    const auto open_label = std::format("open {} rendezvous", purpose);
    system_check(::mkfifo(ready.c_str(), 0600) == 0, create_label);
    native::FileDescriptor fifo(::open(ready.c_str(), O_RDWR | O_CLOEXEC));
    system_check(fifo.get() >= 0, open_label);
    return fifo;
  }

  native::ProcessResult run(const NativeBatch& batch, int status,
                            const native::RunOptions& options = {}) const {
    const auto result = native::capture(batch.command(path.string(), report.string()), options);
    require(result.exit_code == status, std::format("expected native exit {}, got {}\n{}{}", status,
                                                    result.exit_code, result.out, result.err));
    return result;
  }

  void expect_invalid(const NativeBatch& batch) {
    outcomes.clear();
    try {
      batch.read_results(report, outcomes);
    } catch (const native::ToolError&) {
      require(outcomes.empty(), "rejected receipt published partial outcomes");
      return;
    }
    throw std::runtime_error("invalid native receipt accepted");
  }
};

constexpr auto core_tests =
    enum_name(NativeTestProgram::mmltk_backend_models_rfdetr_core_tests).data();
constexpr auto training_tests =
    enum_name(NativeTestProgram::mmltk_backend_models_rfdetr_training_tests).data();

void check_exited_leader_descendant(bool stubborn, std::string leader = "0") {
  SessionFixture fixture;
  const auto pid_file = fixture.artifacts / "descendant.pid";

  struct DescendantCleanup {
    fs::path pid_file;

    ~DescendantCleanup() {
      try {
        if (fs::exists(pid_file))
          ::kill(static_cast<pid_t>(std::stol(native::read_text(pid_file))), SIGKILL);
      } catch (...) {
      }  // Best-effort backstop also runs after a failed assertion.
    }
  } cleanup{pid_file};

  const int result = fixture.run_fixture(
      {"descendant", stubborn ? "stubborn" : "cooperative", pid_file.string(), leader});
  const int expected = leader == "signal" ? 137
                       : leader == "0"    ? static_cast<int>(stubborn)
                                          : std::stoi(leader);
  require(result == expected, "cleanup must retain an earlier child failure");
  require(fixture.has_event("headless.cleanup.escalated") == stubborn,
          "cleanup must escalate exactly for the stubborn descendant");
  const auto pid = static_cast<pid_t>(std::stol(native::read_text(pid_file)));
  native::FileDescriptor descriptor(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0)));
  if (descriptor.get() < 0 && errno == ESRCH)
    return;
  system_check(descriptor.get() >= 0, "pidfd_open descendant");
  pollfd event{descriptor.get(), POLLIN, 0};
  const int ready = mmltk::common::io::poll_descriptors({&event, 1}, 0);
  system_check(ready >= 0, "poll descendant");
  require(ready > 0 && (event.revents & POLLIN), "descendant is still running");
}

constexpr native::testing::Case cases[]{
  {"test_wrapper_disables_os_core_reporting_for_fixture_children",
   [] {
     rlimit limits{};
     system_check(::getrlimit(RLIMIT_CORE, &limits) == 0, "getrlimit core");
     require(limits.rlim_cur == 1 && limits.rlim_max == 1,
             "wrapper must set RLIMIT_CORE to (1, 1)");
   }},
  {"test_fatal_signal_preserves_status_without_an_os_core_dump",
   [] {
     auto command = fixture_command({"abort"});
     std::vector<char*> arguments;
     for (auto& argument : command)
       arguments.push_back(argument.data());
     arguments.push_back(nullptr);
     pid_t pid = -1;
     const int error = ::posix_spawn(&pid, command.front().c_str(), nullptr, nullptr,
                                     arguments.data(), ::environ);
     if (error)
       throw std::system_error(error, std::generic_category(), "spawn abort fixture");
     int status = 0;
     pid_t waited;
     do {
       waited = ::waitpid(pid, &status, 0);
     } while (waited < 0 && errno == EINTR);
     system_check(waited == pid, "waitpid abort fixture");
     require(WIFSIGNALED(status), "abort fixture must exit through a signal");
     require(WTERMSIG(status) == SIGABRT, "abort fixture must preserve SIGABRT");
     require(!WCOREDUMP(status), "abort fixture produced an OS core dump");
   }},
  {"test_native_suite_preserves_results_and_isolates_processes",
   [] {
     using enum NativeTestProgram;
     using native::NativeSuite;
     using native::TestInputs;
     const auto expect = [](NativeSuite suite, std::initializer_list<NativeTestProgram> expected) {
       require(std::ranges::equal(native::suite_programs(suite), expected),
               "native test executable order or membership changed");
     };
     expect(NativeSuite::core,
            {mmltk_controller_visual_systems_tests, mmltk_acceptance, mmltk_backend_data_tests,
             mmltk_backend_imaging_resample_tests, mmltk_backend_models_catalog_tests,
             mmltk_common_system_tests, mmltk_common_concurrency_tests, mmltk_entrypoints_cli_tests,
             mmltk_entrypoints_tools_tests});
     expect(
         NativeSuite::rfdetr,
         {mmltk_backend_ml_layers_tests, mmltk_backend_ml_cuda_tests,
          mmltk_backend_imaging_raster_tests, mmltk_backend_models_rfdetr_contract_tests,
          mmltk_backend_models_rfdetr_core_tests, mmltk_backend_models_rfdetr_augmentation_tests,
          mmltk_backend_models_rfdetr_export_tests, mmltk_backend_media_video_tests,
          mmltk_backend_models_rfdetr_inference_tests, mmltk_backend_models_rfdetr_training_tests});
     expect(NativeSuite::application_systems,
            {mmltk_controller_annotation_tests, mmltk_controller_browser_tests,
             mmltk_controller_services_tests, mmltk_test_support_tests,
             mmltk_controller_shell_tests, mmltk_controller_data_compute_systems_tests,
             mmltk_controller_visual_systems_tests, mmltk_controller_explore_tests,
             mmltk_controller_upscale_tests, mmltk_controller_live_tests,
             mmltk_frameworks_gpu_tests, mmltk_backend_imaging_explore_tests,
             mmltk_backend_media_live_tests, mmltk_backend_media_video_tests});
     expect(NativeSuite::application_contracts,
            {mmltk_controller_annotation_tests, mmltk_controller_browser_tests,
             mmltk_controller_services_tests, mmltk_test_support_tests,
             mmltk_controller_visual_systems_tests, mmltk_controller_explore_tests,
             mmltk_controller_upscale_tests, mmltk_controller_live_tests,
             mmltk_frameworks_serialization_tests});
     expect(NativeSuite::browser_runtime,
            {mmltk_entrypoints_desktop_tests, mmltk_controller_firefox_process_tests});
     expect(NativeSuite::transport, {mmltk_frameworks_transport_tests});
     expect(NativeSuite::workspace_wayland, {mmltk_workspace_wayland_integration});
     const auto build = native::suite_programs(NativeSuite::build);
     const auto all = native::suite_programs(NativeSuite::all);
     require(build.back() == mmltk_workspace_wayland_integration &&
                 std::ranges::equal(build.first(build.size() - 1), all) &&
                 std::ranges::contains(all, mmltk_backend_imaging_annotation_tests) &&
                 std::ranges::contains(all, mmltk_backend_imaging_upscale_tests) &&
                 std::ranges::contains(all, mmltk_frameworks_process_tests),
             "build-only and all-only selections changed");
     constexpr std::array dataset{mmltk_acceptance,
                                  mmltk_backend_data_tests,
                                  mmltk_entrypoints_cli_tests,
                                  mmltk_backend_models_rfdetr_training_tests,
                                  mmltk_backend_models_rfdetr_inference_tests,
                                  mmltk_backend_models_rfdetr_export_tests};
     for (const auto program : build) {
       const auto expected = std::ranges::contains(dataset, program) ? TestInputs::Dataset
                             : program == mmltk_backend_imaging_explore_tests
                                 ? TestInputs::Raw
                                 : TestInputs::Ordinary;
       require(native::test_policy(program).inputs == expected, "native input grant changed");
     }
     require(native::test_policy(std::nullopt).inputs == TestInputs::Ordinary,
             "unregistered program obtained physical inputs");
     BatchFixture fixture;
     // Scratch is noexec. Run the installed shell through three symlinks.
     const std::vector<std::string> names{
       std::string(enum_name(NativeTestProgram::mmltk_backend_data_tests)), "failure", "last"};
     // The first child can finish only when the third has taken the second's slot.
     const auto rendezvous = fixture.rendezvous(names, "worker");
     NativeBatch batch(names,
                       {"-c", R"SH(
[[ $# == 2 && $1 == 'two words $HOME' && -z $2 ]] || exit 22
[[ $OMP_NUM_THREADS == 7 && $MKL_NUM_THREADS == "$EXPECTED_THREADS" ]] || exit 27
echo "${BASH##*/}"
case "$BASH" in
  */mmltk_backend_data_tests)
    [[ $MMLTK_DMA_STORAGE_LAYOUT == enrolled && $MMLTK_DMA_FILE_UNAVAILABLE == reason ]] || exit 23
    export LEAK=1
    read -r -t 10 word <"${BASH%/*}/ready" && [[ $word == ready ]] || exit 25
    exit 37 ;;
  */failure) exit 42 ;;
  */last)
    [[ -z ${LEAK+x} && -z ${MMLTK_DMA_STORAGE_LAYOUT+x} && -z ${MMLTK_DMA_FILE_UNAVAILABLE+x} ]] || exit 26
    echo ready >"${BASH%/*}/ready" ;;
  *) exit 24 ;;
esac
)SH",
                        "test", "two words $HOME", ""},
                       2);
     native::RunOptions options;
     options.env["MMLTK_DMA_STORAGE_LAYOUT"] = "enrolled";
     options.env["MMLTK_DMA_FILE_UNAVAILABLE"] = "reason";
     options.env["OMP_NUM_THREADS"] = "7";
     // Read the kernel's textual mask independently of the batch's affinity query.
     std::size_t permitted = 0;
     for (const auto& line : native::lines(native::read_text("/proc/thread-self/status"))) {
       if (!line.starts_with("Cpus_allowed:"))
         continue;
       for (const auto& word : native::split(line.substr(line.find(':') + 1), ','))
         permitted += std::popcount(std::stoul(word, nullptr, 16));
     }
     require(permitted > 0, "missing fixture CPU allowance");
     options.env["EXPECTED_THREADS"] = std::to_string(std::max<std::size_t>(1, permitted / 2));
     options.unset_env = {"LEAK", "MKL_NUM_THREADS"};
     require(batch.uses_dataset(), "mixed native selection lost its dataset inputs");
     fixture.run(batch, 37, options);
     require(batch.read_results(fixture.report, fixture.outcomes) == 37 &&
                 fixture.outcomes ==
                     NativeBatch::Outcomes{{names[0], 37}, {"failure", 42}, {"last", 0}},
             "selection-order failure lost");
     for (const auto& name : names)
       require(native::read_text(fixture.logs / (name + ".log")) == name + "\n",
               "child output mixed across logs");
     const auto rows = native::lines(native::read_text(fixture.report));
     const auto time = [&](std::size_t row, std::size_t field) {
       return std::stod(native::split(rows.at(row), '\t').at(field));
     };
     require(time(0, 2) <= time(1, 2) && time(1, 3) <= time(2, 2) && time(2, 2) <= time(0, 3),
             "third worker did not reuse the second child's slot");
   }},
  {"test_native_suite_shards_and_receipts",
   [] {
     for (const auto& [workers, failure] : {std::pair{2U, 0}, std::pair{4U, 0}, std::pair{4U, 1}}) {
       const NativeBatch batch({"other", core_tests, training_tests}, {}, workers);
       const auto launch = batch.launch("/graph", "/checkout", "17-990");
       require(launch.report == "/checkout/build/validation/native-17-990.tsv" &&
                   launch.command ==
                       NativeBatch::Arguments{"/workspace/build/tools/mmltk", "--tool",
                                              "native-test-batch", "--", "/graph",
                                              "/workspace/build/validation/native-17-990.tsv",
                                              std::to_string(workers), "split", "other", core_tests,
                                              training_tests, "--"},
               "native batch command and host receipt diverged");
       require(batch.workers() == workers,
               "each core shard must occupy a worker within the worker limit");
       BatchFixture fixture;
       fs::create_symlink(failure ? "/bin/false" : "/bin/echo", fixture.path / core_tests);
       for (const auto* name : {"other", training_tests})
         fs::create_symlink("/bin/echo", fixture.path / name);
       const auto result = fixture.run(batch, failure);
       require(batch.read_results(fixture.report, fixture.outcomes) == failure &&
                   fixture.outcomes.size() == 3 && fixture.outcomes.at(core_tests) == failure,
               "shards lost their aggregate result");
       const auto start = [&](const std::string& name) {
         return result.out.find("mmltk: starting " + name + ",");
       };
       const std::string key = std::string(core_tests) + ".shard-";
       require(start(key + "0") < start(training_tests) &&
                   start(training_tests) < start(key + "1") && start(key + "1") < start("other"),
               "long suites did not share the first slots");
       if (failure)
         continue;
       for (int shard : {0, 1}) {
         const auto log = fixture.logs / (key + std::to_string(shard) + ".log");
         require(native::read_text(log) ==
                     std::format("--order decl --shard-count 2 --shard-index {}\n", shard),
                 "core shard selection changed");
       }
       require(native::read_text(fixture.logs / "other.log") == "\n",
               "shard arguments escaped to another executable");
       const auto completed = fixture.logs / "completed.tsv";
       const auto original = native::read_text(completed);
       const auto ordered = native::read_text(fixture.report);
       fs::remove(fixture.logs / "other.log");
       fixture.expect_invalid(batch);
       native::write_text(fixture.logs / "other.log", "\n");
       native::write_text(fixture.report, ordered + ordered);
       fixture.expect_invalid(batch);
       native::write_text(fixture.report, ordered);
       for (const auto& bad :
            {original + original, original.substr(original.find('\n') + 1),
             original.substr(0, original.size() - 1), replaced(original, key + "1", key + "2"),
             replaced(original, "\t0\t", "\t256\t"), replaced(original, "\t0\t", "\t0\tbad")}) {
         native::write_text(completed, bad);
         fixture.expect_invalid(batch);
       }
       // The first shard finishes last with a different failure. The executable
       // spans both intervals, even though neither shard covers the full span.
       const std::string success = "\t0\t1.000000\t2.000000\n";
       const auto other = "other" + success + training_tests + success;
       native::write_text(completed, other + key + "1\t7\t1.000000\t4.000000\n" + key +
                                         "0\t9\t2.000000\t5.000000\n");
       native::write_text(
           fixture.report,
           "other" + success + core_tests + "\t9\t1.000000\t5.000000\n" + training_tests + success);
       require(batch.read_results(fixture.report, fixture.outcomes) == 9,
               "shard completion order overrode index order");
     }
   }},
  {"test_native_suite_requires_transcript_before_publication",
   [] {
     BatchFixture fixture;
     fs::create_symlink("/bin/bash", fixture.path / "waiting");
     system_check(::mkfifo((fixture.path / "block").c_str(), 0600) == 0, "create replay hold");
     const NativeBatch batch({"waiting"}, {"-c", R"SH(read -t 30 -r <>"${BASH%/*}/block")SH"}, 1);
     require(!batch.uses_dataset(), "ordinary native selection requested dataset inputs");
     auto command = batch.command(fixture.path.string(), fixture.report.string());
     command.insert(command.begin(), {"/bin/bash", "-c", R"SH(exec "$@" >/dev/full)SH", "replay"});
     native::RunOptions options;
     options.timeout = std::chrono::seconds(10);
     const auto result = native::capture(command, options);
     require(!result.timed_out && result.exit_code == 125 &&
                 result.err.contains("native test output failed"),
             "failed replay did not stop the batch with its cause");
     require(fs::equivalent(fixture.report, fixture.logs / "completed.tsv"),
             "failed replay published a final receipt");
     require(fixture.run(batch, 125).err.contains(fixture.logs.string()),
             "log setup failure lost its path");
   }},
  {"test_native_suite_preserves_serial_and_explicit_selection",
   [] {
     const NativeBatch::Arguments names{"other", training_tests, core_tests};
     const NativeBatch::Arguments filters{"[case]", "--list-tests",  "--shard-count",
                                          "3",      "--shard-index", "1"};
     const auto check = [&](const NativeBatch& batch, std::string_view expected) {
       BatchFixture fixture;
       for (const auto& name : names)
         fs::create_symlink("/bin/echo", fixture.path / name);
       fixture.run(batch, 0);
       require(batch.read_results(fixture.report, fixture.outcomes) == 0,
               "explicit or serial selection failed");
       if (batch.workers() == 1)
         require(
             native::read_text(fixture.logs / "completed.tsv") == native::read_text(fixture.report),
             "serial selection order changed");
       for (const auto& name : names)
         require(native::read_text(fixture.logs / (name + ".log")) == expected,
                 "caller arguments changed");
     };
     check(NativeBatch(names, {}, 1), "\n");
     check(NativeBatch(names, filters, 2), "[case] --list-tests --shard-count 3 --shard-index 1\n");
     check(NativeBatch(names, {}, 2, true), "\n");
     const NativeBatch explicit_arguments(names, {"--", "two words"}, 2);
     const auto command = explicit_arguments.command("/bin", "/report");
     const NativeBatch::Arguments tail{"whole", "other", training_tests, core_tests,
                                       "--",    "--",    "two words"};
     require(std::ranges::ends_with(command, tail), "separator consumed a literal runner argument");
   }},
  {"test_native_suite_retains_completed_jobs_on_cancellation",
   [] {
     BatchFixture fixture;
     const NativeBatch::Arguments names{"waiting", "finished", "cancel", "unstarted"};
     const auto rendezvous = fixture.rendezvous(names, "cancellation");
     system_check(::mkfifo((fixture.path / "block").c_str(), 0600) == 0,
                  "create cancellation hold");
     const NativeBatch batch(names, {"-c", R"SH(
dir=${BASH%/*}
case "$BASH" in
  */waiting)
    trap '' TERM
    echo "$$" >"$dir/pid"
    echo ready >"$dir/ready"
    read -t 10 -r <>"$dir/block" ;;
  */finished)
    read -t 10 -r <"$dir/ready" && kill -KILL "$$" ;;
  */cancel)
    kill -TERM "$PPID"
    read -t 10 -r <>"$dir/block" ;;
  *) exit 24 ;;
esac
)SH"},
                             2);
     fixture.run(batch, 143);
     const auto completed = native::read_text(fixture.report);
     require(completed.starts_with("finished\t137\t") && native::lines(completed).size() == 1 &&
                 !fs::exists(fixture.logs / "unstarted.log"),
             "cancelled suite lost completed work or launched pending work");
     fixture.expect_invalid(batch);
     const auto pid = static_cast<pid_t>(std::stol(native::read_text(fixture.path / "pid")));
     require(::kill(pid, 0) < 0 && errno == ESRCH, "cancelled worker was not reaped");
   }},
  {"test_packaged_enumeration_bypasses_compositor_but_execution_owns_one",
   [] {
     const auto batch = NativeBatch::headless({}, 8);
     require(batch && batch->workers() == 4,
             "ordinary Wayland execution did not bound its independent groups");
     const auto command = batch->command("/packaged/test", "/tmp/batch.tsv");
     const auto invocation = mmltk::container_commands::workspace_test_command(
         true, "/packaged/test", {}, "packaged", "validation", {}, command);
     require(std::ranges::equal(invocation | std::views::drop(5), command | std::views::drop(1)),
             "headless batch must own each compositor");
     require(!NativeBatch::headless({}, 1) && !NativeBatch::headless({"--list-tests"}, 4) &&
                 !NativeBatch::headless({"workspace_wayland_performance"}, 4),
             "serial, enumeration and timing invocations must retain direct ownership");
     require(!NativeBatch::headless({"workspace_wayland_workflows", "-c", "live-screen-masks"}, 4),
             "single section must keep ordinary Catch selection");
     const auto focused = NativeBatch::headless(
         {"workspace_wayland_workflows", "-c", "live-screen-masks,live-screen-refused"}, 4);
     require(focused && focused->workers() == 2,
             "distinct selected workflows must admit separate hosts");
     const auto launch = focused->launch("/packaged/test", "/checkout", "21-345");
     require(launch.report == "/checkout/build/validation/wayland-21-345.tsv" &&
                 launch.command ==
                     NativeBatch::Arguments{"/workspace/build/tools/mmltk", "--tool",
                                            "native-test-batch", "--", "/packaged/test",
                                            "/workspace/build/validation/wayland-21-345.tsv", "2",
                                            "wayland", "--", "workspace_wayland_workflows", "-c",
                                            "live-screen-masks,live-screen-refused"},
             "Wayland command changed section identity or receipt path");
     const auto serial = NativeBatch::headless(
         {"workspace_wayland_workflows", "-c", "live-screen-masks,live-screen-refused"}, 1);
     require(serial && serial->workers() == 1, "one-worker comma selection lost section groups");
     for (const std::string argument : {"--list-tests", "workspace_wayland_retained"}) {
       const auto command = mmltk::container_commands::workspace_test_command(
           true, "/packaged/test", {argument}, "packaged", "validation");
       const auto has = [&](std::string_view value) {
         return std::find(command.begin(), command.end(), value) != command.end();
       };
       require(has("headless-compositor") == (argument != "--list-tests"),
               "wrapper compositor ownership differs for enumeration/execution");
       require(has("validation") == (argument != "--list-tests"),
               "wrapper selected the wrong image");
       require(has("packaged") == (argument == "--list-tests"),
               "enumeration must use the packaged runtime");
       require(has("core=1:1") == (argument != "--list-tests"),
               "private compositor lost its core limit");
       require(has("/packaged/test") && has(argument),
               "wrapper lost the executable or its argument");
     }
     for (const bool headless : {false, true}) {
       const auto command = mmltk::container_commands::workspace_test_command(
           headless, "/packaged/test", {"workspace_wayland_retained"}, "packaged", "validation",
           {"/usr/bin/gdb", "--batch", "--args"});
       const auto has = [&](std::string_view value) {
         return std::find(command.begin(), command.end(), value) != command.end();
       };
       require(has("headless-compositor") == headless, "debugging changed compositor ownership");
       require(has("validation") && !has("packaged"),
               "debugger requires the matching validation image");
       require(has("/usr/bin/gdb") && has("--batch") && has("--args") && has("/packaged/test") &&
                   has("workspace_wayland_retained"),
               "debugger lost the selected command");
     }
   }},
  {"test_requires_nvidia_vendor_and_modifier_support",
   [] {
     require(runner::hardware_renderer(HARDWARE_LOG).at("GL vendor") == "NVIDIA Corporation",
             "NVIDIA GL vendor must be retained");
     for (const auto& log :
          {replaced(HARDWARE_LOG, "EGL vendor: NVIDIA", "EGL vendor: Mesa"),
           replaced(HARDWARE_LOG, "NVIDIA GeForce RTX", "llvmpipe"),
           replaced(HARDWARE_LOG, "dmabuf support: modifiers", "dmabuf support: basic"),
           std::string{}})
       requires_session_failure([&] { runner::hardware_renderer(log); });
   }},
  {"test_requires_real_wayland_dmabuf_output_and_shell",
   [] {
     runner::require_wayland_protocols(PROTOCOLS);
     for (const auto& line : native::lines(PROTOCOLS)) {
       if (!line.starts_with("interface:"))
         continue;
       requires_session_failure(
           [&] { runner::require_wayland_protocols(replaced(PROTOCOLS, line, "")); });
     }
   }},
  {"test_requires_pointer_and_keyboard_on_one_seat",
   [] {
     for (const auto* replacement : {"pointer", "keyboard", "", "pointer keyboardish"})
       requires_session_failure([&] {
         runner::require_wayland_protocols(replaced(PROTOCOLS, "pointer keyboard", replacement));
       });
     const auto separate_seats =
         replaced(PROTOCOLS, "pointer keyboard", "pointer") +
         "\ninterface: 'wl_seat', version: 7, name: 6\n\tcapabilities: keyboard";
     requires_session_failure([&] { runner::require_wayland_protocols(separate_seats); });
     const auto wrong_global =
         replaced(PROTOCOLS, "pointer keyboard", "pointer") +
         "\ninterface: 'other', version: 1, name: 6\n\tcapabilities: pointer keyboard";
     requires_session_failure([&] { runner::require_wayland_protocols(wrong_global); });
     runner::require_wayland_protocols(
         replaced(PROTOCOLS, "pointer keyboard", "keyboard pointer touch"));
   }},
  {"test_private_environment_owns_display_and_renderer",
   [] {
     auto inherited = runner::current_environment();
     const runner::Environment injected{{"DISPLAY", ":0"},
                                        {"MOZ_HEADLESS", "1"},
                                        {"WAYLAND_SOCKET", "4"},
                                        {"DBUS_SESSION_BUS_ADDRESS", "host"},
                                        {"LIBGL_ALWAYS_SOFTWARE", "1"},
                                        {"__EGL_VENDOR_LIBRARY_FILENAMES", "mesa.json"},
                                        {"MMLTK_GUI_PIXEL_TRACE", "1"}};
     for (const auto& [key, value] : injected)
       inherited[key] = value;
     const auto environment = runner::session_environment("/tmp/private", std::move(inherited));
     require(environment.at("XDG_RUNTIME_DIR") == "/tmp/private",
             "session must own its runtime path");
     require(environment.at("MMLTK_GUI_PIXEL_TRACE") == "1",
             "pixel trace option must survive isolation");
     require(environment.at("__EGL_VENDOR_LIBRARY_FILENAMES").ends_with("10_nvidia.json"),
             "session must select the NVIDIA EGL vendor");
     for (const auto* name : {"DISPLAY", "MOZ_HEADLESS", "WAYLAND_SOCKET",
                              "DBUS_SESSION_BUS_ADDRESS", "LIBGL_ALWAYS_SOFTWARE"})
       require(!environment.contains(name),
               "session retained host environment variable " + std::string(name));
   }},
  {"test_normal_completion_and_command_status",
   [] {
     native::FileDescriptor empty;
     require(empty.get() == -1, "default descriptor must be empty");
     auto input = native::FileDescriptor::checked(::open("/dev/null", O_RDONLY | O_CLOEXEC));
     const int fd = input.get();
     empty = std::move(input);
     auto& alias = empty;
     empty = std::move(alias);
     require(input.get() == -1 && empty.get() == fd && ::fcntl(fd, F_GETFD) >= 0,
             "descriptor lost ownership across transfer or self-move");
     native::FileDescriptor transferred(std::move(empty));
     transferred.reset();
     require(empty.get() == -1 && ::fcntl(fd, F_GETFD) < 0 && errno == EBADF,
             "descriptor did not close on reset");
     bool failed_open = false;
     try {
       native::FileDescriptor::checked(::open("/dev/null/missing", O_RDONLY));
     } catch (const std::runtime_error& failure) {
       failed_open = std::string_view(failure.what()) == std::strerror(ENOTDIR);
     }
     require(failed_open, "invalid acquisition lost its original errno");
     const auto stopped = native::wait_status((SIGSTOP << 8) | 0x7f);
     require(!stopped.returncode && stopped.signal == 0 && stopped.shell_code == 1,
             "nonterminal event interpreted as an exit");
     const auto ordinary = native::capture(fixture_command({"exit", "2"}));
     require(ordinary.exit_code == 2 && ordinary.signal == 0,
             "ordinary child exit 2 was mistaken for a signal");
     SessionFixture fixture;
     require(fixture.run_fixture({"exit", "7"}) == 7, "command status must propagate");
     const auto& events = fixture.events;
     require(fixture.has_event("headless.ready"), "session readiness must be recorded");
     require(events.size() >= 2, "session lifecycle log is incomplete");
     const auto& exited = events[events.size() - 2];
     require(exited.at("event") == "headless.compositor.exited" && exited.at("returncode") == 0,
             "compositor shutdown must be clean");
   }},
  {"test_command_death_propagates_without_a_session_deadline",
   [] {
     SessionFixture fixture;
     require(fixture.run_fixture({"kill-self"}) == 137, "SIGKILL command status must propagate");
     require(!fixture.children.empty() && !fixture.children.back().compositor,
             "session launched no command child");
     require(fixture.children.back().returncode == -SIGKILL,
             "child observation lost the negative signal");
     const auto killed = native::capture(fixture_command({"kill-self"}));
     require(killed.exit_code == 137 && killed.signal == SIGKILL,
             "command capture lost the terminating signal");
   }},
  {"test_success_requires_clean_compositor_shutdown",
   [] {
     SessionFixture fixture;
     require(fixture.run_fixture({"exit", "0"}) == 0,
             "clean command and compositor shutdown must succeed");
   }},
  {"test_startup_failure_does_not_launch_client",
   [] {
     SessionFixture fixture;
     fixture.mode = "fail";
     require(fixture.run_fixture({"exit", "0"}) == 1,
             "Weston startup failure must fail the session");
     require(fixture.children.size() == 1, "startup failure must not launch probe or client");
     require(fixture.failure_message().find("19") != std::string::npos,
             "startup failure lost Weston status 19");
   }},
  {"test_missing_ready_times_out_and_reaps",
   [] {
     SessionFixture fixture;
     fixture.mode = "silent";
     require(fixture.run_fixture({"exit", "0"}) == 1, "missing readiness must time out");
     require(fixture.children.size() == 1, "missing readiness must not launch probe or client");
   }},
  {"test_software_renderer_prevents_client_start",
   [] {
     SessionFixture fixture;
     fixture.log = replaced(HARDWARE_LOG, "NVIDIA GeForce RTX", "llvmpipe");
     require(fixture.run_fixture({"exit", "0"}) == 1, "software renderer must fail admission");
     require(fixture.children.size() == 1, "software renderer must not launch probe or client");
   }},
  {"test_missing_dmabuf_prevents_acceptance_start",
   [] {
     SessionFixture fixture;
     fixture.protocols = replaced(PROTOCOLS, "zwp_linux_dmabuf_v1", "missing_protocol");
     require(fixture.run_fixture({"exit", "0"}) == 1, "missing DMA-BUF must fail admission");
     require(fixture.children.size() == 2, "missing DMA-BUF must launch only compositor and probe");
   }},
  {"test_compositor_loss_aborts_running_test",
   [] {
     SessionFixture fixture;
     require(fixture.run_fixture({"lose-compositor"}) == 1,
             "compositor loss must abort the running test");
     require(fixture.failure_message().find("73") != std::string::npos,
             "compositor loss must report status 73");
   }},
  {"test_cancellation_terminates_child",
   [] {
     SessionFixture fixture;
     require(fixture.run_fixture({"cancel"}) == 143, "supervisor SIGTERM must propagate");
     require(!fixture.children.empty(), "cancelled session launched no child");
     require(fixture.children.back().returncode == -SIGTERM,
             "cancellation must terminate the client with SIGTERM");
   }},
  {"test_stubborn_child_is_killed_after_grace_period",
   [] {
     SessionFixture fixture;
     require(fixture.run_fixture({"stubborn-cancel"}) == 143,
             "cancellation must retain supervisor SIGTERM status");
     require(!fixture.children.empty(), "cancelled session launched no child");
     require(fixture.children.back().returncode == -SIGKILL,
             "stubborn client must be killed after grace period");
     require(fixture.has_event("headless.cleanup.escalated"),
             "cleanup escalation must be recorded");
   }},
  {"test_exited_leader_does_not_abandon_stubborn_descendant",
   [] {
     check_exited_leader_descendant(true);
     check_exited_leader_descendant(true, "2");
     check_exited_leader_descendant(true, "signal");
   }},
  {"test_exited_leader_allows_descendant_to_finish_on_term",
   [] { check_exited_leader_descendant(false); }},
  {"test_missing_command_cleans_started_compositor",
   [] {
     SessionFixture fixture;
     require(fixture.run({"/no/such/mmltk-test-command"}) == 1,
             "missing command must fail and retire the compositor");
   }},
  {"test_signal_is_propagated_and_all_children_retire",
   [] {
     SessionFixture fixture;
     require(fixture.run_fixture({"cancel"}) == 143,
             "SIGTERM must propagate after all children retire");
   }},
};
}  // namespace

export int mmltk_tool_test_headless_compositor(int argc, char** argv) {
  try {
    if (argc >= 2 && std::string_view(argv[1]) == "--fixture")
      return run_fixture({argv + 2, argv + argc});
    if (argc == 2 && std::string_view(argv[1]) == "--list-tests")
      return native::testing::list_cases(cases);
    require(argc <= 2, "usage: test_headless_compositor [--list-tests | test_name]");
    return native::testing::run_selected_cases<native::testing::CaseOutput::Pass>(
        cases, [&](const native::testing::Case& test) { return argc != 2 || test.name == argv[1]; },
        native::testing::EmptySelection::Silent);
  } catch (const std::exception& error) {
    std::cerr << "test_headless_compositor: " << error.what() << '\n';
    return 1;
  }
}
