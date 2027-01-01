#include "backend/media/live/drawing/live_held_renderer.h"
#include "backend/media/live/drawing/live_skeleton_drawing.h"
#include "backend/media/capture/capture_session.h"
#include "backend/media/live/live_session_controller.h"
#include "backend/media/live/live_types.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/contract/postprocess_selection.h"
#include <cstddef>
#include <cstdlib>
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/overlay/manual_overlay_document.h"
#include "live_algorithm.h"
#include "live_system.h"
#include "analysis/live_analysis_configuration.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include <cuda_runtime_api.h>
#include <optional>
#include <mutex>
#include <new>
#include <atomic>
#include <stdexcept>
#include <thread>
#include <utility>
#include "live_receiver_copy.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/resource_owner_command_authority.h"
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;

namespace mmltk::controller {
namespace {
/// Provides device validation and rate types for native capture.
namespace capture = mmltk::backend::media::capture;
/// Names the Live data plane and retained output types.
namespace media = mmltk::backend::media::live;
/// Identifies GPU execution and image resources used by the native receiver.
namespace gpu = mmltk::frameworks::gpu;

/// Connects the Live media producer to the controller image runtime.
class NativeLiveAlgorithm final : public LiveAlgorithm {
public:
  /// Captures execution settings and records the resource owner thread for callbacks.
  NativeLiveAlgorithm(const VisualDeviceSettings settings, LiveNativeConfiguration configuration,
                      gpu::DeviceExecution execution)
      : settings_(settings),
        execution_(std::move(execution)),
        configuration_(std::move(configuration)),
        owner_thread_(std::this_thread::get_id()) {}

  /// Stops any remaining capture before destroying the media owner.
  ~NativeLiveAlgorithm() override { static_cast<void>(Stop()); }

