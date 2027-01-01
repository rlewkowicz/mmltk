#include "backend/media/live/live_decision.h"
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/data/catalog/class_catalog.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "backend/media/live/samples/live_sample_collector.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/media/live/decision/live_detection_completion.h"
#include "backend/media/live/live_display_settings.h"
#include <cstdlib>
#include "backend/media/live/timing/live_display_timing.h"
#include "backend/media/live/live_analysis_measurement.h"
#include "backend/media/live/timing/live_performance_window.h"
#include "common/system/time_utils.h"
#include "common/types/generation.h"
#include "common/types/exception_message.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/subsystems/system/compute_intent_materializer.h"
#include "controller/presentation/runtime/workspace_input.h"
#include "live_system.h"
#include "live_algorithm.h"
#include "analysis/live_projection.h"
#include "analysis/live_analysis_configuration.h"
#include "controller/services/settings/settings_system.h"
#include "controller/contracts/settings/settings.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/subsystems/system/model_system.h"
#include "controller/subsystems/system/dataset_system.h"
#include "backend/data/compiled/compiled_format_limits.h"
#include "backend/data/compiled/compiled_image_geometry.h"
#include "controller/subsystems/export/export_system.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/presentation/visual/annotation_palette.h"
#include "controller/presentation/visual/visual_document.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/media/live/samples/live_training_sample.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include <chrono>
#include <exception>
#include <stop_token>
#include <concepts>
#include <format>
#include <meta>
#include <spdlog/spdlog.h>
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include <condition_variable>
#include <thread>
#include <algorithm>
#include <atomic>
#include <array>
#include <inplace_vector>
#include <iterator>
#include <limits>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "controller/contracts/compute.h"
import mmltk.common.logging.mmltk_logging;

namespace mmltk::controller {
/// Names the backend decisions, sampling and capture types orchestrated by Live.
namespace live = backend::media::live;

namespace {
/// Logs scalar performance observations with their capture session when tracing is enabled.
void trace_live_performance(const LiveCaptureFacts& facts,
                            const live::LivePerformance& performance) noexcept {
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    auto summary =
        std::format(R"({{"event":"live.performance.summary","session":{})", facts.identity.session);
    frameworks::reflection::visit_materialized_members<live::LivePerformance>(
        [&]<class Field>(const auto& field) {
          if constexpr (std::is_arithmetic_v<
                            std::remove_cvref_t<decltype(performance.*Field::pointer)>> &&
                        std::meta::reflect_constant(Field::pointer) !=
                            std::meta::reflect_constant(&live::LivePerformance::window_size))
            std::format_to(std::back_inserter(summary), R"(,"{}":{})", field.member_name,
                           performance.*Field::pointer);
        });
    summary.push_back('}');
    log.trace(std::string_view(summary));
  });
}

/// Combines session and source ordinal with generation and pixel revisions for timing.
frameworks::gpu::CaptureProduct capture_product(
    std::uint64_t session, std::uint64_t generation,
    const backend::media::capture::SourceArrival& arrival, std::uint64_t model_generation,
    std::uint64_t pixel_revision) noexcept {
  return {session, generation, arrival.ordinal, model_generation, pixel_revision};
}
}  // namespace

/// Retains the class catalog for each model slot independently of later selection.
using LiveSlotCatalogs =
    std::array<std::shared_ptr<const backend::data::catalog::ClassCatalog>, live::kLiveModelSlots>;

/// Keeps a published receiver image and its interpretation together across redraws.
struct LivePublishedSample final {
  /// Pins completed receiver pixels while this publication remains referenced.
  frameworks::gpu::SystemImageRuntime::CompletedOutput pixels;
  /// Carries the presentation identity and projected decisions for these pixels.
  LiveImageMetadata metadata;
  /// Holds the immutable analysis checkout until all sample readers finish.
  std::shared_ptr<const live::LiveAnalysisProduct> analysis;
  /// Reserves document identity for deferred scene construction.
  std::shared_ptr<LiveDocumentState> document;
  /// Preserves the selected decisions independently of subsequent display policy changes.
  std::shared_ptr<const live::LiveFrameDecisions> selection;
  /// Records the admitted model corresponding to this publication.
  std::optional<LiveReadyModel> model;
  /// Maintains the class mappings needed when inspecting this sample after replacement.
  LiveSlotCatalogs slot_catalogs{};
  /// Supplies the rendering choices and confidence used by document projection.
  live::LiveDisplaySettings display;
  /// Associates the producer pacing observation with this specific output.
  live::LivePacing pacing{};
  /// Retains the original capture ordinal and arrival timing.
  backend::media::capture::SourceArrival arrival{};
  /// Records producer completion time in nanoseconds for receiver timing.
  std::uint64_t produced_ns{};
};

LiveAnalysisRead::LiveAnalysisRead(std::shared_ptr<const LivePublishedSample> sample,
                                   frameworks::gpu::BorrowedImageProductReadView image) noexcept
    : sample_(std::move(sample)), image_(std::move(image)) {
}

bool LiveAnalysisRead::valid() const noexcept {
  return image_.valid() && sample_ && sample_->analysis && sample_->analysis->ready();
}

const VisualFrame& LiveAnalysisRead::frame() const noexcept {
  static const VisualFrame empty{};
  return sample_ ? sample_->metadata.frame : empty;
}

const std::optional<LiveReadyModel>& LiveAnalysisRead::model() const noexcept {
  static const std::optional<LiveReadyModel> empty;
  return sample_ ? sample_->model : empty;
}

const std::shared_ptr<const live::LiveFrameDecisions>& LiveAnalysisRead::selection()
    const noexcept {
  static const std::shared_ptr<const live::LiveFrameDecisions> empty;
  return sample_ ? sample_->selection : empty;
}

const live::LiveAnalysisProduct& LiveAnalysisRead::analysis() const {
  return *sample_->analysis;
}

bool LiveAnalysisRead::TrainingAvailable() const noexcept {
  return valid() && model() && selection() && analysis().completion() &&
         model()->generation == analysis().completion()->generation();
}

VisualDocumentRead LiveAnalysisRead::TakeDocument() && {
  if (!valid())
    return {};
  auto encoded = encode_visual_image_metadata(sample_->metadata);
  if (!encoded || !sample_->document)
    throw contracts::InvalidIntentError("Live image meaning cannot be encoded");
  auto document = sample_->document->Read(sample_->metadata.frame, *sample_->analysis,
                                          sample_->display.confidence);
  return {std::move(image_), std::move(document), std::move(encoded)};
}

/// Owns capture admission, ordered image work and synchronized review state.
class LiveSystem::Impl final {
  /// Validates workspace input against the current peer epoch.
  WorkspaceInput input_;

public:
  /// Registers capture continuation, collection notifications and background discovery and geometry
  /// workers.
  Impl(const VisualDeviceSettings settings, LiveRuntimeFactory factory,
       SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics,
       SettingsSystem* application_settings, ModelSystem* model,
       LiveNativeConfiguration configuration, DatasetSystem* dataset)
      : settings_(settings),
        application_settings_(application_settings),
        model_(model),
        dataset_(dataset),
        events_(std::move(events)),
        diagnostics_(diagnostics),
        configuration_(std::move(configuration)),
        admitted_device_(settings.device),
        worker_(
            settings.device,
            [this, factory = std::move(factory)](int ordinal, auto revisions) {
              auto device = settings_;
              device.device = ordinal;
              if (ordinal != settings_.device)
                device.numa_node = -1;
              return factory(device, configuration_, std::move(revisions));
            },
            [this](const std::exception_ptr failure) { Settle(failure, !worker_.HasRuntime()); }),
        discovery_([this](std::stop_token stop) { Discover(stop); }),
        geometry_worker_([this](std::stop_token stop) { ResolveGeometryChanges(stop); }) {
    if (!settings_.valid())
      throw contracts::InvalidIntentError("Live device settings are invalid");
    configuration_.samples =
        std::make_shared<live::LiveSampleCollector>([this](live::LiveCollectionState current) {
          {
            std::lock_guard lock(mutex_);
            if (shutting_down_ || current.revision < state_.collection.revision)
              return;
            // Materialize the entire replacement before touching the cached revision.
            static_assert(std::is_nothrow_move_assignable_v<live::LiveCollectionState>);
            if (current.revision != state_.collection.revision)
              state_.collection = live::LiveCollectionState(current);
          }
          // An intent or reconnect can already hold this revision. Only delivery
          // acknowledges the compact event to the collector.
          if (events_)
            events_(LiveCollectionChanged{std::move(current)});
        });
    if (application_settings_) {
      std::lock_guard lock(mutex_);
      ScheduleGeometry();
    }
    worker_.RegisterContinuation(
        [this](auto& runtime, const std::stop_token stop) { return Capture(runtime, stop); }, {},
        true);
  }

  /// Drains running work before borrowed service references can become invalid.
  ~Impl() { Shutdown(); }

  /// Starts an idle discovery request and rejects requests after shutdown begins.
  LiveVideoDevicesChanged RefreshVideoDevices() {
    std::scoped_lock lock(mutex_);
    if (shutting_down_)
      throw contracts::UnavailableError("Live device discovery is stopped");
    if (!devices_.refreshing && !state_.running) {
      ++devices_.revision;
      devices_.refreshing = true;
      discovery_ready_.notify_one();
    }
    return devices_;
  }

  /// Scans camera nodes off the state lock and suppresses cancelled results.
  void Discover(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (discovery_ready_.wait(lock, stop, [this] { return devices_.refreshing; }) &&
           !stop.stop_requested()) {
      lock.unlock();
      backend::media::capture::VideoDeviceInventory inventory;
      try {
        const auto selected =
            application_settings_
                ? application_settings_->snapshot().settings_state.workflows.live.video_device_path
                : std::string{};
        inventory = backend::media::capture::discover_video_devices(
            configuration_.video_device_directory, configuration_.capture_api, stop, selected);
      } catch (const std::exception& error) {
        inventory.error =
            std::string_view{error.what()}.substr(0, frameworks::reflection::kMaximumNameBytes);
      }
      lock.lock();
      if (stop.stop_requested())
        return;
      devices_.inventory = std::move(inventory);
      devices_.refreshing = false;
      ++devices_.revision;
      auto result = devices_;
      lock.unlock();
      Publish(std::move(result));
      lock.lock();
    }
  }

  /// Reports whether a running capture can still accept commands.
  bool ActiveCapture() const noexcept { return state_.running && !state_.cancellation_requested; }

  /// Clears pending crop edits and cancellation at the run boundary.
  void ResetCommands() noexcept {
    state_.crop_pending = false;
    edit_.reset();
    state_.cancellation_requested = false;
  }

  /// Updates the exposed frame and document together from one image.
  void InstallMetadata(const LiveImageMetadata& metadata) {
    state_.frame = metadata.frame;
    state_.document = metadata.document;
  }

  /// Carries source and size preferences forward while geometry resolution is outstanding.
  static LiveSaveGeometry PendingGeometry(const contracts::LiveSaveSelection& selected) {
    return {.source = selected.source,
            .explicit_bin = selected.explicit_bin,
            .size = selected.format.size};
  }

  /// Validates the rate denominator, camera bounds and GPU before scheduling a single run. Empty
  /// camera dimensions use configured defaults.
  LiveSnapshot Start(LiveStart request) {
    if (!request.rate_cap.denominator)
      throw contracts::InvalidIntentError("Live frame-rate denominator must be positive");
    if (request.source == LiveSource::VideoDevice) {
      if (request.extent == VisualExtent{})
        request.extent = {configuration_.capture_width, configuration_.capture_height};
      if (!request.extent.valid())
        throw contracts::InvalidIntentError("Live camera width and height must both be positive");
      if (request.extent.width > settings_.maximum_width ||
          request.extent.height > settings_.maximum_height)
        throw contracts::InvalidIntentError(
            "Live camera size " + std::to_string(request.extent.width) + "x" +
            std::to_string(request.extent.height) + " exceeds capture capacity " +
            std::to_string(settings_.maximum_width) + "x" +
            std::to_string(settings_.maximum_height));
    }
    request.rate_cap = request.rate_cap.normalized_cap();
    auto device = settings_.device;
    std::uint64_t settings_revision{};
    contracts::LiveViewState live_settings;
    LiveSaveGeometry geometry{};
    if (application_settings_) {
      application_settings_->require_loaded();
      auto installed = application_settings_->snapshot();
      device = installed.settings_state.workflows.live.request.device_id;
      if (std::ranges::none_of(installed.cuda_devices,
                               [device](const auto& gpu) { return gpu.ordinal == device; }))
        throw contracts::UnavailableError("Live CUDA GPU " + std::to_string(device) +
                                          " is unavailable");
      geometry = PendingGeometry(contracts::live_save_selection(installed.settings_state, {}));
      settings_revision = installed.revision;
      live_settings = std::move(installed.settings_state.workflows.live);
    }
    LiveCaptureStart capture{
      request, std::move(live_settings.video_device_path), live_settings.capture_crop,
      application_settings_ ? std::move(live_settings.capture_regions)
                            : std::vector<backend::media::live::LiveCropPlacement>{},
      live_settings.capture_transport};
    const auto initial_capture = LiveCaptureFacts::initial(request.source, capture.crop_placements);
    std::scoped_lock state_lock(mutex_);
    if (shutting_down_)
      throw contracts::UnavailableError("Live is shutting down");
    if (state_.running)
      throw contracts::BusyError("Live is already running");
    LiveTelemetry admission{.revision = state_.revision};
    if (!TryAdvanceRevision(admission))
      throw contracts::FailedError("Live observation revision exhausted");
    std::stop_source next_stop;
    auto crops = application_settings_ ? application_settings_->StartCrops(
                                             settings_revision, initial_capture.protected_slots)
                                       : nullptr;
    if (!worker_.SubmitDiscrete(
            [this, request = std::move(capture), stop = next_stop.get_token()](
                mmltk::frameworks::gpu::SystemImageRuntime& runtime,
                const std::stop_token) mutable -> detail::VisualRuntimeOwner::Notification {
              auto* const algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
              if (algorithm == nullptr)
                throw std::runtime_error("Live capture data plane is unavailable");
              algorithm->SetOutputAvailableSink(
                  [this] { static_cast<void>(worker_.NotifyContinuation()); });
              try {
                qualification_ = application_settings_ && request.source != LiveSource::Phone
                                     ? application_settings_->BeginCapture()
                                     : nullptr;
                if (stop.stop_requested())
                  return [this] {
                    Settle();
                  };
                if (qualification_ &&
                    (configuration_.fixture_origin || configuration_.retained_reader_document ||
                     !configuration_.screen_bus_address.empty() ||
                     configuration_.capture_api.ioctl || configuration_.capture_api.context ||
                     configuration_.capture_api.host_storage_released ||
                     std::getenv("MMLTK_QUALIFY_CAPTURE")))
                  throw std::runtime_error("Fixture capture cannot verify an application route");
                request.qualification = qualification_;
                algorithm->Start(request, {}, stop);
              } catch (...) {
                const auto failure = std::current_exception();
                const auto& stopped = algorithm->Stop();
                if (!stopped.retirement.ok())
                  throw std::runtime_error(visual_failure_detail(failure, "Live startup failed") +
                                           "; " + describe_capture_status(stopped.retirement));
                return [this, failure] {
                  Settle(failure);
                };
              }
              if (stop.stop_requested())
                return FinishCapture(runtime, *algorithm, FinishReason::Stop);
              bool migrated_frame = false;
              std::shared_ptr<const LivePublishedSample> previous_sample;
              {
                std::scoped_lock lock(mutex_);
                previous_sample = committed_;
              }
              const auto previous = preview_ ? preview_->pixels
                                    : previous_sample
                                        ? previous_sample->pixels
                                        : frameworks::gpu::SystemImageRuntime::CompletedOutput{};
              if (previous.valid() && !runtime.Completed().valid()) {
                // Migrate the selected stopped surface before admitting another frame.
                static_cast<void>(runtime.CopyFrom(previous.Borrow()));
                auto migrated = runtime.Completed();
                std::shared_ptr<LivePublishedSample> sample;
                if (!preview_) {
                  sample = std::make_shared<LivePublishedSample>(*previous_sample);
                  sample->pixels = migrated;
                  sample->metadata.frame.revision = migrated.revision();
                  if (sample->document) {
                    auto document = std::make_shared<LiveDocumentState>(sample->metadata.frame);
                    sample->metadata.document = document->facts();
                    sample->document = std::move(document);
                  }
                }
                if (!ClaimStartup())
                  return FinishCapture(runtime, *algorithm, FinishReason::Stop);
                std::scoped_lock lock(mutex_);
                if (sample) {
                  // An exact Hold may have reselected this surface while its pixels migrated.
                  sample->selection = committed_->selection;
                  committed_ = std::move(sample);
                  if (held_)
                    Pin(committed_, false);
                  InstallMetadata(committed_->metadata);
                } else {
                  preview_->pixels = std::move(migrated);
                  preview_->metadata.frame.revision = preview_->pixels.revision();
                  InstallMetadata(preview_->metadata);
                }
                AdvanceRevision();
                migrated_frame = true;
              } else if (!ClaimStartup()) {
                return FinishCapture(runtime, *algorithm, FinishReason::Stop);
              }
              rate_cap_ = request.rate_cap;
              static_cast<void>(worker_.NotifyContinuation());
              if (migrated_frame)
                return [this] {
                  Publish(LiveChanged{snapshot()});
                };
              return {};
            },
            [this] { Settle(); }, false, device)) {
      throw contracts::BusyError("Live is already running");
    }
    crop_session_ = std::move(crops);
    ReleaseHold();
    following_refresh_ = false;
    admitted_device_ = device;
    state_.running = true;
    capture_started_ = false;
    settings_changed_ = true;
    state_.capture = initial_capture;
    if (application_settings_) {
      state_.save_geometry = std::move(geometry);
      reset_geometry_ = true;
      ScheduleGeometry();
    }
    ResetProcessing(true);
    state_.performance = {};
    ClearModel();
    ResetCommands();
    run_stop_ = std::move(next_stop);
    state_.lifecycle_revision = state_.revision = admission.revision;
    return state_;
  }

