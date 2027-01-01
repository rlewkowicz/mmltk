#pragma once
#include "backend/data/loading/data_loading_options.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <sys/types.h>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include "controller/browser/application_browser_host.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/services/diagnostics/diagnostics_client.h"
#include "controller/services/firefox/firefox_process_owner.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "controller/services/settings/settings_location.h"
#include "controller/services/vast/vast_client.h"
#include "controller/services/vast/vast_provider_owner.h"
#include "controller/subsystems/explore/explore_system.h"
#include "controller/subsystems/live/live_system.h"
#include "frameworks/transport/browser_server.h"

namespace mmltk::controller {
class PresentationAcceptanceGate;
}  // namespace mmltk::controller

/// Compose installed systems with the browser, presentation and ordered application shutdown.
namespace mmltk::controller::shell {
/// Classify the first shutdown request for lifecycle diagnostics.
enum class ApplicationShutdownReason : unsigned char {
  /// The window closed or its browser process exited successfully.
  WindowClose,
  /// The browser ended with a failure or an unexpected terminal state.
  FirefoxExit,
  /// The application received an interrupt from the operating system.
  SignalInterrupt,
  /// The environment requested process termination.
  SignalTerminate,
  /// An infrastructure observation prevented continued application operation.
  InfrastructureFailure,
};
class ApplicationSystemStorage;
/// Use the controller protocol and host that connect the browser to installed systems.
namespace browser = mmltk::controller::browser;
/// Resolve process ownership, diagnostics and settings services for the shell lifetime.
namespace services = mmltk::controller::services;
/// Access the loopback listener and its launch configuration.
namespace transport = mmltk::frameworks::transport;

/// Collect launch-time services and device settings before constructing the application systems.
struct ApplicationShellConfig final {
  /// Default host-mounted starting location for file dialogs.
  static constexpr std::string_view kDefaultLaunchDirectory{"/host"};

  /// Describe the graphics import endpoint and minimum presentation geometry.
  struct PresentationConfig final {
    /// Filesystem address of the workspace import channel. An empty path selects a unique local
    /// name.
    std::filesystem::path import_socket;
    /// Nonnegative CUDA device ordinal used by the visual producers.
    MMLTK_MINIMUM(int, 0) int cuda_device_index = 0;
    /// NUMA placement request. Minus one leaves node selection to the placement policy.
    MMLTK_MINIMUM(int, -1) int numa_node = -1;
    /// Default presentation extent in pixels used to size the visual workspace and derive the
    /// default row stride.
    static constexpr VisualExtent kDefaultExtent{.width = 1'200U, .height = 800U};
    /// Requested presentation size, combined with capture dimensions to size the base visual
    /// workspace.
    VisualExtent extent = kDefaultExtent;
    /// Bytes available per pixel row. Zero derives a tight stride and nonzero values must allow
    /// four bytes per pixel.
    std::size_t pitch_bytes = static_cast<std::size_t>(kDefaultExtent.width) * 4U;
    /// Lower bound in bytes requested for each presentation allocation.
    std::size_t minimum_allocation_bytes = 0U;
  };

  /// Graphics endpoint and workspace sizing inputs validated during shell construction.
  PresentationConfig presentation{};
  /// Capture and processing settings that contribute to device capacity requirements.
  LiveNativeConfiguration live{};
  /// Explore runtime inputs including optional browser integration coordination.
  ExploreNativeConfiguration explore{};
  /// Move the diagnostics client into the shell for flushing after system teardown.
  services::DiagnosticsClient diagnostics{};
  /// Delivery policy applied to runtime diagnostics, best effort by default.
  services::RuntimeDiagnosticDelivery diagnostic_delivery =
      services::RuntimeDiagnosticDelivery::BestEffort;
  /// Opt into pixel observations for visual diagnostics.
  bool pixel_probes = false;
  /// Optional bridge configuration used to construct the shell-owned provider.
  std::optional<services::VastBridgeConfig> vast_provider{};
  /// Borrow the initial directory name through construction of the dialog service.
  std::string_view file_dialog_launch_directory{kDefaultLaunchDirectory};
  /// Required settings path of 1 to 512 bytes. The empty default prevents the shell from completing
  /// setup.
  services::SettingsLocation settings_location{std::string_view{}};
  /// Optional input transfer configuration shared with data consumers.
  std::optional<mmltk::backend::data::SourceTransfer> source_transfer{};
  /// Exercise pending supersession once by reusing the active extent for the next upscale arena and
  /// notifying the optional completion gate.
  bool pending_supersession_acceptance = false;
  /// Optional shared gate coordinating completion with browser integration commands.
  std::shared_ptr<PresentationAcceptanceGate> completion_acceptance{};
  /// Program path supplied to the training system for worker launches.
  std::filesystem::path training_executable{};
  /// Borrow a device DMA session for the shell lifetime, defaulting to the application session when
  /// null.
  mmltk::frameworks::gpu::DeviceDmaSession* source_memory{};
};
MMLTK_REFLECT_FIELDS(ApplicationShellConfig::PresentationConfig)

/// Own application services and the local browser lifecycle through ordered teardown on the server
/// owner thread.
class ApplicationShell final {
public:
  /// Validate presentation settings, construct systems and install them into the browser host.
  /// Installation failure stops and joins created systems.
  explicit ApplicationShell(ApplicationShellConfig);
  /// Complete any outstanding shutdown before member destruction.
  ~ApplicationShell() noexcept;
  /// Keep sole ownership of the server, browser process and system storage.
  ApplicationShell(const ApplicationShell&) = delete;
  /// Prevent overwriting a shell's live shutdown responsibilities.
  ApplicationShell& operator=(const ApplicationShell&) = delete;
  /// Start the local listener with the protocol byte limit. Return false if admission is closed or
  /// startup fails.
  [[nodiscard]] bool start_browser_host(transport::BrowserServer::Config) noexcept;
  /// Install a single browser process owner and start it. A repeated launch or shutdown request
  /// returns a terminal result.
  [[nodiscard]] services::FirefoxProcessStartResult start_firefox(
      services::FirefoxProcessConfig) noexcept;
  /// Read the process owner's state or report startup failure when no owner exists.
  [[nodiscard]] services::FirefoxProcessLifecycle firefox_lifecycle() const noexcept;
  /// Require a running listener, enter its owner loop and shut down when the loop returns normally.
  void run();
  /// Handle the first shutdown request once. Close ingress and join any integration reader before
  /// requesting system and server stops.
  void request_shutdown(shell::ApplicationShutdownReason) noexcept;
  /// On the listener owner thread after the loop exits, finalize the browser, wait for Firefox,
  /// join systems and flush diagnostics. Subsequent calls return the cached outcome.
  [[nodiscard]] bool shutdown() noexcept;
  /// Return true only after shutdown completes with resources closed and diagnostics free of
  /// terminal failure.
  [[nodiscard]] bool healthy() const noexcept;