  /// Validates camera paths and opens a single media plane. Cancelled startup returns quietly only
  /// after custody ends, callbacks join and cleanup succeeds.
  void OpenCapture(const LiveCaptureStart& request,
                   std::shared_ptr<const LiveAnalysisConfiguration> analysis,
                   std::stop_token stop) override {
    if (plane_)
      throw std::logic_error("Live data plane is already active");
    media::LiveDataPlaneConfig config{};
    config.source = request.source;
    config.policies = configuration_.policies;
    config.preferred_crop = request.preferred_crop;
    config.crop_placements = request.crop_placements;
    config.screen_bus_address = configuration_.screen_bus_address;
    config.output_capacity = {settings_.maximum_width, settings_.maximum_height};
    if (request.source == LiveSource::VideoDevice &&
        !capture::video_device_node(request.video_device_path,
                                    configuration_.video_device_directory))
      throw contracts::InvalidIntentError("Invalid Live video device path: " +
                                          request.video_device_path);
    config.capture.device_path = request.video_device_path;
    config.capture.selection = request.selection;
    config.capture.graphics_session = configuration_.graphics_session;
    config.capture.qualification = request.qualification;
    config.capture.device_api = configuration_.capture_api;
    config.capture.cuda_device_index = settings_.device;
    config.capture.execution = execution_;
    config.capture.width = request.extent.width;
    config.capture.height = request.extent.height;
    config.capture.rate_cap = request.rate_cap;
    config.capture.v4l2_buffer_count = configuration_.capture_buffers;
    config.resource_worker = gpu::ResourceOwnerWorkerCapability{
      this, 1U, &NativeLiveAlgorithm::IsCurrent, &NativeLiveAlgorithm::FailCurrent};
    config.ingress_slots = configuration_.ingress_slots;
    // Interactive Live only needs the latest raw input. Hold, Annotation
    // and the display already own independent reads. Reserving the delayed
    // reader's history as well can deny the detector its next DMA grant.
    config.raw_history_slots =
        configuration_.retained_reader_document ? configuration_.raw_history_slots : 1U;
    config.analysis_slots = configuration_.analysis_slots;
    config.retained_analysis_slots = LiveAlgorithm::kReceiverSlots;
    config.composite_slots = configuration_.composite_slots;
    result_slots_ = config.result_slot_count();
    config.manual_overlay_slots = configuration_.manual_overlay_slots;
    config.maximum_manual_instances = configuration_.maximum_manual_instances;
    config.samples = configuration_.samples;
    config.detection_completed = configuration_.detection_completed;
    if (configuration_.retained_reader_document) {
      config.history_reader = this;
      config.history_inserted = [](void* reader, media::LiveFrameId frame,
                                   media::LiveGeometryIdentity epoch) noexcept {
        auto& self = *static_cast<NativeLiveAlgorithm*>(reader);
        {
          std::lock_guard lock(self.reader_mutex_);
          if (!self.remaining_)
            return;
          if (epoch != self.reader_epoch_ || frame.session != self.successor_.session)
            self.withdrawn_ = true;
          else {
            if (frame.sequence <= self.successor_.sequence)
              return;
            self.successor_ = frame;
            if (--self.remaining_)
              return;
          }
        }
        self.Notify();
      };
    }
    plane_ = std::make_unique<media::LiveMediaDataPlane>(config);
    failed_.store(false, std::memory_order_release);
    last_revision_ = 0U;
    delay_next_ = false;
    if (configuration_.retained_reader_document)
      plane_->publish_manual_overlay(*configuration_.retained_reader_document);
    plane_->set_revision_listener({
      .context = this,
      .notify = &NativeLiveAlgorithm::RevisionReady,
    });
    plane_->set_admitted_run_terminal_listener({
      .context = this,
      .notify = &NativeLiveAlgorithm::TerminalReady,
    });
    analysis_ = std::move(analysis);
    const auto started = plane_->start(Providers(), stop);
    if (!started.running()) {
      const auto failure = "Live capture session failed to start: " + started.status.message +
                           " (status " + std::to_string(std::to_underlying(started.status.code)) +
                           ")";
      if (started.valid() && !started.has_custody() && (stop.stop_requested())) {
        // NoCustody is published after PhysicalResources destruction. Joining also
        // settles callbacks. The media owner independently records every CUDA
        // cleanup failure; the first operation cause is never its safety proof.
        static_cast<void>(plane_->stop());
        const auto settlement = plane_->no_custody_start_settlement();
        if (settlement.ok() && !failed_.load(std::memory_order_acquire)) {
          plane_.reset();
          analysis_.reset();
          return;
        }
        if (!settlement.ok())
          throw std::runtime_error(failure + "; " + settlement.message);
      }
      throw std::runtime_error(failure);
    }
  }

  /// Forwards a rational frame ceiling to the running producer.
  void SetRateCap(capture::SourceRate rate) override { plane_->set_rate_cap(rate); }

  /// Renders a retained selection into the supplied destination with cooperative cancellation.
  void RenderHeld(gpu::SystemImageRuntime& runtime,
                  gpu::SystemImageRuntime::OutputCandidate& destination,
                  const media::LiveAnalysisProduct& selected, media::LiveAnalysisProduct& output,
                  std::shared_ptr<const media::LivePolicyRead> policy,
                  media::LiveViewRequest request, media::LiveDisplaySettings display,
                  std::stop_token stop) override {
    held_.Render(runtime, destination, selected, output, std::move(policy), std::move(request),
                 display, stop);
  }

  /// Requests a new producer view after following resumes.
  void RefreshFollowing() override { plane_->refresh_output(); }

  /// Updates the media plane with a shared policy and requested view.
  void ConfigurePolicy(std::shared_ptr<const media::LivePolicyRead> policy,
                       media::LiveViewRequest view) override {
    plane_->configure_policy(std::move(policy), std::move(view));
  }

  /// Applies inference enablement, display settings and following status to the producer.
  void ConfigureModel(bool enabled, media::LiveDisplaySettings display, bool following) override {
    plane_->configure_model(enabled, display, following);
  }

  /// Rejects the indicated model generation with its diagnostic.
  void RejectModel(std::uint64_t generation, std::string error) override {
    plane_->reject_model(generation, std::move(error));
  }

  /// Retains new slot preparations and refreshes providers on an active plane.
  void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration> analysis) override {
    analysis_ = std::move(analysis);
    if (plane_)
      plane_->replace_provider(Providers());
  }