  /// Claims worker admission only if cancellation has not already won.
  bool ClaimStartup() noexcept {
    std::scoped_lock lock(mutex_);
    if (state_.cancellation_requested || !worker_.TryCompleteActiveWork())
      return false;
    capture_started_ = true;
    return true;
  }

  /// Validates crop transitions and lets cancellation withdraw an outstanding correction.
  LiveSnapshot Edit(LiveCropCommand command) {
    std::scoped_lock lock(mutex_);
    if (!ActiveCapture())
      throw contracts::UnavailableError("Live capture is unavailable");
    const bool cancel = std::holds_alternative<backend::media::live::CancelLiveCrop>(command);
    // A cancellation can still withdraw a pending correction. The immutable
    // rejected layout remains in the editor if that correction never commits.
    if (state_.crop_pending) {
      if (!cancel)
        throw contracts::BusyError("Live crop change is pending");
    } else if (auto status = state_.capture.check(command); !status.ok()) {
      if (status.code == backend::media::capture::StatusCode::kInvalidArgument)
        throw contracts::InvalidIntentError(status.message);
      throw contracts::UnavailableError(status.message);
    }
    QueueEdit(std::move(command));
    return state_;
  }

  /// Reserves crop settings and replaces the previous command with a fresh withdrawal token.
  void QueueEdit(LiveCropCommand command) {
    std::stop_source next;
    if (application_settings_) {
      if (const auto* crop = std::get_if<LiveCrop>(&command))
        application_settings_->ReserveCrops(crop->routes, crop->live_membership_version);
      else if (std::holds_alternative<live::UndoLiveCrop>(command))
        application_settings_->ReserveCrops(state_.capture.previous_routes, std::nullopt);
    }
    static_cast<void>(edit_stop_.request_stop());
    edit_stop_ = std::move(next);
    edit_ = std::move(command);
    state_.crop_pending = true;
    RequestView();
    AdvanceRevision();
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Releases review state and signals run cancellation outside the state lock.
  LiveSnapshot Stop() noexcept {
    bool request_stop = false;
    std::stop_source stop{std::nostopstate};
    LiveSnapshot result;
    {
      std::scoped_lock lock(mutex_);
      if (ActiveCapture()) {
        ReleaseHold();
        StopCollectionLocked();
        state_.cancellation_requested = true;
        ClearModel();
        TryAdvanceRevision(state_);
        request_stop = true;
        stop = run_stop_;
      }
      result = state_;
    }
    if (request_stop) {
      static_cast<void>(stop.request_stop());
      if (!worker_.RequestActiveStop())
        static_cast<void>(worker_.NotifyContinuation());
    }
    return result;
  }

  /// Schedules destination resolution for collection or withdraws the outstanding start.
  LiveSnapshot Collection(bool start) {
    std::lock_guard lock(mutex_);
    if (shutting_down_)
      throw contracts::UnavailableError("Live is shutting down");
    if (start) {
      if (!application_settings_ || !ActiveCapture() || !state_.admitted_model ||
          state_.capture.mode != LiveCaptureMode::Processing)
        throw contracts::UnavailableError(
            "Collection requires a processing capture and an admitted model");
      configuration_.samples->PrepareStart();
      start_collection_ = true;
      reset_geometry_ = true;
      ScheduleGeometry();
      state_.collection = configuration_.samples->state();
    } else {
      StopCollectionLocked();
    }
    AdvanceRevision();
    return state_;
  }

  /// Blocks on the running flag until capture settlement is visible.
  void WaitForCaptureStop() noexcept {
    std::unique_lock lock(mutex_);
    settled_.wait(lock, [this] { return !state_.running; });
  }

  /// Joins background workers before releasing image reads and finishing retirement.
  void Shutdown() noexcept {
    {
      std::scoped_lock lock(mutex_);
      shutting_down_ = true;
    }
    if (geometry_worker_.joinable()) {
      geometry_worker_.request_stop();
      geometry_worker_.join();
    }
    if (discovery_.joinable())
      discovery_.request_stop();
    static_cast<void>(Stop());
    if (discovery_.joinable())
      discovery_.join();
    WaitForCaptureStop();
    configuration_.samples->Shutdown();
    worker_.StopAndWait();
    ReleaseFramesForRetirement();
    worker_.FinishStoppedRetirement();
  }

  /// Requests that the next capture continuation consume updated settings.
  bool settings_changed_{};
  /// Shares the currently selected slot configurations with active preparation callbacks.
  std::shared_ptr<const LiveAnalysisConfiguration> installed_;

  /// Samples capture controls and collection progress under the same state lock.
  LiveSnapshot snapshot() {
    std::scoped_lock lock(mutex_);
    state_.collection = configuration_.samples->state();
    return state_;
  }

  /// Delivers a transient observation through the guarded event path.
  void PublishTelemetry(const LiveTelemetry& value) noexcept { Publish(event_type{value}); }

  /// Suppresses future visual deliveries after the event sink throws.
  void Publish(event_type event) noexcept {
    if (!events_ || visual_events_failed_.load(std::memory_order_relaxed))
      return;
    try {
      events_(std::move(event));
    } catch (...) {
      visual_events_failed_.store(true, std::memory_order_relaxed);
    }
  }

  /// Clears run state, finishes qualification and wakes waiters before reporting the outcome.
  void Settle(std::exception_ptr failure = {}, bool retired = false,
              bool clean_stop = false) noexcept {
    if (retired) {
      ReleaseFramesForRetirement();
      failure =
          frameworks::gpu::combine_image_failures(failure, worker_.FinishDeferredRetirement());
    }
    std::shared_ptr<frameworks::gpu::CaptureQualification> verification;
    LiveSnapshot settled;
    int device;
    {
      std::scoped_lock lock(mutex_);
      if (!state_.running && !(retired && state_.frame.valid()))
        return;
      device = admitted_device_;
      verification = std::move(qualification_);
      ReleaseHold();
      StopCollectionLocked();
      state_.running = false;
      crop_session_.reset();
      state_.capture.protected_slots = {};
      state_.capture.phone_pairing.clear();
      state_.capture.phone_fingerprint.clear();
      capture_started_ = false;
      state_.capture.route_verified = false;
      if (failure) {
        state_.capture.mode = LiveCaptureMode::Failed;
        state_.capture.transport_refusal =
            visual_failure_detail(failure, "Live transport failed").substr(0, 512);
      }
      if (retired) {
        state_.frame = {};
        state_.document = {};
      }
      installed_.reset();
      ClearModel();
      ResetCommands();
      TryAdvanceRevision(state_);
      settled = state_;
    }
    if (verification)
      verification->finish(clean_stop && !failure);
    settled_.notify_all();
    if (failure) {
      auto detail = visual_failure_detail(failure, "Live operation failed");
      common::logging::report_fatal("Live capture", detail);
      report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Live, device, detail);
      Publish(event_type{LiveFailed{std::move(settled), std::move(detail)}});
    } else
      Publish(event_type{LiveChanged{std::move(settled)}});
  }

