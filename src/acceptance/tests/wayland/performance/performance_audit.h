#pragma once
#include "performance_workload.h"
#include "common/io/file_memory.h"
#include "backend/media/live/timing/live_measurement.h"
#include "backend/media/live/live_analysis_measurement.h"
#include "backend/media/capture/tests/support/screen_capture_fixture.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

namespace mmltk::acceptance::wayland {
struct CanvasSubmission {
  std::uint64_t peer{}, session{}, revision{}, publication{};
  static CanvasSubmission from_words(const nlohmann::json& words);

  bool same_capture(const CanvasSubmission& other) const {
    return peer && session && peer == other.peer && session == other.session;
  }
};

struct WorkloadIssue {
  WorkloadIssueKind kind;
  std::string reason;
  std::optional<nlohmann::json> inspector{};
  nlohmann::json report() const;
  static std::optional<WorkloadIssue> prefer(std::optional<WorkloadIssue> first,
                                             std::optional<WorkloadIssue> next);
};

class PerformanceAudit final {
  using Measurement = backend::media::live::performance::LiveMeasurement;

  template <class T>
  class MeasurementFile final {
  public:
    void create(const std::filesystem::path& path);

    [[nodiscard]] T* operator->() const noexcept { return static_cast<T*>(region_.address()); }

    explicit operator bool() const noexcept { return region_.address() != nullptr; }

  private:
    common::io::MappedByteRegion region_;
  };

  MeasurementFile<Measurement> shared_;
  MeasurementFile<backend::media::live::performance::AnalysisMeasurement> analysis_;
  MeasurementFile<backend::media::live::performance::SourceMeasurement> sources_;
  MeasurementFile<backend::media::live::performance::GpuMeasurement> gpu_;
  MeasurementFile<backend::media::live::performance::CaptureNotificationMeasurement> capture_;
  MeasurementFile<backend::media::live::performance::ScreenPackMeasurement> screen_pack_;
  MeasurementFile<backend::media::live::performance::UsbCaptureMeasurement> usb_;
  nlohmann::json selected_camera_;

  struct Window {
    WorkloadStage stage;
    nlohmann::json evidence;
  };

  std::vector<Window> windows_;
  nlohmann::json sampling_phase_;
  std::uint64_t cpu_before_{}, fixture_begin_ns_{};

public:
  explicit PerformanceAudit(const std::filesystem::path& file);
  [[nodiscard]] std::uint64_t completed() const noexcept;
  PerformanceAudit(const PerformanceAudit&) = delete;
  PerformanceAudit& operator=(const PerformanceAudit&) = delete;

  struct TimingCard {
    nlohmann::json raw, values, counters;
    std::string_view display_clock;
  };

  static nlohmann::json report_gpu(
      const backend::media::live::performance::GpuMeasurement::Window&,
      const backend::media::live::performance::AnalysisMeasurement::Window&);
  static nlohmann::json report_source_frames(
      const backend::media::live::performance::AnalysisMeasurement::Window&,
      const Measurement::Window&, const backend::media::live::performance::GpuMeasurement::Window*,
      const backend::media::live::performance::SourceMeasurement::Window* = nullptr,
      const nlohmann::json* usb = nullptr);
  static nlohmann::json report_usb(
      const backend::media::live::performance::UsbCaptureMeasurement::Window&,
      const backend::media::live::performance::AnalysisMeasurement::Window&,
      const Measurement::Window&,
      const backend::media::live::performance::SourceMeasurement::Window* outcomes = nullptr);
  static nlohmann::json capture_targets(const nlohmann::json& windows,
                                        const nlohmann::json& source_rate,
                                        const nlohmann::json& outputs,
                                        std::string_view socket = {});
  static nlohmann::json common(const TimingCard& before, const TimingCard& after);
  static nlohmann::json source_extent(std::string_view label, bool screen);
  static nlohmann::json screen_mode(
      const backend::media::capture::test_support::ScreenFixtureObservations&);
  static nlohmann::json screen_observation(
      const backend::media::capture::test_support::ScreenFixtureObservations&);
  static std::optional<WorkloadIssue> screen_issue(
      const backend::media::capture::test_support::MonitorPattern& requested,
      const backend::media::capture::test_support::ScreenFixtureObservations& observed,
      const backend::media::capture::test_support::ScreenFixtureNegotiation* admitted,
      bool require_mode = true);
  static bool unsupported_faster_mode(
      const backend::media::capture::test_support::MonitorPattern&,
      const backend::media::capture::test_support::ScreenFixtureObservations&, bool explicit_rate,
      bool admitted);
  static TimingCard timing_card(const nlohmann::json& layout);
  static std::optional<WorkloadIssue> inspector_failure(const nlohmann::json& observation);
  static std::optional<WorkloadIssue> observe_layout(const nlohmann::json& tree, bool screen,
                                                     bool include_rates, bool expect_running,
                                                     nlohmann::json& state);
  static std::optional<WorkloadIssue> live_issue(const nlohmann::json& state, bool expect_running);
  static std::optional<WorkloadIssue> process_issue(int wait_status, bool requested_shutdown);
  static void unavailable(const nlohmann::json&);
  static nlohmann::json observed_crop(const nlohmann::json& editor);
  static bool advancing_analysis(const nlohmann::json& previous, const nlohmann::json& current);
  static bool held_selection(const nlohmann::json& state, CanvasSubmission capture);
  static void finish_workspace_encoder(nlohmann::json& observation, double expected_scale,
                                       std::optional<CanvasSubmission> held);
  static void finish_control_canvas(nlohmann::json&, CanvasSubmission);
  std::optional<WorkloadIssue> capture_failure() const;
  static std::optional<WorkloadIssue> window_issue(WorkloadStage stage,
                                                   const nlohmann::json& browser,
                                                   CanvasSubmission capture);
  static nlohmann::json display_evidence(const nlohmann::json& native, const nlohmann::json& clock,
                                         bool arrival = false);
  static nlohmann::json duration_summary_ns(std::span<std::uint64_t> samples,
                                            std::uint64_t period_ns = 0);
  static void finish_submission_intervals(nlohmann::json& observation);
  bool attached() const;
  void arm_control_delay(std::uint64_t begin_ns, std::uint64_t end_ns);
  std::uint64_t finish_control_delay();
  void reconcile_control_reads(nlohmann::json& observation) const;
  static bool direct_requested();
  static void observe_usb_mode(
      nlohmann::json&, const backend::media::live::performance::UsbCaptureMeasurement::Mode&);
  static nlohmann::json v4l2_camera_mode(const char* path);
  nlohmann::json camera_mode(const char* path) const;
  bool restored(const char* path) const;
  nlohmann::json platform(int host_pid, int device) const;
  void arm(WorkloadStage stage, std::uint64_t begin_ns, std::uint64_t end_ns);
  std::uint64_t sampling_start(std::uint64_t earliest_ns, std::uint64_t period_ns);
  void begin_observation();
  void end(std::optional<std::uint64_t> produced, std::optional<std::uint64_t> allocations,
           std::optional<std::uint64_t> ticks, std::optional<std::uint64_t> missed);

  void screen_window(
      const backend::media::capture::test_support::ScreenFixtureObservations& before,
      const backend::media::capture::test_support::ScreenFixtureObservations& after) {
    windows_.back().evidence["screen_source"] = {{"begin", screen_mode(before)},
                                                 {"end", screen_mode(after)}};
  }

  void browser(nlohmann::json evidence) {
    windows_.back().evidence["browser"] = std::move(evidence);
  }

  nlohmann::json report(std::uint64_t period_ns) const;
};
}  // namespace mmltk::acceptance::wayland