  /// Returns backend admission state or an empty state before installation.
  LiveModelState ModelState() const override {
    return plane_ ? plane_->model_state() : LiveModelState{};
  }

  /// Stores the wakeup used for newly available revisions and terminal conditions.
  void SetOutputAvailableSink(std::function<void()> sink) override { ready_ = std::move(sink); }

  /// Requires an open plane and returns empty after a terminal failure.
  std::optional<LiveCaptureFacts> CaptureFacts() const override {
    if (!plane_)
      throw std::logic_error("Live capture is unavailable");
    if (failed_.load(std::memory_order_acquire))
      return std::nullopt;
    return plane_->capture_facts();
  }

  /// Withdraws delayed reads before applying a cancellable media crop command.
  capture::Status Edit(LiveCropCommand command, std::stop_token withdrawn) override {
    if (!plane_)
      return {capture::StatusCode::kNotRunning, "Live screen capture is unavailable"};
    if (configuration_.retained_reader_document)
      DiscardOutput();
    return plane_->edit(std::move(command), withdrawn);
  }

  /// Reports an existing lease or a newer unconsumed producer revision.
  bool OutputPending() const noexcept override { return lease_ || PendingRevision().has_value(); }

  /// Acquires a fresh output or defers an integration read until history advances.
  std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed_screen_frame) override {
    if (!lease_) {
      const auto observed = PendingRevision();
      if (!observed)
        return {};
      if (!media::try_acquire_live_output(plane_.get(), *observed,
                                          &NativeLiveAlgorithm::AcquireMediaOutput, &lease_))
        return {};
      last_revision_ = observed->revision;
      if (configuration_.retained_reader_document && !lease_.view().capture.preview &&
          !lease_.view().semantic_transparent && !lease_.view().model_generation) {
        delay_next_ = !delay_next_;
        if (!delay_next_) {
          std::lock_guard lock(reader_mutex_);
          reader_epoch_ = lease_.view().capture.identity;
          remaining_ = configuration_.raw_history_slots;
          successor_ = observed->frame;
        }
      }
    }
    if (configuration_.retained_reader_document) {
      bool expired = plane_->capture_facts().identity != lease_.view().capture.identity;
      {
        std::lock_guard lock(reader_mutex_);
        expired = expired || withdrawn_ || failed_.load(std::memory_order_acquire);
        if (!expired && remaining_)
          return {};
      }
      if (expired) {
        DiscardOutput();
        return {};
      }
    }
    const auto& output = lease_.view();
    if (observed_screen_frame && output.capture.source == LiveSource::Screen)
      *observed_screen_frame = lease_.frame_revision().frame;
    return LiveOutputGeometry{{output.width, output.height},
                              output.capture,
                              output.model_generation,
                              output.display,
                              output.arrival,
                              output.produced_ns,
                              output.binding,
                              output.physical_capture,
                              output.pacing};
  }

  /// Settles the unused lease and clears delayed reader state.
  void DiscardOutput() noexcept override {
    if (configuration_.retained_reader_document) {
      std::lock_guard lock(reader_mutex_);
      remaining_ = 0;
      withdrawn_ = false;
    }
    std::move(lease_).Complete();
  }

  /// Completes the lease on cancellation. Otherwise moves it to the caller before copy submission,
  /// which can throw even after ownership transfers.
  bool EnqueueCapture(const mmltk::frameworks::gpu::ImagePlaneView target,
                      mmltk::frameworks::gpu::ImagePlaneView semantic,
                      const std::uintptr_t stream_value, media::LiveCompositeOutputLease& read,
                      media::LiveAnalysisProduct& analysis, const std::stop_token stop,
                      bool semantic_already_transparent) override {
    if (stop.stop_requested()) {
      std::move(lease_).Complete();
      return false;
    }
    if (!lease_)
      throw std::logic_error("Live capture has no acquired output");
    if (!detail::live_receiver_extent_matches(lease_.view(), target))
      throw std::runtime_error("Live composite extent changed unexpectedly");
    read = std::move(lease_);
    const auto status = detail::copy_live_receiver_frame(
        target, semantic, read, analysis, stream_value,
        detail::native_live_receiver_copy_operations(), semantic_already_transparent);
    if (status == cudaErrorMemoryAllocation)
      throw std::bad_alloc{};
    gpu::ensure_cuda_ok(status, "copy Live composite receiver");
    return true;
  }