  /// Reschedules save geometry and requests redraws for changed held display settings.
  void SettingsChanged() noexcept {
    std::scoped_lock lock(mutex_);
    if (shutting_down_)
      return;
    ScheduleGeometry();
    if (!state_.running)
      return;
    settings_changed_ = true;
    if (held_ && application_settings_) {
      const auto current = application_settings_->snapshot();
      if (current.settings_state.workflows.live.display != desired_display_ ||
          (held_->selection && current.live_policy_version != sampled_settings_version_)) {
        desired_display_ = current.settings_state.workflows.live.display;
        sampled_settings_version_ = current.live_policy_version;
        AdvanceRevision();
        RequestView();
      }
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Advances effective policy identity and clears previews whose layer disappeared.
  void InstallPolicyReceipt(std::optional<LivePolicyCandidate> preview) {
    AdvanceRevision();
    if (state_.view.preview.view != live::LiveAssistView::Off &&
        state_.view.preview.view != live::LiveAssistView::Combined) {
      const auto installed =
          preview ? LivePolicyCandidate{} : application_settings_->live_policy_candidate();
      const auto& layers = preview ? preview->policy.layers : installed.policy.layers;
      if (!live::live_layer_position(layers, state_.view.preview.layer))
        state_.view.preview = {};
    }
    if (!preview)
      last_preview_edit_.reset();
    preview_policy_ = std::move(preview);
    state_.policy_revision = state_.revision;
    RequestView();
    settings_changed_ = true;
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Wakes the geometry resolver with a newer request when settings exist.
  void ScheduleGeometry() noexcept {
    if (!application_settings_)
      return;
    ++geometry_request_;
    geometry_ready_.notify_one();
  }

  /// Resolves save preferences against committed crop geometry and active regions.
  contracts::LiveSaveSelection CurrentSaveSelection(
      const contracts::GuiSettingsState& settings) const {
    const auto& capture = state_.capture;
    const auto regions =
        capture.full_source ? std::span<const VisualRegion>{} : std::span{capture.regions};
    return contracts::live_save_selection(
        settings, {capture.committed.width, capture.committed.height}, regions);
  }

  /// Builds the immutable nonpreview mapping used to verify detection completions.
  static LiveFrameGeometry ProcessingGeometry(const LiveCaptureFacts& facts) {
    LiveFrameGeometry admitted{facts.source, facts.identity, facts.source_extent, facts.committed,
                               false};
    admitted.crop_regions.assign_range(facts.regions);
    return admitted;
  }

  /// Refuses pending learning selections and mismatched source layouts before sample use.
  void CheckLearningCrop(const LiveFrameGeometry& capture) const {
    if (!application_settings_)
      return;
    const auto current = CurrentSaveSelection(application_settings_->snapshot().settings_state);
    if (!current.learning_crop && !review_selection_.learning_crop)
      return;
    if (current != review_selection_ ||
        state_.save_geometry.phase == LiveSaveGeometryPhase::Pending)
      throw contracts::BusyError("Live is resolving the learning crop");
    if (!state_.save_geometry.Ready())
      throw contracts::InvalidIntentError(state_.save_geometry.detail);
    if (capture != ProcessingGeometry(state_.capture))
      throw contracts::InvalidIntentError(
          "The selected Live frame belongs to a different crop layout");
  }

  /// Resolves changed destinations asynchronously and discards superseded or cancelled results.
  void ResolveGeometryChanges(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    std::uint64_t observed{};
    std::optional<contracts::LiveSaveSelection> previous;
    while (geometry_ready_.wait(lock, stop, [&] { return geometry_request_ != observed; }) &&
           !stop.stop_requested()) {
      observed = geometry_request_;
      const auto current = [this, &stop, observed] {
        return !stop.stop_requested() && observed == geometry_request_;
      };
      if (std::exchange(reset_geometry_, false))
        previous.reset();
      lock.unlock();
      const auto settings = application_settings_->snapshot();
      lock.lock();
      const auto selected = CurrentSaveSelection(settings.settings_state);
      if (previous && selected == *previous)
        continue;
      if (!current())
        continue;
      previous.reset();
      configuration_.samples->ResolveDestination();
      state_.save_geometry = PendingGeometry(selected);
      AdvanceRevision();
      auto pending = state_;
      lock.unlock();
      Publish(LiveChanged{std::move(pending)});
      auto geometry = ResolveSaveGeometry(selected);
      lock.lock();
      if (!current())
        continue;
      if (CurrentSaveSelection(application_settings_->snapshot().settings_state) != selected) {
        ScheduleGeometry();
        continue;
      }
      previous = selected;
      const auto start = std::exchange(start_collection_, false);
      if (geometry.Ready()) {
        live::LiveSampleDestination destination{
          selected.destination, geometry.source.compiled_source, selected.format.size,
          geometry.extent, geometry.resize};
        destination.learning_crop = selected.learning_crop;
        if (selected.learning_crop)
          destination.profile_for_crop = learning_crop_profile;
        configuration_.samples->Configure(destination, {}, [this, selected, destination] {
          const auto actual = ResolveSaveGeometry(selected);
          if (!actual.Ready() || actual.extent != destination.extent ||
              actual.resize != destination.resize)
            throw std::runtime_error(
                actual.detail.empty() ? "Selected dataset geometry changed before segment admission"
                                      : actual.detail);
        });
        if (start) {
          try {
            configuration_.samples->Start(catalog_);
          } catch (const std::exception& e) {
            configuration_.samples->Reject(e.what());
          }
        }
      } else {
        configuration_.samples->Configure({}, geometry.detail);
        if (start)
          configuration_.samples->Reject(geometry.detail);
      }
      state_.collection = configuration_.samples->state();
      review_selection_ = selected;
      state_.save_geometry = std::move(geometry);
      AdvanceRevision();
      auto update = state_;
      lock.unlock();
      Publish(LiveChanged{std::move(update)});
      lock.lock();
    }
  }

  /// Samples installed settings while holding the preview and its edit revision stable.
  LivePolicyRead EffectivePolicy() const;

  /// Borrows the draft only while its installed policy version still matches.
  const live::LiveDetectionPolicy* PreviewLocked(std::uint64_t installed_version) const noexcept {
    return preview_policy_ && preview_policy_->version == installed_version
               ? &preview_policy_->policy
               : nullptr;
  }

  /// Overlays a compatible preview onto one coherent settings sample under lock.
  LivePolicyRead PolicyFromInstalled(LivePolicyCandidate installed) const {
    if (const auto* preview = PreviewLocked(installed.version))
      installed.policy = *preview;
    return {installed.version, state_.policy_revision, installed.inherited_confidence,
            std::move(installed.policy)};
  }

  /// Resolves target pixel dimensions and resize mode, bounding any refusal diagnostic.
  LiveSaveGeometry ResolveSaveGeometry(const contracts::LiveSaveSelection&) const;

  /// Builds cancellable slot preparation callbacks that report progress only while current.
  std::shared_ptr<const LiveSlotConfiguration> ConfigureSlot(LiveModelSelection selection,
                                                             std::uint32_t id, int device) {
    auto next = std::make_shared<LiveSlotConfiguration>();
    next->model = std::move(selection);
    next->prepare = [this, device, id, weak = std::weak_ptr<const LiveSlotConfiguration>{next}](
                        backend::ml::runtime::BorrowedCommandStream stream, std::stop_token stop) {
      const auto current = weak.lock();
      if (!current)
        throw std::runtime_error("Live model configuration expired");
      const auto& request = current->model;
      if (!model_)
        throw std::runtime_error("Live model acquisition is unavailable");
      const auto current_preparation = [&] {
        return !stop.stop_requested() && ActiveCapture() && installed_ &&
               current == installed_->slots[id];
      };
      const auto progress = [&](const contracts::ModelProgress& value) {
        if (!value.valid())
          throw std::runtime_error("Invalid model preparation progress");
        {
          std::scoped_lock lock(mutex_);
          if (!current_preparation())
            return;
          prepared_[id].progress = value;
        }
        static_cast<void>(worker_.NotifyContinuation());
      };
      auto acquired = model_->Acquire(request.selection, device, stop, progress);
      AdmittedModelArtifact input{
        .request = subsystems::system::ComputeIntentMaterializer::ModelArtifact(
            acquired.selection.key, acquired.selection.artifact),
        .installed = std::move(acquired.evidence),
        .deployment = std::move(acquired.selection.deployment)};
      auto prepared = ExportSystem::Prepare(
          std::move(input), request.engine, device, stream, stop,
          [&](const contracts::ComputeProgress& value) {
            progress({.stage = contracts::ModelProgressStage::PreparingEngine,
                      .activity = value.status,
                      .completed = value.completed,
                      .total = value.total,
                      .total_known = value.total != 0});
          },
          request.deployment);
      {
        std::lock_guard lock(mutex_);
        if (current_preparation()) {
          prepared_[id].task = acquired.selection.task;
          prepared_[id].precision = prepared.deployment;
        }
      }
      return prepared;
    };
    return next;
  }

  /// Reconciles requested slot identities with reusable preparations before replacing providers.
  void InstallModels(LiveAlgorithm& algorithm, const contracts::LiveViewState& live, int device) {
    if (!live.enable_model && !installed_)
      return;
    const auto phase = algorithm.ModelState().phase;
    const bool retain =
        live.enable_model || phase == LiveModelPhase::Ready || phase == LiveModelPhase::Disabled;
    LiveAnalysisConfiguration configuration;
    if (retain) {
      const auto slots = live.model_slots();
      if (!slots)
        throw contracts::InvalidIntentError("Invalid Live model slots");
      for (std::uint32_t id = 0; id < slots->size(); ++id) {
        const auto* model = (*slots)[id];
        if (!model)
          continue;
        auto selection = contracts::live_model_selection(*model);
        const auto prior = installed_ ? installed_->slots[id] : nullptr;
        if (prior && prior->model == selection)
          configuration.slots[id] = prior;
        else if (live.enable_model)
          configuration.slots[id] = ConfigureSlot(std::move(selection), id, device);
      }
      if (installed_ && installed_->slots == configuration.slots)
        return;
    }
    auto next = live.enable_model
                    ? std::make_shared<const LiveAnalysisConfiguration>(std::move(configuration))
                    : nullptr;
    {
      std::lock_guard lock(mutex_);
      for (std::size_t id = 0; id < prepared_.size(); ++id)
        if ((installed_ ? installed_->slots[id].get() : nullptr) !=
            (next ? next->slots[id].get() : nullptr))
          prepared_[id] = {};
      installed_ = next;
    }
    algorithm.ReplaceModel(std::move(next));
  }

  /// Applies changed cadence, model selection and policy to the admitted GPU.
  void ApplySettings(LiveAlgorithm& algorithm, int device) {
    if (!application_settings_)
      return;
    {
      std::scoped_lock lock(mutex_);
      if (!std::exchange(settings_changed_, false))
        return;
    }
    auto installed_settings = application_settings_->snapshot();
    auto& settings = installed_settings.settings_state;
    settings.workflows.live.request.device_id = device;
    settings.workflows.live.share_device();
    const auto& live = settings.workflows.live;
    if (const auto cap = live.rate_cap.normalized_cap(); rate_cap_ != cap) {
      algorithm.SetRateCap(cap);
      rate_cap_ = cap;
    }
    InstallModels(algorithm, live, device);
    const auto display = live.display;
    std::shared_ptr<const LivePolicyRead> effective;
    live::LiveViewRequest view;
    bool following;
    {
      std::lock_guard lock(mutex_);
      const auto version = installed_settings.live_policy_version;
      const auto edit = state_.policy_revision;
      if (held_ && applied_policy_ &&
          (!applied_policy_->SameVersions(version, edit) || desired_display_ != display) &&
          held_attempt_ == state_.view.revision)
        RequestView();
      desired_display_ = display;
      sampled_settings_version_ = version;
      applied_display_ = display;
      applied_enabled_ = live.enable_model;
      if (!applied_policy_ || !applied_policy_->SameReceipt(version, edit, display.confidence)) {
        applied_policy_ = std::make_shared<const LivePolicyRead>(PolicyFromInstalled(
            {version, display.confidence, std::move(settings.workflows.live.policy)}));
      }
      effective = applied_policy_;
      view = held_ ? live::LiveViewRequest{} : state_.view;
      following = state_.hold == LiveHoldPhase::Following;
    }
    algorithm.ConfigurePolicy(std::move(effective), std::move(view));
    algorithm.ConfigureModel(live.enable_model, display, following);
  }

  /// Advances observation identity without wrapping, optionally advancing lifecycle identity too.
  static bool TryAdvanceRevision(LiveTelemetry& observation, bool lifecycle = true) noexcept {
    const auto next = common::types::next_generation(observation.revision);
    if (!next)
      return false;
    observation.revision = *next;
    if (lifecycle)
      observation.lifecycle_revision = *next;
    return true;
  }

  /// Throws on revision exhaustion when updating a supplied observation.
  static void AdvanceRevision(LiveTelemetry& observation, bool lifecycle) {
    if (!TryAdvanceRevision(observation, lifecycle))
      throw std::overflow_error("Live observation revision exhausted");
  }

  /// Advances both the current observation and control lifecycle revisions.
  void AdvanceRevision() { AdvanceRevision(state_, true); }

  /// Produces newer transient telemetry while retaining the current control revision.
  LiveTelemetry AdvanceTelemetry() {
    AdvanceRevision(state_, false);
    return static_cast<const LiveTelemetry&>(state_);
  }

private:
  friend class LiveSystem;

  /// Resets processing timing and clears session history only for a new run.
  void ResetProcessing(bool new_session = false) noexcept {
    producer_ = {};
    if (new_session) {
      producer_watermark_ = {};
      receiver_timing_ = {};
    } else {
      receiver_timing_.reset_processing();
    }
  }

  /// Combines producer completion statistics with receiver timing in the outgoing observation.
  void MergePerformance(live::LivePerformance& performance) const noexcept {
    producer_.merge_producer(performance);
    receiver_timing_.merge(performance);
  }

  /// Withdraws deferred collection startup and snapshots the stopped collector.
  void StopCollectionLocked() {
    start_collection_ = false;
    configuration_.samples->Stop();
    state_.collection = configuration_.samples->state();
  }

  /// Drops held, committed and preview references before runtime retirement.
  void ReleaseFramesForRetirement() {
    std::lock_guard lock(mutex_);
    ReleaseHold();
    committed_.reset();
    preview_.reset();
  }

  /// Discards model progress, catalog references and admission diagnostics together.
  void ClearModel() {
    state_.model_phase = LiveModelPhase::Disabled;
    state_.admitted_model.reset();
    state_.model_slots.clear();
    state_.catalog = {};
    catalog_ = {};
    slot_catalogs_ = {};
    state_.model_progress = {};
    prepared_ = {};
    model_error_.clear();
  }

  /// Allocates a catalog revision and records training eligibility errors for inspection.
  [[nodiscard]] static LiveCatalogFact CatalogFact(
      const backend::ml::runtime::AnalysisCatalog& catalog, std::uint64_t& revision) {
    const auto rows = catalog.domain == backend::data::catalog::ClassReferenceDomain::Foreground &&
                              catalog.catalog
                          ? catalog.catalog->size()
                          : catalog.output_slots;
    LiveCatalogFact fact{++revision, catalog.domain, static_cast<std::uint32_t>(rows)};
    try {
      live::LiveSampleCollector::RequireCatalog(catalog);
    } catch (const std::invalid_argument& error) {
      fact.save_error = std::string_view(error.what()).substr(0, kVisualFailureByteCapacity);
    }
    return fact;
  }

  /// Collects shared class catalogs from ready model slots only.
  static LiveSlotCatalogs SlotCatalogs(const LiveModelState& model) noexcept {
    LiveSlotCatalogs result{};
    for (std::size_t id = 0; id < model.slots.size(); ++id)
      if (model.slots[id].phase == LiveModelPhase::Ready)
        result[id] = model.slots[id].catalog.catalog;
    return result;
  }

  /// Stores controller preparation results awaiting backend model admission.
  struct PreparedSlot {
    /// Tracks validated acquisition and engine preparation progress.
    contracts::ModelProgress progress{};
    /// Identifies the task reported by model acquisition once preparation succeeds.
    std::optional<backend::models::rfdetr::ModelTask> task;
    /// Retains optional deployment evidence returned by engine preparation.
    std::optional<backend::models::rfdetr::DeploymentArtifactFact> precision;
  };

  /// Groups a proposed model status change with the catalogs supporting it.
  struct ModelObservation {
    /// Remains empty when the observed model state requires no publication.
    std::optional<LiveSnapshot> snapshot;
    /// Carries slot mappings to install alongside the proposed status.
    LiveSlotCatalogs catalogs;
  };

  /// Detects model transitions and preserves resident classes for correcting rejected crops.
  ModelObservation ObserveModel(const LiveModelState& model,
                                std::uint64_t& catalog_revision) const {
    /// Joins one installed selection with backend status and preparation results.
    struct Slot {
      /// Indexes this slot in configuration, preparation and class mapping arrays.
      std::uint32_t id;
      /// Borrows the installed slot selection during model observation.
      const LiveSlotConfiguration& configuration;
      /// Refers to this slot in the sampled backend model state.
      const live::LiveModelSlotState& status;
      /// Supplies controller progress and deployment facts for comparison.
      const PreparedSlot& prepared;
      /// Marks a slot ready for display when backend admission and the prepared task are both
      /// available.
      bool ready;

      /// Checks whether the previous publication still covers all observable slot facts.
      bool Matches(const LiveSlotStatus& previous, const LiveSlotCatalogs& catalogs) const {
        if (id != previous.slot || status.phase != previous.phase ||
            ready != previous.admitted_model.has_value())
          return false;
        if (status.error != previous.error &&
            visual_failure_detail({}, status.error) != previous.error)
          return false;
        if (status.phase == LiveModelPhase::Preparing && prepared.progress != previous.progress)
          return false;
        return !ready || (catalogs[id] == status.catalog.catalog &&
                          *prepared.task == previous.admitted_model->task &&
                          status.has_masks == previous.admitted_model->has_masks &&
                          status.has_keypoints == previous.admitted_model->has_keypoints);
      }
    };

    const auto& admitted = state_.admitted_model;
    bool changed =
        state_.model_phase != model.phase || model_error_ != model.error ||
        (admitted &&
         (admitted->generation != model.generation || admitted->has_masks != model.has_masks ||
          admitted->has_keypoints != model.has_keypoints || admitted->dispatch != model.dispatch ||
          catalog_ != model.catalog));
    std::inplace_vector<Slot, live::kLiveModelSlots> slots;
    for (std::uint32_t id = 0; installed_ && id < model.slots.size(); ++id) {
      const auto& configuration = installed_->slots[id];
      if (!configuration)
        continue;
      const auto& status = model.slots[id];
      const auto& prepared = prepared_[id];
      const auto index = slots.size();
      const auto& slot = slots.emplace_back(Slot{id, *configuration, status, prepared,
                                                 model.phase == LiveModelPhase::Ready &&
                                                     status.phase == LiveModelPhase::Ready &&
                                                     prepared.task.has_value()});
      changed = changed || index >= state_.model_slots.size() ||
                !slot.Matches(state_.model_slots[index], slot_catalogs_);
    }
    if (!changed && slots.size() == state_.model_slots.size())
      return {};
    auto catalogs = SlotCatalogs(model);
    auto observed = state_;
    observed.model_phase = model.phase;
    observed.model_progress = {};
    observed.admitted_model.reset();
    observed.model_slots.clear();
    observed.model_slots.reserve(slots.size());
    for (const auto& [id, configuration, slot, prepared, ready] : slots) {
      auto& status = observed.model_slots.emplace_back();
      status.slot = id;
      status.phase = slot.phase;
      status.error = visual_failure_detail({}, slot.error);
      if (slot.phase == LiveModelPhase::Preparing) {
        status.progress = prepared.progress;
        if (observed.model_progress.stage == contracts::ModelProgressStage::Idle)
          observed.model_progress = status.progress;
      }
      if (!ready)
        continue;
      status.admitted_model =
          LiveReadyModel{configuration.model, *prepared.task,     model.generation, slot.has_masks,
                         slot.has_keypoints,  prepared.precision, model.dispatch};
      if (!observed.admitted_model)
        observed.admitted_model = status.admitted_model;
    }
    if (observed.admitted_model) {
      observed.admitted_model->has_masks = model.has_masks;
      observed.admitted_model->has_keypoints = model.has_keypoints;
    }
    // A rejected crop can still be corrected against the resident class names.
    if (observed.admitted_model ||
        (model.phase == LiveModelPhase::Failed && model.catalog.catalog)) {
      if (!admitted || admitted->generation != model.generation || catalog_ != model.catalog ||
          slot_catalogs_ != catalogs)
        observed.catalog = CatalogFact(model.catalog, catalog_revision);
    } else {
      observed.catalog = {};
    }
    return {std::move(observed), std::move(catalogs)};
  }

  /// Returns a borrowed initial completion only for the matching active model and crop.
  [[nodiscard]] static const live::LiveDetectionCompletion* ProducerCompletion(
      const LivePublishedSample& sample, const LiveCaptureFacts& facts) noexcept {
    const auto& completion = sample.analysis->completion();
    if (!completion || !sample.analysis->analyzed() || !completion->initial() ||
        !completion->refusal().empty() || !sample.model ||
        sample.model->generation != completion->generation())
      return nullptr;
    const auto id = completion->capture_frame();
    if (!id.valid() || id.session != facts.identity.session || !completion->frame().valid() ||
        completion->frame() != sample.analysis->frame())
      return nullptr;
    const auto admitted = ProcessingGeometry(facts);
    if (facts.mode != LiveCaptureMode::Processing ||
        !facts.committed.fits_within(facts.source_extent) ||
        sample.metadata.frame.extent !=
            VisualExtent{facts.committed.width, facts.committed.height} ||
        completion->capture() != admitted || sample.metadata.capture != admitted)
      return nullptr;
    return completion.get();
  }

  /// Detects a change in admitted generation including loss of the model.
  bool GenerationChanged(const LiveSnapshot& next) const noexcept {
    return (next.admitted_model ? next.admitted_model->generation : 0) !=
           (state_.admitted_model ? state_.admitted_model->generation : 0);
  }

  /// Installs class mappings and error text consistent with the published catalog revision.
  void InstallModelMeaning(const LiveModelState& model, LiveSlotCatalogs catalogs,
                           std::string error) noexcept {
    catalog_ = state_.catalog.revision ? model.catalog : backend::ml::runtime::AnalysisCatalog{};
    slot_catalogs_ = state_.catalog.revision ? std::move(catalogs) : LiveSlotCatalogs{};
    model_error_ = std::move(error);
  }

  /// Selects failure delivery for failed model phases or explicit model errors.
  static event_type ModelEvent(LiveSnapshot observed, const std::string& error) {
    if (observed.model_phase == LiveModelPhase::Failed || !error.empty())
      return LiveFailed{std::move(observed), visual_failure_detail({}, error)};
    return LiveChanged{std::move(observed)};
  }

  /// Reports failed admission to diagnostics before delivering the model event.
  void PublishModel(LiveSnapshot observed, const std::string& error, int device) {
    if (observed.model_phase == LiveModelPhase::Failed) {
      common::logging::report_fatal("Live model", error);
      report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Live, device, error);
    }
    Publish(ModelEvent(std::move(observed), error));
  }

  /// Restores the committed image and metadata after an outstanding crop preview.
  void RestoreCrop(mmltk::frameworks::gpu::SystemImageRuntime& runtime) {
    std::scoped_lock lock(mutex_);
    if (!preview_ || !committed_)
      return;
    runtime.SelectOutput(committed_->pixels);
    InstallMetadata(committed_->metadata);
    preview_.reset();
  }
  /// Classifies the cause of capture termination for settlement and diagnostics.
  enum class FinishReason {
    /// Indicates that the controller requested an orderly stop.
    Stop,
    /// Reports unsolicited termination of the active source.
    SourceEnded,
    /// Identifies an image whose metadata exceeded publication capacity.
    MetadataRefusal
  };

  /// Stops producer work and escalates unsafe retirement before returning settlement notification.
  detail::VisualRuntimeOwner::Notification FinishCapture(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, LiveAlgorithm& algorithm,
      FinishReason reason) {
    worker_.SetOutputRetry(false);
    const auto& stopped = algorithm.Stop();
    LiveSource source;
    {
      std::scoped_lock lock(mutex_);
      source = state_.capture.source;
    }
    std::string detail = describe_capture_stop(stopped);
    if (detail.empty() && reason == FinishReason::SourceEnded)
      detail = "Live capture ended";
    if (!stopped.retirement.ok() ||
        (source == LiveSource::VideoDevice &&
         (!stopped.operation.ok() || reason == FinishReason::SourceEnded))) {
      if (reason == FinishReason::MetadataRefusal)
        detail = "Live metadata refusal cleanup failed: " + detail;
      if (reason == FinishReason::Stop)
        detail = "Live stop failed: " + detail;
      throw std::runtime_error(detail);
    }
    RestoreCrop(runtime);
    std::exception_ptr failure;
    if (!stopped.operation.ok() || reason == FinishReason::SourceEnded)
      failure = std::make_exception_ptr(std::runtime_error(detail));
    else if (reason == FinishReason::MetadataRefusal)
      failure = std::make_exception_ptr(contracts::InvalidIntentError(
          "Live image metadata exceeds the aggregate publication capacity"));
    return [this, failure, reason] {
      Settle(failure, false, reason == FinishReason::Stop);
    };
  }

  /// Processes pending commands and publishes only matching settled images, honoring run
  /// cancellation.
  detail::VisualRuntimeOwner::Notification Capture(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, const std::stop_token worker_stop) {
    auto* const algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
    if (!algorithm)
      throw std::runtime_error("Live capture data plane is unavailable");
    std::stop_token run_stop;
    std::stop_source stop_source{std::nostopstate};
    {
      std::scoped_lock lock(mutex_);
      if (!state_.running || !capture_started_)
        return {};
      run_stop = run_stop_.get_token();
      stop_source = run_stop_;
    }
    std::stop_callback stopping(
        worker_stop, [stop_source]() mutable { static_cast<void>(stop_source.request_stop()); });
    if (run_stop.stop_requested())
      return FinishCapture(runtime, *algorithm, FinishReason::Stop);
    ApplySettings(*algorithm, runtime.device());
    std::optional<LiveCropCommand> command;
    std::stop_source editing{std::nostopstate};
    {
      std::scoped_lock lock(mutex_);
      command = std::exchange(edit_, {});
      if (command)
        editing = edit_stop_;
    }
    backend::media::capture::Status status;
    if (command) {
      std::stop_callback stop_edit(run_stop,
                                   [&editing] { static_cast<void>(editing.request_stop()); });
      const auto prior = std::holds_alternative<backend::media::live::CancelLiveCrop>(*command)
                             ? algorithm->CaptureFacts()
                             : std::nullopt;
      if (!prior || !prior->crop_refusal)
        status = algorithm->Edit(*command, editing.get_token());
    }
    const auto capture = algorithm->CaptureFacts();
    if (!capture)
      return FinishCapture(runtime, *algorithm, FinishReason::SourceEnded);
    const auto& facts = *capture;
    bool changed_layout, changed_mapping;
    {
      std::scoped_lock lock(mutex_);
      changed_layout = state_.capture.identity != facts.identity ||
                       state_.capture.committed != facts.committed ||
                       state_.capture.regions != facts.regions ||
                       state_.capture.routes != facts.routes ||
                       state_.capture.source_extent != facts.source_extent ||
                       state_.capture.full_source != facts.full_source;
      changed_mapping = changed_layout || state_.capture.mode != facts.mode;
    }
    if (application_settings_ && changed_mapping && facts.mode == LiveCaptureMode::Processing)
      application_settings_->BindLiveProfile(
          {facts.source, facts.identity, facts.source_extent, facts.committed});
    if (application_settings_ && command && status.ok() && !editing.stop_requested() &&
        !facts.crop_refusal &&
        (std::holds_alternative<LiveCrop>(*command) ||
         std::holds_alternative<backend::media::live::UndoLiveCrop>(*command))) {
      try {
        application_settings_->SaveLiveCrops(facts.admitted_placements());
      } catch (const std::exception& error) {
        status = {backend::media::capture::StatusCode::kInternalError, error.what()};
      }
    }
    if (run_stop.stop_requested()) {
      static_cast<void>(worker_.NotifyContinuation());
      return {};
    }
    const auto model = algorithm->ModelState();
    std::optional<LiveSnapshot> capture_update, model_update;
    bool performance_changed = false;
    auto performance = model.performance;
    {
      std::scoped_lock lock(mutex_);
      if (editing.stop_requested() || state_.cancellation_requested) {
        static_cast<void>(worker_.NotifyContinuation());
        return {};
      }
      // Expire unselected reads on capture progress, even when a full DMA
      // pool prevents new analysis. A user-held product is independent.
      for (auto& sample : offered_)
        if (sample && (changed_mapping || !model.progress ||
                       !model.progress->admits(sample->arrival, sample->metadata.model_generation,
                                               sample->pacing)))
          sample.reset();
      const bool capture_changed = state_.capture != facts || command;
      if (changed_layout)
        ResetProcessing(state_.capture.identity.session != facts.identity.session);
      if (capture_changed) {
        if (held_ && facts.mode != state_.capture.mode &&
            (facts.mode == LiveCaptureMode::Editing ||
             state_.capture.mode == LiveCaptureMode::Editing))
          RequestView();
        if (changed_layout && application_settings_)
          ScheduleGeometry();
        const bool protections_changed = state_.capture.protected_slots != facts.protected_slots;
        state_.capture = facts;
        state_.crop_pending = edit_.has_value();
        if (application_settings_ && !state_.crop_pending && (command || protections_changed))
          application_settings_->SettleCrops(facts.protected_slots);
      }
      const auto previous_performance = state_.performance;
      auto catalog_revision = catalog_revision_;
      auto [observed_model, catalogs] = ObserveModel(model, catalog_revision);
      if (observed_model) {
        if (!changed_layout && GenerationChanged(*observed_model))
          ResetProcessing();
        auto error = model.error;
        state_ = std::move(*observed_model);
        catalog_revision_ = catalog_revision;
        InstallModelMeaning(model, std::move(catalogs), std::move(error));
      }
      MergePerformance(performance);
      state_.performance = performance;
      performance_changed = performance != previous_performance;
      // Every published capture observation carries the current analyzer admission.
      // Keep distinct operation/model notifications and their error outcomes.
      if (capture_changed) {
        AdvanceRevision();
        capture_update = state_;
      }
      if (observed_model) {
        AdvanceRevision();
        model_update = state_;
      }
    }
    if (performance_changed)
      trace_live_performance(facts, performance);
    if (capture_update || model_update) {
      static_cast<void>(worker_.NotifyContinuation());
      return [this, capture_update = std::move(capture_update),
              model_update = std::move(model_update), status = std::move(status),
              withdrawn = editing.get_token(), error = model.error,
              device = runtime.device()]() mutable {
        if (capture_update && !withdrawn.stop_requested()) {
          if (!status.ok())
            Publish(
                event_type{LiveFailed{*capture_update, visual_failure_detail({}, status.message)}});
          else
            Publish(event_type{LiveChanged{*capture_update}});
        }
        if (model_update)
          PublishModel(std::move(*model_update), error, device);
      };
    }
    const auto performance_update = [&]() -> detail::VisualRuntimeOwner::Notification {
      if (!performance_changed)
        return {};
      LiveTelemetry event;
      {
        std::scoped_lock lock(mutex_);
        event = AdvanceTelemetry();
      }
      return [this, event] {
        PublishTelemetry(event);
      };
    };
    std::uint64_t selection_epoch;
    bool refresh_following{};
    bool render_held{};
    bool hidden{};
    bool hold_next{};
    const auto can_redraw_held = [&] {
      return held_ && facts.mode != LiveCaptureMode::Editing && !state_.crop_pending;
    };
    {
      std::lock_guard lock(mutex_);
      selection_epoch = selection_epoch_;
      hold_next = state_.hold == LiveHoldPhase::Next;
      if (can_redraw_held()) {
        hidden = held_attempt_ == state_.view.revision;
        render_held = !hidden;
      }
      if (!held_ && facts.mode == LiveCaptureMode::Processing)
        refresh_following = following_refresh_;
    }
    if (hidden)
      return performance_update();
    // Keep the selected image available while the receiver writes its reserved
    // replacement. Transparent semantic reuse belongs to that physical slot.
    mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput no_baseline;
    auto candidate = worker_.TryAcquireOutput(runtime, no_baseline);
    if (!candidate.valid()) {
      if (!render_held && !refresh_following && !algorithm->OutputPending())
        return performance_update();
      // An external reader can outlive its offer. Reclaim only as much history
      // as the next output needs, preserving the newest drawn frames for Hold.
      for (auto index = offered_.size(); index && !candidate.valid();) {
        {
          std::lock_guard lock(mutex_);
          auto& prior = offered_[--index];
          if (!prior || prior == committed_)
            continue;
          prior.reset();
        }
        candidate = worker_.TryAcquireOutput(runtime, no_baseline);
      }
    }
    if (!candidate.valid()) {
      diagnostics_.Emit([&] {
        return VisualDiagnosticFact{.system = contracts::DiagnosticOwner::Live,
                                    .operation = VisualDiagnosticOperation::FrameOutputBusy,
                                    .device = runtime.device(),
                                    .generation = runtime.OutputFacts().revision,
                                    .detail = facts.identity.session};
      });
      return performance_update();
    }
    LiveFrameId observed_screen_frame{};
    std::shared_ptr<const LivePublishedSample> selected;
    std::shared_ptr<const LivePolicyRead> rendered_policy;
    live::LiveViewRequest request;
    std::optional<LiveOutputGeometry> output;
    {
      std::lock_guard lock(mutex_);
      if (selection_epoch != selection_epoch_)
        return {};
      if (can_redraw_held() && held_attempt_ != state_.view.revision) {
        selected = held_;
        rendered_policy = applied_policy_
                              ? applied_policy_
                              : (held_->selection ? held_->selection->request : nullptr);
        request = state_.view;
        held_attempt_ = request.revision;
        output = LiveOutputGeometry{held_->metadata.frame.extent,
                                    held_->metadata.capture,
                                    held_->metadata.model_generation,
                                    desired_display_,
                                    held_->arrival,
                                    held_->produced_ns,
                                    {},
                                    false,
                                    held_->pacing};
      }
    }
    if (!selected)
      output = algorithm->AcquireOutput(facts.source == LiveSource::Screen && diagnostics_.valid()
                                            ? &observed_screen_frame
                                            : nullptr);
    else if (facts.source == LiveSource::Screen && diagnostics_.valid())
      observed_screen_frame = selected->analysis->frame();
    if (refresh_following) {
      {
        std::lock_guard lock(mutex_);
        refresh_following =
            selection_epoch == selection_epoch_ && std::exchange(following_refresh_, false);
      }
      if (refresh_following && !output)
        algorithm->RefreshFollowing();
    }
    if (!output)
      return performance_update();
    const auto extent = output->extent;
    if (!extent.valid() || extent.width > settings_.maximum_width ||
        extent.height > settings_.maximum_height)
      throw std::runtime_error("Live output exceeds receiver capacity");
    const auto refuse_capacity =
        [this, selected, selection_epoch, view_revision = request.revision](
            std::string_view reason) -> detail::VisualRuntimeOwner::Notification {
      std::lock_guard lock(mutex_);
      if (state_.cancellation_requested || selection_epoch != selection_epoch_ ||
          (selected && (state_.view.revision != view_revision || held_ != selected)))
        return {};
      reason = reason.substr(0, kVisualFailureByteCapacity);
      if (state_.view_failure == reason)
        return {};
      std::string failure_detail(reason);
      LiveFailed event{state_, failure_detail};
      event.snapshot.view_failure = failure_detail;
      AdvanceRevision(event.snapshot, true);
      const auto revision = event.snapshot.revision;
      detail::VisualRuntimeOwner::Notification notify = [this, event = std::move(event)]() mutable {
        Publish(std::move(event));
      };
      state_.view_failure = std::move(failure_detail);
      state_.revision = state_.lifecycle_revision = revision;
      return notify;
    };
    const auto capacity_failure = [refuse_capacity](
                                      std::exception_ptr cause,
                                      LiveAlgorithm* unconsumed =
                                          nullptr) -> detail::VisualRuntimeOwner::Notification {
      std::string_view reason;
      try {
        std::rethrow_exception(cause);
      } catch (const std::bad_alloc&) {
        reason = "Live output storage is occupied";
      } catch (const std::length_error& error) {
        reason = error.what();
      } catch (const frameworks::gpu::CudaError& error) {
        if (error.status() != cudaErrorMemoryAllocation)
          throw;
        reason = error.what();
      }
      if (unconsumed)
        unconsumed->DiscardOutput();
      return refuse_capacity(reason);
    };
    bool acquired = !selected;
    try {
      // Every retained semantic read holds an image slot. Thus this reusable pool
      // grows only with the image slots actually owned by this runtime and readers,
      // plus the unpublished replacement; it never accumulates per-frame products.
      auto available = std::ranges::find_if(analysis_slots_, [](const auto& slot) {
        return slot->idle.load(std::memory_order_acquire);
      });
      if (available == analysis_slots_.end())
        available = analysis_slots_.insert(available, std::make_shared<AnalysisSlot>());
      auto frame_read = frameworks::gpu::DmaImageRead::Retain<AnalysisCheckout>(*available);
      (*available)->idle.store(false, std::memory_order_relaxed);
      std::shared_ptr<live::LiveAnalysisProduct> analysis{std::move(frame_read),
                                                          &(*available)->product};
      bool captured = false;
      std::shared_ptr<frameworks::gpu::CaptureRead> checkout;
      if (qualification_ && facts.qualification_run && !selected && output->physical_capture &&
          !output->capture.preview && output->capture.identity == facts.identity &&
          output->binding.read && output->binding.valid() &&
          output->arrival.session == facts.identity.session) {
        checkout = qualification_->select(
            output->binding.pool(),
            capture_product(output->arrival.session, facts.identity.generation, output->arrival,
                            output->model_generation, candidate.revision()));
        output->binding.qualification = checkout;
      }
      std::exception_ptr render_refusal;
      if (selected) {
        try {
          if (!rendered_policy)
            return refuse_capacity("Selected Live analysis has no policy");
          algorithm->RenderHeld(runtime, candidate, *selected->analysis, *analysis, rendered_policy,
                                request, output->display, run_stop);
          captured = true;
        } catch (const frameworks::gpu::ImageStreamExecutionFailure&) {
          throw;
        } catch (const frameworks::gpu::CudaContextFailure&) {
          throw;
        } catch (const frameworks::gpu::CudaError& e) {
          if (e.shared_failure())
            throw;
          return refuse_capacity(e.what());
        } catch (const std::exception& e) {
          return refuse_capacity(e.what());
        }
      } else
        captured =
            algorithm->Capture(runtime, candidate, *output, *analysis, render_refusal, run_stop);
      acquired = false;
      if (!captured || run_stop.stop_requested()) {
        static_cast<void>(worker_.NotifyContinuation());
        return {};
      }
      const auto refuse = [&](std::string reason) -> detail::VisualRuntimeOwner::Notification {
        if (selected)
          return refuse_capacity(std::move(reason));
        if (!output->model_generation)
          return FinishCapture(runtime, *algorithm, FinishReason::MetadataRefusal);
        algorithm->RejectModel(output->model_generation, std::move(reason));
        static_cast<void>(worker_.NotifyContinuation());
        return {};
      };
      if (render_refusal)
        return refuse(std::string(
            common::types::exception_message(render_refusal, {}, "Live analysis drawing failed")));
      if (!output->capture.preview && !analysis->ready())
        throw std::runtime_error("Live capture did not complete its semantic product");
      auto frame = visual_frame(visual_source::identity, extent, candidate.revision());
      frame.content = {0U, 0U, extent.width, extent.height};
      const bool trace_metadata = common::logging::enabled(spdlog::level::trace);
      std::array<std::uint64_t, 4> metadata_stamps{};
      if (trace_metadata)
        metadata_stamps[0] = common::system::steady_clock_now_ns();
      std::optional<LiveImageMetadata> metadata;
      std::shared_ptr<LiveDocumentState> document;
      try {
        metadata = output->capture.preview
                       ? std::optional{LiveImageMetadata{.frame = frame}}
                       : project_live_metadata(frame, *analysis, output->display,
                                               bool(selected) || hold_next);
        if (metadata) {
          metadata->capture = output->capture;
          metadata->model_generation = output->model_generation;
        }
        if (trace_metadata)
          metadata_stamps[1] = common::system::steady_clock_now_ns();
        if (metadata && !output->capture.preview) {
          document = std::make_shared<LiveDocumentState>(frame);
          metadata->document = document->facts();
        }
        if (trace_metadata)
          metadata_stamps[2] = common::system::steady_clock_now_ns();
      } catch (const contracts::InvalidIntentError& failure) {
        return refuse(failure.what());
      }
      if (!metadata || !visual_metadata_admitted(*metadata))
        return refuse("Live image metadata exceeds the aggregate publication capacity");
      if (trace_metadata) {
        metadata_stamps[3] = common::system::steady_clock_now_ns();
        common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
          log.trace(
              R"({{"event":"live.metadata.prepared","session":{},"ordinal":{},"publication":{},"projection_ns":{},"document_identity_ns":{},"preflight_ns":{},"candidates":{},"visible":{},"objects":{},"started_ns":{},"ended_ns":{}}})",
              output->arrival.session, output->arrival.ordinal, frame.revision,
              metadata_stamps[1] - metadata_stamps[0], metadata_stamps[2] - metadata_stamps[1],
              metadata_stamps[3] - metadata_stamps[2],
              analysis->decisions() ? analysis->decisions()->candidates.size() : 0,
              metadata->labels.size(), 0, metadata_stamps[0], metadata_stamps[3]);
        });
      }
      // Only the settled transfer alias ends here. Raw history and retained
      // detector completions still veto mutation until their own last read.
      output->binding = {};
      runtime.FinalizeWorkspace(candidate, {});
      auto
          install =
              [this, &runtime, algorithm, selection_epoch, run_stop, frame, observed_screen_frame,
               refuse_capacity, capacity_failure, checkout = std::move(checkout),
               identity = facts.identity, selected = std::move(selected),
               analysis = std::move(analysis), request = std::move(request),
               metadata = std::move(metadata), document = std::move(document),
               output = std::move(output),
               rendered_policy =
                   std::move(
                       rendered_policy)](frameworks::gpu::SystemImageRuntime::OutputCandidate&
                                             prepared_output) mutable -> detail::
                                                                          VisualRuntimeOwner::
                                                                              Notification {
                                                                                if (run_stop
                                                                                        .stop_requested() ||
                                                                                    prepared_output
                                                                                            .revision() !=
                                                                                        frame
                                                                                            .revision)
                                                                                  return {};
                                                                                if (auto failure =
                                                                                        prepared_output
                                                                                            .refusal())
                                                                                  return refuse_capacity(
                                                                                      common::types::
                                                                                          exception_message(
                                                                                              failure,
                                                                                              {},
                                                                                              "Live"
                                                                                              " edi"
                                                                                              "t "
                                                                                              "roll"
                                                                                              "ed "
                                                                                              "bac"
                                                                                              "k"));
                                                                                try {
                                                                                  const auto current =
                                                                                      algorithm
                                                                                          ->CaptureFacts();
                                                                                  if (!current ||
                                                                                      current->identity !=
                                                                                          identity) {
                                                                                    static_cast<
                                                                                        void>(
                                                                                        worker_
                                                                                            .NotifyContinuation());
                                                                                    return {};
                                                                                  }
                                                                                  const auto&
                                                                                      current_facts =
                                                                                          *current;
                                                                                  auto publication =
                                                                                      output->capture
                                                                                              .preview
                                                                                          ? nullptr
                                                                                          : std::make_shared<
                                                                                                LivePublishedSample>();
                                                                                  const bool following_analysis =
                                                                                      !selected &&
                                                                                      !output
                                                                                           ->capture
                                                                                           .preview &&
                                                                                      (output
                                                                                           ->model_generation ||
                                                                                       analysis
                                                                                           ->analyzed());
                                                                                  auto latest_model =
                                                                                      following_analysis
                                                                                          ? algorithm
                                                                                                ->ModelState()
                                                                                          : LiveModelState{};
                                                                                  detail::VisualRuntimeOwner::
                                                                                      Notification
                                                                                          publish_frame;
                                                                                  const live::
                                                                                      LivePerformance*
                                                                                          committed_performance =
                                                                                              nullptr;
                                                                                  {
                                                                                    std::scoped_lock
                                                                                        lock(
                                                                                            mutex_);
                                                                                    const bool held =
                                                                                        state_
                                                                                            .hold ==
                                                                                        LiveHoldPhase::
                                                                                            Held;
                                                                                    // While the receiver is holding a selection only an updated decision for
                                                                                    // those exact source pixels may replace its displayed image. Crop previews
                                                                                    // still use the independent editing surface.
                                                                                    if (state_
                                                                                            .cancellation_requested ||
                                                                                        (state_
                                                                                             .crop_pending &&
                                                                                         !output
                                                                                              ->capture
                                                                                              .preview))
                                                                                      return {};
                                                                                    if (selection_epoch !=
                                                                                        selection_epoch_) {
                                                                                      if (!held_) {
                                                                                        following_refresh_ =
                                                                                            true;
                                                                                        static_cast<
                                                                                            void>(
                                                                                            worker_
                                                                                                .NotifyContinuation());
                                                                                      }
                                                                                      return {};
                                                                                    }
                                                                                    if (selected &&
                                                                                        (!held ||
                                                                                         state_.capture
                                                                                                 .mode ==
                                                                                             LiveCaptureMode::
                                                                                                 Editing ||
                                                                                         held_ !=
                                                                                             selected ||
                                                                                         state_.view !=
                                                                                             request ||
                                                                                         metadata->view !=
                                                                                             request ||
                                                                                         metadata->capture_frame !=
                                                                                             selected
                                                                                                 ->analysis
                                                                                                 ->frame() ||
                                                                                         analysis->completion() !=
                                                                                             selected
                                                                                                 ->analysis
                                                                                                 ->completion() ||
                                                                                         !analysis
                                                                                              ->decisions() ||
                                                                                         analysis->decisions()
                                                                                                 ->request !=
                                                                                             rendered_policy))
                                                                                      return {};
                                                                                    if (held &&
                                                                                        !output
                                                                                             ->capture
                                                                                             .preview &&
                                                                                        !selected)
                                                                                      return {};
                                                                                    if (following_analysis &&
                                                                                        (!output
                                                                                              ->model_generation ||
                                                                                         latest_model
                                                                                                 .phase !=
                                                                                             LiveModelPhase::
                                                                                                 Ready ||
                                                                                         latest_model
                                                                                                 .generation !=
                                                                                             output
                                                                                                 ->model_generation)) {
                                                                                      static_cast<
                                                                                          void>(
                                                                                          worker_
                                                                                              .NotifyContinuation());
                                                                                      return {};
                                                                                    }
                                                                                    const auto
                                                                                        commit = [&] {
                                                                                          if (state_
                                                                                                  .completed_frames ==
                                                                                              std::numeric_limits<
                                                                                                  std::
                                                                                                      uint64_t>::
                                                                                                  max())
                                                                                            throw std::overflow_error(
                                                                                                "Li"
                                                                                                "ve"
                                                                                                " c"
                                                                                                "om"
                                                                                                "pl"
                                                                                                "et"
                                                                                                "ed"
                                                                                                "-f"
                                                                                                "ra"
                                                                                                "me"
                                                                                                " c"
                                                                                                "ou"
                                                                                                "nt"
                                                                                                "er"
                                                                                                " e"
                                                                                                "xh"
                                                                                                "au"
                                                                                                "st"
                                                                                                "e"
                                                                                                "d");
                                                                                          auto catalog_revision =
                                                                                              catalog_revision_;
                                                                                          auto view_sequence =
                                                                                              view_sequence_;
                                                                                          // The model can become Ready between the first observation and this completed frame.
                                                                                          auto [next,
                                                                                                catalogs] =
                                                                                              following_analysis
                                                                                                  ? ObserveModel(
                                                                                                        latest_model,
                                                                                                        catalog_revision)
                                                                                                  : ModelObservation{};
                                                                                          const bool model_changed =
                                                                                              next.has_value();
                                                                                          const bool reset_producer =
                                                                                              next &&
                                                                                              GenerationChanged(
                                                                                                  *next);
                                                                                          if (model_changed) {
                                                                                            next->performance =
                                                                                                latest_model
                                                                                                    .performance;
                                                                                            if (!reset_producer)
                                                                                              MergePerformance(
                                                                                                  next->performance);
                                                                                          }
                                                                                          std::optional<
                                                                                              event_type>
                                                                                              ready;
                                                                                          if (model_changed) {
                                                                                            AdvanceRevision(
                                                                                                *next,
                                                                                                true);
                                                                                            ready = ModelEvent(
                                                                                                *next,
                                                                                                latest_model
                                                                                                    .error);
                                                                                          }
                                                                                          const bool pin =
                                                                                              publication &&
                                                                                              (held ||
                                                                                               (state_.hold ==
                                                                                                    LiveHoldPhase::
                                                                                                        Next &&
                                                                                                analysis
                                                                                                    ->analyzed()));
                                                                                          const std::string_view
                                                                                              failure =
                                                                                                  metadata
                                                                                                      ->assist_failure;
                                                                                          const bool lifecycle_changed =
                                                                                              pin ||
                                                                                              state_.view_failure !=
                                                                                                  failure;
                                                                                          if (lifecycle_changed) {
                                                                                            if (!next)
                                                                                              next =
                                                                                                  state_;
                                                                                            next->view_failure =
                                                                                                failure;
                                                                                          }
                                                                                          auto observed =
                                                                                              (next
                                                                                                   ? *next
                                                                                                   : state_)
                                                                                                  .output();
                                                                                          ++observed
                                                                                                .completed_frames;
                                                                                          observed
                                                                                              .frame =
                                                                                              frame;
                                                                                          observed
                                                                                              .document =
                                                                                              metadata
                                                                                                  ->document;
                                                                                          AdvanceRevision(
                                                                                              observed,
                                                                                              false);
                                                                                          if (next)
                                                                                            next->InstallOutput(
                                                                                                observed);
                                                                                          if (publication) {
                                                                                            publication
                                                                                                ->selection =
                                                                                                selected
                                                                                                    ? selected
                                                                                                          ->selection
                                                                                                    : analysis
                                                                                                          ->decisions();
                                                                                            if (selected) {
                                                                                              publication
                                                                                                  ->model =
                                                                                                  selected
                                                                                                      ->model;
                                                                                              publication
                                                                                                  ->slot_catalogs =
                                                                                                  selected
                                                                                                      ->slot_catalogs;
                                                                                            } else if (
                                                                                                output
                                                                                                    ->model_generation) {
                                                                                              publication
                                                                                                  ->model =
                                                                                                  next
                                                                                                      ? next->admitted_model
                                                                                                      : state_
                                                                                                            .admitted_model;
                                                                                              publication
                                                                                                  ->slot_catalogs =
                                                                                                  model_changed
                                                                                                      ? catalogs
                                                                                                      : slot_catalogs_;
                                                                                            }
                                                                                            if (publication
                                                                                                    ->model &&
                                                                                                publication
                                                                                                        ->model
                                                                                                        ->generation !=
                                                                                                    output
                                                                                                        ->model_generation)
                                                                                              publication
                                                                                                  ->model
                                                                                                  .reset();
                                                                                            publication
                                                                                                ->display =
                                                                                                output
                                                                                                    ->display;
                                                                                            publication
                                                                                                ->pacing =
                                                                                                output
                                                                                                    ->pacing;
                                                                                            publication
                                                                                                ->arrival =
                                                                                                selected
                                                                                                    ? selected
                                                                                                          ->arrival
                                                                                                    : output
                                                                                                          ->arrival;
                                                                                            publication
                                                                                                ->produced_ns =
                                                                                                output
                                                                                                    ->produced_ns;
                                                                                            publication
                                                                                                ->analysis =
                                                                                                analysis;
                                                                                            publication
                                                                                                ->document =
                                                                                                std::move(
                                                                                                    document);
                                                                                            publication
                                                                                                ->metadata =
                                                                                                std::move(
                                                                                                    *metadata);
                                                                                          }
                                                                                          std::optional<
                                                                                              LiveChanged>
                                                                                              change;
                                                                                          if (lifecycle_changed) {
                                                                                            if (pin)
                                                                                              SetHeldFacts(
                                                                                                  *next,
                                                                                                  *publication,
                                                                                                  !held,
                                                                                                  model_changed
                                                                                                      ? latest_model
                                                                                                            .catalog
                                                                                                      : catalog_,
                                                                                                  catalog_revision,
                                                                                                  view_sequence);
                                                                                            AdvanceRevision(
                                                                                                *next,
                                                                                                true);
                                                                                            change.emplace(
                                                                                                LiveChanged{
                                                                                                  *next});
                                                                                          }
                                                                                          auto delivered =
                                                                                              next
                                                                                                  ? next->output()
                                                                                                  : observed;
                                                                                          detail::VisualRuntimeOwner::Notification notification =
                                                                                              [this,
                                                                                               ready = std::move(
                                                                                                   ready)]() mutable {
                                                                                                // The exact product is already installed. Wake the native reader before
                                                                                                // forwarding any model transition or scalar control observation.
                                                                                                Publish(
                                                                                                    frame_output_);
                                                                                                if (ready)
                                                                                                  Publish(std::move(
                                                                                                      *ready));
                                                                                                if (frame_change_) {
                                                                                                  frame_change_
                                                                                                      ->snapshot
                                                                                                      .performance =
                                                                                                      frame_output_
                                                                                                          .performance;
                                                                                                  Publish(std::move(
                                                                                                      *frame_change_));
                                                                                                  frame_change_
                                                                                                      .reset();
                                                                                                } else
                                                                                                  PublishTelemetry(
                                                                                                      frame_output_);
                                                                                              };
                                                                                          // Publication is now fully prepared. Move its pixels, logical state and selection together.
                                                                                          static_assert(
                                                                                              std::is_nothrow_move_assignable_v<
                                                                                                  LiveSnapshot> &&
                                                                                              std::is_nothrow_move_constructible_v<
                                                                                                  CropPreview>);
                                                                                          // This is the last admission point after controller/settings waits
                                                                                          // and metadata allocation. An analyzed following product has one
                                                                                          // validated source, generation and exact paired semantic checkout.
                                                                                          // The reader is atomic. No controller lock re-enters the analyzer.
                                                                                          const auto* completion =
                                                                                              following_analysis &&
                                                                                                      publication
                                                                                                  ? ProducerCompletion(
                                                                                                        *publication,
                                                                                                        current_facts)
                                                                                                  : nullptr;
                                                                                          if (following_analysis) {
                                                                                            if (!latest_model
                                                                                                     .progress ||
                                                                                                !output
                                                                                                     ->arrival
                                                                                                     .session ||
                                                                                                !output
                                                                                                     ->arrival
                                                                                                     .ordinal)
                                                                                              return;
                                                                                            if (!completion ||
                                                                                                publication
                                                                                                        ->metadata
                                                                                                        .frame !=
                                                                                                    frame ||
                                                                                                publication
                                                                                                        ->metadata
                                                                                                        .capture_frame !=
                                                                                                    completion
                                                                                                        ->frame() ||
                                                                                                completion
                                                                                                        ->generation() !=
                                                                                                    output
                                                                                                        ->model_generation ||
                                                                                                !publication
                                                                                                     ->selection ||
                                                                                                !completion
                                                                                                     ->Matches(
                                                                                                         *publication
                                                                                                              ->selection))
                                                                                              return;
                                                                                            const auto source =
                                                                                                completion
                                                                                                    ->arrival();
                                                                                            if (source.session !=
                                                                                                    output
                                                                                                        ->arrival
                                                                                                        .session ||
                                                                                                source.ordinal !=
                                                                                                    output
                                                                                                        ->arrival
                                                                                                        .ordinal ||
                                                                                                source.session !=
                                                                                                    completion
                                                                                                        ->capture_frame()
                                                                                                        .session ||
                                                                                                !latest_model
                                                                                                     .progress
                                                                                                     ->admits(
                                                                                                         output
                                                                                                             ->arrival,
                                                                                                         output
                                                                                                             ->model_generation,
                                                                                                         output
                                                                                                             ->pacing))
                                                                                              return;
                                                                                          }
                                                                                          auto pixels =
                                                                                              runtime
                                                                                                  .CommitFinalizedOutput(
                                                                                                      std::move(
                                                                                                          prepared_output));
                                                                                          if (completion &&
                                                                                              checkout)
                                                                                            checkout->committed(capture_product(
                                                                                                completion
                                                                                                    ->capture_frame()
                                                                                                    .session,
                                                                                                completion
                                                                                                    ->capture()
                                                                                                    .identity
                                                                                                    .generation,
                                                                                                completion
                                                                                                    ->arrival(),
                                                                                                completion
                                                                                                    ->generation(),
                                                                                                frame
                                                                                                    .revision));
                                                                                          const auto product_ns =
                                                                                              common::system::
                                                                                                  steady_clock_now_ns();
                                                                                          frame_change_ =
                                                                                              std::move(
                                                                                                  change);
                                                                                          frame_output_ =
                                                                                              std::move(
                                                                                                  delivered);
                                                                                          publish_frame =
                                                                                              std::move(
                                                                                                  notification);
                                                                                          auto& event_performance =
                                                                                              frame_output_
                                                                                                  .performance;
                                                                                          if (reset_producer)
                                                                                            ResetProcessing();
                                                                                          if (next)
                                                                                            state_ = std::
                                                                                                move(
                                                                                                    *next);
                                                                                          else
                                                                                            state_.InstallOutput(
                                                                                                observed);
                                                                                          catalog_revision_ =
                                                                                              catalog_revision;
                                                                                          view_sequence_ =
                                                                                              view_sequence;
                                                                                          if (model_changed)
                                                                                            InstallModelMeaning(
                                                                                                latest_model,
                                                                                                std::move(
                                                                                                    catalogs),
                                                                                                std::move(
                                                                                                    latest_model
                                                                                                        .error));
                                                                                          live::performance::
                                                                                              DisplayTiming::DetectorEnd
                                                                                                  detector{};
                                                                                          if (publication) {
                                                                                            preview_
                                                                                                .reset();
                                                                                            publication
                                                                                                ->pixels =
                                                                                                std::move(
                                                                                                    pixels);
                                                                                            // Reserve the newest publication before the browser reads its metadata.
                                                                                            offered_
                                                                                                .back()
                                                                                                .reset();
                                                                                            committed_ =
                                                                                                std::move(
                                                                                                    publication);
                                                                                            const bool observe_held =
                                                                                                selected &&
                                                                                                live::performance::
                                                                                                    AnalysisMeasurement::
                                                                                                        configured() &&
                                                                                                state_
                                                                                                    .admitted_model &&
                                                                                                state_.admitted_model
                                                                                                        ->generation ==
                                                                                                    output
                                                                                                        ->model_generation;
                                                                                            if (observe_held)
                                                                                              completion = ProducerCompletion(
                                                                                                  *committed_,
                                                                                                  current_facts);
                                                                                            if (completion) {
                                                                                              const auto source_sequence =
                                                                                                  completion
                                                                                                      ->capture_frame()
                                                                                                      .sequence;
                                                                                              if (!selected &&
                                                                                                  source_sequence >
                                                                                                      producer_watermark_) {
                                                                                                producer_watermark_ =
                                                                                                    source_sequence;
                                                                                                producer_
                                                                                                    .add(
                                                                                                        completion
                                                                                                            ->produced_ns(),
                                                                                                        common::system::
                                                                                                            steady_clock_now_ns());
                                                                                                producer_
                                                                                                    .merge_producer(
                                                                                                        state_
                                                                                                            .performance);
                                                                                                committed_performance =
                                                                                                    &event_performance;
                                                                                              }
                                                                                              if (completion
                                                                                                      ->detector()
                                                                                                      .valid() &&
                                                                                                  completion
                                                                                                          ->arrival() ==
                                                                                                      output
                                                                                                          ->arrival)
                                                                                                detector = {
                                                                                                  completion
                                                                                                      ->detector()
                                                                                                      .end_ns,
                                                                                                  completion
                                                                                                      ->detector()
                                                                                                      .end_estimated()};
                                                                                            }
                                                                                            if (pin)
                                                                                              InstallHeld(
                                                                                                  committed_,
                                                                                                  !held);
                                                                                          } else {
                                                                                            preview_.emplace(
                                                                                                std::move(
                                                                                                    pixels),
                                                                                                std::move(
                                                                                                    *metadata));
                                                                                          }
                                                                                          receiver_timing_
                                                                                              .committed(
                                                                                                  {output
                                                                                                       ->arrival,
                                                                                                   frame
                                                                                                       .revision,
                                                                                                   product_ns,
                                                                                                   output
                                                                                                       ->model_generation,
                                                                                                   output
                                                                                                       ->produced_ns,
                                                                                                   input_
                                                                                                       .peer(),
                                                                                                   output
                                                                                                       ->pacing},
                                                                                                  detector,
                                                                                                  !selected);
                                                                                          common::logging::observe(
                                                                                              "liv"
                                                                                              "e",
                                                                                              spdlog::level::
                                                                                                  trace,
                                                                                              [&](auto&
                                                                                                      log) {
                                                                                                log.trace(
                                                                                                    R"({{"event":"live.product.committed","session":{},"ordinal":{},"publication":{},"model":{},"arrival_ns":{},"product_ns":{},"detector_end_ns":{},"detector_estimated":{},"following":{}}})",
                                                                                                    output
                                                                                                        ->arrival
                                                                                                        .session,
                                                                                                    output
                                                                                                        ->arrival
                                                                                                        .ordinal,
                                                                                                    frame
                                                                                                        .revision,
                                                                                                    output
                                                                                                        ->model_generation,
                                                                                                    output
                                                                                                        ->arrival
                                                                                                        .monotonic_ns,
                                                                                                    product_ns,
                                                                                                    detector
                                                                                                        .ns,
                                                                                                    detector
                                                                                                        .estimated,
                                                                                                    !selected);
                                                                                              });
                                                                                          receiver_timing_
                                                                                              .merge(
                                                                                                  state_
                                                                                                      .performance);
                                                                                          event_performance =
                                                                                              state_
                                                                                                  .performance;
                                                                                        };
                                                                                    if (application_settings_) {
                                                                                      const auto& decisions =
                                                                                          analysis
                                                                                              ->decisions();
                                                                                      const bool matching =
                                                                                          applied_policy_ &&
                                                                                          applied_policy_
                                                                                                  ->edit_revision ==
                                                                                              state_
                                                                                                  .policy_revision &&
                                                                                          (!(decisions ||
                                                                                             output
                                                                                                 ->model_generation) ||
                                                                                           output->display ==
                                                                                               applied_display_) &&
                                                                                          (!decisions ||
                                                                                           (decisions
                                                                                                ->request &&
                                                                                            decisions
                                                                                                ->request
                                                                                                ->SameReceipt(
                                                                                                    *applied_policy_) &&
                                                                                            decisions
                                                                                                    ->view ==
                                                                                                state_
                                                                                                    .view));
                                                                                      if (!matching ||
                                                                                          !application_settings_
                                                                                               ->PublishForLiveSettings(
                                                                                                   applied_policy_
                                                                                                       ->settings_version,
                                                                                                   applied_display_,
                                                                                                   applied_enabled_,
                                                                                                   commit)) {
                                                                                        settings_changed_ =
                                                                                            true;
                                                                                        if (selected)
                                                                                          RequestView();
                                                                                        else
                                                                                          following_refresh_ =
                                                                                              true;
                                                                                        static_cast<
                                                                                            void>(
                                                                                            worker_
                                                                                                .NotifyContinuation());
                                                                                        return {};
                                                                                      }
                                                                                    } else
                                                                                      commit();
                                                                                  }
                                                                                  if (!publish_frame) {
                                                                                    static_cast<
                                                                                        void>(
                                                                                        worker_
                                                                                            .NotifyContinuation());
                                                                                    return {};
                                                                                  }
                                                                                  if (committed_performance)
                                                                                    trace_live_performance(
                                                                                        current_facts,
                                                                                        *committed_performance);
                                                                                  if (observed_screen_frame
                                                                                          .session)
                                                                                    common::logging::observe(
                                                                                        "live",
                                                                                        spdlog::
                                                                                            level::
                                                                                                trace,
                                                                                        [&](auto&
                                                                                                log) {
                                                                                          log.trace(
                                                                                              R"({{"event":"live.screen.published","session":{},"frame":{},"revision":{},"generation":{},"receiver_slots":{},"committed_ns":{}}})",
                                                                                              observed_screen_frame
                                                                                                  .session,
                                                                                              observed_screen_frame
                                                                                                  .sequence,
                                                                                              frame
                                                                                                  .revision,
                                                                                              output
                                                                                                  ->model_generation,
                                                                                              analysis_slots_
                                                                                                  .size(),
                                                                                              std::chrono::duration_cast<
                                                                                                  std::chrono::
                                                                                                      nanoseconds>(
                                                                                                  std::chrono::steady_clock::
                                                                                                      now()
                                                                                                          .time_since_epoch())
                                                                                                  .count());
                                                                                        });
                                                                                  diagnostics_.Emit([&] {
                                                                                    return VisualDiagnosticFact{
                                                                                      .system = contracts::
                                                                                          DiagnosticOwner::
                                                                                              Live,
                                                                                      .operation =
                                                                                          VisualDiagnosticOperation::
                                                                                              FrameCompleted,
                                                                                      .device =
                                                                                          runtime
                                                                                              .device(),
                                                                                      .generation =
                                                                                          runtime
                                                                                              .OutputFacts()
                                                                                              .revision,
                                                                                      .value =
                                                                                          observed_screen_frame
                                                                                              .sequence,
                                                                                      .detail =
                                                                                          observed_screen_frame
                                                                                              .session};
                                                                                  });
                                                                                  return publish_frame;
                                                                                } catch (...) {
                                                                                  if (!prepared_output
                                                                                           .valid())
                                                                                    throw;
                                                                                  return capacity_failure(
                                                                                      std::
                                                                                          current_exception());
                                                                                }
                                                                              };
      if (!candidate.pending())
        return install(candidate);
      worker_.DeferPublication(runtime, std::move(candidate), std::move(install));
      return {};
    } catch (...) {
      return capacity_failure(std::current_exception(), acquired ? algorithm : nullptr);
    }
  }

