#pragma once
#include <optional>
#include "backend/data/loading/data_loading_options.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>
#include "controller/browser/client_record.h"
#include "application_shell.h"
#include "controller/contracts/application_boundary.h"
#include "controller/application_systems.h"
#include "controller/contracts/visual_source.h"
#include "controller/presentation/presentation_system.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/visual/visual_source_reader.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "controller/services/settings/settings_location.h"
#include "controller/services/vast/vast_client.h"
#include "controller/subsystems/explore/explore_system.h"
#include "controller/subsystems/live/live_system.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/memory/device_dma_session.h"

namespace mmltk::controller::browser {
class VisualControlDelivery;
template <auto Member, class Composition>
class ApplicationEventPublisher;
}  // namespace mmltk::controller::browser

namespace mmltk::controller::shell {
/// Provide device limits, runtime services and settings needed to construct all application
/// systems.
struct ApplicationSystemConfiguration final {
  /// Device placement and maximum dimensions for unscaled visual sources.
  VisualDeviceSettings base_visual{};
  /// Checked output dimensions and placement for larger processed images.
  VisualDeviceSettings output_visual{};
  /// Requested Explore worker count. Zero selects the device placement's CPU count, subject to the
  /// Explore limit.
  std::size_t explore_nproc = 0U;
  /// Native Explore execution and acceptance inputs.
  ExploreNativeConfiguration explore{};
  /// Live capture parameters augmented with a graphics-session observation hook.
  LiveNativeConfiguration live{};
  /// Presentation channel, allocation and acceptance settings.
  PresentationNativeConfiguration presentation{};
  /// Required nonempty settings location for the initial load. An invalid location prevents
  /// construction.
  services::SettingsLocation settings_location{std::string_view{}};
  /// Optional transfer policy for source data operations.
  std::optional<mmltk::backend::data::SourceTransfer> source_transfer{};
  /// Owned initial directory used to launch file selection.
  std::filesystem::path file_dialog_launch_directory{
    ApplicationShellConfig::kDefaultLaunchDirectory};
  /// Provider client backed by the shell's longer-lived provider owner.
  services::VastProviderClient provider{};
  /// Path used when constructing the training worker launcher.
  std::filesystem::path training_executable{};
  /// Optional destination for diagnostics emitted by installed systems.
  services::RuntimeDiagnosticTarget runtime_diagnostics{};
  /// Borrowed DMA session shared with systems requiring application source memory.
  const mmltk::frameworks::gpu::DeviceDmaSession* source_memory{};
};

/// Build Explore with normalized parallelism and a settings-backed runtime factory. Keep settings
/// available throughout its lifetime.
[[nodiscard]] std::unique_ptr<ExploreSystem> make_shell_explore_system(
    SettingsSystem&, const ApplicationSystemConfiguration&,
    const mmltk::frameworks::gpu::DeviceExecution&, SystemEventSink<ExploreSystem::event_type> = {},
    VisualDiagnosticSink = {});

/// Own concrete systems and expose a composition of borrowed pointers for dispatch and shutdown.
class ApplicationSystemStorage final {
public:
  /// Consume a projected application event produced by an installed system.
  using EventSink = std::function<void(browser::SystemEvent)>;
  /// Report failure to maintain essential browser state.
  using ContinuitySink = std::function<void()>;
  /// Construct systems and attach event publishers. Failure to apply initial settings throws. Keep
  /// borrowed services and the optional visual queue alive through shutdown.
  ApplicationSystemStorage(ApplicationSystemConfiguration, EventSink, VisualDiagnosticSink = {},
                           ContinuitySink = {}, browser::VisualControlDelivery* = nullptr);
  /// Withdraw presentation notifications before destroying the retained system owners.
  ~ApplicationSystemStorage();
  /// Keep all installed pointers bound to this single storage instance.
  ApplicationSystemStorage(const ApplicationSystemStorage&) = delete;
  /// Prevent replacement of the systems while their callbacks borrow storage.
  ApplicationSystemStorage& operator=(const ApplicationSystemStorage&) = delete;
  /// Borrow the live dispatch composition whose slots refer to owned systems.
  [[nodiscard]] ApplicationSystems& application_systems() noexcept;
  /// Borrow the presentation owner used for browser admission and graphics shutdown.
  [[nodiscard]] PresentationSystem& presentation() noexcept;
  /// Borrow the capture owner for coordinated camera shutdown.
  [[nodiscard]] LiveSystem& live() noexcept;

private:
  /// Borrow a document only from a valid frame's exact source. Return an empty read for invalid or
  /// unavailable sources.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;
  /// Retain the event destination referenced by installed publishers.
  EventSink events_;
  /// Keep essential delivery failure handling available to system publishers.
  ContinuitySink continuity_;
  /// Publish the presentation target to visual callbacks only while the receiver is available.
  std::atomic<PresentationSystem*> presentation_notifications_{nullptr};
  /// Non-owning dispatch slots populated as each concrete owner is constructed.
  ApplicationSystems systems_{};
  /// Own persistent settings and setup state for dependent systems.
  std::unique_ptr<SettingsSystem> settings_;
  /// Retain the file-selection worker and its launch directory.
  std::unique_ptr<FileDialogSystem> file_dialog_;
  /// Manage the installed dataset operations used by the application.
  std::unique_ptr<DatasetSystem> dataset_;
  /// Own model selection and preparation services for the current composition.
  std::unique_ptr<ModelSystem> model_;
  /// Retain the training controller and its worker execution dependencies.
  std::unique_ptr<TrainingSystem> training_;
  /// Manage validation work and its visual output for presentation.
  std::unique_ptr<ValidationSystem> validation_;
  /// Own the controller that produces exported model artifacts.
  std::unique_ptr<ExportSystem> export_;
  /// Retain the prediction operation owner and its event publisher.
  std::unique_ptr<PredictSystem> predict_;
  /// Own the upscale worker warmed by ready Explore snapshots.
  std::unique_ptr<UpscaleSystem> upscale_;
  /// Retain dataset navigation and visual source state.
  std::unique_ptr<ExploreSystem> explore_;
  /// Keep capture and live processing available through graphics withdrawal.
  std::unique_ptr<LiveSystem> live_;
  /// Own annotation operations and the callbacks used to borrow source documents.
  std::unique_ptr<AnnotationSystem> annotation_;
  /// Fixed set of readers borrowing installed visual producers for presentation.
  std::array<VisualSourceReader, presentation_source_metadata.size() - 1U> source_readers_{};
  /// Retain the presentation consumer of the source readers and graphics writer.
  std::unique_ptr<PresentationSystem> presentation_;
};

/// Warm the borrowed upscale system for ready, idle Explore snapshots, requiring all slots only in
/// gallery mode. Forward every event and keep the upscale system alive while the sink can run.
[[nodiscard]] SystemEventSink<ExploreSystem::event_type> make_explore_upscale_event_sink(
    browser::ApplicationEventPublisher<&ApplicationSystems::explore, ApplicationSystems>,
    UpscaleSystem&);
}  // namespace mmltk::controller::shell
