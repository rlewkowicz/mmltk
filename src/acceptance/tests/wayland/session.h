#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <map>
#include <set>
#include <span>
#include <vector>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <poll.h>
#include "test_support/filesystem_test_utils.hpp"
#include "acceptance/tests/workflow_wayland_inputs.h"
#include "backend/data/tests/test_fixture.h"
#include "common/io/scoped_fd.h"
#include "backend/media/capture/tests/support/screen_capture_fixture.h"
#include "backend/media/capture/source_rate.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_dispatch.h"
#include "controller/contracts/integration_scenarios.h"
#include "capture/artifact_cursor.h"
#include "audits/surface_audit.h"
#include "capture/screen_audit.h"
#include "capture/pixel_audit.h"
#include "audits/native_audit.h"
#include "audits/browser_audit.h"

namespace mmltk::acceptance::wayland {
using mmltk::common::io::ScopedFd;
using mmltk::testsupport::ScopedTempDir;
enum class TerminationMode : std::uint8_t {
  SignalInterrupt,
  WindowClose,
  AbruptPeerLoss,
};

[[nodiscard]] constexpr std::string_view termination_label(const TerminationMode mode) noexcept {
  switch (mode) {
    case TerminationMode::SignalInterrupt:
      return "sigint";
    case TerminationMode::WindowClose:
      return "window-close";
    case TerminationMode::AbruptPeerLoss:
      return "peer-loss";
  }
  std::terminate();
}
class ArtifactNotifications;
class BrowserHostProcess;
class PerformanceAudit;

class PreparedWaylandInputs final {
public:
  PreparedWaylandInputs();

  [[nodiscard]] const auto& square() const noexcept { return square_; }

  [[nodiscard]] const auto& mixed() const noexcept { return mixed_; }

  [[nodiscard]] const mmltk::testsupport::WorkflowWaylandInputs& workflows(bool keypoints = false);
  [[nodiscard]] const mmltk::backend::data::testsupport::FixtureSpec& probe();
  [[nodiscard]] const std::filesystem::path& sparse();

private:
  ScopedTempDir root_;
  mmltk::backend::data::testsupport::FixtureSpec square_;
  mmltk::backend::data::testsupport::FixtureSpec mixed_;
  mmltk::backend::data::testsupport::FixtureSpec probe_;
  std::filesystem::path sparse_compiled_;
  std::unique_ptr<mmltk::testsupport::WorkflowWaylandInputs> workflows_;
  std::unique_ptr<mmltk::testsupport::WorkflowWaylandInputs> keypoints_;
};

// One owner retains the process, resources, physical evidence and byte cursors.
// RunScenario contains domain assertions; Advance is acknowledged only after
// typed UI settlement and those independent evidence streams have joined.
struct LiveBenchmark final {
  unsigned resolution{}, crops{};
  backend::media::live::LiveDispatchComparison entry{};
};

struct WaylandProfile final {
  std::string name;
  std::optional<controller::contracts::IntegrationScreenScenario> screen =
      controller::contracts::integration_screen_scenario(name);

  [[nodiscard]] std::string_view workflow_script() const noexcept {
    if (name == "status-clipboard" || name == "workflows-oom")
      return "workflows";
    return name;
  }
};

[[nodiscard]] std::vector<WaylandProfile> workflow_profiles(std::string_view group,
                                                            bool encoder_evidence);

class WaylandSession final {
public:
  WaylandSession(std::shared_ptr<PreparedWaylandInputs> inputs, TerminationMode terminal,
                 WaylandProfile profile, bool diagnostics_enabled = true, bool dpi = false,
                 bool host_to_device = true, std::string fault = {}, bool pixels_enabled = true,
                 const mmltk::backend::data::testsupport::FixtureSpec* ordinary_fixture = nullptr,
                 backend::media::capture::SourceRate dma_rate = {60000, 1001},
                 bool prefer_copy = false, LiveBenchmark benchmark = {});
  ~WaylandSession();
  void RunPerformance(nlohmann::json& retained, const nlohmann::json& host_baseline = {});

  [[nodiscard]] const nlohmann::json& dispatch_receipt() const noexcept {
    return dispatch_receipt_;
  }

  [[nodiscard]] const nlohmann::json& engine_receipt() const noexcept { return engine_receipt_; }