  /// Finds an exact held or committed sample and optionally returns preview metadata.
  [[nodiscard]] std::shared_ptr<const LivePublishedSample> SampleLocked(
      const VisualFrame& frame, std::optional<LiveImageMetadata>* preview = nullptr) const {
    if (held_ && held_->metadata.frame == frame)
      return held_;
    if (state_.frame != frame)
      return {};
    if (preview && preview_ && preview_->metadata.frame == frame && preview_->pixels.valid()) {
      *preview = preview_->metadata;
      return {};
    }
    if (!preview && state_.running && state_.capture.mode == LiveCaptureMode::Editing)
      return {};
    if (!committed_ || committed_->metadata.frame != frame)
      return {};
    return committed_;
  }

  /// Allocates a new view revision and clears the previous rendering error.
  static void AdvanceView(LiveSnapshot& state, std::uint64_t& sequence) {
    const auto next = common::types::next_generation(sequence);
    if (!next)
      throw std::overflow_error("Live view revision exhausted");
    state.view.revision = sequence = *next;
    state.view_failure.clear();
  }

  /// Updates held frame facts and assigns selection and catalog identities on initial pinning.
  void SetHeldFacts(LiveSnapshot& state, const LivePublishedSample& sample, bool initial,
                    const backend::ml::runtime::AnalysisCatalog& active_catalog,
                    std::uint64_t& catalog_revision, std::uint64_t& view_sequence) {
    state.hold = LiveHoldPhase::Held;
    state.held_frame = sample.metadata.frame;
    if (!initial)
      return;
    state.held_selection = common::types::advance_monotonic_identity(hold_sequence_);
    if (sample.selection) {
      const auto& catalog = sample.selection->policy->catalog;
      state.held_catalog = state.catalog.revision && active_catalog == catalog
                               ? state.catalog
                               : CatalogFact(catalog, catalog_revision);
    }
    state.view = {.revision = sample.metadata.view.revision};
    if (sample.metadata.view.preview.view != live::LiveAssistView::Off ||
        (application_settings_ && sample.selection && sample.selection->request &&
         (sample.display != desired_display_ ||
          !sample.selection->request->SameVersions(sampled_settings_version_,
                                                   state.policy_revision))))
      AdvanceView(state, view_sequence);
  }

