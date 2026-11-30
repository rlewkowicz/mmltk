#include "detail/live_session_owner.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/common/types/generation.h"
#include <algorithm>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <spdlog/spdlog.h>
#include <drm_fourcc.h>
#include <stdexcept>
#include <utility>
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
namespace runtime = mmltk::backend::ml::runtime;
LiveMediaDataPlane::Impl::Processing::Processing(
 Impl& run, LivePhysicalCudaContext context, capture::CaptureSession* camera, VisualExtent size, bool editing, const std::shared_ptr<runtime::AnalysisProvider>& provider)
    : owner(run),
      capacity(size),
      cuda(context),
      ingress(camera, size, run.config_.ingress_slots, cuda),
      fanout(ingress, run.config_.fanout_slots, size.width, size.height, cuda, !editing && bool(provider), !editing),
      analyzer(!editing && provider ? std::make_unique<LiveAnalyzerWorker>(fanout, run.config_.analysis_slots, run.config_.analysis_regions, size.width, size.height, cuda) : nullptr),
      manual_overlay(!editing ? std::make_unique<LiveManualOverlayWorker>(
                                 run.manual_document_, run.config_.manual_overlay_slots, size.width, size.height, run.config_.maximum_manual_instances, run.config_.manual_overlay_uploads, cuda)
                              : nullptr),
      compositor(fanout, analyzer.get(), manual_overlay.get(), run.completed_frames_, run.config_.composite_slots, size.width, size.height, cuda) {
 auto wake = [this] { owner.wake(); };
 ingress.set_ready_listener(wake);
 ingress.set_failure_listener([this](capture::Status status) { owner.record_failure(std::move(status)); });
 fanout.set_ready_listener(wake);
 fanout.set_raw_readback_listener(wake);
 if (analyzer) {
  analyzer->set_provider(provider);
  analyzer->set_ready_listener(wake);
 }
 if (manual_overlay) manual_overlay->set_ready_listener(wake);
 compositor.set_completion_listener(wake);
 compositor.set_revision_listener([this] { owner.publish_revision(); });
}
void LiveMediaDataPlane::Impl::Processing::start() {
 ingress.start();
 if (analyzer) analyzer->start();
 if (manual_overlay) manual_overlay->start();
 fanout.start();
 compositor.start();
}
LiveMediaDataPlane::Impl::PhysicalResources::PhysicalResources(Impl& run, const LiveDataPlaneConfig& config)
    : owner(run),
      commands(config.resource_worker),
      cuda(commands.binding(), {.device = config.capture.cuda_device_index, .context = &run, .record_failure = &Impl::RecordCudaFailure}, config.device_api),
      region(config.output_capacity) {
 retired.reserve(config.composite_slots);
 auto scope = cuda.scope();
 if (!scope || scope.Record(cudaStreamCreateWithFlags(&analysis_stream, cudaStreamNonBlocking)) != cudaSuccess) throw std::runtime_error("create Live canonical analysis command stream");
}
LiveMediaDataPlane::Impl::PhysicalResources::~PhysicalResources() {
 close_admission();
 retired.clear();
 preview.reset();
 cropped.reset();
 auto scope = cuda.scope();
 provider.reset();
 cuda.Record(retire_live_local_handle(analysis_stream, static_cast<cudaStream_t>(nullptr), [&scope](cudaStream_t stream) noexcept {
  if (!scope) return cudaErrorNotPermitted;
  const auto synchronized = scope.Record(cudaStreamSynchronize(stream));
  const auto destroyed = scope.Record(cudaStreamDestroy(stream));
  return synchronized != cudaSuccess ? synchronized : destroyed;
 }));
}
capture::CaptureSessionStartResult LiveMediaDataPlane::Impl::PhysicalResources::start(LiveAnalysisProviderFactory factory) {
 const auto& config = owner.config_;
 if (factory.valid()) {
  auto scope = cuda.scope();
  if (!scope) throw std::runtime_error("enter Live provider admission scope");
  try {
   provider = factory({.native_handle = reinterpret_cast<std::uintptr_t>(analysis_stream), .valid = true});
  } catch (const std::exception& e) {
   // Preserve admission's own cause before the device scope reports restoration.
   owner.record_failure({capture::StatusCode::kInternalError, e.what()});
   throw;
  }
  if (!provider) throw std::runtime_error("Live analysis provider construction failed");
  if (provider->keypoint_capacity() > backend::data::catalog::kKeypointsPerClassCapacity) throw std::invalid_argument("Live provider joint capacity exceeds catalog bounds");
 }
 common::logging::log_if_enabled(
  "live", spdlog::level::debug, [&](auto& log) { log.debug("Live source={} analysis_admitted={} device={}", static_cast<unsigned>(config.source), bool(provider), cuda.device()); });
 {
  std::lock_guard lock(owner.lifecycle_);
  if (owner.stop_requested_) return {capture::CaptureSessionStartPhase::NoCustody, {capture::StatusCode::kPermissionCancelled, "Live start cancelled"}, {}};
 }
 if (config.source == LiveSource::Screen) {
  auto scope = cuda.scope();
  if (!scope) throw std::runtime_error("enter Live screen transfer scope");
  transfer = std::make_unique<ScreenFrameTransfer>(cuda.device(), retirement);
  common::logging::log_if_enabled("live", spdlog::level::debug, [&](auto& log) {
   const auto& formats = transfer->dma_formats();
   log.debug(R"({{"event":"live.screen.dma_formats","device":{},"linear_xrgb":{},"pairs":{}}})", cuda.device(),
    std::ranges::find(formats, capture::ScreenDmaFormat{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}) != formats.end(), formats.size());
  });
  screen = std::make_unique<capture::ScreenCaptureSession>(
   capture::ScreenCaptureOptions{.fps = config.capture.fps, .dma_formats = transfer->dma_formats(), .changed = [this] { owner.wake(); }, .bus_address = config.screen_bus_address});
  identity = screen->identity();
  return {capture::CaptureSessionStartPhase::Running, {}, identity};
 }
 camera = std::make_unique<capture::CaptureSession>(config.capture);
 camera->set_state_listener([this] { owner.wake(); });
 camera->set_filled_frame_listener([this] { owner.wake(); });
 if (auto status = activate({{config.capture.width, config.capture.height}, {}}); !status.ok()) return {capture::CaptureSessionStartPhase::NoCustody, std::move(status), {}};
 auto result = camera->start();
 identity = result.identity;
 return result;
}
void LiveMediaDataPlane::Impl::PhysicalResources::deactivate() noexcept {
 if (!current) return;
 {
  std::lock_guard lock(owner.lifecycle_);
  owner.published_processing_ = nullptr;
 }
 current->settle();
 current = nullptr;
}
void LiveMediaDataPlane::Impl::PhysicalResources::collect_retired() {
 // Each retained graph owns at least one of the run's bounded output leases.
 // Destroy the graph on the issuing worker, outside the lifecycle lock.
 std::erase_if(retired, [this](const auto& graph) {
  std::lock_guard lock(owner.lifecycle_);
  return graph->readers == 0;
 });
}
capture::Status LiveMediaDataPlane::Impl::PhysicalResources::activate(LiveOutputGeometry output, const capture::ScreenFrame* frame, bool permit_capacity_refusal, std::stop_token withdrawn) {
 auto& cached = output.capture.preview ? preview : cropped;
 std::unique_ptr<Processing> candidate;
 if (!cached || cached->capacity.width < output.extent.width || cached->capacity.height < output.extent.height) {
  try {
   candidate = std::make_unique<Processing>(owner, permit_capacity_refusal ? cuda.for_crop_preparation() : cuda, camera.get(), output.extent, output.capture.preview, provider);
  } catch (const std::bad_alloc&) {
   if (!permit_capacity_refusal) throw;
   // Candidate destruction reports physical errors directly to the run.
   // The old graph is still installed. A refused edit never commits facts.
   return {capture::StatusCode::kCapacityRefused, "Insufficient memory for the requested Live processing extent"};
  } catch (const gpu::CudaContextFailure& failure) {
   owner.record_failure({capture::StatusCode::kCudaError, failure.what()});
   cuda.Record(cudaErrorUnknown);
   throw;
  }
 }
 if (frame) {
  auto scope = cuda.scope();
  const auto status = scope ? transfer->prepare(frame->storage, output.extent, withdrawn) : transfer->lose_authority(scope.status());
  if (!status.ok()) {
   if (!(withdrawn.stop_requested() && status.code == capture::StatusCode::kNotReady) && !(permit_capacity_refusal && status.code == capture::StatusCode::kCapacityRefused))
    owner.record_failure(status);
   return status;
  }
 }
 deactivate();
 if (candidate) {
  collect_retired();
  {
   std::lock_guard lock(owner.lifecycle_);
   if (cached && cached->readers) retired.push_back(std::move(cached));
  }
  cached = std::move(candidate);
 }
 std::lock_guard lock(owner.lifecycle_);
 if (!owner.first_failure_.ok()) return owner.first_failure_;
 if (owner.stop_requested_ || (screen && screen->stopping())) return {capture::StatusCode::kNotRunning, "Live capture stopped"};
 current = cached.get();
 current->start();
 last_input = 0;
 owner.published_processing_ = current;
 return {};
}
void LiveMediaDataPlane::Impl::PhysicalResources::close_transfer() noexcept {
 if (!transfer) {
  const auto fact = retirement.fact();
  if (fact.terminal) cuda.Record(fact.first_failure);
  return;
 }
 auto scope = cuda.scope();
 auto status = scope ? transfer->close() : transfer->lose_authority(scope.status());
 transfer.reset();
 if (!status.ok()) {
  std::lock_guard lock(owner.lifecycle_);
  owner.transfer_cleanup_ = status;
  owner.record_failure_locked(std::move(status));
 }
}
void LiveMediaDataPlane::Impl::PhysicalResources::close_admission() noexcept {
 bool withdrew = false;
 const auto source_operation = screen ? screen->operation_status() : capture::Status{};
 {
  std::lock_guard lock(owner.lifecycle_);
  if (owner.phase_ == PhysicalPhase::Running) {
   owner.phase_ = PhysicalPhase::Closing;
   withdrew = true;
  }
  owner.record_failure_locked(source_operation);
 }
 if (withdrew) owner.publish_revision();
 deactivate();
 {
  std::unique_lock lock(owner.lifecycle_);
  owner.wake_condition_.wait(lock, [this] { return owner.output_callbacks_.idle(); });
 }
 close_transfer();
 if (screen) screen->request_stop();
}
void LiveMediaDataPlane::Impl::Processing::settle() noexcept {
 std::optional<RawReadbackDelivery> raw_delivery;
 bool raw_active = false;
 {
  std::lock_guard lock(owner.lifecycle_);
  if (owner.raw_readback_.phase == RawReadbackPhase::Pending) {
   raw_delivery = owner.cancel_pending_raw_readback();
  } else {
   raw_active = owner.raw_readback_.phase == RawReadbackPhase::Active;
  }
 }
 std::optional<LiveRawFrameReadbackResult> raw_result;
 compositor.stop();
 if (manual_overlay) manual_overlay->stop();
 if (analyzer) analyzer->stop();
 if (raw_active) raw_result = fanout.settle_raw_readback();
 fanout.stop();
 ingress.settle();
 if (raw_active && !raw_result.has_value()) {
  LiveFrameId frame{};
  {
   std::lock_guard lock(owner.lifecycle_);
   if (owner.raw_readback_.request.has_value()) frame = owner.raw_readback_.request->frame;
  }
  raw_result = LiveRawFrameReadbackResult{frame, nullptr, 0U, false};
 }
 if (raw_result.has_value()) raw_delivery = owner.finish_raw_readback(std::move(*raw_result));
 owner.deliver(std::move(raw_delivery));
}
bool LiveMediaDataPlane::Impl::Processing::drain() {
 bool progressed = false;
 std::optional<RawReadbackDelivery> raw_delivery;
 std::optional<LiveRawFrameReadbackWork> raw_work;
 {
  std::lock_guard lock(owner.lifecycle_);
  if (owner.raw_readback_.phase == RawReadbackPhase::Pending) {
   if (owner.phase_ == PhysicalPhase::Running && !owner.stop_requested_ && owner.first_failure_.ok()) {
    owner.raw_readback_.phase = RawReadbackPhase::Active;
    raw_work = LiveRawFrameReadbackWork{owner.raw_readback_.request->frame, owner.raw_readback_.request->destination.size()};
   } else {
    raw_delivery = owner.cancel_pending_raw_readback();
   }
  }
 }
 std::optional<LiveRawFrameReadbackResult> raw_result;
 {
  auto owner_scope = cuda.scope();
  if (!owner_scope) {
   if (raw_work.has_value()) raw_result = LiveRawFrameReadbackResult{raw_work->frame, nullptr, 0U, false};
  } else {
   raw_result = fanout.take_raw_readback_result();
   if (raw_result.has_value()) progressed = true;
   if (raw_work.has_value()) {
    if (fanout.begin_raw_readback(*raw_work)) {
     progressed = true;
    } else {
     raw_result = LiveRawFrameReadbackResult{raw_work->frame, nullptr, 0U, false};
    }
   }
   if (compositor.drain_completions()) progressed = true;
   if (analyzer && analyzer->drain_releases()) progressed = true;
   if (manual_overlay && manual_overlay->render_pending()) progressed = true;
   while (fanout.process_latest()) progressed = true;
   while (analyzer && analyzer->process_latest()) progressed = true;
   while (compositor.process_latest()) progressed = true;
  }
 }
 if (raw_result.has_value()) raw_delivery = owner.finish_raw_readback(std::move(*raw_result));
 if (raw_delivery.has_value()) progressed = true;
 owner.deliver(std::move(raw_delivery));
 return progressed;
}
void LiveMediaDataPlane::Impl::PhysicalResources::screen_step() {
 if (screen->stopping()) {
  close_admission();
  return;
 }
 std::optional<LiveCropCommand> command;
 std::stop_token withdrawn;
 {
  std::lock_guard lock(owner.lifecycle_);
  if (auto* edit = owner.pending_edit_) {
   if (edit->withdrawn.stop_requested()) {
    edit->result = {capture::StatusCode::kNotReady, "Live crop change was superseded"};
    owner.pending_edit_ = nullptr;
    owner.wake_condition_.notify_all();
   } else {
    command = edit->command;
    withdrawn = edit->withdrawn;
   }
  }
 }
 // Edits reacquire the actual retained input, even on a stationary monitor.
 // While PipeWire is replacing a rejected offer, wait for its next buffer.
 auto lease = screen->acquire(command ? 0 : last_input);
 const bool authorized = region.facts().mode == LiveCaptureMode::Selecting && screen->authorized();
 if (authorized) region.authorize();
 auto next = region;
 const bool geometry_changed = lease && next.observe(lease.frame().geometry);
 bool retry_geometry = false;
 auto status = command ? next.edit(*command) : capture::Status{};
 if (next.facts() != region.facts()) {
  if (!lease) return;
  auto prepared = activate(next.output(), &lease.frame(), command && !geometry_changed && current, withdrawn);
  if (!prepared.ok()) {
   next = region;
   retry_geometry = geometry_changed;
   status = std::move(prepared);
  }
 }
 region = std::move(next);
 if (authorized || geometry_changed || command) {
  common::logging::log_if_enabled("live", spdlog::level::debug, [&](auto& log) {
   const auto& f = region.facts();
   log.debug("Live screen session={} coordinates={} editing={} source={}x{} crop=({},{}) {}x{} command_accepted={}", f.identity.session, f.identity.generation, f.mode == LiveCaptureMode::Editing,
    f.source_extent.width, f.source_extent.height, f.committed.x, f.committed.y, f.committed.width, f.committed.height, command && status.ok());
  });
  {
   std::lock_guard lock(owner.lifecycle_);
   if (owner.stop_requested_ || !owner.first_failure_.ok() || screen->stopping()) return;
   owner.facts_ = region.facts();
   if (command) {
    owner.pending_edit_->result = std::move(status);
    owner.pending_edit_ = nullptr;
   }
  }
  owner.wake_condition_.notify_all();
  owner.publish_revision();
 }
 if (retry_geometry || !current || !lease || lease.frame().sequence <= last_input) return;
 // Keep the transition's retained source eligible until its issuing compositor
 // has capacity. Output completion wakes us even on a stationary monitor.
 if (!last_input && !current->compositor.reserve_first_output()) return;
 {
  std::lock_guard lock(owner.lifecycle_);
  if (owner.stop_requested_ || !owner.first_failure_.ok()) return;
 }
 const auto frame = common::types::advance_monotonic_identity(next_frame);
 common::logging::log_if_enabled("live", spdlog::level::trace, [&](auto& log) {
  const auto& f = lease.frame();
  const auto output = region.output();
  const auto& area = output.capture.sampled;
  log.trace(
   R"({{"event":"live.screen.input","session":{},"frame":{},"sequence":{},"coordinates":{},"physical_generation":{},"transport":"{}","fourcc":{},"modifier":{},"transform":{},"neutral":{},"preview":{},"extent":[{},{}],"sampled":[{},{},{},{}]}})",
   identity.session, frame, f.sequence, output.capture.identity.generation, f.geometry.identity.generation, f.storage == capture::ScreenStorage::DmaBuf ? "dma-buf" : "shm", f.format.fourcc,
   f.format.modifier, f.geometry.transform, f.neutral, output.capture.preview, output.capture.source_extent.width, output.capture.source_extent.height, area.x, area.y, area.width, area.height);
 });
 const auto sequence = lease.frame().sequence;
 if (current->ingress.ingest_screen(std::move(lease), *transfer, region.output(), {identity.session, frame})) {
  next_frame = frame;
  last_input = sequence;
 }
}
void LiveMediaDataPlane::Impl::PhysicalResources::drain() {
 collect_retired();
 if (screen) {
  if (current) current->ingress.complete_screen(*transfer);
  screen_step();
 }
 if (current) {
  if (camera) {
   while (current->ingress.ingest_camera()) {}
  }
  current->drain();
 }
}
}  // namespace mmltk::backend::media::live
