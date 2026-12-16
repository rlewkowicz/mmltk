#include "src/backend/media/live/manual_overlay_document.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/common/system/runtime_paths.h"
#include <Loop.h>
#include <spdlog/spdlog.h>
#include "src/entrypoints/desktop/browser_runtime_options.h"
#include "src/backend/media/live/tests/support/live_capture_fixture.h"
#include <vector>
#include <pthread.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include "src/common/io/scoped_fd.h"
#include "src/common/types/exception_message.h"
#include <cstdlib>
#include <array>
#include <cerrno>
#include <charconv>
#include <exception>
#include <execinfo.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include "src/controller/services/firefox/firefox_process_owner.h"
#include "src/controller/services/diagnostics/diagnostics_client.h"
#include "src/controller/services/settings/settings_location.h"
#include "src/controller/services/training/train_command.h"
#include "src/controller/shell/application_shell.h"
#include "src/controller/contracts/integration_control.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::entrypoints::desktop {
namespace {
// Ordinary std::terminate diagnostics only; this is not a signal handler.
[[noreturn]] void integration_terminate_trace() noexcept {
 const auto failure = std::current_exception();
 const auto detail = mmltk::common::types::exception_message(failure, "terminated without an active exception", "uncaught nonstandard exception");
 mmltk::common::logging::report_fatal("native termination", detail);
 std::array<void*, 40U> frames{};
 const int count = ::backtrace(frames.data(), static_cast<int>(frames.size()));
 ::backtrace_symbols_fd(frames.data(), count, STDERR_FILENO);
 std::abort();
}
class UwsLoopOwner final {
public:
 UwsLoopOwner() : loop_(uWS::Loop::get()) {}
 ~UwsLoopOwner() {
  if (loop_ != nullptr) loop_->free();
 }
 UwsLoopOwner(const UwsLoopOwner&) = delete;
 UwsLoopOwner& operator=(const UwsLoopOwner&) = delete;

private:
 uWS::Loop* loop_ = nullptr;
};
[[nodiscard]] std::array<char, 32U> firefox_error_detail(const int error) noexcept {
 std::array<char, 32U> detail{};
 if (error == 0) return detail;
 constexpr std::string_view prefix{"errno="};
 for (std::size_t index = 0U; index < prefix.size(); ++index) detail[index] = prefix[index];
 static_cast<void>(std::to_chars(detail.data() + prefix.size(), detail.data() + detail.size() - 1U, error));
 return detail;
}
[[nodiscard]] int fail_closed(
 mmltk::controller::shell::ApplicationShell& shell, const std::string_view stage, const std::string_view detail = {}, const std::optional<int> status = std::nullopt) noexcept {
 mmltk::common::logging::report_fatal(stage, detail, status);
 shell.request_shutdown(mmltk::controller::shell::ApplicationShutdownReason::InfrastructureFailure);
 static_cast<void>(shell.shutdown());
 return 1;
}
class SignalWaiter final {
public:
 explicit SignalWaiter(mmltk::controller::shell::ApplicationShell& shell, const int diagnostics_terminal)
     : thread_([&shell, diagnostics_terminal](const std::stop_token stop) {
        sigset_t signals{};
        if (::sigemptyset(&signals) != 0 || ::sigaddset(&signals, SIGINT) != 0 || ::sigaddset(&signals, SIGTERM) != 0) {
         shell.request_shutdown(mmltk::controller::shell::ApplicationShutdownReason::InfrastructureFailure);
         return;
        }
        mmltk::common::io::ScopedFd signal_fd{::signalfd(-1, &signals, SFD_CLOEXEC)};
        pollfd events[]{{.fd = signal_fd.get(), .events = POLLIN, .revents = 0}, {.fd = diagnostics_terminal, .events = POLLIN, .revents = 0}};
        int ready = -1;
        if (signal_fd.get() >= 0) {
         do { ready = ::poll(events, 2U, -1); } while (ready < 0 && errno == EINTR);
        }
        if (stop.stop_requested()) return;
        signalfd_siginfo signal{};
        if (ready < 0 || events[1].revents != 0 || ::read(signal_fd.get(), &signal, sizeof(signal)) != static_cast<ssize_t>(sizeof(signal))) {
         shell.request_shutdown(mmltk::controller::shell::ApplicationShutdownReason::InfrastructureFailure);
         return;
        }
        shell.request_shutdown(
         signal.ssi_signo == SIGINT ? mmltk::controller::shell::ApplicationShutdownReason::SignalInterrupt : mmltk::controller::shell::ApplicationShutdownReason::SignalTerminate);
       }) {}
 ~SignalWaiter() {
  thread_.request_stop();
  if (thread_.joinable()) static_cast<void>(::pthread_kill(thread_.native_handle(), SIGTERM));
 }
 SignalWaiter(const SignalWaiter&) = delete;
 SignalWaiter& operator=(const SignalWaiter&) = delete;

private:
 std::jthread thread_;
};
[[nodiscard]] std::string session_token() {
 // The server checks this capability before accepting the only local page.
 // It is intentionally process-local and only authenticates this page.
 std::string value{"mmltk-"};
 value += std::to_string(static_cast<unsigned long long>(std::random_device{}()));
 return value;
}
[[nodiscard]] std::filesystem::path firefox_log_file() {
 const char* const configured = std::getenv("MMLTK_FIREFOX_LOG_FILE");
 return configured != nullptr && configured[0] != '\0' ? std::filesystem::path{configured} : std::filesystem::path{};
}
[[nodiscard]] std::filesystem::path configured_root(const char* const environment_name, const char* const installed_root) {
 const char* const configured = std::getenv(environment_name);
 return configured != nullptr && configured[0] != '\0' ? std::filesystem::path{configured} : std::filesystem::path{installed_root};
}
[[nodiscard]] int integration_control_fd() noexcept {
 const char* const configured = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_EXPLORE_CONTROL_FD");
 if (configured == nullptr || configured[0] == '\0') return -1;
 int descriptor = -1;
 // CLEANUP-IGNORE: Strict from_chars consumption is required for this inherited descriptor; inspector port validation has a different range, error and return contract.
 const std::string_view text{configured};
 const auto parsed = std::from_chars(text.data(), text.data() + text.size(), descriptor);
 if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || descriptor < 0 || ::fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0) return -1;
 return descriptor;
}
[[nodiscard]] std::string query_value(const std::string_view value) {
 constexpr char digits[] = "0123456789ABCDEF";
 std::string result;
 result.reserve(value.size());
 for (const unsigned char character : value) {
  if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9') || character == '-' || character == '_' || character == '.' ||
      character == '~') {
   result.push_back(static_cast<char>(character));
  } else {
   result.push_back('%');
   result.push_back(digits[character >> 4U]);
   result.push_back(digits[character & 0x0fU]);
  }
 }
 return result;
}
[[nodiscard]] mmltk::controller::services::SettingsLocation production_settings_location() {
 std::error_code error;
 const std::filesystem::path working_directory = std::filesystem::current_path(error);
 if (error) { return mmltk::controller::services::SettingsLocation{std::string_view{}}; }
 return mmltk::controller::services::SettingsLocation{(working_directory / ".mmltk-data" / "gui.json").string()};
}
}  // namespace
}  // namespace mmltk::entrypoints::desktop
int main(int argc, char** argv) {
 using namespace mmltk::entrypoints::desktop;
 const bool integration = mmltk::controller::contracts::workspace_integration_requested();
 try {
  // A private monitor may run without the scripted integration controls.
  const auto* marker = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_VIEWER_SCENARIO");
  const bool fixture_origin = integration || marker != nullptr;
  std::optional<std::string> scenario;
  if (integration && marker) scenario = marker;
  const bool retained_reader = scenario == "retained-reader";
  const char* const integration_dpi = integration ? std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_DPI") : nullptr;
  const bool integration_high_dpi = integration_dpi != nullptr && std::string_view{integration_dpi} == "1.5";
  {
   auto logging_config = mmltk::common::logging::config_from_env({});
   if (logging_config.enabled()) { logging_config.app_name = "mmltk-browser-host"; }
   mmltk::common::logging::initialize(logging_config);
   mmltk::common::logging::trace([](auto& logger) { logger.trace("workspace Wayland native runtime logging initialized"); });
  }
  const char* const terminate_trace = integration ? std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_TERMINATE_TRACE") : nullptr;
  if (terminate_trace != nullptr && std::string_view{terminate_trace} == "1" && mmltk::common::logging::enabled(spdlog::level::trace)) {
   std::array<void*, 1U> warm{};
   static_cast<void>(::backtrace(warm.data(), static_cast<int>(warm.size())));
   std::set_terminate(&integration_terminate_trace);
  }
  UwsLoopOwner loop_owner;
  if (!mmltk::controller::services::block_browser_runtime_signals()) {
   mmltk::common::logging::report_fatal("browser runtime signal-mask setup", "failed");
   return 1;
  }
  std::vector<std::string_view> arguments;
  for (int index = 1; index < argc; ++index) arguments.emplace_back(argv[index]);
  auto runtime = parse_browser_runtime_options(arguments);
  mmltk::controller::shell::ApplicationShellConfig config;
  config.training_executable = mmltk::controller::services::resolve_sibling_mmltk_cli(mmltk::common::system::runtime_paths::current_executable_path());
  const char* const pixel_trace = std::getenv("MMLTK_GUI_PIXEL_TRACE");
  const char* const lifecycle_trace = std::getenv("MMLTK_GUI_TRACE_FILE");
  std::uint16_t inspector_port = 0;
  if (const char* value = std::getenv("MMLTK_GUI_INSPECT_PORT"); value && *value) {
   unsigned port{};
   const std::string_view text{value};
   const auto parsed = std::from_chars(text.data(), text.data() + text.size(), port);
   if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || port == 0 || port > 65535) {
    mmltk::common::logging::report_fatal("GUI inspector", "MMLTK_GUI_INSPECT_PORT must be between 1 and 65535");
    return 1;
   }
   inspector_port = static_cast<std::uint16_t>(port);
  }
  const bool pixel_probes = pixel_trace != nullptr && std::string_view{pixel_trace} == "1" && lifecycle_trace != nullptr && *lifecycle_trace != '\0';
  config.pixel_probes = pixel_probes;
  config.presentation = std::move(runtime.presentation);
  config.source_transfer = runtime.source_transfer;
  config.live.fixture_origin = fixture_origin;
  std::string integration_file_dialog_root;
  if (integration) {
   std::error_code error;
   integration_file_dialog_root = std::filesystem::current_path(error).string();
   if (error || integration_file_dialog_root.empty()) {
    mmltk::common::logging::report_fatal("integration working-directory discovery failed", error.message());
    return 1;
   }
   config.file_dialog_launch_directory = integration_file_dialog_root;
   if (scenario == "keypoints") {
    auto input = std::make_shared<mmltk::backend::media::live::test_support::LiveCaptureFixture>(std::filesystem::path{integration_file_dialog_root} / "video42", 0, V4L2_PIX_FMT_BGR24, true);
    config.live.video_device_directory = integration_file_dialog_root;
    config.live.capture_api = input->api();
    config.live.capture_custody = std::move(input);
   }
   if (retained_reader) {
    namespace live = mmltk::backend::media::live;
    auto document = std::make_shared<live::ManualOverlayDocumentSnapshot>();
    document->capture_width = document->capture_height = 640;
    live::ManualOverlayInstance mask{};
    mask.instance_id = "retained";
    mask.mask_region = {188, 188, 8, 8};
    mask.mask.assign(64, 1);
    mask.style = live::ManualOverlayStyle{.r = 17, .g = 103, .b = 211, .alpha = 255};
    document->instances.push_back(std::move(mask));
    config.live.retained_reader_document = std::move(document);
   }
   const int explore_control = integration_control_fd();
   if (explore_control < 0) {
    mmltk::common::logging::report_fatal("Explore acceptance control descriptor", "rejected");
    return 1;
   }
   config.explore.acceptance = std::make_shared<mmltk::controller::ExploreAcceptanceGate>(explore_control);
   const char* const completion_gate = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_COMPLETION_GATE");
   if (completion_gate != nullptr && std::string_view{completion_gate} == "1") {
    config.completion_acceptance = std::make_shared<mmltk::controller::PresentationAcceptanceGate>();
    config.explore.acceptance->SetReadObserver(config.explore.acceptance.get(),
     [](void* owner, std::uint64_t generation, std::uint32_t index) { static_cast<mmltk::controller::ExploreAcceptanceGate*>(owner)->AwaitVisibleRead(generation, index); });
   }
   const char* const pending_supersession = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_PENDING_SUPERSESSION");
   config.pending_supersession_acceptance = pending_supersession != nullptr && std::string_view{pending_supersession} == "1";
   if (config.pending_supersession_acceptance && !config.completion_acceptance) config.completion_acceptance = std::make_shared<mmltk::controller::PresentationAcceptanceGate>();
  }
  if (lifecycle_trace != nullptr && *lifecycle_trace != '\0') {
   config.diagnostics = mmltk::controller::services::DiagnosticsClient{std::filesystem::path{lifecycle_trace}};
   if (integration) config.diagnostic_delivery = mmltk::controller::services::RuntimeDiagnosticDelivery::Complete;
  }
  config.settings_location = production_settings_location();
  config.source_memory = &mmltk::frameworks::gpu::DeviceDmaSession::Application();
  const int diagnostics_terminal = config.diagnostic_delivery == mmltk::controller::services::RuntimeDiagnosticDelivery::Complete ? config.diagnostics.terminal_fd() : -1;
  mmltk::controller::shell::ApplicationShell shell{std::move(config)};
  try {
   const std::filesystem::path assets = configured_root("MMLTK_BROWSER_APP_ASSET_ROOT_OVERRIDE", MMLTK_BROWSER_APP_ASSET_ROOT);
   std::string page_query;
   // The inspector owns this companion's input, not the scripted viewer.
   if (integration && !retained_reader) {
    page_query = "mmltk_integration=1";
    if (const char* fixture = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_PIXEL_FIXTURE"); fixture != nullptr && std::string_view{fixture} == "1") page_query += "&mmltk_integration_pixel_fixture=1";
    if (scenario) page_query += "&mmltk_integration_viewer_scenario=" + query_value(*scenario);
    if (const char* square = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_SQUARE_SOURCE"); square != nullptr) page_query += "&mmltk_integration_square_source=" + query_value(square);
    if (const char* square = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_SQUARE_COMPILED"); square != nullptr) page_query += "&mmltk_integration_square_compiled=" + query_value(square);
    const char* const window_close = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_WINDOW_CLOSE");
    if (window_close != nullptr && std::string_view{window_close} == "1") page_query += "&mmltk_integration_window_close=1";
    const char* const source = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_DATASET_SOURCE");
    const char* const compiled = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_COMPILED_DIRECTORY");
    const char* const resolution = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_RESOLUTION");
    if (source == nullptr || compiled == nullptr || resolution == nullptr) return fail_closed(shell, "integration dataset configuration missing");
    page_query += "&mmltk_integration_dataset_source=" + query_value(source);
    page_query += "&mmltk_integration_compiled_directory=" + query_value(compiled);
    page_query += "&mmltk_integration_resolution=" + query_value(resolution);
   }
   if (lifecycle_trace != nullptr && *lifecycle_trace != '\0') {
    if (!page_query.empty()) page_query += '&';
    page_query += "mmltk_surface_trace=1";
   }
   if (pixel_probes) {
    if (!page_query.empty()) page_query += '&';
    page_query += "mmltk_pixel_trace=1";
   }
   if (inspector_port) {
    if (!page_query.empty()) page_query += '&';
    page_query += "mmltk_inspect=1";
   }
   if (!shell.start_browser_host({.asset_root = assets, .session_token = session_token(), .page_query = std::move(page_query)})) { return fail_closed(shell, "browser host start failed"); }
   auto& server = shell.browser_server();
   if (!server.running()) { return fail_closed(shell, "browser server stopped during startup"); }
   auto page = server.launch_page();
   if (!page) return fail_closed(shell, "browser page URL unavailable");
   const auto process_start = shell.start_firefox(
    {.executable = configured_root("MMLTK_FIREFOX_RUNTIME_ROOT_OVERRIDE", MMLTK_FIREFOX_RUNTIME_ROOT) / "firefox",
     .page_url = std::move(page->url),
     .application_origin = std::move(page->origin),
     .log_file = firefox_log_file(),
     .crash_file = std::filesystem::current_path() / ".mmltk-data" / "firefox-crash.jsonl",
     .integration = integration,
     .integration_high_dpi = integration_high_dpi,
     .inspector_port = inspector_port,
     .inspector_module = inspector_port ? assets / "gui_inspector_host.sys.mjs" : std::filesystem::path{}});
   if (process_start == mmltk::controller::services::FirefoxProcessStartResult::Terminal) {
    const auto firefox = shell.firefox_lifecycle();
    const auto detail = firefox_error_detail(firefox.error_code);
    return fail_closed(shell, "Firefox process start failed", detail.data(), firefox.status);
   }
   SignalWaiter signal_waiter{shell, diagnostics_terminal};
   shell.run();
   const auto firefox = shell.firefox_lifecycle();
   const int status = mmltk::controller::services::browser_runtime_exit_status(firefox, shell.healthy());
   if (status != 0) {
    using mmltk::controller::services::FirefoxProcessTerminal;
    if (firefox.terminal == FirefoxProcessTerminal::Signaled) {
     // The process owner records SIGSEGV at observation time, including when
     // it can recover. Other terminal signals are reported here once.
     if (firefox.status != 128 + SIGSEGV) mmltk::common::logging::report_fatal("Firefox", "terminated by signal", firefox.status - 128);
    } else if (firefox.terminal == FirefoxProcessTerminal::StartupFailed) {
     const auto detail = firefox_error_detail(firefox.error_code);
     mmltk::common::logging::report_fatal("Firefox process infrastructure failure", detail.data(), firefox.status);
    } else if (firefox.terminal == FirefoxProcessTerminal::Exited && firefox.status != 0)
     mmltk::common::logging::report_fatal("Firefox", "child exited unsuccessfully", firefox.status);
    else
     mmltk::common::logging::report_fatal("browser runtime", "application health failure", status);
   }
   return status;
  } catch (const std::exception& error) { return fail_closed(shell, "browser host runtime exception", error.what()); } catch (...) {
   return fail_closed(shell, "browser host unknown runtime exception");
  }
 } catch (const std::exception& error) {
  mmltk::common::logging::report_fatal("browser host construction exception", error.what());
  return 1;
 } catch (...) {
  mmltk::common::logging::report_fatal("browser host construction", "unknown exception");
  return 1;
 }
}