  /// Retains the selected publication and wakes the worker for initial display reconciliation.
  void InstallHeld(const std::shared_ptr<const LivePublishedSample>& sample,
                   bool initial) noexcept {
    held_ = sample;
    held_attempt_ = held_->metadata.view.revision;
    if (initial) {
      settings_changed_ = true;
      hold_sequence_ = state_.held_selection;
      if (!application_settings_)
        desired_display_ = held_->display;
      static_cast<void>(worker_.NotifyContinuation());
    }
  }

  /// Installs held image ownership and the matching selection facts together.
  void Pin(const std::shared_ptr<const LivePublishedSample>& sample, bool initial) {
    SetHeldFacts(state_, *sample, initial, catalog_, catalog_revision_, view_sequence_);
    InstallHeld(sample, initial);
  }

  /// Releases old display offers and invalidates pending work for their selection epoch.
  void InvalidateOffersLocked() {
    offered_ = {};
    ++selection_epoch_;
  }

  /// Drops pending status and the previous assist result under lock.
  void ClearAssistLocked() {
    state_.assist_pending = false;
    state_.assist_result.reset();
  }

  /// Returns to following mode and clears all selection-specific previews and assist facts.
  void ReleaseHold() {
    InvalidateOffersLocked();
    following_refresh_ |= bool(held_);
    held_.reset();
    state_.hold = LiveHoldPhase::Following;
    settings_changed_ = true;
    state_.view = {};
    state_.view_failure.clear();
    state_.held_frame.reset();
    state_.held_selection = 0;
    state_.held_catalog.reset();
    ClearAssistLocked();
  }

