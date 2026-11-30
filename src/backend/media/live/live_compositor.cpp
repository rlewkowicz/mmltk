#include "detail/live_compositor_owner.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <spdlog/spdlog.h>
#include "detail/live_analyzer_worker.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/common/system/time_utils.h"
#include "src/frameworks/gpu/cuda/resource_owner_command_authority.h"
import mmltk.backend.imaging.raster;
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
namespace raster = mmltk::backend::imaging::raster;
namespace system = mmltk::common::system;
namespace gpu = mmltk::frameworks::gpu;
LiveCompositor::LiveCompositor(LiveAnalyzerWorker* analyzer, LiveManualOverlayWorker* manual_overlay, LiveCompletedFramePublication& publication, const std::uint32_t count, const std::uint32_t width,
 const std::uint32_t height, LivePhysicalCudaContext cuda)
    : analyzer_(analyzer),
      manual_overlay_(manual_overlay),
      publication_(publication),
      cuda_(std::move(cuda)),
      slots_(count == 0U ? nullptr : std::make_shared_for_overwrite<CompositeSlot[]>(count)),
      slot_count_(count),
      width_(width),
      height_(height) {
 if (count == 0U || width == 0U || height == 0U || !cuda_.valid()) throw std::invalid_argument("Live compositor requires fixed CUDA storage");
 try {
  auto scope = cuda_.scope();
  if (!scope) throw std::runtime_error("enter Live compositor CUDA scope");
  for (std::uint32_t index = 0; index < count; ++index) {
   CompositeSlot& slot = slots_[index];
   slot.completed = completion_signal_;
   slot.index = index;
   if (scope.Allocation(cudaStreamCreateWithFlags(&slot.stream, cudaStreamNonBlocking)) != cudaSuccess) throw std::runtime_error("create Live compositor stream");
   if (scope.Allocation(cudaEventCreateWithFlags(&slot.ready, cudaEventDisableTiming)) != cudaSuccess) throw std::runtime_error("create Live compositor event");
   if (scope.Allocation(cudaMallocPitch(reinterpret_cast<void**>(&slot.rgba), &slot.rgba_pitch, static_cast<std::size_t>(width) * 4U, height)) != cudaSuccess)
    throw std::runtime_error("allocate Live composite slot");
   if (scope.Allocation(cudaMallocPitch(reinterpret_cast<void**>(&slot.overlay), &slot.overlay_pitch, static_cast<std::size_t>(width) * 4U, height)) != cudaSuccess)
    // CLEANUP-IGNORE: This compositor retains disjoint physical slots and owns its own admission and
    // teardown lifecycle.
    throw std::runtime_error("allocate Live overlay slot");
  }
 } catch (...) {
  destroy();
  throw;
 }
}
LiveCompositor::~LiveCompositor() { destroy(); }
void LiveCompositor::start() noexcept {
 submitted_frame_ = {};
 submission_ = published_submission_ = 0;
 running_.store(true, std::memory_order_release);
}
void LiveCompositor::close_admission() noexcept { running_.store(false, std::memory_order_release); }
void LiveCompositor::ScrubLogicalProduct(CompositeSlot& slot) noexcept {
 slot.analysis.Reset();
 slot.metadata = {};
 slot.revision = 0U;
 slot.input = {};
 slot.manual = {};
 slot.producer_complete.store(false, std::memory_order_relaxed);
}
void LiveCompositor::publish_slot(CompositeSlot& slot, const SlotState published) noexcept {
 if (published == SlotState::Terminal)
  publish_live_slot_state(slot.state, published);
 else
  publish_live_owner_slot(slot.state, published, [&slot] noexcept { ScrubLogicalProduct(slot); });
}
void LiveCompositor::stop() noexcept {
 close_admission();
 if (slots_ == nullptr) return;
 auto scope = cuda_.scope();
 if (scope) static_cast<void>(drain_completions());
 for (std::uint32_t index = 0U; index < slot_count_; ++index) {
  CompositeSlot& slot = slots_[index];
  bool synchronized = static_cast<bool>(scope);
  if (scope && slot.stream != nullptr) synchronized = scope.Record(cudaStreamSynchronize(slot.stream)) == cudaSuccess;
  if (synchronized && slot.producer_complete.exchange(false)) complete(slot);
  const SlotState current = static_cast<SlotState>(slot.state.load(std::memory_order_acquire));
  // Acquired and Completing belong to the returning reader, including its scrub.
  if (current != SlotState::Uploading && current != SlotState::Published) continue;
  if (claim_live_slot(slot.state, current)) {
   if (synchronized) slot.analysis.SettleDeviceCopy();
   release_manual(slot, synchronized);
   publish_slot(slot, synchronized ? SlotState::Free : SlotState::Terminal);
  }
 }
 publication_.clear();
}
LiveCompositor::CompositeSlot* LiveCompositor::reserve() noexcept { return reserve_live_slot(slots_.get(), slot_count_).slot; }
bool LiveCompositor::process(LiveAnalyzedInput input) {
 if (!running_.load(std::memory_order_acquire) || !input.source || (analyzer_ && !analyzer_->display(input.generation))) return false;
 const auto manual = manual_overlay_ ? manual_overlay_->latest() : LiveManualOverlayWorker::Revision{};
 if (input.source->frame == submitted_frame_ && input.generation == submitted_model_ && manual.generation == submitted_manual_ && input.display_revision == submitted_display_) return false;
 OverlayView overlay;
 if (manual.generation && !manual_overlay_->try_acquire(manual, &overlay)) return false;
 CompositeSlot* slot = reserve();
 if (!slot) {
  if (overlay.custody) manual_overlay_->release(overlay.slot, false);
  return false;
 }
 slot->manual = std::move(overlay);
 slot->input = std::move(input);
 const auto& source = *slot->input.source;
 const auto& annotations = slot->input.annotations;
 slot->analysis.Reset(source.frame);
 auto& manual_overlay = slot->manual;
 auto scope = cuda_.scope();
 if (!scope) {
  release_manual(*slot, true);
  publish_slot(*slot, SlotState::Terminal);
  return false;
 }
 if (annotations) {
  std::string refusal;
  try {
   slot->analysis.PrepareDevice(source.frame, source.width, source.height, std::span{annotations.get(), 1}, {annotations, cuda_.device()});
  } catch (const std::invalid_argument& error) { refusal = error.what(); } catch (const std::bad_alloc&) {
   refusal = "Live compact result exceeds available host storage";
  } catch (...) {
   release_manual(*slot, true);
   publish_slot(*slot, SlotState::Free);
   throw;
  }
  if (!refusal.empty()) {
   if (analyzer_->reject(slot->input.generation, std::move(refusal))) submitted_frame_ = {};
   release_manual(*slot, true);
   publish_slot(*slot, SlotState::Free);
   return false;
  }
 }
 cudaError_t status = scope.Record(cudaStreamWaitEvent(slot->stream, source.ready, 0U));
 if (status == cudaSuccess) {
  const raster::CopyBgrToRgbaWork copy{
   .source_bgr = {reinterpret_cast<const std::uint8_t*>(source.pixels), source.pitch_bytes, static_cast<int>(source.width), static_cast<int>(source.height)},
   .target_rgba = raster::pitched_rgba_target(reinterpret_cast<std::uint8_t*>(slot->rgba), slot->rgba_pitch, static_cast<int>(source.width), static_cast<int>(source.height)),
   .stream = slot->stream
  };
  status = scope.Record(static_cast<cudaError_t>(raster::copy_bgr_to_rgba(copy)));
 }
 if (status == cudaSuccess)
  status = scope.Record(cudaMemset2DAsync(reinterpret_cast<void*>(slot->overlay), slot->overlay_pitch, 0, static_cast<std::size_t>(source.width) * 4U, source.height, slot->stream));
 if (status == cudaSuccess && annotations) {
  auto regions = std::span{annotations.get(), 1};
  status = scope.Record(slot->analysis.EnqueueDeviceCopy(reinterpret_cast<std::uintptr_t>(slot->stream)));
  const auto& display = slot->input.display;
  for (const auto& annotation : regions) {
   const auto capacity = annotation.count.device_view() ? annotation.value_capacity : annotation.count.value();
   if (status != cudaSuccess || capacity == 0U || !(display.boxes || display.masks || display.labels)) continue;
   const raster::InstanceOverlayRgbaWork inference_overlay{
    .overlay = {reinterpret_cast<std::uint8_t*>(slot->overlay), slot->overlay_pitch, static_cast<int>(source.width), static_cast<int>(source.height)},
    .instances =
     {reinterpret_cast<const float*>(annotation.boxes_xyxy.address), reinterpret_cast<const std::uint8_t*>(annotation.colors_rgb.address),
      reinterpret_cast<const int*>(annotation.class_references.address), static_cast<int>(capacity), annotation.count.device_view()},
    .masks =
     display.masks && annotation.masks_available && annotation.masks.element_type == ml::runtime::AnalysisElementType::Uint8 ? reinterpret_cast<const bool*>(annotation.masks.address) : nullptr,
    .mask_alpha = 115U,
    .box_thickness = display.boxes ? 2 : 0,
    .stream = slot->stream,
    .labels = display.labels,
    .confidences = reinterpret_cast<const float*>(annotation.confidences.address),
    .confidence_threshold = display.confidence,
    .mask_logits = {
     display.masks && annotation.masks_available && annotation.masks.element_type != ml::runtime::AnalysisElementType::Uint8 ? reinterpret_cast<const void*>(annotation.masks.address) : nullptr,
     annotation.masks.shape.extents[2], annotation.masks.shape.extents[1], annotation.masks.element_type == ml::runtime::AnalysisElementType::Float16
    }
   };
   status = scope.Record(static_cast<cudaError_t>(raster::raster_instance_overlay_rgba(inference_overlay)));
  }
 }
 if (status == cudaSuccess && manual_overlay.has_content) {
  const std::uint64_t right = static_cast<std::uint64_t>(source.region.x) + source.width;
  const std::uint64_t bottom = static_cast<std::uint64_t>(source.region.y) + source.height;
  if (right > manual_overlay.width || bottom > manual_overlay.height) {
   status = scope.Record(cudaErrorInvalidValue);
  } else {
   status = scope.Record(cudaStreamWaitEvent(slot->stream, manual_overlay.ready, 0U));
  }
  if (status == cudaSuccess) {
   const CUdeviceptr manual_region = manual_overlay.rgba + static_cast<std::size_t>(source.region.y) * manual_overlay.pitch_bytes + static_cast<std::size_t>(source.region.x) * 4U;
   const raster::CompositeRgbaWork composite{
    .base_rgba = raster::pitched_rgba_target(reinterpret_cast<std::uint8_t*>(slot->overlay), slot->overlay_pitch, static_cast<int>(source.width), static_cast<int>(source.height)),
    .overlay_rgba = {reinterpret_cast<const std::uint8_t*>(manual_region), manual_overlay.pitch_bytes, static_cast<int>(source.width), static_cast<int>(source.height)},
    .stream = slot->stream,
    .preserve_alpha = true
   };
   status = scope.Record(static_cast<cudaError_t>(raster::composite_rgba(composite)));
  }
 }
 if (status == cudaSuccess) {
  slot->metadata = DeviceFrameMetadata::From(source);
  status = scope.Record(cudaEventRecord(slot->ready, slot->stream));
 }
 if (status == cudaSuccess) status = scope.Record(cudaLaunchHostFunc(slot->stream, ProducerComplete, slot));
 if (status == cudaSuccess) {
  submitted_frame_ = source.frame;
  submitted_display_ = slot->input.display_revision;
  submitted_model_ = slot->input.generation;
  submitted_manual_ = manual_overlay.generation;
  slot->submission = ++submission_;
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   log.trace(R"({{"event":"live.composite.submitted","session":{},"frame":{},"model_generation":{},"manual_generation":{},"manual_content":{},"submission":{},"slot":{}}})",
    source.frame.session, source.frame.sequence, slot->input.generation, manual_overlay.generation, manual_overlay.has_content, slot->submission, slot->index);
  });
  return true;
 }
 const bool synchronized = scope.Record(cudaStreamSynchronize(slot->stream)) == cudaSuccess;
 if (synchronized) slot->analysis.SettleDeviceCopy();
 release_manual(*slot, synchronized);
 publish_slot(*slot, synchronized ? SlotState::Free : SlotState::Terminal);
 dropped_.fetch_add(1U, std::memory_order_relaxed);
 return false;
}
void CUDART_CB LiveCompositor::ProducerComplete(void* context) noexcept {
 auto& slot = *static_cast<CompositeSlot*>(context);
 slot.producer_complete.store(true, std::memory_order_release);
 slot.completed->notify();
}
bool LiveCompositor::drain_completions() {
 bool progressed = false;
 for (std::uint32_t index = 0U; index < slot_count_; ++index) {
  CompositeSlot& slot = slots_[index];
  if (!slot.producer_complete.exchange(false, std::memory_order_acq_rel)) continue;
  complete(slot);
  progressed = true;
 }
 return progressed;
}
void LiveCompositor::release_manual(CompositeSlot& slot, bool settled) noexcept {
 if (!slot.manual.custody) return;
 if (settled) {
  manual_overlay_->release(slot.manual.slot);
  slot.manual = {};
 } else {
  manual_overlay_->terminalize(slot.manual.slot);
 }
}
void LiveCompositor::complete(CompositeSlot& slot) noexcept {
 // The existing stream callback proves image and semantic readback completion.
 bool valid_analysis = true;
 if (!slot.analysis.ready()) {
  try {
   slot.analysis.CompleteDeviceCopy();
  } catch (const std::exception& error) {
   valid_analysis = false;
   if (analyzer_->reject(slot.input.generation, error.what())) submitted_frame_ = {};
  }
 }
 release_manual(slot, true);
 const bool stale = slot.submission <= published_submission_;
 common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
  log.trace(R"({{"event":"live.composite.completed","session":{},"frame":{},"model_generation":{},"submission":{},"slot":{},"valid_analysis":{},"stale":{},"running":{}}})",
   slot.metadata.frame.session, slot.metadata.frame.sequence, slot.input.generation, slot.submission, slot.index, valid_analysis, stale, running_.load(std::memory_order_acquire));
 });
 if (!valid_analysis || !running_.load(std::memory_order_acquire) || stale || (analyzer_ && !analyzer_->display(slot.input.generation, true))) {
  if (!valid_analysis) dropped_.fetch_add(1U, std::memory_order_relaxed);
  publish_slot(slot, SlotState::Free);
  return;
 }
 published_submission_ = slot.submission;
 slot.input.annotations.reset();
 slot.metadata.ready_ns = system::steady_clock_now_ns();
 slot.revision = publication_.next_revision();
 revision_.store(slot.revision);
 publish_live_slot_state(slot.state, SlotState::Published);
 publication_.publish(PhysicalFrameRevision{slot.revision, slot.metadata.frame, slot.index, reinterpret_cast<std::uintptr_t>(slot.ready)});
 frames_.fetch_add(1U, std::memory_order_relaxed);
 revision_signal_.notify();
}
bool LiveCompositor::try_acquire(const PhysicalFrameRevision revision, LiveCompositeOutputLease* output, void* callback_owner, const LiveCompositeOutputLease::CompleteCallback on_complete,
 const LiveCompositeOutputLease::AbandonCallback abandon) {
 if (output == nullptr || static_cast<bool>(*output) || callback_owner == nullptr || on_complete == nullptr || abandon == nullptr || !revision.valid() || revision.slot >= slot_count_) return false;
 CompositeSlot& slot = slots_[revision.slot];
 if (!transition_slot_state(slot.state, SlotState::Published, SlotState::Acquired)) return false;
 if (slot.revision != revision.revision || slot.metadata.frame != revision.frame || reinterpret_cast<std::uintptr_t>(slot.ready) != revision.ready_event || !slot.analysis.ready() ||
     slot.analysis.frame() != revision.frame || (analyzer_ && !analyzer_->display(slot.input.generation))) {
  publish_live_slot_state(slot.state, SlotState::Published);
  return false;
 }
 const DeviceFrameView view = slot.metadata.View(slot.index, slot.rgba, slot.rgba_pitch, slot.ready, slot.stream);
 *output = LiveCompositeOutputLease::Create(callback_owner, on_complete, abandon,
  {.clean = static_cast<std::uintptr_t>(view.pixels),
   .clean_pitch_bytes = view.pitch_bytes,
   .semantic = static_cast<std::uintptr_t>(slot.overlay),
   .semantic_pitch_bytes = slot.overlay_pitch,
   .width = view.width,
   .height = view.height,
   .ready_event = reinterpret_cast<std::uintptr_t>(view.ready),
   .capture = view.capture,
   .model_generation = slot.input.generation,
   .display = slot.input.display,
   .analysis = view.capture.preview ? nullptr : &slot.analysis},
  revision);
 return true;
}
void LiveCompositor::complete_output(const PhysicalFrameRevision frame_revision) noexcept { finish_output(frame_revision, true); }
void LiveCompositor::abandon_output(const PhysicalFrameRevision frame_revision) noexcept { finish_output(frame_revision, false); }
void LiveCompositor::finish_output(const PhysicalFrameRevision frame_revision, const bool completed) noexcept {
 if (!completed) close_admission();
 if (frame_revision.slot >= slot_count_) {
  cuda_.Record(cudaErrorInvalidResourceHandle);
  close_admission();
  completion_signal_->notify();
  return;
 }
 CompositeSlot& slot = slots_[frame_revision.slot];
 if (!claim_live_slot(slot.state, SlotState::Acquired)) {
  cuda_.Record(cudaErrorInvalidResourceHandle);
  close_admission();
  completion_signal_->notify();
  return;
 }
 if (slot.revision != frame_revision.revision || slot.metadata.frame != frame_revision.frame || reinterpret_cast<std::uintptr_t>(slot.ready) != frame_revision.ready_event) {
  cuda_.Record(cudaErrorInvalidResourceHandle);
  close_admission();
  publish_slot(slot, SlotState::Terminal);
  completion_signal_->notify();
  return;
 }
 if (completed) {
  publish_slot(slot, SlotState::Free);
  completion_signal_->notify();
 } else {
  cuda_.Record(cudaErrorUnknown);
  completion_signal_->notify();
  publish_slot(slot, SlotState::Terminal);
 }
}
bool LiveCompositor::settled() const noexcept {
 for (std::uint32_t index = 0U; index < slot_count_; ++index)
  if (!slot_state_is(slots_[index].state, SlotState::Free) && !slot_state_is(slots_[index].state, SlotState::Terminal)) return false;
 return true;
}
void LiveCompositor::set_revision_listener(std::function<void()> listener) { revision_signal_.set_listener(std::move(listener)); }
void LiveCompositor::set_completion_listener(std::function<void()> listener) { completion_signal_->set_listener(std::move(listener)); }
std::optional<PhysicalFrameRevision> LiveCompositor::newest_revision() const noexcept {
 const PhysicalFrameRevision revision = publication_.snapshot();
 if (!revision.valid()) return std::nullopt;
 return revision;
}
LiveCompositorTelemetry LiveCompositor::status() const noexcept {
 return {
  .running = running_.load(std::memory_order_acquire),
  .frames_composited = frames_.load(std::memory_order_relaxed),
  .frames_dropped = dropped_.load(std::memory_order_relaxed),
  .front_revision = revision_.load(std::memory_order_relaxed)
 };
}
void LiveCompositor::destroy() noexcept {
 if (slots_ == nullptr) return;
 completion_signal_->set_listener({});
 close_admission();
 auto scope = cuda_.scope();
 const bool device_entered = bool(scope);
 bool settled = device_entered;
 for (std::uint32_t index = 0; device_entered && index < slot_count_; ++index) {
  auto& slot = slots_[index];
  const bool receiver_settled = !slot_state_is(slot.state, SlotState::Terminal) && !slot_state_is(slot.state, SlotState::Acquired);
  const bool producer_settled = !slot.stream || scope.Record(cudaStreamSynchronize(slot.stream)) == cudaSuccess;
  if (producer_settled) {
   slot.analysis.SettleDeviceCopy();
   if (slot_state_is(slot.state, SlotState::Uploading)) release_manual(slot, true);
  }
  if (!receiver_settled || !producer_settled) {
   settled = false;
   continue;
  }
  destroy_live_cuda_event(scope, slot.ready);
  destroy_live_cuda_stream(scope, slot.stream);
  free_live_cuda_allocation(scope, slot.rgba);
  free_live_cuda_allocation(scope, slot.overlay);
 }
 // A late callback sees its detached signal. Failed handles and their backing
 // remain in the same slots that owned them at submission.
 if (!settled || !scope) std::move(*custody_).Install(gpu::TerminalCudaCustody::Share(std::move(slots_)), scope.status() == cudaSuccess ? cudaErrorUnknown : scope.status());
}
}  // namespace mmltk::backend::media::live
