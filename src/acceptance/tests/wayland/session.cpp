#include "common/io/poll.h"
#include "audit_facts.h"
#include "session.h"
#include "capture/studio_parity.h"
#include "performance/performance_audit.h"
#include "controller/contracts/visual_source.h"
#include "common/io/file_digest.h"
#include "common/system/runtime_paths.h"
#include "common/system/time_utils.h"
#include "backend/imaging/explore/tests/explore_dataset_fixture.h"
#include "pch_std.h"
#include "controller/presentation/visual/annotation_palette.h"
#include "pch_linux.h"
#include <sys/inotify.h>
#include "backend/data/compiler/directory_assets.h"
#include <sys/resource.h>
#include "pch_json.h"
#include "common/types/byte_encoding.h"
#include <cuda.h>
#include "frameworks/gpu/cuda/device_inventory.h"
#include <catch2/catch_test_macros.hpp>
#include "test_support/async/async_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/image_test_utils.hpp"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/imaging/resample/image_resize.h"
#include "test_support/process/linux_process_test_utils.hpp"
#include "acceptance/tests/workflow_wayland_inputs.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_dispatch.h"
#include "backend/media/live/detail/live_region.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "common/io/scoped_fd.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/settings/gui_settings.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/workflow/view_state.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "controller/contracts/integration_control.h"
#include "controller/contracts/integration_scenarios.h"
#include "controller/contracts/workspace/annotation.h"
#include "frameworks/process/subprocess_utils.h"
#include "frameworks/serialization/serialization.h"
#include "mmltk/frameworks/reflection/member_path.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "backend/imaging/visual_geometry.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/subsystems/explore/explore_acceptance_gate.h"
#include "controller/subsystems/upscale/upscale_system.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "capture/artifact_cursor.h"
#include "audits/surface_audit.h"
#include "capture/pixel_audit.h"
#include "audits/native_audit.h"
#include "audits/browser_audit.h"
#include "control_bounds.h"

namespace mmltk::acceptance::wayland {
namespace test = mmltk::testsupport;
namespace data = mmltk::backend::data;
namespace rf = mmltk::backend::models::rfdetr;
using mmltk::common::io::ScopedFd;
using mmltk::controller::ExploreAcceptanceGate;
using ExploreCommand = ExploreAcceptanceGate::ControlCommand;
using Screen = controller::contracts::IntegrationScreenScenario;
using mmltk::testsupport::arm_timerfd;
using mmltk::testsupport::consume_timerfd;
using mmltk::testsupport::reap_pidfd;
using mmltk::testsupport::ScopedTempDir;
constexpr int kCompiledResolution = 512;
constexpr auto kWaylandStartupDeadline = std::chrono::seconds{20};
constexpr auto kWaylandInteractionDeadline = std::chrono::seconds{6};
constexpr auto kWaylandWorkDeadline = std::chrono::seconds{15};
// A single model build or checkpoint operation can span multiple normal
// progress intervals. Only advancing native work earns this longer wait.
constexpr auto kWaylandModelDeadline = std::chrono::seconds{90};
constexpr auto kWaylandFailureSettlementDeadline = std::chrono::seconds{5};
constexpr auto kWaylandShutdownDeadline = std::chrono::seconds{15};
constexpr backend::media::live::LiveCropPlacement kPerformanceCrop{0, 0, {640, 640}};

[[nodiscard]] bool gdr_transport_available() noexcept {
  if (::access("/dev/gdrdrv", R_OK | W_OK) == 0)
    return true;
  if (cuInit(0U) != CUDA_SUCCESS)
    return false;
  CUdevice device{};
  int dmabuf = 0;
  return cuDeviceGet(&device, 0) == CUDA_SUCCESS &&
         cuDeviceGetAttribute(&dmabuf, static_cast<CUdevice_attribute>(152), device) ==
             CUDA_SUCCESS &&
         dmabuf != 0;
}

[[nodiscard]] std::filesystem::path configured_path(const char* const name,
                                                    const std::filesystem::path& fallback) {
  const char* const configured = std::getenv(name);
  return configured != nullptr && configured[0] != '\0' ? std::filesystem::absolute(configured)
                                                        : std::filesystem::absolute(fallback);
}

[[nodiscard]] std::filesystem::path wayland_build_root() {
  return configured_path("MMLTK_REPO_ROOT", std::filesystem::current_path()) / "build";
}

[[nodiscard]] std::filesystem::path latest_wayland_artifact(const std::string_view filename) {
  return configured_path("MMLTK_WAYLAND_ARTIFACT_DIR", wayland_build_root() / "validation") /
         filename;
}

void prepare_latest_log(const std::filesystem::path& path, const std::string_view description,
                        const std::string& identity) {
  std::filesystem::create_directories(path.parent_path());
  if (std::filesystem::is_regular_file(path) && std::filesystem::file_size(path) != 0U) {
    const auto history = path.parent_path() / (path.filename().string() + ".history");
    std::filesystem::create_directories(history);
    std::filesystem::rename(
        path, history / (identity + (path.extension() == ".jsonl" ? ".jsonl" : ".log")));
  }
  if (!std::ofstream{path, std::ios::binary | std::ios::trunc})
    throw std::runtime_error("failed to prepare " + std::string{description} + " at " +
                             path.string());
}

[[nodiscard]] std::filesystem::path artifact_sibling(const std::filesystem::path& native,
                                                     const std::string_view suffix) {
  return native.parent_path() / (native.stem().string() + std::string{suffix});
}

void require_independent_artifacts(const std::span<const std::filesystem::path> paths) {
  for (std::size_t index = 0U; index != paths.size(); ++index) {
    const auto canonical = std::filesystem::weakly_canonical(paths[index]);
    for (std::size_t previous = 0U; previous != index; ++previous) {
      if (canonical == std::filesystem::weakly_canonical(paths[previous]) ||
          (std::filesystem::exists(paths[index]) && std::filesystem::exists(paths[previous]) &&
           std::filesystem::equivalent(paths[index], paths[previous])))
        throw std::runtime_error("evidence artifacts must have independent writer destinations: " +
                                 paths[index].string());
    }
  }
}

void rotate_process_log_family(const std::filesystem::path& native, const std::string& identity) {
  const std::string prefix = native.stem().string() + "-mozilla-";
  const std::string application_prefix = native.stem().string() + "-application.";
  for (const auto& entry : std::filesystem::directory_iterator(native.parent_path())) {
    const auto name = entry.path().filename().string();
    if ((!name.starts_with(prefix) && !name.starts_with(application_prefix)) ||
        !entry.is_regular_file())
      continue;
    prepare_latest_log(entry.path(), "process log family", identity);
    std::filesystem::remove(entry.path());
  }
}

[[nodiscard]] std::string read_from(const std::filesystem::path& path,
                                    const std::uintmax_t offset) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return {};
  input.seekg(0, std::ios::end);
  const auto end = input.tellg();
  if (end <= 0 || offset >= static_cast<std::uintmax_t>(end))
    return {};
  input.seekg(static_cast<std::streamoff>(offset));
  return {std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

[[nodiscard]] std::string read_tail(const std::filesystem::path& path) {
  constexpr std::size_t maximum = 96U * 1024U;
  std::ifstream input{path, std::ios::binary | std::ios::ate};
  if (!input)
    return "[artifact unavailable]";
  const auto end = input.tellg();
  if (end < 0)
    return "[artifact size unavailable]";
  const auto size =
      std::min(static_cast<std::uintmax_t>(end), static_cast<std::uintmax_t>(maximum));
  input.seekg(end - static_cast<std::streamoff>(size));
  std::string result(static_cast<std::size_t>(size), '\0');
  if (!input.read(result.data(), static_cast<std::streamsize>(size)))
    return "[artifact tail read failed]";
  return result;
}

[[nodiscard]] std::size_t permitted_cpu_count() noexcept {
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
    return 0U;
  return static_cast<std::size_t>(CPU_COUNT(&allowed));
}

[[nodiscard]] std::string process_status_text(const int status) {
  if (WIFEXITED(status))
    return "exit " + std::to_string(WEXITSTATUS(status));
  if (WIFSIGNALED(status))
    return "signal " + std::to_string(WTERMSIG(status)) +
           (WCOREDUMP(status) ? " (core dumped)" : "");
  return "wait status " + std::to_string(status);
}

class BrowserHostProcess final {
public:
  BrowserHostProcess(
      const std::filesystem::path& executable, const std::filesystem::path& diagnostics,
      const std::filesystem::path& runtime_log, const std::filesystem::path& firefox_log,
      const std::filesystem::path& working_directory, const TerminationMode termination,
      const data::testsupport::FixtureSpec& fixture,
      const std::filesystem::path& compiled_directory, const std::string& viewer_scenario,
      const std::optional<Screen> screen, const std::filesystem::path& measurement,
      const bool logging = true, const bool high_dpi = false, const bool h2d = true,
      const bool pixel_probes = false, const std::string& probe_failure = {},
      const data::testsupport::FixtureSpec* square_fixture = nullptr,
      const std::string& private_bus = {}, bool prefer_copy = false,
      std::optional<unsigned> studio_ms = {}, const std::string& studio_fixture = {}) {
    std::array<int, 2U> control_pipe{};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, control_pipe.data()) != 0)
      throw std::runtime_error("failed to create Explore acceptance control channel");
    ScopedFd control_read{control_pipe[0]};
    ScopedFd control_write{control_pipe[1]};
    const int child_control_fd = control_read.get();
    const int parent_control_fd = control_write.get();
    // The private monitor can already have PipeWire and GLib threads running.
    // Own all launch strings and finalize their pointers before forking.
    std::vector<std::string> environment;
    for (char** entry = ::environ; entry && *entry; ++entry)
      environment.emplace_back(*entry);
    const auto configure = [&](const std::string_view name, const char* value) {
      std::string entry{name};
      entry += '=';
      const auto matches = [&](const std::string& inherited) {
        return inherited.starts_with(entry);
      };
      if (value == nullptr) {
        std::erase_if(environment, matches);
        return;
      }
      const auto existing = std::ranges::find_if(environment, matches);
      entry += value;
      if (existing == environment.end())
        environment.push_back(std::move(entry));
      else
        *existing = std::move(entry);
    };
    if (!private_bus.empty())
      configure("DBUS_SESSION_BUS_ADDRESS", private_bus.c_str());
    const bool studio = viewer_scenario == "studio";
    // Both the integration host and the clock-controlled inspector open the
    // Explore gate. The uninstrumented smoke run uses the regular desktop host.
    const bool explore_gate = !studio || studio_ms.has_value();
    if (studio || viewer_scenario == "retained" || viewer_scenario == "retained-reader" ||
        viewer_scenario == "performance" || screen == Screen::Full || screen == Screen::Masks ||
        screen == Screen::Refused || viewer_scenario == "workflows" ||
        viewer_scenario == "status-clipboard" || (logging && viewer_scenario == "keypoints")) {
      ScopedFd reservation{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
      sockaddr_in address{.sin_family = AF_INET,
                          .sin_port = 0,
                          .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)},
                          .sin_zero = {}};
      socklen_t size = sizeof(address);
      if (reservation.get() < 0 ||
          ::bind(reservation.get(), reinterpret_cast<const sockaddr*>(&address), size) != 0 ||
          ::getsockname(reservation.get(), reinterpret_cast<sockaddr*>(&address), &size) != 0)
        throw std::runtime_error("cannot reserve GUI inspector acceptance port");
      inspector_port_ = ntohs(address.sin_port);
      if (logging)
        inspector_log_ = artifact_sibling(diagnostics, "-acceptance.jsonl");
      configure("MMLTK_GUI_INSPECT_PORT", std::to_string(inspector_port_).c_str());
    } else {
      configure("MMLTK_GUI_INSPECT_PORT", nullptr);
    }
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_MODEL_PIXELS",
              private_bus.empty() || viewer_scenario == "performance" ? "0" : "1");
    performance_observer_ = !measurement.empty();
    if (performance_observer_)
      configure("MMLTK_LIVE_MEASUREMENT", measurement.c_str());
    if (viewer_scenario == "scratch")
      configure("MMLTK_REPO_ROOT", working_directory.c_str());
    configure("MMLTK_LOG_LEVEL", logging ? "trace" : nullptr);
    configure("MMLTK_LOG_FILE",
              logging ? artifact_sibling(diagnostics, "-application.log").c_str() : nullptr);
    if (!logging)
      configure("MMLTK_LOG_DIR", nullptr);
    configure("MMLTK_GUI_TRACE_FILE", logging ? diagnostics.c_str() : nullptr);
    configure("MMLTK_FIREFOX_LOG_FILE", logging ? firefox_log.c_str() : nullptr);
    configure("MOZ_LOG",
              logging
                  ? "WebGPU:5,Widget:5,WidgetVSync:5,WidgetWayland:5,Dmabuf:5,WidgetCompositor:5,"
                    "nsRefreshDriver:5,PresShell:5,Clipboard:5,WidgetClipboard:5,rotate:16"
                  : nullptr);
    configure("MOZ_LOG_FILE",
              logging ? artifact_sibling(diagnostics, "-mozilla%PID.log").c_str() : nullptr);
    configure("RUST_BACKTRACE", logging ? "full" : nullptr);
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_INTEGRATION",
              (studio || viewer_scenario == "status-clipboard" || viewer_scenario == "performance")
                  ? nullptr
                  : "1");
    configure("MMLTK_STUDIO_PARITY", studio_ms ? "1" : nullptr);
    configure("MMLTK_STUDIO_ELAPSED_MS", studio_ms ? std::to_string(*studio_ms).c_str() : nullptr);
    configure("MMLTK_STUDIO_FIXTURE",
              studio_ms && !studio_fixture.empty() ? studio_fixture.c_str() : nullptr);
    if (studio) {
      configure("MMLTK_STUDIO_ATTEMPT", nullptr);
      configure("HOME", working_directory.c_str());
      configure("XDG_CONFIG_HOME", (working_directory / ".config").c_str());
      configure("GSETTINGS_BACKEND", "keyfile");
      configure("MMLTK_REPO_ROOT", working_directory.c_str());
      configure("MOZ_LOG", nullptr);
      configure("MOZ_LOG_FILE", nullptr);
    }
    if (viewer_scenario == "status-clipboard")
      configure("MMLTK_APPLICATION_ORIGIN", "http://127.0.0.1:1");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_DPI", high_dpi ? "1.5" : "1");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_VIEWER_SCENARIO", viewer_scenario.c_str());
    configure("MMLTK_GUI_PIXEL_TRACE", logging && pixel_probes ? "1" : "0");
    prefer_copy_ = prefer_copy || !probe_failure.empty();
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_PREFER_COPY", prefer_copy_ ? "1" : nullptr);
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_PROBE_FAILURE", probe_failure.c_str());
    if (viewer_scenario == "workflows-oom")
      configure("MMLTK_TEST_CANVAS_OOM_WIDTH", "1234");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_PIXEL_FIXTURE",
              fixture.pixel_evidence && (viewer_scenario == "retained" || viewer_scenario == "dpi")
                  ? "1"
                  : "0");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_COMPLETION_GATE",
              viewer_scenario == "retained" ? "1" : "0");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_PENDING_SUPERSESSION",
              logging && (viewer_scenario == "retained" || viewer_scenario == "dpi") ? "1" : "0");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_SQUARE_SOURCE",
              square_fixture ? data::testsupport::dataset_dir(*square_fixture).c_str() : "");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_SQUARE_COMPILED",
              square_fixture ? data::testsupport::compiled_dir(*square_fixture).c_str() : "");
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_DATASET_SOURCE",
              data::testsupport::dataset_dir(fixture).c_str());
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_COMPILED_DIRECTORY", compiled_directory.c_str());
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_RESOLUTION",
              std::to_string(viewer_scenario == "square" ? 384 : kCompiledResolution).c_str());
    configure("MMLTK_RUN_WORKSPACE_WAYLAND_EXPLORE_CONTROL_FD",
              explore_gate ? std::to_string(child_control_fd).c_str() : nullptr);
    if (termination == TerminationMode::WindowClose)
      configure("MMLTK_RUN_WORKSPACE_WAYLAND_WINDOW_CLOSE", "1");
    std::vector<std::string> arguments{executable.string()};
    if (!h2d)
      arguments.emplace_back("--gdrcopy");
    const mmltk::frameworks::process::ArgvBuffer argument_storage{std::move(arguments)};
    const mmltk::frameworks::process::ArgvBuffer environment_storage{std::move(environment)};
    char* const* const argv = argument_storage.data();
    char* const* const envp = environment_storage.data();
    const char* const output_path = runtime_log.c_str();
    const char* const directory = working_directory.c_str();
    child_ = ::fork();
    if (child_ < 0)
      throw std::runtime_error(std::string{"failed to fork packaged browser host: "} +
                               std::strerror(errno));
    if (child_ == 0) {
      static_cast<void>(::setpgid(0, 0));
      static_cast<void>(::close(parent_control_fd));
      const int output = ::open(output_path, O_WRONLY | O_APPEND | O_CLOEXEC);
      if (output < 0 || ::dup2(output, STDOUT_FILENO) < 0 || ::dup2(output, STDERR_FILENO) < 0 ||
          (explore_gate && ::fcntl(child_control_fd, F_SETFD, 0) != 0) || ::chdir(directory) != 0)
        ::_exit(126);
      ::execve(argv[0], argv, envp);
      ::_exit(127);
    }
    control_read.reset();
    if (explore_gate)
      control_write_ = std::move(control_write);
    if (::setpgid(child_, child_) != 0 && errno != EACCES && errno != ESRCH) {
      terminate();
      throw std::runtime_error(std::string{"failed to isolate browser host: "} +
                               std::strerror(errno));
    }
    pidfd_.reset(static_cast<int>(::syscall(SYS_pidfd_open, child_, 0U)));
    if (pidfd_.get() < 0) {
      terminate();
      throw std::runtime_error(std::string{"failed to open browser host pidfd: "} +
                               std::strerror(errno));
    }
  }

  ~BrowserHostProcess() { terminate(); }

  BrowserHostProcess(const BrowserHostProcess&) = delete;
  BrowserHostProcess& operator=(const BrowserHostProcess&) = delete;

  [[nodiscard]] int control_fd() const noexcept { return control_write_.get(); }

  [[nodiscard]] std::string_view frontend_failure() const noexcept { return frontend_failure_; }

  [[nodiscard]] bool explore_control_closed() const noexcept { return explore_control_closed_; }

  [[nodiscard]] int pidfd() const noexcept { return pidfd_.get(); }

  [[nodiscard]] pid_t pid() const noexcept { return child_; }

  [[nodiscard]] bool active() const noexcept { return child_ > 0 && pidfd_.get() >= 0; }

  [[nodiscard]] bool prefers_copy() const noexcept { return prefer_copy_; }

  [[nodiscard]] unsigned inspector_port() const noexcept { return inspector_port_; }

  nlohmann::json Inspect(std::vector<std::string> arguments, bool awaiting_start = false,
                         bool report_failure = false) const {
    namespace child = mmltk::frameworks::process;
    nlohmann::json evidence;
    if (!inspector_log_.empty()) {
      evidence = {{"event", "acceptance.inspector.command"},
                  {"arguments", arguments},
                  {"host_pid", child_},
                  {"port", inspector_port_}};
      if (peer_group_ > 0)
        evidence["firefox_pid"] = peer_group_;
      if (arguments.size() == 3 && arguments[0] == "actions" && arguments[1] == "--actions") {
        std::ifstream actions{arguments[2]};
        evidence["input"] = nlohmann::json::parse(actions);
      }
    }
    const auto tool = wayland_build_root() / "tools" / "mmltk";
    arguments.insert(arguments.begin(), {tool.string(), "--tool", "gui-inspect", "--"});
    arguments.insert(arguments.end(), {"--port", std::to_string(inspector_port_)});
    const child::ArgvBuffer command{std::move(arguments)};
    INFO("GUI inspector command " << command.program() << " on browser host pid " << child_
                                  << " port " << inspector_port_);
    child::CapturedChildProcessResult result;
    const auto failed = [&](nlohmann::json failure) {
      if (report_failure)
        return failure;
      throw *PerformanceAudit::inspector_failure(failure);
    };
    try {
      result = child::run_captured_child_process(
          "GUI inspector", "GUI inspector output: ",
          [&](int output, int setup) {
            child::prepare_captured_output_child(output, setup);
            ::execv(command.program(), command.data());
            child::fail_child_setup(setup, child::ChildSetupStage::Exec);
          },
          {}, std::chrono::seconds{30}, -1, false, 4U << 20);
    } catch (const child::CapturedChildAborted& aborted) {
      if (!inspector_log_.empty()) {
        evidence["outcome"] = aborted.reason() == child::CapturedChildAbortReason::TimedOut
                                  ? "inspector_timeout"
                                  : "inspector_cancelled";
        append_acceptance_record(inspector_log_, std::move(evidence));
      }
      if (report_failure || performance_observer_)
        return failed({{"instrumentation_error", aborted.what()}});
      throw;
    } catch (const std::exception& error) {
      if (report_failure || performance_observer_)
        return failed({{"instrumentation_error", error.what()}});
      throw;
    }
    const auto output = result.status == 0 && !result.setup_failure
                            ? nlohmann::json::parse(result.output, nullptr, false)
                            : nlohmann::json{};
    if (!inspector_log_.empty()) {
      if (output.contains("products"))
        evidence["products"] = output.at("products");
      evidence["command_status"] = result.status;
      evidence["outcome"] = result.setup_failure ? "command_setup_failed"
                            : result.status == 0 ? "command_succeeded"
                                                 : "command_failed";
      if (result.setup_failure) {
        evidence["setup_stage"] = child::child_setup_stage_label(result.setup_failure->stage);
        evidence["setup_errno"] = result.setup_failure->error_number;
      }
      if (result.status != 0)
        evidence["detail"] = result.output.substr(0, 1024);
      append_acceptance_record(inspector_log_, std::move(evidence));
    }
    if ((report_failure || performance_observer_) &&
        (result.setup_failure || result.status != 0 || output.is_discarded())) {
      nlohmann::json failure{
        {"instrumentation_error", "GUI inspector command failed or returned invalid JSON"},
        {"command_status", result.status},
        {"output", result.output.substr(0, 1024)}};
      if (result.setup_failure)
        failure.update(
            {{"setup_stage", child::child_setup_stage_label(result.setup_failure->stage)},
             {"setup_errno", result.setup_failure->error_number}});
      return failed(std::move(failure));
    }
    if (performance_observer_ && !report_failure)
      if (auto issue = PerformanceAudit::inspector_failure(output))
        throw *issue;
    if (awaiting_start && !result.setup_failure && result.status != 0)
      return nullptr;
    INFO(result.output);
    REQUIRE_FALSE(result.setup_failure);
    REQUIRE(result.status == 0);
    REQUIRE_FALSE(output.is_discarded());
    return output;
  }

  [[nodiscard]] int status() const noexcept { return status_; }

  void interrupt() noexcept {
    control_write_.reset();
    signal_process(SIGINT);
  }

  [[nodiscard]] bool command_explore(const ExploreCommand command) noexcept {
    if (control_write_.get() < 0)
      return false;
    ssize_t written = -1;
    do {
      written = ::send(control_write_.get(), &command, sizeof(command), MSG_NOSIGNAL);
    } while (written < 0 && errno == EINTR);
    if (written == sizeof(command))
      return true;
    control_write_.reset();
    return false;
  }

  [[nodiscard]] std::optional<controller::ExploreAcceptanceGate::ControlObservation>
  receive_explore_event() noexcept {
    if (control_write_.get() < 0)
      return std::nullopt;
    using Observation = ExploreAcceptanceGate::ControlObservation;
    Observation event{};
    frontend_failure_ = {};
    ssize_t consumed = -1;
    do {
      consumed =
          ::recv(control_write_.get(), control_buffer_.data(), control_buffer_.size(), MSG_TRUNC);
    } while (consumed < 0 && errno == EINTR);
    if (consumed >= static_cast<ssize_t>(sizeof(event)) &&
        consumed <= static_cast<ssize_t>(control_buffer_.size())) {
      std::memcpy(&event, control_buffer_.data(), sizeof(event));
      const auto bytes = static_cast<std::size_t>(consumed) - sizeof(event);
      const bool failed = event.event == ExploreAcceptanceGate::ControlEvent::Frontend &&
                          event.slot == static_cast<std::uint64_t>(
                                            controller::contracts::IntegrationControlKind::Failed);
      if ((bytes == 0U || failed) && (!failed || event.staging_bytes != 0U)) {
        frontend_failure_ = {control_buffer_.data() + sizeof(event), bytes};
        return event;
      }
    }
    if (consumed == 1 &&
        static_cast<unsigned char>(control_buffer_[0]) ==
            static_cast<unsigned char>(ExploreAcceptanceGate::ControlEvent::InitialWait))
      return event;
    explore_control_closed_ = consumed == 0;
    control_write_.reset();
    return std::nullopt;
  }

  void retain_peer(const pid_t peer) {
    if (peer_group_ == peer && peer_pidfd_.get() >= 0)
      return;
    if (peer <= 0 || peer_group_ > 0)
      throw std::runtime_error("invalid Firefox peer custody transition");
    ScopedFd peer_pidfd{static_cast<int>(::syscall(SYS_pidfd_open, peer, 0U))};
    if (peer_pidfd.get() < 0)
      throw std::runtime_error(std::string{"failed to retain Firefox peer pidfd: "} +
                               std::strerror(errno));
    const pid_t group = ::getpgid(peer);
    if (group != peer)
      throw std::runtime_error("Firefox peer is not the leader of its isolated process group");
    peer_group_ = group;
    peer_pidfd_ = std::move(peer_pidfd);
  }

  [[nodiscard]] bool kill_peer(const pid_t peer) noexcept {
    if (peer <= 0 || peer != peer_group_ || peer_pidfd_.get() < 0)
      return false;
    return ::syscall(SYS_pidfd_send_signal, peer_pidfd_.get(), SIGKILL, nullptr, 0U) == 0 ||
           errno == ESRCH;
  }

  [[nodiscard]] pid_t segfault_peer() {
    const auto peer = browser_peer("before SIGSEGV");
    retain_peer(peer);
    const rlimit no_core{.rlim_cur = 0U, .rlim_max = 0U};
    if (::prlimit(peer, RLIMIT_CORE, &no_core, nullptr) != 0)
      throw std::runtime_error("failed to disable core dumps for the injected Firefox crash");
    if (::syscall(SYS_pidfd_send_signal, peer_pidfd_.get(), SIGSEGV, nullptr, 0U) != 0)
      throw std::runtime_error("failed to inject Firefox SIGSEGV");
    std::cout << "workspace-wayland: injected Firefox SIGSEGV pid=" << peer << '\n' << std::flush;
    return peer;
  }

  [[nodiscard]] pid_t retain_replacement_peer() {
    pollfd old{.fd = peer_pidfd_.get(), .events = POLLIN, .revents = 0};
    if (::poll(&old, 1U, 0) != 1 || (old.revents & POLLIN) == 0)
      throw std::runtime_error("replacement Firefox arrived before its predecessor exited");
    const auto predecessor = std::exchange(peer_group_, -1);
    peer_pidfd_.reset();
    const auto peer = browser_peer("after recovery");
    if (peer == predecessor)
      throw std::runtime_error("Firefox replacement reused the crashed process");
    retain_peer(peer);
    return peer;
  }

  [[nodiscard]] int reap() noexcept {
    if (!active())
      return status_;
    const auto terminal = reap_pidfd(pidfd_.get(), child_);
    if (!terminal.reaped)
      return -1;
    status_ = terminal.status;
    child_ = -1;
    pidfd_.reset();
    return status_;
  }

  [[nodiscard]] std::optional<int> reap_if_exited() noexcept {
    if (!active())
      return status_;
    int terminal = 0;
    pid_t result = -1;
    do {
      result = ::waitpid(child_, &terminal, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result != child_)
      return std::nullopt;
    status_ = terminal;
    child_ = -1;
    pidfd_.reset();
    return status_;
  }

  void terminate() noexcept {
    control_write_.reset();
    terminate_peer();
    if (child_ > 0) {
      static_cast<void>(::kill(-child_, SIGKILL));
      int terminal = 0;
      while (::waitpid(child_, &terminal, 0) < 0 && errno == EINTR) {
      }
      status_ = terminal;
      child_ = -1;
      pidfd_.reset();
    }
  }

private:
  bool performance_observer_{};
  bool prefer_copy_{};
  unsigned inspector_port_{};
  std::filesystem::path inspector_log_;

  [[nodiscard]] pid_t browser_peer(const std::string_view stage) const {
    std::string observed;
    pid_t selected = -1;
    // Replacement is spawned by the monitor thread. Linux exposes children per
    // task, so inspecting only the host's main thread would miss that process.
    for (const auto& task :
         std::filesystem::directory_iterator{"/proc/" + std::to_string(child_) + "/task"}) {
      std::ifstream children{task.path() / "children"};
      pid_t peer = -1;
      for (unsigned count = 0U; count < 32U && children >> peer; ++count) {
        const auto group = ::getpgid(peer);
        observed += " pid=" + std::to_string(peer) + " pgid=" + std::to_string(group);
        // Quiet acceptance launches no training/export subprocesses. Firefox is
        // the sole isolated child group; executable links are security-restricted.
        if (group != peer)
          continue;
        if (selected > 0 && selected != peer)
          throw std::runtime_error("multiple isolated browser-host child groups " + observed);
        selected = peer;
      }
    }
    if (selected > 0)
      return selected;
    throw std::runtime_error("packaged Firefox root is unavailable " + std::string{stage} +
                             "; host=" + std::to_string(child_) + observed);
  }

  void terminate_peer() noexcept {
    if (peer_group_ <= 0)
      return;
    const pid_t peer_group = std::exchange(peer_group_, -1);
    static_cast<void>(::kill(-peer_group, SIGKILL));
    if (peer_pidfd_.get() >= 0) {
      pollfd peer_exit{.fd = peer_pidfd_.get(), .events = POLLIN, .revents = 0};
      int ready = -1;
      do {
        ready = ::poll(&peer_exit, 1U, 1000);
      } while (ready < 0 && errno == EINTR);
    }
    peer_pidfd_.reset();
  }

  void signal_process(const int signal) noexcept {
    if (!active())
      return;
    if (::syscall(SYS_pidfd_send_signal, pidfd_.get(), signal, nullptr, 0U) != 0 && errno != ESRCH)
      static_cast<void>(::kill(child_, signal));
  }

  pid_t child_ = -1;
  ScopedFd pidfd_;
  pid_t peer_group_ = -1;
  ScopedFd peer_pidfd_;
  ScopedFd control_write_;
  std::array<char, sizeof(ExploreAcceptanceGate::ControlObservation) +
                       controller::contracts::kIntegrationFailureMaxBytes>
      control_buffer_;
  std::string_view frontend_failure_;
  bool explore_control_closed_ = false;
  int status_ = -1;
};

namespace {
const nlohmann::json* find_inspected_control(const nlohmann::json& layout, std::string_view id,
                                             std::string_view kind = {}) {
  for (const auto& node : layout.at("nodes"))
    if (node.at("id") == id && (kind.empty() || node.at("kind") == kind))
      return &node;
  return nullptr;
}

const nlohmann::json& inspected_control(const nlohmann::json& layout, std::string_view id,
                                        std::string_view kind = {}) {
  const auto* found = find_inspected_control(layout, id, kind);
  CAPTURE(id, kind);
  REQUIRE(found);
  return *found;
}

Bounds inspected_bounds(const nlohmann::json& node) {
  return Bounds::from_rect(node.at("bounds").get<std::array<double, 4>>());
}

Bounds inspected_bounds(const nlohmann::json& layout, std::string_view id) {
  return inspected_bounds(inspected_control(layout, id));
}

nlohmann::json resize_inspected_window(const BrowserHostProcess& process, int width, int height) {
  const auto measured = process.Inspect(
      {"resize", "--width", std::to_string(width), "--height", std::to_string(height)});
  auto layout = process.Inspect({"layout"});
  INFO("requested " << width << " × " << height << ", measured " << measured.dump());
  REQUIRE(measured.at("width") == layout.at("viewport").at(0));
  REQUIRE(measured.at("height") == layout.at("viewport").at(1));
  REQUIRE_FALSE(layout.at("truncated").get<bool>());
  return layout;
}

std::filesystem::path capture_inspected_window(const BrowserHostProcess& process,
                                               const std::string_view name) {
  nlohmann::json snapshot;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    const auto prefix = latest_wayland_artifact(
        attempt ? std::string(name) + "-retry-" + std::to_string(attempt) : std::string(name));
    snapshot = process.Inspect({"snapshot", "--out", prefix.string()});
    for (const auto field : {"png", "layout", "report"}) {
      REQUIRE(std::filesystem::file_size(snapshot.at(field).get<std::string>()) > 100U);
    }
    if (snapshot.at("stable").get<bool>())
      return snapshot.at("png").get<std::string>();
    // Each capture awaits real render callbacks. Preserve an unstable capture
    // and take a fresh image/layout pair after the concurrent UI change.
  }
  INFO("snapshot " << name << ": " << snapshot.dump());
  CHECK(snapshot.at("stable").get<bool>());
  return snapshot.at("png").get<std::string>();
}

void check_horizontal_alignment(const Bounds& first, const Bounds& second) {
  CAPTURE(first, second);
  CHECK(first.aligned_with(second));
}

void check_horizontal_containment(const Bounds& child, const Bounds& parent) {
  CAPTURE(child, parent);
  CHECK(parent.contains_horizontally(child));
}

// Compare CSS and clipped rectangles in screen space, separate from logical layout.
using InspectorRect = std::array<double, 4>;

void check_horizontal_alignment(const InspectorRect& first, const InspectorRect& second) {
  check_horizontal_alignment(Bounds::from_rect(first), Bounds::from_rect(second));
}

void check_horizontal_containment(const InspectorRect& child, const InspectorRect& parent) {
  check_horizontal_containment(Bounds::from_rect(child), Bounds::from_rect(parent));
}

std::optional<InspectorRect> visible_control(const nlohmann::json& layout, std::string_view id,
                                             std::string_view kind = {}) {
  const auto& rect = inspected_control(layout, id, kind).at("visible");
  if (rect.is_null())
    return std::nullopt;
  return rect.get<InspectorRect>();
}

const nlohmann::json* inspected_text(const nlohmann::json& layout, std::string_view text) {
  const auto& nodes = layout.at("nodes");
  const auto found = std::ranges::find_if(nodes, [&](const auto& node) {
    return node.at("kind") == "text" && node.at("text") == text && !node.at("visible").is_null();
  });
  return found == nodes.end() ? nullptr : &*found;
}

nlohmann::json inspect_script(const BrowserHostProcess& process, const std::filesystem::path& file,
                              const std::string& body, bool report_failure = false) {
  test::write_text_file(file, body);
  return process.Inspect({"script", "--script", file.string()}, false, report_failure);
}

nlohmann::json await_inspected_control(const BrowserHostProcess& process,
                                       const std::filesystem::path& directory, const char* id,
                                       std::string condition = "true") {
  return inspect_script(process, directory / "studio-view.js",
                        studio::await_layout_script(id, condition));
}

// Hold callbacks and further writes after a real socket write. Accept only a
// subsequent trusted FD offer that reaches the submitted canvas in that window.
class WithheldSourceEvidence final {
public:
  explicit WithheldSourceEvidence(
      std::initializer_list<std::pair<controller::PresentationSourceKind, std::string_view>>
          sources) {
    for (const auto& [kind, control] : sources)
      expected_.push_back({{"kind", std::to_string(controller::presentation_source_session(kind))},
                           {"control", control}});
  }

  void Start(const BrowserHostProcess& process, const std::filesystem::path& directory,
             bool collect_copies) {
    collect_copies_ = collect_copies;
    if (active_ || settled_ || (expected_.empty() && !collect_copies_))
      return;
    // The inspector serializes inputs; the packaged integration page owns every
    // callback and restored descriptor between this request and Finish.
    const auto setup = inspect_script(process, directory / "withheld-source-offers.js",
                                      "return window.mmltkIntegrationWithheld('start'," +
                                          nlohmann::json(expected_.dump()).dump() + "," +
                                          (collect_copies_ ? "true" : "false") + ");",
                                      true);
    if (auto failure = PerformanceAudit::inspector_failure(setup))
      throw *failure;
    if (setup != true)
      throw WorkloadIssue{WorkloadIssueKind::inspection_failure,
                          "Invalid workspace observer start reply", std::optional{setup}};
    active_ = true;
  }

  void Finish(const BrowserHostProcess& process, const std::filesystem::path& directory,
              SurfaceAudit& surfaces, const std::filesystem::path& log, bool probed,
              bool require_warmed, auto&& drain) {
    if (settled_ || (expected_.empty() && !collect_copies_ && !require_warmed))
      return;
    REQUIRE(active_);
    const auto progress = inspect_script(process, directory / "withheld-source-progress.js",
                                         "return window.mmltkIntegrationWithheld('read');", true);
    const auto reply = inspect_script(process, directory / "withheld-source-results.js",
                                      "return window.mmltkIntegrationWithheld('finish');", true);
    active_ = false;
    if (auto failure = WorkloadIssue::prefer(PerformanceAudit::inspector_failure(progress),
                                             PerformanceAudit::inspector_failure(reply)))
      throw *failure;
    const auto natural = [](const auto& value) {
      return value.is_number_integer() && value >= 0;
    };
    const auto time = [](const nlohmann::json& value) {
      return value.is_number() && std::isfinite(value.get<double>()) && value >= 0;
    };
    if (!progress.contains("completed") || !natural(progress.at("completed")) ||
        progress.at("completed") > expected_.size() || !progress.contains("holding") ||
        !progress.at("holding").is_boolean() || !progress.contains("overflow") ||
        !progress.at("overflow").is_boolean())
      throw WorkloadIssue{WorkloadIssueKind::inspection_failure,
                          "Malformed workspace observer progress", std::optional{progress}};
    // Drain independent physical traces after taking both page observations.
    drain();
    try {
      auto result = reply;
      const auto invalid = [&](const char* reason) {
        throw WorkloadIssue{WorkloadIssueKind::inspection_failure, reason, std::optional{reply}};
      };
      const auto& scale = result.at("device_pixel_ratio");
      if (!result.at("overflow").is_boolean() || !scale.is_number())
        invalid("Malformed workspace observer finish reply");
      PerformanceAudit::finish_workspace_encoder(result, scale.get<double>(), {});
      const auto trusted = [&](const nlohmann::json& frame) -> const nlohmann::json& {
        if (!frame.contains("selected_draw") && !frame.at("pass_records").empty() &&
            frame.at("pass_records").front().contains("products"))
          invalid("Missing selected workspace draw");
        const auto& product = frame.at("canvas_product");
        if (product.is_null())
          throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                              "No unambiguous submitted workspace draw", std::optional{reply}};
        if (!product.at("fd_verified").is_boolean() || !product.at("control").is_string())
          invalid("Malformed FD workspace product observation");
        REQUIRE(product.at("fd_verified") == true);
        return product;
      };
      INFO(reply.dump());
      if (std::ranges::any_of(expected_, [](const auto& entry) {
            return entry.at("control") == "explore.gallery.workspace";
          })) {
        if (!result.contains("withdrawal"))
          throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                              "Missing submitted canvas withdrawal", std::optional{reply}};
        const auto& closure = result.at("withdrawal");
        const auto &fd = closure.at("fd"), &prior = closure.at("prior"),
                   &retired = closure.at("retirement"), &empty = closure.at("empty");
        if (!fd.at("source").is_string() || !fd.at("through").is_string() ||
            !prior.at("source").is_string() || !prior.at("kind").is_string() ||
            !scalar(fd, "source") || !scalar(fd, "through") || !scalar(prior, "source") ||
            !scalar(prior, "kind") || !SurfaceAudit::valid_identity(textual(prior, "arena")) ||
            !SurfaceAudit::valid_identity(textual(retired, "arena")) ||
            !time(retired.at("after")) || !time(fd.at("after")) ||
            !time(empty.at("submitted_at")) || !natural(empty.at("submission")))
          invalid("Malformed submitted canvas withdrawal");
        CHECK(scalar(fd, "through") >= scalar(prior, "source"));
        CHECK(prior.at("kind") == fd.at("source"));
        CHECK(retired.at("arena") == prior.at("arena"));
        CHECK(retired.at("after") >= fd.at("after"));
        CHECK(empty.at("submitted_at") >= fd.at("after"));
        CHECK(empty.at("submission") > 0);
      }
      std::set<std::size_t> checked;
      for (const auto& frame : result.at("frames")) {
        if (!natural(frame.at("expected_index")) ||
            frame.at("expected_index") >= expected_.size() || !time(frame.at("withheld_at")) ||
            !time(frame.at("offered_at")) || !time(frame.at("submitted_at")))
          invalid("Malformed withheld workspace submission");
        const auto index = frame.at("expected_index").get<std::size_t>();
        const auto& product = trusted(frame);
        CHECK(checked.insert(index).second);
        CHECK(frame.at("canvas_image_draws") > 0);
        CHECK(frame.at("withheld_at") <= frame.at("offered_at"));
        CHECK(frame.at("offered_at") <= frame.at("submitted_at"));
        const auto work = surfaces.submitted_image_work(product);
        const auto& routes = surfaces.canvas_copy_coverage;
        const bool unavailable = process.prefers_copy() && routes.ready_direct &&
                                 !routes.ready_copy && !work.is_null() &&
                                 work.at("direct_sampling") == true;
        append_acceptance_record(
            log, {{"event", "acceptance.workspace.submitted_copy"},
                  {"frame", frame},
                  {"physical", work},
                  {"copy_preferred", process.prefers_copy()},
                  {"copy_route_unavailable", unavailable},
                  {"direct_route_unavailable", !process.prefers_copy() && routes.ready_copy &&
                                                   !routes.ready_direct && !work.is_null() &&
                                                   work.at("direct_sampling") == false}});
        REQUIRE_FALSE(work.is_null());
        CHECK(product.at("kind") == expected_.at(index).at("kind"));
        if (expected_.at(index).at("control") != "")
          CHECK(product.at("control") == expected_.at(index).at("control"));
      }
      if (collect_copies_) {
        const auto& copies = result.at("submitted_copies");
        if (!copies.is_array() || copies.size() > kAcceptanceSnapshotLimit ||
            !natural(result.at("evicted")))
          invalid("Malformed submitted copy inventory");
        nlohmann::json submitted{{"device_pixel_ratio", scale}, {"frames", copies}};
        PerformanceAudit::finish_workspace_encoder(submitted, scale.get<double>(), {});
        for (const auto& frame : submitted.at("frames"))
          trusted(frame);
        auto coverage = surfaces.observe_canvas_copies(submitted.at("frames"), probed,
                                                       result.at("evicted").get<std::uint64_t>());
        coverage["event"] = "acceptance.workspace.warmed_copy";
        append_acceptance_record(log, coverage);
        INFO(coverage.dump());
        if (require_warmed)
          REQUIRE((coverage.at("outcome") == "verified" ||
                   coverage.at("outcome") == "copy_route_unavailable"));
      }
      REQUIRE(result.at("overflow") == false);
      REQUIRE(progress.at("completed") == expected_.size());
      REQUIRE(result.at("frames").size() == expected_.size());
      settled_ = true;
    } catch (const nlohmann::json::exception& error) {
      throw WorkloadIssue{WorkloadIssueKind::inspection_failure, error.what(),
                          std::optional{reply}};
    } catch (const WorkloadIssue& failure) {
      // Derived copy inventories cover only part of this one original finish reply.
      throw WorkloadIssue{failure.kind, failure.reason, std::optional{reply}};
    }
  }

private:
  nlohmann::json expected_ = nlohmann::json::array();
  bool active_{}, settled_{}, collect_copies_{};
};

nlohmann::json inspect_workspace_encoder(const BrowserHostProcess& process,
                                         const std::filesystem::path& directory, double scale,
                                         std::optional<CanvasSubmission> held = {}) {
  auto observation =
      inspect_script(process, directory / "workspace-encoder.js",
                     "const physical=" + nlohmann::json(held.has_value()).dump() + R"JS(;
  return (async () => {
   const frames=[],restore=[];
   const deadline=performance.now()+9000;
   let timeout,animation;
   const result={device_pixel_ratio:devicePixelRatio,gpu_frame_time_ms:null,
    gpu_time_availability:"Packaged Iced device does not request timestamp queries."};
   try {
    if (window.mmltkInspector && !("observeWorkspace" in window.mmltkInspector)) {
     result.instrumentation_unavailable = "Packaged inspector has no workspace observation endpoint";
     return result;
    }
    window.mmltkInspector.observeWorkspace(frames,restore,result,()=>{},physical);
    await window.mmltkInspector.layout();
    await new Promise((resolve, reject) => {
     // Finish cleanup before the inspector's sandbox deadline if drawing stalls.
     timeout = setTimeout(() => reject(Error("Canvas redraw timed out")), Math.max(0, deadline - performance.now()));
     animation = requestAnimationFrame(() => { animation = requestAnimationFrame(resolve); });
    });
   } catch (error) {
    result.instrumentation_error = String(error);
   } finally {
    clearTimeout(timeout);
    if (animation !== undefined) cancelAnimationFrame(animation);
    for (const fn of restore.reverse()) fn();
   }
   result.frames = frames;
   return result;
  })();
 )JS",
                     true);
  PerformanceAudit::finish_workspace_encoder(observation, scale, held);
  return observation;
}

nlohmann::json held_control_key() {
  const nlohmann::json pause{{"type", "pause"}};
  return {{"type", "key"},
          {"id", "control"},
          {"actions",
           {pause,
            {{"type", "keyDown"}, {"value", "\uE009"}},
            pause,
            pause,
            {{"type", "keyUp"}, {"value", "\uE009"}}}}};
}

nlohmann::json inspect_actions(const BrowserHostProcess& process, const std::filesystem::path& file,
                               std::string_view source, const nlohmann::json& actions,
                               bool ctrl = false) {
  auto sources = nlohmann::json::array({{{"type", source}, {"id", source}, {"actions", actions}}});
  if (ctrl)
    sources.push_back(held_control_key());
  test::write_text_file(file, nlohmann::json{{"actions", sources}}.dump());
  return process.Inspect({"actions", "--actions", file.string()});
}

using KeyChord = std::initializer_list<std::string_view>;
constexpr KeyChord kTab{"\uE004"}, kShiftTab{"\uE008", "\uE004"};

nlohmann::json key_actions(std::initializer_list<KeyChord> chords) {
  auto keys = nlohmann::json::array();
  for (const auto& chord : chords) {
    for (const auto key : chord)
      keys.push_back({{"type", "keyDown"}, {"value", key}});
    for (const auto key : chord | std::views::reverse)
      keys.push_back({{"type", "keyUp"}, {"value", key}});
  }
  return keys;
}

nlohmann::json inspect_pointer(const BrowserHostProcess& process, const std::filesystem::path& file,
                               double x, double y, std::optional<int> button = {},
                               bool ctrl = false) {
  auto actions = nlohmann::json::array(
      {{{"type", "pointerMove"}, {"x", std::lround(x)}, {"y", std::lround(y)}}});
  if (button) {
    if (ctrl)
      actions.push_back({{"type", "pause"}});
    actions.push_back({{"type", "pointerDown"}, {"button", *button}});
    actions.push_back({{"type", "pointerUp"}, {"button", *button}});
  }
  return inspect_actions(process, file, "pointer", actions, ctrl);
}

nlohmann::json refocus_with_keyboard(const BrowserHostProcess& process,
                                     const std::filesystem::path& file) {
  return inspect_actions(process, file, "key", key_actions({kTab, kShiftTab}));
}

nlohmann::json inspect_tooltip(const BrowserHostProcess& process,
                               const std::filesystem::path& directory, std::string_view text) {
  auto layout = inspect_script(process, directory / "tooltip.js",
                               "const text = " + nlohmann::json(text).dump() + R"JS(;
  return (async () => {
    const until = performance.now() + 6000;
    for (;;) {
      const layout = await window.mmltkInspector.layout();
      if (layout.nodes.some(n => n.kind === "text" && n.text === text && n.visible)) return layout;
      if (performance.now() >= until) throw new Error("Tooltip did not appear: " + text);
      await new Promise(resolve => window.requestAnimationFrame(resolve));
    }
  })();
 )JS");
  REQUIRE_FALSE(layout.at("truncated").get<bool>());
  const auto* label = inspected_text(layout, text);
  REQUIRE(label);
  const auto& overlay = layout.at("nodes").at(label->at("parent").get<std::size_t>());
  const auto rect = overlay.at("css").get<InspectorRect>();
  REQUIRE(rect[0] >= 0.0);
  REQUIRE(rect[1] >= 0.0);
  REQUIRE(rect[0] + rect[2] <= layout.at("viewport").at(0).get<double>() + 0.01);
  REQUIRE(rect[1] + rect[3] <= layout.at("viewport").at(1).get<double>() + 0.01);
  return layout;
}

void check_inspected_columns(const nlohmann::json& layout, std::string_view page) {
  const bool explore = page == "explore";
  const auto viewport =
      layout.at("viewport").at(0).get<double>() / layout.at("scale").get<double>();
  const auto left =
      inspected_bounds(layout, explore ? "explore.pane.dataset_filters" : "workflow.setup");
  const auto center = inspected_bounds(
      layout, explore ? "explore.gallery.workspace" : "workflow.workspace_and_advanced");
  const auto right =
      inspected_bounds(layout, explore ? "explore.pane.dataset_details" : "workflow.diagnostics");
  const auto left_gap = center.x - left.x - left.width,
             right_gap = right.x - center.x - center.width;
  CHECK(left.width > 0.0);
  CHECK(right.width > 0.0);
  CHECK(center.width > std::max(left.width, right.width));
  CHECK(std::abs(right.x + right.width - left.x - std::max(1020.0, viewport)) < 1.0);
  CHECK(std::abs(left_gap - right_gap) < 1.0);
  CHECK(left_gap > 0.0);
  CHECK(right_gap > 0.0);
  if (!explore) {
    CHECK(left.width < right.width);
    const auto workspace = inspected_bounds(layout, "workflow.workspace");
    check_horizontal_containment(workspace, center);
    CHECK(std::abs(workspace.x - center.x) < 1.0);
    // Compare siblings inside the same scroller. A scrollbar only reserves width on overflow.
    if (page == "validate" || page == "predict" || page == "export") {
      const auto settings = inspected_bounds(layout, "workflow.advanced");
      const auto model = inspected_bounds(layout, std::string{page} + ".card.model");
      check_horizontal_containment(settings, left);
      check_horizontal_alignment(settings, model);
    } else {
      const auto content = page == "train" ? inspected_bounds(layout, "workflow.advanced") : center;
      check_horizontal_alignment(workspace, content);
    }
  }
  for (const auto id : {"navigation.explore", "navigation.settings", "navigation.status"}) {
    CHECK_FALSE(inspected_control(layout, id).at("visible").is_null());
  }
}

// Pick a complete CSS pixel inside the requested pane, outside nested wheel
// owners. A horizontal page wheel can pass through the vertical page scroller.
std::pair<long, long> inspected_wheel_target(const nlohmann::json& layout,
                                             const nlohmann::json& pane, bool horizontal = false) {
  REQUIRE(pane.at("kind") == "scrollable");
  REQUIRE_FALSE(pane.at("visible").is_null());
  std::vector<InspectorRect> free{pane.at("visible").get<InspectorRect>()}, remaining;
  const auto& nodes = layout.at("nodes");
  for (const auto& node : nodes) {
    if (node.at("visible").is_null() || &node == &pane ||
        (horizontal && node.at("id") == "application.page.scroll"))
      continue;
    const auto& id = node.at("id");
    if (node.at("kind") != "scrollable" && node.at("kind") != "text_input" &&
        id != "workflow.visual.workspace" &&
        !(id.is_string() && id.get_ref<const std::string&>().ends_with(".track")))
      continue;
    const auto* owner = &node;
    while (owner != &pane && !owner->at("parent").is_null())
      owner = &nodes.at(owner->at("parent").get<std::size_t>());
    if (owner != &pane)
      continue;
    const auto occupied = node.at("visible").get<InspectorRect>();
    remaining.clear();
    for (const auto& box : free) {
      const double left = std::max(box[0], occupied[0]),
                   right = std::min(box[0] + box[2], occupied[0] + occupied[2]);
      const double top = std::max(box[1], occupied[1]),
                   bottom = std::min(box[1] + box[3], occupied[1] + occupied[3]);
      if (left >= right || top >= bottom) {
        remaining.push_back(box);
        continue;
      }
      if (top > box[1])
        remaining.push_back({box[0], box[1], box[2], top - box[1]});
      if (bottom < box[1] + box[3])
        remaining.push_back({box[0], bottom, box[2], box[1] + box[3] - bottom});
      if (left > box[0])
        remaining.push_back({box[0], top, left - box[0], bottom - top});
      if (right < box[0] + box[2])
        remaining.push_back({right, top, box[0] + box[2] - right, bottom - top});
    }
    free.swap(remaining);
  }
  const auto best = std::ranges::max_element(
      free, {}, [](const InspectorRect& box) { return std::min(box[2], box[3]); });
  INFO("Wheel owner " << pane.dump());
  REQUIRE(best != free.end());
  REQUIRE(std::min((*best)[2], (*best)[3]) >= 2.0);
  return {std::lround((*best)[0] + (*best)[2] / 2.0), std::lround((*best)[1] + (*best)[3] / 2.0)};
}

std::vector<std::string> inspected_scroll(const nlohmann::json& layout, const nlohmann::json& pane,
                                          double dx, double dy) {
  const auto [x, y] = inspected_wheel_target(layout, pane, dx != 0.0);
  return {"scroll",
          "--x",
          std::to_string(x),
          "--y",
          std::to_string(y),
          "--dx",
          std::to_string(std::lround(dx)),
          "--dy",
          std::to_string(std::lround(dy))};
}

double vertical_offset(const nlohmann::json& layout, std::string_view pane) {
  return inspected_control(layout, pane, "scrollable").at("scroll").at(1).get<double>();
}

void restore_vertical_offset(const BrowserHostProcess& process, nlohmann::json& layout,
                             std::string_view pane, double original) {
  const double delta = original - vertical_offset(layout, pane);
  if (std::abs(delta) >= 1.0)
    layout = process.Inspect(inspected_scroll(layout, inspected_control(layout, pane, "scrollable"),
                                              0, original == 0.0 ? -50000.0 : delta));
  CHECK(std::abs(original - vertical_offset(layout, pane)) < 1.0);
}

nlohmann::json setup_at_start(const BrowserHostProcess& process, const nlohmann::json& layout) {
  const char* id = find_inspected_control(layout, "workflow.setup.scroll")
                       ? "workflow.setup.scroll"
                       : "application.page.scroll";
  const auto result =
      process.Inspect(inspected_scroll(layout, inspected_control(layout, id), 0, -50000));
  CHECK(inspected_control(result, id).at("scroll").at(1) == 0);
  return result;
}
}  // namespace

nlohmann::json studio::reveal(Inspector inspect, nlohmann::json layout, const char* id) {
  std::set<InspectorRect> attempted;
  for (;;) {
    const auto& node = inspected_control(layout, id);
    const auto target = node.at("css").get<InspectorRect>();
    REQUIRE(target[2] > 0.0);
    REQUIRE(target[3] > 0.0);
    if (!node.at("visible").is_null()) {
      const auto visible = node.at("visible").get<InspectorRect>();
      if (visible[2] >= target[2] - 1 && visible[3] >= target[3] - 1)
        return layout;
    }
    INFO("Revealing " << id << " at " << node.dump());
    REQUIRE(attempted.insert(target).second);
    auto parent = node.at("parent");
    bool moved = false;
    while (!parent.is_null()) {
      const auto index = parent.get<std::size_t>();
      const auto& ancestor = layout.at("nodes").at(index);
      parent = ancestor.at("parent");
      if (ancestor.at("kind") != "scrollable" || ancestor.at("visible").is_null())
        continue;
      const auto clip = ancestor.at("css").get<InspectorRect>();
      const auto delta = [&](std::size_t axis) {
        const double start = target[axis] - clip[axis],
                     end = start + target[axis + 2] - clip[axis + 2];
        return start < -1.0 || end > 1.0 ? (start + end) / 2.0 : 0.0;
      };
      const auto dx = delta(0), dy = delta(1);
      if (dx == 0.0 && dy == 0.0)
        continue;
      auto next = inspect(inspected_scroll(layout, ancestor, dx, dy));
      const auto& owner_id = ancestor.at("id");
      const auto& recipient = owner_id.is_string()
                                  ? inspected_control(next, owner_id.get_ref<const std::string&>())
                                  : next.at("nodes").at(index);
      REQUIRE(recipient.at("id") == owner_id);
      REQUIRE(recipient.at("kind") == "scrollable");
      const auto before = ancestor.at("scroll").get<std::array<double, 2>>(),
                 after = recipient.at("scroll").get<std::array<double, 2>>();
      if (before == after)
        continue;
      REQUIRE(((after[0] - before[0]) * dx > 0.0 || (after[1] - before[1]) * dy > 0.0));
      layout = std::move(next);
      moved = true;
      break;
    }
    REQUIRE(moved);
  }
}

namespace {
nlohmann::json reveal_inspected_control(const BrowserHostProcess& process, nlohmann::json layout,
                                        const char* id) {
  return studio::reveal(
      [&](std::vector<std::string> input) { return process.Inspect(std::move(input)); },
      std::move(layout), id);
}

void copy_focused_selection(const BrowserHostProcess& process,
                            const std::filesystem::path& actions) {
  const auto key = [](const char* type, const char* value) {
    return nlohmann::json{{"type", type}, {"value", value}};
  };
  inspect_actions(process, actions, "key",
                  {key("keyDown", "\uE009"), key("keyDown", "a"), key("keyUp", "a"),
                   key("keyDown", "c"), key("keyUp", "c"), key("keyUp", "\uE009")});
}

constexpr std::array kCropEditors{"live.crop.width", "live.crop.height", "live.crop.x",
                                  "live.crop.y"};

nlohmann::json read_crop_fields(const BrowserHostProcess& process, const nlohmann::json& layout) {
  constexpr std::string_view prefix = "live.crop.";
  for (const auto* id : kCropEditors) {
    if (!find_inspected_control(layout, id, "text_input"))
      throw std::runtime_error(std::string{"Expected a crop input at "} + id);
  }
  auto values = nlohmann::json::object();
  const auto* tree = &layout;
  nlohmann::json moved;
  for (auto it = kCropEditors.begin(); it != kCropEditors.end();) {
    if (!visible_control(*tree, *it, "text_input")) {
      moved = reveal_inspected_control(process, *tree, *it);
      tree = &moved;
    }
    auto ids = nlohmann::json::array();
    do {
      ids.push_back(*it++);
    } while (it != kCropEditors.end() && visible_control(*tree, *it, "text_input"));
    const auto group = process.Inspect({"copy-fields", "--ids", ids.dump()});
    for (const auto& id : ids) {
      const auto& name = id.get_ref<const std::string&>();
      values[name.substr(prefix.size())] = group.at(name);
    }
  }
  return values;
}

std::vector<backend::media::live::LiveCropPlacement> signed_screen_placements(bool refused) {
  std::vector<backend::media::live::LiveCropPlacement> placements{
    {0, -100, {256, 256}}, {-288, 205, {256, 256}}, {288, 205, {256, 256}}};
  if (refused) {
    placements.front().x = std::numeric_limits<std::int32_t>::min();
    placements.back().x = std::numeric_limits<std::int32_t>::max();
  }
  return placements;
}

Bounds fully_visible_control(const nlohmann::json& layout, std::string_view id,
                             std::string_view kind = {}) {
  const auto& node = inspected_control(layout, id, kind);
  INFO(id);
  REQUIRE_FALSE(node.at("visible").is_null());
  const auto visible = Bounds::from_rect(node.at("visible").get<InspectorRect>());
  const auto screen = Bounds::from_rect(node.at("css").get<InspectorRect>());
  CAPTURE(visible, screen);
  CHECK(visible.contains(screen));
  return inspected_bounds(node);
}

void check_crop_actions(const nlohmann::json& layout, std::string_view trailing_text = {}) {
  const auto strip = inspected_bounds(layout, "live.crop.strip");
  const auto fields = inspected_bounds(layout, "live.crop.fields");
  const auto select = inspected_bounds(layout, "live.crop.select");
  const auto* last = trailing_text.empty() ? find_inspected_control(layout, "live.crop.center")
                                           : inspected_text(layout, trailing_text);
  REQUIRE(last);
  const auto end = inspected_bounds(*last);
  const bool processing = find_inspected_control(layout, "live.crop.begin") != nullptr;
  const auto first =
      fully_visible_control(layout, processing ? "live.crop.undo" : "live.crop.reset");
  const auto second =
      fully_visible_control(layout, processing ? "live.crop.begin" : "live.crop.apply");
  const std::array row{fields, first, second};
  CAPTURE(strip, fields, select, end, first, second);
  CHECK(strip.contains_separated({row}));
  const auto check_gap = [](const Bounds& left, const Bounds& right) {
    const auto gap = right.x - left.x - left.width;
    CHECK(gap >= 4.0 - 0.01);
    CHECK(gap <= 10.0 + 0.01);
  };
  check_gap(fields, first);
  check_gap(first, second);
  CHECK(std::abs(first.y - fields.y) < 1.0);
  CHECK(std::abs(first.y - second.y) < 1.0);
  // Both field bounds translate together when scrolled. Their span is the
  // required content width even when Center is outside the viewport.
  const auto content_width = end.x + end.width - select.x;
  if (content_width + first.width + second.width + 8.0 <= strip.width) {
    CHECK(fields.contains(select));
    CHECK(fields.contains(end));
    check_gap(end, first);
  }
}

void check_narrow_crop_focus(const BrowserHostProcess& process,
                             const std::filesystem::path& directory,
                             const std::array<int, 2>& initial) {
  constexpr std::array narrow{1020, 600};
  constexpr std::array leading{"live.crop.select", "live.crop.add", "live.crop.remove"};
  constexpr std::array actions{"live.crop.center", "live.crop.reset", "live.crop.apply"};
  auto layout = resize_inspected_window(process, narrow[0], narrow[1]);
  REQUIRE(layout.at("viewport") == narrow);
  const auto pinned = inspected_bounds(layout, actions.back());
  const auto offset = [&] {
    return inspected_control(layout, "live.crop.fields", "scrollable")
        .at("scroll")
        .at(0)
        .get<double>();
  };
  const auto check_position = [&](std::string_view id, std::string_view kind) {
    fully_visible_control(layout, id, kind);
    check_crop_actions(layout);
    check_horizontal_alignment(pinned, inspected_bounds(layout, actions.back()));
  };
  const auto check_focus = [&](std::string_view id, std::string_view kind) {
    INFO(id);
    REQUIRE(inspected_control(layout, id, "focusable").at("focused") == true);
    check_position(id, kind);
  };
  const auto traverse = [&](const nlohmann::json& keys, auto ids,
                            std::string_view kind = "focusable") {
    for (const auto id : ids) {
      layout = inspect_actions(process, directory / "crop-tab.json", "key", keys);
      check_focus(id, kind);
    }
  };
  layout = process.Inspect({"click", "--id", kCropEditors.front()});
  check_focus(kCropEditors.front(), "text_input");
  const auto tab = key_actions({kTab});
  traverse(tab, kCropEditors | std::views::drop(1), "text_input");
  traverse(tab, actions);
  const auto forward = offset();
  REQUIRE(forward > 0.0);
  capture_inspected_window(process, "signed-crops/narrow-actions");
  const auto shift_tab = key_actions({kShiftTab});
  traverse(shift_tab, actions | std::views::reverse | std::views::drop(1));
  traverse(shift_tab, kCropEditors | std::views::reverse, "text_input");
  traverse(shift_tab, leading | std::views::reverse);
  const auto reverse = offset();
  REQUIRE(reverse < forward);
  // Only the wheel checks may scroll on behalf of the target.
  const auto wheel_to = [&](const char* id) {
    layout = reveal_inspected_control(process, std::move(layout), id);
    check_position(id, "focusable");
    return offset();
  };
  const auto center = wheel_to(actions.front());
  REQUIRE(center > reverse);
  const auto selector = wheel_to(leading.front());
  REQUIRE(selector < center);
  layout = resize_inspected_window(process, initial[0], initial[1]);
  REQUIRE(layout.at("viewport") == initial);
  check_crop_actions(layout);
}

auto inspected_click(const BrowserHostProcess& process) {
  return [&process](const std::string& id) {
    reveal_inspected_control(process, process.Inspect({"layout"}), id.c_str());
    return process.Inspect({"click", "--id", id});
  };
}

void inspect_signed_screen_crops(const BrowserHostProcess& process,
                                 const std::filesystem::path& directory,
                                 const std::filesystem::path& evidence, std::uint64_t step) {
  REQUIRE(step <= 4);
  const auto click = inspected_click(process);
  if (step == 3) {
    controller::contracts::GuiSettingsState saved;
    REQUIRE(controller::contracts::load_gui_settings_file(
        (directory / ".mmltk-data/gui.json").string(), saved));
    auto expected = signed_screen_placements(false);
    expected.front().route = {1, {"person"}};
    REQUIRE(saved.workflows.live.capture_regions == expected);
    reveal_inspected_control(process, process.Inspect({"layout"}), "live.profile.name");
    process.Inspect({"type", "--id", "live.profile.name", "--text", "Signed crops"});
    capture_inspected_window(process, "signed-crops/profile-save");
    click("live.profile.save");
    return;
  }
  const bool refused = step == 0;
  auto layout = process.Inspect({"layout"});
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.undo"));
  REQUIRE((find_inspected_control(layout, "live.crop.apply", "focusable") != nullptr) == !refused);
  if (refused)
    check_crop_actions(layout, "Crops must fit. Overlap requires different slots.");
  const auto placements = signed_screen_placements(refused);
  auto ordered = nlohmann::json::array();
  for (std::size_t i = 0; i < placements.size(); ++i) {
    layout = click("live.crop.select");
    REQUIRE((find_inspected_control(layout, "live.crop.cancel") != nullptr) == !refused);
    for (std::size_t choice = 0; choice < placements.size(); ++choice)
      REQUIRE(find_inspected_control(layout, "live.crop.select." + std::to_string(choice)));
    REQUIRE_FALSE(find_inspected_control(layout, "live.crop.select.3"));
    layout = click("live.crop.select." + std::to_string(i));
    const auto fields = read_crop_fields(process, layout);
    const auto& p = placements[i];
    REQUIRE(fields == nlohmann::json{{"x", std::to_string(p.x)},
                                     {"y", std::to_string(p.y)},
                                     {"width", std::to_string(p.extent.width)},
                                     {"height", std::to_string(p.extent.height)}});
    ordered.push_back(fields);
    capture_inspected_window(
        process, "signed-crops/step-" + std::to_string(step) + "-crop-" + std::to_string(i));
  }
  append_acceptance_record(evidence, {{"event", "acceptance.screen.signed_crops"},
                                      {"step", step},
                                      {"refused", refused},
                                      {"fields", ordered}});
  const auto select = [&](unsigned index) {
    click("live.crop.select");
    click("live.crop.select." + std::to_string(index));
  };
  if (refused) {
    select(0);
    process.Inspect({"type", "--id", "live.crop.x", "--text", "0"});
    layout = process.Inspect({"layout"});
    REQUIRE_FALSE(find_inspected_control(layout, "live.crop.apply", "focusable"));
    select(2);
    process.Inspect({"type", "--id", "live.crop.x", "--text", "288"});
  } else if (step == 1 || step == 2) {
    select(0);
    process.Inspect({"type", "--id", "live.crop.x", "--text", "64"});
  }
  select(0);
  layout = process.Inspect({"layout"});
  REQUIRE(find_inspected_control(layout, "live.crop.slot"));
  if (refused) {
    click("live.crop.slot");
    layout = click("live.crop.slot.1");
    REQUIRE(find_inspected_control(layout, "live.crop.overlay.0.slot.1"));
    reveal_inspected_control(process, layout, "live.crop.class-name");
    process.Inspect({"type", "--id", "live.crop.class-name", "--text", "person"});
    layout = click("live.crop.class-add");
  } else {
    REQUIRE(find_inspected_control(layout, "live.crop.overlay.0.slot.1"));
    layout = click("live.crop.classes");
    REQUIRE(find_inspected_control(layout, "live.crop.class.person"));
    click("live.crop.class.person");
    if (step == 1 || step == 2) {
      click("live.crop.slot");
      layout = click("live.crop.slot.0");
      REQUIRE(find_inspected_control(layout, "live.crop.overlay.0.slot.0"));
    } else {
      layout = click("live.crop.reset");
    }
  }
  REQUIRE(find_inspected_control(layout, "live.crop.apply", "focusable"));
  check_crop_actions(layout);
  capture_inspected_window(process, "signed-crops/step-" + std::to_string(step) + "-draft");
  if (step == 2) {
    check_narrow_crop_focus(process, directory, layout.at("viewport").get<std::array<int, 2>>());
    layout = click("live.crop.select");
    REQUIRE(find_inspected_control(layout, "live.crop.cancel"));
    click("live.crop.cancel");
  } else if (step != 4) {
    click("live.crop.apply");
    check_crop_actions(await_inspected_control(process, directory, "live.crop.begin"));
  }
}

void inspect_builtin_live_profile(const BrowserHostProcess& process,
                                  const std::filesystem::path& directory) {
  const auto click = inspected_click(process);
  click("live.profile.select");
  auto layout = click("live.profile.preset.Xbox 1080p — Four crops");
  REQUIRE(find_inspected_control(layout, "live.profile.builtin"));
  click("live.profile.load");
  constexpr auto settled =
      "layout.nodes.some(n => n.id === 'live.slot.0' && n.kind === 'focusable')";
  layout = await_inspected_control(process, directory, "live.slot.2", settled);
  REQUIRE(find_inspected_control(layout, "live.primary.start"));
  REQUIRE_FALSE(find_inspected_control(layout, "live.primary.stop"));
  controller::contracts::GuiSettingsState saved;
  REQUIRE(controller::contracts::load_gui_settings_file(
      (directory / ".mmltk-data/gui.json").string(), saved));
  const auto& live = saved.workflows.live;
  REQUIRE(live.source == backend::media::live::LiveSource::Screen);
  REQUIRE(live.enable_model);
  REQUIRE(live.other_models.size() == 2);
  REQUIRE(live.capture_regions.size() == 4);
  REQUIRE(live.capture_regions[0].route == backend::media::live::LiveCropRoute{0, {"person"}});
  REQUIRE(live.capture_regions[2].route == live.capture_regions[0].route);
  REQUIRE(live.capture_regions[1].route.slot == 1);
  REQUIRE(live.capture_regions[3].route.slot == 2);
  REQUIRE(live.samples.learning_crop == 1);
  reveal_inspected_control(process, layout, "live.slot.2");
  capture_inspected_window(process, "signed-crops/builtin");
  click("live.profile.save");
  await_inspected_control(
      process, directory, "live.slot.2",
      "layout.nodes.every(n => n.id !== 'live.profile.builtin') && layout.nodes.some(n => n.id === "
      "'live.profile.load' && n.kind === 'focusable')");
  REQUIRE(std::filesystem::is_regular_file(
      directory / ".mmltk-data/live-profiles/Xbox 1080p — Four crops copy.json"));
  click("live.slot.add");
  layout = await_inspected_control(process, directory, "live.slot.3", settled);
  REQUIRE_FALSE(find_inspected_control(layout, "live.slot.add", "focusable"));
  click("live.slot.remove");
  layout = await_inspected_control(process, directory, "live.slot.0",
                                   "layout.nodes.every(n => n.id !== 'live.slot.3')");
  REQUIRE(find_inspected_control(layout, "live.slot.2"));
  click("live.panel.Samples");
  constexpr auto crop_ready =
      "layout.nodes.some(n => n.id === 'live.samples.crop' && n.kind === 'focusable')";
  for (const auto crop : {1, 0, 2, 3, 4}) {
    CAPTURE(crop);
    if (crop != 1) {
      layout = click("live.samples.crop");
      for (int choice = 0; choice <= 4; ++choice)
        REQUIRE(find_inspected_control(layout, std::format("live.samples.crop.{}", choice)));
      click(std::format("live.samples.crop.{}", crop).c_str());
    }
    const auto id =
        crop ? std::format("live.samples.profile.{}", crop) : "live.samples.size.Capture";
    layout = await_inspected_control(process, directory, id.c_str(), crop_ready);
    CHECK((find_inspected_control(layout, "live.samples.resize.Stretch") != nullptr) ==
          (crop == 0));
    CHECK((find_inspected_control(layout, "live.samples.size.Capture") != nullptr) == (crop == 0));
  }
  reveal_inspected_control(process, layout, "live.samples.profile.4");
  capture_inspected_window(process, "signed-crops/hud-sample");
  const auto choose_profile = [&](const char* page, const char* option) {
    click(std::format("navigation.{}", page).c_str());
    const auto id = std::format("{}.profile.{}", page, option);
    await_inspected_control(process, directory, id.c_str(),
                            "layout.nodes.some(n => n.id === id && n.kind === 'focusable')");
    click(id.c_str());
    const auto details = std::format("{}.profile.details.{}", page, option);
    auto result = await_inspected_control(
        process, directory, details.c_str(),
        "layout.nodes.some(n => n.id === '" + id + "' && n.kind === 'focusable')");
    reveal_inspected_control(process, std::move(result), details.c_str());
    capture_inspected_window(process, std::format("signed-crops/{}-profile", page));
  };
  choose_profile("train", "scope");
  choose_profile("annotate", "hud");
  REQUIRE(controller::contracts::load_gui_settings_file(
      (directory / ".mmltk-data/gui.json").string(), saved));
  const auto& train = saved.workflows.train;
  const auto& annotate = saved.workflows.annotate;
  REQUIRE(train.learning_profile == "scope");
  REQUIRE(annotate.learning_profile == "hud");
  CHECK(train.request.preset_name == rf::learning_profile(train.learning_profile).preset_name);
  CHECK(annotate.preset_name == rf::learning_profile(annotate.learning_profile).preset_name);
  CHECK(train.request.train_compiled_path == "./compiled-xbox/scope/train.bin");
  CHECK(train.request.val_compiled_path == "./compiled-xbox/scope/val.bin");
  CHECK(train.request.resume_path.empty());
  CHECK(saved.workflows.live.samples.learning_crop == 4);
  click("navigation.live");
}

void check_model_title(const BrowserHostProcess& process, const std::filesystem::path& directory,
                       nlohmann::json layout) {
  constexpr auto filename = test::WorkflowWaylandInputs::checkpoint_filename;
  const auto* label = inspected_text(layout, filename);
  REQUIRE(label);
  const auto text = label->at("visible").get<InspectorRect>();
  const auto card = inspected_control(layout, "train.card.model").at("css").get<InspectorRect>();
  CHECK(text[0] >= card[0]);
  CHECK(label->at("css")[0].get<double>() + label->at("css")[2].get<double>() <=
        card[0] + card[2] + 1);
  const auto chooser =
      inspected_control(layout, "train.model.choose").at("visible").get<InspectorRect>();
  const auto actions = directory / "model-actions.json";
  inspect_pointer(process, actions, chooser[0] + chooser[2] / 2, chooser[1] + chooser[3] / 2);
  inspect_tooltip(process, directory, std::string{"Choose preset · "} + filename);
  capture_inspected_window(process, "studio-redesign/model-filename-tooltip");
  const auto start = inspected_control(layout, "train.primary").at("css");
  const auto options = inspected_control(layout, "train.dataset.options").at("css");
  layout = inspect_pointer(process, actions, text[0] + text[2] / 2, text[1] + text[3] / 2, 0);
  const auto presets =
      inspected_control(layout, "train.model.presets").at("css").get<InspectorRect>();
  CHECK(presets[2] <= card[2]);
  CHECK(presets[3] > 0);
  CHECK(presets[1] >= chooser[1] + chooser[3] - 1);
  CHECK(inspected_control(layout, "train.card.model").at("css").get<InspectorRect>() == card);
  capture_inspected_window(process, "studio-redesign/model-dropdown");
  CHECK(inspected_control(layout, "train.primary").at("css") == start);
  CHECK(inspected_control(layout, "train.dataset.options").at("css") == options);
  // The model name opens the catalog. Its first row exposes the full selectable filename.
  const auto& nodes = layout.at("nodes");
  const auto name = std::ranges::find_if(nodes, [&](const nlohmann::json& node) {
    if (node.at("kind") != "text" || node.at("text") != filename || node.at("visible").is_null())
      return false;
    const auto row = node.at("visible").get<InspectorRect>();
    return row[1] >= presets[1] && row[1] + row[3] <= presets[1] + presets[3];
  });
  REQUIRE(name != nodes.end());
  const auto row = name->at("visible").get<InspectorRect>();
  check_horizontal_containment(row, presets);
  inspect_pointer(process, actions, row[0] + row[2] / 2, row[1] + row[3] / 2, 0);
  copy_focused_selection(process, actions);
  CHECK(inspect_script(process, directory / "clipboard.js",
                       "return navigator.clipboard.readText();") == filename);
  layout = process.Inspect({"click", "--id", "train.model.choose"});
  CHECK_FALSE(find_inspected_control(layout, "train.model.presets"));
}

void check_compact_timing(const nlohmann::json& layout) {
  const auto timing = inspected_bounds(layout, "live.card.ttd");
  const auto inspector = inspected_bounds(layout, "live.card.tools");
  CHECK(timing.y + timing.height <= inspector.y);
  const auto title_bounds = inspected_bounds(layout, "live.ttd.title");
  const auto& nodes = layout.at("nodes");
  // Timing rows below the fold still have to lay out correctly.
  const auto text_box = [&](const auto& match) {
    const auto it = std::ranges::find_if(nodes, [&](const nlohmann::json& node) {
      return node.at("kind") == "text" && match(node);
    });
    REQUIRE(it != nodes.end());
    const auto box = inspected_bounds(*it);
    REQUIRE(std::min(box.width, box.height) > 0.0);
    return box;
  };
  const auto title = text_box([](const auto& node) { return node.at("text") == "Frame timing"; });
  check_horizontal_containment(title, title_bounds);
  check_horizontal_containment(title_bounds, timing);
  CHECK(title.y >= title_bounds.y - 1.0);
  CHECK(title.y + title.height <= title_bounds.y + title_bounds.height + 1.0);
  std::optional<double> right;
  double bottom = title_bounds.y + title_bounds.height;
  for (const char* label :
       {"Time between frames", "Time before detect", "Time to detect", "Time to post process",
        "Time to screen", "Frame budget post detect", "Frame budget post processing",
        "Frame budget post display", "Display frames behind"}) {
    INFO(label);
    const auto caption = text_box([&](const auto& n) { return n.at("text") == label; });
    const auto amount = text_box([&](const nlohmann::json& n) {
      if (n.at("text") == label || n.at("text") == "")
        return false;
      const auto part = inspected_bounds(n);
      return part.x > caption.x && part.x < timing.x + timing.width &&
             std::abs(part.y + part.height / 2.0 - caption.y - caption.height / 2.0) <= 1.0;
    });
    check_horizontal_containment(caption, timing);
    check_horizontal_containment(amount, timing);
    CHECK(caption.y >= bottom - 1);
    CHECK(amount.x >= caption.x + caption.width - 1);
    CHECK(std::abs((amount.y + amount.height / 2) - (caption.y + caption.height / 2)) <= 1);
    if (right)
      CHECK(std::abs(*right - amount.x - amount.width) <= 1);
    right = amount.x + amount.width;
    bottom = std::max(caption.y + caption.height, amount.y + amount.height);
  }
  CHECK(bottom <= timing.y + timing.height);
  CHECK_FALSE(find_inspected_control(layout, "live.ttd.details"));
}

nlohmann::json inspect_wheel(const BrowserHostProcess& process,
                             const std::filesystem::path& actions, int x, int y, int dy,
                             bool ctrl) {
  const nlohmann::json wheel{{"type", "scroll"}, {"x", x}, {"y", y}, {"deltaX", 0}, {"deltaY", dy}};
  const nlohmann::json pause{{"type", "pause"}};
  const auto move = [](int pointer_x, int pointer_y) {
    return nlohmann::json{{"type", "pointerMove"}, {"x", pointer_x}, {"y", pointer_y}};
  };
  nlohmann::json sources = nlohmann::json::array();
  sources.push_back({{"type", "pointer"},
                     {"id", "pointer"},
                     {"actions", {move(x, ctrl ? 1 : y), pause, move(x, y)}}});
  if (ctrl)
    sources.push_back(held_control_key());
  sources.push_back(
      {{"type", "wheel"}, {"id", "wheel"}, {"actions", {pause, pause, pause, wheel}}});
  test::write_text_file(actions,
                        nlohmann::json{{"actions", sources}, {"verifyWheel", ctrl}}.dump());
  return process.Inspect({"actions", "--actions", actions.string()});
}

void apply_single_screen_crop(const BrowserHostProcess& process,
                              const std::filesystem::path& directory) {
  auto layout = process.Inspect({"layout"});
  const auto click = [&](const char* id) {
    layout = process.Inspect({"click", "--id", id});
  };
  const auto rectangle = [&] {
    return inspected_control(layout, "live.crop.rectangle").at("css").get<InspectorRect>();
  };
  const auto first = rectangle();
  click("live.crop.select");
  REQUIRE(find_inspected_control(layout, "live.crop.select.2"));
  click("live.crop.select.1");
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.select.1"));
  REQUIRE(rectangle() != first);
  for (int count = 3; count > 0; --count)
    click("live.crop.remove");
  const auto check_absent = [&](const char* id) {
    INFO(id);
    REQUIRE_FALSE(find_inspected_control(layout, id));
  };
  for (const auto* id : kCropEditors)
    check_absent(id);
  for (const auto* id :
       {"live.crop.center", "live.crop.rectangle", "live.crop.handle.nw", "live.crop.handle.n",
        "live.crop.handle.ne", "live.crop.handle.e", "live.crop.handle.se", "live.crop.handle.s",
        "live.crop.handle.sw", "live.crop.handle.w"})
    check_absent(id);
  REQUIRE(find_inspected_control(layout, "live.crop.apply", "focusable"));
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.begin"));
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.undo"));
  check_crop_actions(layout, "Full source");
  click("live.crop.select");
  REQUIRE(find_inspected_control(layout, "live.crop.cancel"));
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.select.0"));
  click("live.crop.select");
  click("live.crop.add");
  REQUIRE(rectangle()[2] > 0);
  REQUIRE(find_inspected_control(layout, kCropEditors.front()));
  REQUIRE(find_inspected_control(layout, "live.crop.apply", "focusable"));
  click("live.crop.add");
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.apply", "focusable"));
  click("live.crop.remove");
  REQUIRE(find_inspected_control(layout, "live.crop.apply", "focusable"));
  click("live.crop.select");
  REQUIRE(find_inspected_control(layout, "live.crop.select.0"));
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.select.1"));
  click("live.crop.select.0");
  check_crop_actions(layout);
  click("live.crop.apply");
  check_crop_actions(await_inspected_control(process, directory, "live.crop.begin"));
}

void check_stopped_live_preview(const BrowserHostProcess& process,
                                const std::filesystem::path& directory) {
  const auto layout = await_inspected_control(process, directory, "live.last-frame.show");
  REQUIRE(inspected_bounds(layout, "live.preview.stopped")
              .contains(inspected_bounds(layout, "live.last-frame.show")));
  REQUIRE_FALSE(find_inspected_control(layout, "workflow.visual.workspace"));
  REQUIRE_FALSE(find_inspected_control(layout, "live.crop.preview"));
}

nlohmann::json show_last_live_frame(const BrowserHostProcess& process,
                                    const std::filesystem::path& directory) {
  check_stopped_live_preview(process, directory);
  process.Inspect({"click", "--id", "live.last-frame.show"});
  auto layout = await_inspected_control(process, directory, "workflow.visual.workspace");
  REQUIRE(find_inspected_control(layout, "live.last-frame.hide"));
  return layout;
}

void check_retained_live_wheel(const BrowserHostProcess& process,
                               const std::filesystem::path& directory,
                               const nlohmann::json& layout) {
  const auto area =
      inspected_control(layout, "workflow.visual.workspace").at("visible").get<InspectorRect>();
  const int x = int(area[0] + area[2] / 2), y = int(area[1] + area[3] / 2);
  const auto actions = directory / "wheel-actions.json";
  inspect_pointer(process, actions, x, y);
  const auto product = [&] {
    const auto evidence = inspect_script(
        process, directory / "retained-product.js",
        "return window.mmltkInspector.layout({products:true}).then(({products}) => ({products}));");
    REQUIRE(evidence.at("products").contains("live"));
    return evidence.at("products").at("live");
  };
  const auto retained = product();
  const auto pixels = [&](const char* name) {
    REQUIRE(product() == retained);
    const auto image = test::read_rgba_image(capture_inspected_window(process, name));
    const double sx = image.width / layout.at("viewport")[0].get<double>(),
                 sy = image.height / layout.at("viewport")[1].get<double>();
    std::uint64_t digest = 14695981039346656037ULL;
    for (int row = int((area[1] + 4) * sy); row < int((area[1] + area[3] - 4) * sy); row += 2) {
      for (int col = int((area[0] + 4) * sx); col < int((area[0] + area[2] - 4) * sx); col += 2) {
        const auto* rgba = image.pixels.get() + (row * image.width + col) * 4;
        for (int channel = 0; channel < 3; ++channel)
          digest = (digest ^ rgba[channel]) * 1099511628211ULL;
      }
    }
    return digest;
  };
  const auto baseline = pixels("studio-redesign/retained-fit");
  inspect_wheel(process, actions, x, y, -120, false);
  CHECK(pixels("studio-redesign/retained-plain-wheel") == baseline);
  inspect_wheel(process, actions, x, y, -120, true);
  CHECK(pixels("studio-redesign/retained-ctrl-wheel") != baseline);
  process.Inspect({"click", "--id", "live.fit"});
  CHECK(pixels("studio-redesign/retained-restored-fit") == baseline);
}

void check_assist_controls(const BrowserHostProcess& process,
                           const std::filesystem::path& directory) {
  auto layout = reveal_inspected_control(process, resize_inspected_window(process, 1500, 1100),
                                         "live.assist.layer.1.spectrum");
  const auto bounds = [&](const char* id) {
    const auto rect = visible_control(layout, id);
    REQUIRE(rect.has_value());
    return *rect;
  };
  constexpr const char* chart = "live.assist.layer.1.spectrum";
  constexpr const char* tolerance = "live.assist.layer.1.fuzziness";
  check_horizontal_alignment(bounds(chart), bounds(tolerance));
  const auto point = [&](const char* id, double fx, double fy = 0.5, bool ctrl = false) {
    const auto [x, y, w, h] = bounds(id);
    layout = inspect_pointer(process, directory / "spectrum.json", x + fx * w, y + fy * h, 0, ctrl);
  };
  point(chart, 0.65);
  // Cyan is outside a narrow blue match and inside a wider one.
  const auto cyan = [&](double amount, const char* name) {
    point(tolerance, amount);
    const auto image = test::read_rgba_image(capture_inspected_window(process, name));
    const auto [x, y, w, h] = bounds(chart);
    const int col = int((x + w / 2) * image.width / layout.at("viewport")[0].get<double>());
    const int row = int((y + h * 0.44) * image.height / layout.at("viewport")[1].get<double>());
    REQUIRE((col >= 0 && col < int(image.width) && row >= 0 && row < int(image.height)));
    return image.pixels.get()[4 * (row * image.width + col) + 1];
  };
  const auto narrow = cyan(0.08, "ui-redesign/spectrum-narrow");
  const auto wide = cyan(0.65, "ui-redesign/spectrum-wide");
  CHECK(wide > narrow + 40);
  constexpr const char* hue = "live.assist.layer.1.swatch.Hue";
  constexpr const char* saturation = "live.assist.layer.1.swatch.Saturation";
  constexpr const char* value = "live.assist.layer.1.swatch.Value";
  constexpr const char* width = "live.assist.layer.1.fuzziness.value";
  const auto sample = [&](double y, const char* name) {
    point(chart, 0.94, y, true);
    capture_inspected_window(process, name);
    return process.Inspect(
        {"copy-fields", "--ids", nlohmann::json::array({hue, saturation, value, width}).dump()});
  };
  const auto tint = sample(0.22, "ui-redesign/spectrum-wrap");
  const auto shade = sample(0.66, "ui-redesign/spectrum-shade");
  INFO(tint.dump() << " then " << shade.dump());
  const auto number = [](const nlohmann::json& fields, const char* key) {
    return std::stod(fields.at(key).get_ref<const std::string&>());
  };
  CHECK(std::abs(number(tint, hue) - 338.4) < 2);
  CHECK(tint.at(hue) == shade.at(hue));
  CHECK(std::abs(number(tint, saturation) - 0.5) < 0.04);
  CHECK(number(tint, value) == 1.0);
  CHECK(number(shade, saturation) == 1.0);
  CHECK(std::abs(number(shade, value) - 0.5) < 0.04);
  CHECK(std::abs(number(tint, width) - 0.65) < 0.03);
  CHECK(tint.at(width) == shade.at(width));
  for (const auto* id : {"live.assist.1.mask.Subtract", "live.assist.layer.1.inverted"}) {
    layout = reveal_inspected_control(process, std::move(layout), id);
    layout = process.Inspect({"click", "--id", id});
  }
  layout = reveal_inspected_control(process, std::move(layout), chart);
  CHECK(inspected_text(layout, "Suppress · inverted"));
  capture_inspected_window(process, "ui-redesign/spectrum-inverted");
  layout = reveal_inspected_control(process, std::move(layout), "live.assist.layer.1.max-width");
  constexpr const char* minimum_field = "live.assist.layer.1.min-width.value";
  constexpr const char* maximum_field = "live.assist.layer.1.max-width.value";
  process.Inspect({"type", "--id", minimum_field, "--text", "3"});
  process.Inspect({"type", "--id", maximum_field, "--text", "2"});
  layout = process.Inspect({"click", "--id", "live.assist.layer.1.width.inside"});
  check_horizontal_alignment(bounds("live.assist.layer.1.min-width"),
                             bounds("live.assist.layer.1.minimum-island-area"));
  check_horizontal_alignment(bounds("live.assist.layer.1.max-width"),
                             bounds("live.assist.layer.1.min-width"));
  const auto widths = process.Inspect(
      {"copy-fields", "--ids", nlohmann::json::array({minimum_field, maximum_field}).dump()});
  CHECK(number(widths, minimum_field) == 3);
  CHECK(number(widths, maximum_field) == 2);
  capture_inspected_window(process, "ui-redesign/segment-width");
}

void check_inspected_settings(const BrowserHostProcess& process, int width, int height) {
  process.Inspect({"click", "--id", "navigation.settings"});
  auto layout = resize_inspected_window(process, width, height);
  const auto& pane = inspected_control(layout, "settings.preferences.scroll");
  const auto scroll_before = pane.at("scroll").at(1).get<double>();
  const auto footer = inspected_control(layout, "settings.footer").at("css");
  layout = process.Inspect(inspected_scroll(layout, pane, 0, 50000));
  CHECK(inspected_control(layout, "settings.footer").at("css") == footer);
  CHECK(inspected_control(layout, "settings.preferences.scroll").at("scroll").at(1).get<double>() >
        scroll_before);
  const auto& environment = inspected_control(layout, "settings.group.environment").at("visible");
  REQUIRE_FALSE(environment.is_null());
  CHECK(environment.at(3).get<double>() > 0.0);
  for (const auto id : {"settings.close", "settings.reset", "settings.save_state"}) {
    const auto& node = inspected_control(layout, id);
    const auto& rect = node.at("css");
    REQUIRE_FALSE(node.at("visible").is_null());
    REQUIRE(node.at("visible")[2].get<double>() >= rect[2].get<double>() - 1.0);
    REQUIRE(node.at("visible")[3].get<double>() >= rect[3].get<double>() - 1.0);
    REQUIRE(rect.at(1).get<double>() >= 0.0);
    REQUIRE(rect.at(1).get<double>() + rect.at(3).get<double>() <=
            layout.at("viewport").at(1).get<double>() + 1.0);
  }
  capture_inspected_window(process, "ui-redesign/settings-short-" + std::to_string(width) + "x" +
                                        std::to_string(height));
  process.Inspect({"click", "--id", "settings.close"});
}

void check_chart_tooltip(const BrowserHostProcess& process, const std::filesystem::path& directory,
                         double scale) {
  constexpr auto frequency = "train.metrics.step_frequency";
  constexpr auto help =
      "Minimum recorded optimizer steps between plotted observations. Losses remain epoch-to-date "
      "means.";
  const auto actions = directory / "tooltip-input.json";
  const auto focused = [](const auto& layout) {
    return std::ranges::any_of(layout.at("nodes"), [](const auto& node) {
      return node.at("id") == "train.metrics.step_frequency" && node.at("focused") == true;
    });
  };
  resize_inspected_window(process, static_cast<int>(900 * scale), static_cast<int>(502 * scale));
  auto layout = process.Inspect({"click", "--id", "train.metrics.display"});
  const auto page =
      inspected_control(layout, "workflow.center.scroll").at("visible").get<InspectorRect>();
  const auto wheel = [&](double dx, double dy) {
    const auto& target = inspected_control(
        layout, dx == 0.0 ? "workflow.center.scroll" : "application.horizontal.scroll");
    return process.Inspect(inspected_scroll(layout, target, dx, dy));
  };
  layout = wheel(50 * scale, 0);
  REQUIRE(
      inspected_control(layout, "application.horizontal.scroll").at("scroll").at(0).get<double>() >
      0);
  const auto field = inspected_control(layout, frequency).at("visible").get<InspectorRect>();
  inspect_pointer(process, actions, field[0] + field[2] / 2, field[1] + field[3] / 2);
  layout = inspect_tooltip(process, directory, help);
  REQUIRE_FALSE(focused(layout));
  const auto hover = capture_inspected_window(process, "ui-redesign/chart-tooltip-hover");
  const auto label_bounds = inspected_text(layout, help)->at("css").get<InspectorRect>();
  process.Inspect({"click", "--id", frequency});
  layout = inspect_pointer(process, actions, 2, 2);
  REQUIRE(focused(layout));
  REQUIRE_FALSE(inspected_text(layout, help));
  const auto away = capture_inspected_window(process, "ui-redesign/chart-tooltip-mouse-leave");
  const auto shown = test::read_rgba_image(hover), hidden = test::read_rgba_image(away);
  REQUIRE(shown.width == hidden.width);
  REQUIRE(shown.height == hidden.height);
  const auto sx = shown.width / layout.at("viewport").at(0).get<double>(),
             sy = shown.height / layout.at("viewport").at(1).get<double>();
  const int left = std::max(0, static_cast<int>(std::ceil(label_bounds[0] * sx))),
            top = std::max(0, static_cast<int>(std::ceil(label_bounds[1] * sy)));
  const int right =
                std::min(shown.width, static_cast<int>((label_bounds[0] + label_bounds[2]) * sx)),
            bottom =
                std::min(shown.height, static_cast<int>((label_bounds[1] + label_bounds[3]) * sy));
  REQUIRE(left < right);
  REQUIRE(top < bottom);
  const auto* first = shown.pixels.get() + 4 * (top * shown.width + left);
  bool ink = false;
  std::size_t changed = 0;
  for (int y = top; y < bottom; ++y) {
    for (int x = left; x < right; ++x) {
      const auto index = 4 * (y * shown.width + x);
      const auto* pixel = shown.pixels.get() + index;
      if (std::memcmp(pixel, hidden.pixels.get() + index, 3) == 0)
        continue;
      ++changed;
      ink |= std::memcmp(pixel, first, 3) != 0;
    }
  }
  // Demand contrasting ink and more than a full row or column of changed
  // pixels inside the measured label. A uniform panel cannot satisfy both.
  REQUIRE(ink);
  REQUIRE(changed > static_cast<std::size_t>(std::max(right - left, bottom - top)));
  // Enter the field through the keyboard so moving the pointer elsewhere
  // leaves an independent focus hint throughout the scroll sequence.
  refocus_with_keyboard(process, actions);
  layout = inspect_tooltip(process, directory, help);
  REQUIRE(focused(layout));
  capture_inspected_window(process, "ui-redesign/chart-tooltip-focus");
  const auto before = inspected_control(layout, frequency).at("css").get<InspectorRect>();
  layout = wheel(0, 12);
  const auto at = inspected_control(layout, frequency).at("css").get<InspectorRect>();
  const auto movement = (before[1] - at[1]) / 12.0;
  REQUIRE(movement > 0.0);
  const auto pane =
      inspected_control(layout, "train.metrics.selector").at("css").get<InspectorRect>();
  layout = wheel(0, (at[1] + at[3] / 2 - page[1]) / movement);
  const auto partial = inspected_control(layout, frequency).at("visible").get<InspectorRect>();
  REQUIRE(partial[3] > 0.0);
  REQUIRE(partial[3] < at[3]);
  REQUIRE(inspected_control(layout, "workflow.center.scroll").at("scroll").at(1).get<double>() > 0);
  REQUIRE(
      inspected_control(layout, "application.horizontal.scroll").at("scroll").at(0).get<double>() >
      0);
  layout = inspect_tooltip(process, directory, help);
  REQUIRE(focused(layout));
  capture_inspected_window(process, "ui-redesign/chart-tooltip-partial");
  layout = wheel(0, (pane[3] + at[3]) / movement);
  REQUIRE(inspected_control(layout, "train.metrics.selector").at("visible").is_null());
  REQUIRE(inspected_control(layout, frequency).at("visible").is_null());
  REQUIRE(focused(layout));
  REQUIRE_FALSE(inspected_text(layout, help));
  capture_inspected_window(process, "ui-redesign/chart-tooltip-clipped");
  wheel(0, -50000);
  layout = inspect_tooltip(process, directory, help);
  REQUIRE(focused(layout));
  capture_inspected_window(process, "ui-redesign/chart-tooltip-restored");
  // The selectable Step frequency text belongs to this tooltip's own child.
  // Activate its context menu and verify the Copy row receives the click.
  const auto* title = inspected_text(layout, "Step frequency");
  REQUIRE(title);
  const auto label = title->at("visible").get<InspectorRect>();
  const auto x = label[0] + std::min(label[2], label[3]) / 2, y = label[1] + label[3] / 2;
  REQUIRE(inspect_script(
              process, directory / "tooltip.js",
              "return navigator.clipboard.writeText('Chart menu probe').then(() => true);") ==
          true);
  layout = inspect_pointer(process, actions, x, y, 2);
  REQUIRE_FALSE(inspected_text(layout, help));
  capture_inspected_window(process, "ui-redesign/chart-tooltip-context-menu");
  const auto* copy = inspected_text(layout, "Copy");
  const auto* select_all = inspected_text(layout, "Select All");
  REQUIRE(copy);
  REQUIRE(select_all);
  const auto row = copy->at("visible").get<InspectorRect>(),
             next = select_all->at("visible").get<InspectorRect>();
  REQUIRE(std::min(row[2], row[3]) > 0.0);
  CHECK(std::abs(row[0] - next[0]) < 1.0);
  CHECK(row[1] + row[3] <= next[1]);
  layout = inspect_pointer(process, actions, row[0] + row[2] / 2, row[1] + row[3] / 2, 0);
  REQUIRE_FALSE(inspected_text(layout, "Select All"));
  REQUIRE(inspect_script(process, directory / "tooltip.js",
                         "return navigator.clipboard.readText();") == "Step");
  wheel(-50000, 0);
}

void check_icon_tooltip(const BrowserHostProcess& process, const std::filesystem::path& directory,
                        nlohmann::json layout) {
  const auto actions = directory / "tooltip-input.json";
  const auto viewport = layout.at("viewport").get<std::array<int, 2>>();
  // The full-height setup can fit without scrolling. A shorter real window
  // gives its pane enough travel to place the palette at the navigation edge.
  layout = resize_inspected_window(process, viewport[0],
                                   static_cast<int>(400 * layout.at("scale").get<double>()));
  // Position a focused tool just inside its pane's top edge so its tooltip
  // actually paints over a navigation button. Click that measured overlap.
  for (const auto& [id, hint] : std::array{std::pair{"annotation.tool.select", "Select · V"},
                                           std::pair{"annotation.tool.box", "Box · B"},
                                           std::pair{"annotation.tool.maskpaint", "Paint · P"}}) {
    const auto& nodes = layout.at("nodes");
    const auto* tool = find_inspected_control(layout, id, "focusable");
    if (!tool)
      continue;
    const auto* pane = tool;
    while (pane->at("kind") != "scrollable")
      pane = &nodes.at(pane->at("parent").get<std::size_t>());
    const auto area = pane->at("visible").get<InspectorRect>();
    const auto shift = tool->at("css").get<InspectorRect>()[1] - area[1];
    if (std::lround(shift) != 0)
      layout = process.Inspect(inspected_scroll(layout, *pane, 0, shift));
    const auto visible = visible_control(layout, id);
    if (!visible)
      continue;
    const auto& icon = *visible;
    inspect_pointer(process, actions, icon[0] + icon[2] / 2, icon[1] + icon[3] / 2);
    inspect_tooltip(process, directory, hint);
    process.Inspect({"click", "--id", id});
    layout = inspect_pointer(process, actions, 2, 2);
    REQUIRE_FALSE(inspected_text(layout, hint));
    REQUIRE(std::ranges::any_of(layout.at("nodes"), [&](const auto& n) {
      return n.at("id") == id && n.at("focused") == true;
    }));
    refocus_with_keyboard(process, actions);
    layout = inspect_tooltip(process, directory, hint);
    const auto* label = inspected_text(layout, hint);
    const auto tip = layout.at("nodes")
                         .at(label->at("parent").get<std::size_t>())
                         .at("css")
                         .get<InspectorRect>();
    for (const auto& [nav, outcome] :
         std::array{std::pair{"navigation.train", "train.primary"},
                    std::pair{"navigation.validate", "validate.primary"},
                    std::pair{"navigation.predict", "predict.primary"},
                    std::pair{"navigation.export", "export.primary"},
                    std::pair{"navigation.live", "live.primary"}}) {
      const auto nav_visible = visible_control(layout, nav);
      if (!nav_visible)
        continue;
      const auto& button = *nav_visible;
      const auto left = std::max(button[0], tip[0]),
                 right = std::min(button[0] + button[2], tip[0] + tip[2]);
      const auto top = std::max(button[1], tip[1]),
                 bottom = std::min(button[1] + button[3], tip[1] + tip[3]);
      if (right - left < 2 || bottom - top < 2)
        continue;
      capture_inspected_window(process, "ui-redesign/icon-tooltip-window-edge");
      layout = inspect_pointer(process, actions, (left + right) / 2, (top + bottom) / 2, 0);
      REQUIRE(inspected_control(layout, outcome).at("id") == outcome);
      REQUIRE_FALSE(inspected_text(layout, hint));
      resize_inspected_window(process, viewport[0], viewport[1]);
      return;
    }
  }
  FAIL("No enabled Annotation tool produced a measured tooltip overlap with a navigation button");
}

[[nodiscard]] auto inspected_containers(const nlohmann::json& layout, std::string_view prefix) {
  return std::views::filter(layout.at("nodes"), [prefix](const nlohmann::json& node) {
    const auto& id = node.at("id");
    return node.at("kind") == "container" && id.is_string() &&
           id.get_ref<const std::string&>().starts_with(prefix);
  });
}

void check_training_readings(const nlohmann::json& layout, std::span<const std::string_view> charts,
                             unsigned columns) {
  const auto band = inspected_bounds(layout, "train.metrics.readings");
  const auto plot = inspected_bounds(layout, "train.metrics.plot");
  CAPTURE(band, plot, columns);
  CHECK(inspected_bounds(layout, "workflow.workspace").centers_horizontally(band));
  CHECK(band.y > plot.y + plot.height);
  CHECK(band.width <= (charts.size() == 1 ? 560.5 : 1504.5));
  const auto pitch = (band.width + 16.0) / columns;
  std::vector<Bounds> groups;
  groups.reserve(charts.size());
  for (const auto& node : inspected_containers(layout, "train.metrics.readings.")) {
    const auto& id = node.at("id");
    const auto index = groups.size();
    REQUIRE(index < charts.size());
    REQUIRE(id == std::format("train.metrics.readings.{}", charts[index]));
    REQUIRE(find_inspected_control(layout, std::format("train.metrics.chart.{}", charts[index])));
    const auto group = inspected_bounds(node);
    const auto column = index % columns;
    CAPTURE(id, group);
    CHECK(std::abs(group.x - band.x - pitch * static_cast<double>(column)) < 1.0);
    CHECK(std::abs(group.width - (pitch - 16.0)) < 1.0);
    if (column)
      CHECK(std::abs(group.y - groups.back().y) < 1.0);
    if (index >= columns)
      CHECK(group.y > groups[index - columns].y + groups[index - columns].height);
    groups.push_back(group);
  }
  REQUIRE(groups.size() == charts.size());
  CHECK(band.contains_separated({groups}));
}

void check_training_grid(const nlohmann::json& layout, std::span<const std::string_view> charts,
                         std::initializer_list<unsigned> rows, double aspect,
                         double padding = 10.0) {
  const auto workspace = inspected_bounds(layout, "workflow.workspace");
  const auto plot = inspected_bounds(layout, "train.metrics.plot");
  CAPTURE(workspace, plot, aspect, padding);
  const auto near = [](double actual, double expected) {
    CAPTURE(actual, expected);
    CHECK(std::abs(actual - expected) < 0.75);
  };
  near(plot.x, workspace.x + padding);
  near(plot.width, workspace.width - 2.0 * padding);
  near(plot.height, plot.width / aspect);
  std::vector<Bounds> tiles;
  tiles.reserve(charts.size());
  for (const auto& node : inspected_containers(layout, "train.metrics.chart.")) {
    const auto& id = node.at("id");
    REQUIRE(tiles.size() < charts.size());
    REQUIRE(id == std::format("train.metrics.chart.{}", charts[tiles.size()]));
    tiles.push_back(inspected_bounds(node));
  }
  REQUIRE(tiles.size() == charts.size());
  CHECK(plot.contains_separated({tiles}));
  const auto height = plot.height - 1.0 - static_cast<double>(rows.size());
  const bool split = rows.size() == 2 && *rows.begin() != *std::prev(rows.end());
  auto y = plot.y + 1.0;
  std::size_t index = 0;
  for (const auto columns : rows) {
    const auto row_height =
        split ? height * (index == 0 ? 0.60 : 0.40) : height / static_cast<double>(rows.size());
    const auto width = (plot.width - 1.0) / columns - 1.0;
    for (unsigned column = 0; column < columns; ++column) {
      const auto& tile = tiles.at(index++);
      near(tile.x, plot.x + 1.0 + column * (width + 1.0));
      near(tile.y, y);
      near(tile.width, width);
      near(tile.height, row_height);
    }
    y += row_height + 1.0;
  }
  REQUIRE(index == charts.size());
}

void capture_training_charts(const BrowserHostProcess& process,
                             const std::filesystem::path& directory,
                             const controller::contracts::UiSettingsState& original) {
  const auto actions = directory / "training-charts.json";
  auto layout = resize_inspected_window(process, 1500, 950);
  const auto click = [&](const std::string& id) {
    layout = reveal_inspected_control(process, std::move(layout), id.c_str());
    layout = process.Inspect({"click", "--id", id});
  };
  const auto first_control = [&](std::string_view prefix) {
    for (const auto& node : layout.at("nodes")) {
      if (node.at("kind") != "container" || !node.at("id").is_string())
        continue;
      const auto id = node.at("id").get<std::string>();
      if (id.starts_with(prefix))
        return id;
    }
    return std::string{};
  };
  const auto type = [&](const char* id, double value) {
    layout = reveal_inspected_control(process, std::move(layout), id);
    layout = process.Inspect({"type", "--id", id, "--text", std::to_string(value)});
  };
  bool dark = original.dark_mode;
  double scale = original.ui_scale, font = original.font_size;
  const auto appearance = [&](const std::string& design, bool use_dark, double size,
                              double primary) {
    click("navigation.settings");
    click("settings.layout." + design);
    if (dark != use_dark)
      click("settings.dark_mode");
    if (font != primary)
      type("settings.font_size.input", primary);
    // Restore through the same two-decimal percentage shown by the
    // editor. Extra digits reformat the edited value between keystrokes.
    if (scale != size)
      type("settings.ui_scale.input", std::round(size * 10000.0) / 100.0);
    layout = inspect_script(
        process, directory / "training-settings.js",
        studio::await_layout_script("settings.close",
                                    "layout.nodes.some(n => n.text === 'Settings saved')"));
    click("settings.close");
    REQUIRE(std::abs(layout.at("scale").get<double>() - size) < 0.0001);
    dark = use_dark;
    scale = size;
    font = primary;
  };
  const auto total_in_legend = [&] {
    const auto* label = inspected_text(layout, "Total (epoch mean)");
    if (!label)
      return false;
    const auto row =
        inspected_control(layout, first_control("plot.legend.")).at("css").get<InspectorRect>();
    const auto text = label->at("css").get<InspectorRect>();
    return text[1] >= row[1] - 1.0 && text[1] + text[3] <= row[1] + row[3] + 1.0;
  };
  const auto capture = [&](const std::string& name) {
    layout = process.Inspect(
        inspected_scroll(layout, inspected_control(layout, "workflow.center.scroll"), 0, -50000));
    layout = inspect_pointer(process, actions, 2, 2);
    const auto& plot = inspected_control(layout, "train.metrics.plot");
    const auto& visible = plot.at("visible");
    REQUIRE_FALSE(visible.is_null());
    const auto pane =
        inspected_control(layout, "workflow.center.scroll").at("visible").get<InspectorRect>();
    const auto frame = plot.at("css").get<InspectorRect>();
    CHECK(visible.at(2).get<double>() >= frame[2] - 1.0);
    CHECK(visible.at(3).get<double>() >= std::min(frame[3], pane[1] + pane[3] - frame[1]) - 1.0);
    REQUIRE_FALSE(first_control("plot.area.").empty());
    REQUIRE(total_in_legend());
    capture_inspected_window(process, "ui-redesign/training-charts-" + name);
  };
  const std::array<std::string_view, 5> main_charts{"Loss", "LearningRate", "Ap", "AverageRecall",
                                                    "Confidence"};
  const std::span<const std::string_view> main{main_charts};
  const std::array<std::string_view, 8> selected{
    "Loss", "LearningRate", "Errors", "Ap", "AverageRecall", "Confidence", "Area", "Throughput"};
  const std::span<const std::string_view> charts{selected};
  constexpr double wide = 16.0 / 9.0;
  const auto readings = [&](const std::string& name, std::span<const std::string_view> expected,
                            unsigned columns) {
    layout = reveal_inspected_control(process, std::move(layout), "train.metrics.readings");
    layout = inspect_pointer(process, actions, 2, 2);
    REQUIRE(inspected_text(layout, "Latest readings"));
    check_training_readings(layout, expected, columns);
    capture_inspected_window(process, "ui-redesign/training-charts-readings-" + name);
    restore_vertical_offset(process, layout, "workflow.center.scroll", 0.0);
  };
  // The workflow has already visited all aspects and restored the default
  // selection. Use the same retained native history for every comparison.
  REQUIRE(original.workspace_aspect_ratio ==
          controller::contracts::WorkspaceAspectRatio::SixteenTen);
  appearance("dock", true, 1.0, original.font_size);
  click("workflow.aspect.widescreen");
  layout = process.Inspect(
      inspected_scroll(layout, inspected_control(layout, "workflow.center.scroll"), 0, -50000));
  const auto legend = first_control("plot.legend.");
  REQUIRE_FALSE(legend.empty());
  const bool open = !first_control("plot.series.").empty();
  if (!open)
    click(legend);
  const auto total = first_control("plot.series.");
  REQUIRE_FALSE(total.empty());
  REQUIRE(total_in_legend());
  click(total);
  CHECK_FALSE(total_in_legend());
  click(total);
  REQUIRE(total_in_legend());
  click(legend);
  REQUIRE(first_control("plot.series.").empty());
  const auto help = first_control("plot.help.");
  REQUIRE_FALSE(help.empty());
  click(help);
  REQUIRE(inspected_text(layout, "Controls"));
  click(help);
  for (const std::string design : {"dock", "sheet", "stage"}) {
    if (design != "dock")
      appearance(design, design != "sheet", 1.0, original.font_size);
    REQUIRE(layout.at("viewport") == std::array<int, 2>{1500, 950});
    REQUIRE(find_inspected_control(layout, "train.metrics.chart.AverageRecall"));
    REQUIRE_FALSE(find_inspected_control(layout, "train.metrics.chart.Confidence"));
    capture(design + "-grid");
    const double padding = design == "dock" ? 10.0 : design == "sheet" ? 16.0 : 18.0;
    check_training_grid(layout, main.first(4), {2, 2}, wide, padding);
    if (design == "dock") {
      readings("dock", main.first(4), 2);
      click("train.metrics.page.1");
      readings("page-2", main.last(1), 1);
      click("train.metrics.page.0");
    }
    click("train.metrics.expand.Loss");
    REQUIRE_FALSE(find_inspected_control(layout, "train.metrics.chart.LearningRate"));
    capture(design + "-expanded");
    if (design == "dock")
      readings("expanded", main.first(1), 1);
    click("train.metrics.back");
    click("train.plots.Errors");
    capture(design + "-six");
    check_training_grid(layout, charts.first(6), {3, 3}, wide, padding);
    click("train.plots.Errors");
  }
  appearance("dock", true, 1.0, original.font_size);
  layout = resize_inspected_window(process, 1853, 1023);
  const auto toggle_extra = [&] {
    for (const auto* id : {"train.plots.Errors", "train.plots.Area", "train.plots.Throughput"})
      click(id);
  };
  toggle_extra();
  const auto grid = [&](const std::string& ratio, double aspect,
                        std::initializer_list<unsigned> rows, std::size_t count) {
    click("workflow.aspect." + ratio);
    capture("eight-" + ratio);
    check_training_grid(layout, charts.first(count), rows, aspect);
    REQUIRE(find_inspected_control(layout, "train.metrics.page.1"));
  };
  grid("sixteen_ten", 1.6, {3, 3}, 6);
  grid("standard", 4.0 / 3.0, {2, 2}, 4);
  grid("photo", 1.5, {2, 2}, 4);
  grid("square", 1.0, {2, 2, 2}, 6);
  grid("portrait", 9.0 / 16.0, {1, 1, 1}, 3);
  REQUIRE(find_inspected_control(layout, "train.metrics.page.2"));
  const auto center = "workflow.center.scroll";
  layout = process.Inspect(inspected_scroll(layout, inspected_control(layout, center), 0, 420));
  layout = resize_inspected_window(process, 1920, 1023);
  const auto scrolled = inspected_bounds(layout, "train.metrics.plot");
  const auto pane_bounds = inspected_bounds(layout, center);
  REQUIRE(scrolled.y < pane_bounds.y);
  REQUIRE(scrolled.y + scrolled.height > pane_bounds.y + pane_bounds.height);
  check_training_grid(layout, charts.first(3), {1, 1, 1}, 9.0 / 16.0);
  restore_vertical_offset(process, layout, center, 0.0);
  layout = resize_inspected_window(process, 1853, 1023);
  grid("widescreen", wide, {3, 3}, 6);
  click("train.metrics.page.1");
  check_training_grid(layout, charts.last(2), {2}, wide);
  click("train.metrics.page.0");
  toggle_extra();
  layout = resize_inspected_window(process, 2560, 950);
  REQUIRE_FALSE(find_inspected_control(layout, "train.metrics.page.1"));
  check_training_grid(layout, main, {2, 3}, wide);
  readings("wide", main, 3);
  const auto inspector = vertical_offset(layout, "workflow.inspector.scroll");
  click("train.plots.Confidence");
  readings("pairs", main.first(4), 2);
  click("train.plots.AverageRecall");
  capture("three");
  check_training_grid(layout, main.first(3), {1, 2}, wide);
  readings("three", main.first(3), 3);
  click("train.plots.AverageRecall");
  click("train.plots.Confidence");
  restore_vertical_offset(process, layout, "workflow.inspector.scroll", inspector);
  check_training_readings(layout, main, 3);
  appearance("dock", true, 1.10, original.font_size);
  layout = resize_inspected_window(process, 1122, 880);
  capture("compact-110");
  readings("compact-110", main.first(2), 1);
  layout = resize_inspected_window(process, 1500, 950);
  appearance("sheet", false, 0.90, 22.0);
  capture("large-type-90");
  readings("large-type-90", main.first(4), 2);
  click("workflow.aspect.sixteen_ten");
  if (open)
    click(legend);
  appearance(original.layout_key.empty() ? "dock" : original.layout_key, original.dark_mode,
             original.ui_scale, original.font_size);
}

void check_inspected_charts(const BrowserHostProcess& process,
                            const std::filesystem::path& directory,
                            const controller::contracts::UiSettingsState& original) {
  auto layout = process.Inspect({"layout"});
  const auto initial = layout.at("viewport").get<std::array<int, 2>>();
  const double scale = layout.at("scale").get<double>();
  REQUIRE(scale > 1.0);
  // The workflow finished with a trained history and increased UI scale.
  // Put the real chart selector on screen and retain it across both layouts.
  setup_at_start(process, layout);
  layout = process.Inspect({"click", "--id", "train.metrics.charts"});
  REQUIRE_FALSE(inspected_control(layout, "train.metrics.selector").at("visible").is_null());
  for (const bool wide : {false, true}) {
    // At the minimum page width, the two side panels leave less than two chart
    // cells even on tall windows. Exercise both sides of the measured breakpoint.
    const int width = wide ? static_cast<int>(std::round(1300.0 * scale)) : initial[0];
    layout = resize_inspected_window(process, width,
                                     static_cast<int>(std::round((wide ? 900.0 : 502.0) * scale)));
    const auto plot = inspected_bounds(layout, "train.metrics.plot");
    const auto loss = inspected_bounds(layout, "train.metrics.chart.Loss");
    const auto rate = inspected_bounds(layout, "train.metrics.chart.LearningRate");
    CHECK_FALSE(inspected_control(layout, "train.metrics.selector").at("visible").is_null());
    const auto shared_edge = [](double gap) {
      CHECK(std::abs(gap - 1.0) < 0.75);
    };
    shared_edge(loss.x - plot.x);
    shared_edge(loss.y - plot.y);
    if (wide) {
      shared_edge(rate.x - loss.x - loss.width);
      CHECK(std::abs(rate.y - loss.y) < 1.0);
      shared_edge(plot.x + plot.width - rate.x - rate.width);
    } else {
      shared_edge(rate.y - loss.y - loss.height);
      CHECK(std::abs(rate.x - loss.x) < 1.0);
      shared_edge(plot.x + plot.width - loss.x - loss.width);
    }
    capture_inspected_window(
        process, wide ? "ui-redesign/training-charts-columns" : "ui-redesign/training-charts-rows");
  }
  check_chart_tooltip(process, directory, scale);
  check_inspected_settings(process, initial[0], static_cast<int>(std::round(340.0 * scale)));
  resize_inspected_window(process, initial[0], initial[1]);
  process.Inspect({"click", "--id", "train.metrics.display"});
  capture_training_charts(process, directory, original);
  layout = resize_inspected_window(process, initial[0], initial[1]);
  REQUIRE(layout.at("viewport") == initial);
  CHECK(std::abs(layout.at("scale").get<double>() - scale) < 0.0001);
}
}  // namespace

void report_consumed_record(const nlohmann::json& record, const std::string_view source) {
  const std::string event = record.value("event", "");
  const bool protocol_failure = event.find("protocol") != std::string::npos ||
                                (record.contains("terminal") && record.at("terminal").is_string() &&
                                 record.at("terminal") == "protocol_failure");
  const bool failure = event.find("failed") != std::string::npos ||
                       event.find("failure") != std::string::npos ||
                       event.find("invalid") != std::string::npos ||
                       event.find("incomplete") != std::string::npos || protocol_failure;
  if (failure) {
    std::cerr << "workspace-wayland[" << source << "]: " << record.dump() << '\n' << std::flush;
    return;
  }
  static constexpr std::array milestones{
    std::string_view{"browser.server.started"},
    std::string_view{"browser.server.peer_opened"},
    std::string_view{"browser.server.peer_closed"},
    std::string_view{"child.spawned"},
    std::string_view{"acceptance.completion.held"},
    std::string_view{"acceptance.completion.released"},
    std::string_view{"integration.dataset_complete"},
    std::string_view{"integration.explore_reopened"},
    std::string_view{"integration.annotation_ready"},
    std::string_view{"integration.complete"},
    std::string_view{"shutdown.requested"},
    std::string_view{"shutdown.firefox_terminal"},
    std::string_view{"shutdown.complete"},
  };
  if (std::ranges::contains(milestones, event)) {
    std::cout << "workspace-wayland[" << source << "]: " << record.dump() << '\n' << std::flush;
  }
}

class ArtifactNotifications final {
public:
  ArtifactNotifications(const std::filesystem::path& first, const std::filesystem::path& second) {
    descriptor_.reset(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK));
    if (descriptor_.get() < 0)
      throw std::runtime_error("failed to create integration artifact notifications");
    add(first.parent_path());
    if (second.parent_path() != first.parent_path())
      add(second.parent_path());
  }

  [[nodiscard]] int descriptor() const noexcept { return descriptor_.get(); }

  void consume() noexcept {
    std::array<char, 4096U> buffer{};
    while (::read(descriptor_.get(), buffer.data(), buffer.size()) > 0) {
    }
  }

private:
  void add(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    if (::inotify_add_watch(descriptor_.get(), directory.c_str(),
                            IN_CREATE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO) < 0)
      throw std::runtime_error("failed to watch integration artifacts");
  }

  ScopedFd descriptor_;
};

std::string studio::await_layout_script(std::string_view id, std::string_view condition) {
  return "const id=" + nlohmann::json(id).dump() + R"JS(;
   return (async () => {
    const deadline = performance.now() + 8000;
    do {
     const layout = await window.mmltkInspector.layout({products:true});
     if (layout.truncated) throw Error("Incomplete studio tree");
     if (layout.nodes.some(n => n.id === id && n.css[2] > 0 && n.css[3] > 0) && (
    )JS" +
         std::string(condition) + R"JS(
    )) return layout;
     await new Promise(requestAnimationFrame);
    } while (performance.now() < deadline);
    throw Error("Studio control did not appear: " + id);
   })();
  )JS";
}

namespace {
void check_train_geometry(const nlohmann::json& layout) {
  const auto card = inspected_bounds(layout, "train.card.advanced"),
             grid = inspected_bounds(layout, "train.advanced.groups");
  CAPTURE(card, grid);
  CHECK(card.centers_horizontally(grid));
  CHECK(std::abs(grid.width - std::min(1504.0, card.width - 36.0)) <= 1.0);
  const auto columns = grid.width >= 1184.0 ? 3U : grid.width >= 784.0 ? 2U : 1U;
  const auto pitch = (grid.width + 16.0) / columns;
  const auto group_track = [&](const Bounds& area, unsigned column) {
    return Bounds{grid.x + pitch * column, area.y, pitch - 16.0, area.height};
  };
  INFO("Train grid " << grid.width << " in " << columns << " columns");
  const auto check_groups = [&](const Bounds& area, std::initializer_list<const char*> anchors,
                                bool split) {
    unsigned index = 0;
    std::array<double, 3> bottom{};
    for (const auto* id : anchors) {
      INFO(id);
      const auto item = inspected_bounds(layout, id);
      // At three columns the first two sections share the leading track.
      // Otherwise each pair forms a row or a vertical stack.
      const auto column = split && columns == 3U ? (index ? index - 1U : 0U) : index % columns;
      const auto track = group_track(area, column);
      CAPTURE(track, item);
      CHECK(item.valid());
      CHECK(track.contains(item));
      if (bottom[column] != 0.0)
        CHECK(item.y > bottom[column]);
      bottom[column] = item.y + item.height;
      ++index;
    }
  };
  check_groups(grid,
               {"train.mode.SharedGradients", "train.advanced.training_fields",
                "train.balancing.Off", "train.augmentation.options"},
               true);
  const auto model = inspected_bounds(layout, "train.advanced.model");
  check_groups(
      model,
      {"train.advanced.validation_fields", "train.ema", "train.advanced.assignment.match_free"},
      false);
  // The custom checkpoint has no admitted training configuration yet.
  CHECK_FALSE(find_inspected_control(layout, "train.advanced.coefficients"));
  CHECK_FALSE(std::ranges::any_of(
      layout.at("nodes"), [](const auto& node) { return node.at("text") == "Task loss weights"; }));
  const auto options = inspected_bounds(layout, "train.augmentation.options");
  const auto copy_paste = inspected_bounds(layout, "train.augmentation.copy_paste");
  const auto effects = inspected_bounds(layout, "train.augmentation.effects");
  CHECK(std::abs(effects.x - inspected_bounds(layout, "train.balancing.Off").x) < 1.0);
  CHECK(std::abs(options.x - effects.x - (columns > 1 ? pitch : 0.0)) < 1.0);
  CHECK(options.contains(copy_paste));
  CHECK(std::abs(copy_paste.x - options.x - copy_paste.width - kFieldGap) < 1.0);
  CHECK(std::abs(copy_paste.width - 124.0) < 1.0);
  const auto first_column = group_track(grid, 0);
  const auto batch = inspected_bounds(layout, "train.advanced.training_fields");
  CHECK(std::abs(batch.width - std::min(first_column.width, kFieldPairWidth)) < 1.0);
  const std::array calculations{inspected_bounds(layout, "train.rank_batch"),
                                inspected_bounds(layout, "Train.false.effective_batch")};
  CHECK(batch.contains_compact_inputs(calculations));
  check_horizontal_alignment(calculations.back(),
                             inspected_bounds(layout, "train.aggregate_batch"));
  const std::array workers{inspected_bounds(layout, "train.batch.counts"),
                           inspected_bounds(layout, "train.batch.caps"),
                           inspected_bounds(layout, "train.batch.apply")};
  CAPTURE(first_column, workers, batch);
  CHECK(contains_worker_controls(first_column, workers, batch.width));
  if (batch.width >= kWorkerPairBreakpoint)
    CHECK(std::abs(workers.front().width - calculations.front().width) <= 1.0);
  const auto prefetch = inspected_bounds(layout, "train.batch.prefetch");
  CHECK(first_column.contains(prefetch));
  CHECK(prefetch.y > workers.back().y + workers.back().height);
  const auto recipe = inspected_bounds(layout, "train.recipe.fields");
  CHECK(card.contains_separated({std::array{grid, model, recipe}}));
  check_groups(recipe,
               {"train.recipe.global", "train.final.default", "train.recipe.optimizer.AdamW",
                "train.recipe.schedule"},
               true);
  CHECK_FALSE(find_inspected_control(layout, "deployment.enabled"));
  // Read one container per catalog item in actual keyboard order.
  const auto choices = inspected_bounds(layout, "train.chart_choices");
  CHECK(std::abs(choices.width + 36.0 - inspected_bounds(layout, "train.card.plots").width) < 1.0);
  const auto tracks = choices.width >= 380.0 ? 2U : 1U;
  const auto step = (choices.width + kFieldGap) / tracks;
  std::array<Bounds, 9> plots{};
  unsigned count = 0;
  for (const auto& node : inspected_containers(layout, "train.plots.")) {
    REQUIRE(count < plots.size());
    const auto plot = inspected_bounds(node);
    const auto column = count % tracks;
    CHECK(std::abs(plot.x - choices.x - column * step) < 1.0);
    CHECK(std::abs(plot.width - (step - kFieldGap)) < 1.0);
    if (column)
      CHECK(std::abs(plot.y - plots[count - 1].y) < 1.0);
    if (count >= tracks)
      CHECK(plot.y > plots[count - tracks].y + plots[count - tracks].height);
    plots[count++] = plot;
  }
  REQUIRE(count == plots.size());
  CHECK(choices.contains_separated({plots}));
}

void inspect_train_settings(const BrowserHostProcess& process,
                            const std::filesystem::path& directory, nlohmann::json& layout) {
  constexpr auto pane = "workflow.center.scroll";
  const double original = vertical_offset(layout, pane);
  constexpr auto schedule = R"JS(layout.nodes.filter(n => {
   if (n.kind !== "text_input") return false;
   while (n.parent !== null) {
    n = layout.nodes[n.parent];
    if (n.id === "train.recipe.schedule") return true;
   }
   return false;
  }).length === 7)JS";
  layout = await_inspected_control(process, directory, "train.recipe.schedule", schedule);
  check_train_geometry(layout);
  layout = reveal_inspected_control(process, std::move(layout), "train.batch.prefetch");
  const auto prefetch = fully_visible_control(layout, "train.batch.prefetch");
  CHECK(inspected_text(layout, "Prefetch factor"));
  CHECK(std::ranges::any_of(layout.at("nodes"), [&](const auto& node) {
    return node.at("kind") == "text_input" && !node.at("visible").is_null() &&
           prefetch.contains(inspected_bounds(node));
  }));
  for (const auto* anchor :
       {"train.batch.apply", "train.augmentation.copy_paste", "train.recipe.global"}) {
    layout = reveal_inspected_control(process, std::move(layout), anchor);
    capture_inspected_window(
        process, std::format("ui-redesign/{}-{}", anchor, layout.at("viewport").at(0).get<int>()));
  }
  restore_vertical_offset(process, layout, pane, original);
}

void check_coco_options(const BrowserHostProcess& process, const std::filesystem::path& directory) {
  const auto click = [&](const char* id) {
    auto layout = await_inspected_control(process, directory, id);
    reveal_inspected_control(process, std::move(layout), id);
    return process.Inspect({"click", "--id", id});
  };
  click("train.dataset.options");
  click("train.dataset.benchmark_override");
  click("train.dataset.benchmark.coco");
  click("train.dataset.coco.train_masks");
  click("train.dataset.coco.val_masks");
  const auto layout = click("train.dataset.coconut.recover_dropped_masks");
  CHECK(find_inspected_control(layout, "train.dataset.coco.unlabeled"));
  CHECK(find_inspected_control(layout, "train.dataset.coco.objects365"));
  CHECK_FALSE(find_inspected_control(layout, "train.dataset.validation.coconut"));
  capture_inspected_window(process, "studio-redesign/coco-options");
  click("train.dataset.benchmark_override");
  click("train.dataset.options");
}

void check_studio_navigation(const BrowserHostProcess& process,
                             const std::filesystem::path& directory, int height) {
  for (const int width : {1020, 1500}) {
    resize_inspected_window(process, width, height);
    auto layout = process.Inspect({"click", "--id", "navigation.explore"});
    if (find_inspected_control(layout, "explore.detail.close"))
      layout = process.Inspect({"click", "--id", "explore.detail.close"});
    layout = await_inspected_control(
        process, directory, "explore.gallery.ready",
        "layout.products.slot && layout.products.slot.columns === layout.products.columns");
    const auto tile = layout.at("products").at("slot");
    const auto epoch = layout.at("products").at("epoch");
    REQUIRE(tile.at("dataset").is_string());
    auto selected = "layout.products.selectedDataset === " + tile.at("dataset").dump() +
                    " && layout.products.selected === " + tile.at("index").dump();
    if (width == 1500)
      selected += " && layout.products.completedBasic === true";
    inspect_pointer(process, directory / "studio-input.json", tile.at("x").get<double>(),
                    tile.at("y").get<double>(), 0);
    layout =
        await_inspected_control(process, directory, "explore.detail.open_annotation", selected);
    reveal_inspected_control(process, std::move(layout), "explore.detail.open_annotation");
    process.Inspect({"click", "--id", "explore.detail.open_annotation"});
    layout = await_inspected_control(
        process, directory, "annotation.workspace.surface",
        "layout.products.annotation && BigInt(layout.products.epoch) > BigInt(" + epoch.dump() +
            ")");
    const auto document = layout.at("products").at("epoch");
    const auto canvas = inspected_control(layout, "annotation.workspace.surface").at("css");
    for (const auto& [tool, selected_tool] :
         {std::pair{"annotation.tool.box", "Box"}, std::pair{"annotation.tool.select", "Select"}}) {
      reveal_inspected_control(process, std::move(layout), tool);
      layout = process.Inspect({"click", "--id", tool});
      layout = await_inspected_control(
          process, directory, "annotation.workspace.surface",
          "layout.products.annotation?.tool === " + nlohmann::json(selected_tool).dump() +
              " && layout.products.epoch === " + document.dump());
      CHECK(inspected_control(layout, "annotation.workspace.surface").at("css") == canvas);
    }
    capture_inspected_window(process,
                             "studio-redesign/transferred-annotation-" + std::to_string(width));
    layout = process.Inspect({"click", "--id", "navigation.train"});
    reveal_inspected_control(process, std::move(layout), "train.model.choose");
    layout = process.Inspect({"click", "--id", "train.model.choose"});
    REQUIRE_FALSE(inspected_control(layout, "train.model.presets").at("visible").is_null());
    layout = process.Inspect(
        {"click", "--id",
         width == 1020 ? "train.model.choose" : "train.model.choose.preset.rf-detr-nano"});
    CHECK_FALSE(find_inspected_control(layout, "train.model.presets"));
    if (width == 1500) {
      CHECK(inspected_text(layout, "RF-DETR Nano"));
      const auto weights = inspected_bounds(layout, "train.advanced.coefficients");
      const auto encoder = inspected_bounds(layout, "train.ema");
      CHECK(weights.valid());
      CHECK(weights.aligned_with(encoder));
      CHECK(weights.y > encoder.y + encoder.height);
      CHECK(std::ranges::any_of(layout.at("nodes"), [](const auto& node) {
        return node.at("text") == "Task loss weights";
      }));
      CHECK(std::ranges::any_of(layout.at("nodes"), [&](const nlohmann::json& node) {
        const auto& text = node.at("text");
        return text.is_string() &&
               text.get_ref<const std::string&>().starts_with("Classification ") &&
               weights.contains(inspected_bounds(node));
      }));
    }
  }
  auto prediction = process.Inspect({"click", "--id", "navigation.predict"});
  reveal_inspected_control(process, std::move(prediction), "predict.source.image");
  process.Inspect({"click", "--id", "predict.source.image"});
  // The first row becomes inspectable while the disclosure still clips the second.
  prediction = await_inspected_control(process, directory, "predict.resampling.torch_antialias");
  const auto bounds = [&](const char* id) {
    return inspected_control(prediction, id).at("css").get<InspectorRect>();
  };
  const auto inputs = bounds("predict.card.inputs");
  const auto settings = bounds("workflow.advanced");
  check_horizontal_containment(settings, bounds("workflow.setup"));
  CHECK(settings[1] >= inputs[1] + inputs[3] - 1);
  check_horizontal_containment(bounds("predict.resampling"), settings);
  for (const auto id : {"predict.resampling.torch", "predict.resampling.torch_antialias",
                        "predict.resampling.native"}) {
    prediction = reveal_inspected_control(process, std::move(prediction), id);
    check_horizontal_containment(bounds(id), bounds("predict.resampling"));
    REQUIRE_FALSE(inspected_control(prediction, id).at("visible").is_null());
  }
}

void await_artifact_change(const BrowserHostProcess& process, ArtifactNotifications& changes,
                           int deadline) {
  std::array<pollfd, 3> events{{
    {.fd = changes.descriptor(), .events = POLLIN, .revents = 0},
    {.fd = deadline, .events = POLLIN, .revents = 0},
    {.fd = process.pidfd(), .events = POLLIN, .revents = 0},
  }};
  REQUIRE(mmltk::common::io::poll_descriptors(events) > 0);
  REQUIRE(events[1].revents == 0);
  REQUIRE(events[2].revents == 0);
  changes.consume();
}

void await_studio_settings(const BrowserHostProcess& process,
                           const std::filesystem::path& settings_file,
                           ArtifactNotifications& changes, int deadline, auto matches) {
  using namespace mmltk::controller::contracts;
  arm_timerfd(deadline, kWaylandStartupDeadline, "persisted studio control");
  for (;;) {
    GuiSettingsState settings;
    REQUIRE(load_gui_settings_file(settings_file.string(), settings));
    if (matches(settings.workflows))
      return;
    const auto& live = settings.workflows.live;
    const auto& explore = settings.workflows.explore;
    CAPTURE(live.rate_cap.numerator, live.rate_cap.denominator, explore.order, explore.grid_width);
    await_artifact_change(process, changes, deadline);
  }
}

template <auto Member>
std::string explore_editor_id() {
  using controller::contracts::GuiSettingsState;
  using controller::contracts::WorkflowSettingsState;
  constexpr auto field =
      frameworks::reflection::member_path<&GuiSettingsState::workflows,
                                          &WorkflowSettingsState::explore, Member>;
  constexpr auto path = frameworks::reflection::reflected_member_path<GuiSettingsState, field>();
  return std::to_string(controller::contracts::settings_field_stable_id(path.view()));
}

void inspect_explore_filters(const BrowserHostProcess& process, nlohmann::json& layout) {
  using controller::contracts::ExploreViewState;
  constexpr auto pane = "explore.pane.dataset_filters.scroll";
  const double original = vertical_offset(layout, pane);
  const auto check_pair = [&](const char* group, std::string_view first, std::string_view last) {
    INFO(group);
    layout = reveal_inspected_control(process, std::move(layout), group);
    const auto viewport = inspected_bounds(layout, pane);
    const auto area = inspected_bounds(layout, group);
    const std::array fields{fully_visible_control(layout, first, "text_input"),
                            fully_visible_control(layout, last, "text_input")};
    const auto& [left, right] = fields;
    CAPTURE(viewport, area, left, right);
    CHECK(viewport.contains(area));
    CHECK(area.contains_compact_inputs(fields));
    CHECK(std::abs(left.x - area.x) < 1.0);
    if (area.width >= 230.0) {
      CHECK(std::abs(left.y - right.y) < 1.0);
      CHECK(std::abs(right.x - left.x - left.width - kFieldGap) < 1.0);
      CHECK(std::abs(right.x + right.width - area.x - area.width) < 1.0);
    } else {
      CHECK(right.y > left.y + left.height);
      check_horizontal_alignment(left, right);
      CHECK(std::abs(left.width - std::min(area.width, kEditorWidth)) < 1.0);
    }
    return fields;
  };
  const auto instances =
      check_pair("explore.dataset.instances", explore_editor_id<&ExploreViewState::min_instances>(),
                 explore_editor_id<&ExploreViewState::max_instances>());
  const auto indices = check_pair("explore.dataset.compiled_range",
                                  explore_editor_id<&ExploreViewState::min_compiled_index>(),
                                  explore_editor_id<&ExploreViewState::max_compiled_index>());
  check_horizontal_alignment(instances.front(), indices.front());
  check_horizontal_alignment(instances.back(), indices.back());
  restore_vertical_offset(process, layout, pane, original);
}

void check_inspected_explore_order(BrowserHostProcess& process,
                                   const std::filesystem::path& settings_file, int deadline) {
  using mmltk::controller::ExploreOrder;
  using namespace mmltk::controller::contracts;
  const auto initial = process.Inspect({"layout"}).at("viewport").get<std::array<int, 2>>();
  constexpr auto shuffled = "explore.dataset.order.shuffled";
  constexpr auto sidebar = "explore.pane.dataset_filters.scroll";
  ArtifactNotifications changes{settings_file, settings_file};
  const auto await_frontend = [&](const nlohmann::json& expected) {
    INFO("Waiting for rendered Explore control " << expected.dump());
    const auto script = settings_file.parent_path().parent_path() / "explore-order.js";
    test::write_text_file(script, "const expected = " + expected.dump() + R"JS(;
   return (async () => {
     const until = performance.now() + 6000;
     const fields = Object.entries(expected);
     for (;;) {
       const layout = await window.mmltkInspector.layout();
       if (layout.truncated) throw new Error("Incomplete Explore widget tree");
       if (layout.nodes.some(node => fields.every(([key, value]) => node[key] === value))) return layout;
       if (performance.now() >= until) {
         throw new Error("Missing " + JSON.stringify(expected) + " at revision " + layout.revision + ", viewport " + layout.viewport);
       }
       await new Promise(resolve => window.requestAnimationFrame(resolve));
     }
   })();
  )JS");
    return process.Inspect({"script", "--script", script.string()});
  };
  // This dataset is opened by ordinary pointer input after the screen fixture
  // finishes. Its gallery reads may proceed immediately on the acceptance socket.
  REQUIRE(process.command_explore(ExploreCommand::ReleaseAll));
  process.Inspect({"click", "--id", "explore.open"});
  await_studio_settings(process, settings_file, changes, deadline, [](const auto& workflows) {
    return workflows.explore.class_catalog_identity != 0U &&
           workflows.explore.order == ExploreOrder::Sequential;
  });
  auto layout = resize_inspected_window(process, initial[0], 380);
  const auto short_size = layout.at("viewport").get<std::array<int, 2>>();
  REQUIRE(short_size[1] > 0);
  REQUIRE(short_size[1] < initial[1]);
  layout = await_frontend({{"kind", "focusable"}, {"id", shuffled}});
  REQUIRE(layout.at("viewport") == short_size);
  const auto pane = inspected_control(layout, sidebar).at("visible").get<std::array<double, 4>>();
  const auto wheel = [&](int dy) {
    return process.Inspect(inspected_scroll(layout, inspected_control(layout, sidebar), 0, dy));
  };
  layout = wheel(-50000);
  REQUIRE(inspected_control(layout, sidebar).at("scroll").at(1) == 0);
  const auto& before = inspected_control(layout, shuffled);
  REQUIRE(before.at("visible").is_null());
  const auto rect = before.at("css").get<std::array<double, 4>>();
  REQUIRE(rect[1] >= pane[1] + pane[3]);
  layout = wheel(static_cast<int>(std::round(rect[1] + rect[3] * 0.5 - pane[1] - pane[3] * 0.5)));
  REQUIRE(layout.at("viewport") == short_size);
  const auto& revealed = inspected_control(layout, shuffled);
  REQUIRE_FALSE(revealed.at("visible").is_null());
  const auto exposed = revealed.at("visible").get<std::array<double, 4>>();
  const auto whole = revealed.at("css").get<std::array<double, 4>>();
  REQUIRE(whole[2] > 0.0);
  REQUIRE(whole[3] > 0.0);
  REQUIRE(whole[0] >= 0.0);
  REQUIRE(whole[1] >= 0.0);
  REQUIRE(whole[0] + whole[2] <= short_size[0]);
  REQUIRE(whole[1] + whole[3] <= short_size[1]);
  for (std::size_t i = 0; i < whole.size(); ++i)
    REQUIRE(std::abs(exposed[i] - whole[i]) < 0.1);
  REQUIRE(find_inspected_control(layout, shuffled, "focusable"));
  process.Inspect({"click", "--id", shuffled});
  await_studio_settings(process, settings_file, changes, deadline, [](const auto& workflows) {
    return workflows.explore.order == ExploreOrder::Shuffled;
  });
  layout = await_frontend({{"kind", "text"}, {"text", "Shuffled order"}});
  REQUIRE(layout.at("viewport") == short_size);
  layout = resize_inspected_window(process, 1020, initial[1]);
  constexpr auto options = "explore.gallery.options.toggle";
  const auto check_readiness = [](const nlohmann::json& current) {
    const auto ready =
        inspected_control(current, "explore.gallery.ready").at("css").get<InspectorRect>();
    const auto status =
        inspected_control(current, "explore.card.status").at("css").get<InspectorRect>();
    REQUIRE(ready[0] >= status[0]);
    REQUIRE(ready[1] >= status[1]);
    REQUIRE(ready[0] + ready[2] <= status[0] + status[2] + 1);
    REQUIRE(ready[1] + ready[3] <= status[1] + status[3] + 1);
  };
  layout = await_frontend({{"id", "explore.gallery.ready"}});
  constexpr auto selector = "explore.gallery.columns";
  constexpr auto augmentation = "explore.gallery.augmentation";
  if (find_inspected_control(layout, augmentation))
    layout = process.Inspect({"click", "--id", options});
  REQUIRE_FALSE(find_inspected_control(layout, augmentation));
  REQUIRE(inspected_text(layout, "Columns"));
  REQUIRE_FALSE(inspected_control(layout, selector).at("visible").is_null());
  check_readiness(layout);
  process.Inspect({"click", "--id", options});
  layout = await_frontend({{"id", augmentation}});
  REQUIRE_FALSE(inspected_control(layout, selector).at("visible").is_null());
  check_readiness(layout);
  layout = process.Inspect({"click", "--id", options});
  GuiSettingsState original;
  REQUIRE(load_gui_settings_file(settings_file.string(), original));
  const int previous = original.workflows.explore.grid_width;
  const auto set_columns = [&](int columns) {
    layout = process.Inspect({"click", "--id", selector});
    std::set<std::string> choices;
    for (const auto& node : layout.at("nodes"))
      if (node.at("id").is_string() &&
          node.at("id").get_ref<const std::string&>().starts_with("explore.gallery.columns."))
        choices.insert(node.at("id").get<std::string>());
    REQUIRE(choices.size() == 10U);
    for (int count = 1; count <= 10; ++count)
      REQUIRE(choices.contains("explore.gallery.columns." + std::to_string(count)));
    const auto value = std::to_string(columns);
    process.Inspect({"click", "--id", "explore.gallery.columns." + value});
    await_studio_settings(process, settings_file, changes, deadline, [&](const auto& workflows) {
      return workflows.explore.grid_width == columns;
    });
    layout = await_inspected_control(
        process, settings_file.parent_path().parent_path(), "explore.gallery.ready",
        "layout.products.slot?.columns === " + value + " && layout.products.columns === " + value);
  };
  for (const int columns : {3, 4, 10, 1})
    set_columns(columns);
  layout = resize_inspected_window(process, 1020, short_size[1]);
  layout = inspect_script(process,
                          settings_file.parent_path().parent_path() / "gallery-populated.js", R"JS(
  return (async () => {
   const deadline = performance.now() + 8000;
   do {
    const layout = await window.mmltkInspector.layout({products:true});
    if (layout.products.slot?.columns === 1 && layout.products.columns === 1) return layout;
    await new Promise(requestAnimationFrame);
   } while (performance.now() < deadline);
   throw Error("One-column gallery did not draw a visible tile");
  })();
 )JS");
  const auto gallery =
      inspected_control(layout, "explore.gallery.workspace").at("visible").get<InspectorRect>();
  const int x = int(gallery[0] + gallery[2] / 2), y = int(gallery[1] + gallery[3] / 2);
  const auto actions = settings_file.parent_path().parent_path() / "gallery-wheel.json";
  inspect_pointer(process, actions, x, y);
  layout = process.Inspect({"scroll", "--id", "explore.gallery.workspace", "--dy", "-50000"});
  layout = process.Inspect({"scroll", "--id", "explore.gallery.workspace", "--dy", "50000"});
  REQUIRE(inspected_control(layout, "explore.gallery.workspace").at("scroll")[1].get<double>() >=
          192);
  layout = process.Inspect({"scroll", "--id", "explore.gallery.workspace", "--dy", "-50000"});
  double offset =
      inspected_control(layout, "explore.gallery.workspace").at("scroll")[1].get<double>();
  REQUIRE(offset == 0);
  const auto scale_script = settings_file.parent_path().parent_path() / "gallery-scale.js";
  const auto scale = [&] {
    return inspect_script(
        process, scale_script,
        "return [innerWidth, innerHeight, devicePixelRatio, visualViewport.scale];");
  };
  const auto original_scale = scale();
  for (const bool ctrl : {false, true}) {
    layout = inspect_wheel(process, actions, x, y, 96, ctrl);
    const auto moved =
        inspected_control(layout, "explore.gallery.workspace").at("scroll")[1].get<double>();
    CHECK(moved > offset);
    CHECK(scale() == original_scale);
    offset = moved;
  }
  process.Inspect({"scroll", "--id", "explore.gallery.workspace", "--dy", "-50000"});
  layout = resize_inspected_window(process, 1020, initial[1]);
  set_columns(previous);
  layout = resize_inspected_window(process, initial[0], initial[1]);
  REQUIRE(layout.at("viewport") == initial);
}
}  // namespace

[[nodiscard]] std::optional<int> await_shutdown(BrowserHostProcess& process, const int deadline) {
  for (;;) {
    std::array<pollfd, 2U> descriptors{{
      {.fd = process.pidfd(), .events = POLLIN, .revents = 0},
      {.fd = deadline, .events = POLLIN, .revents = 0},
    }};
    const int ready = mmltk::common::io::poll_descriptors(descriptors);
    if (ready < 0)
      throw std::runtime_error("failed to await packaged browser shutdown");
    if ((descriptors[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
      return process.reap();
    if ((descriptors[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      static_cast<void>(consume_timerfd(deadline));
      return std::nullopt;
    }
  }
}

void compile_wayland_fixture(const data::testsupport::FixtureSpec& fixture,
                             const std::uint32_t resolution,
                             const mmltk::backend::imaging::resample::ImageResizeMode mode) {
  using namespace mmltk::backend::data;
  const auto plan =
      DatasetCompiler::prepare({.resize_mode = mode,
                                .source_dir = data::testsupport::dataset_dir(fixture),
                                .output_dir = data::testsupport::compiled_dir(fixture),
                                .split = fixture.split,
                                .target_width = resolution,
                                .target_height = resolution,
                                .worker_cpus = {}},
                               {fixture.split});
  DatasetCompiler::compile(plan, 0U);
}

void prepare_wayland_upscale_assets() {
  using namespace mmltk::controller;
  constexpr VisualDeviceSettings settings{.device = 0, .maximum_width = 32U, .maximum_height = 32U};
  std::promise<void> prepared;
  auto ready = prepared.get_future();
  std::atomic_bool completed{false};
  UpscaleSystem upscale{
    settings, make_native_upscale_runtime_factory(settings),
    [](const VisualFrame&) { return VisualDocumentRead{}; },
    [&](UpscaleSystem::event_type event) {
      const auto* failure = std::get_if<UpscaleFailed>(&event);
      const auto* changed = std::get_if<UpscaleChanged>(&event);
      if (!failure &&
          (!changed || !std::ranges::all_of(changed->snapshot.methods,
                                            [](const auto& method) { return method.warm; })))
        return;
      if (completed.exchange(true))
        return;
      if (failure)
        prepared.set_exception(std::make_exception_ptr(std::runtime_error(failure->detail)));
      else
        prepared.set_value();
    }};
  std::cout << "workspace-wayland: preparing GPU-specific upscale model assets before browser "
               "interaction deadlines\n"
            << std::flush;
  upscale.Warm({8U, 8U});
  if (ready.wait_for(std::chrono::seconds{120}) != std::future_status::ready) {
    upscale.Stop();
    throw std::runtime_error("Wayland upscale model preparation exceeded its 120-second deadline");
  }
  ready.get();
  upscale.Shutdown();
}

void studio::prepare_upscale_cache(const std::filesystem::path& working) {
  // Detail requests must not queue behind a cold TensorRT build during a
  // timed interaction. Share only GPU-specific engines across isolated homes.
  static const std::filesystem::path directory{".cache/mmltk/upscalers"};
  static const auto cache = [] {
    prepare_wayland_upscale_assets();
    return std::filesystem::absolute(common::system::runtime_paths::repository_root() / directory);
  }();
  const auto destination = working / directory;
  std::filesystem::create_directories(destination.parent_path());
  std::filesystem::create_directory_symlink(cache, destination);
}

PreparedWaylandInputs::PreparedWaylandInputs()
    : root_("mmltk-wayland-inputs"),
      square_{.root_dir = (root_ / "square").string(),
              .split = "train",
              .width = 768,
              .height = 384,
              .num_images = 128,
              .background_images = 10,
              .pixel_evidence = true},
      // Keep real work in flight through four rendered resizes and the Stop round trip.
      mixed_{.root_dir = (root_ / "mixed").string(),
             .split = "train",
             .width = 768,
             .height = 384,
             .num_images = 600,
             .background_images = 10,
             .pixel_evidence = true},
      probe_{.root_dir = (root_ / "probe").string(),
             .split = "train",
             .width = 768,
             .height = 384,
             .num_images = 3,
             .background_images = 0,
             .pixel_evidence = true} {
  using namespace mmltk::backend::data::testsupport;
  for (const auto* fixture : {&square_, &mixed_}) {
    create_synthetic_dataset(*fixture);
    // The top grid edge's image-side sample uses this unpadded background card.
    replace_synthetic_image(*fixture, 2, 384, 384);
    replace_synthetic_image(*fixture, 8, 192, 384);
    replace_synthetic_image(*fixture, 9, 384, 192);
    replace_synthetic_image(*fixture, 11, 192, 384);
    const auto split = std::filesystem::path(dataset_dir(*fixture)) / fixture->split;
    std::filesystem::copy_file(split / "000012.jsonl", split / "000001.jsonl",
                               std::filesystem::copy_options::overwrite_existing);
    std::ofstream retained_instance{split / "000013.jsonl", std::ios::app};
    if (!retained_instance)
      throw std::runtime_error("cannot prepare retained empty-mask compiler evidence");
    retained_instance
        << R"({"class":"person","bbox_xyxy":[1,0,2,1],"mask_rle_encoding":"row_major_start_length","mask_rle":"1:1","image_size_wh":[)"
        << fixture->width << ',' << fixture->height << "]}\n";
  }
  replace_synthetic_image(square_, 1, 384, 384);
  // This small prerequisite is compiled once. The primary browser owns
  // the one real 512-pixel compile/control/error workflow.
  compile_wayland_fixture(square_, 384U,
                          mmltk::backend::imaging::resample::ImageResizeMode::Letterbox);
  prepare_wayland_upscale_assets();
}

const test::WorkflowWaylandInputs& PreparedWaylandInputs::workflows(bool keypoints) {
  if (keypoints) {
    if (!keypoints_)
      keypoints_ = std::make_unique<test::WorkflowWaylandInputs>(root_ / "keypoints", true);
    return *keypoints_;
  }
  if (!workflows_)
    workflows_ = std::make_unique<test::WorkflowWaylandInputs>(root_ / "workflows");
  return *workflows_;
}

const data::testsupport::FixtureSpec& PreparedWaylandInputs::probe() {
  using namespace mmltk::backend::data::testsupport;
  if (!std::filesystem::is_regular_file(compiled_bin_path(probe_))) {
    create_synthetic_dataset(probe_);
    // Preserve the selected image's exact annotation and six-class
    // catalog while keeping every input in the initial measured row.
    std::filesystem::copy_file(
        std::filesystem::path(dataset_dir(mixed_)) / mixed_.split / "000001.jsonl",
        std::filesystem::path(dataset_dir(probe_)) / probe_.split / "000001.jsonl",
        std::filesystem::copy_options::overwrite_existing);
    compile_wayland_fixture(probe_, kCompiledResolution,
                            mmltk::backend::imaging::resample::ImageResizeMode::Letterbox);
    std::filesystem::remove_all(dataset_dir(probe_));
  }
  return probe_;
}

const std::filesystem::path& PreparedWaylandInputs::sparse() {
  if (sparse_compiled_.empty()) {
    sparse_compiled_ =
        test::compile_explore_sparse_fixture(
            root_.path(), 66U,
            {.source_width = 768,
             .source_height = 384,
             .compiled_width = kCompiledResolution,
             .compiled_height = kCompiledResolution,
             .resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Letterbox})
            .parent_path();
  }
  return sparse_compiled_;
}

WaylandSession::WaylandSession(std::shared_ptr<PreparedWaylandInputs> inputs,
                               const TerminationMode terminal, WaylandProfile profile,
                               const bool diagnostics_enabled, const bool dpi,
                               const bool host_to_device, std::string fault,
                               const bool pixels_enabled,
                               const data::testsupport::FixtureSpec* ordinary_fixture,
                               backend::media::capture::SourceRate dma_rate, bool prefer_copy,
                               LiveBenchmark benchmark)
    : inputs_(std::move(inputs)),
      ordinary_fixture_(ordinary_fixture              ? *ordinary_fixture
                        : profile.name == "keypoints" ? inputs_->workflows(true).fixture()
                                                      : inputs_->mixed()),
      termination(terminal),
      profile_(std::move(profile.name)),
      screen_scenario_(profile.screen),
      logging(diagnostics_enabled),
      high_dpi(dpi),
      h2d(host_to_device),
      pixel_probes(logging && pixels_enabled),
      pixel_fixture(profile_ == "retained" || profile_ == "dpi"),
      probe_failure(std::move(fault)),
      ordinary_compiled_(
          profile_ == "sparse" ? inputs_->sparse()
          : profile_ == "retained"
              ? working / "compiled"
              : std::filesystem::path{data::testsupport::compiled_dir(ordinary_fixture_)}),
      pixel_audit(pixel_probes) {
  surface_audit.require_command_trace = logging;
  diagnostics = !logging ? quiet_artifacts / "native.jsonl"
                         : configured_path("MMLTK_GUI_TRACE_FILE",
                                           latest_wayland_artifact("latest-wayland-test.jsonl"));
  runtime_log = !logging
                    ? quiet_artifacts / "runtime.log"
                    : configured_path("MMLTK_LOG_FILE",
                                      latest_wayland_artifact("latest-wayland-test-native.log"));
  firefox_log = !logging
                    ? quiet_artifacts / "firefox.log"
                    : configured_path("MMLTK_FIREFOX_LOG_FILE",
                                      latest_wayland_artifact("latest-wayland-test-firefox.log"));
  acceptance_log = artifact_sibling(diagnostics, "-acceptance.jsonl");
  const auto rotation_id =
      std::to_string(::getpid()) + "-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  if (logging) {
    const std::array owned_artifacts{diagnostics, acceptance_log, runtime_log, firefox_log,
                                     artifact_sibling(diagnostics, "-application.log")};
    require_independent_artifacts(owned_artifacts);
    prepare_latest_log(diagnostics, "workspace Wayland native trace", rotation_id);
    prepare_latest_log(acceptance_log, "workspace Wayland parent evidence", rotation_id);
    rotate_process_log_family(diagnostics, rotation_id);
    prepare_latest_log(artifact_sibling(diagnostics, "-application.log"),
                       "workspace Wayland application log", rotation_id);
  }
  prepare_latest_log(runtime_log, "workspace Wayland native runtime log", rotation_id);
  if (logging)
    prepare_latest_log(firefox_log, "workspace Wayland Firefox log", rotation_id);
  auto initial_settings = controller::contracts::default_gui_settings_state();
  initial_settings.ui.dark_mode = false;
  initial_settings.ui.ui_scale = 1.0F;
  initial_settings.workflows.explore.source_transfer = data::legacy_transfer(h2d);
  initial_settings.workflows.train.request.source_transfer = data::legacy_transfer(h2d);
  if (profile_ == "status-clipboard") {
    auto& explore = initial_settings.workflows.explore;
    explore.dataset_source = controller::contracts::ExploreDatasetSource::Custom;
    explore.custom_compiled_path = (working / "truncated.bin").string();
    test::write_text_file(explore.custom_compiled_path, "short");
  }
  std::filesystem::path measurement;
  if (profile_ == "performance" || profile_ == "retained-reader") {
    benchmark_ = benchmark;
    // Writeback on a disk-backed shared mapping can block the capture callback
    // for an entire frame. The wrapper provides a private tmpfs for Wayland.
    const auto runtime = configured_path("XDG_RUNTIME_DIR", std::filesystem::temp_directory_path());
    measurement_files_.emplace((runtime / "mmltk-live").c_str());
    measurement = measurement_files_->path() / "samples";
    performance_ = std::make_unique<PerformanceAudit>(measurement);
    auto& live = initial_settings.workflows.live;
    live.request.device_id = testsupport::configured_cuda_test_device();
    if (profile_ == "retained-reader") {
      live.enable_model = false;
      live.capture_regions = {kPerformanceCrop};
    } else if (benchmark_.resolution) {
      namespace fs = std::filesystem;
      const auto root = fs::canonical(common::system::runtime_paths::repository_root());
      const auto receipt = root / "build/validation/gpu-dma-execution/live-benchmark-input.json";
      REQUIRE(fs::canonical(receipt) == receipt);
      const auto saved = common::io::DigestedFileContents::Read(receipt, 64 * 1024);
      const auto selected = nlohmann::json::parse(saved.bytes);
      fs::path weights = selected.at("weights_path").get<std::string>();
      REQUIRE_FALSE(weights.native().contains('\0'));
      REQUIRE(weights.native() == weights.lexically_normal().native());
      REQUIRE_FALSE(std::ranges::contains(weights, fs::path("..")));
      if (weights.is_absolute()) {
        auto relative = weights.lexically_relative(root);
        if (!relative.empty() && *relative.begin() == "..") {
          // The host checkout has a second bind mount at the container repository root.
          const auto* host = std::getenv("MMLTK_WAYLAND_HOST_CHECKOUT");
          REQUIRE(host);
          const fs::path checkout(host);
          REQUIRE(checkout.is_absolute());
          const auto mounted = fs::path("/host") / checkout.relative_path();
          REQUIRE(fs::canonical(mounted) == mounted);
          REQUIRE(fs::equivalent(mounted, root));
          relative = weights.lexically_relative(checkout);
          if (!relative.empty() && *relative.begin() == "..")
            relative = weights.lexically_relative(mounted);
        }
        weights = relative;
      }
      REQUIRE_FALSE(weights.empty());
      REQUIRE(*weights.begin() != "..");
      performance_model_ = root / weights;
      REQUIRE(fs::canonical(performance_model_) == performance_model_);
      REQUIRE(fs::is_regular_file(performance_model_));
      REQUIRE(fs::hard_link_count(performance_model_) == 1);
      REQUIRE(selected.at("weights_sha256") ==
              "2f6216aca9fc75d03174706434d995a553d8b0ea60004aaf8594acaf3f8a94b6");
      REQUIRE(selected.at("weights_bytes") == 133776081);
      REQUIRE(selected.at("settings_sha256") ==
              "c6070e1af161fa987f386615fece3e910a4fdd40acf0c755e66735186924b348");
      REQUIRE(selected.at("model") == "rf-detr-seg-nano");
      REQUIRE(selected.at("saved_resolution") == 312);
      REQUIRE(selected.at("saved_tracking_enabled") == false);
      REQUIRE(selected.at("benchmark_resolutions") == nlohmann::json::array({312, 384}));
      REQUIRE(selected.at("crop_counts") == nlohmann::json::array({1, 3}));
      REQUIRE(std::filesystem::file_size(performance_model_) ==
              selected.at("weights_bytes").get<std::uint64_t>());
      const auto devices = frameworks::gpu::discover_cuda_devices();
      REQUIRE(std::ranges::count(devices, live.request.device_id,
                                 &frameworks::gpu::CudaDeviceFact::ordinal) == 1);
      const auto checkpoint = testsupport::WorkflowWaylandInputs::ConfigureSelection(
          initial_settings, performance_model_, benchmark_.crops);
      REQUIRE(checkpoint.at("artifact_sha256") == selected.at("weights_sha256"));
      REQUIRE(checkpoint.at("preset") == selected.at("model"));
      REQUIRE(checkpoint.at("masks") == true);
      selection_receipt_ = {{"receipt_sha256", common::io::sha256_hex(saved.file.sha256)},
                            {"settings_sha256", selected.at("settings_sha256")},
                            {"weights", weights.string()},
                            {"weights_sha256", checkpoint.at("artifact_sha256")},
                            {"preset", checkpoint.at("preset")},
                            {"masks", checkpoint.at("masks")},
                            {"keypoints", checkpoint.at("keypoints")},
                            {"saved_resolution", selected.at("saved_resolution")}};
      live.engine = rf::InferenceArtifactKind::TensorRt;
      live.request.deployment = rf::DeploymentBuild{.precision = rf::DeploymentPrecision::Float16};
      live.request.resolution = static_cast<int>(benchmark_.resolution);
      performance_device_ = live.request.device_id;
      live.display.tracking.enabled = false;
      live.capture_regions.clear();
      const auto& positions = selected.at("saved_crop_placements");
      REQUIRE(positions.size() == 3);
      for (int center : {0, -500, 500}) {
        const auto& placement = positions.at(live.capture_regions.size());
        REQUIRE(placement.at("x") == center);
        REQUIRE(placement.at("y") == 0);
        REQUIRE(placement.at("extent").at("width") == 500);
        REQUIRE(placement.at("extent").at("height") == 500);
        live.capture_regions.push_back({center, 0, {500, 500}});
        if (live.capture_regions.size() == benchmark_.crops)
          break;
      }
    } else {
      if (const char* count = std::getenv("MMLTK_WAYLAND_SELECTION_CROPS")) {
        if (std::string_view(count) == "1")
          selection_crops_ = 1;
        else if (std::string_view(count) == "3")
          selection_crops_ = 3;
        else
          throw std::invalid_argument("RF-DETR selection comparison requires one or three crops");
      }
      live.capture_regions = {kPerformanceCrop};
      live.model_source = controller::contracts::ModelSelectionSource::Custom;
      live.model_input = controller::contracts::ModelArtifactInputKind::Weights;
      live.engine = rf::InferenceArtifactKind::Weights;
      live.request.resolution = 64;
      live.enable_model = true;
      const char* result = std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT");
      const auto root = result ? std::filesystem::path(result).parent_path() : working.path();
      performance_model_ = configured_path(
          "MMLTK_WAYLAND_MODEL", root / (selection_crops_ ? "selection-model.pt" : "model.pt"));
      const auto& artifact = performance_model_;
      if (!std::filesystem::is_regular_file(artifact)) {
        if (std::getenv("MMLTK_WAYLAND_MODEL"))
          throw std::runtime_error("Supplied comparison model is missing: " + artifact.string());
        if (selection_crops_)
          testsupport::WorkflowWaylandInputs::WriteSelectionCheckpoint(
              artifact);  // The native checkpoint publisher owns staging and the final rename.
        else {
          const auto staged = artifact.string() + ".partial-" + std::to_string(::getpid());
          std::filesystem::copy_file(inputs_->workflows(true).weights(), staged);
          std::filesystem::rename(staged, artifact);
        }
      }
      live.request.weights_path = artifact;
      if (selection_crops_)
        admitted_selection_ = testsupport::WorkflowWaylandInputs::ConfigureSelection(
            initial_settings, artifact, selection_crops_);
      else if (const char* supplied = std::getenv("MMLTK_WAYLAND_MODEL"); !supplied || !*supplied) {
        // Match workflow_model_config on creation and reuse so the embedded keypoint head survives Live admission.
        live.request.preset_name = rf::kPresetCatalog.front().preset_name;
      }
    }
    performance_device_ = live.request.device_id;
    performance_placements_ = live.capture_regions;
    if (const char* path = std::getenv("MMLTK_LIVE_CAMERA_PATH"); path && *path) {
      live.source = backend::media::live::LiveSource::VideoDevice;
      live.video_device_path = path;
      // The unsupervised baseline measures the kernel driver. The supervised
      // treatment supplies its own explicit transport to both host and audit.
      if (!PerformanceAudit::direct_requested())
        live.capture_transport.camera = backend::media::capture::CaptureTransport::V4l2;
      if (!std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT"))
        live.rate_cap = {backend::media::live::performance::capture_target_fps, 1};
    }
  }
  if (screen_scenario_ == Screen::Host)
    initial_settings.workflows.live.capture_regions = {{0, 0, {640, 640}}};
  if (screen_scenario_ == Screen::Refused) {
    initial_settings.workflows.live.capture_regions = signed_screen_placements(true);
    initial_settings.workflows.live.other_models.emplace_back().slot = 1;
    initial_settings.workflows.live.share_device();
    initial_settings.workflows.live.enable_model = false;
  }
  if (profile_ == "workflows" || profile_ == "workflows-oom" || profile_ == "keypoints")
    inputs_->workflows(profile_ == "keypoints").Configure(initial_settings, working.path());
  // The camera workflow exercises one centered region. Stitched screen coverage uses explicit disjoint regions.
  if (profile_ == "keypoints") {
    initial_settings.workflows.live.capture_regions = {{0, 0, {640, 640}}};
    initial_settings.workflows.live.capture_transport.camera =
        backend::media::capture::CaptureTransport::V4l2;
  }
  if (screen_scenario_ &&
      controller::contracts::integration_screen_uses_fixture_weights(*screen_scenario_)) {
    const auto& screen_inputs = inputs_->workflows(true);
    screen_inputs.Configure(initial_settings, working.path());
    auto& live = initial_settings.workflows.live;
    if (screen_scenario_ == Screen::Full) {
      CHECK_FALSE(live.display.tracking.pace_to_annotations);
      CHECK(live.display.tracking.history_frames == 5);
      live.capture_regions = signed_screen_placements(false);
    }
    if (screen_scenario_ == Screen::Dma)
      live.capture_regions = {{0, 0, {640, 640}}};
    const bool masks = screen_scenario_ == Screen::Masks;
    if (masks) {
      live.capture_regions.clear();
      live.display.boxes = false;
      live.display.labels = false;
      live.display.confidence = 0.5F;
    }
    const auto artifact =
        masks ? screen_inputs.mask_weights(working.path()) : working / "screen-weights.pt";
    if (!masks)
      std::filesystem::create_hard_link(screen_inputs.weights(), artifact);
    live.model_source = controller::contracts::ModelSelectionSource::Canonical;
    live.request.weights_path.clear();
    live.request.onnx_path.clear();
    live.model_input = controller::contracts::ModelArtifactInputKind::Weights;
    live.engine = rf::InferenceArtifactKind::Weights;
  }
  if ((screen_scenario_.has_value() && screen_scenario_ != Screen::Host) ||
      (performance_ &&
       initial_settings.workflows.live.source == backend::media::live::LiveSource::Screen)) {
    namespace fixture = backend::media::capture::test_support;
    fixture::ScreenFixtureOptions options;
    const auto dma_unavailable = [&](const char* reason, const char* pci = nullptr) {
      nlohmann::json facts{{"event", "acceptance.screen.capability"},
                           {"render_node", monitor_.render_node},
                           {"selected_rate", {dma_rate.numerator, dma_rate.denominator}},
                           {"reason", reason}};
      if (pci)
        facts["pci"] = pci;
      append_acceptance_record(acceptance_log, facts);
      if (performance_) {
        facts["unavailable"] = reason;
        facts["requested_transport"] = "dma-buf";
        PerformanceAudit::unavailable(facts);
      }
      if ((performance_ || std::getenv("MMLTK_QUALIFY_CAPTURE")) &&
          !std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT"))
        FAIL(facts.dump());
    };
    if (screen_scenario_ == Screen::Permission)
      options.delay = fixture::PortalStep::Start;
    if (screen_scenario_ == Screen::Dma) {
      monitor_.stationary = false;
      monitor_.sequence_marker = true;
      monitor_.width = 2560;
      monitor_.height = 1440;
    }
    if (screen_scenario_ == Screen::Dma ||
        ((screen_scenario_ == Screen::Full || performance_) && dma_rate.numerator)) {
      monitor_.rate = dma_rate;
      monitor_.select_modifier = true;
      CUdevice device{};
      char pci[32]{};
      REQUIRE(cuInit(0) == CUDA_SUCCESS);
      REQUIRE(cuDeviceGet(&device, performance_device_) == CUDA_SUCCESS);
      REQUIRE(cuDeviceGetPCIBusId(pci, sizeof(pci), device) == CUDA_SUCCESS);
      monitor_.render_node = fixture::monitor_render_node(pci);
      if (monitor_.render_node.empty()) {
        dma_unavailable("no matching DRM render node", pci);
        SKIP("CUDA device has no matching DRM render node for the DMA-BUF producer");
      }
    }
    if (screen_scenario_ == Screen::Full || performance_) {
      monitor_.stationary = false;
      monitor_.sequence_marker = !benchmark_.resolution;
      monitor_.marker_size = 8;
      if (profile_ == "performance" &&
          monitor_.rate.numerator == backend::media::live::performance::capture_target_fps &&
          monitor_.rate.denominator == 1) {
        monitor_.width = 1920;
        monitor_.height = 1080;
      }
      if (benchmark_.resolution) {
        REQUIRE(monitor_.rate.numerator == 120);
        REQUIRE(monitor_.rate.denominator == 1);
      }
    }
    monitor_.review_pattern = screen_scenario_ == Screen::Masks;
    options.pattern = monitor_;
    try {
      screen_ = std::make_unique<fixture::ScreenCaptureFixture>(std::move(options));
    } catch (const fixture::FixtureDmaUnavailable& unavailable) {
      dma_unavailable(unavailable.what());
      SKIP(unavailable.what());
    }
  }
  if (profile_ == "scratch") {
    scratch_ = std::make_unique<test::WorkflowScratchInputs>(working.path());
    scratch_->Configure(initial_settings);
  }
  if (profile_ == "keypoints")
    REQUIRE_FALSE(initial_settings.workflows.train.overwrite_compiled_dataset);
  std::filesystem::create_directories(working / ".mmltk-data");
  std::ofstream settings_file{working / ".mmltk-data" / "gui.json"};
  REQUIRE(settings_file);
  settings_file << controller::contracts::snapshot_gui_settings(initial_settings).dump();
  settings_file.close();
  notifications_ = std::make_unique<ArtifactNotifications>(diagnostics, firefox_log);
  if (performance_)
    performance_launch_ns_ = common::system::steady_clock_now_ns();
  process_ = std::make_unique<BrowserHostProcess>(
      MMLTK_TEST_MMLTK_GUI_LAUNCHER, diagnostics, runtime_log, firefox_log, working.path(),
      termination, ordinary_fixture_, ordinary_compiled_,
      profile_ == "blocked" || profile_ == "recover" ? "quiet" : profile_, screen_scenario_,
      measurement, logging, high_dpi, h2d, pixel_probes, probe_failure, &inputs_->square(),
      screen_ ? screen_->bus_address() : std::string{}, prefer_copy);
  deadline.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK));
  if (deadline.get() < 0)
    throw std::runtime_error(
        std::string{"failed to create workspace Wayland acceptance deadline: "} +
        std::strerror(errno));
  native_cursor_ = std::make_unique<JsonLineCursor>(diagnostics, 0U);
  browser_cursor_ =
      std::make_unique<JsonLineCursor>(firefox_log, 0U, JsonLineCursor::Format::FirefoxText);
}

void WaylandSession::ConsumeRecords(const bool final) {
  if (screen_scenario_.has_value())
    screen_log_.observe(artifact_sibling(diagnostics, "-application.log"));
  native_cursor_->consume(native, [&](const auto& record) {
    browser.consume_native_gpu(record);
    if (screen_scenario_.has_value())
      screen_audit_.native(record);
    surface_audit.native(record);
    pixel_audit.consume(record);
    report_consumed_record(record, "native");
  });
  if (!native.firefox_terminal && native.firefox_pid > 0)
    process_->retain_peer(native.firefox_pid);
  browser_cursor_->consume(
      browser,
      [&](const auto& record) {
        surface_audit.browser(record);
        if (screen_scenario_.has_value())
          screen_audit_.browser(record, surface_audit);
        pixel_audit.consume(record);
        browser.atlas_draws.failure.report(acceptance_log, "acceptance.atlas_draw.failed",
                                           firefox_log, browser_cursor_->line());
        browser.owned_atlas_failure.report(acceptance_log, "acceptance.owned_atlas.failed",
                                           firefox_log, browser_cursor_->line());
        if (logging)
          browser.prediction_failure.report(acceptance_log, "acceptance.prediction.failed",
                                            firefox_log, browser_cursor_->line());
        const auto event = record.value("event", "");
        if (event == "firefox.adapter.selected")
          display_adapter_seen_ = true;
        if (event == "firefox.canvas.allocation_fault" && record.value("width", 0) == 1234)
          canvas_allocation_failed_ = true;
        if (event == "integration.graphics.recovery") {
          REQUIRE(record.value("manual", false));
          REQUIRE(record.value("visible", false));
          REQUIRE(record.value("reload", false));
          REQUIRE(record.value("detail", std::string{}).contains("out of memory"));
          REQUIRE(profile_ == "workflows-oom");
          graphics_recovery_visible_ = true;
        }
        if (event == "integration.live.segment") {
          const auto origin = record.value("detail", "");
          REQUIRE((origin == "kept" || origin == "reviewed"));
          auto root = std::filesystem::path(record.at("control").template get<std::string>());
          if (root.is_relative())
            root = working / root;
          const auto ordinal = static_cast<std::uint32_t>(scalar(record, "c"));
          const auto segment = scalar(record, "d");
          REQUIRE(ordinal != 0);
          REQUIRE(segment != 0);
          REQUIRE(live_samples_.emplace(origin, PublishedSample{std::move(root), ordinal, segment})
                      .second);
        }
        if (event == "integration.workflow.completed")
          workflow_steps_.insert(record.value("detail", ""));
        if (event == "integration.workflow.pixels")
          workflow_pixels_.insert(record.value("detail", ""));
        report_consumed_record(record, "firefox");
      },
      final);
  browser_failed_ = browser_failed_ || browser.failed_before_termination();
  for (const auto& [generation, evidence] : browser.gallery_generations) {
    const auto digest = native.placeholder_digests.find(generation);
    const auto cardinality = native.placeholder_cardinalities.find(generation);
    if ((digest != native.placeholder_digests.end() && digest->second != evidence.digest) ||
        (cardinality != native.placeholder_cardinalities.end() &&
         cardinality->second != evidence.slots.size()))
      continue;
    native.join_gallery_publication(generation, evidence.slots);
  }
}

void WaylandSession::ArmSampleWriter() {
  const auto& sample = live_samples_.at("kept");
  const auto staging = sample.root.parent_path() / ("." + sample.root.filename().string());
  REQUIRE(std::filesystem::is_regular_file(sample.root / "categories.json"));
  REQUIRE(std::filesystem::is_directory(staging));
  REQUIRE(sample_fifo_.empty());
  // The next ordinal cannot join the published prefix until its staged labels
  // are durable. A FIFO blocks the actual writer open until the UI sees pressure.
  auto gate = backend::data::directory::asset_path(staging, sample.ordinal,
                                                   backend::data::directory::Asset::Annotation);
  REQUIRE(::mkfifo(gate.c_str(), S_IRUSR | S_IWUSR) == 0);
  sample_fifo_ = std::move(gate);
}

void WaylandSession::ReleaseSampleWriter() noexcept {
  if (!sample_fifo_.empty() && sample_reader_.get() < 0)
    sample_reader_.reset(::open(sample_fifo_.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
}

int WaylandSession::PollEvents(std::array<pollfd, 6U>& events) const {
  events = {{
    {.fd = process_->pidfd(), .events = POLLIN, .revents = 0},
    {.fd = notifications_->descriptor(), .events = POLLIN, .revents = 0},
    {.fd = process_->control_fd(), .events = POLLIN, .revents = 0},
    {.fd = deadline.get(), .events = POLLIN, .revents = 0},
    {.fd = screen_ ? screen_->measurement_fd() : -1, .events = POLLIN, .revents = 0},
    {.fd = sample_reader_.get(), .events = POLLIN, .revents = 0},
  }};
  // CLEANUP-IGNORE: Wayland waits on its own artifact and control descriptors and returns status; subprocess capture has different failure policy.
  const int ready = mmltk::common::io::poll_descriptors(events);
  if (ready > 0 && (events[5].revents & POLLIN)) {
    std::array<char, 4096> payload;
    while (::read(sample_reader_.get(), payload.data(), payload.size()) > 0) {
    }
  }
  return ready;
}

void WaylandSession::VerifyLiveSamples() const {
  using namespace backend::data;
  namespace resize = backend::imaging::resample;
  REQUIRE(live_samples_.size() == 2);
  const auto& kept = live_samples_.at("kept");
  const auto& reviewed = live_samples_.at("reviewed");
  REQUIRE(kept.root != reviewed.root);
  REQUIRE(workflow_steps_.contains("live-reviewed-directory"));
  REQUIRE(workflow_steps_.contains("live-writer-pressure"));
  REQUIRE(workflow_steps_.contains("live-writer-failure"));
  std::optional<nlohmann::json> original;
  std::vector<std::uint8_t> clean;
  constexpr unsigned width = 320, height = 256;
  for (const auto& [origin, sample] : live_samples_) {
    const auto stem = sample.root / "train" / std::format("{:06}", sample.ordinal);
    const auto png = test::read_rgba_image(stem.string() + ".png");
    REQUIRE(png.width == width);
    REQUIRE(png.height == height);
    const std::span<const std::uint8_t> rgba(png.pixels.get(), 4 * width * height);
    if (clean.empty())
      clean.assign(rgba.begin(), rgba.end());
    else
      REQUIRE(std::ranges::equal(clean, rgba));
    const auto provenance =
        nlohmann::json::parse(std::ifstream(stem.string() + ".provenance.json"));
    REQUIRE(provenance.at("ordinal") == sample.ordinal);
    const auto segment = nlohmann::json::parse(std::ifstream(sample.root / "segment.json"));
    REQUIRE(segment.at("segment") == sample.segment);
    const auto& objects = provenance.at("objects");
    std::vector<nlohmann::json> lines;
    std::ifstream labels(stem.string() + ".jsonl");
    REQUIRE(labels.good());
    while (labels.peek() != std::char_traits<char>::eof())
      lines.push_back(test::read_json_line(labels));
    REQUIRE(lines.size() == objects.size());
    const auto output = working / ("compiled-live-" + origin);
    const CompilerConfig config{.source_dir = sample.root.string(),
                                .output_dir = output.string(),
                                .split = "train",
                                .target_width = width,
                                .target_height = height,
                                .num_workers = 1};
    DatasetCompiler::compile(DatasetCompiler::prepare(config, {"train"}), 0);
    const auto compiled = CompiledDataset::open(output / "train.bin");
    REQUIRE(compiled.header().image_width == width);
    REQUIRE(compiled.header().image_height == height);
    const auto slot = sample.ordinal - 1;
    REQUIRE(compiled.eligible(slot));
    const auto row = compiled.annotations(slot);
    const auto instances = row.labels;
    REQUIRE(instances.size() == lines.size());
    for (std::size_t i = 0; i < instances.size(); ++i) {
      REQUIRE(instances[i].class_id < compiled.class_names().size());
      CHECK(lines[i].at("class") == compiled.class_names()[instances[i].class_id]);
      CHECK(lines[i].contains("mask_rle") == instances[i].has_mask());
    }
    if (origin == "kept") {
      REQUIRE(provenance.at("origin") == "Kept");
      REQUIRE_FALSE(provenance.at("candidates").empty());
      original = provenance;
      continue;
    }
    REQUIRE(original);
    REQUIRE(provenance.at("origin") == "Reviewed");
    const auto& source = provenance.at("source");
    REQUIRE(source.at("frame").at("session") == original->at("session"));
    REQUIRE(source.at("frame").at("sequence") == original->at("frame"));
    REQUIRE(source.at("model") == original->at("model_generation"));
    REQUIRE(provenance.at("candidates").size() == original->at("candidates").size());
    for (std::size_t i = 0; i < provenance.at("candidates").size(); ++i) {
      const auto& before = original->at("candidates")[i];
      const auto& after = provenance.at("candidates")[i];
      for (const auto field : {"region", "candidate", "class_reference", "raw"})
        CHECK(before.at("decision").at(field) == after.at("decision").at(field));
    }
    const auto manual =
        std::ranges::find_if(objects, [](const auto& entry) { return entry.at("manual") == true; });
    REQUIRE(manual != objects.end());
    const auto line = manual->at("line").get<unsigned>();
    REQUIRE(line > 0);
    REQUIRE(line <= instances.size());
    const auto& mask = instances[line - 1];
    REQUIRE(mask.has_mask());
    const auto runs = row.instance_rle(mask);
    std::vector<float> raw_pixels;
    const auto rgb = compiled.cpu_pixels(slot, raw_pixels);
    REQUIRE_FALSE(runs.empty());
    const auto& capture = source.at("capture");
    const auto& roi = capture.at("sampled");
    const auto sw = roi.at("width").get<unsigned>(), sh = roi.at("height").get<unsigned>();
    const int x =
        capture.at("source_extent").at("width").get<int>() / 2 - 96 - roi.at("x").get<int>();
    const int y =
        capture.at("source_extent").at("height").get<int>() / 2 - 80 - roi.at("y").get<int>();
    const auto geometry = resize::compute_image_resize_geometry(
        sw, sh, width, height,
        source.at("resize") == "Letterbox" ? resize::ImageResizeMode::Letterbox
                                           : resize::ImageResizeMode::Stretch);
    for (const auto& [dx, dy, selected] : std::array<std::tuple<int, int, bool>, 5>{
           {{0, 0, true}, {-20, 0, true}, {0, 20, true}, {52, 0, false}, {20, 20, false}}}) {
      const auto px =
          geometry.offset_x + static_cast<unsigned>((x + dx + 0.5) * geometry.resized_width / sw);
      const auto py =
          geometry.offset_y + static_cast<unsigned>((y + dy + 0.5) * geometry.resized_height / sh);
      REQUIRE(px < width);
      REQUIRE(py < height);
      const auto pixel = py * width + px;
      const bool covered = std::ranges::any_of(runs, [pixel](const auto run) {
        return run.start <= pixel && pixel - run.start < run.length;
      });
      CHECK(covered == selected);
      if (selected || dx == 52) {
        CHECK(rgb[pixel] > 0.8F);
        CHECK(rgb[width * height + pixel] < 0.2F);
        CHECK(rgb[2 * width * height + pixel] < 0.2F);
      }
    }
  }
}

namespace {
[[nodiscard]] controller::contracts::IntegrationControlKind frontend_kind(
    const ExploreAcceptanceGate::ControlObservation& event, const std::uint64_t sequence) {
  using Kind = controller::contracts::IntegrationControlKind;
  REQUIRE(event.event == ExploreAcceptanceGate::ControlEvent::Frontend);
  REQUIRE(event.generation == sequence);
  REQUIRE(std::in_range<std::underlying_type_t<Kind>>(event.slot));
  return static_cast<Kind>(event.slot);
}

[[nodiscard]] constexpr bool held_control_event(
    const ExploreAcceptanceGate::ControlEvent event) noexcept {
  using Event = ExploreAcceptanceGate::ControlEvent;
  return event == Event::HeldWait || event == Event::HeldProceed || event == Event::HeldStale;
}

using ProgressClass = controller::contracts::IntegrationProgressClass;

struct ObservedProgress final {
  std::size_t phase{}, work{};

  bool advance(const BrowserAudit& browser) {
    const auto current = browser.phase_progress_revision;
    if (current == phase && (browser.phase_progress_class != ProgressClass::work ||
                             work == browser.work_progress_revision))
      return false;
    if (current != phase && (phase == 0 || current / 25 != phase / 25))
      std::cout << "workspace-wayland: progress " << browser.phase_progress_name << " (phase "
                << current << ")\n"
                << std::flush;
    phase = current;
    work = browser.work_progress_revision;
    return true;
  }
};
}  // namespace

void WaylandSession::RunWorkflows() {
  // Camera workflows also keep a continuous producer running through edits.
  // Archive settled physical evidence instead of accumulating every frame.
  surface_audit.stream_history = screen_scenario_.has_value() || profile_ == "keypoints";
  pixel_audit.stream_history = screen_scenario_.has_value();
  // Streaming workflows verify selected draws and their exact native pixels.
  // Repeated geometry from the continuous feed is not a finite gallery history.
  browser.retain_surface_reports = !surface_audit.stream_history;
  if (profile_ == "keypoints")
    surface_audit.draw_limit = kAcceptanceRecordLimit * rf::kPresetCatalog.size();
  std::unique_ptr<test::WorkflowArtifactMutation> artifacts;
  if (profile_ == "keypoints")
    artifacts = std::make_unique<test::WorkflowArtifactMutation>(
        working.path(), inputs_->workflows(true).alternate_model(),
        inputs_->workflows(true).empty_model());
  auto& process = *process_;
  using Producer = controller::PresentationSourceKind;
  WithheldSourceEvidence withheld =
      profile_ == "workflows"            ? WithheldSourceEvidence{{Producer::Validation, ""},
                                                                  {Producer::Predict, ""},
                                                                  {Producer::Upscale, ""}}
      : screen_scenario_ == Screen::Full ? WithheldSourceEvidence{{Producer::Live, ""}}
                                         : WithheldSourceEvidence{};
  std::optional<std::size_t> before_graphics_failure;
  arm_timerfd(deadline.get(), kWaylandStartupDeadline, "workflow browser startup");
  ObservedProgress observed_progress;
  std::uint32_t measured_screen_windows = 0U;
  using Gate = controller::contracts::IntegrationWriterGate;
  const auto writer_arm = integration_writer_ordinal(Gate::Arm, screen_scenario_);
  const auto writer_release = integration_writer_ordinal(Gate::Release, screen_scenario_);
  unsigned timing_remounts = 0;
  bool preparing_remount = false;
  bool workflow_expired = false;
  const auto diagnostics_on_exit = [&] {
    std::cerr << "\nworkflow native log:\n"
              << read_tail(runtime_log) << "\nworkflow browser log:\n"
              << read_tail(firefox_log) << std::flush;
  };
  for (;;) {
    ConsumeRecords();
    // Both timing-preference remounts precede capture. Arm the page-owned Live
    // observer only after the final remount has produced its first new phase.
    const bool observation_page =
        screen_scenario_ != Screen::Full ||
        (timing_remounts == 2 && browser.phase_progress_name != "Workflows(Screen(TimingReload))");
    if (observation_page && native.active_peer() && browser.phase_progress_revision)
      withheld.Start(process, working.path(), profile_ == "workflows" && process.prefers_copy());
    if (profile_ == "workflows-oom" && !before_graphics_failure && native.active_peer())
      before_graphics_failure = native.peer_open_count;
    if (browser_failed_ || native.failed_before_termination() || !surface_audit.failure.empty()) {
      diagnostics_on_exit();
      INFO("browser failure: " << browser.failure_blocker());
      INFO("native failure: " << native.failure_blocker());
      INFO("physical evidence: " << surface_audit.failure << "; draws="
                                 << surface_audit.draws.size() << "/" << surface_audit.draw_limit);
      FAIL("workflow browser reported a product or physical ownership failure");
    }
    if (frontend_settled_ && surface_audit.evidence_settled()) {
      withheld.Finish(process, working.path(), surface_audit, acceptance_log, pixel_probes,
                      profile_ == "workflows" && process.prefers_copy(), [&] { ConsumeRecords(); });
      break;
    }
    if (observed_progress.advance(browser)) {
      const auto& phase = browser.phase_progress_name;
      const bool screen_model =
          screen_scenario_.has_value() &&
          (phase.contains("Native") || phase.contains("AwaitPacing") || phase.contains("Onnx") ||
           phase.contains("TensorRt") || phase.contains("Center"));
      // A fresh catalog must fetch and verify each checkpoint before inference.
      const bool catalog_model =
          profile_ == "keypoints" && (phase == "Workflows(Keypoints(PePrepared))" ||
                                      phase == "Workflows(Keypoints(PosePrepared))");
      const bool chooser = screen_scenario_ == Screen::Host && phase.contains("Initial");
      arm_timerfd(deadline.get(),
                  chooser                               ? std::chrono::seconds{120}
                  : screen_model || catalog_model       ? std::chrono::minutes{10}
                  : browser.operation_progress_in_phase ? kWaylandModelDeadline
                  : browser.phase_progress_class == ProgressClass::work
                      ? kWaylandWorkDeadline
                      : kWaylandInteractionDeadline,
                  "workflow phase progress");
      workflow_expired = false;
    }
    if (workflow_expired) {
      diagnostics_on_exit();
      if (logging && process.inspector_port()) {
        const auto prefix = latest_wayland_artifact("workflow-stalled-" + profile_);
        const auto report = process.Inspect({"snapshot", "--out", prefix.string()}, false, true);
        std::cerr << "\nworkflow timeout inspection: " << report.dump().substr(0, 1024) << '\n';
      }
      INFO(browser.phase_progress_name);
      FAIL("rendered workflow exceeded its phase deadline");
    }
    std::array<pollfd, 6U> waits;
    const int ready = PollEvents(waits);
    REQUIRE(ready >= 0);
    if (waits[1].revents)
      notifications_->consume();
    if (waits[2].revents & POLLIN) {
      const auto event = process.receive_explore_event();
      REQUIRE(event.has_value());
      using Event = ExploreAcceptanceGate::ControlEvent;
      if (event->event == Event::FrontendRestartPrepared) {
        REQUIRE(preparing_remount);
        REQUIRE(event->generation == scenario_sequence_);
        preparing_remount = false;
        ++timing_remounts;
        arm_timerfd(deadline.get(), kWaylandStartupDeadline, "packaged timing remount");
        REQUIRE(inspect_script(process, working / "timing-reload.js",
                               "location.reload(); return true;") == true);
        continue;
      }
      // Workflows exercise ordinary gallery opening, so release the fixture's
      // read gates as they arrive. Retained scenarios own delayed-read evidence.
      if (event->event == Event::InitialWait) {
        REQUIRE(process.command_explore(ExploreCommand::ReleaseAll));
        continue;
      }
      if (held_control_event(event->event)) {
        native.RecordHeldControlObservation(*event);
        REQUIRE_FALSE(native.causal_inconsistent);
        if (event->event == Event::HeldWait)
          REQUIRE(process.command_explore(ExploreCommand::HeldRelease));
        continue;
      }
      using Kind = controller::contracts::IntegrationControlKind;
      const auto kind = frontend_kind(*event, scenario_sequence_);
      if (kind == Kind::ArtifactMutationRequested) {
        bool deferred = false;
        const bool mask_review = screen_scenario_ == Screen::Masks;
        if ((profile_ == "keypoints" || mask_review) && event->compiled_index <= writer_release) {
          ConsumeRecords();
          if (mask_review &&
              event->compiled_index == controller::contracts::kIntegrationMaskMonitorResume) {
            REQUIRE(screen_);
            REQUIRE(monitor_.stationary);
            REQUIRE(monitor_.review_pattern);
            REQUIRE(screen_->observations().monitor_selections == 1);
            monitor_.stationary = false;
            screen_->change(monitor_);
          } else if (event->compiled_index == writer_arm)
            ArmSampleWriter();
          else {
            ReleaseSampleWriter();
            REQUIRE(sample_reader_.get() >= 0);
          }
        } else if (screen_scenario_ == Screen::Refused) {
          arm_timerfd(deadline.get(), kWaylandWorkDeadline, "signed saved crop controls");
          inspect_signed_screen_crops(process, working.path(), acceptance_log,
                                      event->compiled_index);
          arm_timerfd(deadline.get(), kWaylandInteractionDeadline,
                      "signed crop native confirmation");
        } else if (screen_scenario_ == Screen::Dma) {
          REQUIRE(event->compiled_index == measured_screen_windows);
          const auto observed = screen_->observations();
          if (!observed.producer_error.empty())
            FAIL(observed.producer_error);
          REQUIRE(observed.active_mode());
          REQUIRE(observed.active_mode()->format.modifier.has_value());
          screen_->begin_measurement();
          deferred = true;
          arm_timerfd(deadline.get(), kWaylandWorkDeadline,
                      "fixed-cadence screen production interval");
        } else if (profile_ == "workflows") {
          REQUIRE(event->compiled_index < 2);
          auto layout = process.Inspect({"layout"});
          const auto& nodes = layout.at("nodes");
          const auto plot = std::ranges::find_if(nodes, [](const auto& n) {
            return n.at("id").is_string() &&
                   n.at("id").template get<std::string>().starts_with("plot.area.") &&
                   !n.at("visible").is_null();
          });
          REQUIRE(plot != nodes.end());
          const auto box = plot->at("visible").get<InspectorRect>();
          inspect_wheel(process, working / "chart-wheel.json", int(box[0] + box[2] * .6),
                        int(box[1] + box[3] * .6), 8, event->compiled_index == 1);
        } else if (screen_scenario_ == Screen::Full && event->compiled_index == 0) {
          auto layout = process.Inspect({"layout"});
          const auto box =
              inspected_control(layout, "live.crop.rectangle").at("visible").get<InspectorRect>();
          const auto image = inspected_control(layout, "live.crop.image").at("css");
          for (const bool ctrl : {false, true}) {
            layout = inspect_wheel(process, working / "crop-wheel.json", int(box[0] + box[2] / 2),
                                   int(box[1] + box[3] / 2), -96, ctrl);
            REQUIRE(inspected_control(layout, "live.crop.rectangle").at("visible") == box);
            REQUIRE(inspected_control(layout, "live.crop.image").at("css") == image);
          }
          const auto encoder = inspect_workspace_encoder(process, working.path(), 1.5);
          append_acceptance_record(acceptance_log, {{"event", "acceptance.workspace.encoder"},
                                                    {"profile", profile_},
                                                    {"control", "live.crop.image"},
                                                    {"encoding", encoder}});
          REQUIRE(encoder.at("all_canvas_draws_inline") == true);
        } else if (screen_scenario_ == Screen::Full && event->compiled_index == 1) {
          arm_timerfd(deadline.get(), kWaylandWorkDeadline, "packaged crop strip interactions");
          apply_single_screen_crop(process, working.path());
          arm_timerfd(deadline.get(), kWaylandInteractionDeadline,
                      "native crop draft confirmation");
        } else if (screen_scenario_ == Screen::Full && event->compiled_index == 2) {
          const auto layout = process.Inspect({"layout"});
          const auto toggle = inspected_bounds(layout, "live.tracking.pace");
          const auto timing = inspected_bounds(layout, "live.card.ttd");
          REQUIRE(toggle.height > 0);
          check_horizontal_containment(toggle, inspected_bounds(layout, "live.card.tracking"));
          const auto& nodes = layout.at("nodes");
          for (const char* label : {"Annotation delay", "Source to display"}) {
            INFO(label);
            const auto row = std::ranges::find_if(nodes, [&](const auto& n) {
              return n.at("kind") == "text" && n.at("text") == label;
            });
            REQUIRE(row != nodes.end());
            const auto caption = inspected_bounds(*row);
            REQUIRE(caption.height > 0);
            check_horizontal_containment(caption, timing);
          }
        } else if (screen_scenario_ == Screen::Full && event->compiled_index == 4) {
          check_stopped_live_preview(process, working.path());
          capture_inspected_window(process, "ui-redesign/live-stopped");
        } else if (screen_) {
          REQUIRE(event->compiled_index == (screen_scenario_ == Screen::Full ? 3 : 0));
          if (screen_scenario_ == Screen::Permission) {
            REQUIRE(screen_->wait_for(backend::media::capture::test_support::PortalStep::Start));
          } else {
            REQUIRE(screen_scenario_ == Screen::Full);
            REQUIRE(screen_->observations().monitor_selections == 1);
            monitor_.width = 864;
            monitor_.height = 704;
            screen_->change(monitor_);
          }
        } else if (scratch_) {
          REQUIRE(event->compiled_index == 0);
          ConsumeRecords();
          const auto& fresh = browser.scratch_records.at("integration.scratch.fresh-session");
          scratch_->PrepareResume(browser.scratch_records.at("integration.scratch.prepared")
                                      .at("control")
                                      .get<std::string>(),
                                  fresh.at("control").get<std::string>(),
                                  fresh.at("detail").get<std::string>());
        } else {
          REQUIRE(artifacts);
          REQUIRE(profile_ == "keypoints");
          REQUIRE(event->compiled_index >=
                  controller::contracts::kIntegrationFirstKeypointArtifact);
          const auto index = static_cast<std::uint32_t>(
              event->compiled_index - controller::contracts::kIntegrationFirstKeypointArtifact);
          if (index == 0)
            REQUIRE(native.ArmLiveArtifactFailure(artifacts->artifact().string()));
          if (index == 1) {
            ConsumeRecords();
            REQUIRE(native.expected_live_failures == 1);
            REQUIRE_FALSE(native.expected_live_artifact_failure);
            // The refusal frame must be sampled while the fixture artifact is absent.
            REQUIRE(browser.keypoint_pixels.contains("live-failure-raw"));
            REQUIRE(browser.keypoint_pixels.contains("live-filtered-detections"));
            const auto& retained = browser.keypoint_pixels.at("live-failure-raw");
            REQUIRE(retained.value("current_receipt", false));
            REQUIRE(retained.value("matched", false));
            REQUIRE(scalar(retained, "a") >
                    scalar(browser.keypoint_pixels.at("live-filtered-detections"), "a"));
            REQUIRE(scalar(retained, "drawn_source") == scalar(retained, "a"));
            REQUIRE(scalar(retained, "drawn_presentation") == scalar(retained, "b"));
          }
          artifacts->Apply(index);
        }
        if (!deferred)
          REQUIRE(process.command_explore(ExploreCommand::ArtifactMutationReady));
      } else if (kind == Kind::Settled) {
        REQUIRE_FALSE(frontend_settled_);
        if (screen_scenario_ == Screen::Full && timing_remounts < 2) {
          REQUIRE_FALSE(preparing_remount);
          const auto mark =
              inspect_script(process, working / "timing-mark.js",
                             "return sessionStorage.getItem('mmltk.acceptance.ttd.reload');");
          REQUIRE(mark == (timing_remounts == 0 ? "average-off" : "compact-off"));
          preparing_remount = true;
          REQUIRE(process.command_explore(ExploreCommand::RestartFrontend));
          continue;
        }
        frontend_settled_ = true;
      } else if (kind == Kind::Failed) {
        INFO(process.frontend_failure());
        diagnostics_on_exit();
        FAIL("rendered workflow failed");
      } else {
        REQUIRE(kind == Kind::Progress);
      }
    }
    if (waits[4].revents & POLLIN) {
      screen_audit_.record_window(screen_->finish_measurement());
      ++measured_screen_windows;
      REQUIRE(process.command_explore(ExploreCommand::ArtifactMutationReady));
    }
    if (waits[0].revents) {
      ConsumeRecords();
      diagnostics_on_exit();
      INFO(browser.phase_progress_name);
      FAIL("rendered workflow exited before shutdown");
    }
    // A timer and the last control message may be in the same poll result.
    // Let the next drain decide failure, settlement or a new phase first.
    workflow_expired = waits[3].revents != 0;
  }
  CHECK(display_adapter_seen_);
  if (profile_ == "keypoints" || screen_scenario_ == Screen::Masks)
    VerifyLiveSamples();
  if (screen_scenario_.has_value()) {
    REQUIRE(workflow_steps_.contains("screen-stopped"));
    if (screen_scenario_ == Screen::Refused)
      inspect_builtin_live_profile(process, working.path());
    if (screen_) {
      REQUIRE(screen_->wait_for_close());
      const auto facts = screen_->observations();
      const auto sessions =
          screen_scenario_ == Screen::Full || screen_scenario_ == Screen::Refused ? 2U : 1U;
      REQUIRE(facts.calls ==
              std::array<unsigned, 4>{sessions, sessions, sessions,
                                      screen_scenario_ == Screen::Permission ? 0U : sessions});
      REQUIRE(facts.monitor_selections == sessions);
      REQUIRE(facts.session_closes == sessions);
      if (screen_scenario_ == Screen::Permission) {
        REQUIRE(facts.request_closes == 1);
        REQUIRE(native.live_completed_frames == 0);
      } else {
        REQUIRE(facts.published > 0);
        REQUIRE(facts.targeted_by_serial);
      }
    } else {
      REQUIRE(screen_scenario_ == Screen::Host);
      ScreenAudit stop;
      stop.read_application(screen_log_);
      auto evidence = stop.portal_evidence(true);
      REQUIRE(process.pidfd() >= 0);
      std::array<pollfd, 1> child{{{.fd = process.pidfd(), .events = POLLIN, .revents = 0}}};
      REQUIRE(mmltk::common::io::poll_descriptors(child, 0) == 0);
      evidence["event"] = "acceptance.screen.stop_released";
      evidence["child_alive"] = true;
      append_acceptance_record(acceptance_log, std::move(evidence));
    }
  } else if (profile_ == "workflows-oom") {
    REQUIRE(canvas_allocation_failed_);
    REQUIRE(graphics_recovery_visible_);
    REQUIRE(before_graphics_failure);
    CHECK(native.peer_open_count == *before_graphics_failure);
    REQUIRE(workflow_steps_.contains("train-after-graphics-failure"));
  } else if (profile_ == "scratch") {
    REQUIRE(scratch_);
    REQUIRE(browser.scratch_complete());
    REQUIRE((workflow_steps_ ==
             std::set<std::string>{"scratch-prepared", "scratch-stopped", "scratch-resumed"}));
    const auto& resumed = browser.scratch_records.at("integration.scratch.resumed-session");
    scratch_->VerifyResume(resumed.at("control").get<std::string>(),
                           resumed.at("detail").get<std::string>());
  } else if (profile_ == "keypoints") {
    CHECK(browser.workflow_keyboard.contains("predict.annotate"));
    CHECK(browser.workflow_keyboard.contains("predict.upscale.basic"));
    CHECK((workflow_steps_ == std::set<std::string>{"live-reviewed-directory",
                                                    "live-writer-pressure",
                                                    "live-writer-failure",
                                                    "keypoint-compile",
                                                    "explore-export-empty",
                                                    "explore-export-saved",
                                                    "keypoint-explore",
                                                    "keypoint-explore-edit-save",
                                                    "keypoint-train-oks",
                                                    "keypoint-validate-oks",
                                                    "keypoint-validate",
                                                    "keypoint-export",
                                                    "keypoint-predict",
                                                    "keypoint-predict-upscale",
                                                    "keypoint-predict-edit-save",
                                                    "live-capture-only",
                                                    "live-production-analysis",
                                                    "keypoint-live-edit-save",
                                                    "live-filtered-detections",
                                                    "live-filtered-document",
                                                    "live-empty-document",
                                                    "live-zero-detections",
                                                    "live-model-failed",
                                                    "live-ttd",
                                                    "live-new-model-restart",
                                                    "model-pe-selection",
                                                    "model-keypoint-selection",
                                                    "live-preset-selected",
                                                    "live-failure-raw",
                                                    "live-upscale",
                                                    "live-import-clean",
                                                    "keypoint-live-upscale-edit-save",
                                                    "catalog-pe-predict",
                                                    "catalog-pe-image",
                                                    "catalog-keypoint-train-oks",
                                                    "model-catalog-selection",
                                                    "catalog-predict"}));
    CHECK((workflow_pixels_ ==
           std::set<std::string>{
             "keypoint-explore", "keypoint-validate", "keypoint-predict",
             "keypoint-predict-upscale", "live-capture-only", "live-production-analysis",
             "live-filtered-detections", "live-zero-detections", "live-new-model-restart",
             "live-failure-raw", "live-upscale", "live-import-clean", "catalog-pe-image"}));
    const auto exports = working / "output" / "explore";
    CHECK_FALSE(std::filesystem::exists(exports / "run-0001" / "dataset"));
    const auto dataset = exports / "run-0002" / "dataset";
    REQUIRE(std::filesystem::is_regular_file(dataset / "categories.json"));
    const auto manifest = nlohmann::json::parse(std::ifstream(dataset / "export.json"));
    REQUIRE(manifest.at("images").size() ==
            static_cast<std::size_t>(ordinary_fixture_.num_images - 1));
    CHECK(manifest.at("annotation_types") ==
          nlohmann::json{{"boxes", true}, {"masks", false}, {"skeletons", true}});
    CHECK(manifest.at("split") == "train");
    for (const auto& image : manifest.at("images")) {
      const auto index = image.at("exported_index").get<unsigned>();
      CHECK(image.at("compiled_index") == index);
      const auto stem = dataset / "train" / std::format("{:06}", index);
      REQUIRE(std::filesystem::file_size(stem.string() + ".png") > 32U);
      std::ifstream labels(stem.string() + ".jsonl");
      for (const auto name : {"person", "marker"}) {
        const auto object = test::read_json_line(labels);
        CHECK(object.at("class") == name);
        CHECK(object.contains("keypoints"));
        CHECK(object.contains("bbox_xyxy"));
        CHECK_FALSE(object.contains("mask_rle"));
      }
      CHECK(labels.peek() == std::ifstream::traits_type::eof());
    }
    REQUIRE(browser.keypoint_pixels_complete());
    REQUIRE(browser.keypoint_catalog_complete());
    REQUIRE(native.expected_live_failures == 1);
    REQUIRE_FALSE(native.expected_live_artifact_failure);
    REQUIRE(native.live_completed_frames >= 4);
    REQUIRE(native.annotation_copied);
    REQUIRE(native.annotation_edited);
    REQUIRE(std::filesystem::is_regular_file(working / "export" / "model.onnx"));
    REQUIRE(std::filesystem::is_directory(working / "annotations"));
    controller::contracts::GuiSettingsState persisted;
    REQUIRE(controller::contracts::load_gui_settings_file(
        (working / ".mmltk-data" / "gui.json").string(), persisted));
    REQUIRE(persisted.workflows.live.enable_model);
    REQUIRE(persisted.workflows.live.display.confidence == 0.0F);
    REQUIRE(persisted.workflows.predict.request.threshold == 0.0F);
    REQUIRE(persisted.workflows.train.overwrite_compiled_dataset);
    const auto& artifact = browser.keypoint_training_artifact;
    const auto& preset = persisted.workflows.train.request.preset_name;
    REQUIRE(native.CatalogTrainingCompleted(scalar(artifact, "b"), preset,
                                            persisted.workflows.train.request.resolution));
    const auto directory = browser.keypoint_training_output.value("control", "");
    REQUIRE(test::canonical_fixture_path(persisted.workflows.train.output.directory, directory));
    REQUIRE_NOTHROW(inputs_->workflows(true).VerifyCatalogTraining(
        working.path(), directory, artifact.value("control", ""), artifact.value("detail", ""),
        preset));
  } else {
    CHECK((workflow_steps_ == std::set<std::string>{"train",
                                                    "validation",
                                                    "validation_layer_settled",
                                                    "validation_original",
                                                    "compiled",
                                                    "image",
                                                    "video",
                                                    "stop",
                                                    "export_stop",
                                                    "export_stop_narrow_dark",
                                                    "theme",
                                                    "narrow",
                                                    "chart_legend",
                                                    "chart_pan",
                                                    "chart_retained_expanded",
                                                    "chart_retained_back",
                                                    "chart_retained_hidden",
                                                    "chart_retained_revealed",
                                                    "chart_retained_navigation",
                                                    "chart_tile_0",
                                                    "chart_tile_1",
                                                    "chart_tile_2",
                                                    "chart_tile_3",
                                                    "chart_tile_4",
                                                    "chart_expanded",
                                                    "chart_aspect_0",
                                                    "chart_aspect_1",
                                                    "chart_aspect_2",
                                                    "chart_aspect_3",
                                                    "chart_aspect_4",
                                                    "chart_aspect_5",
                                                    "chart_wheel_grid_0",
                                                    "chart_wheel_grid_1",
                                                    "chart_wheel_grid_2",
                                                    "chart_wheel_grid_3",
                                                    "chart_wheel_grid_4",
                                                    "chart_wheel_grid_5",
                                                    "chart_wheel_trusted_0",
                                                    "chart_wheel_trusted_1",
                                                    "chart_wheel_expanded_0",
                                                    "chart_wheel_expanded_1",
                                                    "chart_wheel_expanded_2",
                                                    "chart_wheel_expanded_3",
                                                    "chart_wheel_expanded_4",
                                                    "chart_wheel_expanded_5",
                                                    "performance_chart_0",
                                                    "performance_chart_1",
                                                    "all_chart_tile_0",
                                                    "all_chart_tile_1",
                                                    "all_chart_tile_2",
                                                    "all_chart_tile_3",
                                                    "all_chart_tile_4",
                                                    "all_chart_tile_5",
                                                    "all_chart_tile_6",
                                                    "all_chart_tile_7",
                                                    "all_chart_tile_8"}));
    CHECK(
        (workflow_pixels_ == std::set<std::string>{"progress", "train", "performance", "validation",
                                                   "validate-to-explore", "detail", "compiled",
                                                   "image", "video", "stop", "theme", "narrow"}));
    INFO(browser.training_progress_bars);
    REQUIRE(browser.training_progress_complete());
    std::array<bool, 2> matched_pass{};
    std::ifstream metrics(working / "training" / "metrics.jsonl");
    REQUIRE(metrics.good());
    std::string metric_line;
    while (std::getline(metrics, metric_line)) {
      const auto record = nlohmann::json::parse(metric_line);
      for (std::size_t index = 0; index < matched_pass.size(); ++index) {
        const auto& bar = browser.training_progress_bars[index];
        if (record.at("sequence") != bar.at("sequence"))
          continue;
        const auto& pass = record.at("progress");
        const auto purpose = pass.value("evaluation_purpose", nlohmann::json{});
        REQUIRE(pass.at("phase") == bar.at("phase"));
        REQUIRE((purpose.is_null() ? nlohmann::json("None") : purpose) == bar.at("purpose"));
        REQUIRE(pass.at("scope") == bar.at("scope"));
        REQUIRE(pass.at("model_id") == bar.at("model"));
        REQUIRE(record.at("evaluated_weights") == bar.at("weights"));
        REQUIRE(pass.at("completed_images") == bar.at("completed"));
        REQUIRE(pass.at("total_images") == bar.at("total"));
        matched_pass[index] = true;
      }
    }
    REQUIRE(matched_pass[0]);
    REQUIRE(matched_pass[1]);
    CHECK(browser.validate_to_explore_pixels);
    const auto prediction_output_blocker = browser.prediction_output_blocker();
    if (logging && !prediction_output_blocker.empty() &&
        browser.prediction_failure.record().is_null())
      append_acceptance_record(acceptance_log,
                               {{"event", "acceptance.prediction.incomplete"},
                                {"level", "error"},
                                {"detail", prediction_output_blocker},
                                {"media_disabled", browser.prediction_no_outputs},
                                {"saving_controls", browser.prediction_saving_controls},
                                {"saved_media", browser.prediction_outputs}});
    INFO(prediction_output_blocker);
    CHECK(prediction_output_blocker.empty());
    INFO(browser.validation_progressive);
    INFO(browser.validation_restored_tiles);
    REQUIRE(browser.validation_samples_complete());
    for (const auto& record : browser.validation_saved_samples) {
      const auto directory = std::filesystem::path(record.value("control", ""));
      const auto file =
          (directory.is_absolute() ? directory : working / directory) / record.value("detail", "");
      INFO(file.string());
      REQUIRE(std::filesystem::is_regular_file(file));
      REQUIRE(std::filesystem::file_size(file) > 32U);
      std::ifstream png(file, std::ios::binary);
      std::array<unsigned char, 8> signature{};
      png.read(reinterpret_cast<char*>(signature.data()), signature.size());
      CHECK(signature == std::array<unsigned char, 8>{137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U});
      CHECK_FALSE(std::filesystem::exists(file.string() + ".partial"));
    }
    CHECK(browser.validation_confidence_complete());
    CHECK(browser.validation_layout_complete());
    CHECK(browser.workflow_gpus_complete());
    CHECK(browser.workflow_keyboard.contains("navigation.system_info"));
    CHECK(browser.workflow_keyboard.contains("settings.close"));
    CHECK(browser.workflow_keyboard.contains("validate.detail.original"));
    CHECK(browser.workflow_keyboard.contains("validate.detail.close"));
    CHECK(browser.training_sources_complete());
    controller::contracts::GuiSettingsState persisted;
    REQUIRE(controller::contracts::load_gui_settings_file(
        (working / ".mmltk-data" / "gui.json").string(), persisted));
    CHECK(persisted.workflows.explore.source_transfer == backend::data::SourceTransfer::H2d);
    REQUIRE(persisted.workflows.train.request.device_ids.size() == 1U);
    CHECK(persisted.workflows.train.request.device_ids.front() ==
          browser.workflow_gpu_selected.at("train")[0]);
    CHECK(persisted.workflows.validate.request.device_id ==
          browser.workflow_gpu_selected.at("validate")[0]);
    CHECK(persisted.workflows.predict.request.device_id ==
          browser.workflow_gpu_selected.at("predict")[0]);
    CHECK(persisted.workflows.export_state.device_id ==
          browser.workflow_gpu_selected.at("export")[0]);
    CHECK(browser.primary_phase_progress.contains("train.primary:light"));
    CHECK(browser.primary_phase_progress.contains("validate.primary:light"));
    CHECK(browser.primary_phase_progress.contains("predict.primary:light"));
    CHECK(browser.primary_phase_progress.contains("export.primary:light"));
    CHECK(browser.primary_phase_progress.contains("export.primary:dark"));
    CHECK(browser.primary_active_themes.contains(false));
    CHECK(browser.primary_active_themes.contains(true));
    CHECK_FALSE(surface_audit.surfaces.empty());
    if (profile_ == "workflows")
      check_inspected_charts(process, working.path(), persisted.ui);
  }
  if (screen_scenario_ == Screen::Masks) {
    auto layout = process.Inspect({"layout"});
    REQUIRE(layout.at("kind") == "iced-operation-tree");
    REQUIRE_FALSE(layout.at("truncated").get<bool>());
    const auto initial = layout.at("viewport").get<std::array<int, 2>>();
    const auto screen_script = working / "inspector-screen.js";
    test::write_text_file(screen_script, "return screen.availWidth;");
    const auto monitor = process.Inspect({"script", "--script", screen_script.string()}).get<int>();
    const double scale = layout.at("scale").get<double>();
    REQUIRE(scale == 1.0);
    constexpr std::array navigation{
      "navigation.train",    "navigation.validate", "navigation.predict", "navigation.export",
      "navigation.annotate", "navigation.explore",  "navigation.live"};
    const auto inspect_page = [&](const char* id) {
      layout = process.Inspect({"click", "--id", id});
      const auto page = std::string_view{id}.substr(std::string_view{"navigation."}.size());
      if (page != "explore")
        layout = setup_at_start(process, layout);
      check_inspected_columns(layout, page);
    };
    const std::array desktop_widths{1019, 1020, 1500, 1920, 2560, monitor};
    std::set<int> tab_widths{1020, 1500, 1920, 2560};
    for (const int width : desktop_widths) {
      layout = resize_inspected_window(process, width, width == 1500 ? 1100 : initial[1]);
      if (width <= initial[0])
        REQUIRE(layout.at("viewport").at(0) == width);
      if (width >= 1920 && monitor >= 1920)
        REQUIRE(layout.at("viewport").at(0).get<int>() > 1500);
      if (!find_inspected_control(layout, "live.last-frame.hide"))
        layout = show_last_live_frame(process, working.path());
      check_inspected_columns(layout, "live");
      // This fixture uses the square center crop. Fitting is height-limited
      // when the controls below the image leave less room than the column width.
      const auto space = inspected_bounds(layout, "workflow.workspace");
      const auto image = inspected_bounds(layout, "workflow.visual.workspace");
      const auto strip = inspected_bounds(layout, "live.crop.strip");
      const auto actions = inspected_bounds(layout, "live.secondary.scroll");
      const auto header = inspected_bounds(layout, "live.preview.toolbar");
      const auto crop = inspected_bounds(layout, "live.crop.toolbar");
      const auto fit = inspected_bounds(layout, "live.fit");
      for (const auto& bar : {header, crop}) {
        check_horizontal_alignment(bar, space);
      }
      CHECK(std::abs(header.y - space.y) < 1.0);
      CHECK(crop.y >= image.y + image.height - 1.0);
      check_horizontal_containment(strip, crop);
      CHECK(std::abs(strip.x - crop.x - (crop.x + crop.width - strip.x - strip.width)) < 1.0);
      CHECK(std::abs(strip.x + strip.width - fit.x - fit.width) < 1.0);
      const auto fields = inspected_bounds(layout, "live.crop.fields");
      const auto remove = inspected_bounds(layout, "live.crop.remove");
      CHECK(strip.contains(fields));
      CHECK(std::abs(fields.x - strip.x) < 1.0);
      CHECK(std::abs(fields.x + fields.width - remove.x - remove.width) < 1.0);
      const auto hold = inspected_bounds(layout, "live.sample.hold");
      CHECK(std::abs(hold.x - strip.x) < 1.0);
      CHECK(std::abs(hold.width - 84.0) < 1.0);
      CHECK(actions.contains(hold));
      for (const auto id :
           {"live.sample.next", "live.sample.resume", "live.sample.keep", "live.sample.refine"}) {
        INFO(id);
        const auto peer = inspected_bounds(layout, id);
        CHECK(std::abs(peer.width - hold.width) < 1.0);
        CHECK(std::abs(peer.y - hold.y) < 1.0);
        CHECK(actions.contains(peer));
      }
      CHECK(image.width > 0.0);
      CHECK(std::abs(image.width - image.height) < 1.0);
      CHECK(std::abs(image.x + image.width / 2 - (space.x + space.width / 2)) < 1.0);
      CHECK(std::abs(image.y - header.y - header.height) < 1.0);
      CHECK(image.width <= space.width + 1.0);
      CHECK(actions.y + actions.height <= space.y + space.height + 1.0);
      CHECK((std::abs(image.width - space.width) < 1.0 ||
             std::abs(actions.y + actions.height - space.y - space.height) < 1.0));
      const auto canvas = inspected_control(layout, "workflow.visual.workspace").at("css");
      const auto live_primary = inspected_control(layout, "live.primary").at("visible");
      REQUIRE_FALSE(live_primary.is_null());
      for (const auto target : {"live.crop.strip", "live.masks", "live.secondary.scroll"}) {
        const auto lower = inspected_control(layout, target).at("css");
        CHECK(lower[1].get<double>() >= canvas[1].get<double>() + canvas[3].get<double>() - 1);
      }
      check_compact_timing(layout);
      if (width == 1500)
        check_retained_live_wheel(process, working.path(), layout);
      capture_inspected_window(process, "ui-redesign/live-width-" + std::to_string(width));
      if (tab_widths.erase(layout.at("viewport").at(0).get<int>())) {
        layout = reveal_inspected_control(process, std::move(layout), "live.card.ttd");
        capture_inspected_window(process, "studio-redesign/ttd-light-" + std::to_string(width));
        process.Inspect({"scroll", "--id", "workflow.inspector.scroll", "--dy", "-50000"});
        for (const auto id : navigation) {
          inspect_page(id);
          const std::string_view page =
              std::string_view(id).substr(std::string_view{"navigation."}.size());
          if (page == "train" || page == "validate" || page == "predict" || page == "export") {
            const auto primary = inspected_control(layout, std::string{page} + ".primary")
                                     .at("css")
                                     .get<InspectorRect>();
            const auto& nodes = layout.at("nodes");
            const auto below = std::ranges::find_if(nodes, [&](const auto& node) {
              return page == "train" ? node.at("id") == "train.dataset.options"
                                     : node.at("kind") == "text" && node.at("text") == "Deployment";
            });
            REQUIRE(below != nodes.end());
            const auto box = below->at("css").get<InspectorRect>();
            const auto setup =
                inspected_control(layout, "workflow.setup").at("css").get<InspectorRect>();
            const auto scroll =
                inspected_control(layout, "application.page.scroll").at("css").get<InspectorRect>();
            CHECK(scroll[1] + scroll[3] <= primary[1]);
            const auto body = inspected_control(layout, "application.horizontal.scroll")
                                  .at("css")
                                  .get<InspectorRect>();
            CHECK(setup[1] + setup[3] <= primary[1]);
            CHECK(primary[1] + primary[3] <= body[1] + body[3]);
            REQUIRE(visible_control(layout, std::string{page} + ".primary") == primary);
            check_horizontal_containment(box, scroll);
            check_horizontal_containment(primary, setup);
          }
          capture_inspected_window(process,
                                   std::string{"ui-redesign/"} + id + "-" + std::to_string(width));
          if (page == "train")
            inspect_train_settings(process, working.path(), layout);
          if (width == 1020 && std::string_view(id) == "navigation.annotate")
            check_icon_tooltip(process, working.path(), layout);
        }
      }
      if (width == 1500) {
        layout = process.Inspect({"click", "--id", "navigation.train"});
        check_model_title(process, working.path(), setup_at_start(process, layout));
        capture_inspected_window(process, "ui-redesign/model-controls-light");
        check_coco_options(process, working.path());
        process.Inspect({"click", "--id", "navigation.settings"});
        process.Inspect({"click", "--id", "settings.dark_mode"});
        capture_inspected_window(process, "ui-redesign/settings-dark");
        process.Inspect({"click", "--id", "settings.close"});
        capture_inspected_window(process, "ui-redesign/model-controls-dark");
        for (const int dark_width : {1020, 1500}) {
          resize_inspected_window(process, dark_width, 1100);
          for (const auto id : navigation) {
            inspect_page(id);
            capture_inspected_window(process, std::string{"studio-redesign/dark-"} + id + "-" +
                                                  std::to_string(dark_width));
            if (std::string_view(id) == "navigation.live") {
              if (dark_width == 1020) {
                layout = reveal_inspected_control(process, std::move(layout),
                                                  "live.assist.layer.1.spectrum");
                capture_inspected_window(process, "ui-redesign/spectrum-dark-1020");
              }
              layout = reveal_inspected_control(process, std::move(layout), "live.card.ttd");
              capture_inspected_window(process,
                                       "studio-redesign/ttd-dark-" + std::to_string(dark_width));
              process.Inspect({"scroll", "--id", "workflow.inspector.scroll", "--dy", "-50000"});
            }
          }
        }
        process.Inspect({"click", "--id", "navigation.settings"});
        process.Inspect({"click", "--id", "settings.dark_mode"});
        process.Inspect({"click", "--id", "settings.close"});
        process.Inspect({"click", "--id", "navigation.live"});
      }
    }
    const auto settings_file = working / ".mmltk-data" / "gui.json";
    ArtifactNotifications changes{settings_file, settings_file};
    layout = reveal_inspected_control(process, process.Inspect({"layout"}), "live.rate.custom");
    process.Inspect({"type", "--id", "live.rate.custom", "--text", "60000/1001"});
    process.Inspect({"click", "--id", "live.rate.apply"});
    await_studio_settings(process, settings_file, changes, deadline.get(),
                          [](const auto& workflows) {
                            return workflows.live.rate_cap.numerator == 60000 &&
                                   workflows.live.rate_cap.denominator == 1001;
                          });
    process.Inspect({"click", "--id", "live.rate.source"});
    await_studio_settings(
        process, settings_file, changes, deadline.get(), [](const auto& workflows) {
          return workflows.live.rate_cap.numerator == 0 && workflows.live.rate_cap.denominator == 1;
        });
    layout = process.Inspect({"click", "--id", "navigation.explore"});
    check_inspected_explore_order(process, settings_file, deadline.get());
    process.Inspect({"scroll", "--id", "explore.pane.dataset_details.scroll", "--dy", "3000"});
    layout = process.Inspect({"click", "--id", "explore.details.render.toggle"});
    for (const int width : desktop_widths) {
      layout = resize_inspected_window(process, width, initial[1]);
      check_inspected_columns(layout, "explore");
      inspect_explore_filters(process, layout);
      CHECK(std::ranges::any_of(layout.at("nodes"),
                                [](const auto& node) { return node.at("text") == "Revision"; }));
      capture_inspected_window(process, "ui-redesign/explore-width-" + std::to_string(width));
    }
    check_studio_navigation(process, working.path(), initial[1]);
    process.Inspect({"click", "--id", "navigation.live"});
    check_inspected_settings(process, 1020, 340);
    // Exercise independent scrolling even when the compact setup fits the initial window.
    layout = resize_inspected_window(process, initial[0], 800);
    layout = setup_at_start(process, layout);
    show_last_live_frame(process, working.path());
    layout = process.Inspect({"click", "--id", "workflow.visual.workspace"});
    const auto baseline = vertical_offset(layout, "workflow.setup.scroll");
    const auto inspector = vertical_offset(layout, "workflow.inspector.scroll");
    const auto center = inspected_control(layout, "workflow.visual.workspace").at("css");
    const auto pinned = inspected_control(layout, "live.primary").at("visible");
    layout = process.Inspect(
        inspected_scroll(layout, inspected_control(layout, "workflow.setup.scroll"), 0, 400));
    CHECK(vertical_offset(layout, "workflow.setup.scroll") > baseline);
    CHECK(vertical_offset(layout, "workflow.inspector.scroll") == inspector);
    CHECK(inspected_control(layout, "workflow.visual.workspace").at("css") == center);
    CHECK(inspected_control(layout, "live.primary").at("visible") == pinned);
    layout = reveal_inspected_control(process, std::move(layout), "live.profile.name");
    layout = process.Inspect({"type", "--id", "live.profile.name", "--text", "Inspector fixture"});
    CHECK(std::ranges::any_of(layout.at("nodes"), [](const auto& node) {
      return node.at("id") == "live.profile.name" && node.at("kind") == "focusable" &&
             node.at("focused") == true;
    }));
    process.Inspect({"highlight", "--id", "live.profile.name"});
    capture_inspected_window(process, "gui-inspector");
    process.Inspect({"highlight", "--id", ""});
    check_assist_controls(process, working.path());
    layout = resize_inspected_window(process, initial[0], initial[1]);
    REQUIRE(layout.at("viewport") == initial);
  }
  process.interrupt();
  arm_timerfd(deadline.get(), kWaylandShutdownDeadline, "workflow shutdown");
  const auto terminal = await_shutdown(process, deadline.get());
  REQUIRE(terminal.has_value());
  ConsumeRecords(true);
  native_cursor_->finish();
  INFO(surface_audit.joined_failure());
  CHECK(surface_audit.joined_failure().empty());
  CHECK(*terminal == 0);
  CHECK(native.peer_open_count > 0U);
  CHECK(native.peer_close_count == native.peer_open_count);
  CHECK(native.shutdown_requested);
  CHECK(native.firefox_terminal);
  CHECK(native.shutdown_complete);
  CHECK_FALSE(native.shutdown_incomplete);
  CHECK_FALSE(native.worker_failed);
  CHECK_FALSE(browser_failed_);
  if (screen_scenario_.has_value()) {
    if (pixel_probes && screen_scenario_ == Screen::Dma) {
      INFO(pixel_audit.failure);
      REQUIRE(pixel_audit.failure.empty());
      REQUIRE(pixel_audit.typed_joined > 0);
    }
    screen_audit_.read_application(
        screen_log_, screen_ && screen_scenario_ != Screen::Permission ? &monitor_ : nullptr);
    screen_audit_.check(*screen_scenario_, profile_, acceptance_log, surface_audit, monitor_,
                        screen_
                            ? screen_->observations()
                            : backend::media::capture::test_support::ScreenFixtureObservations{});
  }
}

namespace {
// Preserve only the first and last paired identities and intervening changes.
// These marks are emitted by ordinary canvas submissions with tracing disabled.
nlohmann::json performance_layout(const BrowserHostProcess& process,
                                  const std::filesystem::path& directory) {
  const auto file = directory / "performance-workload.js";
  test::write_text_file(file, R"JS(
  return (async () => {
   const ctx = document.querySelector("canvas")?.getContext("webgpu"), proto = window.GPUCanvasContext.prototype;
   const method = Object.getOwnPropertyDescriptor(proto, "markWorkspaceFrame");
   const first = new Uint32Array(9), last = new Uint32Array(9);
   let count = 0, captureChanged = false, revisionChanged = false;
   if (method) Object.defineProperty(proto, "markWorkspaceFrame", {...method, value: function() {
    const result = Reflect.apply(method.value, this, arguments);
    if (this === ctx) {
     last.set(arguments);
     if (!count++) first.set(last);
     captureChanged ||= last[0] !== first[0] || last[1] !== first[1] || last[2] !== first[2] || last[3] !== first[3];
     revisionChanged ||= last[4] !== first[4] || last[5] !== first[5];
    }
    return result;
   }});
   try {
    const redraw = () => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)));
    await window.mmltkInspector.layout(); await redraw();
    const before = count, tree = await window.mmltkInspector.layout();
    await redraw();
    return {...tree, submissions:{supported:!!ctx && typeof method?.value === "function",
     first:count ? Array.from(first) : null, last:count ? Array.from(last) : null, before_layout:before, after_layout:count-before,
     capture_changed:captureChanged, revision_changed:revisionChanged}};
   } finally {
    if (method) Object.defineProperty(proto,"markWorkspaceFrame",method);
   }
  })();
 )JS");
  return process.Inspect({"script", "--script", file.string()}, true, true);
}
}  // namespace

void WaylandSession::RunPerformance(nlohmann::json& retained, const nlohmann::json& host_baseline) {
  using backend::media::capture::CaptureTransport;
  using backend::media::capture::DesktopTransport;
  using frameworks::reflection::enum_name;
  auto& process = *process_;
  namespace clock = common::system;
  const auto started = performance_launch_ns_;
  const bool full = std::getenv("MMLTK_WAYLAND_PERFORMANCE_RESULT") != nullptr;
  const auto* desktop_name = std::getenv("MMLTK_DESKTOP_TRANSPORT");
  // Absence allows either effective route. An explicit invalid value still fails the observed-route check.
  const auto selected_desktop =
      desktop_name ? frameworks::reflection::try_enum_from_name<DesktopTransport>(desktop_name)
                   : DesktopTransport::Auto;
  namespace perf = backend::media::live::performance;
  const auto observations = [&] {
    return screen_ ? screen_->observations()
                   : backend::media::capture::test_support::ScreenFixtureObservations{};
  };
  bool shutdown_requested = false;
  const auto shutdown = [&] {
    if (auto status = process.reap_if_exited())
      return status;
    shutdown_requested = true;
    process.interrupt();
    arm_timerfd(deadline.get(), kWaylandShutdownDeadline, "performance fixture shutdown");
    return await_shutdown(process, deadline.get());
  };
  const auto report_path =
      full ? configured_path("MMLTK_WAYLAND_PERFORMANCE_RESULT", {})
           : latest_wayland_artifact("capture-" + std::string(screen_ ? "desktop-" : "camera-") +
                                     std::to_string(::getpid()) + "-" + std::to_string(started) +
                                     ".json");
  const auto write_report = [&](const nlohmann::json& report) {
    std::filesystem::create_directories(report_path.parent_path());
    std::ofstream file(report_path);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << report << '\n';
    file.close();
  };
  const auto& placements = performance_placements_;
  const auto progress = [&](std::string_view stage) {
    const auto seconds = static_cast<double>(clock::steady_clock_now_ns() - started) / 1e9;
    std::cout << std::format("workspace-wayland: {} +{:.2f}s {}\n", profile_, seconds, stage)
              << std::flush;
  };
  const auto input =
      screen_
          ? std::format("screen {}/{} {}", monitor_.rate.numerator, monitor_.rate.denominator,
                        monitor_.render_node.empty() ? "shm" : "dma-buf")
          : std::string(PerformanceAudit::direct_requested() ? "camera USB DMA" : "camera V4L2");
  progress(std::format("{} | {} crops | {}", input, placements.size(),
                       benchmark_.resolution ? std::format("{} px {}", benchmark_.resolution,
                                                           enum_name(benchmark_.entry))
                                             : "configured model"));
  nlohmann::json requested = nlohmann::json::array();
  for (const auto& p : placements)
    requested.push_back(
        {{"x", p.x}, {"y", p.y}, {"width", p.extent.width}, {"height", p.extent.height}});
  nlohmann::json workload{{"requested_center_placement", requested.front()}};
  nlohmann::json last, comparison;
  std::uint64_t period{};
  CanvasSubmission capture;
  std::optional<backend::media::capture::test_support::ScreenFixtureNegotiation> admitted_screen;
  if (screen_)
    workload["requested_screen"] = {{"transport", monitor_.render_node.empty() ? "shm" : "dma-buf"},
                                    {"spa_video_format", monitor_.layout().spa_format},
                                    {"rate", {monitor_.rate.numerator, monitor_.rate.denominator}},
                                    {"geometry", {monitor_.width, monitor_.height}}};
  bool ran = false;
  std::optional<WorkloadStage> measuring;
  try {
    // Old and new packages expose the same on-demand inspector. Bootstrap
    // retries are outside every measurement, including the settled idle case.
    nlohmann::json layout;
    std::optional<WorkloadIssue> startup_failure;
    do {
      layout = process.Inspect({"layout"}, true, true);
      if (layout.contains("nodes") && !layout.contains("instrumentation_error"))
        break;
      startup_failure = WorkloadIssue::prefer(PerformanceAudit::inspector_failure(layout),
                                              std::move(startup_failure));
      const bool fatal_setup =
          layout.contains("instrumentation_error") &&
          (layout.contains("setup_stage") || layout.value("command_status", 0) == 0);
      if (fatal_setup || process.reap_if_exited() ||
          clock::steady_clock_now_ns() - started >= 30'000'000'000ULL) {
        workload["startup_layout"] = layout;
        throw startup_failure.value_or(WorkloadIssue{
          WorkloadIssueKind::inspection_failure, "Inspector did not provide its startup layout"});
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    } while (true);
    const auto directory = working.path();
    const auto click = inspected_click(process);
    click("navigation.live");
    layout = await_inspected_control(process, directory, "live.primary.start");
    const auto cold_ready_ns = clock::steady_clock_now_ns() - started;
    const auto record = [&](nlohmann::json tree, bool expect_running) {
      nlohmann::json state;
      auto issue = PerformanceAudit::observe_layout(
          tree, bool(screen_), profile_ != "retained-reader", expect_running, state);
      if (!screen_)
        issue = WorkloadIssue::prefer(performance_->capture_failure(), std::move(issue));
      if (issue) {
        workload["terminal_layout"] = std::move(tree);
        if (!state.is_null())
          last = std::move(state);
        throw *issue;
      }
      layout = std::move(tree);
      last = std::move(state);
      ran |= last.at("running").get<bool>();
    };
    const auto timing_card = [&](bool expect_running) {
      const auto tree = process.Inspect({"layout"}, true, true);
      try {
        return PerformanceAudit::timing_card(tree);
      } catch (const WorkloadIssue& error) {
        workload["timing_card_failure"] = error.report();
        nlohmann::json state;
        auto live =
            PerformanceAudit::observe_layout(tree, bool(screen_), false, expect_running, state);
        throw *WorkloadIssue::prefer(error, std::move(live));
      }
    };
    std::uint64_t setup_cost_ns{};
    unsigned analysis_index{};
    const auto run = [&](WorkloadStage stage) {
      measuring = stage;
      const auto required = requirements(stage);
      const unsigned duration_ms = stage == WorkloadStage::Analysis
                                       ? 1000 * perf::capture_analysis_seconds
                                   : full ? 5000
                                          : 1100;
      const bool instrumented = required.instrumented();
      const auto title =
          stage == WorkloadStage::Analysis
              ? std::format("{} {}/{}", required.name, ++analysis_index, perf::capture_window_count)
              : std::string(required.name);
      progress(std::format("{} window ({} ms)", title, duration_ms));
      const auto opening = clock::steady_clock_now_ns();
      const auto card_before = timing_card(required.active_capture());
      const auto inspector_ns = clock::steady_clock_now_ns() - opening;
      const auto script = directory / "measure.js";
      // The timer merely delimits the window. It schedules no animation frames.
      // Observe successful page WebGPU calls in both immutable packages, including
      // zero during idle. No GPU readback, formatting or inspector layout per frame.
      // Reserve the measured hook setup plus the current inspector round trip.
      // Preserve the fixed lead for paired historical comparisons and the first
      // observation. Both observers still use the same complete future interval.
      const std::uint64_t reserve =
          full || !setup_cost_ns ? 750'000'000 : setup_cost_ns + inspector_ns;
      const auto scheduled = clock::steady_clock_now_ns();
      const auto earliest = scheduled + reserve;
      const auto arm = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(
          stage == WorkloadStage::Analysis ? performance_->sampling_start(earliest, period)
                                           : earliest));
      const auto epoch_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch() + arm.time_since_epoch() -
              std::chrono::steady_clock::now().time_since_epoch())
              .count();
      const auto* trace = std::getenv("MMLTK_WAYLAND_TRACE_PUBLICATIONS");
      const bool trace_publications = instrumented && trace && std::string_view(trace) == "1";
      const std::string source = "const epoch=" + std::to_string(epoch_ms) +
                                 "; const observe=" + std::string(instrumented ? "true" : "false") +
                                 ", duration=" + std::to_string(duration_ms) +
                                 ", track=" + (trace_publications ? "true" : "false") + R"JS(;
   // Keep this request alive until its hooks have been restored. The inspector
   // destroys its sandbox when the returned promise settles.
   return (async () => {
    const restored = [], intervals = new Float64Array()JS" +
                                 std::to_string(perf::analysis_inventory_capacity) + R"JS();
    const cleanup=()=>{
     while (restored.length) restored.pop()();
     window.removeEventListener("MozAfterPaint",seenPaint);
    };
    const watchdog=setTimeout(cleanup,Math.max(1,epoch-Date.now()+duration+4500));
    const boundedRedraw = async () => {
     let timer;
     try {
      await Promise.race([
       window.mmltkInspector.layout({nodes:false}).then(()=>new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve)))),
       new Promise((_,reject)=>{ timer = setTimeout(()=>reject(Error("WebGPU boundary redraw timeout")),2500); })
      ]);
     } finally {
      clearTimeout(timer);
     }
    };
    const first = new Uint32Array(9), last = new Uint32Array(9);
    let marked = 0, changes = 0, sessionChanged = false, activeChanges = 0, canvasFrames = 0, lastCanvas = -1, maxCanvasGap = 0;
    const canvas = document.querySelector("canvas")?.getContext("webgpu");
    const lead = epoch - Date.now(), begin = performance.now() + lead, end = begin + duration;
    const active = now => now >= begin && now < end;
    // Defer conversion and formatting until after observation. Keep exact
    // publication IDs even when a 64-bit ID exceeds Number.MAX_SAFE_INTEGER.
    const history = track ? new Array(intervals.length * 3) : null;
    let offset = 0, overflow = false;
    const record = (when, kind, publication) => {
     if (!active(when)) return;
     if (offset === history.length) { overflow = true; return; }
     history[offset++] = when - begin;
     history[offset++] = kind;
     history[offset++] = publication;
    };
    let previous, observation, submits = 0, passes = 0, paints = 0;
    const resources = {textures:0, buffers:0, bind_groups:0, sampled_uniforms:0, presentation_groups:0};
    const seenPaint = () => { if (active(performance.now())) ++paints; };
    function hook(prototype, key, count) {
     const old = Object.getOwnPropertyDescriptor(prototype, key);
     if (!old || typeof old.value !== 'function') throw Error("WebGPU measurement endpoint unavailable: " + key);
     Object.defineProperty(prototype, key, {...old, value: function() {
      const result = Reflect.apply(old.value, this, arguments);
      count(arguments, this);
      return result;
     }});
     restored.push(() => Object.defineProperty(prototype, key, old));
    }
    try {
     if (lead <= 0) throw Error("Measurement fixture missed scheduled window setup");
     let activeHi, activeLo, activeAdvances = 0;
     if (observe) {
      if (track) for (const name of ["frame","copycomplete","slotrelease","readsettled"]) {
       const type = "gpuexternaltexture" + name;
       const listen = event => {
        const detail = event.detail?.identity ?? event.detail;
        if (typeof detail !== "string") return;
        record(performance.now(),name,detail.split(":",6)[5]);
       };
       window.addEventListener(type,listen,true);
       restored.push(()=>window.removeEventListener(type,listen,true));
      }
      hook(window.GPUDevice.prototype,"createTexture",()=>{ if (active(performance.now())) ++resources.textures; });
      hook(window.GPUDevice.prototype,"createBuffer",([description])=>{
       if (!active(performance.now())) return;
       ++resources.buffers;
       if (description?.label==="mmltk sampled source geometry") ++resources.sampled_uniforms;
      });
      hook(window.GPUDevice.prototype,"createBindGroup",([description])=>{
       if (!active(performance.now())) return;
       ++resources.bind_groups;
       if (description?.label==="mmltk presentation bind group") ++resources.presentation_groups;
      });
      hook(window.GPUQueue.prototype, "submit", () => {
       const now = performance.now();
       if (!active(now)) return;
       if (submits && submits <= intervals.length) intervals[submits - 1] = now - previous;
       if (track) record(now,"submit",null);
       previous = now;
       ++submits;
      });
      hook(window.GPUCommandEncoder.prototype, "beginRenderPass", () => { if (active(performance.now())) ++passes; });
      hook(window.GPUCanvasContext.prototype,"getCurrentTexture", (_, context) => {
       const t = performance.now();
       if (context !== canvas || !active(t)) return;
       maxCanvasGap = Math.max(maxCanvasGap,t-(lastCanvas < 0 ? begin : lastCanvas));
       if (track) record(t,"canvas",null);
       ++canvasFrames; lastCanvas = t;
      });
      hook(window.GPUCanvasContext.prototype,"markWorkspaceFrame", (words,context) => {
       if (context !== canvas) return;
       const time = performance.now(), inWindow = active(time);
       if (track) record(time,"mark",((BigInt(words[6]) << 32n) | BigInt(words[7])).toString());
       if (!marked) first.set(words);
       else if (last[4] !== words[4] || last[5] !== words[5] || last[2] !== words[2] || last[3] !== words[3]) { ++changes; if (inWindow) ++activeChanges; }
       if (first[0] !== words[0] || first[1] !== words[1] || first[2] !== words[2] || first[3] !== words[3]) sessionChanged = true;
       if (inWindow) {
        const hi = words[4] >>> 0, lo = words[5] >>> 0;
        if (activeHi !== undefined && (hi > activeHi || (hi === activeHi && lo > activeLo))) ++activeAdvances;
        activeHi = hi; activeLo = lo;
       }
       last.set(words); ++marked;
      });
      window.addEventListener("MozAfterPaint", seenPaint);
      // Force an ordinary operation-tree redraw only before and after the interval.
      await boundedRedraw();
     }
     const beforeStart = marked;
     const armed = begin - performance.now();
     if (armed <= 0) throw Error("WebGPU hooks missed window start");
     await new Promise(resolve => setTimeout(resolve, Math.ceil(end - performance.now())));
     const elapsed = Math.min(duration, performance.now() - begin);
     const beforeEnd = marked;
     const canvasGap = Math.max(maxCanvasGap, end - (lastCanvas < 0 ? begin : lastCanvas));
     if (observe) {
      await boundedRedraw();
     }
     observation = {elapsed_ms: elapsed, setup_lead_ms: armed, hidden: document.hidden, submit_count: observe ? submits : null,
      workspace_marks: observe ? marked : null, workspace_changes: observe ? changes : null, active_workspace_changes: observe ? activeChanges : null,
      active_workspace_advances: observe ? activeAdvances : null,
      capture_session: marked ? ((BigInt(first[2]) << 32n) | BigInt(first[3])).toString() : null, capture_session_changed: observe ? sessionChanged : null,
      first_workspace_mark: marked ? Array.from(first) : null, last_workspace_mark: marked ? Array.from(last) : null,
      marks_before_window_start: beforeStart, marks_before_window_end: beforeEnd, marks_after_window_end: marked - beforeEnd,
      canvas_frames: observe ? canvasFrames : null, longest_canvas_gap_ms: observe ? canvasGap : null,
      resource_creations: observe ? resources : null, render_passes: observe ? passes : null, after_paint_events: observe ? paints : null,
      interval_count: observe ? Math.max(0, submits - 1) : null, interval_overflow: observe && submits>intervals.length+1};
    } catch (error) {
     return {instrumentation_error:String(error), capture_session_changed:sessionChanged, workspace_marks:marked, submit_count:submits, render_passes:passes, canvas_frames:canvasFrames,
      first_workspace_mark:marked ? Array.from(first) : null, last_workspace_mark:marked ? Array.from(last) : null};
    } finally {
     clearTimeout(watchdog);
     cleanup();
    }
    if (track) {
     const events = [];
     for (let i=0; i<offset; i+=3) events.push({ms:history[i],event:history[i+1],publication:history[i+2]});
     observation.publication_trace = {events,overflow};
    }
    const n = observation.interval_count;
    observation.submission_intervals_ms = n !== null && n <= intervals.length ? Array.from(intervals.subarray(0, n)) : [];
    return observation;
   })();
  )JS";
      test::write_text_file(script, source);
      const auto begin_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(arm.time_since_epoch()).count();
      performance_->arm(stage, begin_ns, begin_ns + std::uint64_t(duration_ms) * 1'000'000);
      std::promise<void> abort_window;
      auto monitor = test::launch_async([&, cancelled = abort_window.get_future()] {
        const bool interrupted = cancelled.wait_until(arm) == std::future_status::ready;
        const auto before = observations();
        performance_->begin_observation();
        if (!interrupted)
          cancelled.wait_until(arm + std::chrono::milliseconds(duration_ms));
        const auto after = observations();
        performance_->end(
            screen_ ? std::optional{after.published - before.published} : std::nullopt,
            screen_ ? std::optional{after.allocations - before.allocations} : std::nullopt,
            screen_ ? std::optional{after.source_ticks - before.source_ticks} : std::nullopt,
            screen_ ? std::optional{after.missed_ticks - before.missed_ticks} : std::nullopt);
        return std::pair{before, after};
      });
      nlohmann::json browser_window;
      std::optional<WorkloadIssue> issue;
      try {
        browser_window = process.Inspect({"script", "--script", script.string()}, true, true);
        issue = PerformanceAudit::window_issue(stage, browser_window, capture);
      } catch (...) {
        abort_window.set_value();
        throw;
      }
      if (issue)
        abort_window.set_value();
      const auto [before, after] = monitor.get();
      const auto dispute = [&] {
        auto& disputed = workload["unexpected_window"];
        disputed = {{"stage", required.name},
                    {"browser", browser_window},
                    {"timing_card_before", card_before.raw},
                    {"preceding_ui", last}};
        if (screen_)
          disputed["producer"] = {{"begin", PerformanceAudit::screen_observation(before)},
                                  {"end", PerformanceAudit::screen_observation(after)}};
      };
      try {
        if (screen_) {
          performance_->screen_window(before, after);
          for (const auto* boundary : {&before, &after})
            issue = WorkloadIssue::prefer(
                std::move(issue),
                PerformanceAudit::screen_issue(monitor_, *boundary,
                                               admitted_screen ? &*admitted_screen : nullptr,
                                               required.active_capture()));
        }
        if (issue)
          throw *issue;
        if (const auto lead = browser_window.find("setup_lead_ms");
            lead != browser_window.end() && lead->is_number()) {
          const auto budget = static_cast<std::uint64_t>(begin_ns) - scheduled;
          const auto remaining =
              std::clamp(lead->get<double>() * 1e6, 0.0, static_cast<double>(budget));
          setup_cost_ns = std::max(setup_cost_ns, budget - static_cast<std::uint64_t>(remaining));
        }
        PerformanceAudit::finish_submission_intervals(browser_window);
        REQUIRE_FALSE(browser_window.at("hidden").get<bool>());
        if (instrumented && stage != WorkloadStage::Static) {
          if (!required.advancing_product()) {
            REQUIRE(browser_window.at("workspace_changes") == 0);
            REQUIRE(browser_window.at("first_workspace_mark") ==
                    browser_window.at("last_workspace_mark"));
          }
          if (stage == WorkloadStage::StoppedWithMeter) {
            REQUIRE(browser_window.at("canvas_frames").get<unsigned>() >= 2);
            REQUIRE(browser_window.at("longest_canvas_gap_ms").get<double>() < 1000);
          }
        }
        const auto card_after = timing_card(required.active_capture());
        browser_window["timing_card_before"] = card_before.raw;
        browser_window["timing_card_after"] = card_after.raw;
        browser_window["product"] = PerformanceAudit::common(card_before, card_after);
        performance_->browser(std::move(browser_window));
      } catch (const WorkloadIssue&) {
        dispute();
        throw;
      } catch (const nlohmann::json::exception& error) {
        dispute();
        throw WorkloadIssue{WorkloadIssueKind::inspection_failure, error.what(),
                            std::optional{browser_window}};
      }
      measuring.reset();
    };
    const bool companion = profile_ == "retained-reader";
    if (companion) {
      const auto begin = clock::steady_clock_now_ns() + 1'000'000ULL;
      performance_->arm(WorkloadStage::RetainedReader, begin, begin + 60'000'000'000ULL);
    } else
      run(WorkloadStage::Static);
    progress("starting Live");
    const auto start_capture = clock::steady_clock_now_ns();
    record(click("live.primary.start"), false);
    const auto observe = [&] {
      record(performance_layout(process, directory), ran);
      const auto& marks = last.at("submissions");
      if (!marks.contains("supported") || marks.at("supported") != true)
        throw WorkloadIssue{WorkloadIssueKind::inspection_failure,
                            "Live canvas mark observation unavailable", std::optional{marks}};
      const auto observed = CanvasSubmission::from_words(marks.at("last"));
      if (marks.at("capture_changed") == true ||
          (capture.session && observed.session && !capture.same_capture(observed)))
        throw WorkloadIssue{WorkloadIssueKind::capture_loss,
                            "Live submission peer or capture session replaced"};
      if (observed.session && !capture.session)
        capture = observed;
    };
    using testsupport::await_test_condition;
    using Steady = std::chrono::steady_clock;
    const auto next_observation = [&](auto) {
      observe();
    };
    const auto observation_deadline = [] {
      return Steady::now() + std::chrono::seconds{8};
    };
    const auto await = [&](auto ready, WorkloadIssueKind kind, const char* endpoint) {
      // The previous sample predates an input or a measurement boundary.
      const auto until = observation_deadline();
      observe();
      if (!await_test_condition(until, ready, next_observation))
        throw WorkloadIssue{kind, endpoint};
    };
    const auto until_model = Steady::time_point{std::chrono::nanoseconds{start_capture}} +
                             std::chrono::seconds{benchmark_.resolution ? 900 : 120};
    const auto model_ready = [&] {
      return last.at("model") == "Model ready";
    };
    if (!companion && !await_test_condition(until_model, model_ready, [&](auto) {
          record(process.Inspect({"layout"}, true, true), ran);
        }))
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                          "Model ready endpoint did not appear"};
    const auto cold_capture_ns = clock::steady_clock_now_ns() - start_capture;
    workload["start_to_model_ready_observation_ns"] = cold_capture_ns;
    await(
        [&] {
          return last.at("editing") == true && last.at("apply_enabled") == true &&
                 capture.same_capture(
                     CanvasSubmission::from_words(last.at("submissions").at("last")));
        },
        WorkloadIssueKind::geometry_unverified,
        "Could not observe the initial Live crop editor and its captured preview");
    if (screen_) {
      const auto preview = observations();
      if (auto issue = PerformanceAudit::screen_issue(monitor_, preview, nullptr)) {
        workload["preview_admission"] = PerformanceAudit::screen_observation(preview);
        const auto* selected = std::getenv("MMLTK_WAYLAND_SCREEN_DMA_RATE");
        const bool explicit_rate =
            full || (selected && *selected) || std::getenv("MMLTK_QUALIFY_CAPTURE") ||
            std::getenv("MMLTK_DESKTOP_TRANSPORT") || profile_ != "performance";
        if (PerformanceAudit::unsupported_faster_mode(monitor_, preview, explicit_rate,
                                                      admitted_screen.has_value())) {
          // A lower granted rate is positive evidence. Missing facilities or
          // any failure after preview admission still follow the failure path.
          auto status = shutdown();
          if (!status)
            throw WorkloadIssue{WorkloadIssueKind::capture_loss,
                                "Optional-rate fixture failed to shut down"};
          if (auto failure = PerformanceAudit::process_issue(*status, shutdown_requested))
            throw *failure;
          const auto unavailable = "Optional DMA-BUF 240/1 unavailable at the granted source rate";
          write_report({{"unavailable", unavailable}, {"workload", workload}});
          WARN(unavailable << " " << workload["preview_admission"].dump());
          return;
        }
        throw *issue;
      }
      admitted_screen = preview.negotiation;
      workload["screen_source"] = PerformanceAudit::screen_mode(preview);
      if (!companion)
        run(WorkloadStage::Preview);
      observe();
    }
    auto& editor = workload["editor"] = last;
    editor["fields"] = nlohmann::json::object();
    editor["regions"] = nlohmann::json::array();
    const auto click_crop = [&](const std::string& id) {
      auto tree = process.Inspect({"layout"});
      for (int attempt = 0; attempt < 3; ++attempt) {
        const auto& nodes = tree.at("nodes");
        const auto* node = find_inspected_control(tree, id);
        if (!node)
          break;
        if (!node->at("visible").is_null())
          return process.Inspect({"click", "--id", id}, true);
        const auto strip = std::ranges::find_if(nodes, [](const auto& n) {
          return n.at("id") == "live.crop.strip" && !n.at("visible").is_null();
        });
        if (strip == nodes.end())
          break;
        const auto r = strip->at("visible").get<InspectorRect>(),
                   target = node->at("css").get<InspectorRect>();
        const auto x = std::lround(r[0] + r[2] / 2), y = std::lround(r[1] + r[3] / 2);
        tree = process.Inspect(
            {"scroll", "--x", std::to_string(x), "--y", std::to_string(y), "--dx",
             std::to_string(std::lround(target[0] + target[2] / 2 - static_cast<double>(x)))},
            true);
        if (!tree.is_object())
          break;
      }
      return nlohmann::json(nullptr);
    };
    if (companion) {
      if (!click_crop("live.crop.apply").is_object())
        throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                            "Manual reader could not apply its crop"};
      const auto overlay_visible = [](const PixelBoundaryAudit::Publication& publication) {
        const auto& center = publication.receivers[2].values[6];
        return center && center->x == 191 && center->y == 191 && center->rgba == 0xffd36711U;
      };
      const auto verify_treatments = [&](nlohmann::json& evidence) {
        auto verified = nlohmann::json::object();
        for (auto& cost : evidence.at("operation_evidence")) {
          const auto name = cost.at("route").get<std::string>();
          const bool peer = name == "peer_output";
          const auto& operations = cost.at("operations");
          const bool clean_peer =
              peer && operations.size() == 1 &&
              operations.front().at("read_bytes") == operations.front().at("write_bytes");
          const bool direct = name == "direct_sample" || clean_peer;
          unsigned matches{};
          for (const auto& [key, pub] : pixel_audit.samples) {
            if (!pub.complete() || key.second != cost.at("publication") || pub.forwarded.empty() ||
                pub.forwarded.at("content_sequence") != cost.at("revision") ||
                pub.forwarded.at("transfer_sequence") != cost.at("transfer") ||
                pub.forwarded.value("typed_source", false) != (name != "final_output"))
              continue;
            if (pub.receivers[2].values[6] && (direct || overlay_visible(pub)))
              ++matches;
          }
          const bool pixels = matches == 1 && pixel_audit.failure.empty();
          cost["pixels_verified"] = pixels;
          if (pixels && cost.at("complete") == true)
            verified[peer ? (clean_peer ? "peer_clean" : "peer_composed") : name] = true;
        }
        return verified;
      };
      const auto treatments_complete = [](const nlohmann::json& verified) {
        return verified.contains("peer_clean") || verified.contains("peer_composed")
                   ? verified.value("peer_clean", false) && verified.value("peer_composed", false)
                   : verified.value("direct_sample", false) &&
                         verified.value("final_output", false) &&
                         verified.value("exclusive_edit", false);
      };
      const auto initial = capture;
      auto previous = initial;
      unsigned advances{};
      await(
          [&] {
            const auto next = CanvasSubmission::from_words(last.at("submissions").at("last"));
            if (last.at("editing") == false && initial.same_capture(next) &&
                next.revision > previous.revision) {
              previous = next;
              ++advances;
            }
            // Advancing frames alone do not prove that the delayed reader reached
            // an editable source and that Firefox actually sampled its overlay.
            ConsumeRecords();
            const bool edited_sample =
                std::ranges::any_of(pixel_audit.samples, [&](const auto& entry) {
                  const auto& publication = entry.second;
                  return publication.complete() && !publication.forwarded.empty() &&
                         publication.forwarded.value("typed_source", false) &&
                         overlay_visible(publication);
                });
            if (advances < 12 || !edited_sample)
              return false;
            // A sampled edit can be superseded before compositor presentation.
            // Await the same physical presentation, release and restoration join
            // required by final acceptance while capture keeps advancing.
            auto measured = performance_->report(0).at(0);
            return treatments_complete(
                verify_treatments(measured.at("native").at("source_to_display")));
          },
          WorkloadIssueKind::endpoint_missing,
          "Retained manual treatments did not complete sampled presentation and retirement");
      click("live.primary.stop");
      const auto status = shutdown();
      if (!status)
        throw WorkloadIssue{WorkloadIssueKind::capture_loss, "Retained reader shutdown timed out"};
      if (auto issue = PerformanceAudit::process_issue(*status, shutdown_requested))
        throw *issue;
      if (!screen_ && !performance_->restored(std::getenv("MMLTK_LIVE_CAMERA_PATH")))
        throw WorkloadIssue{WorkloadIssueKind::restoration_failure,
                            "Camera driver did not return after the retained reader"};
      ConsumeRecords(true);
      retained = performance_->report(0).at(0);
      if (screen_)
        retained["screen_source"] = workload.at("screen_source");
      retained["pixel_error"] = pixel_audit.failure;
      if (!retained.contains("native") || !retained.at("native").contains("source_to_display") ||
          !retained.at("native").at("source_to_display").contains("operation_evidence"))
        throw WorkloadIssue{WorkloadIssueKind::capture_loss,
                            "Retained reader has no physical publication evidence"};
      auto& evidence = retained.at("native").at("source_to_display");
      auto& verified = retained["verified_treatments"] = verify_treatments(evidence);
      const bool peer =
          std::ranges::any_of(evidence.at("operation_evidence"),
                              [](const auto& cost) { return cost.at("route") == "peer_output"; });
      const bool treatments = treatments_complete(verified);
      retained["compute_device"] = performance_device_;
      retained["peer_output"] = peer;
      retained["complete"] = !evidence.value("overflow", true) && !evidence.value("stale", 1U) &&
                             !evidence.value("duplicates", 1U) &&
                             !evidence.value("invalid_clocks", 1U) && treatments;
      write_report(retained);
      // Preserve a failed treatment while allowing the independent quiet
      // acquisition/inference windows to finish in the owning case.
      if (!full)
        CHECK(retained.at("complete") == true);
      return;
    }
    progress("checking crop choices, focus and copied field values");
    auto choices = click_crop("live.crop.select");
    if (!choices.is_object())
      throw WorkloadIssue{WorkloadIssueKind::geometry_unverified,
                          "Could not inspect the configured crop choices"};
    std::set<std::string> regions;
    for (const auto& node : choices.at("nodes")) {
      if (node.at("id").is_string() &&
          node.at("id").get_ref<const std::string&>().starts_with("live.crop.select."))
        regions.insert(node.at("id").get<std::string>());
    }
    editor["regions"] = regions;
    std::set<std::string> expected_choices;
    for (std::size_t i = 0; i < placements.size(); ++i)
      expected_choices.insert("live.crop.select." + std::to_string(i));
    if (choices.at("truncated") == true || regions != expected_choices)
      throw WorkloadIssue{WorkloadIssueKind::geometry_unverified,
                          "The editor crop choices differ from the saved placements"};
    auto ordered = nlohmann::json::array();
    for (std::size_t i = 0; i < placements.size(); ++i) {
      if (i && !click_crop("live.crop.select").is_object())
        throw WorkloadIssue{WorkloadIssueKind::geometry_unverified,
                            "Could not reopen crop choices"};
      if (!click_crop("live.crop.select." + std::to_string(i)).is_object())
        throw WorkloadIssue{WorkloadIssueKind::geometry_unverified,
                            "Could not select the indexed crop"};
      observe();
      auto selected = last;
      selected["regions"] = regions;
      selected["selected_region"] = i;
      selected["fields"] = nlohmann::json::object();
      selected["fields"] = read_crop_fields(process, layout);
      observe();
      auto applying = last;
      for (const auto* key : {"regions", "selected_region", "fields"})
        applying[key] = selected.at(key);
      auto rectangle = PerformanceAudit::observed_crop(applying);
      if (rectangle.is_null() || PerformanceAudit::observed_crop(selected) != rectangle ||
          selected.at("source_extent") != applying.at("source_extent") ||
          !capture.same_capture(
              CanvasSubmission::from_words(applying.at("submissions").at("last"))))
        throw WorkloadIssue{WorkloadIssueKind::geometry_unverified,
                            "Indexed crop bounds or capture changed during inspection",
                            std::optional{applying}};
      ordered.push_back(rectangle);
      if (!i)
        editor = selected;
      if (selection_crops_ || benchmark_.resolution)
        workload["crop_editors"].push_back(applying);
      workload["before_apply"] = std::move(applying);
    }
    const auto& applying = workload.at("before_apply");
    workload["observed_crop"] = ordered.front();
    const auto input_extent = [&]() -> nlohmann::json {
      if (screen_)
        return {monitor_.width, monitor_.height};
      const auto camera = performance_->camera_mode(std::getenv("MMLTK_LIVE_CAMERA_PATH"));
      workload["editor_camera"] = camera;
      if (!camera.contains("width") || !camera.contains("height"))
        return nullptr;
      return {camera.at("width"), camera.at("height")};
    }();
    workload["input_geometry"] = input_extent;
    if (editor.at("source_extent") != input_extent ||
        applying.at("source_extent") != input_extent || !input_extent.is_array() ||
        applying.at("apply_enabled") != true)
      throw WorkloadIssue{
        WorkloadIssueKind::geometry_unverified,
        "Exact selected crop and matching admitted source geometry could not be established"};
    const backend::imaging::VisualExtent source_bounds{input_extent.at(0).get<unsigned>(),
                                                       input_extent.at(1).get<unsigned>()};
    backend::media::live::LiveRegion expected(source_bounds,
                                              screen_
                                                  ? backend::media::live::LiveSource::Screen
                                                  : backend::media::live::LiveSource::VideoDevice,
                                              backend::media::live::kDefaultLiveCrop, placements);
    expected.observe({1, 1}, source_bounds);
    for (std::size_t i = 0; i < placements.size(); ++i) {
      const auto& region = expected.facts().regions.at(i);
      if ((!selection_crops_ && !benchmark_.resolution &&
           (region.width != kPerformanceCrop.extent.width ||
            region.height != kPerformanceCrop.extent.height)) ||
          ordered.at(i) != nlohmann::json::array({region.x, region.y, region.width, region.height}))
        throw WorkloadIssue{WorkloadIssueKind::geometry_unverified,
                            "Drawn ordered crops differ from configured source-space placements"};
    }
    // Screen transfer copies the complete committed bounding rectangle once per frame.
    const auto& sampled = expected.facts().committed;
    const nlohmann::json crop = {sampled.x, sampled.y, sampled.width, sampled.height};
    workload["observed_crop"] = crop;
    if (!click_crop("live.crop.apply").is_object())
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing, "Live crop Apply did not complete"};
    if (!find_inspected_control(layout, "live.ttd.details"))
      click("live.ttd.compact");
    nlohmann::json previous;
    const auto verify_analysis = [&](const char* endpoint) {
      await(
          [&] {
            if (!last.at("source_extent").is_null() && last.at("source_extent") != input_extent)
              throw WorkloadIssue{WorkloadIssueKind::geometry_unverified,
                                  "Capture input geometry changed"};
            const bool advanced =
                previous.is_object() && PerformanceAudit::advancing_analysis(previous, last);
            if (advanced)
              workload[endpoint] = {{"before", previous}, {"after", last}};
            previous = last;
            return advanced;
          },
          WorkloadIssueKind::endpoint_missing,
          "Applied crop did not produce advancing analyzed frames and "
          "initial-decision/producer-ready telemetry");
    };
    verify_analysis("before_control");
    const auto platform = performance_->platform(process.pid(), performance_device_);
    const auto& policy = platform.at("clock_policy");
    if (!screen_ && workload.at("editor_camera") != policy.at("camera"))
      throw WorkloadIssue{WorkloadIssueKind::mode_changed,
                          "Camera mode changed between crop admission and measurement"};
    const bool direct = !screen_ && PerformanceAudit::direct_requested();
    if (direct && (!platform.at("capture_scheduling").value("required_roles_active", false) ||
                   !policy.at("camera").at("rate").is_array()))
      throw WorkloadIssue{
        WorkloadIssueKind::endpoint_missing,
        "The direct camera did not admit its negotiated mode and the required worker set"};
    const auto source_rate =
        admitted_screen ? nlohmann::json({admitted_screen->last_granted->format.rate.numerator,
                                          admitted_screen->last_granted->format.rate.denominator})
                        : policy.at("camera").at("rate");
    if (source_rate.size() != 2 || source_rate.at(0) == 0 || source_rate.at(1) == 0)
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                          "Negotiated delivery period unavailable"};
    period = 1'000'000'000ULL * source_rate[1].get<std::uint64_t>() /
             source_rate[0].get<std::uint64_t>();
    const auto warmed = performance_->completed() + perf::capture_warmup_operations;
    if (performance_->attached()) {
      if (!await_test_condition(
              observation_deadline(), [&] { return performance_->completed() >= warmed; },
              next_observation))
        throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                            "Twenty physical analysis completions were not observed"};
    } else {
      // Uninstrumented historical packages support only advancing visible products.
      for (unsigned i = 0; i < perf::capture_warmup_operations; ++i)
        verify_analysis("baseline_warmup");
    }
    workload["warmup_completed"] = performance_->completed();
    run(WorkloadStage::AnalysisControl);
    verify_analysis("before_analysis");
    for (unsigned i = 0; i < perf::capture_window_count; ++i)
      run(WorkloadStage::Analysis);
    verify_analysis("after_analysis");
    const auto active_end = performance_->platform(process.pid(), performance_device_);
    const auto& scheduling = platform.at("capture_scheduling");
    const auto& scheduling_end = active_end.at("capture_scheduling");
    if (direct && !scheduling_end.value("required_roles_active", false))
      throw WorkloadIssue{WorkloadIssueKind::mode_changed, "Direct USB writer placement changed"};
    if (!screen_ && scheduling.at("mode") == "isolated-active") {
      if (scheduling.at("verified") != true || scheduling_end.at("verified") != true ||
          scheduling.at("active_workers") != scheduling_end.at("active_workers") ||
          scheduling.at("reserved") != scheduling_end.at("reserved"))
        throw WorkloadIssue{
          WorkloadIssueKind::mode_changed,
          "Verified isolated readiness or worker membership changed during capture"};
      if (scheduling.at("irq_route_verified") != true ||
          scheduling_end.at("irq_route_verified") != true ||
          scheduling.at("controller_observed") != scheduling_end.at("controller_observed") ||
          scheduling.at("host") != scheduling_end.at("host"))
        throw WorkloadIssue{WorkloadIssueKind::mode_changed,
                            "Observed controller, IRQ identity or effective CPU route differs from "
                            "capture admission"};
      bool progressed = false;
      for (const auto& [irq, before] : scheduling.at("xhci_interrupts").items()) {
        const auto& after = scheduling_end.at("xhci_interrupts").at(irq);
        if (before.at("effective_cpus") != after.at("effective_cpus"))
          throw WorkloadIssue{WorkloadIssueKind::mode_changed, "xHCI IRQ routing changed"};
        if (before.at("count").is_number_unsigned() && after.at("count").is_number_unsigned() &&
            after.at("count") > before.at("count"))
          progressed = true;
      }
      if (!progressed)
        throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                            "No observed xHCI interrupt progress under capture and inference load"};
    }
    const bool control_delay =
        direct || (screen_ && selected_desktop == DesktopTransport::DesktopVramDma);
    if (control_delay) {
      // An independent functional interval, excluded from both treatment timings.
      const auto begin = std::chrono::steady_clock::now() + std::chrono::milliseconds(1100);
      const auto begin_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(begin.time_since_epoch()).count();
      const auto epoch =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              (std::chrono::system_clock::now() + (begin - std::chrono::steady_clock::now()))
                  .time_since_epoch())
              .count();
      auto& proof = workload["withheld_control"];
      performance_->arm_control_delay(begin_ns, begin_ns + 3'000'000'000ULL);
      try {
        proof = inspect_script(process, directory / "withheld-control.js",
                               "const epoch=" + std::to_string(epoch) + R"JS(;
   return (async () => {
    const begin=performance.now()+epoch-Date.now(),end=begin+3000;
    let original, replacement, count=0, bytes=0, blocked=0, overflow=false;
    const observed={frames:[],sockets:[],device_pixel_ratio:devicePixelRatio};
    const held=[],undo=[];
    const restoreAt=begin+1900;
    const Socket=window.WebSocket;
    const receives=new Map(),socketEvidence=new Map();
    function attach(socket) {
     if(!(socket instanceof Socket) || receives.has(socket) || typeof socket.onmessage!=="function") return;
     if (!original) original=socket;
     else if (socket!==original) replacement=socket;
     const receive=socket.onmessage;
     receives.set(socket,receive);
     const evidence={index:observed.sockets.length,withheld:0,replayed:0};
     observed.sockets.push(evidence); socketEvidence.set(socket,evidence);
     const closed=event=>Object.assign(evidence,{closed_at:performance.now(),code:event.code,reason:event.reason});
     socket.addEventListener("close",closed);
     undo.push(()=>socket.removeEventListener("close",closed));
     socket.onmessage=function(event) {
      if(performance.now()<begin || performance.now()>=restoreAt) return Reflect.apply(receive,this,[event]);
      ++count;
      ++evidence.withheld;
      bytes+=event.data.byteLength;
      if(held.length<512 && bytes<=16*1024*1024) held.push([socket,event]);
      else overflow=true;
     };
    }
    function override(object,name,descriptor) {
     const old=Object.getOwnPropertyDescriptor(object,name);
     Object.defineProperty(object,name,descriptor(old));
     undo.push(()=>Object.defineProperty(object,name,old));
    }
    const wait=at=>new Promise(resolve=>setTimeout(resolve,Math.max(0,at-performance.now())));
    try {
     override(window,"WebSocket",old=>({...old,value:new Proxy(Socket,{construct(target,args) {
      const socket=Reflect.construct(target,args);
      socket.addEventListener("open",()=>attach(socket),{once:true});
      return socket;
     }})}));
     override(window.MessageEvent.prototype,"data",old=>({...old,get() {
      attach(this.currentTarget); return Reflect.apply(old.get,this,[]);
     }}));
     override(Socket.prototype,"send",old=>({...old,value:function(...args) {
      attach(this);
      if(this===original && performance.now()>=begin && performance.now()<restoreAt) { ++blocked; return; }
      return Reflect.apply(old.value,this,args);
     }}));
     window.mmltkInspector.observeWorkspace(null,undo,observed,frame=>{
      if(frame.submitted_at>=begin && frame.submitted_at<end) observed.frames.push(frame);
     },true);
     if(performance.now()>=begin) throw Error("Missed setup for control-delay interval");
     await wait(begin+650);
     if(!original) throw Error("Could not identify the active application WebSocket");
     observed.closed_at=performance.now();
     original.close();
     await wait(restoreAt);
     if(!replacement) throw Error("Application WebSocket did not reconnect");
     observed.restored_at=performance.now();
     for(const [socket,event] of held) if(socket===replacement) {
      ++socketEvidence.get(socket).replayed;
      Reflect.apply(receives.get(socket),socket,[event]);
      // Browser message callbacks are asynchronous. Let the receiver drain
      // between retained callbacks instead of overflowing it in one JS turn.
      await Promise.resolve();
     }
     await wait(end);
    } catch(error) {
     observed.instrumentation_error ??= String(error);
    } finally {
     for(const restore of undo.reverse()) restore();
     for(const [socket,receive] of receives) socket.onmessage=receive;
    }
    return {...observed,withheld:count,blocked_writes:blocked,bytes,overflow};
   })();
   )JS",
                               true);
      } catch (...) {
        performance_->finish_control_delay();
        throw;
      }
      const auto validated_frames = performance_->finish_control_delay();
      PerformanceAudit::finish_control_canvas(proof, capture);
      if (direct)
        proof["validated_usb_frames"] = validated_frames;
      if (proof.at("control_progress_verified") != true || (direct && validated_frames < 3))
        throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                            "Native capture and submitted canvas draws must advance through "
                            "blocked writes, disconnection and reconnection",
                            std::optional{proof}};
      capture = CanvasSubmission::from_words(proof.at("last"));
    }
    if (admitted_screen) {
      const auto observed = observations();
      if (auto issue = PerformanceAudit::screen_issue(monitor_, observed, &*admitted_screen)) {
        workload["after_analysis_producer"] = PerformanceAudit::screen_observation(observed);
        throw *issue;
      }
    }
    click("live.sample.next");
    await([&] { return PerformanceAudit::held_selection(last, capture); },
          WorkloadIssueKind::endpoint_missing,
          "Hold did not draw an analyzed product in the admitted capture session");
    workload["held"] = last;
    capture = CanvasSubmission::from_words(last.at("submissions").at("last"));
    run(WorkloadStage::Held);
    // Inspect a submitted retained-image redraw outside all timed workload windows.
    auto& held_encoder = workload["held_encoder"] =
        inspect_workspace_encoder(process, directory, 1.0, capture);
    held_encoder["admitted_held_mark"] = workload.at("held").at("submissions").at("last");
    if (!full) {
      const auto filename = screen_ && !monitor_.render_node.empty()
                                ? "performance-held-encoder-dma-" +
                                      std::to_string(monitor_.rate.numerator) + "-" +
                                      std::to_string(monitor_.rate.denominator) + ".json"
                                : "performance-held-encoder.json";
      test::write_text_file(latest_wayland_artifact(filename), held_encoder.dump(2));
      if (held_encoder.at("all_canvas_draws_inline").is_null())
        throw WorkloadIssue{
          WorkloadIssueKind::endpoint_missing,
          "No submitted canvas draw matched the held Live peer, session and revision",
          std::optional{held_encoder}};
      REQUIRE(held_encoder.at("all_canvas_draws_inline") == true);
    }
    nlohmann::json edit_roundtrip = nlohmann::json::array();
    const auto event_file = directory / "performance-input.js";
    const auto arm_input = [&](const char* type) {
      return inspect_script(process, event_file,
                            "const type=" + nlohmann::json(type).dump() + R"JS(;
    return (async () => {
     const ticks = [];
     for (let n=0; n<5; ++n) ticks.push(await new Promise(requestAnimationFrame));
     // Page-native arrays and bound native functions outlive an individual inspector sandbox.
     const p = window.performanceInput = new window.Object();
     p.events = new window.Array(); p.paints = new window.Array(); p.entries = new window.Array(); p.type = type;
     p.event = window.Array.prototype.push.bind(p.events); p.paint = window.Array.prototype.push.bind(p.paints);
     window.addEventListener(type,p.event,{capture:true,passive:true});
     window.addEventListener("MozAfterPaint",p.paint,true);
     if (window.PerformanceObserver?.supportedEntryTypes.includes("event")) {
      p.observer = new window.PerformanceObserver(window.Array.prototype.push.bind(p.entries));
      p.observer.observe({type:"event",durationThreshold:16});
     }
     const gaps=ticks.slice(1).map((t,i)=>t-ticks[i]).sort((a,b)=>a-b);
     return gaps[1];
    })();
   )JS")
          .get<double>();
    };
    const auto take_input = [&] {
      return inspect_script(process, event_file, R"JS(
   const now = performance.now(), p = window.performanceInput;
   window.removeEventListener(p.type,p.event,true); window.removeEventListener("MozAfterPaint",p.paint,true);
   const retained = p.entries.filter(list=>typeof list.getEntries === "function").flatMap(list=>list.getEntries());
   if (p.observer) {retained.push(...p.observer.takeRecords()); p.observer.disconnect();}
   const events = p.events.filter(e => e.isTrusted && e.target?.nodeName === "CANVAS");
   const result = events.map(e => {
    const next = p.paints.find(paint=>paint.timeStamp >= e.timeStamp);
    const duration = retained.find(r=>r.name===e.type && Math.abs(r.startTime-e.timeStamp)<1);
    return {type:e.type,x:e.clientX,y:e.clientY,start_ms:e.timeStamp,
     trusted_input_to_first_observed_paint_ms:next ? next.timeStamp-e.timeStamp : null,
     trusted_input_to_verified_layout_upper_bound_ms:now-e.timeStamp,
     browser_event_duration_ms:duration?.duration ?? null};
   });
   delete window.performanceInput;
   return {events:result, clock:"DOMHighResTimeStamp; verified layout already returned", event_timing_supported:!!p.observer};
  )JS");
    };
    const unsigned repeat = full ? 100 : 2;
    for (unsigned i = 0; i < repeat; ++i) {
      const bool open = i % 2 == 0;
      const auto* id = open ? "navigation.settings" : "settings.close";
      const auto prior = process.Inspect({"layout"});
      const auto rect = inspected_control(prior, id).at("visible").get<InspectorRect>();
      arm_input("click");
      const auto begin = clock::steady_clock_now_ns();
      const auto changed = process.Inspect({"click", "--id", id});
      const bool dialog = std::ranges::any_of(changed.at("nodes"), [](const auto& node) {
        return node.at("id") == "settings.close" && !node.at("visible").is_null();
      });
      REQUIRE(dialog == open);
      auto receipt =
          nlohmann::json{{"dialog_open", open},
                         {"control", id},
                         {"fixture_to_confirmed_layout_ns", clock::steady_clock_now_ns() - begin}};
      receipt["browser"] = take_input();
      const auto& events = receipt.at("browser").at("events");
      REQUIRE(events.size() == 1);
      const auto x = events.front().at("x").get<double>(), y = events.front().at("y").get<double>();
      REQUIRE((x >= rect[0] && x <= rect[0] + rect[2] && y >= rect[1] && y <= rect[1] + rect[3]));
      edit_roundtrip.push_back(std::move(receipt));
    }
    auto sized = resize_inspected_window(process, 1020, 800);
    for (unsigned i = 0; i < (full ? 20U : 2U); ++i) {
      const bool growing = i % 2 == 0;
      const auto before = sized.at("viewport").at(0).get<int>();
      const auto begin = clock::steady_clock_now_ns();
      sized = resize_inspected_window(process, growing ? 1500 : 1020, 800);
      const auto width = sized.at("viewport").at(0).get<int>();
      REQUIRE((growing ? width > before : width < before));
      edit_roundtrip.push_back(
          {{"width", width},
           {"previous_width", before},
           {"height", sized.at("viewport")[1]},
           {"fixture_to_confirmed_layout_ns", clock::steady_clock_now_ns() - begin}});
    }
    // Keep the wheel workload independent of how much space the preferences
    // occupy on a full-height desktop. Measure only after actual overflow.
    click("navigation.settings");
    auto scrolled = resize_inspected_window(process, 1020, 340);
    const auto& pane = inspected_control(scrolled, "settings.preferences.scroll");
    const auto box = pane.at("visible").get<InspectorRect>();
    const auto scroll_before = pane.at("scroll").at(1).get<double>();
    const auto tail =
        inspected_control(scrolled, "settings.group.environment").at("css").get<InspectorRect>();
    REQUIRE(tail[1] + tail[3] > box[1] + box[3]);
    const auto [x, y] = inspected_wheel_target(scrolled, pane);
    auto sources = nlohmann::json::array();
    // The public actor dispatches all sources in this single tick before its render handoff.
    for (unsigned i = 0; i < 8; ++i)
      sources.push_back(
          {{"type", "wheel"},
           {"id", "wheel-" + std::to_string(i)},
           {"actions", {{{"type", "scroll"}, {"x", x}, {"y", y}, {"deltaX", 0}, {"deltaY", 30}}}}});
    const auto file = directory / "pressure.json";
    inspect_pointer(process, file, static_cast<double>(x), static_cast<double>(y));
    test::write_text_file(file, nlohmann::json{{"actions", sources}}.dump());
    const auto render_period = arm_input("wheel");
    const auto wheel_start = clock::steady_clock_now_ns();
    process.Inspect({"actions", "--actions", file.string()});
    scrolled = process.Inspect({"layout"});
    const auto& after_wheel = inspected_control(scrolled, "settings.preferences.scroll");
    const auto scroll_after = after_wheel.at("scroll").at(1).get<double>();
    INFO("Settings wheel viewport " << nlohmann::json(box).dump() << ", scroll before "
                                    << scroll_before << ", after " << after_wheel.dump());
    if (scroll_after <= scroll_before)
      capture_inspected_window(process, "capture-performance/settings-wheel-failure");
    REQUIRE(scroll_after > scroll_before);
    auto pressure = nlohmann::json{
      {"wheel_events", sources.size()},
      {"fixture_to_confirmed_layout_ns", clock::steady_clock_now_ns() - wheel_start},
      {"observed_render_period_ms", render_period}};
    pressure["browser"] = take_input();
    const auto& wheels = pressure.at("browser").at("events");
    REQUIRE_FALSE(wheels.empty());
    const auto span = wheels.empty() ? 0.0
                                     : wheels.back().at("start_ms").get<double>() -
                                           wheels.front().at("start_ms").get<double>();
    pressure["delivered_span_ms"] = span;
    const bool targeted = std::ranges::all_of(wheels, [&](const auto& event) {
      return std::abs(event.at("x").template get<double>() - static_cast<double>(x)) <= 1 &&
             std::abs(event.at("y").template get<double>() - static_cast<double>(y)) <= 1;
    });
    pressure["within_one_render_period"] = targeted && wheels.size() == sources.size() &&
                                           render_period > 0 && span >= 0 && span < render_period;
    edit_roundtrip.push_back(std::move(pressure));
    resize_inspected_window(process, 1020, 800);
    click("settings.close");
    ran = false;
    click("live.primary.stop");
    await_inspected_control(process, directory, "live.primary.start");
    show_last_live_frame(process, directory);
    run(WorkloadStage::Stopped);
    // Compare all three captures in one coordinate space. Only the actual
    // meter draw is allowed to change the stopped workspace.
    std::optional<InspectorRect> workspace;
    std::optional<InspectorRect> meter;
    const auto badge = [&](const char* name, bool enabled) {
      const auto snapshot_path = capture_inspected_window(process, name);
      auto layout_path = snapshot_path;
      layout_path.replace_extension(".layout.json");
      const auto tree = nlohmann::json::parse(std::ifstream(layout_path));
      const auto area =
          inspected_control(tree, "workflow.visual.workspace").at("visible").get<InspectorRect>();
      if (workspace)
        REQUIRE(*workspace == area);
      workspace = area;
      const auto& nodes = tree.at("nodes");
      const auto label = std::ranges::find_if(
          nodes, [](const auto& node) { return node.at("id") == "workspace.fps"; });
      REQUIRE((label != nodes.end()) == enabled);
      if (enabled) {
        REQUIRE(label->at("text").get<std::string>().ends_with(" FPS"));
        meter = label->at("css").get<InspectorRect>();
        REQUIRE(label->at("visible") == label->at("css"));
        for (std::size_t axis = 0; axis < 2; ++axis) {
          REQUIRE((*meter)[axis + 2] > 0.0);
          REQUIRE((*meter)[axis] >= area[axis]);
          REQUIRE((*meter)[axis] + (*meter)[axis + 2] <= area[axis] + area[axis + 2]);
        }
      }
      auto image = test::read_rgba_image(snapshot_path);
      const double sx = image.width / tree.at("viewport")[0].get<double>(),
                   sy = image.height / tree.at("viewport")[1].get<double>();
      return std::tuple{std::move(image), sx, sy};
    };
    const auto toggle_meter = [&] {
      click("navigation.settings");
      click("settings.show_fps");
      return click("settings.close");
    };
    const auto [meter_off, sx, sy] = badge("performance-meter-off", false);
    // The same preference mounts a diagnostics footer. Give it its own space
    // so the retained image has the identical fit and pixel origin in all three captures.
    const auto [window_width, window_height] = sized.at("viewport").get<std::array<int, 2>>();
    const auto with_meter = toggle_meter();
    const auto footer =
        inspected_control(with_meter, "diagnostics.summary").at("visible").get<InspectorRect>();
    const auto extra_height = static_cast<int>(std::lround(footer[3]));
    REQUIRE(extra_height > 0);
    resize_inspected_window(process, window_width, window_height + extra_height);
    run(WorkloadStage::StoppedWithMeter);
    const auto [meter_on, active_sx, active_sy] = badge("performance-meter-on", true);
    toggle_meter();
    resize_inspected_window(process, window_width, window_height);
    const auto [restored, restored_sx, restored_sy] = badge("performance-meter-restored", false);
    REQUIRE((active_sx == sx && restored_sx == sx && active_sy == sy && restored_sy == sy));
    REQUIRE((meter_on.width == meter_off.width && restored.width == meter_off.width &&
             restored.height == meter_off.height));
    REQUIRE(meter_on.height == meter_off.height + std::lround(extra_height * sy));
    REQUIRE(workspace);
    REQUIRE(meter);
    const auto left = std::lround((*workspace)[0] * sx), top = std::lround((*workspace)[1] * sy);
    const auto right = std::lround(((*workspace)[0] + (*workspace)[2]) * sx),
               bottom = std::lround(((*workspace)[1] + (*workspace)[3]) * sy);
    REQUIRE((left >= 0 && top >= 0 && right > left && bottom > top && right <= meter_off.width &&
             bottom <= meter_off.height));
    const auto x0 = static_cast<long>(std::floor((*meter)[0] * sx)),
               x1 = static_cast<long>(std::ceil(((*meter)[0] + (*meter)[2]) * sx));
    const auto y0 = static_cast<long>(std::floor((*meter)[1] * sy)),
               y1 = static_cast<long>(std::ceil(((*meter)[1] + (*meter)[3]) * sy));
    bool changed = false, ink = false;
    for (auto row = top; row < bottom; ++row) {
      const auto offset = 4 * (meter_off.width * row + left);
      const auto* before = meter_off.pixels.get() + offset;
      const auto* on = meter_on.pixels.get() + offset;
      REQUIRE(std::memcmp(restored.pixels.get() + offset, before, 4 * (right - left)) == 0);
      const auto compare = [&](long begin, long end) {
        return std::memcmp(before + (begin - left) * 4, on + (begin - left) * 4,
                           (end - begin) * 4) == 0;
      };
      if (row < y0 || row >= y1) {
        REQUIRE(compare(left, right));
        continue;
      }
      const auto start = std::max(left, x0), end = std::min(right, x1);
      REQUIRE(start < end);
      REQUIRE(compare(left, start));
      REQUIRE(compare(end, right));
      changed |= !compare(start, end);
      for (auto column = start + 1; column < end && !ink; ++column)
        ink = std::memcmp(on + (start - left) * 4, on + (column - left) * 4, 3) != 0;
    }
    REQUIRE(changed);
    REQUIRE(ink);
    const auto exit = shutdown();
    if (!exit)
      throw WorkloadIssue{WorkloadIssueKind::capture_loss,
                          "Packaged browser host did not exit within the shutdown deadline"};
    if (auto issue = PerformanceAudit::process_issue(*exit, shutdown_requested))
      throw *issue;
    if (control_delay) {
      auto& proof = workload.at("withheld_control");
      performance_->reconcile_control_reads(proof);
      if (proof.at("physical_progress_verified") != true)
        throw WorkloadIssue{
          WorkloadIssueKind::endpoint_missing,
          "Exact native read retirement did not advance across each control phase",
          std::optional{proof}};
    }
    if (direct && !performance_->restored(std::getenv("MMLTK_LIVE_CAMERA_PATH")))
      throw WorkloadIssue{WorkloadIssueKind::restoration_failure,
                          "The selected camera video driver did not return after direct capture"};
    const auto& model = performance_model_;
    CUdevice device{};
    CUuuid uuid{};
    int driver{};
    REQUIRE(cuInit(0) == CUDA_SUCCESS);
    REQUIRE(cuDeviceGet(&device, performance_device_) == CUDA_SUCCESS);
    REQUIRE(cuDeviceGetUuid(&uuid, device) == CUDA_SUCCESS);
    REQUIRE(cuDriverGetVersion(&driver) == CUDA_SUCCESS);
    nlohmann::json worker_cpu = nlohmann::json::array();
    const auto elapsed = active_end.at("observed_ns").get<std::uint64_t>() -
                         platform.at("observed_ns").get<std::uint64_t>();
    const auto ticks = platform.at("ticks_per_second").get<double>();
    for (const auto& worker : active_end.at("threads")) {
      const auto& prior = platform.at("threads");
      auto found = std::ranges::find_if(prior, [&](const auto& before) {
        return before.at("tid") == worker.at("tid") &&
               before.at("start_ticks") == worker.at("start_ticks");
      });
      if (found == prior.end() || !elapsed || ticks <= 0)
        continue;
      const auto runtime = [](const auto& task) {
        return std::stoull(task.at("user_ticks").template get<std::string>()) +
               std::stoull(task.at("system_ticks").template get<std::string>());
      };
      const auto before = runtime(*found), after = runtime(worker);
      if (after >= before)
        worker_cpu.push_back(
            {{"tid", worker.at("tid")},
             {"name", worker.at("name")},
             {"cpu_fraction", double(after - before) * 1e9 / ticks / double(elapsed)}});
    }
    nlohmann::json interaction_summary;
    std::map<std::string, std::vector<std::uint64_t>> measurements;
    for (const auto& edit : edit_roundtrip) {
      if (edit.contains("fixture_to_confirmed_layout_ns")) {
        auto name = edit.contains("dialog_open") ? "modal_entry_or_exit"
                    : edit.contains("width")     ? "resize"
                                                 : "wheel_burst";
        measurements[name].push_back(
            edit.at("fixture_to_confirmed_layout_ns").get<std::uint64_t>());
        if (edit.contains("browser")) {
          for (const auto& event : edit.at("browser").at("events")) {
            for (const auto metric :
                 {"trusted_input_to_first_observed_paint_ms",
                  "trusted_input_to_verified_layout_upper_bound_ms", "browser_event_duration_ms"}) {
              if (event.at(metric).is_number()) {
                const std::string_view origin(metric);
                measurements[std::string(name) + "/" +
                             std::string(origin.substr(0, origin.size() - 3))]
                    .push_back(std::llround(event.at(metric).get<double>() * 1e6));
              }
            }
          }
        }
      }
    }
    for (auto& [operation, samples] : measurements)
      interaction_summary[operation] = PerformanceAudit::duration_summary_ns(samples);
    comparison = {
      {"fixture",
       {{"model_sha256", common::io::sha256_hex(common::io::sha256_file(model))},
        {"requested_center_placement", workload.at("requested_center_placement")},
        {"crop", crop},
        {"screen", bool(screen_)},
        {"delivery_rate", source_rate},
        {"older_than_period",
         {{"numerator", source_rate[1]},
          {"denominator", source_rate[0]},
          {"unit", "seconds"},
          {"threshold_ns", period},
          {"origin", screen_  ? "negotiated private PipeWire producer cadence"
                     : direct ? "verified UVC probe/commit interval"
                              : "V4L2 G_PARM delivery interval"},
          {"console_rendered_period", nullptr}}},
        {"source_geometry", editor.at("source_extent")},
        {"processing", "Applied single crop with advancing drawn analysis"},
        {"gpu_uuid", common::types::hex_encode(
                         {reinterpret_cast<const std::uint8_t*>(uuid.bytes), sizeof(uuid.bytes)})},
        {"cuda_driver_api", driver},
        {"clock_policy", platform.at("clock_policy")},
        {"scale", layout.at("devicePixelRatio")},
        {"viewport", layout.at("viewport")},
        {"ui_scale", layout.at("scale")}}},
      {"native_probe_attached", performance_->attached()},
      {"platform", platform},
      {"after_analysis", active_end},
      {"active_worker_cpu_fraction", worker_cpu},
      {"inspector_ready_and_navigation_ns", cold_ready_ns},
      {"start_to_model_ready_observation_ns", cold_capture_ns},
      {"workload", workload},
      {"windows", performance_->report(period)},
      {"interaction", edit_roundtrip},
      {"interaction_roundtrip", interaction_summary},
      {"native_display_endpoint",
       "Visible-commit distributions time the first visible product per source. Analyzed product "
       "receipts independently prove a model commit at the stated clock quality."},
      {"probe_cost",
       "analysis-control disables browser hooks and native sampling; compare CPU use, producer "
       "rate, and common product age/rates/drops with warmed analysis"},
      {"interval_clock",
       "native monotonic and browser performance clock independently scheduled via a wall-clock "
       "rendezvous; native/fixture boundaries and browser setup lead are recorded"},
      {"availability",
       {{"physical_input_to_visible_commit",
         "inspector verifies layout and relates trusted input to the first observed browser paint; "
         "physical scanout is unavailable"},
        {"console_rendered_frame_identity",
         "neither video delivery nor UVCH metadata establishes a newly rendered console frame"},
        {"usb_request_completion",
         direct ? "usbfs reap; see matched USB windows"
                : "ordinary V4L2 supplies no matched URB completion receipt"},
        {"kernel_buffer_done", "no matched kernel buffer completion receipt"},
        {"cpu_placement",
         "capture_scheduling records verified live roles and worker membership; kernel buffer "
         "completion is unavailable"}}},
      {"source_timestamp", screen_  ? "private producer monotonic PTS"
                           : direct ? "UVC device clock has no verified host correlation"
                                    : "driver-declared monotonic V4L2 capture timestamp"},
      {"hardware_path", screen_  ? "private PipeWire monitor"
                        : direct ? "usbfs bulk video on Linux xHCI"
                                 : "V4L2 USERPTR with kernel USB driver"},
      {"capture_scheduling", scheduling},
      {"verified_isolated_workers",
       scheduling.at("mode") == "isolated-active" && scheduling.at("verified") == true
           ? scheduling.at("active_workers")
           : nlohmann::json(nullptr)},
      {"physical_input_to_visible_commit", nullptr},
      {"console_rendered_frame_identity", nullptr},
      {"kernel_buffer_done", nullptr},
      {"usb_request_completion",
       direct ? nlohmann::json("successful nonblocking usbfs reap on admitted readiness worker")
              : nlohmann::json(nullptr)},
      {"transport_observability",
       {{"subframe_to_gpu",
         direct ? nlohmann::json("windows[].native.usb.first_chunk_to_physical_completion")
                : nlohmann::json(nullptr)},
        {"first_payload_to_gpu", nullptr},
        {"last_payload_to_full_gpu",
         direct ? nlohmann::json("windows[].native.usb.final_request_to_ready")
                : nlohmann::json(nullptr)},
        {"usb_inflight_transfers", nullptr},
        {"usbfs_outstanding",
         direct ? nlohmann::json("windows[].native.usb.submitted_unreaped_after_reap")
                : nlohmann::json(nullptr)},
        {"kernel_timestamps",
         "UVCH driver payload reception and V4L2 buffer timestamps have separate semantics; "
         "neither is buffer-done"},
        {"isolated_event_driven", nullptr},
        {"isolated_active_readiness",
         scheduling.at("mode") == "isolated-active" && scheduling.at("verified") == true},
        {"direct_usb", direct},
        {"restoration_verified", direct ? nlohmann::json(true) : nlohmann::json(nullptr)}}}};
    comparison["runtime_diagnostics_enabled"] = logging;
    if (direct && policy.at("camera").at("transport") == enum_name(CaptureTransport::UsbVramDma)) {
      comparison["hardware_path"] = "scoped USB VRAM on Linux xHCI";
      comparison["usb_request_completion"] =
          "kernel bulk callback and successful exact batch retirement";
      comparison["availability"]["usb_request_completion"] =
          comparison.at("usb_request_completion");
      auto& observability = comparison["transport_observability"];
      observability["usbfs_outstanding"] = nullptr;
      observability["observed_request_to_complete_gpu"] =
          "windows[].native.usb.first_participating_request_to_gpu_visible";
      observability["first_wire_byte_to_request_completion"] = nullptr;
      observability["card_buffering"] = nullptr;
      observability["uncertainty"] =
          "The first participating request completed after unknown card buffering and wire "
          "transfer. No correlated first-byte timestamp is available.";
    }
    if (selection_crops_ || benchmark_.resolution) {
      if (selection_crops_)
        comparison["fixture"]["admitted_model"] = admitted_selection_;
      comparison["fixture"]["ordered_crops"] = ordered;
      comparison["fixture"]["requested_placements"] = requested;
      comparison["fixture"]["processing"] = "Applied ordered crops with advancing drawn analysis";
    }
    if (benchmark_.resolution) {
      using Entry = backend::media::live::LiveDispatchComparison;
      auto& fixture = comparison["fixture"];
      fixture["dispatch_request"] = enum_name(benchmark_.entry);
      fixture["selection"] = selection_receipt_;
      fixture["input_pattern"] =
          screen_ ? "Static tiled pixels, advancing sequence and PTS, marker disabled"
                  : "Physical HDMI input, advancing camera sequence and PTS";
      std::array<char, 256> device_name{};
      REQUIRE(cuDeviceGetName(device_name.data(), static_cast<int>(device_name.size()), device) ==
              CUDA_SUCCESS);
      fixture["gpu_ordinal"] = performance_device_;
      fixture["gpu_name"] = device_name.data();
      if (benchmark_.crops == 1 && fixture.at("gpu_name") == "NVIDIA GeForce RTX 3090 Ti")
        fixture["single_crop_soft_reference_ns"] = perf::single_crop_reference_ns;
      bool supported = true, qualified = true, failed_parity = false;
      auto populations = nlohmann::json::array();
      REQUIRE(fixture.at("model_sha256") == selection_receipt_.at("weights_sha256"));
      const auto exact_rate = nlohmann::json::array({perf::capture_target_fps, 1});
      if (screen_)
        REQUIRE(source_rate == exact_rate);
      else {
        // UVC negotiates integer 100 ns intervals; 120 fps rounds to 83,333 ticks.
        constexpr auto interval =
            (10'000'000U + perf::capture_target_fps / 2) / perf::capture_target_fps;
        const auto usb_rate = backend::media::capture::SourceRate::from(10'000'000, interval);
        REQUIRE((source_rate == exact_rate ||
                 source_rate == nlohmann::json::array({usb_rate.numerator, usb_rate.denominator})));
      }
      REQUIRE(input_extent == nlohmann::json::array({1920, 1080}));
      for (const auto& window : comparison.at("windows")) {
        if (window.at("stage") != requirements(WorkloadStage::Analysis).name)
          continue;
        const auto& evidence = window.at("native").at("analysis");
        const auto& gpu = evidence.at("gpu");
        REQUIRE(evidence.at("crops").size() == benchmark_.crops);
        REQUIRE(evidence.at("incomplete_frames") == 0);
        REQUIRE(evidence.at("mismatched_frames") == 0);
        REQUIRE(gpu.at("overflow") == false);
        REQUIRE(gpu.at("count").get<std::uint64_t>() > 0);
        REQUIRE(gpu.at("count") == evidence.at("provider_frames"));
        REQUIRE(gpu.at("nearest") == true);
        REQUIRE(gpu.at("combined") == true);
        REQUIRE(gpu.at("identity_match") == true);
        REQUIRE(gpu.at("device_ordinal") == fixture.at("gpu_ordinal"));
        REQUIRE(gpu.at("device_name") == fixture.at("gpu_name"));
        REQUIRE(gpu.at("device_uuid") == fixture.at("gpu_uuid"));
        REQUIRE(gpu.at("installations") == 0);
        REQUIRE(gpu.at("placement").at("writable_bytes") == 0);
        REQUIRE(gpu.at("placement").at("aligned_input_bytes") >= gpu.at("input_bytes"));
        REQUIRE(gpu.at("placement").at("layout_changes") == 0);
        const auto issued = gpu.at("device_issued").get<std::uint64_t>();
        const auto eligible = gpu.at("device_eligible").get<std::uint64_t>();
        const auto total = gpu.at("count").get<std::uint64_t>();
        REQUIRE(gpu.at("generated_at_source") == issued);
        if (issued && gpu.at("placement").at("pool_read") == true)
          REQUIRE(gpu.at("placement").at("independently_charged") == true);
        REQUIRE(gpu.at("device").at("count") == issued);
        REQUIRE(gpu.at("host").at("count") == total - issued);
        failed_parity |= gpu.at("failed_parity") != 0;
        const auto& source = evidence.at("source_to_display");
        const bool queued = benchmark_.entry == Entry::Device && eligible && !issued;
        if (!eligible) {
          REQUIRE_FALSE(gpu.at("capability_detail").get<std::string>().empty());
          REQUIRE(issued == 0);
          REQUIRE(gpu.at("unsupported").get<std::uint64_t>() +
                      gpu.at("failed_parity").get<std::uint64_t>() ==
                  total);
          supported = false;
        } else if (benchmark_.entry == Entry::Device) {
          // A device launch needs a pre-armed subscriber. When the next source
          // is already waiting the analyzer takes the newest pending frame on
          // the host. Require measured overlap, replacement and capacity pressure.
          if (queued) {
            REQUIRE(eligible == total);
            REQUIRE(gpu.at("comparison_qualified") == false);
            REQUIRE(gpu.at("host").at("dispatched_gpu_span").at("p50_ns") > period);
            REQUIRE(source.at("ready_before_prior_settlement") > 0);
            REQUIRE(source.at("source_dispositions")
                        .at(enum_name(perf::SourceDisposition::PendingReplaced)) > 0);
          }
          qualified &= gpu.at("comparison_qualified").get<bool>();
        } else
          REQUIRE(issued == 0);
        for (const auto* key : {"host", "device"}) {
          const auto& route = gpu.at(key);
          const auto count = route.at("count").get<std::uint64_t>();
          if (!count)
            continue;
          for (const auto* interval :
               {"gpu_visible_to_all_detections", "gpu_ready_to_dispatch", "dispatched_gpu_span",
                "host_dispatch", "physical_detector_span"})
            REQUIRE(route.at(interval).at("count") == count);
          for (const auto& crop_timing : route.at("gpu_visible_to_crop"))
            REQUIRE(crop_timing.at("count") == count);
          const auto accounted = route.at("accounted_admissions").get<std::uint64_t>();
          REQUIRE(route.at("result_reservation").at("count") == accounted);
          REQUIRE(route.at("sample_credit_wait").at("count") == route.at("sample_requests"));
          const auto& activity = route.at("resources");
          REQUIRE(activity.at("input_allocations") == 0);
          REQUIRE(activity.at("input_binding_changes") == 0);
          REQUIRE(activity.at("result_allocations") == 0);
          REQUIRE(activity.at("compact_readback_replacements") == 0);
          REQUIRE(activity.at("graph_input_copy_bytes") == 0);
          REQUIRE(activity.at("input_writes") == accounted * benchmark_.crops);
          REQUIRE(activity.at("prepared_bindings") == accounted * benchmark_.crops);
          if (gpu.at("complete_graph") == true) {
            for (auto metric : {"selection_pools", "output_allocations", "count_registrations",
                                "control_allocations", "control_registrations"})
              REQUIRE(activity.at(metric) == 0);
          }
        }
        const auto& actual = gpu.at(benchmark_.entry == Entry::Device ? "device" : "host");
        if (eligible) {
          const auto& executed = queued ? gpu.at("host") : actual;
          REQUIRE(executed.at("accounted_admissions").get<std::uint64_t>() > 0);
          REQUIRE(executed.at("decision_evaluation").at("count").get<std::uint64_t>() > 0);
        }
        populations.push_back(
            {{"native_interval_ns", window.at("native_interval_ns")},
             {"provider_frames", total},
             {"eligible", eligible},
             {"actual", actual},
             {"fallback_frames", benchmark_.entry == Entry::Device ? total - issued : 0},
             {"queued_host_only", queued}});
        unsigned crop_index{};
        for (const auto& crop_evidence : evidence.at("crops")) {
          REQUIRE(crop_evidence.at("source") == ordered.at(crop_index++));
          REQUIRE(crop_evidence.at("provider") ==
                  rf::inference_backend_spelling(rf::InferenceArtifactKind::TensorRt));
          REQUIRE(crop_evidence.at("input_resolution") == benchmark_.resolution);
          REQUIRE(crop_evidence.at("precision") == "Float16");
          REQUIRE((crop_evidence.at("input_scalar") == "Half" ||
                   crop_evidence.at("input_scalar") == "Float"));
          REQUIRE(crop_evidence.at("masks") == selection_receipt_.at("masks"));
          REQUIRE(crop_evidence.at("keypoints") == selection_receipt_.at("keypoints"));
          REQUIRE(crop_evidence.at("admitted_masks") == crop_evidence.at("masks"));
          REQUIRE(crop_evidence.at("admitted_keypoints") == crop_evidence.at("keypoints"));
          REQUIRE(crop_evidence.at("artifact_sha256").get<std::string>().size() == 64);
          REQUIRE(crop_evidence.at("artifact_sha256") != selection_receipt_.at("weights_sha256"));
          const nlohmann::json identity = {
            {"resolution", benchmark_.resolution},
            {"gpu_uuid", fixture.at("gpu_uuid")},
            {"driver", driver},
            {"engine_sha256", crop_evidence.at("artifact_sha256")},
            {"companion_sha256", crop_evidence.at("companion_sha256")},
            {"descriptor_sha256", crop_evidence.at("descriptor_sha256")},
            {"input_scalar", crop_evidence.at("input_scalar")},
            {"score_scalar", crop_evidence.at("score_scalar")},
            {"precision", crop_evidence.at("precision")},
            {"masks", crop_evidence.at("masks")},
            {"keypoints", crop_evidence.at("keypoints")},
            {"proposals", crop_evidence.at("proposals")},
            {"selected", crop_evidence.at("selected")},
            {"source", selection_receipt_}};
          if (engine_receipt_.is_null())
            engine_receipt_ = identity;
          REQUIRE(engine_receipt_ == identity);
        }
      }
      REQUIRE_FALSE(engine_receipt_.is_null());
      fixture["engine"] = engine_receipt_;
      REQUIRE(populations.size() == perf::capture_window_count);
      dispatch_receipt_ = {{"request", enum_name(benchmark_.entry)},
                           {"engine", engine_receipt_},
                           {"regions", ordered},
                           {"input", fixture.at("input_pattern")},
                           {"supported", supported},
                           {"failed_parity", failed_parity},
                           {"windows", std::move(populations)}};
      if (benchmark_.entry == Entry::Device) {
        for (auto key : {"engine", "regions", "input"})
          REQUIRE(host_baseline.at(key) == dispatch_receipt_.at(key));
        REQUIRE(host_baseline.at("request") == enum_name(Entry::Host));
        REQUIRE(host_baseline.at("windows").size() == perf::capture_window_count);
        qualified &= supported && !failed_parity && host_baseline.at("supported") == true &&
                     host_baseline.at("failed_parity") == false;
        for (unsigned i = 0; i < perf::capture_window_count; ++i) {
          auto& window = dispatch_receipt_["windows"].at(i);
          const auto& host = host_baseline.at("windows").at(i);
          REQUIRE(window.at("native_interval_ns") == host.at("native_interval_ns"));
          REQUIRE(host.at("actual").at("count") == host.at("provider_frames"));
          window["matched_host"] = host.at("actual");
          if (qualified) {
            const auto& reference = host.at("actual").at("gpu_visible_to_all_detections");
            const auto& generated = window.at("actual").at("gpu_visible_to_all_detections");
            for (const auto* percentile : {"p50_ns", "p95_ns", "p99_ns"}) {
              if (reference.contains(percentile) && generated.contains(percentile))
                window["device_minus_host_ns"][percentile] =
                    generated.at(percentile).get<std::int64_t>() -
                    reference.at(percentile).get<std::int64_t>();
            }
          }
        }
        dispatch_receipt_["comparison_qualified"] = qualified;
        dispatch_receipt_["result"] = failed_parity ? "failed parity"
                                      : !supported  ? "unsupported"
                                      : qualified   ? "matched"
                                                    : "partial dispatch";
      }
      comparison["dispatch"] = dispatch_receipt_;
    }
    if (admitted_screen)
      comparison["fixture"]["screen_source"] = workload.at("screen_source");
    REQUIRE_FALSE(comparison.at("windows").empty());
    const auto* display = std::getenv("WAYLAND_DISPLAY");
    auto& targets = comparison["capture_targets"] = PerformanceAudit::capture_targets(
        comparison.at("windows"), source_rate, policy.at("wayland_current_outputs"),
        display ? display : "");
    const bool headless = targets.at("headless").get<bool>();
    if (!screen_) {
      const auto& active = policy.at("camera").at("active_input");
      targets["active_external_input"] = active;
      if (active != true)
        targets["headless_observed"] = targets["met"] = false;
    }
    for (const auto& window : comparison.at("windows")) {
      if (window.at("stage") != requirements(WorkloadStage::Analysis).name)
        continue;
      if (window.contains("capture_route") &&
          window.at("capture_route").value("qualification_run", false))
        targets["qualification_attempt"] = true;
    }
    if (!retained.is_null())
      comparison["retained_reader"] = retained;
    write_report(comparison);
    if (benchmark_.resolution)
      REQUIRE(dispatch_receipt_.at("failed_parity") == false);
    if (!screen_ && policy.at("camera").at("active_input") != true)
      throw WorkloadIssue{WorkloadIssueKind::endpoint_missing,
                          "active external HDMI timing is unavailable"};
    if (!full) {
      REQUIRE(performance_->attached());
      const auto& windows = comparison.at("windows");
      unsigned matched{};
      for (auto active = windows.begin(); active != windows.end(); ++active) {
        if (active->at("stage") != requirements(WorkloadStage::Analysis).name)
          continue;
        ++matched;
        REQUIRE(active->at("capture_route").at("known") == true);
        REQUIRE(active->at("capture_route").at("changed") == false);
        REQUIRE(active->at("capture_route").at("width") > 0);
        REQUIRE(active->at("capture_route").at("height") > 0);
        REQUIRE(active->at("native_interval_ns") ==
                std::uint64_t{perf::capture_analysis_seconds} * 1'000'000'000);
        REQUIRE(active->at("browser").at("interval_overflow") == false);
        const auto& source = active->at("native").at("analysis").at("source_to_display");
        if ((screen_ && active->at("capture_route").at("desktop") ==
                            enum_name(DesktopTransport::DesktopVramDma)) ||
            (!screen_ &&
             active->at("capture_route").at("camera") == enum_name(CaptureTransport::UsbVramDma))) {
          const auto& routes = source.at(headless ? "estimated_routes" : "physical_routes");
          REQUIRE_FALSE(routes.empty());
          REQUIRE_FALSE(routes.contains("rgba"));
        }
        REQUIRE(source.at("unique_sources") > 0);
        REQUIRE(source.at("overflow") == false);
        REQUIRE(source.at("first_ingress_to_confirmed").is_object());
        if (headless) {
          REQUIRE(active->at("browser").at("product").at("display_clock") == "estimated");
          REQUIRE(active->at("display_evidence").at("clock") == "estimated");
          REQUIRE(source.at("estimated_analyzed_sources") > 0);
          REQUIRE(source.at("estimated_analyzed_stamps") > 0);
          REQUIRE(source.at("distinct_confirmed_in_window") == 0);
          REQUIRE(source.at("confirmed_fps") == 0);
        } else {
          REQUIRE(source.at("distinct_confirmed_in_window") > 0);
          REQUIRE(source.at("confirmed_fps") > 0);
        }
        REQUIRE(source.at("unpaired_confirmations") == 0);
        REQUIRE(source.at("duplicates") == 0);
        REQUIRE(source.at("stale") == 0);
        REQUIRE(source.at("invalid_clocks") == 0);
        // Record measured failures while collecting the remaining independent
        // windows and dispatch treatments. Every failed CHECK still fails the case.
        CHECK(source.at("coverage_complete") == true);
        REQUIRE(source.at("analysis_fps") > 0);
        if (active->at("capture_route").at("width") == 1920 &&
            active->at("capture_route").at("height") == 1080 &&
            source_rate == nlohmann::json::array({perf::capture_target_fps, 1})) {
          CHECK(source.at("capture_fps") >= perf::capture_target_fps);
          CHECK(source.at(headless ? "headless_read_budget_pass" : "budget_pass") == true);
          if (headless && source.at("estimated_ten_newer_misses") != 0)
            WARN("Virtual display estimates beyond ten newer frames: "
                 << source.at("estimated_ten_newer_misses")
                 << ". Physical presentation remains unqualified.");
        }
        const auto& actual = active->at("capture_route").at("camera");
        const bool usb = !screen_ && actual != enum_name(CaptureTransport::V4l2) &&
                         actual != enum_name(CaptureTransport::Auto);
        if (usb) {
          const auto& requests = active->at("native").at("usb");
          REQUIRE(requests.at("request_timing_complete") == true);
          REQUIRE(requests.at("matched_sources") == source.at("unique_sources"));
          REQUIRE(source.at("unique_origin_stamps") == 0);
        } else
          CHECK(source.at("unique_origin_stamps") == source.at("unique_sources"));
        if (screen_) {
          const auto& route = active->at("capture_route").at("desktop");
          REQUIRE(route != enum_name(DesktopTransport::Auto));
          REQUIRE(selected_desktop.has_value());
          if (*selected_desktop != DesktopTransport::Auto)
            REQUIRE(route == enum_name(*selected_desktop));
        } else
          REQUIRE(actual == policy.at("camera").at("transport"));
        if (usb)
          REQUIRE(active->at("native")
                      .at("usb")
                      .at("final_request_to_ready")
                      .at("count")
                      .get<unsigned>() > 0);
        else
          REQUIRE(active->at("native").at("source_timestamp_to_gpu").at("count").get<unsigned>() >
                  0);
        REQUIRE(active->at("native").at("physical_detector_span").at("count").get<unsigned>() > 0);
        REQUIRE(active->at("display_evidence").is_object());
        REQUIRE(active->at("display_evidence").at("coverage_complete") == true);
        REQUIRE(active->at("display_evidence").at("observed") == true);
      }
      REQUIRE(matched == perf::capture_window_count);
      REQUIRE(targets.at("windows").size() == matched);
      if (headless)
        REQUIRE(targets.at("met") == false);
      if (!screen_ ||
          (monitor_.rate.numerator == perf::capture_target_fps && monitor_.rate.denominator == 1))
        CHECK(targets.at(headless ? "headless_observed" : "met") == true);
    }
  } catch (...) {
    auto original_failure = std::current_exception();
    WorkloadIssue issue{WorkloadIssueKind::inspection_failure,
                        "Packaged workload assertion aborted; see the test transcript"};
    try {
      throw;
    } catch (const WorkloadIssue& reported) {
      issue = reported;
      original_failure = nullptr;
    } catch (const std::exception& error) {
      issue.reason = error.what();
    } catch (...) {
    }
    nlohmann::json partial{{"last_observed", last}, {"workload", workload}};
    if (!comparison.is_null())
      partial["measurement"] = std::move(comparison);
    else if (period)
      partial["completed_windows"] = performance_->report(period);
    if (!retained.is_null())
      partial["retained_reader"] = retained;
    std::optional<WorkloadIssue> selected = issue;
    const auto consider = [&](const char* source, std::optional<WorkloadIssue> candidate) {
      if (!candidate)
        return;
      partial["causes"][source] = candidate->report();
      selected = WorkloadIssue::prefer(std::move(candidate), std::move(selected));
      partial["workload_issue"] = frameworks::reflection::enum_name(selected->kind);
      partial["reason"] = selected->reason;
    };
    consider("initial", issue);
    auto status = process.reap_if_exited();
    const bool expect_running = measuring ? requirements(*measuring).active_capture() : ran;
    if (!status && !shutdown_requested) {
      const auto tree = process.Inspect({"layout"}, true, true);
      partial["terminal_layout"] = tree;
      nlohmann::json state;
      consider("live",
               PerformanceAudit::observe_layout(tree, bool(screen_), false, expect_running, state));
      status = process.reap_if_exited();
    }
    if (screen_ && !shutdown_requested) {
      const auto producer = observations();
      partial["terminal_producer"] = PerformanceAudit::screen_observation(producer);
      consider("producer", PerformanceAudit::screen_issue(
                               monitor_, producer, admitted_screen ? &*admitted_screen : nullptr,
                               expect_running));
    }
    if (!screen_)
      consider("camera_before_shutdown", performance_->capture_failure());
    // Preserve the facts gathered before a requested teardown closes the capture source.
    write_report(partial);
    if (!status && !shutdown_requested)
      status = shutdown();
    if (status) {
      partial["process_wait_status"] = *status;
      partial["shutdown_requested"] = shutdown_requested;
      consider("process", PerformanceAudit::process_issue(*status, shutdown_requested));
    } else {
      consider("process",
               WorkloadIssue{WorkloadIssueKind::capture_loss,
                             "Packaged browser host did not exit within the shutdown deadline"});
    }
    if (!screen_)
      consider("camera", performance_->capture_failure());
    for (const auto& [source, suffix] : std::array{
           std::pair{runtime_log, ".native.log"}, std::pair{firefox_log, ".firefox.log"},
           std::pair{diagnostics, ".native.jsonl"},
           std::pair{artifact_sibling(diagnostics, "-application.log"), ".application.log"},
           std::pair{working / ".mmltk-data" / "firefox-crash.jsonl", ".firefox-crash.jsonl"}}) {
      std::error_code error;
      const auto destination = report_path.string() + suffix;
      if (std::filesystem::exists(source, error) && !error) {
        std::filesystem::copy_file(source, destination,
                                   std::filesystem::copy_options::overwrite_existing, error);
        if (!error)
          partial["diagnostics"][suffix] = destination;
      }
      if (error)
        partial["diagnostic_errors"][suffix] = error.message();
    }
    write_report(partial);
    if (!screen_ && PerformanceAudit::direct_requested() &&
        !performance_->restored(std::getenv("MMLTK_LIVE_CAMERA_PATH"))) {
      auto failure =
          WorkloadIssue{WorkloadIssueKind::restoration_failure,
                        "Video driver restoration was not verified after the failed direct run"}
              .report();
      failure["capture"] = partial;
      write_report(failure);
      if (!full)
        FAIL("Video driver restoration failed; evidence: " << report_path.string());
    }
    if (profile_ == "retained-reader") {
      retained = partial;
      retained["complete"] = false;
      if (selected->kind == WorkloadIssueKind::restoration_failure)
        FAIL(selected->reason << "; evidence: " << report_path.string());
    }
    if (original_failure)
      std::rethrow_exception(original_failure);
    if (!full)
      FAIL(selected->reason << "; evidence: " << report_path.string());
  }
}

namespace {
nlohmann::json await_browser_event(const BrowserHostProcess& process,
                                   ArtifactNotifications& changes, int deadline,
                                   JsonLineCursor& cursor, auto& audit, std::string_view event) {
  arm_timerfd(deadline, kWaylandStartupDeadline, "packaged inspector input");
  INFO("Waiting for " << event);
  for (;;) {
    nlohmann::json found;
    cursor.consume(audit, [&](const auto& record) {
      if (found.is_null() && record.value("event", "") == event)
        found = record;
    });
    if (!found.is_null())
      return found;
    await_artifact_change(process, changes, deadline);
  }
}
}  // namespace

void studio::visit_browser(const std::filesystem::path& working,
                           const std::filesystem::path& evidence, bool high_dpi,
                           std::optional<unsigned> elapsed_ms, const std::string& sample,
                           std::function_ref<void(Inspector)> visit) {
  // Use the desktop accessibility preference for the independently timed
  // Status alert. Disclosure and progress use the instrumented sample clock.
  const auto config = working / ".config";
  std::filesystem::create_directories(config / "gtk-3.0");
  std::filesystem::create_directories(config / "glib-2.0/settings");
  testsupport::write_text_file(config / "gtk-3.0/settings.ini",
                               "[Settings]\ngtk-enable-animations=false\n");
  testsupport::write_text_file(config / "glib-2.0/settings/keyfile",
                               "[org/gnome/desktop/interface]\nenable-animations=false\n");
  const auto native = evidence / "native.jsonl", runtime = evidence / "runtime.log",
             firefox = evidence / "firefox.log";
  ArtifactNotifications changes{native, firefox};
  for (const auto& file : {native, runtime, firefox, artifact_sibling(native, "-acceptance.jsonl")})
    testsupport::write_text_file(file, "");
  const backend::data::testsupport::FixtureSpec fixture{.root_dir = working.string()};
  BrowserHostProcess process{MMLTK_TEST_MMLTK_GUI_LAUNCHER,
                             native,
                             runtime,
                             firefox,
                             working,
                             TerminationMode::SignalInterrupt,
                             fixture,
                             backend::data::testsupport::compiled_dir(fixture),
                             "studio",
                             {},
                             {},
                             true,
                             high_dpi,
                             true,
                             false,
                             {},
                             nullptr,
                             {},
                             false,
                             elapsed_ms,
                             sample};
  if (elapsed_ms)
    REQUIRE(process.command_explore(ExploreCommand::ReleaseAll));
  ScopedFd deadline{::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK)};
  REQUIRE(deadline.get() >= 0);
  JsonLineCursor native_cursor{native, 0};
  NativeAudit host;
  await_browser_event(process, changes, deadline.get(), native_cursor, host, "child.spawned");
  process.retain_peer(host.firefox_pid);
  JsonLineCursor cursor{firefox, 0, JsonLineCursor::Format::FirefoxText};
  BrowserAudit browser;
  await_browser_event(process, changes, deadline.get(), cursor, browser,
                      "iced.transport.delivered");
  const auto inspect = [&](std::vector<std::string> command) {
    auto result = process.Inspect(std::move(command), false, true);
    if (result.contains("instrumentation_error")) {
      const auto layout = process.Inspect({"layout"}, false, true);
      testsupport::write_text_file(evidence / "failed.layout.json", layout.dump());
      throw std::runtime_error(result.dump());
    }
    return result;
  };
  std::exception_ptr failure;
  try {
    // The primary action is mounted on initial Train even when the setup
    // drawer is closed. Use the same failure capture as subsequent scenes.
    const auto ready = evidence / "studio-view.js";
    testsupport::write_text_file(ready, await_layout_script("train.primary", "true"));
    inspect({"script", "--script", ready.string()});
    const auto probe = evidence / "motion.js";
    testsupport::write_text_file(
        probe, "return window.matchMedia('(prefers-reduced-motion: reduce)').matches;");
    if (inspect({"script", "--script", probe.string()}) != true)
      throw std::runtime_error("studio reference requires the reduced-motion desktop preference");
    visit(inspect);
  } catch (...) {
    failure = std::current_exception();
  }
  process.interrupt();
  arm_timerfd(deadline.get(), kWaylandShutdownDeadline, "studio parity shutdown");
  REQUIRE(await_shutdown(process, deadline.get()) == 0);
  if (failure)
    std::rethrow_exception(failure);
}

void WaylandSession::RunStatusClipboard() {
  auto& process = *process_;
  const auto browser_event = [&](const std::string_view event) {
    return await_browser_event(process, *notifications_, deadline.get(), *browser_cursor_, browser,
                               event);
  };
  const auto script = [&](const std::string& body) {
    return inspect_script(process, working / "status-input.js", body);
  };
  const auto press = [&](KeyChord chord) {
    return inspect_actions(process, working / "status-keys.json", "key", key_actions({chord}));
  };
  browser_event("iced.transport.delivered");
  // Before the first input or same-origin write, exercise the parent read gate.
  // Discard the previous selection and expose only this test's known text.
  REQUIRE(script(R"JS(
   if (navigator.userActivation.isActive || typeof document.mmltkStatusEnvironment !== 'undefined') return false;
   return navigator.clipboard.readText().then(() => navigator.clipboard.writeText('Status mouse copy probe'))
     .then(() => navigator.clipboard.readText()).then(t => t === 'Status mouse copy probe');
 )JS") == true);
  process.Inspect({"click", "--id", "navigation.explore"});
  process.Inspect({"click", "--id", "explore.open"});
  const auto added = browser_event("iced.notice.added");
  const std::string expected = "Operation failed\n\ncompiled dataset is smaller than its header";
  REQUIRE(added.at("message") == expected);
  const auto prefix = "status." + std::to_string(added.at("notice_id").get<std::uint64_t>());
  const auto notice = prefix + ".notice";
  const auto copy = prefix + ".copy";
  const auto click = [&](const std::string& id) {
    return process.Inspect({"click", "--id", id});
  };
  const auto visible_notice_text = [&](const nlohmann::json& nodes, const std::string& value) {
    return std::ranges::any_of(nodes, [&](const nlohmann::json& node) {
      if (node.at("text") != value || node.at("visible").is_null())
        return false;
      const auto* ancestor = &node;
      while (!ancestor->at("parent").is_null()) {
        ancestor = &nodes.at(ancestor->at("parent").get<std::size_t>());
        if (ancestor->at("id") == notice)
          return true;
      }
      return false;
    });
  };
  const auto label = [&](const std::string& expected_label) {
    const auto node =
        "document.getElementById(" + nlohmann::json("accessible." + copy).dump() + ")";
    REQUIRE(
        script(
            "const button = " + node +
            "; if (!button) return false; const matches = () => button.getAttribute('aria-label') "
            "=== " +
            nlohmann::json(expected_label).dump() +
            "; if (matches()) return true; return new Promise(resolve => { const observer = new "
            "MutationObserver(() => { if (matches()) { observer.disconnect(); resolve(true); } });"
            " observer.observe(button, {attributes:true, attributeFilter:['aria-label']}); });") ==
        true);
    const auto nodes = process.Inspect({"layout"}).at("nodes");
    REQUIRE(visible_notice_text(nodes, expected_label));
    REQUIRE(std::ranges::any_of(
        nodes, [&](const auto& n) { return n.at("id") == copy && n.at("focused") == true; }));
  };
  const auto layout = click("navigation.status");
  REQUIRE(visible_notice_text(layout.at("nodes"), "Explore"));
  const auto panel = std::ranges::find_if(
      layout.at("nodes"), [](const auto& node) { return node.at("id") == "status.panel"; });
  REQUIRE(panel != layout.at("nodes").end());
  const auto box = panel->at("css").get<InspectorRect>();
  const auto row = inspected_control(layout, notice).at("css").get<InspectorRect>();
  const auto scroll = inspected_control(layout, "status.scroll").at("visible").get<InspectorRect>();
  REQUIRE(panel->at("visible") == panel->at("css"));
  REQUIRE(row[3] > 0.0);
  CHECK(std::abs(scroll[3] - row[3]) < 1.0);
  CHECK(std::abs(row[1] - scroll[1]) < 1.0);
  CHECK(row[1] > box[1]);
  CHECK(row[1] + row[3] <= box[1] + box[3]);
  check_horizontal_containment(row, box);
  const auto copied = inspected_control(layout, copy).at("visible").get<InspectorRect>();
  check_horizontal_containment(copied, row);
  CHECK(copied[1] >= row[1]);
  CHECK(copied[1] + copied[3] <= row[1] + row[3]);
  click(copy);
  label("Copied");
  REQUIRE(script("return navigator.clipboard.readText();") == expected);
  REQUIRE(
      script(
          "return navigator.clipboard.writeText('Status keyboard copy probe').then(() => true);") ==
      true);
  press({"\uE007"});
  label("Copied");
  REQUIRE(script("return navigator.clipboard.readText();") == expected);
  // Hold one write at the browser API boundary. Real input must keep the row
  // focused and expose the outstanding write until its promise rejects.
  script(R"JS(
   const pending = window.Promise.withResolvers();
   window.statusClipboardReject = pending.reject;
   Object.defineProperty(navigator.clipboard, 'writeText', {configurable:true, value:window.Promise.resolve.bind(window.Promise, pending.promise)});
 )JS");
  press({"\uE007"});
  label("Copying…");
  script(
      "delete navigator.clipboard.writeText; window.statusClipboardReject('fixture clipboard "
      "unavailable'); delete window.statusClipboardReject;");
  label("Copy failed");
  press({"\uE007"});
  label("Copied");
  // An ordinary paste into an independent consumer checks the OS selection.
  script(
      "const input = document.createElement('textarea'); input.id = 'status-paste-probe'; "
      "document.body.append(input); input.focus();");
  press({"\uE009", "v"});
  REQUIRE(script("const input = document.getElementById('status-paste-probe'); const value = "
                 "input.value; input.remove(); return value;") == expected);
  // Capture the populated global surfaces with the same real notice and native
  // directory response used by this fixture, at shipped widths in both themes.
  click("status.close");
  for (const bool dark : {false, true}) {
    for (const int width : {1020, 1500, 1920}) {
      resize_inspected_window(process, width, 1100);
      const auto theme = dark ? "dark" : "light";
      const auto suffix = std::string{theme} + "-" + std::to_string(width);
      const auto status = click("navigation.status");
      REQUIRE(visible_notice_text(status.at("nodes"), "Explore"));
      capture_inspected_window(process, "studio-redesign/status-" + suffix);
      click("status.close");
      reveal_inspected_control(process, process.Inspect({"layout"}),
                               "explore.dataset.custom_browse");
      click("explore.dataset.custom_browse");
      await_inspected_control(process, working.path(), "dialog.file.entries");
      capture_inspected_window(process, "studio-redesign/picker-" + suffix);
      click("dialog.file.stop");
    }
    click("navigation.settings");
    click("settings.dark_mode");
    click("settings.close");
  }
  process.interrupt();
  arm_timerfd(deadline.get(), kWaylandShutdownDeadline, "packaged Status shutdown");
  REQUIRE(await_shutdown(process, deadline.get()) == 0);
}

void WaylandSession::RunScenario(const std::string_view viewer_scenario, const bool last,
                                 const bool dark, const bool pending_reconstruction) try {
  std::cout << "workspace-wayland: " << profile_ << " scenario " << scenario_sequence_ << " ("
            << (viewer_scenario.empty() ? "full interaction" : viewer_scenario) << ", "
            << (dark ? "dark" : "light") << ")\n"
            << std::flush;
  if (profile_ == "status-clipboard") {
    RunStatusClipboard();
    return;
  }
  const auto viewer_screen =
      viewer_scenario == profile_
          ? screen_scenario_
          : controller::contracts::integration_screen_scenario(viewer_scenario);
  if (viewer_screen || viewer_scenario == "workflows" || viewer_scenario == "keypoints" ||
      viewer_scenario == "scratch") {
    RunWorkflows();
    return;
  }
  const auto permitted_cpus = permitted_cpu_count();
  const auto& fixture = viewer_scenario == "square" ? inputs_->square() : ordinary_fixture_;
  const auto compiled_directory =
      viewer_scenario == "square" ? std::filesystem::path{data::testsupport::compiled_dir(fixture)}
                                  : ordinary_compiled_;
  auto& process = *process_;
  auto& notifications = *notifications_;
  auto& native_cursor = *native_cursor_;
  auto deadline_duration = kWaylandStartupDeadline;
  std::string deadline_stage{"browser startup"};
  const auto arm_acceptance_deadline = [&](const std::chrono::seconds duration, std::string stage) {
    deadline_duration = duration;
    deadline_stage = std::move(stage);
    arm_timerfd(deadline.get(), duration, "workspace Wayland progress deadline");
  };
  arm_acceptance_deadline(kWaylandStartupDeadline, deadline_stage);
  std::cout << "workspace-wayland: " << kWaylandStartupDeadline.count()
            << "-second browser startup deadline armed"
            << "\nnative JSONL: " << diagnostics << "\nnative runtime log: " << runtime_log
            << "\nFirefox log: " << firefox_log << '\n'
            << std::flush;
  if (profile_ == "blocked" || profile_ == "quiet" || profile_ == "recover") {
    // The acceptance socket reports entry into the real I/O gate. This
    // shutdown case needs neither diagnostic records nor a startup delay.
    std::uint64_t progress = 0U;
    pid_t crashed_peer = -1;
    bool restart_preparing = false;
    bool failure_context_requested = false;
    // CLEANUP-IGNORE: This wait combines acceptance commands, peer death and a phase deadline; production polls child custody, stop and
    // escalation.
    for (;;) {
      std::array<pollfd, 3U> waits{{
        {.fd = process.control_fd(), .events = POLLIN, .revents = 0},
        {.fd = process.pidfd(), .events = POLLIN, .revents = 0},
        {.fd = deadline.get(), .events = POLLIN, .revents = 0},
      }};
      int ready;
      do {
        ready = ::poll(waits.data(), waits.size(), -1);
      } while (ready < 0 && errno == EINTR);
      REQUIRE(ready > 0);
      INFO("quiet profile " << profile_ << ", stage " << deadline_stage << ", progress " << progress
                            << ", pressure entered " << pressure_entered_);
      if ((waits[2].revents & POLLIN) != 0) {
        if (!failure_context_requested) {
          failure_context_requested = true;
          REQUIRE(process.command_explore(ExploreCommand::ReportFrontendFailure));
          arm_acceptance_deadline(kWaylandFailureSettlementDeadline,
                                  "quiet frontend failure context");
          continue;
        }
        FAIL("quiet workflow deadline after progress " << progress << "; runtime output:\n"
                                                       << read_tail(runtime_log));
      }
      REQUIRE((waits[2].revents & POLLIN) == 0);
      REQUIRE((waits[1].revents & POLLIN) == 0);
      REQUIRE((waits[0].revents & POLLIN) != 0);
      const auto entered = process.receive_explore_event();
      REQUIRE(entered.has_value());
      if (entered->event == ExploreAcceptanceGate::ControlEvent::FrontendRestartPrepared) {
        REQUIRE(restart_preparing);
        REQUIRE(crashed_peer < 0);
        crashed_peer = process.segfault_peer();
        REQUIRE(crashed_peer > 0);
        pressure_entered_ = false;
        progress = 0U;
        arm_acceptance_deadline(kWaylandStartupDeadline, "Firefox SIGSEGV recovery");
      } else if (entered->event == ExploreAcceptanceGate::ControlEvent::InitialWait) {
        if (profile_ == "blocked")
          break;
        REQUIRE(process.command_explore(ExploreCommand::ReleaseAll));
      } else if (entered->event == ExploreAcceptanceGate::ControlEvent::HeldWait) {
        REQUIRE(process.command_explore(ExploreCommand::HeldRelease));
      } else if (entered->event == ExploreAcceptanceGate::ControlEvent::Frontend) {
        using Kind = controller::contracts::IntegrationControlKind;
        const auto kind = frontend_kind(*entered, scenario_sequence_);
        if (kind == Kind::Failed)
          FAIL("quiet integration failed after progress "
               << progress << ", failure receipt " << entered->compiled_index
               << ", frontend source line " << entered->staging_bytes
               << "\nfrontend error: " << process.frontend_failure() << "\nnative runtime output:\n"
               << read_tail(runtime_log));
        if (kind == Kind::PressureEntered) {
          REQUIRE_FALSE(pressure_entered_);
          pressure_entered_ = true;
        } else if (kind == Kind::Settled) {
          REQUIRE_FALSE(failure_context_requested);
          REQUIRE(pressure_entered_);
          if (profile_ == "recover" && crashed_peer < 0) {
            REQUIRE_FALSE(restart_preparing);
            restart_preparing = true;
            REQUIRE(process.command_explore(ExploreCommand::RestartFrontend));
            continue;
          }
          frontend_settled_ = true;
          break;
        } else if (kind == Kind::Progress) {
          REQUIRE(entered->compiled_index > progress);
          progress = entered->compiled_index;
          if (!failure_context_requested)
            arm_acceptance_deadline(
                controller::contracts::integration_progress_class(progress) == ProgressClass::work
                    ? kWaylandWorkDeadline
                    : kWaylandInteractionDeadline,
                "quiet typed workflow progress");
        } else {
          FAIL("invalid quiet integration control direction");
        }
      }
    }
    if (profile_ == "recover") {
      CHECK(process.retain_replacement_peer() != crashed_peer);
      const auto record_path = working / ".mmltk-data" / "firefox-crash.jsonl";
      REQUIRE(std::filesystem::file_size(record_path) < 410U * 1024U);
      const auto record = nlohmann::json::parse(test::read_text_file(record_path));
      CHECK(record.at("signal") == SIGSEGV);
      CHECK(record.at("process") == crashed_peer);
      CHECK(std::filesystem::path{record.at("executable").get<std::string>()}.filename() ==
            "firefox");
      CHECK(record.at("restart_selected") == true);
      CHECK(record.at("restart_attempt") == 0);
      CHECK(record.at("process_group_stop_errno") == 0);
      REQUIRE(record.contains("fault"));
      const auto& fault = record.at("fault");
      CHECK(fault.at("event") == "firefox.fault");
      CHECK(fault.at("process") == crashed_peer);
      CHECK(fault.at("signal") == SIGSEGV);
      CHECK(fault.at("signal_code") == SI_USER);
      CHECK(fault.at("sender_process") == ::getpid());
      CHECK(fault.at("thread").get<pid_t>() > 0);
      CHECK(fault.at("instruction_pointer").get<std::string>().starts_with("0x"));
      CHECK(fault.at("instruction_pointer") != "0x0");
      const auto ip = std::stoull(fault.at("instruction_pointer").get<std::string>(), nullptr, 16);
      const auto mapping = fault.at("instruction_mapping").get<std::string>();
      const auto split = mapping.find('-');
      REQUIRE(split != std::string::npos);
      CHECK(std::stoull(mapping.substr(0, split), nullptr, 16) <= ip);
      CHECK(ip < std::stoull(mapping.substr(split + 1), nullptr, 16));
      CHECK_FALSE(fault.contains("fault_address"));
      CHECK_FALSE(fault.at("memory_map").get<std::string>().empty());
      CHECK(fault.at("memory_map").get<std::string>().size() <= 64U * 1024U);
      CHECK(fault.at("memory_map_complete").is_boolean());
    }
    process.interrupt();
    arm_acceptance_deadline(kWaylandShutdownDeadline, "shutdown");
    const auto terminal = await_shutdown(process, deadline.get());
    INFO("quiet runtime output: " << read_tail(runtime_log));
    REQUIRE(terminal.has_value());
    CHECK(*terminal == 0);
    if (!logging) {
      CHECK_FALSE(std::filesystem::exists(diagnostics));
      CHECK_FALSE(std::filesystem::exists(firefox_log));
      CHECK_FALSE(std::filesystem::exists(artifact_sibling(diagnostics, "-application.log")));
      if (profile_ == "recover")
        CHECK(read_tail(runtime_log).find("SIGSEGV") != std::string::npos);
      else
        CHECK(std::filesystem::file_size(runtime_log) == 0U);
    }
    return;
  }
  using Producer = controller::PresentationSourceKind;
  WithheldSourceEvidence withheld =
      profile_ == "retained" && viewer_scenario.empty()
          ? WithheldSourceEvidence{{Producer::Explore, "explore.gallery.workspace"},
                                   {Producer::Explore, "explore.detail.workspace"},
                                   {Producer::Annotation, ""}}
          : WithheldSourceEvidence{};
  ObservedProgress observed_progress;
  const auto refresh_progress_deadline = [&] {
    if (!observed_progress.advance(browser))
      return false;
    const auto duration = browser.phase_progress_class == ProgressClass::work ? kWaylandWorkDeadline
                          : browser.phase_progress_class == ProgressClass::startup
                              ? kWaylandStartupDeadline
                              : kWaylandInteractionDeadline;
    arm_acceptance_deadline(duration, "integration phase " + browser.phase_progress_name);
    return true;
  };
  const auto report_artifacts = [&] {
    std::cerr << "\nnative diagnostics:\n"
              << read_tail(diagnostics) << "\nnative runtime log:\n"
              << read_tail(runtime_log) << "\nFirefox diagnostics:\n"
              << read_tail(firefox_log) << '\n';
  };
  const auto report_native_terminal = [&] {
    report_artifacts();
    std::cerr << std::flush;
    const int terminal = process.reap();
    std::cerr << "native host terminal status: " << process_status_text(terminal) << '\n'
              << std::flush;
  };
  bool exited_early = false;
  bool released_one_lane = false;
  bool released_remaining_lanes = false;
  const bool recover_before_reads = !probe_failure.empty() && probe_failure != "allocation";
  bool recovery_redraw_requested = false;
  bool released_held_read = false;
  bool held_read_waiting = false;
  bool visible_read_armed = false;
  std::optional<ExploreAcceptanceGate::ControlObservation> visible_read_held;
  bool visible_read_released = false;
  bool capacity_armed = false;
  bool capacity_available = false;
  std::optional<ExploreAcceptanceGate::ControlObservation> capacity_held;
  std::optional<std::string> supersession_held;
  bool supersession_released = false;
  std::uint64_t released_placeholder_generation = 0U;
  NativeAudit::FinalCursorGenerations final_generations;
  const auto command_explore = [&](const ExploreCommand command, const std::string_view stage) {
    if (!process.command_explore(command)) {
      std::cerr << "workspace-wayland: Explore control channel closed during " << stage;
      report_artifacts();
      std::cerr << std::flush;
      process.terminate();
      FAIL("workspace Wayland Explore control command failed");
    }
    std::cout << "workspace-wayland: " << stage << '\n' << std::flush;
  };
  const auto rendered_padding_exported = [&](const NativeAudit::PaddingOrientation orientation) {
    return std::ranges::any_of(native.rendered_probe_frames, [&](const auto& publication) {
      const auto slots = native.placeholder_slots.find(publication.first.first);
      return native.padding_orientations.contains(publication.first) &&
             native.padding_orientations.at(publication.first) == orientation &&
             native.aligned_rendered_probe(publication.first) &&
             slots != native.placeholder_slots.end() &&
             std::ranges::any_of(publication.second, [&](const auto frame_revision) {
               return browser.rendered_frame_for_slots(slots->second, frame_revision, 0U);
             });
    });
  };
  const auto seeded_augmentation_ready = [&] {
    return std::ranges::all_of(std::array{0U, 1U}, [&](const auto seed) {
      const auto browser_frame = browser.augmentation_frames.find(seed);
      if (browser_frame == browser.augmentation_frames.end())
        return false;
      const auto generation = native.augmentation_generation_for(seed, browser_frame->second);
      if (!generation)
        return false;
      const auto slots = native.placeholder_slots.find(*generation);
      return slots != native.placeholder_slots.end() &&
             browser.rendered_frame_for_slots(slots->second, browser_frame->second, 0U);
    });
  };
  const auto terminal_annotation_ready = [&] {
    return viewer_scenario != "terminal" ||
           (native.annotation_copied && native.annotation_opened && native.annotation_edited &&
            browser.annotation_ready && browser.annotation_tool && browser.annotation_pointer &&
            browser.terminal_evidence_settled());
  };
  const auto acceptance_blockers = [&] {
    std::vector<std::string> blockers;
    const auto add = [&blockers](const std::string_view owner, const std::string_view blocker) {
      if (!blocker.empty())
        blockers.emplace_back(std::string{owner} + ": " + std::string{blocker});
    };
    add("surface", surface_audit.failure);
    add("pixel", pixel_audit.failure);
    if (viewer_scenario.empty()) {
      add("native",
          native.readiness_blocker(final_generations, seeded_augmentation_ready(), pixel_fixture));
      add("browser", browser.readiness_blockers());
    } else {
      if (!native.presentation_ready || !native.explore_rendered)
        blockers.emplace_back("native: viewer product");
      if (!browser.viewer_complete || !browser.surface_draws.contains(browser.viewer_presentation))
        blockers.emplace_back("browser: completed viewer draw");
      if (!terminal_annotation_ready())
        blockers.emplace_back("native/browser: terminal Annotation lifecycle");
    }
    if (pixel_fixture) {
      if (!rendered_padding_exported(NativeAudit::PaddingOrientation::Vertical))
        blockers.emplace_back("rendered probe: vertical padding export");
      if (!rendered_padding_exported(NativeAudit::PaddingOrientation::Horizontal))
        blockers.emplace_back("rendered probe: horizontal padding export");
    }
    if (pixel_probes && !pixel_audit.raw_complete())
      blockers.emplace_back("pixel: physical 25-sample chain");
    if (pixel_probes && !pixel_audit.viewer_nonblack_complete())
      blockers.emplace_back("pixel: nonblack viewer");
    if (pixel_probes && viewer_scenario == "square" && !pixel_audit.retained_logical_content)
      blockers.emplace_back("pixel: retained logical content");
    if (pixel_probes && viewer_scenario == "square" && !pixel_audit.upscale_growth)
      blockers.emplace_back("pixel: four-times allocation growth");
    if (!pixel_audit.probe_failure_complete(probe_failure))
      blockers.emplace_back("pixel: injected probe-failure recovery");
    if (!frontend_settled_)
      blockers.emplace_back("frontend: typed scenario settlement");
    std::string surface_blocker;
    if (!surface_audit.evidence_settled(&surface_blocker))
      add("surface", surface_blocker);
    if (pending_reconstruction && !surface_audit.pending_supersession_completed())
      blockers.emplace_back("surface: completed pending-candidate handoff");
    if ((viewer_scenario.empty() || viewer_scenario == "copy" || viewer_scenario == "semantics") &&
        !pixel_audit.continuity_complete(viewer_scenario.empty()))
      blockers.emplace_back("pixel: copy and semantic continuity");
    if (pixel_fixture && !pixel_audit.composition_complete())
      blockers.emplace_back("pixel: atlas fixture composition");
    return blockers;
  };
  const auto blocker_summary = [&] {
    const auto blockers = acceptance_blockers();
    std::string summary;
    for (const auto& blocker : blockers) {
      if (!summary.empty())
        summary.append("; ");
      summary.append(blocker);
    }
    return summary;
  };
  const auto record_acceptance_state = [&](const std::string_view event, const bool terminal) {
    if (!logging)
      return;
    append_acceptance_record(acceptance_log,
                             {{"event", event},
                              {"terminal", terminal},
                              {"termination", termination_label(termination)},
                              {"deadline_stage", deadline_stage},
                              {"deadline_seconds", deadline_duration.count()},
                              {"work_progress_revision", browser.work_progress_revision},
                              {"blockers", acceptance_blockers()},
                              {"final_material_generation", final_generations.material},
                              {"final_cursor_generation", final_generations.cursor},
                              {"browser_final_generation", browser.final_cursor_generation},
                              {"browser_final_frame_revision", browser.final_cursor_frame_revision},
                              {"browser_final_slot_count", browser.final_cursor_slot_count},
                              {"held_generation", native.held_generation},
                              {"held_slot", native.held_slot},
                              {"held_compiled_index", native.held_compiled_index},
                              {"held_staging_bytes", native.held_capacity}});
  };
  const auto fail_readiness = [&](std::string_view reason) {
    const auto summary = blocker_summary();
    std::cerr << "workspace-wayland failed during " << deadline_stage << ": " << reason
              << "\nnative failure: " << native.failure_blocker()
              << "\nbrowser failure: " << browser.failure_blocker()
              << "\nacceptance blockers: " << summary;
    record_acceptance_state("acceptance.readiness.blocked", true);
    report_artifacts();
    if (const auto terminal = process.reap_if_exited())
      std::cerr << "native host terminal status: " << process_status_text(*terminal) << '\n';
    else
      process.terminate();
    FAIL(reason << " during " << deadline_stage << " (" << summary << ")");
  };
  bool readiness_reached = false;
  bool phase_expired = false;
  for (;;) {
    ConsumeRecords();
    if (native.active_peer() && browser.phase_progress_revision)
      withheld.Start(process, working.path(), profile_ == "retained" && process.prefers_copy());
    if (refresh_progress_deadline())
      phase_expired = false;
    if (browser_failed_ || !surface_audit.failure.empty() || !pixel_audit.failure.empty())
      fail_readiness("terminal browser or presentation failure");
    if (viewer_scenario.empty() && browser.terminal_evidence_settled() && !browser.product_ready())
      fail_readiness("browser completed with missing scenario evidence");
    if (frontend_settled_ && !viewer_scenario.empty() && browser.viewer_complete &&
        browser.surface_draws.contains(browser.viewer_presentation) && native.presentation_ready &&
        native.explore_rendered && surface_audit.failure.empty() && pixel_audit.failure.empty() &&
        (!pixel_probes || (pixel_audit.raw_complete() && pixel_audit.viewer_nonblack_complete())) &&
        pixel_audit.probe_failure_complete(probe_failure) && surface_audit.evidence_settled() &&
        terminal_annotation_ready() && (!pixel_fixture || pixel_audit.composition_complete()) &&
        ((viewer_scenario != "copy" && viewer_scenario != "semantics") ||
         pixel_audit.continuity_complete(false)) &&
        (!pending_reconstruction || surface_audit.pending_supersession_completed()) &&
        (viewer_scenario != "square" || !pixel_probes ||
         (pixel_audit.retained_logical_content && pixel_audit.upscale_growth))) {
      readiness_reached = true;
      break;
    }
    if (const auto* slots = browser.final_cursor_slots()) {
      if (const auto identified = native.final_generations_for(
              *slots, browser.final_cursor_generation, browser.final_cursor_frame_revision))
        final_generations = *identified;
    }
    const auto recovery = pixel_audit.probe_failure_evidence(probe_failure);
    if (supersession_held && !supersession_released &&
        surface_audit.pending_fallback(*supersession_held)) {
      command_explore(ExploreCommand::ReleasePendingSupersession,
                      "released pending arena after the exact retained fallback draw settled");
      supersession_released = true;
    }
    if (recover_before_reads && !recovery_redraw_requested && recovery.forwarded) {
      command_explore(ExploreCommand::Redraw, "requested exact-content probe recovery");
      recovery_redraw_requested = true;
    }
    const bool reads_releasable = !recover_before_reads ||
                                  pixel_audit.copy_probe_omission_proven() ||
                                  (recovery_redraw_requested && recovery.complete());
    if (reads_releasable && !released_one_lane && browser.explore_ready) {
      const auto rendered_placeholder =
          std::ranges::find_if(native.placeholder_slots, [this](const auto& placeholder) {
            const auto cardinality = native.placeholder_cardinalities.find(placeholder.first);
            return cardinality != native.placeholder_cardinalities.end() &&
                   cardinality->second == placeholder.second.size() &&
                   !placeholder.second.empty() &&
                   browser.rendered_frame_for_slots(placeholder.second, 0U, 0U);
          });
      if (rendered_placeholder != native.placeholder_slots.end()) {
        command_explore(ExploreCommand::InitialRelease, "released one Explore lane");
        released_placeholder_generation = rendered_placeholder->first;
        released_one_lane = true;
      }
    }
    if (reads_releasable && !released_remaining_lanes && native.acceptance_first_patch_exact) {
      command_explore(ExploreCommand::ReleaseAll, "released remaining Explore lanes");
      if (released_placeholder_generation == 0U)
        released_placeholder_generation = native.partial_generation;
      // A ready prefetch can satisfy the partial-patch evidence before
      // the first placeholder is drawn. Releasing all also releases one.
      released_one_lane = true;
      released_remaining_lanes = true;
    }
    if (reads_releasable && released_one_lane && !released_remaining_lanes &&
        !native.acceptance_first_patch_exact &&
        native.explore_generation > released_placeholder_generation &&
        native.placeholder_cardinalities.contains(native.explore_generation)) {
      command_explore(ExploreCommand::InitialRelease,
                      "reissued one Explore lane for superseding generation");
      released_placeholder_generation = native.explore_generation;
    }
    if (!released_held_read && !viewer_scenario.empty() &&
        (native.acceptance_held_read || held_read_waiting)) {
      command_explore(ExploreCommand::HeldRelease, "released held Explore read");
      released_held_read = true;
    }
    if (viewer_scenario.empty() && native.acceptance_held_stale)
      released_held_read = true;
    const bool rendered_probe_exported =
        !pixel_fixture || (rendered_padding_exported(NativeAudit::PaddingOrientation::Vertical) &&
                           rendered_padding_exported(NativeAudit::PaddingOrientation::Horizontal));
    const bool expected_window_close =
        termination == TerminationMode::WindowClose &&
        native.product_completed(final_generations, seeded_augmentation_ready(), pixel_fixture) &&
        !native.active_peer();
    if (native.failed_before_termination() && !expected_window_close)
      fail_readiness("terminal native failure");
    if (frontend_settled_ &&
        (native.product_ready(final_generations, seeded_augmentation_ready(), pixel_fixture) ||
         expected_window_close) &&
        browser.product_ready() && rendered_probe_exported &&
        (!pixel_probes || (pixel_audit.raw_complete() && pixel_audit.viewer_nonblack_complete())) &&
        pixel_audit.probe_failure_complete(probe_failure) && surface_audit.evidence_settled() &&
        (!pixel_fixture || pixel_audit.composition_complete()) &&
        pixel_audit.continuity_complete(true) &&
        (!pending_reconstruction || surface_audit.pending_supersession_completed())) {
      readiness_reached = true;
      break;
    }
    if (phase_expired) {
      std::cerr << "workspace-wayland made no progress within " << deadline_duration.count()
                << " seconds"
                << "\nstalled stage: " << deadline_stage
                << "\ntermination: " << termination_label(termination)
                << "\nacceptance blockers: " << blocker_summary();
      record_acceptance_state("acceptance.readiness.stalled", true);
      report_artifacts();
      std::cerr << std::flush;
      process.terminate();
      FAIL("workspace Wayland acceptance phase exceeded its progress deadline");
    }
    std::array<pollfd, 6U> descriptors;
    const int ready = PollEvents(descriptors);
    if (ready < 0) {
      std::cerr << "workspace-wayland failed to poll product evidence: " << std::strerror(errno);
      record_acceptance_state("acceptance.poll.failed", true);
      report_artifacts();
      std::cerr << std::flush;
      process.terminate();
      FAIL("workspace Wayland evidence poll failed");
    }
    if ((descriptors[3].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      static_cast<void>(consume_timerfd(deadline.get()));
      phase_expired = true;
    }
    if ((descriptors[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
      notifications.consume();
    if ((descriptors[2].revents & POLLIN) != 0) {
      const auto event = process.receive_explore_event();
      if (!event) {
        // A successful child teardown can close the sequenced-packet
        // control peer before its pidfd becomes readable. Let the
        // process/readiness path judge that terminal transition.
        if (process.explore_control_closed())
          continue;
        record_acceptance_state("acceptance.control.failed", true);
        process.terminate();
        FAIL("workspace Wayland Explore control event was invalid");
      }
      if (event->event == ExploreAcceptanceGate::ControlEvent::PendingSupersessionHeld) {
        REQUIRE(pending_reconstruction);
        REQUIRE_FALSE(supersession_held.has_value());
        REQUIRE((event->source_high != 0U || event->source_low != 0U));
        supersession_held = SurfaceAudit::identity(event->source_high, event->source_low);
        continue;
      }
      if (event->event == ExploreAcceptanceGate::ControlEvent::VisibleReadHeld) {
        REQUIRE(visible_read_armed);
        REQUIRE_FALSE(visible_read_held.has_value());
        visible_read_held = *event;
        if (logging)
          append_acceptance_record(acceptance_log, {{"event", "acceptance.visible_read.held"},
                                                    {"generation", event->generation},
                                                    {"compiled_index", event->compiled_index}});
        continue;
      }
      if (event->event == ExploreAcceptanceGate::ControlEvent::NativeCompletionHeld ||
          event->event == ExploreAcceptanceGate::ControlEvent::NativeCapacityAvailable) {
        REQUIRE(capacity_armed);
        REQUIRE((event->source_high != 0U || event->source_low != 0U));
        REQUIRE(event->transfer != 0U);
        REQUIRE(event->publication != 0U);
        if (logging)
          append_acceptance_record(
              acceptance_log,
              {{"event", event->event == ExploreAcceptanceGate::ControlEvent::NativeCompletionHeld
                             ? "acceptance.native_completion.held"
                             : "acceptance.native_capacity.available"},
               {"workspace_source_high", event->source_high},
               {"workspace_source_low", event->source_low},
               {"transfer_sequence", event->transfer},
               {"presentation_revision", event->publication}});
        if (event->event == ExploreAcceptanceGate::ControlEvent::NativeCompletionHeld) {
          REQUIRE_FALSE(capacity_held.has_value());
          capacity_held = *event;
        } else {
          REQUIRE(capacity_held.has_value());
          REQUIRE_FALSE(capacity_available);
          REQUIRE(event->source_high == capacity_held->source_high);
          REQUIRE(event->source_low == capacity_held->source_low);
          REQUIRE(event->transfer == capacity_held->transfer);
          REQUIRE(event->publication == capacity_held->publication);
          capacity_available = true;
          command_explore(ExploreCommand::ReleaseNativeCompletion,
                          "process held native completion after exact Available receipt");
        }
        continue;
      }
      if (event->event == ExploreAcceptanceGate::ControlEvent::Frontend) {
        using Kind = controller::contracts::IntegrationControlKind;
        const auto kind = frontend_kind(*event, scenario_sequence_);
        if (kind == Kind::VisibleReadArmRequested) {
          REQUIRE_FALSE(visible_read_armed);
          visible_read_armed = true;
          command_explore(ExploreCommand::ArmVisibleRead,
                          "arm the exact visible compiled-image read");
        } else if (kind == Kind::VisibleReadReleaseRequested) {
          REQUIRE(visible_read_held.has_value());
          REQUIRE_FALSE(visible_read_released);
          visible_read_released = true;
          command_explore(ExploreCommand::ReleaseVisibleRead,
                          "release visible miss after pending hover, selection and gallery return");
        } else if (kind == Kind::CapacityArmRequested) {
          REQUIRE_FALSE(capacity_armed);
          capacity_armed = true;
          command_explore(
              ExploreCommand::ArmNativeCompletion,
              "arm native release-completion hold after both sample slots are occupied");
        } else if (kind == Kind::Settled) {
          REQUIRE_FALSE(frontend_settled_);
          frontend_settled_ = true;
        } else if (kind == Kind::Failed) {
          ConsumeRecords();
          fail_readiness("typed frontend failure");
        } else {
          REQUIRE(kind == Kind::Progress);
        }
        continue;
      }
      if (event->event == ExploreAcceptanceGate::ControlEvent::HeldWait)
        held_read_waiting = true;
      native.RecordHeldControlObservation(*event);
      if (logging) {
        using Event = ExploreAcceptanceGate::ControlEvent;
        const auto control_event =
            !held_control_event(event->event)    ? "acceptance.control.initial_wait"
            : event->event == Event::HeldWait    ? "acceptance.control.held_wait"
            : event->event == Event::HeldProceed ? "acceptance.control.held_proceed"
                                                 : "acceptance.control.held_stale";
        append_acceptance_record(acceptance_log, {{"event", control_event},
                                                  {"sequence", event->generation},
                                                  {"value", event->slot},
                                                  {"detail", event->compiled_index},
                                                  {"staging_bytes", event->staging_bytes}});
      }
      if (native.causal_inconsistent) {
        record_acceptance_state("acceptance.control.failed", true);
        process.terminate();
        FAIL("workspace Wayland Explore control event had inconsistent identity");
      }
    }
    if ((descriptors[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      ConsumeRecords();
      const bool terminal_window_close =
          termination == TerminationMode::WindowClose &&
          native.product_completed(final_generations, seeded_augmentation_ready(), pixel_fixture) &&
          !native.active_peer();
      exited_early =
          !((native.product_ready(final_generations, seeded_augmentation_ready(), pixel_fixture) ||
             terminal_window_close) &&
            browser.product_ready());
      if (exited_early) {
        std::cerr << "workspace-wayland child exited before readiness";
        record_acceptance_state("acceptance.readiness.blocked", true);
        report_native_terminal();
      }
      break;
    }
  }
  bool peer_killed = false;
  if (readiness_reached)
    record_acceptance_state("acceptance.readiness.completed", false);
  REQUIRE(readiness_reached);
  REQUIRE(frontend_settled_);
  REQUIRE_FALSE(browser_failed_);
  withheld.Finish(process, working.path(), surface_audit, acceptance_log, pixel_probes,
                  last && profile_ == "retained" && process.prefers_copy(),
                  [&] { ConsumeRecords(); });
  if (last) {
    if (termination == TerminationMode::SignalInterrupt)
      process.interrupt();
    else if (termination == TerminationMode::AbruptPeerLoss)
      peer_killed = process.kill_peer(native.firefox_pid);
    else
      REQUIRE(process.command_explore(ExploreCommand::Advance));
    arm_acceptance_deadline(kWaylandShutdownDeadline, "shutdown");
  }
  const auto terminal_result = !last              ? std::optional<int>{0}
                               : process.active() ? await_shutdown(process, deadline.get())
                                                  : std::optional<int>{process.status()};
  if (!terminal_result) {
    ConsumeRecords();
    std::cerr << "workspace-wayland shutdown made no progress within " << deadline_duration.count()
              << " seconds"
              << "\ntermination: " << termination_label(termination)
              << "\nacceptance blockers: " << blocker_summary();
    record_acceptance_state("acceptance.shutdown.stalled", true);
    report_artifacts();
    std::cerr << std::flush;
    process.terminate();
    FAIL("workspace Wayland acceptance exceeded its configured deadline during shutdown");
  }
  const int terminal = *terminal_result;
  // Keep the settled prefix fixed through scenario checks and rollover.
  // Later records remain in the retained cursors for the next scenario.
  if (last) {
    ConsumeRecords(true);
    native_cursor.finish();
  }
  const std::string native_text = read_tail(diagnostics);
  const std::string browser_text = read_tail(firefox_log);
  INFO("termination: " << termination_label(termination));
  INFO("native diagnostics: " << native_text);
  INFO("native runtime log: " << read_tail(runtime_log));
  INFO("Firefox diagnostics: " << browser_text);
  INFO("native readiness blocker: " << native.readiness_blocker(
           final_generations, seeded_augmentation_ready(), pixel_fixture));
  INFO("browser readiness blockers: " << browser.readiness_blockers());
  INFO("browser failure: " << browser.failure_blocker());
  INFO("atlas draw first failure: " << browser.atlas_draws.failure.record().dump());
  INFO("owned atlas first failure: " << browser.owned_atlas_failure.record().dump());
  CHECK_FALSE(browser_failed_);
  CHECK(display_adapter_seen_);
  CHECK_FALSE(browser.failed_before_termination());
  REQUIRE(terminal >= 0);
  CHECK(native.peer_open_count > 0U);
  if (last) {
    CHECK(native.peer_close_count == native.peer_open_count);
    if (termination == TerminationMode::SignalInterrupt)
      CHECK(native.peer_closed_after_shutdown);
    INFO("surface identity join: " << surface_audit.joined_failure());
    CHECK(surface_audit.joined_failure().empty());
    CHECK(native.shutdown_requested);
    CHECK(native.firefox_terminal);
    CHECK(native.shutdown_complete);
    CHECK_FALSE(native.shutdown_incomplete);
    CHECK_FALSE(native.worker_failed);
    if (termination == TerminationMode::AbruptPeerLoss) {
      CHECK(peer_killed);
      REQUIRE(WIFEXITED(terminal));
      CHECK(WEXITSTATUS(terminal) != 0);
    } else {
      CHECK(terminal == 0);
    }
  }
  INFO("pixel boundary evidence: " << pixel_audit.failure);
  CHECK(pixel_audit.failure.empty());
  CHECK(pixel_audit.probe_failure_complete(probe_failure));
  if (pixel_probes) {
    CHECK(pixel_audit.raw_complete());
    CHECK((pixel_audit.direct_joined != 0U ||
           std::ranges::all_of(pixel_audit.joined, [](const auto count) { return count != 0U; })));
    CHECK(pixel_audit.canvas_seen);
    CHECK(pixel_audit.viewer_nonblack_complete());
  } else {
    CHECK(pixel_audit.samples.empty());
    CHECK_FALSE(pixel_audit.canvas_seen);
  }
  if (pixel_fixture)
    CHECK(pixel_audit.composition_complete());
  if (pixel_probes && viewer_scenario == "square") {
    CHECK(pixel_audit.retained_logical_content);
    CHECK(pixel_audit.upscale_growth);
  }
  if (viewer_scenario == "copy" || viewer_scenario == "semantics" || viewer_scenario.empty())
    CHECK(pixel_audit.continuity_complete(viewer_scenario.empty()));
  CHECK_FALSE(browser.owned_atlas_interrupted);
  CHECK(browser.initial_atlas_complete);
  if (viewer_scenario == "terminal") {
    CHECK(terminal_annotation_ready());
    CHECK(browser.bounds_valid);
    CHECK_FALSE(native.failed_before_termination());
    CHECK(browser.presentation_receipt != 0U);
    CHECK(browser.surface_draws.contains(browser.presentation_receipt));
    CHECK(browser.surface_redraws.contains(browser.presentation_receipt));
  }
  if (pending_reconstruction) {
    CHECK(surface_audit.pending_supersession_completed());
    for (const auto& [id, surface] : surface_audit.surfaces)
      if (surface.candidate_withdrawn && surface.reconstruction)
        CHECK(browser.renderer_reconstructions[id] == 1U);
  }
  if (viewer_scenario.empty() || (profile_ == "dpi" && viewer_scenario == "copy" && !dark)) {
    CHECK(browser.dataset_presentation_complete());
    CHECK(browser.dataset_drag_edit);
    CHECK(browser.dataset_offscreen_release);
  }
  if (!viewer_scenario.empty()) {
    if (last && termination != TerminationMode::AbruptPeerLoss)
      CHECK(terminal == 0);
    CHECK(browser.viewer_complete);
    if (viewer_scenario == "sparse")
      CHECK(browser.explore_integer_controls.size() == 2U);
    if (viewer_scenario == "rapid") {
      CHECK(browser.gallery_no_input_complete);
      CHECK(browser.owned_atlas_seen);
      CHECK(browser.atlas_draws.valid);
      CHECK((browser.atlas_draws.stages == std::set<std::string>{"fractional", "row1", "row2",
                                                                 "row10", "row9", "end",
                                                                 "restored"}));
      CHECK(browser.atlas_draws.drawn_rows.contains(1U));
      CHECK(browser.atlas_draws.drawn_rows.contains(2U));
      CHECK(browser.atlas_draws.drawn_rows.contains(10U));
      CHECK(browser.atlas_draws.grid_round_trip);
      CHECK(browser.atlas_geometry_valid);
      CHECK_FALSE(browser.atlas_scaled_frames.empty());
      CHECK(browser.atlas_native_capacity);
      CHECK(browser.atlas_draws.return_round_trip);
      CHECK(browser.atlas_draws.resize_stages.size() == 3U);
      CHECK((browser.detail_resize_measurements == std::set<std::uint64_t>{0U, 1U, 2U, 3U}));
      CHECK((browser.measured_resize_returns ==
             std::set<std::string>{"landscape", "portrait-return", "landscape-return"}));
      if (profile_ == "retained") {
        REQUIRE(visible_read_held.has_value());
        REQUIRE(visible_read_released);
        REQUIRE(browser.pending_hover_index == visible_read_held->compiled_index);
        REQUIRE_FALSE(browser.shared_explore_motion.empty());
        REQUIRE(browser.pending_selection_index == visible_read_held->compiled_index);
        REQUIRE(browser.pending_read_generation == visible_read_held->generation);
        REQUIRE(browser.atlas_draws.away_return);
        REQUIRE(native.admission_seen);
        REQUIRE(native.admission_priority_valid);
        REQUIRE(native.cached_first_valid);
        std::array<bool, 2U> cached_scroll_pixels{};
        for (const auto& [generation, cached] : native.initial_cache) {
          if (cached.slots.empty() || cached.restored_ordinal == 0U)
            continue;
          const auto frames = native.published_frames.find(generation);
          if (frames == native.published_frames.end() || frames->second.empty())
            continue;
          const auto first_frame = frames->second.front().second;
          for (const auto& [sample, acquisition] : browser.atlas_draws.acquisitions) {
            if (scalar(acquisition, "frame_revision") != first_frame)
              continue;
            const auto pixels = browser.atlas_draws.ready_cell_samples.find(sample);
            if (pixels == browser.atlas_draws.ready_cell_samples.end())
              continue;
            const auto& slots = native.placeholder_slots.at(generation);
            if (std::ranges::any_of(cached.slots, [&](auto slot) {
                  const auto image = slots.find(slot);
                  return image != slots.end() && pixels->second.contains(image->second);
                }))
              cached_scroll_pixels[cached.forward ? 0U : 1U] = true;
          }
        }
        CHECK(cached_scroll_pixels[0U]);
        CHECK(cached_scroll_pixels[1U]);
        REQUIRE(native.admitted_reads.contains(
            {visible_read_held->generation, visible_read_held->compiled_index}));
        REQUIRE(browser.atlas_draws.held_stages.size() == 6U);
        for (const auto& [stage, draw] : browser.atlas_draws.held_stages) {
          CAPTURE(stage);
          const auto& indices = draw["visible_indices"];
          const auto held =
              std::ranges::find(indices, nlohmann::json(visible_read_held->compiled_index));
          REQUIRE(held != indices.end());
          const auto slot = static_cast<std::size_t>(held - indices.begin());
          REQUIRE(slot < draw["ready_slots"].size());
          CHECK(draw["ready_slots"][slot] == (stage == "held-complete"));
          if (stage == "held-visible")
            CHECK(browser.held_placeholder_motion(visible_read_held->compiled_index,
                                                  visible_read_held->generation));
        }
        REQUIRE(capacity_held.has_value());
        REQUIRE(capacity_available);
        const auto source =
            SurfaceAudit::identity(capacity_held->source_high, capacity_held->source_low);
        bool exact_retry = false;
        for (const auto& [arena, state] : surface_audit.surfaces) {
          const auto copied = state.receipts.find(browser.capacity_retry_publication);
          if (copied == state.receipts.end())
            continue;
          const auto first =
              state.transfers.find({capacity_held->publication, capacity_held->transfer});
          const auto retry =
              state.transfers.find({browser.capacity_retry_publication, copied->second.transfer});
          exact_retry = copied->second.stage == 3U && !copied->second.release_only &&
                        first != state.transfers.end() && retry != state.transfers.end() &&
                        first->second.read.source == source && first->second.releasing &&
                        first->second.released && retry->second.releasing &&
                        retry->second.released &&
                        browser.capacity_retry_publication >= capacity_held->publication &&
                        browser.capacity_retry_frame == copied->second.frame;
          if (exact_retry)
            break;
        }
        CHECK(exact_retry);
        if (logging) {
          std::uint64_t workspace_bytes = 0U, workspaces = 0U, arenas = 0U, copies = 0U,
                        direct_reads = 0U, offers = 0U;
          std::uint64_t release_only_reads = 0U;
          std::uint64_t encodings = 0U, settlements = 0U, abandonments = 0U, reader_releases = 0U;
          for (const auto& [id, allocation] : surface_audit.sources) {
            if (!allocation.native.retired()) {
              ++workspaces;
              workspace_bytes += allocation.bytes;
            }
          }
          for (const auto& [id, allocation] : surface_audit.surfaces) {
            if (allocation.created != 0U && allocation.retired == 0U &&
                allocation.source_textures.empty())
              ++arenas;
            for (const auto& [_, receipt] : allocation.receipts) {
              if (receipt.stage != 3U)
                continue;
              if (receipt.release_only)
                ++release_only_reads;
              else if (receipt.direct_sampling)
                ++direct_reads;
              else
                ++copies;
            }
            offers += std::ranges::count_if(allocation.transfers, [](const auto& transfer) {
              return !transfer.second.releasing;
            });
            for (const auto& [publication, custody] : allocation.custody) {
              encodings += custody.encoded;
              settlements += custody.settled;
              abandonments += custody.abandoned;
              reader_releases += custody.released;
            }
          }
          append_acceptance_record(acceptance_log,
                                   {{"event", "acceptance.physical_inventory"},
                                    {"live_workspaces", workspaces},
                                    {"workspace_bytes", workspace_bytes},
                                    {"live_sample_arenas", arenas},
                                    {"live_sample_slots", arenas * 2U},
                                    {"completed_browser_copies", copies},
                                    {"settled_direct_reads", direct_reads},
                                    {"settled_release_only_reads", release_only_reads},
                                    {"unacquired_offers", offers},
                                    {"encoded_draws", encodings},
                                    {"settled_draws", settlements},
                                    {"abandoned_draws", abandonments},
                                    {"final_reader_releases", reader_releases},
                                    {"explore_peak_pinned_bytes", native.explore_max_pinned}});
        }
      }
      CHECK((browser.atlas_notices ==
             std::set<std::string>{"explore.gallery.capacity", "explore.gallery.empty"}));
      CHECK(browser.atlas_draws.empty_draw_submitted(surface_audit));
      CHECK((browser.atlas_window_draws == std::set<std::string>{"fullscreen", "restored"}));
      CHECK(browser.atlas_themes.contains(dark ? "dark" : "light"));
      CHECK(browser.atlas_device_scales.contains(high_dpi ? 1.5 : 1.0));
      CHECK((browser.atlas_visibility_modes == std::set<std::uint64_t>{0, 1, 2, 3, 4, 5, 6, 7}));
      CHECK((browser.atlas_scroll_stages == std::set<std::string>{"fractional", "row1", "row2",
                                                                  "row10", "row9", "end",
                                                                  "restored"}));
    }
    CHECK(browser.detail_fit);
    CHECK(browser.surface_draws.contains(browser.viewer_presentation));
    CHECK(native.explore_rendered);
    CHECK(native.presentation_ready);
    if (last)
      CHECK(native.shutdown_complete);
    CHECK_FALSE(native.worker_failed);
    if (viewer_scenario == "semantics") {
      CHECK(browser.workflow_keyboard.contains("explore.detail.fit"));
      CHECK((browser.viewer_overlay_modes ==
             std::set<std::uint64_t>{0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U}));
      CHECK_FALSE(browser.viewer_label_colors.empty());
      CHECK(browser.viewer_class_colors);
      CHECK(browser.viewer_labels_without_boxes);
      for (const auto kind : {1U, 5U}) {
        CHECK(std::ranges::any_of(browser.viewer_label_products, [&](const auto& product) {
          return product.first == kind && browser.surface_draws.contains(product.second);
        }));
      }
    }
    if (viewer_scenario == "copy") {
      CHECK(browser.upscale_completed_pixels.size() == 3U);
      CHECK(browser.upscale_same_method.size() == 3U);
      CHECK((browser.annotation_shapes == std::set<std::string>{"Point", "Spline", "Skeleton"}));
      CHECK(browser.annotation_pixels_valid);
      CHECK(browser.annotation_layout_valid);
      CHECK((browser.annotation_layouts == std::set<std::string>{"narrow", "wide"}));
      for (const auto layout : {"wide", "narrow"}) {
        const auto found = browser.annotation_reachable.find(layout);
        REQUIRE(found != browser.annotation_reachable.end());
        const auto& controls = found->second;
        for (const auto control :
             {"annotation.save", "annotation.timeline", "annotation.stop",
              "annotation.objects.list", "annotation.classes.list", "annotation.properties.apply"})
          CHECK(controls.contains(control));
        // The source imports one object and six classes. Setup creates
        // three shapes and 32 disabled duplicates/classes. Each full
        // product pass adds four further objects.
        const std::uint64_t objects = std::string_view{layout} == "wide" ? 36U : 40U;
        const std::uint64_t classes = 38U;
        const auto tails = browser.annotation_tails.find(layout);
        REQUIRE(tails != browser.annotation_tails.end());
        const std::map<std::string, std::uint64_t> expected{
          {"annotation.object." + std::to_string(objects - 1U), objects},
          {"annotation.class." + std::to_string(classes - 1U), classes},
        };
        CHECK(tails->second == expected);
        for (const auto& [control, count] : expected) {
          static_cast<void>(count);
          CHECK(controls.contains(control));
        }
      }
      CHECK((browser.annotation_capabilities == std::set<std::string>{"enabled", "disabled"}));
      CHECK(browser.annotation_swatches == 2U);
      CHECK(browser.annotation_previews == 2U);
      CHECK_FALSE(browser.annotation_pixel_frames.empty());
      for (const auto& [source, presentation] : browser.annotation_pixel_frames) {
        CHECK(source != 0U);
        CHECK(browser.surface_draws.contains(presentation));
      }
      for (const auto operation :
           {"color-sample", "mask-fill", "move-Mask", "resize-mask", "paint-mask", "erase-mask",
            "move-Point", "move-Spline", "move-Skeleton", "spline-handle", "singleton-spline",
            "reclassify", "undo-class", "redo-class", "cancel-preview", "create-Box",
            "create-Point", "create-Skeleton"})
        CHECK(browser.annotation_product_operations[operation] >= 2U);
      for (const auto tool :
           mmltk::frameworks::reflection::enum_entries<controller::contracts::AnnotationTool>())
        CHECK(browser.annotation_product_operations["tool-" + std::string{tool.name}] >= 2U);
      for (const auto operation : mmltk::frameworks::reflection::enum_entries<
               controller::contracts::AnnotationMaskCleanup>())
        CHECK(browser.annotation_product_operations["cleanup-" + std::string{operation.name}] >=
              2U);
      CHECK((browser.viewer_import_edits ==
             std::set<std::string>{"box-move-undo-redo", "box-resize-undo-redo",
                                   "mask-paint-undo-redo", "mask-erase-undo-redo",
                                   "class-undo-redo"}));
      const auto saved_path = compiled_directory / "viewer-annotations.cbor";
      REQUIRE(std::filesystem::is_regular_file(saved_path));
      const auto saved_bytes = read_from(saved_path, 0U);
      const auto saved =
          mmltk::frameworks::serialization::decode<controller::contracts::AnnotationUiState>(
              {.first = std::as_bytes(std::span{saved_bytes})},
              {.max_bytes = controller::contracts::kAnnotationUiStateByteBudget,
               .max_items = controller::contracts::kAnnotationUiStateByteBudget});
      REQUIRE(saved.has_value());
      CHECK(saved->valid());
      CHECK(saved->scene.objects.size() == 44U);
      CHECK(saved->scene.categories.size() == 38U);
      CHECK(std::ranges::count_if(saved->scene.objects,
                                  [](const auto& object) { return !object.enabled; }) == 32);
      CHECK(saved->scene.palette ==
            controller::annotation_class_palette(saved->scene.categories.size()));
      for (const auto shape :
           mmltk::frameworks::reflection::enum_entries<controller::contracts::AnnotationShape>())
        CHECK(std::ranges::any_of(saved->scene.objects, [&](const auto& object) {
          return object.enabled && object.shape == shape.value;
        }));
      CHECK(std::ranges::any_of(saved->scene.objects, [](const auto& object) {
        return object.shape == controller::contracts::AnnotationShape::Spline &&
               object.spline_knots.size() == 1U;
      }));
      for (const auto& object : saved->scene.objects)
        for (const auto& run : object.mask.runs) {
          CHECK(run.first >= object.box.first.x);
          CHECK(static_cast<float>(run.last) + 1.0F <= object.box.second.x);
          CHECK(run.row >= object.box.first.y);
          CHECK(static_cast<float>(run.row) + 1.0F <= object.box.second.y);
        }
    }
    if (!last)
      AdvanceScenario();
    return;
  }
  CHECK_FALSE(exited_early);
  CHECK(native.product_completed(final_generations, seeded_augmentation_ready(), pixel_fixture));
  CHECK(browser.product_ready());
  REQUIRE(final_generations.material != 0U);
  REQUIRE(final_generations.cursor != 0U);
  REQUIRE(released_placeholder_generation != 0U);
  const auto released_placeholder = native.placeholder_slots.find(released_placeholder_generation);
  REQUIRE(released_placeholder != native.placeholder_slots.end());
  CHECK(browser.rendered_frame_for_slots(released_placeholder->second, 0U, 0U));
  const auto* final_cursor_slots = browser.final_cursor_slots();
  REQUIRE(final_cursor_slots != nullptr);
  const auto identified_final_generations = native.final_generations_for(
      *final_cursor_slots, browser.final_cursor_generation, browser.final_cursor_frame_revision);
  REQUIRE(identified_final_generations.has_value());
  CHECK(identified_final_generations->material == final_generations.material);
  CHECK(identified_final_generations->cursor == final_generations.cursor);
  const auto* pointer_slots = browser.pointer_slots();
  REQUIRE(pointer_slots != nullptr);
  const auto pointer_generation = native.generation_for(*pointer_slots);
  REQUIRE(pointer_generation.has_value());
  CHECK(browser.rendered_frame_for_slots(*pointer_slots, browser.pointer_frame_revision, 0U));
  if (pixel_fixture) {
    CHECK(rendered_padding_exported(NativeAudit::PaddingOrientation::Vertical));
    CHECK(rendered_padding_exported(NativeAudit::PaddingOrientation::Horizontal));
  }
  CHECK(browser.compiled_images == static_cast<std::uint64_t>(fixture.num_images));
  CHECK(browser.compiled_width == static_cast<std::uint64_t>(kCompiledResolution));
  CHECK(browser.compiled_height == static_cast<std::uint64_t>(kCompiledResolution));
  CHECK(browser.presentation_receipt != 0U);
  CHECK(native.presentation_timeline != 0U);
  if (last) {
    CHECK(native.shutdown_requested);
    CHECK(native.firefox_terminal);
    CHECK(native.shutdown_complete);
  }
  CHECK_FALSE(native.shutdown_incomplete);
  CHECK_FALSE(native.worker_failed);
  CHECK_FALSE(native.invalid_message);
  CHECK_FALSE(native.peer_replaced);
  CHECK(native.peer_open_count >= 2U);
  CHECK_FALSE(native.interaction_rejected);
  CHECK(native.partial_generation != 0U);
  CHECK(native.partial_placeholder_ordinal != 0U);
  CHECK(native.partial_first_patch_ordinal > native.partial_placeholder_ordinal);
  CHECK(native.explore_ready_batch);
  REQUIRE(native.placeholder_slots.contains(native.partial_generation));
  REQUIRE(native.patched_slots.contains(native.partial_generation));
  CHECK_FALSE(native.patched_slots.at(native.partial_generation).empty());
  CHECK(std::ranges::any_of(browser.explore_slots, [this](const auto& rendered) {
    return rendered.second == native.placeholder_slots.at(native.partial_generation);
  }));
  CHECK(native.exact_partial_slot_identity());
  CHECK(native.stale_thumbnail_discarded());
  CHECK_FALSE(native.explore_tile_regressed);
  CHECK_FALSE(native.explore_stale_patch);
  CHECK(native.explore_nproc == std::min(permitted_cpus, std::size_t{64U}));
  CHECK_FALSE(native.explore_nproc_changed);
  CHECK(native.explore_max_pinned > 0U);
  constexpr std::size_t compiled_pixels = kCompiledResolution * kCompiledResolution;
  constexpr std::size_t source_and_donor_bytes = 2U * compiled_pixels * 3U * sizeof(float);
  constexpr std::size_t donor_mask_bytes = ((compiled_pixels + 63U) / 64U) * sizeof(std::uint64_t);
  constexpr std::size_t fixture_descriptor_allowance = 64U * 1024U;
  constexpr std::size_t maximum_fixture_lane_bytes =
      source_and_donor_bytes + donor_mask_bytes + fixture_descriptor_allowance;
  CHECK(native.explore_max_pinned <= native.explore_nproc * maximum_fixture_lane_bytes);
  const auto compiled_path = compiled_directory / (fixture.split + ".bin");
  REQUIRE(std::filesystem::is_regular_file(compiled_path));
  // CLEANUP-IGNORE: Runtime audit facts and persisted dataset metadata are independent Wayland acceptance evidence.
  const auto compiled = data::inspect_compiled_dataset(compiled_path);
  CHECK(compiled.image_count == static_cast<std::uint32_t>(fixture.num_images));
  CHECK(compiled.width == static_cast<std::uint32_t>(kCompiledResolution));
  CHECK(compiled.height == static_cast<std::uint32_t>(kCompiledResolution));
  CHECK(compiled.channels != 0U);
  CHECK_FALSE(compiled.class_names().empty());
  CHECK(data::read_compiled_header(compiled_path.string()).resize_mode ==
        mmltk::backend::imaging::resample::ImageResizeMode::Letterbox);
  if (!last)
    AdvanceScenario();
} catch (const WorkloadIssue& issue) {
  auto report = issue.report();
  report.update({{"event", "acceptance.workspace.observation_issue"},
                 {"profile", profile_},
                 {"scenario", viewer_scenario}});
  if (logging)
    append_acceptance_record(acceptance_log, report);
  FAIL(report.dump());
}

void WaylandSession::AdvanceScenario() {
  REQUIRE(frontend_settled_);
  REQUIRE_FALSE(browser_failed_);
  REQUIRE_FALSE(browser.failed_before_termination());
  REQUIRE_FALSE(native.failed_before_termination());
  REQUIRE(pixel_audit.failure.empty());
  REQUIRE(surface_audit.evidence_settled());
  surface_audit.SettleScenario();
  REQUIRE(surface_audit.failure.empty());
  REQUIRE(surface_audit.surfaces.size() <= kAcceptanceGenerationLimit);
  const auto live_publication = [&](const auto& identity, const auto revision) {
    const auto surface = surface_audit.surfaces.find(identity);
    return surface != surface_audit.surfaces.end() &&
           surface->second.publications.contains(revision);
  };
  PixelBoundaryAudit next_pixels{pixel_probes};
  next_pixels.samples = std::move(pixel_audit.samples);
  std::erase_if(next_pixels.samples, [&](const auto& entry) {
    const auto surface = surface_audit.surfaces.find(entry.first.first);
    if (surface == surface_audit.surfaces.end())
      return true;
    const bool complete = entry.second.complete();
    return complete && !live_publication(entry.first.first, entry.first.second);
  });
  for (auto& [_, publication] : next_pixels.samples) {
    publication.receivers[3] = {};
    publication.viewer = false;
    publication.counted.fill(false);
    publication.direct_counted = false;
  }
  pixel_audit = std::move(next_pixels);
  AtlasDrawAudit retained_atlas;
  retained_atlas.acquisitions = std::move(browser.atlas_draws.acquisitions);
  std::erase_if(retained_atlas.acquisitions, [&](const auto& entry) {
    return !surface_audit.surfaces.contains(std::get<0>(entry.first));
  });
  std::set<AtlasDrawAudit::SourceKey> retained_sources;
  for (const auto& [_, capture] : retained_atlas.acquisitions)
    retained_sources.insert(AtlasDrawAudit::source_key(capture));
  std::map<std::array<std::uint64_t, 3U>, AtlasDrawAudit::SourceKey> latest_sources;
  for (const auto& [key, _] : browser.atlas_draws.sources) {
    const std::array owner{key[0], key[1], key[2]};
    auto [found, inserted] = latest_sources.try_emplace(owner, key);
    if (!inserted && key[3] > found->second[3])
      found->second = key;
  }
  for (const auto& [_, key] : latest_sources)
    retained_sources.insert(key);
  retained_atlas.sources = std::move(browser.atlas_draws.sources);
  retained_atlas.sessions = std::move(browser.atlas_draws.sessions);
  std::erase_if(retained_atlas.sources,
                [&](const auto& entry) { return !retained_sources.contains(entry.first); });
  std::erase_if(retained_atlas.sessions,
                [&](const auto& entry) { return !retained_sources.contains(entry.second); });
  const bool current_atlas = browser.owned_atlas_current;
  auto prior_atlas_draw = browser.atlas_draws.overlap_draw
                              ? std::move(browser.atlas_draws.overlap_draw)
                              : std::move(browser.prior_scenario_atlas_draw);
  browser = {};
  browser.atlas_draws = std::move(retained_atlas);
  browser.owned_atlas_current = current_atlas;
  browser.prior_scenario_atlas_draw = std::move(prior_atlas_draw);
  NativeAudit next_native;
  next_native.server_started = native.server_started;
  next_native.peer_opened = native.peer_opened;
  next_native.firefox_pid = native.firefox_pid;
  next_native.peer_open_count = native.peer_open_count;
  next_native.peer_close_count = native.peer_close_count;
  next_native.presentation_ready = native.presentation_ready;
  next_native.presentation_timeline = native.presentation_timeline;
  next_native.explore_nproc = native.explore_nproc;
  native = std::move(next_native);
  ++scenario_sequence_;
  frontend_settled_ = false;
  REQUIRE(process_->command_explore(ExploreCommand::Advance));
}

[[nodiscard]] std::shared_ptr<PreparedWaylandInputs> wayland_inputs(const bool require_compiled) {
  if (!controller::contracts::workspace_integration_requested())
    SKIP("workspace Wayland integration requires the packaged hardware runner");
  if (permitted_cpu_count() < 2U)
    SKIP("workspace Wayland streaming acceptance requires at least two permitted CPUs");
  // Dataset/artifact custody only: no GPU runtime or browser is global.
  // Catch enumeration never enters this function.
  static const auto inputs = std::make_shared<PreparedWaylandInputs>();
  const auto& fixture = inputs->mixed();
  if (require_compiled &&
      !std::filesystem::is_regular_file(data::testsupport::compiled_bin_path(fixture))) {
    compile_wayland_fixture(fixture, kCompiledResolution,
                            mmltk::backend::imaging::resample::ImageResizeMode::Letterbox);
  }
  return inputs;
}

WaylandSession::~WaylandSession() {
  ReleaseSampleWriter();
  if (!sample_fifo_.empty())
    static_cast<void>(::unlink(sample_fifo_.c_str()));
}
}  // namespace mmltk::acceptance::wayland