  /// Publishes a new control revision to the worker after a hold transition.
  LiveSnapshot FinishHoldLocked() {
    AdvanceRevision();
    static_cast<void>(worker_.NotifyContinuation());
    return state_;
  }

  /// Borrows the committed analyzed sample only outside pending or active crop edits.
  const LivePublishedSample* CurrentAssistSampleLocked() const {
    return committed_ && committed_->analysis && committed_->analysis->analyzed() &&
                   !state_.crop_pending && state_.capture.mode != LiveCaptureMode::Editing
               ? committed_.get()
               : nullptr;
  }

  /// Advances the requested rendering for held images or explicitly enabled following previews.
  void RequestView(bool following = false) {
    if (!held_ && !following)
      return;
    AdvanceView(state_, view_sequence_);
    settings_changed_ = true;
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Accumulates receiver and presentation observations for the current peer.
  live::performance::DisplayTiming receiver_timing_;
  /// Collects unique producer completion timings for the active processing interval.
  live::performance::CompletionWindow producer_;
  /// Excludes repeated capture sequence numbers from producer completion statistics.
  std::uint64_t producer_watermark_{};
  /// Stores the prepared output notification delivered before the next serial capture.
  LiveOutputObservation frame_output_{};
  /// Optionally pairs a control transition with the pending image observation.
  std::optional<LiveChanged> frame_change_;
  /// Holds the latest accepted processing image independently of crop previews.
  std::shared_ptr<const LivePublishedSample> committed_;
  /// Keeps the selected immutable sample alive while Hold remains active.
  std::shared_ptr<const LivePublishedSample> held_;
  /// Aliases recent drawable samples for delayed clicks while reserving one replacement slot.
  std::array<std::shared_ptr<const LivePublishedSample>, LiveAlgorithm::kReceiverSlots - 1U>
      offered_{};
  /// Tracks the last held view revision attempted by the receiver.
  std::uint64_t held_attempt_{};
  /// Allocates stable identities for successive held selections.
  std::uint64_t hold_sequence_{};
  /// Sequences redraw requests independently of capture frame numbers.
  std::uint64_t view_sequence_{};
  /// Remembers the installed policy version used to schedule current display work.
  std::uint64_t sampled_settings_version_{};
  /// Shares the last effective policy handed to the analysis algorithm.
  std::shared_ptr<const LivePolicyRead> applied_policy_;
  /// Records display preferences requested for the next rendering.
  live::LiveDisplaySettings desired_display_{};
  /// Captures the display settings installed by the latest worker update.
  live::LiveDisplaySettings applied_display_{};
  /// Tracks whether model processing was enabled on the last settings application.
  bool applied_enabled_{};
  /// Requests fresh producer output after releasing held pixels.
  bool following_refresh_{};
  /// Invalidates asynchronous click completions when selection ownership changes.
  std::uint64_t selection_epoch_{};

  /// Provides reusable analysis storage checked out exclusively by the receiver. Per-frame control
  /// blocks let weak reads expire independently of slot reuse.
  struct AnalysisSlot final {
    /// Retains detection data until the last frame-specific checkout ends.
    live::LiveAnalysisProduct product;
    /// Publishes availability to the receiver after the product has been reset.
    std::atomic_bool idle{true};
  };

  /// Gives each reuse a distinct lifetime so old weak reads expire.
  struct AnalysisCheckout final {
    /// Retains an exclusively acquired slot for this frame.
    explicit AnalysisCheckout(std::shared_ptr<AnalysisSlot> storage) noexcept
        : slot(std::move(storage)) {}

    /// Disallows duplicate guards that could prematurely return a busy slot.
    AnalysisCheckout(const AnalysisCheckout&) = delete;
    /// Prevents replacing a checkout without releasing its associated product.
    AnalysisCheckout& operator=(const AnalysisCheckout&) = delete;
    /// Owns the reusable storage until all aliases of this checkout expire.
    std::shared_ptr<AnalysisSlot> slot;

    /// Resets analysis before making the slot available to another frame.
    ~AnalysisCheckout() {
      slot->product.Reset();
      slot->idle.store(true, std::memory_order_release);
    }
  };

  /// Grows with occupied receiver storage including the unpublished replacement.
  std::vector<std::shared_ptr<AnalysisSlot>> analysis_slots_;
  /// Defines initial GPU placement and maximum admissible output dimensions.
  VisualDeviceSettings settings_;
  /// Borrows the service supplying installed Live policies and capture preferences.
  SettingsSystem* application_settings_ = nullptr;
  /// Retains protected crop settings until the active run settles.
  std::shared_ptr<SettingsSystem::CropSession> crop_session_;
  /// Keeps capture route verification alive until the final operation outcome.
  std::shared_ptr<frameworks::gpu::CaptureQualification> qualification_;
  /// Borrows model acquisition services for asynchronous slot preparation.
  ModelSystem* model_ = nullptr;
  /// Borrows compiled dataset inspection for training geometry resolution.
  DatasetSystem* dataset_ = nullptr;
  /// Orders policy edits against asynchronous click completion.
  std::mutex policy_edits_;
  /// Holds an uncommitted policy tied to its originating settings version.
  std::optional<LivePolicyCandidate> preview_policy_;
  /// Identifies an already previewed mutation to avoid applying it twice on commit.
  std::optional<live::LivePolicyMutation> last_preview_edit_;
  /// Retains sampled layer recipes for validating seed restoration.
  std::vector<live::LiveAssistLayer> confirmed_layers_;
  /// Identifies the installed policy underlying the confirmed layer history.
  std::uint64_t confirmed_version_{};

  /// Replaces confirmed recipes when a different installed version becomes authoritative.
  void ConfirmedVersion(const LivePolicyCandidate& installed) {
    if (confirmed_version_ != installed.version) {
      confirmed_layers_ = installed.policy.layers;
      confirmed_version_ = installed.version;
    }
  }

  /// Permits seed removal or ordered restoration within a confirmed layer and binding.
  bool AdmitsSeeds(const live::LiveDetectionPolicy& draft,
                   const live::LiveDetectionPolicy& next) const {
    for (const auto& layer : next.layers) {
      if (layer.recipe.seeds.empty())
        continue;
      const auto allowed = [&](const auto& history, bool restoring) {
        const auto position = live::live_layer_position(history, layer.id);
        if (!position)
          return false;
        const auto& found = history[*position];
        if (found.binding != layer.binding)
          return false;
        if (restoring &&
            (found.domain != layer.domain || found.outside_domain != layer.outside_domain ||
             found.recipe.color != layer.recipe.color || found.recipe.edge != layer.recipe.edge ||
             found.recipe.connectivity != layer.recipe.connectivity ||
             found.recipe.connected != layer.recipe.connected ||
             found.recipe.closed_only != layer.recipe.closed_only))
          return false;
        // Removal and ordered restoration are allowed only within this layer's
        // established recipe. Extra, reordered, or transferred clicks need a pick.
        auto pos = found.recipe.seeds.begin();
        for (const auto& seed : layer.recipe.seeds) {
          pos = std::find(pos, found.recipe.seeds.end(), seed);
          if (pos == found.recipe.seeds.end())
            return false;
          ++pos;
        }
        return true;
      };
      if (!allowed(draft.layers, false) && !allowed(confirmed_layers_, true))
        return false;
    }
    return true;
  }

  /// Delivers controller observations and collection notifications to the application.
  const SystemEventSink<event_type> events_;
  /// Latches visual event delivery failure across worker callbacks.
  std::atomic_bool visual_events_failed_{};
  /// Receives device-specific diagnostics for failed capture and model work.
  VisualDiagnosticSink diagnostics_{};
  /// Protects shared capture, selection, discovery and control observations.
  mutable std::mutex mutex_;
  /// Records the destination and crop choices used to resolve current save geometry.
  contracts::LiveSaveSelection review_selection_{};
  /// Stores the latest control and image facts for atomic observation.
  LiveSnapshot state_;
  /// Marks startup that successfully claimed worker admission.
  bool capture_started_ = false;
  /// Preserves backend model failure text for transition detection.
  std::string model_error_;
  /// Tracks progress and prepared task facts by installed slot index.
  std::array<PreparedSlot, live::kLiveModelSlots> prepared_{};
  /// Supports class membership queries against the currently published model slots.
  LiveSlotCatalogs slot_catalogs_{};
  /// Wakes callers waiting for capture to leave its running state.
  std::condition_variable settled_;
  /// Signals withdrawal of capture work across the active run.
  std::stop_source run_stop_;
  /// Holds the next crop command for serial processing.
  std::optional<LiveCropCommand> edit_;
  /// Withdraws the prior crop operation when a replacement is queued.
  std::stop_source edit_stop_{std::nostopstate};

  /// Separates a drawable crop edit from the committed processing image.
  struct CropPreview {
    /// Keeps preview pixels available until replacement or crop restoration.
    frameworks::gpu::SystemImageRuntime::CompletedOutput pixels;
    /// Associates preview geometry with its exact presentation identity.
    LiveImageMetadata metadata;
  };

  /// Retains the active edit image without displacing committed analysis.
  std::optional<CropPreview> preview_;
  /// Caches the applied rational frame ceiling to avoid redundant source updates.
  backend::media::capture::SourceRate rate_cap_{};
  /// Shares capture dependencies and the installed sample collector with worker runtimes.
  LiveNativeConfiguration configuration_;
  /// Records the selected GPU ordinal for the current capture and diagnostics.
  int admitted_device_;
  /// Closes admission before discovery and runtime teardown begin.
  bool shutting_down_{};
  /// Caches inventory and in-progress discovery state for repeated requests.
  LiveVideoDevicesChanged devices_;
  /// Signals the discovery worker when an idle scan is requested.
  std::condition_variable_any discovery_ready_;
  /// Serializes capture, assist sampling and runtime retirement on the image owner.
  detail::VisualRuntimeOwner worker_;
  /// Owns the cancellable camera inventory loop.
  std::jthread discovery_;
  /// Wakes the save resolver on settings, crop or collection changes.
  std::condition_variable_any geometry_ready_;
  /// Forces reconsideration of an unchanged destination on a fresh collection start.
  bool reset_geometry_{};
  /// Defers automatic sampling until the requested geometry has resolved.
  bool start_collection_{};
  /// Identifies the latest geometry request so stale resolutions can be discarded.
  std::uint64_t geometry_request_{};
  /// Sequences catalog pages across active and held class mappings.
  std::uint64_t catalog_revision_{};
  /// Retains class definitions behind the advertised active catalog facts.
  backend::ml::runtime::AnalysisCatalog catalog_;
  /// Runs cancellable destination resolution independently of capture work.
  std::jthread geometry_worker_;
};

void LiveSystem::ObservePresentation(LivePresentationFeedback feedback) {
  LiveTelemetry event;
  {
    std::scoped_lock lock(impl_->mutex_);
    if (!impl_->state_.running || !feedback.peer_epoch ||
        feedback.peer_epoch != impl_->input_.peer())
      return;
    auto& performance = impl_->state_.performance;
    const auto previous = performance.timing;
    const auto now = common::system::steady_clock_now_ns();
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
          R"({{"event":"live.presentation.clock","session":{},"revision":{},"texture":{},"surface":{},"publication":{},"status":{},"stamp_ns":{},"first_observed_ns":{},"last_observed_ns":{},"received_ns":{}}})",
          feedback.capture_session, feedback.product_revision, feedback.texture, feedback.surface,
          feedback.publication, static_cast<unsigned>(feedback.status), feedback.monotonic_ns,
          feedback.first_observed_ns, feedback.last_observed_ns, now);
    });
    impl_->receiver_timing_.presented(previous, feedback, now);
    impl_->receiver_timing_.merge(performance);
    if (performance.timing == previous)
      return;
    event = impl_->AdvanceTelemetry();
  }
  impl_->PublishTelemetry(event);
}

