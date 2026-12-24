#include "src/backend/media/live/live_held_renderer.h"
#include "src/backend/media/live/live_skeleton_drawing.h"
#include "src/backend/media/capture/capture_session.h"
#include "src/backend/media/live/live_session_controller.h"
#include "src/backend/media/live/live_types.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/contract/postprocess_selection.h"
#include <cstddef>
#include <cstdlib>
#include "src/controller/subsystems/live/live_system.h"
#include "src/controller/subsystems/live/live_analysis_configuration.h"
#include "src/frameworks/gpu/runtime/system_image_runtime.h"
#include <cuda_runtime_api.h>
#include <optional>
#include <mutex>
#include <new>
#include <atomic>
#include <stdexcept>
#include <thread>
#include <utility>
#include "src/controller/subsystems/live/live_receiver_copy.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/resource_owner_command_authority.h"
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
namespace mmltk::controller {
namespace {
namespace capture = mmltk::backend::media::capture;
namespace media = mmltk::backend::media::live;
namespace gpu = mmltk::frameworks::gpu;
class NativeLiveAlgorithm final : public LiveAlgorithm {
public:
 NativeLiveAlgorithm(const VisualDeviceSettings settings, LiveNativeConfiguration configuration, gpu::DeviceExecution execution)
     : settings_(settings), execution_(std::move(execution)), configuration_(std::move(configuration)), owner_thread_(std::this_thread::get_id()) {}
 ~NativeLiveAlgorithm() override { static_cast<void>(Stop()); }
 void OpenCapture(const LiveCaptureStart& request, std::shared_ptr<const LiveAnalysisConfiguration> analysis, std::stop_token stop) override {
  if (plane_) throw std::logic_error("Live data plane is already active");
  media::LiveDataPlaneConfig config{};
  config.source = request.source;
  config.policies = configuration_.policies;
  config.preferred_crop = request.preferred_crop;
  config.crop_placements = request.crop_placements;
  config.screen_bus_address = configuration_.screen_bus_address;
  config.output_capacity = {settings_.maximum_width, settings_.maximum_height};
  if (request.source == LiveSource::VideoDevice && !capture::video_device_node(request.video_device_path, configuration_.video_device_directory))
   throw contracts::InvalidIntentError("Invalid Live video device path: " + request.video_device_path);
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
  config.resource_worker = gpu::ResourceOwnerWorkerCapability{this, 1U, &NativeLiveAlgorithm::IsCurrent, &NativeLiveAlgorithm::FailCurrent};
  config.ingress_slots = configuration_.ingress_slots;
  // Interactive Live only needs the latest raw input. Hold, Annotation
  // and the display already own independent reads. Reserving the delayed
  // reader's history as well can deny the detector its next DMA grant.
  config.raw_history_slots = configuration_.retained_reader_document ? configuration_.raw_history_slots : 1U;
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
   config.history_inserted = [](void* reader, media::LiveFrameId frame, media::LiveGeometryIdentity epoch) noexcept {
    auto& self = *static_cast<NativeLiveAlgorithm*>(reader);
    {
     std::lock_guard lock(self.reader_mutex_);
     if (!self.remaining_) return;
     if (epoch != self.reader_epoch_ || frame.session != self.successor_.session)
      self.withdrawn_ = true;
     else {
      if (frame.sequence <= self.successor_.sequence) return;
      self.successor_ = frame;
      if (--self.remaining_) return;
     }
    }
    self.Notify();
   };
  }
  plane_ = std::make_unique<media::LiveMediaDataPlane>(config);
  failed_.store(false, std::memory_order_release);
  last_revision_ = 0U;
  delay_next_ = false;
  if (configuration_.retained_reader_document) plane_->publish_manual_overlay(*configuration_.retained_reader_document);
  plane_->set_revision_listener({
   .context = this,
   .notify = &NativeLiveAlgorithm::RevisionReady,
  });
  plane_->set_admitted_run_terminal_listener({
   .context = this,
   .notify = &NativeLiveAlgorithm::TerminalReady,
  });
  analysis_ = std::move(analysis);
  auto factory = ProviderFactory();
  const auto started = plane_->start(factory, stop);
  if (!started.running()) {
   const auto failure = "Live capture session failed to start: " + started.status.message + " (status " + std::to_string(std::to_underlying(started.status.code)) + ")";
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
    if (!settlement.ok()) throw std::runtime_error(failure + "; " + settlement.message);
   }
   throw std::runtime_error(failure);
  }
 }
 void SetRateCap(capture::SourceRate rate) override { plane_->set_rate_cap(rate); }
 void RenderHeld(gpu::SystemImageRuntime& runtime, gpu::SystemImageRuntime::OutputCandidate& destination, const media::LiveAnalysisProduct& selected, media::LiveAnalysisProduct& output,
  std::shared_ptr<const media::LivePolicyRead> policy, media::LiveViewRequest request, media::LiveDisplaySettings display, std::stop_token stop) override {
  held_.Render(runtime, destination, selected, output, std::move(policy), std::move(request), display, stop);
 }
 void RefreshFollowing() override { plane_->refresh_output(); }
 void ConfigurePolicy(std::shared_ptr<const media::LivePolicyRead> policy, media::LiveViewRequest view) override { plane_->configure_policy(std::move(policy), std::move(view)); }
 void ConfigureModel(bool enabled, media::LiveDisplaySettings display) override { plane_->configure_model(enabled, display); }
 void RejectModel(std::uint64_t generation, std::string error) override { plane_->reject_model(generation, std::move(error)); }
 void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration> analysis) override {
  analysis_ = std::move(analysis);
  if (plane_) plane_->replace_provider(ProviderFactory());
 }
 LiveModelState ModelState() const override { return plane_ ? plane_->model_state() : LiveModelState{}; }
 void SetOutputAvailableSink(std::function<void()> sink) override { ready_ = std::move(sink); }
 std::optional<LiveCaptureFacts> CaptureFacts() const override {
  if (!plane_) throw std::logic_error("Live capture is unavailable");
  if (failed_.load(std::memory_order_acquire)) return std::nullopt;
  return plane_->capture_facts();
 }
 capture::Status Edit(LiveCropCommand command, std::stop_token withdrawn) override {
  if (!plane_) return {capture::StatusCode::kNotRunning, "Live screen capture is unavailable"};
  if (configuration_.retained_reader_document) DiscardOutput();
  return plane_->edit(std::move(command), withdrawn);
 }
 std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed_screen_frame) override {
  if (!lease_) {
   const auto observed = plane_->newest_revision();
   if (!observed || observed->revision <= last_revision_) return {};
   if (!media::try_acquire_live_output(plane_.get(), *observed, &NativeLiveAlgorithm::AcquireMediaOutput, &lease_)) return {};
   last_revision_ = observed->revision;
   if (configuration_.retained_reader_document && !lease_.view().capture.preview && !lease_.view().semantic_transparent && !lease_.view().model_generation) {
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
    if (!expired && remaining_) return {};
   }
   if (expired) {
    DiscardOutput();
    return {};
   }
  }
  const auto& output = lease_.view();
  if (observed_screen_frame && output.capture.source == LiveSource::Screen) *observed_screen_frame = lease_.frame_revision().frame;
  return LiveOutputGeometry{{output.width, output.height}, output.capture, output.model_generation, output.display, output.arrival, output.produced_ns, output.binding, output.physical_capture};
 }
 void DiscardOutput() noexcept override {
  if (configuration_.retained_reader_document) {
   std::lock_guard lock(reader_mutex_);
   remaining_ = 0;
   withdrawn_ = false;
  }
  std::move(lease_).Complete();
 }
 bool EnqueueCapture(const mmltk::frameworks::gpu::ImagePlaneView target, mmltk::frameworks::gpu::ImagePlaneView semantic, const std::uintptr_t stream_value, media::LiveCompositeOutputLease& read,
  media::LiveAnalysisProduct& analysis, const std::stop_token stop, bool semantic_already_transparent) override {
  if (stop.stop_requested()) {
   std::move(lease_).Complete();
   return false;
  }
  if (!lease_) throw std::logic_error("Live capture has no acquired output");
  const auto source = lease_.view();
  if (source.width != target.descriptor.width || source.height != target.descriptor.height) throw std::runtime_error("Live composite extent changed unexpectedly");
  read = std::move(lease_);
  const auto status = detail::copy_live_receiver_frame(target, semantic, read, analysis, stream_value, detail::native_live_receiver_copy_operations(), semantic_already_transparent);
  if (status == cudaErrorMemoryAllocation) throw std::bad_alloc{};
  gpu::ensure_cuda_ok(status, "copy Live composite receiver");
  return true;
 }
 bool RenderAnalysis(gpu::ImagePlaneView semantic, std::uintptr_t stream, const media::LiveAnalysisProduct& product, media::LiveDisplaySettings display) override {
  return skeleton_.Draw(semantic, stream, product, display);
 }
 Release ReleaseReceiverResources() noexcept override {
  const bool held_released = held_.Close();
  if (!skeleton_.Release() || !held_released) return {.all_released = false, .failure = release_failure_};
  return {};
 }
 LiveStopResult CloseCapture() noexcept override {
  if (!plane_) return {};
  DiscardOutput();
  LiveStopResult stopped{.operation = plane_->stop()};
  const auto terminal = plane_->admitted_run_terminal();
  stopped.retirement = terminal ? terminal->cleanup_status() : plane_->no_custody_start_settlement();
  if (!terminal && stopped.retirement.ok() && failed_.load(std::memory_order_acquire)) stopped.retirement = {capture::StatusCode::kCudaError, "Live CUDA command owner failed during startup"};
  if (stopped.retirement.ok()) {
   plane_.reset();
   analysis_.reset();
  }
  failed_.store(true, std::memory_order_release);
  return stopped;
 }