  void RunScenario(std::string_view viewer_scenario, bool last, bool dark = false,
                   bool pending_reconstruction = false);

private:
  void AdvanceScenario();
  void ConsumeRecords(bool final = false);
  void RunWorkflows();
  void RunStatusClipboard();
  void VerifyLiveSamples() const;
  int PollEvents(std::array<pollfd, 6U>& events) const;
  void ArmSampleWriter();
  void ReleaseSampleWriter() noexcept;
  std::filesystem::path sample_fifo_;
  ScopedFd sample_reader_;
  std::shared_ptr<PreparedWaylandInputs> inputs_;
  const mmltk::backend::data::testsupport::FixtureSpec& ordinary_fixture_;
  TerminationMode termination;
  std::string profile_;
  const std::optional<controller::contracts::IntegrationScreenScenario> screen_scenario_;
  bool logging;
  bool high_dpi;
  bool h2d;
  bool pixel_probes;
  bool pixel_fixture;
  std::string probe_failure;
  ScopedTempDir quiet_artifacts{"mmltk-wayland-quiet-artifacts"};
  ScopedTempDir working{"mmltk-workspace-wayland-session"};
  std::filesystem::path ordinary_compiled_;
  std::filesystem::path diagnostics;
  std::filesystem::path runtime_log;
  std::filesystem::path firefox_log;
  std::filesystem::path acceptance_log;
  std::unique_ptr<ArtifactNotifications> notifications_;
  backend::media::capture::test_support::MonitorPattern monitor_{.stationary = true, .tiled = true};
  std::unique_ptr<backend::media::capture::test_support::ScreenCaptureFixture> screen_;
  LiveBenchmark benchmark_{};
  nlohmann::json engine_receipt_, selection_receipt_, dispatch_receipt_;
  int performance_device_{};
  std::filesystem::path performance_model_;
  unsigned selection_crops_{};
  std::vector<backend::media::live::LiveCropPlacement> performance_placements_;
  nlohmann::json admitted_selection_;
  std::uint64_t performance_launch_ns_{};
  std::optional<ScopedTempDir> measurement_files_;
  std::unique_ptr<PerformanceAudit> performance_;
  std::unique_ptr<BrowserHostProcess> process_;
  std::unique_ptr<mmltk::testsupport::WorkflowScratchInputs> scratch_;
  ScopedFd deadline;
  NativeAudit native;
  BrowserAudit browser;
  SurfaceAudit surface_audit;
  ScreenAudit screen_audit_;
  ScreenApplicationLog screen_log_;
  PixelBoundaryAudit pixel_audit;
  std::unique_ptr<JsonLineCursor> native_cursor_;
  std::unique_ptr<JsonLineCursor> browser_cursor_;
  std::uint64_t scenario_sequence_ = 1U;
  bool frontend_settled_ = false;
  bool pressure_entered_ = false;
  bool browser_failed_ = false;
  bool display_adapter_seen_ = false;
  bool canvas_allocation_failed_ = false;
  bool graphics_recovery_visible_ = false;

  struct PublishedSample {
    std::filesystem::path root;
    std::uint32_t ordinal;
    std::uint64_t segment;
  };

  std::map<std::string, PublishedSample> live_samples_;
  std::set<std::string> workflow_steps_;
  std::set<std::string> workflow_pixels_;
};

[[nodiscard]] std::shared_ptr<PreparedWaylandInputs> wayland_inputs(bool require_compiled);
[[nodiscard]] bool gdr_transport_available() noexcept;
[[nodiscard]] std::filesystem::path configured_path(const char* const name,
                                                    const std::filesystem::path& fallback);
[[nodiscard]] std::filesystem::path latest_wayland_artifact(const std::string_view filename);
void prepare_latest_log(const std::filesystem::path& path, const std::string_view description,
                        const std::string& identity);
[[nodiscard]] std::filesystem::path artifact_sibling(const std::filesystem::path& native,
                                                     const std::string_view suffix);
void require_independent_artifacts(const std::span<const std::filesystem::path> paths);
void rotate_process_log_family(const std::filesystem::path& native, const std::string& identity);
[[nodiscard]] std::string read_from(const std::filesystem::path& path, const std::uintmax_t offset);
[[nodiscard]] std::string read_tail(const std::filesystem::path& path);
[[nodiscard]] std::size_t permitted_cpu_count() noexcept;
[[nodiscard]] std::string process_status_text(const int status);
}  // namespace mmltk::acceptance::wayland