LiveSystem::LiveSystem(const VisualDeviceSettings settings, LiveRuntimeFactory factory,
                       SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics,
                       SettingsSystem* application_settings, ModelSystem* model,
                       LiveNativeConfiguration configuration, DatasetSystem* dataset)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), std::move(events), diagnostics,
                                   application_settings, model, std::move(configuration),
                                   dataset)) {
}

LiveSystem::~LiveSystem() = default;

LiveVideoDevicesChanged LiveSystem::RefreshVideoDevices() {
  return impl_->RefreshVideoDevices();
}

void LiveSystem::SettingsChanged() noexcept {
  impl_->SettingsChanged();
}

LiveSnapshot LiveSystem::Start(const LiveStart request) {
  // CLEANUP-IGNORE: Live facade forwarding preserves its domain-specific Start endpoint.
  return impl_->Start(request);
}

LiveSnapshot LiveSystem::EditPolicy(backend::media::live::LivePolicyEdit edit) {
  /// Names the policy mutations and delivery choices used for Live editing.
  namespace live = backend::media::live;
  if (!impl_->application_settings_)
    throw contracts::UnavailableError("Live policy settings are unavailable");
  LiveSnapshot result;
  {
    std::scoped_lock ordered(impl_->policy_edits_);
    std::uint64_t peer;
    {
      std::scoped_lock lock(impl_->mutex_);
      if (impl_->shutting_down_)
        throw contracts::UnavailableError("Live is shutting down");
      peer = impl_->input_.peer();
    }
    auto installed = impl_->application_settings_->live_policy_candidate();
    if (edit.version != installed.version)
      throw contracts::BusyError("Live policy edit is stale");
    const bool preview = edit.delivery == live::LiveEditDelivery::Preview;
    const bool commit = edit.delivery == live::LiveEditDelivery::Commit ||
                        edit.delivery == live::LiveEditDelivery::Apply;
    if (!preview && !commit && edit.delivery != live::LiveEditDelivery::Cancel)
      throw contracts::InvalidIntentError("Invalid Live policy delivery");
    LivePolicyCandidate candidate{installed.version, installed.inherited_confidence};
    {
      std::scoped_lock lock(impl_->mutex_);
      impl_->ConfirmedVersion(installed);
      const auto* drafted = impl_->PreviewLocked(installed.version);
      const auto& prior = drafted ? *drafted : installed.policy;
      if (preview || commit)
        candidate.policy = prior;
      const bool release = drafted && edit.delivery == live::LiveEditDelivery::Commit &&
                           impl_->last_preview_edit_ == edit.mutation;
      if ((preview || edit.delivery == live::LiveEditDelivery::Commit) && !release) {
        auto mutation = edit.mutation;
        if (drafted && commit && impl_->last_preview_edit_) {
          std::visit(
              [&]<class Edit>(Edit& releasing) {
                if constexpr (std::derived_from<Edit, live::LiveOrderedEdit>) {
                  const auto* previous = std::get_if<Edit>(&*impl_->last_preview_edit_);
                  if (!previous || previous->operation != releasing.operation ||
                      previous->index != releasing.index)
                    return;
                  if constexpr (std::same_as<Edit, live::LiveSeedEdit>)
                    if (previous->layer != releasing.layer)
                      return;
                  if (releasing.operation == live::LiveListOperation::Move)
                    releasing.index = previous->destination;
                  if (releasing.operation == live::LiveListOperation::Insert && previous->value &&
                      releasing.value) {
                    if constexpr (requires { releasing.value->id; }) {
                      if (previous->value->id != releasing.value->id)
                        return;
                    }
                    if constexpr (requires { releasing.value->key; }) {
                      if (previous->value->key != releasing.value->key)
                        return;
                    }
                    releasing.operation = live::LiveListOperation::Replace;
                  }
                }
              },
              mutation);
        }
        if (!contracts::apply_live_policy_edit(candidate.policy, mutation) ||
            !impl_->AdmitsSeeds(prior, candidate.policy))
          throw contracts::InvalidIntentError(
              "Live policy requires a valid edit and confirmed seeds");
      }
    }
    if (commit)
      installed = impl_->application_settings_->PublishLivePolicy(candidate);
    std::scoped_lock lock(impl_->mutex_);
    if (preview && peer != impl_->input_.peer())
      throw contracts::BusyError("Live preview peer changed");
    if (preview)
      impl_->last_preview_edit_ = std::move(edit.mutation);
    else if (commit)
      impl_->confirmed_version_ = installed.version;
    else
      impl_->confirmed_layers_ = installed.policy.layers;
    impl_->InstallPolicyReceipt(preview ? std::optional{std::move(candidate)} : std::nullopt);
    result = impl_->state_;
  }
  impl_->Publish(LiveChanged{result});
  return result;
}

LivePolicyRead LiveSystem::Impl::EffectivePolicy() const {
  if (!application_settings_)
    return {};
  // Freeze the preview and its revision while sampling installed Settings.
  // This read only takes the Settings state lock. Persistence and notification
  // run outside that lock, so a writer can finish or notify Live independently.
  std::scoped_lock lock(mutex_);
  return PolicyFromInstalled(application_settings_->live_policy_candidate());
}

LiveSaveGeometry LiveSystem::Impl::ResolveSaveGeometry(
    const contracts::LiveSaveSelection& selected) const {
  /// Identifies the save preferences considered during dataset matching.
  namespace live = backend::media::live;
  /// Selects the concrete image resampling layout for the training destination.
  using backend::imaging::resample::ImageResizeMode;
  const auto& preferences = selected.format;
  const DatasetMatch match(preferences);
  auto result = PendingGeometry(selected);
  const auto fail = [&](std::string_view why) {
    result.phase = LiveSaveGeometryPhase::Failed;
    result.detail = why.substr(0, kVisualFailureByteCapacity);
    return result;
  };
  if (selected.learning_crop) {
    if (!selected.crop.valid())
      return fail("The selected learning crop is unavailable in this capture");
    if (learning_crop_profile(selected.crop).classes.empty())
      return fail("No learning profile matches the selected Live crop");
  }
  if (preferences.size == live::LiveSaveSize::Capture && !selected.crop.valid()) {
    result.detail = "Waiting for a committed capture crop";
    return result;
  }
  std::optional<backend::data::CompiledImageGeometry> bin;
  if (selected.source.available) {
    try {
      if (!dataset_)
        throw contracts::UnavailableError("Compiled dataset inspection is unavailable");
      bin = dataset_->ReadImageGeometry(selected.source.compiled_source);
    } catch (const std::exception& error) {
      if (match.any())
        return fail(error.what());
      result.detail = std::string_view(error.what()).substr(0, kVisualFailureByteCapacity);
    }
  }
  if (bin)
    result.bin_extent = bin->extent;
  if (match.resize && bin)
    result.resize = bin->resize;
  else if (preferences.resize == live::LiveResizePreference::Stretch)
    result.resize = ImageResizeMode::Stretch;
  if (match.extent && !bin)
    return fail("Select an existing compiled dataset or choose Capture or Custom size");
  const auto configured = match.extent                                     ? bin->extent
                          : preferences.size == live::LiveSaveSize::Custom ? preferences.custom
                                                                           : VisualExtent{};
  result.extent = live::live_save_target(preferences.size, configured, selected.crop);
  if (!result.extent.valid() || result.extent.width > backend::data::MAX_IMAGE_EXTENT ||
      result.extent.height > backend::data::MAX_IMAGE_EXTENT)
    return fail("Save dimensions are outside the compiled dataset range");
  result.phase = LiveSaveGeometryPhase::Ready;
  return result;
}

LivePolicyRead LiveSystem::EffectivePolicy() const {
  return impl_->EffectivePolicy();
}

LiveSaveGeometry LiveSystem::ResolveSaveGeometry(
    const contracts::LiveSaveSelection& selected) const {
  return impl_->ResolveSaveGeometry(selected);
}

LiveCatalogPage LiveSystem::ReadCatalog(LiveCatalogCursor cursor) const {
  LiveCatalogFact fact;
  LiveSlotCatalogs slots{};
  std::shared_ptr<const backend::data::catalog::ClassCatalog> admitted;
  {
    std::lock_guard lock(impl_->mutex_);
    if (impl_->state_.held_catalog && impl_->state_.held_catalog->revision == cursor.revision) {
      fact = *impl_->state_.held_catalog;
      admitted = impl_->held_->selection->policy->catalog.catalog;
      slots = impl_->held_->slot_catalogs;
    } else {
      fact = impl_->state_.catalog;
      admitted = impl_->catalog_.catalog;
      slots = impl_->slot_catalogs_;
    }
  }
  if (!cursor.revision || cursor.revision != fact.revision)
    throw contracts::BusyError("Live catalog revision expired");
  if (cursor.row >= fact.rows)
    throw contracts::InvalidIntentError("Live catalog row outside admission");
  LiveCatalogPage page{.cursor = cursor};
  std::uint32_t end{};
  if (fact.domain == backend::data::catalog::ClassReferenceDomain::Foreground) {
    const auto& catalog = *admitted;
    const auto& schema = catalog.keypoints(cursor.row);
    page.key = live::LiveCompiledPolicy::Key(catalog, cursor.row);
    for (std::size_t slot = 0; slot < slots.size(); ++slot)
      if (slots[slot] && slots[slot]->resolve(page.key->name.value))
        page.slot_mask |= 1U << slot;
    page.color = annotation_class_color(cursor.row, catalog.size());
    // At most 16 UTF-8 names plus 16 values from each other canonical schema column.
    // A maximum-width individual class can span any number of replies.
    frameworks::reflection::visit_materialized_members<backend::data::catalog::ClassKeypointSchema>(
        [&]<class Member>(const auto&) {
          const auto& values = schema.*Member::pointer;
          end = std::max(end, static_cast<std::uint32_t>(values.size()));
          if (cursor.offset < values.size()) {
            auto& part = page.schema.*Member::pointer;
            part.assign(values.begin() + cursor.offset,
                        values.begin() + std::min<std::size_t>(values.size(), cursor.offset + 16));
          }
        });
  }
  if (cursor.offset && (cursor.offset >= end || cursor.offset % 16))
    throw contracts::InvalidIntentError("Invalid Live schema page offset");
  if (cursor.offset + 16 < end)
    page.next = LiveCatalogCursor{cursor.revision, cursor.row, cursor.offset + 16};
  else if (cursor.row + 1 < fact.rows)
    page.next = LiveCatalogCursor{cursor.revision, cursor.row + 1, 0};
  return page;
}

LiveSnapshot LiveSystem::StartCollection() {
  return impl_->Collection(true);
}

LiveSnapshot LiveSystem::StopCollection() {
  return impl_->Collection(false);
}

std::optional<live::LiveSampleIdentity> LiveSystem::SavedIdentity(
    const LiveAnalysisRead& read) const {
  if (!read.valid())
    return {};
  return impl_->configuration_.samples->Find(read.analysis().completion());
}

LiveSnapshot LiveSystem::Keep(VisualFrame frame) {
  auto read = ReadAnalysis(frame);
  if (!read.TrainingAvailable())
    throw contracts::UnavailableError("The selected Live training sample has expired");
  if (!read.analysis().completion()->complete())
    throw contracts::UnavailableError("The selected Live training sample has incomplete inference");
  std::lock_guard lock(impl_->mutex_);
  impl_->CheckLearningCrop(read.analysis().completion()->capture());
  // The verified publication retains the original crop and device mask allocation even
  // when its clean receiver copy migrated to another GPU.
  try {
    (void)impl_->configuration_.samples->Keep(read.analysis().completion(), read.selection());
  } catch (const live::LiveSampleBusy& error) {
    throw contracts::BusyError(error.what());
  }
  impl_->state_.collection = impl_->configuration_.samples->state();
  impl_->AdvanceRevision();
  return impl_->state_;
}

LiveSnapshot LiveSystem::Hold(LiveHoldRequest request) {
  std::lock_guard lock(impl_->mutex_);
  if (impl_->shutting_down_ || !impl_->ActiveCapture())
    throw contracts::UnavailableError("Live capture must be active to hold a sample");
  if (request.frame) {
    const auto& frame = *request.frame;
    const bool current = impl_->state_.frame == frame && impl_->committed_ &&
                         impl_->committed_->metadata.frame == frame;
    auto sample = current ? impl_->committed_ : nullptr;
    if (!current && impl_->state_.hold == LiveHoldPhase::Following && !impl_->state_.crop_pending &&
        impl_->state_.capture.mode == LiveCaptureMode::Processing) {
      for (const auto& prior : impl_->offered_)
        if (prior && prior->metadata.frame == frame &&
            prior->metadata.capture.identity == impl_->state_.capture.identity &&
            impl_->committed_ &&
            prior->metadata.model_generation == impl_->committed_->metadata.model_generation)
          sample = prior;
    }
    const bool available =
        frame.valid() && sample && sample->pixels.valid() && sample->analysis->analyzed();
    common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
      const auto& offered = impl_->offered_;
      const auto oldest = std::find_if(offered.rbegin(), offered.rend(),
                                       [](const auto& offer) { return bool(offer); });
      log.debug(
          R"({{"event":"live.hold.request","session":{},"requested":{},"current":{},"offered":{},"previous":{},"oldest":{},"available":{}}})",
          impl_->state_.capture.identity.session, frame.revision, impl_->state_.frame.revision,
          offered[0] ? offered[0]->metadata.frame.revision : 0U,
          offered[1] ? offered[1]->metadata.frame.revision : 0U,
          oldest != offered.rend() ? (*oldest)->metadata.frame.revision : 0U, available);
    });
    if (!available)
      throw contracts::BusyError("The drawn Live analysis has expired");
    const auto& displayed = sample->analysis->decisions();
    if (sample->selection != displayed) {
      auto exact = std::make_shared<LivePublishedSample>(*sample);
      exact->selection = displayed;
      sample = std::move(exact);
      if (current)
        impl_->committed_ = sample;
    }
    impl_->ReleaseHold();
    impl_->Pin(sample, true);
    // Publish the exact selected detection again if a newer image is already
    // installed. The existing held renderer preserves pixel and catalog identity.
    if (!current)
      impl_->RequestView();
  } else {
    impl_->ReleaseHold();
    impl_->state_.hold = LiveHoldPhase::Next;
  }
  return impl_->FinishHoldLocked();
}