private:
 media::LiveAnalysisProviderFactory ProviderFactory() const {
  if (!analysis_) return {};
  std::optional<backend::models::rfdetr::PostprocessSelectionMethod> selection;
  if (const char* method = std::getenv("MMLTK_RFDETR_SELECTION_METHOD")) selection = frameworks::reflection::enum_from_name<backend::models::rfdetr::PostprocessSelectionMethod>(method);
  return [analysis = analysis_, device = settings_.device, selection, result_slots = result_slots_](mmltk::backend::ml::runtime::BorrowedCommandStream stream, std::stop_token stop) {
   auto selected = analysis->prepare(stream, stop);
   return backend::models::rfdetr::MakeRfdetrAnalysisProvider(
    {.artifacts = selected.request,
     .selection = std::move(selected.installed),
     .lane = {
      .device = device,
      .command_stream = stream,
      .static_resolution = static_cast<std::uint32_t>(selected.request.resolution),
      .selection_method = selection,
      .stop = stop,
      .retained_count_slots = result_slots
     }});
  };
 }
 static bool IsCurrent(const void* context, std::uintptr_t) noexcept { return static_cast<const NativeLiveAlgorithm*>(context)->owner_thread_ == std::this_thread::get_id(); }
 static bool FailCurrent(const void* context, std::uintptr_t) noexcept {
  auto& owner = *const_cast<NativeLiveAlgorithm*>(static_cast<const NativeLiveAlgorithm*>(context));
  owner.Fail();
  return true;
 }
 void Notify() noexcept {
  if (ready_) {
   try {
    ready_();
   } catch (...) {}
  }
 }
 void Fail() noexcept {
  failed_.store(true, std::memory_order_release);
  Notify();
 }
 static void RevisionReady(void* context) noexcept { static_cast<NativeLiveAlgorithm*>(context)->Notify(); }
 static void TerminalReady(void* context, const media::LivePhysicalTerminal&) noexcept { static_cast<NativeLiveAlgorithm*>(context)->Fail(); }
 static bool AcquireMediaOutput(void* context, const media::PhysicalFrameRevision revision, media::LiveCompositeOutputLease* output) {
  return context != nullptr && static_cast<media::LiveMediaDataPlane*>(context)->try_acquire_output(revision, output);
 }
 VisualDeviceSettings settings_;
 gpu::DeviceExecution execution_;
 LiveNativeConfiguration configuration_;
 std::thread::id owner_thread_;
 std::unique_ptr<media::LiveMediaDataPlane> plane_;
 std::size_t result_slots_{};
 std::shared_ptr<const LiveAnalysisConfiguration> analysis_;
 media::LiveCompositeOutputLease lease_;
 std::mutex reader_mutex_;
 media::LiveGeometryIdentity reader_epoch_{};
 media::LiveFrameId successor_{};
 std::uint32_t remaining_{};
 bool delay_next_{}, withdrawn_{};
 std::uint64_t last_revision_ = 0U;
 std::atomic_bool failed_{false};
 std::function<void()> ready_;
 media::LiveHeldRenderer held_;
 media::LiveSkeletonDrawing skeleton_;
 const std::exception_ptr release_failure_ = std::make_exception_ptr(std::runtime_error("Live skeleton release failed"));
};
}  // namespace
std::unique_ptr<gpu::SystemImageRuntime> make_native_live_runtime(
 VisualDeviceSettings settings, const LiveNativeConfiguration& configuration, std::shared_ptr<gpu::ImageProductRevisionSequence> revisions) {
 const auto execution = resolve_visual_device_execution(settings);
 mmltk::frameworks::gpu::SystemImageRuntimeConfig config{
  .device = settings.device,
  .model = std::make_unique<NativeLiveAlgorithm>(settings, configuration, execution),
  .context_mode = gpu::DeviceContextMode::PrimaryInterop,
  .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
  // During crop edits one reader may still own an older product. Keep a
  // committed crop, a drawable preview and an unpublished replacement as well.
  .output_buffer_count = LiveAlgorithm::kReceiverSlots,
  .numa_node = settings.numa_node,
  .execution = execution,
  .product_revisions = std::move(revisions),
 };
 return make_visual_runtime(std::move(config));
}
}  // namespace mmltk::controller