  /// Draws skeletons on the semantic plane and reports whether drawing changed it.
  bool RenderAnalysis(gpu::ImagePlaneView semantic, std::uintptr_t stream,
                      const media::LiveAnalysisProduct& product,
                      media::LiveDisplaySettings display) override {
    return skeleton_.Draw(semantic, stream, product, display);
  }

  /// Closes held rendering and skeleton resources, reporting incomplete release.
  Release ReleaseReceiverResources() noexcept override {
    const bool held_released = held_.Close();
    if (!skeleton_.Release() || !held_released)
      return {.all_released = false, .failure = release_failure_};
    return {};
  }

  /// Stops capture and retains the plane if safe resource retirement cannot be established.
  LiveStopResult CloseCapture() noexcept override {
    if (!plane_)
      return {};
    DiscardOutput();
    LiveStopResult stopped{.operation = plane_->stop()};
    const auto terminal = plane_->admitted_run_terminal();
    stopped.retirement =
        terminal ? terminal->cleanup_status() : plane_->no_custody_start_settlement();
    if (!terminal && stopped.retirement.ok() && failed_.load(std::memory_order_acquire))
      stopped.retirement = {capture::StatusCode::kCudaError,
                            "Live CUDA command owner failed during startup"};
    if (stopped.retirement.ok()) {
      plane_.reset();
      analysis_.reset();
    }
    failed_.store(true, std::memory_order_release);
    return stopped;
  }

private:
  /// Requires an open media plane and returns only a revision newer than the last successful
  /// acquisition.
  std::optional<media::PhysicalFrameRevision> PendingRevision() const noexcept {
    const auto observed = plane_->newest_revision();
    if (!observed || observed->revision <= last_revision_)
      return {};
    return observed;
  }

  /// Builds deferred RF-DETR providers from configured slots with retained result capacity.
  media::LiveAnalysisProviders Providers() const {
    if (!analysis_)
      return {};
    std::optional<backend::models::rfdetr::PostprocessSelectionMethod> selection;
    if (const char* method = std::getenv("MMLTK_RFDETR_SELECTION_METHOD"))
      selection = frameworks::reflection::enum_from_name<
          backend::models::rfdetr::PostprocessSelectionMethod>(method);
    media::LiveAnalysisProviders providers{};
    for (std::size_t id = 0; id < providers.size(); ++id) {
      const auto& analysis = analysis_->slots[id];
      if (!analysis)
        continue;
      providers[id].identity = analysis;
      providers[id].create = [analysis, device = settings_.device, selection,
                              result_slots = result_slots_](
                                 mmltk::backend::ml::runtime::BorrowedCommandStream stream,
                                 std::stop_token stop) {
        auto selected = analysis->prepare(stream, stop);
        return backend::models::rfdetr::MakeRfdetrAnalysisProvider(
            {.artifacts = selected.request,
             .selection = std::move(selected.installed),
             .lane = {.device = device,
                      .command_stream = stream,
                      .static_resolution = static_cast<std::uint32_t>(selected.request.resolution),
                      .selection_method = selection,
                      .stop = stop,
                      .retained_count_slots = result_slots}});
      };
    }
    return providers;
  }

  /// Checks whether a resource callback ran on the constructing thread.
  static bool IsCurrent(const void* context, std::uintptr_t) noexcept {
    return static_cast<const NativeLiveAlgorithm*>(context)->owner_thread_ ==
           std::this_thread::get_id();
  }

  /// Marks the resource owner failed and acknowledges the failure callback.
  static bool FailCurrent(const void* context, std::uintptr_t) noexcept {
    auto& owner =
        *const_cast<NativeLiveAlgorithm*>(static_cast<const NativeLiveAlgorithm*>(context));
    owner.Fail();
    return true;
  }