LiveSnapshot LiveSystem::Resume() {
  std::lock_guard lock(impl_->mutex_);
  impl_->ReleaseHold();
  return impl_->FinishHoldLocked();
}

LiveSnapshot LiveSystem::PreviewAssist(LivePreviewRequest request) {
  std::scoped_lock lock(impl_->mutex_);
  const auto* following = impl_->held_ ? nullptr : impl_->CurrentAssistSampleLocked();
  const bool selected =
      impl_->held_
          ? impl_->held_->metadata.frame == request.frame
          : following && request.binding.matches(spatial_binding(following->metadata.capture));
  if (!selected || impl_->state_.policy_revision != request.edit_revision)
    throw contracts::BusyError("Live preview selection expired");
  if (impl_->state_.view.preview != request.preview || !impl_->state_.view_failure.empty()) {
    impl_->state_.view.preview = std::move(request.preview);
    impl_->RequestView(true);
    impl_->AdvanceRevision();
    static_cast<void>(impl_->worker_.NotifyContinuation());
  }
  return impl_->state_;
}

LiveSnapshot LiveSystem::AssistClick(LiveAssistClick click) {
  if (!impl_->application_settings_)
    throw contracts::UnavailableError("Live policy settings unavailable");
  std::scoped_lock ordered(impl_->policy_edits_);
  const auto read = EffectivePolicy();
  const auto position = live::live_layer_position(read.policy.layers, click.layer);
  if (!read.SameVersions(click.policy_version, click.edit_revision) || !position)
    throw contracts::BusyError("Live assist layer or draft expired");
  const auto& selected = read.policy.layers[*position];
  std::lock_guard lock(impl_->mutex_);
  const auto* sample = impl_->CurrentAssistSampleLocked();
  if (impl_->shutting_down_ || !sample)
    throw contracts::UnavailableError("Live assist image unavailable");
  const auto binding = spatial_binding(sample->metadata.capture);
  if (!click.binding.matches(binding) || click.held_selection != impl_->state_.held_selection ||
      click.frame.source != sample->metadata.frame.source)
    throw contracts::BusyError("Live assist capture selection changed");
  if (impl_->state_.assist_pending)
    throw contracts::BusyError("Live assist click pending");
  const auto epoch = impl_->selection_epoch_;
  if (click.x >= sample->metadata.frame.extent.width ||
      click.y >= sample->metadata.frame.extent.height ||
      (selected.binding && !selected.binding->matches(binding)))
    throw contracts::InvalidIntentError("Live assist click is outside its bound crop");
  // Retain before releasing the system lock. Output recycling and preview
  // publication cannot invalidate this asynchronous read.
  auto pixels = sample->pixels;
  if (!pixels.valid())
    throw contracts::UnavailableError("Live assist image unavailable");
  std::vector<backend::imaging::raster::AssistInstance> detections;
  if (click.seed && selected.detection_domain) {
    const auto& completion = sample->analysis->completion();
    if (!completion)
      throw contracts::UnavailableError("Live assist detections unavailable");
    const auto policy = impl_->configuration_.policies->Resolve(
        std::make_shared<LivePolicyRead>(read), completion->catalog(), binding);
    policy->DetectionDomain(*position, sample->analysis->regions(), detections);
  }
  if (!impl_->worker_.SubmitOrdered([this, click, epoch, binding, pixels = std::move(pixels),
                                     layer = selected, detections = std::move(detections)](
                                        auto& runtime, std::stop_token stop) mutable
                                        -> detail::VisualRuntimeOwner::Notification {
        LiveAssistClickResult result{.request = click};
        try {
          auto* algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
          if (!algorithm)
            throw contracts::UnavailableError("Live assist engine is unavailable");
          result = algorithm->PickAssist(click, layer, binding, pixels.Borrow(), detections, stop);
        } catch (const frameworks::gpu::ImageStreamExecutionFailure&) {
          throw;
        } catch (const frameworks::gpu::CudaContextFailure&) {
          throw;
        } catch (const frameworks::gpu::CudaError& e) {
          if (e.shared_failure())
            throw;
          result.detail = e.what();
        } catch (const std::exception& e) {
          result.detail = e.what();
        }
        std::scoped_lock completion_order(impl_->policy_edits_);
        std::lock_guard guard(impl_->mutex_);
        if (impl_->selection_epoch_ != epoch)
          return {};
        impl_->state_.assist_pending = false;
        auto installed = impl_->application_settings_->live_policy_candidate();
        const bool current = impl_->committed_ &&
                             spatial_binding(impl_->committed_->metadata.capture) == binding &&
                             impl_->state_.held_selection == click.held_selection &&
                             installed.version == click.policy_version &&
                             impl_->state_.policy_revision == click.edit_revision;
        if (!current) {
          result.eligible = false;
          result.swatch.reset();
          result.detail = "Capture mapping or assist draft changed";
        }
        if (current && (result.eligible || result.swatch)) {
          impl_->ConfirmedVersion(installed);
          if (const auto* preview = impl_->PreviewLocked(installed.version))
            installed.policy = *preview;
          const auto target_position = [&] {
            const auto index = live::live_layer_position(installed.policy.layers, click.layer);
            if (!index)
              throw std::logic_error("Validated Live assist layer disappeared");
            return *index;
          };
          auto target = target_position();
          bool changed = result.swatch.has_value();
          if (result.swatch) {
            auto& color = installed.policy.layers[target].recipe.color;
            color.swatch = *result.swatch;
            color.enabled = true;
          } else {
            auto& selected_layer = installed.policy.layers[target];
            selected_layer.binding = binding;
            live::LiveSeedEdit seed;
            seed.layer = click.layer;
            seed.index = static_cast<std::uint16_t>(selected_layer.recipe.seeds.size());
            seed.value = backend::imaging::AssistSeed{*click.seed, click.x, click.y, click.shape};
            changed = contracts::apply_live_policy_edit(installed.policy, seed);
            // The edit replaces the policy, including its layer storage.
            if (changed)
              target = target_position();
          }
          if (changed) {
            const auto& confirmed = installed.policy.layers[target];
            auto& history = impl_->confirmed_layers_;
            if (const auto index = live::live_layer_position(history, click.layer))
              history[*index] = confirmed;
            else {
              std::erase_if(history, [&](const auto& item) {
                return !live::live_layer_position(installed.policy.layers, item.id);
              });
              history.push_back(confirmed);
            }
            impl_->last_preview_edit_.reset();
            impl_->InstallPolicyReceipt(std::move(installed));
          } else {
            result.eligible = false;
            result.detail = "Live assist seed capacity reached";
          }
        }
        if (result.detail.size() > kVisualFailureByteCapacity)
          result.detail.resize(kVisualFailureByteCapacity);
        impl_->state_.assist_result = std::move(result);
        impl_->AdvanceRevision();
        auto snapshot = impl_->state_;
        return [this, snapshot = std::move(snapshot)] {
          impl_->Publish(LiveChanged{snapshot});
        };
      }))
    throw contracts::UnavailableError("Live assist worker unavailable");
  impl_->state_.assist_pending = true;
  impl_->state_.assist_result.reset();
  impl_->AdvanceRevision();
  return impl_->state_;
}

LiveSnapshot LiveSystem::BeginCropEdit() {
  return impl_->Edit(backend::media::live::BeginLiveCrop{});
}

LiveSnapshot LiveSystem::ApplyCrop(LiveCrop crop) {
  return impl_->Edit(std::move(crop));
}

LiveSnapshot LiveSystem::UndoCrop(backend::media::live::LiveGeometryIdentity identity) {
  return impl_->Edit(backend::media::live::UndoLiveCrop{identity});
}

LiveSnapshot LiveSystem::CancelCropEdit() {
  return impl_->Edit(backend::media::live::CancelLiveCrop{});
}

LiveSnapshot LiveSystem::Stop() noexcept {
  // CLEANUP-IGNORE: Live facade forwarding preserves its domain-specific Stop result.
  return impl_->Stop();
}

void LiveSystem::WaitForCaptureStop() noexcept {
  impl_->WaitForCaptureStop();
}

void LiveSystem::Shutdown() noexcept {
  impl_->Shutdown();
}

LiveSnapshot LiveSystem::snapshot() const {
  return impl_->snapshot();
}

VisualSourceObservation LiveSystem::ObserveSource() const {
  return visual_source::Observe(impl_->mutex_, impl_->state_);
}

// CLEANUP-IGNORE: Live forwards its sealed source API to its own owner and the existing shared renderer.
std::optional<LiveImageMetadata> LiveSystem::ImageSnapshot(const VisualFrame& frame) const {
  std::optional<LiveImageMetadata> result;
  static_cast<void>(VisitImageMetadata(frame, [&](const LiveImageMetadata& metadata) {
    result.emplace(metadata);
    return true;
  }));
  return result;
}

bool LiveSystem::VisitImageMetadata(
    const VisualFrame& frame, const std::function_ref<bool(const LiveImageMetadata&)> visit) const {
  if (!frame.valid())
    return false;
  std::shared_ptr<const LivePublishedSample> sample;
  std::optional<LiveImageMetadata> preview;
  {
    std::scoped_lock lock(impl_->mutex_);
    sample = impl_->SampleLocked(frame, &preview);
  }
  if (preview)
    return visit(*preview);
  if (!sample || !sample->pixels.valid() || !visit(sample->metadata))
    return false;
  if (sample->metadata.analyzed && sample->analysis->completion() && sample->selection) {
    std::lock_guard lock(impl_->mutex_);
    auto& offered = impl_->offered_;
    if (impl_->input_.peer() && impl_->ActiveCapture() &&
        impl_->state_.hold == LiveHoldPhase::Following &&
        impl_->state_.capture.identity == sample->metadata.capture.identity &&
        (!offered[0] || offered[0]->metadata.frame.revision < frame.revision)) {
      // Encoding may finish after a newer commit. Count that commit
      // against the same budget until its own offer arrives.
      const auto end = offered.end() - (impl_->committed_ != sample);
      std::move_backward(offered.begin(), end - 1, end);
      offered[0] = std::move(sample);
    }
  }
  return true;
}

VisualDocumentRead LiveSystem::BorrowDocument(const VisualFrame& frame) const {
  return ReadAnalysis(frame).TakeDocument();
}

VisualTrainingDocumentRead LiveSystem::BorrowHeldTrainingDocument(const VisualFrame& frame) const {
  auto read = ReadAnalysis(frame);
  if (!read.valid())
    return {};
  VisualTrainingDocumentRead result;
  const auto& completion = read.analysis().completion();
  const auto& selection = read.selection();
  if (read.sample_->document && read.TrainingAvailable() && completion->complete() &&
      selection->policy && selection->request) {
    std::lock_guard lock(impl_->mutex_);
    if (read.sample_ == impl_->held_ && impl_->state_.held_selection) {
      const auto& capture = completion->capture();
      impl_->CheckLearningCrop(capture);
      const auto& geometry = impl_->state_.save_geometry;
      std::string_view error;
      if (const auto& catalog = impl_->state_.held_catalog; catalog && !catalog->save_error.empty())
        error = catalog->save_error;
      else if (!geometry.Ready())
        error = geometry.detail.empty() ? std::string_view("Save geometry is unavailable")
                                        : std::string_view(geometry.detail);
      VisualTrainingSource facts{
        .document = read.sample_->document->facts(),
        .frame = completion->frame(),
        .model = completion->generation(),
        .hold = impl_->state_.held_selection,
        .policy_revision = selection->policy->revision,
        .settings_version = selection->request->settings_version,
        .edit_revision = selection->request->edit_revision,
        .capture = spatial_binding(capture),
        .original = SavedIdentity(read),
        .artifact = completion->catalog().artifact ? completion->catalog().artifact->path.string()
                                                   : std::string{},
        .destination = impl_->review_selection_.destination,
        .bin = geometry.bin_extent ? geometry.source.compiled_source : std::string{},
        .size = geometry.size,
        .target = live::live_save_target(geometry.size, geometry.extent,
                                         {capture.sampled.width, capture.sampled.height}),
        .resize = geometry.resize,
        .save_error = std::string(error.substr(0, kTrainingSaveErrorBytes)),
        .crop = impl_->review_selection_.learning_crop};
      DatasetMatch match(impl_->review_selection_.format);
      if (!geometry.bin_extent)
        match.resize = false;
      result.materialize = [completion, selection, facts = std::move(facts),
                            match](std::uint64_t hold) {
        if (!hold || hold != facts.hold)
          throw contracts::InvalidIntentError("The held training selection changed");
        return refine_document(
            live::LiveTrainingSample(completion, selection, facts.crop,
                                     facts.crop ? learning_crop_profile : nullptr),
            facts, match);
      };
    }
  }
  result.exact = std::move(read).TakeDocument();
  return result;
}

mmltk::frameworks::gpu::BorrowedImageProductReadView LiveSystem::BorrowFrame() const {
  return borrow_matching_visual_product(impl_->mutex_, impl_->state_.frame, impl_->worker_);
}

LiveAnalysisRead LiveSystem::ReadAnalysis(const VisualFrame& frame) const {
  if (!frame.valid())
    return {};
  std::shared_ptr<const LivePublishedSample> sample;
  {
    std::scoped_lock lock(impl_->mutex_);
    common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
      log.debug(
          R"({{"event":"live.source.borrow.request","requested":{},"requested_clean":{},"current":{},"held":{},"committed":{},"running":{},"editing":{}}})",
          frame.revision, frame.clean_revision, impl_->state_.frame.revision,
          impl_->held_ ? impl_->held_->metadata.frame.revision : 0U,
          impl_->committed_ ? impl_->committed_->metadata.frame.revision : 0U,
          impl_->state_.running, impl_->state_.capture.mode == LiveCaptureMode::Editing);
    });
    sample = impl_->SampleLocked(frame);
  }
  if (!sample || !sample->analysis)
    return {};
  auto image = sample->pixels.Borrow();
  common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
    log.debug(
        R"({{"event":"live.source.borrow.pixels","requested":{},"planes":{},"revision":{},"matches":{}}})",
        frame.revision, image.plane_count(),
        image.valid() && image.plane_count() ? image.plane(0U).revision() : 0U,
        visual_product_matches_frame(frame, image));
  });
  image = borrow_matching_visual_product(frame, std::move(image));
  if (!image.valid())
    return {};
  return {std::move(sample), std::move(image)};
}

detail::VisualRuntimeOwner& LiveSystem::WorkspaceOwner() const noexcept {
  return impl_->worker_;
}
template class VisualWorkspaceProducer<LiveSystem>;
}  // namespace mmltk::controller

namespace mmltk::controller {
void LiveSystem::Input(WorkspaceMouse mouse) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.Accept(std::move(mouse), visual_source::kind,
                       impl_->worker_.stopped() ? "Live input is unavailable" : nullptr);
}

void LiveSystem::SetInputPeer(std::uint64_t epoch) {
  std::optional<LiveSnapshot> update;
  {
    std::scoped_lock lock(impl_->mutex_);
    const auto previous = impl_->input_.SetPeer(epoch);
    if (previous == epoch)
      return;
    impl_->InvalidateOffersLocked();
    const bool view_changed = impl_->state_.view.preview.view != live::LiveAssistView::Off ||
                              (impl_->held_ && impl_->state_.view != impl_->held_->metadata.view);
    if (view_changed) {
      impl_->state_.view.preview = {};
      impl_->RequestView(true);
    }
    const bool display_changed =
        impl_->receiver_timing_.retire_peer(common::system::steady_clock_now_ns());
    if (display_changed)
      impl_->receiver_timing_.merge(impl_->state_.performance);
    const bool invalidated = display_changed || view_changed || impl_->preview_policy_ ||
                             impl_->state_.assist_pending || impl_->state_.assist_result;
    impl_->ClearAssistLocked();
    if (impl_->preview_policy_) {
      impl_->confirmed_version_ = 0;
      impl_->confirmed_layers_.clear();
      impl_->InstallPolicyReceipt(std::nullopt);
    } else if (invalidated)
      impl_->AdvanceRevision();
    if (previous && impl_->ActiveCapture() &&
        (impl_->state_.crop_pending || !impl_->state_.capture.crop_refusal))
      impl_->QueueEdit(backend::media::live::CancelLiveCrop{});
    if (invalidated)
      update = impl_->state_;
  }
  if (update)
    impl_->Publish(LiveChanged{std::move(*update)});
}
}  // namespace mmltk::controller
