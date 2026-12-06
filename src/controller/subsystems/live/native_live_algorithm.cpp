#include "src/backend/media/capture/capture_session.h"
#include "src/backend/media/live/live_session_controller.h"
#include "src/backend/media/live/live_types.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/controller/subsystems/live/live_system.h"
#include "src/controller/subsystems/live/live_analysis_configuration.h"
#include "src/frameworks/gpu/runtime/system_image_runtime.h"
#include <cuda_runtime_api.h>
#include <optional>
#include <cstring>
#include <vector>
#include "src/backend/imaging/raster/skeleton_projection.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <atomic>
#include <stdexcept>
#include <thread>
#include <utility>
#include "src/controller/subsystems/live/live_receiver_copy.h"
#include "src/frameworks/gpu/cuda/resource_owner_command_authority.h"
import mmltk.backend.imaging.raster;
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
namespace mmltk::controller {
namespace {
namespace capture = mmltk::backend::media::capture;
namespace media = mmltk::backend::media::live;
namespace gpu = mmltk::frameworks::gpu;
// An external reader, committed crop, drawable preview and unpublished replacement.
constexpr std::uint32_t kLiveReceiverSlots = 4;
class NativeLiveAlgorithm final : public LiveAlgorithm {
public:
 NativeLiveAlgorithm(const VisualDeviceSettings settings, LiveNativeConfiguration configuration, gpu::DeviceExecution execution)
     : settings_(settings), execution_(std::move(execution)), configuration_(std::move(configuration)), owner_thread_(std::this_thread::get_id()) {}
 ~NativeLiveAlgorithm() override { static_cast<void>(Stop()); }
 void OpenCapture(const LiveCaptureStart& request, std::shared_ptr<const LiveAnalysisConfiguration> analysis, std::stop_token stop) override {
  if (plane_) throw std::logic_error("Live data plane is already active");
  media::LiveDataPlaneConfig config{};
  config.source = request.source;
  config.preferred_crop = request.preferred_crop;
  config.screen_bus_address = configuration_.screen_bus_address;
  config.output_capacity = {settings_.maximum_width, settings_.maximum_height};
  if (request.source == LiveSource::VideoDevice && !capture::video_device_node(request.video_device_path, configuration_.video_device_directory))
   throw contracts::InvalidIntentError("Invalid Live video device path: " + request.video_device_path);
  config.capture.device_path = request.video_device_path;
  config.capture.device_api = configuration_.capture_api;
  config.capture.cuda_device_index = settings_.device;
  config.capture.execution = execution_;
  config.capture.width = request.extent.width;
  config.capture.height = request.extent.height;
  config.capture.rate_cap = request.rate_cap;
  config.capture.v4l2_buffer_count = configuration_.capture_buffers;
  config.resource_worker = gpu::ResourceOwnerWorkerCapability{this, 1U, &NativeLiveAlgorithm::IsCurrent, &NativeLiveAlgorithm::FailCurrent};
  config.ingress_slots = configuration_.ingress_slots;
  config.raw_history_slots = configuration_.raw_history_slots;
  config.analysis_slots = configuration_.analysis_slots;
  config.retained_analysis_slots = kLiveReceiverSlots;
  config.composite_slots = configuration_.composite_slots;
  config.manual_overlay_slots = configuration_.manual_overlay_slots;
  config.maximum_manual_instances = configuration_.maximum_manual_instances;
  plane_ = std::make_unique<media::LiveMediaDataPlane>(config);
  failed_.store(false, std::memory_order_release);
  last_revision_ = 0U;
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
  return plane_->edit(std::move(command), withdrawn);
 }
 std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed_screen_frame) override {
  if (!lease_) {
   const auto observed = plane_->newest_revision();
   if (!observed || observed->revision <= last_revision_) return {};
   if (!media::try_acquire_live_output(plane_.get(), *observed, &NativeLiveAlgorithm::AcquireMediaOutput, &lease_)) return {};
   last_revision_ = observed->revision;
  }
  const auto& output = lease_.view();
  if (observed_screen_frame && output.capture.source == LiveSource::Screen) *observed_screen_frame = lease_.frame_revision().frame;
  return LiveOutputGeometry{{output.width, output.height}, output.capture, output.model_generation, output.display};
 }
 bool Capture(const mmltk::frameworks::gpu::ImagePlaneView target, mmltk::frameworks::gpu::ImagePlaneView semantic, const std::uintptr_t stream_value, media::LiveAnalysisProduct& analysis,
  const std::stop_token stop) override {
  if (stop.stop_requested()) {
   std::move(lease_).Complete();
   return false;
  }
  if (!lease_) throw std::logic_error("Live capture has no acquired output");
  const auto source = lease_.view();
  if (source.width != target.descriptor.width || source.height != target.descriptor.height) throw std::runtime_error("Live composite extent changed unexpectedly");
  receiver_read_started_ = true;
  const cudaError_t status = detail::copy_live_receiver_frame(target, semantic, lease_, analysis, stream_value, detail::native_live_receiver_copy_operations());
  receiver_read_started_ = static_cast<bool>(lease_);
  if (status != cudaSuccess) throw std::runtime_error(std::string{"Live composite receiver copy failed: "} + cudaGetErrorString(status) + " (" + std::to_string(static_cast<int>(status)) + ")");
  return true;
 }
 void RenderAnalysis(const gpu::ImagePlaneView semantic, const std::uintptr_t stream_value, const media::LiveAnalysisProduct& product, media::LiveDisplaySettings display) override {
  if (semantic.data == 0U) return;
  namespace raster = mmltk::backend::imaging::raster;
  const auto stream = reinterpret_cast<cudaStream_t>(stream_value);
  words_.clear();
  skeletons_.clear();
  if (display.skeletons || display.uncertainty)
   for (const auto& region : product.regions()) {
    if (!region.keypoints_available || !region.class_catalog || region.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground) continue;
    for (std::size_t instance = 0; instance < region.count; ++instance) {
     const auto category = region.class_references[instance];
     if (category < 0 || static_cast<std::size_t>(category) >= region.class_catalog->size()) throw std::invalid_argument("Live skeleton class exceeds catalog");
     const auto& schema = region.class_catalog->keypoints(category);
     if (schema.names.empty()) continue;
     if (region.keypoint_counts[instance] != static_cast<std::int32_t>(schema.names.size())) throw std::invalid_argument("Live skeleton count disagrees with schema");
     if (region.confidences[instance] < display.confidence) continue;
     auto skeleton = raster::append_skeleton_projection(words_, schema, [&](std::size_t joint) {
      const auto& point = region.keypoints[instance * region.keypoint_capacity + joint];
      return raster::SkeletonSample{
       point.x, point.y, point.confidence, display.uncertainty ? std::array<float, 3>{point.covariance_xx, point.covariance_xy, point.covariance_yy} : std::array<float, 3>{}
      };
     });
     skeleton.color = region.colors_rgb[instance];
     skeletons_.push_back(skeleton);
    }
   }
  if (words_.empty()) return;
  const auto bytes = words_.size() * sizeof(std::uint32_t);
  if (!geometry_host_) geometry_host_ = gpu::PinnedHostBuffer::ForCurrentDevice();
  if (!geometry_host_->try_ensure_settled_bytes(bytes)) throw std::length_error("Live skeletons exceed pinned display capacity");
  if (bytes > geometry_capacity_) {
   const auto allocated = geometry_device_.AllocateCandidate([bytes](void*& value) { return cudaMalloc(&value, bytes); });
   if (allocated.failure == cudaErrorMemoryAllocation) throw std::length_error("Live skeletons exceed GPU display capacity");
   gpu::ensure_cuda_ok(allocated.failure, "allocate Live skeleton storage");
   gpu::ensure_cuda_ok(geometry_device_.PromoteCandidate([](void* value) { return cudaFree(value); }).failure, "replace Live skeleton storage");
   geometry_capacity_ = bytes;
  }
  std::memcpy(geometry_host_->data(), words_.data(), bytes);
  gpu::ensure_cuda_ok(cudaMemcpyAsync(geometry_device_.active(), geometry_host_->data(), bytes, cudaMemcpyHostToDevice, stream), "upload Live skeletons");
  raster::MutableBytes target{
   reinterpret_cast<std::uint8_t*>(semantic.data), semantic.descriptor.pitch_bytes, static_cast<int>(semantic.descriptor.width), static_cast<int>(semantic.descriptor.height)
  };
  for (const auto& skeleton : skeletons_)
   gpu::ensure_cuda_ok(
    static_cast<cudaError_t>(raster::raster_projected_skeleton(target, static_cast<const std::uint32_t*>(geometry_device_.active()), skeleton, {stream}, display.skeletons, display.uncertainty)),
    "render Live skeletons");
 }
 Release ReleaseReceiverResources() noexcept override {
  const auto device = geometry_device_.ReleaseAll([](void* value) { return cudaFree(value); });
  const auto host = geometry_host_ ? geometry_host_->ReleaseSettled() : CUDA_SUCCESS;
  if (!device.released() || host != CUDA_SUCCESS) return {.all_released = false, .failure = release_failure_};
  return {};
 }
 LiveStopResult CloseCapture() noexcept override {
  if (!plane_) return {};
  if (receiver_read_started_)
   lease_ = {};
  else
   std::move(lease_).Complete();
  receiver_read_started_ = false;
  LiveStopResult stopped{.operation = plane_->stop()};
  const auto terminal = plane_->admitted_run_terminal();
  stopped.retirement = terminal ? terminal->cleanup_status() : plane_->no_custody_start_settlement();
  if (!terminal && stopped.retirement.ok() && failed_.load(std::memory_order_acquire))
   stopped.retirement = {capture::StatusCode::kCudaError, "Live CUDA command owner failed during startup"};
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
  return [analysis = analysis_, device = settings_.device](mmltk::backend::ml::runtime::BorrowedCommandStream stream, std::stop_token stop) {
   auto selected = analysis->prepare(stream, stop);
   auto provider = backend::models::rfdetr::MakeRfdetrAnalysisProvider(
    {.artifacts = selected.request,
     .device = device,
     .command_stream = stream,
     .static_resolution = static_cast<std::uint32_t>(selected.request.resolution),
     .admission = selected.proof,
     .stop = stop});
   if (provider->physical_status() != backend::ml::runtime::kRuntimeSuccess) return provider;
   try {
    selected.proof->RequireUnchanged(stop);
    if (selected.source_proof) selected.source_proof->RequireUnchanged(stop);
   } catch (...) {
    // Transfer an unretired provider to the media worker with its first
    // physical status, so the provider and borrowed stream stay together.
    if (!provider->Shutdown()) return provider;
    throw;
   }
   return provider;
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
 std::shared_ptr<const LiveAnalysisConfiguration> analysis_;
 media::LiveCompositeOutputLease lease_;
 bool receiver_read_started_{};
 std::uint64_t last_revision_ = 0U;
 std::atomic_bool failed_{false};
 std::function<void()> ready_;
 std::vector<std::uint32_t> words_;
 std::vector<mmltk::backend::imaging::raster::SkeletonProjection> skeletons_;
 gpu::CudaHighWaterAllocation<void*> geometry_device_;
 std::unique_ptr<gpu::PinnedHostBuffer> geometry_host_;
 std::size_t geometry_capacity_ = 0;
 const std::exception_ptr release_failure_ = std::make_exception_ptr(std::runtime_error("Live skeleton release failed"));
};
}  // namespace
std::unique_ptr<gpu::SystemImageRuntime> make_native_live_runtime(VisualDeviceSettings settings, const LiveNativeConfiguration& configuration, std::shared_ptr<gpu::ImageProductRevisionSequence> revisions) {
  const auto execution = resolve_visual_device_execution(settings);
  mmltk::frameworks::gpu::SystemImageRuntimeConfig config{
   .device = settings.device,
   .model = std::make_unique<NativeLiveAlgorithm>(settings, configuration, execution),
   .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
   // During crop edits one reader may still own an older product. Keep a
   // committed crop, a drawable preview and an unpublished replacement as well.
   .output_buffer_count = kLiveReceiverSlots,
   .numa_node = settings.numa_node,
   .execution = execution,
   .product_revisions = std::move(revisions),
  };
  return make_visual_runtime(std::move(config));
}
}  // namespace mmltk::controller