  /// Invokes the optional receiver wakeup without leaking callback exceptions.
  void Notify() noexcept {
    if (ready_) {
      try {
        ready_();
      } catch (...) {
      }
    }
  }

  /// Latches capture failure and wakes the receiver to observe it.
  void Fail() noexcept {
    failed_.store(true, std::memory_order_release);
    Notify();
  }

  /// Signals that a newly published producer revision may be acquired.
  static void RevisionReady(void* context) noexcept {
    static_cast<NativeLiveAlgorithm*>(context)->Notify();
  }

  /// Converts a terminal media notification into a receiver failure signal.
  static void TerminalReady(void* context, const media::LivePhysicalTerminal&) noexcept {
    static_cast<NativeLiveAlgorithm*>(context)->Fail();
  }

  /// Attempts to acquire the exact media revision from a nonnull plane.
  static bool AcquireMediaOutput(void* context, const media::PhysicalFrameRevision revision,
                                 media::LiveCompositeOutputLease* output) {
    return context != nullptr &&
           static_cast<media::LiveMediaDataPlane*>(context)->try_acquire_output(revision, output);
  }

  /// Defines the receiving GPU ordinal and maximum output pixel dimensions.
  VisualDeviceSettings settings_;
  /// Shares the resolved GPU execution arrangement with source capture.
  gpu::DeviceExecution execution_;
  /// Retains capture dependencies and integration hooks while the algorithm is alive.
  LiveNativeConfiguration configuration_;
  /// Identifies the thread authorized for owner-bound GPU resource operations.
  std::thread::id owner_thread_;
  /// Owns producer execution until shutdown establishes successful retirement.
  std::unique_ptr<media::LiveMediaDataPlane> plane_;
  /// Budgets provider result storage for active and retained analysis.
  std::size_t result_slots_{};
  /// Keeps current slot preparations alive across deferred provider creation.
  std::shared_ptr<const LiveAnalysisConfiguration> analysis_;
  /// Reserves a composite output until receiver submission or explicit discard.
  media::LiveCompositeOutputLease lease_;
  /// Protects delayed reader tracking against concurrent history insertion callbacks.
  std::mutex reader_mutex_;
  /// Detects geometry changes that invalidate the delayed manual frame.
  media::LiveGeometryIdentity reader_epoch_{};
  /// Tracks the latest distinct source frame counted toward history advancement.
  media::LiveFrameId successor_{};
  /// Counts newer history entries needed before releasing a delayed read.
  std::uint32_t remaining_{};
  /// Alternates eligible manual overlay acquisitions into the delayed reader path.
  bool delay_next_{};
  /// Indicates a session or geometry change invalidated the waiting reader.
  bool withdrawn_{};
  /// Prevents reacquiring the same or older producer revision.
  std::uint64_t last_revision_ = 0U;
  /// Shares terminal status between media callbacks and the capture owner.
  std::atomic_bool failed_{false};
  /// Wakes controller capture work on new output or failure.
  std::function<void()> ready_;
  /// Reuses rendering resources for policy changes on a pinned detection.
  media::LiveHeldRenderer held_;
  /// Owns semantic drawing resources for projected keypoints.
  media::LiveSkeletonDrawing skeleton_;
  /// Preserves a preallocated diagnostic for use during nonthrowing release.
  const std::exception_ptr release_failure_ =
      std::make_exception_ptr(std::runtime_error("Live skeleton release failed"));
};
}  // namespace

std::unique_ptr<gpu::SystemImageRuntime> make_native_live_runtime(
    VisualDeviceSettings settings, const LiveNativeConfiguration& configuration,
    std::shared_ptr<gpu::ImageProductRevisionSequence> revisions) {
  const auto execution = resolve_visual_device_execution(settings);
  // During crop edits one reader may still own an older product. Keep a
  // committed crop, a drawable preview and an unpublished replacement as well.
  return make_visual_runtime(
      settings, execution, std::move(revisions), LiveAlgorithm::kReceiverSlots,
      std::make_unique<NativeLiveAlgorithm>(settings, configuration, execution),
      gpu::DeviceContextMode::PrimaryInterop);
}
}  // namespace mmltk::controller