  /// Borrow the shell's loopback server for operations within its owner-thread contract.
  [[nodiscard]] transport::BrowserServer& browser_server() noexcept { return browser_server_; }

  /// Inspect the server without transferring its lifetime or listener ownership.
  [[nodiscard]] const transport::BrowserServer& browser_server() const noexcept {
    return browser_server_;
  }

  /// Borrow the normalized socket path used for graphics import until shell destruction.
  [[nodiscard]] const std::filesystem::path& presentation_import_socket_path() const noexcept;

private:
  /// Adapt process group admission to the process observer, rejecting a missing context.
  static bool InstallFirefoxProcessGroup(void*, pid_t) noexcept;
  /// Relay a process observation to the owning shell if its context is present.
  static void FirefoxPhysicalObservation(void*, services::FirefoxPhysicalObservation) noexcept;
  /// Permit a browser restart only while shutdown is absent and presentation can prepare a new
  /// peer.
  static bool PrepareFirefoxRestart(void*) noexcept;
  /// Install a positive browser process group for presentation admission, returning false on
  /// shutdown or setup failure.
  [[nodiscard]] bool install_firefox_process_group(pid_t) noexcept;
  /// Map a clean browser exit to a window close and classify other observations for shutdown.
  void on_firefox_observation(services::FirefoxPhysicalObservation) noexcept;
  /// Report one shutdown stage through the optional runtime diagnostic target.
  void emit_shutdown_event(std::string_view) noexcept;
  /// Stop settings setup and presentation admission before requesting worker stops in dependency
  /// order.
  void request_system_stops() noexcept;
  /// Settle setup and capture before withdrawing presentation, then join workers and check terminal
  /// visual state.
  [[nodiscard]] bool join_systems() noexcept;
  /// Owned diagnostic sink closed and flushed after the shutdown result is emitted.
  services::DiagnosticsClient diagnostics_client_;
  /// Runtime observation policy bound to the retained diagnostic producer.
  services::RuntimeDiagnostics runtime_diagnostics_;
  /// Destination borrowed by visual diagnostic callbacks for the shell lifetime.
  services::RuntimeDiagnosticTarget visual_diagnostic_target_;
  /// Physical loopback listener retained through protocol host teardown.
  transport::BrowserServer browser_server_;
  /// Controller bridge owning admission and event delivery for the installed systems.
  browser::ApplicationBrowserHost browser_host_;
  /// Retain the provider connection while systems use its client.
  services::VastProviderOwner provider_owner_;
  /// Validated socket, device and layout settings shared with the browser process and presentation.
  ApplicationShellConfig::PresentationConfig presentation_config_{};
  /// Capture configuration used to size and initialize visual systems.
  LiveNativeConfiguration live_configuration_{};
  /// Borrowed application or caller-supplied DMA session that must survive system shutdown.
  mmltk::frameworks::gpu::DeviceDmaSession* source_memory_;
  /// Own the installed system graph and its non-owning composition view.
  std::unique_ptr<ApplicationSystemStorage> systems_;
  /// Optional supervised browser process whose termination is awaited before presentation teardown.
  std::optional<services::FirefoxProcessOwner> firefox_process_;
  /// Worker-visible shutdown flag preventing new launches and restarts.
  std::atomic_bool shutdown_requested_ = false;
  /// Elect a single shutdown requester across process and signal callbacks.
  std::once_flag shutdown_request_once_;
  /// Owner-thread guard for returning the cached teardown result.
  bool shutdown_complete_ = false;
  /// Record successful settlement of presentation and the visual workers.
  bool systems_stopped_ = false;
  /// Combined resource and diagnostic outcome exposed after shutdown completes.
  bool healthy_ = true;
};
}  // namespace mmltk::controller::shell
