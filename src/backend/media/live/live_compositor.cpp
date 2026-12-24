#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/common/system/time_utils.h"
#include "detail/live_compositor_owner.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <algorithm>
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
#include "src/frameworks/gpu/cuda/resource_owner_command_authority.h"
import mmltk.backend.imaging.raster;
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
namespace raster = mmltk::backend::imaging::raster;
namespace gpu = mmltk::frameworks::gpu;
LiveCompositor::LiveCompositor(LiveAnalyzerWorker* analyzer, LiveManualOverlayWorker* manual_overlay, LiveCompletedFramePublication& publication, const std::uint32_t count, const std::uint32_t width,
 const std::uint32_t height, LivePhysicalCudaContext cuda, std::optional<std::uint32_t> retained_layers)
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
  const auto allocate_layer = [&] {
   DrawingLayer layer{std::make_shared<LiveRetainedCudaStorage>(cuda_.device(), cuda_.release_status()), 0, gpu::next_image_allocation_identity()};
   auto& allocation = layer.storage->handles().allocation;
   const auto prepared = allocation.AllocateCandidate([&](void*& address) { return cudaMallocPitch(&address, &layer.pitch, std::size_t{width} * 4U, height); });
   if (scope.Allocation(prepared.failure) != cudaSuccess || scope.Record(allocation.PromoteCandidate(cudaFree).failure) != cudaSuccess) throw std::runtime_error("allocate Live overlay slot");
   return layer;
  };
  if (retained_layers) {
   spare_layers_.reserve(*retained_layers);
   for (std::uint32_t index = 0; index < *retained_layers; ++index) spare_layers_.push_back(allocate_layer());
  }
  for (std::uint32_t index = 0; index < count; ++index) {
   CompositeSlot& slot = slots_[index];
   slot.completed = completion_signal_;
   slot.index = index;
   if (scope.Allocation(cudaStreamCreateWithFlags(&slot.stream, cudaStreamNonBlocking)) != cudaSuccess) throw std::runtime_error("create Live compositor stream");
   if (scope.Allocation(cudaEventCreateWithFlags(&slot.ready, cudaEventDisableTiming)) != cudaSuccess) throw std::runtime_error("create Live compositor event");
   if (!retained_layers && scope.Allocation(cudaMallocPitch(reinterpret_cast<void**>(&slot.rgba), &slot.rgba_pitch, static_cast<std::size_t>(width) * 4U, height)) != cudaSuccess)
    throw std::runtime_error("allocate Live composite slot");
   slot.layer = allocate_layer();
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
 slot.pending = {};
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
   release_manual(slot, synchronized);
   publish_slot(slot, synchronized ? SlotState::Free : SlotState::Terminal);
  }
 }
 publication_.clear();
}
LiveCompositor::CompositeSlot* LiveCompositor::reserve(LiveFrameId frame) noexcept {
 const auto observe_capacity = [&](const char* result, bool swapped) {
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   std::uint32_t free_slots{};
   std::size_t retained_layers{};
   for (std::uint32_t index = 0U; index < slot_count_; ++index) {
    free_slots += slot_state_is(slots_[index].state, SlotState::Free);
    retained_layers += slots_[index].layer.storage.use_count() != 1;
   }
   const auto free_spares = static_cast<std::size_t>(std::ranges::count_if(spare_layers_, [](const DrawingLayer& layer) { return layer.storage.use_count() == 1; }));
   retained_layers += spare_layers_.size() - free_spares;
   log.trace(R"({{"event":"live.composite.capacity","session":{},"frame":{},"result":"{}","slots":{},"free_slots":{},"layers":{},"retained_layers":{},"free_spares":{},"swapped":{}}})", frame.session,
    frame.sequence, result, slot_count_, free_slots, slot_count_ + spare_layers_.size(), retained_layers, free_spares, swapped);
  });
 };
 auto* slot = reserve_live_slot(slots_.get(), slot_count_).slot;
 if (!slot) {
  observe_capacity("no_slot", false);
  return nullptr;
 }
 bool swapped = false;
 if (slot->layer.storage.use_count() != 1) {
  const auto spare = std::ranges::find_if(spare_layers_, [](const DrawingLayer& layer) { return layer.storage.use_count() == 1; });
  if (spare == spare_layers_.end()) {
   publish_slot(*slot, SlotState::Free);
   dropped_.fetch_add(1, std::memory_order_relaxed);
   observe_capacity("no_layer", false);
   return nullptr;
  }
  std::swap(slot->layer, *spare);
  slot->transparent_extent = {};
  swapped = true;
 }
 slot->overlay = reinterpret_cast<CUdeviceptr>(slot->layer.storage->handles().allocation.active());
 slot->overlay_pitch = slot->layer.pitch;
 observe_capacity("reserved", swapped);
 return slot;
}
bool LiveCompositor::process(LiveAnalyzedInput input, std::size_t* semantic_clear_bytes) {
 if (semantic_clear_bytes) *semantic_clear_bytes = 0U;
 if (!running_.load(std::memory_order_acquire) || !input.source() || (analyzer_ && !analyzer_->display(input))) return false;
 if (input.completion && !input.HasFinalDecisions()) return false;
 if (input.source()->width > width_ || input.source()->height > height_ || (input.completion && input.origin()->device != cuda_.device()))
  throw std::logic_error("Live compositor input does not belong to this target");
 const auto manual = manual_overlay_ ? manual_overlay_->latest() : LiveManualOverlayWorker::Revision{};
 if (input.source()->frame == submitted_frame_ && input.generation() == submitted_model_ && manual.generation == submitted_manual_ && input.display_revision == submitted_display_) return false;
 OverlayView overlay;
 if (manual.generation && !manual_overlay_->try_acquire(manual, &overlay)) return false;
 CompositeSlot* slot = reserve(input.source()->frame);
 if (!slot) {
  if (overlay.custody) manual_overlay_->release(overlay.slot, false);
  return false;
 }
 slot->manual = std::move(overlay);
 slot->pending = std::move(input);
 const auto& source = *slot->pending.source();
 slot->analysis.Reset(source.frame);
 auto& manual_overlay = slot->manual;
 auto scope = cuda_.scope();
 if (!scope) {
  release_manual(*slot, true);
  publish_slot(*slot, SlotState::Terminal);
  return false;
 }
 if (!source.source && !slot->rgba && scope.Allocation(cudaMallocPitch(reinterpret_cast<void**>(&slot->rgba), &slot->rgba_pitch, std::size_t{width_} * 4U, height_)) != cudaSuccess) {
  release_manual(*slot, true);
  publish_slot(*slot, SlotState::Free);
  throw std::runtime_error("allocate converted Live clean plane");
 }
 if (slot->pending.completion) {
  std::string refusal;
  bool invalid = false;
  const auto retire_refused = [&] {
   const bool settled = !slot->input().manual || scope.Record(cudaStreamSynchronize(slot->stream)) == cudaSuccess;
   release_manual(*slot, settled);
   publish_slot(*slot, settled ? SlotState::Free : SlotState::Terminal);
  };
  try {
   slot->drawing.Prepare(slot->pending);
   if (manual_overlay.has_content) {
    if (!retained_manual_ || retained_manual_->view.generation != manual_overlay.generation) {
     // One immutable copy per published manual change, shared across completed
     // analyses even after this capture graph or its writable slots retire.
     auto retained = std::make_shared<LiveManualLayer>(cuda_.device(), cuda_.release_status());
     auto& view = retained->view;
     view.generation = manual_overlay.generation;
     view.width = manual_overlay.width;
     view.height = manual_overlay.height;
     view.has_content = true;
     auto& handles = retained->storage.handles();
     gpu::ensure_cuda_ok(
      handles.allocation.AllocateCandidate([&](void*& p) { return cudaMallocPitch(&p, &view.pitch_bytes, view.width * 4ULL, view.height); }).failure, "allocate retained Live manual overlay");
     gpu::ensure_cuda_ok(handles.allocation.PromoteCandidate(cudaFree).failure, "admit retained Live manual overlay");
     view.rgba = reinterpret_cast<CUdeviceptr>(handles.allocation.active());
     gpu::ensure_cuda_ok(cudaEventCreateWithFlags(&handles.event, cudaEventDisableTiming), "create retained Live overlay event");
     view.ready = handles.event;
     // Keep the destination with this slot until its stream settles.
     slot->pending.manual = retained;
     gpu::ensure_cuda_ok(cudaStreamWaitEvent(slot->stream, manual_overlay.ready, 0), "await Live manual overlay");
     gpu::ensure_cuda_ok(cudaMemcpy2DAsync(reinterpret_cast<void*>(view.rgba), view.pitch_bytes, reinterpret_cast<const void*>(manual_overlay.rgba), manual_overlay.pitch_bytes, view.width * 4ULL,
                          view.height, cudaMemcpyDeviceToDevice, slot->stream),
      "retain Live manual overlay");
     gpu::ensure_cuda_ok(cudaEventRecord(view.ready, slot->stream), "publish retained Live manual overlay");
     retained_manual_ = std::move(retained);
    }
    slot->pending.manual = retained_manual_;
   } else
    retained_manual_.reset();
   slot->analysis.Bind(std::make_shared<const LiveAnalyzedInput>(slot->pending));
   slot->pending = {};
  } catch (const gpu::CudaError& e) {
   if (e.status() != cudaErrorMemoryAllocation) {
    cuda_.Record(e.status());
    release_manual(*slot, false);
    publish_slot(*slot, SlotState::Terminal);
    return false;
   }
   refusal = e.what();
  } catch (const std::invalid_argument& error) {
   refusal = error.what();
   invalid = true;
  } catch (const std::bad_alloc&) { refusal = "Live compact result exceeds available host storage"; } catch (...) {
   retire_refused();
   throw;
  }
  if (!refusal.empty()) {
   if (invalid)
    static_cast<void>(analyzer_->reject(slot->input().generation(), std::move(refusal)));
   else
    analyzer_->refuse(slot->input().generation(), std::move(refusal));
   retire_refused();
   return false;
  }
 }
 cudaError_t status = scope.Record(slot->drawing.Enqueue(slot->input(), source.source ? source.pixels : slot->rgba, source.source ? source.pitch_bytes : slot->rgba_pitch, slot->overlay,
  slot->overlay_pitch, slot->stream, &slot->transparent_extent, semantic_clear_bytes));
 if (manual_overlay.has_content) slot->transparent_extent = {};
 if (status == cudaSuccess) status = scope.Record(LiveInstanceDrawing::DrawManual(source, manual_overlay, slot->overlay, slot->overlay_pitch, slot->stream));
 if (status == cudaSuccess) {
  slot->metadata = DeviceFrameMetadata::From(source);
  status = scope.Record(cudaEventRecord(slot->ready, slot->stream));
 }
 if (status == cudaSuccess) status = scope.Record(cudaLaunchHostFunc(slot->stream, ProducerComplete, slot));
 if (status == cudaSuccess) {
  submitted_frame_ = source.frame;
  submitted_display_ = slot->input().display_revision;
  submitted_model_ = slot->input().generation();
  submitted_manual_ = manual_overlay.generation;
  slot->submission = ++submission_;
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   log.trace(R"({{"event":"live.composite.submitted","session":{},"frame":{},"model_generation":{},"manual_generation":{},"manual_content":{},"submission":{},"slot":{},"observed_ns":{}}})",
    source.frame.session, source.frame.sequence, slot->input().generation(), manual_overlay.generation, manual_overlay.has_content, slot->submission, slot->index,
    common::system::steady_clock_now_ns());
  });
  return true;
 }
 slot->transparent_extent = {};
 const bool synchronized = scope.Record(cudaStreamSynchronize(slot->stream)) == cudaSuccess;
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
  if (slot.producer_complete.exchange(false, std::memory_order_acq_rel)) {
   complete(slot);
   progressed = true;
  } else if (!spare_layers_.empty() && slot_state_is(slot.state, SlotState::Published) && publication_.snapshot().slot != index && claim_live_slot(slot.state, SlotState::Published)) {
   // A stale try-acquire may have been checking this slot when its
   // successor completed. The composing worker alone advances publication.
   publish_slot(slot, SlotState::Free);
   progressed = true;
  }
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
 release_manual(slot, true);
 const bool stale = slot.submission <= published_submission_;
 common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
  log.trace(R"({{"event":"live.composite.completed","session":{},"frame":{},"model_generation":{},"submission":{},"slot":{},"valid_analysis":true,"stale":{},"running":{},"observed_ns":{}}})",
   slot.metadata.frame.session, slot.metadata.frame.sequence, slot.input().generation(), slot.submission, slot.index, stale, running_.load(std::memory_order_acquire),
   common::system::steady_clock_now_ns());
 });
 if (!running_.load(std::memory_order_acquire) || stale || (analyzer_ && !analyzer_->display(slot.input(), true))) {
  publish_slot(slot, SlotState::Free);
  return;
 }
 published_submission_ = slot.submission;
 const bool typed = slot.input().source() && slot.input().source()->source;
 const auto previous = publication_.snapshot();
 slot.revision = publication_.next_revision();
 revision_.store(slot.revision);
 publish_live_slot_state(slot.state, SlotState::Published);
 publication_.publish(PhysicalFrameRevision{slot.revision, slot.metadata.frame, slot.index, reinterpret_cast<std::uintptr_t>(slot.ready)});
 // A completed successor supersedes the unclaimed physical offer. An
 // acquired predecessor stays with its consumer until its actual return.
 if (typed && previous.valid() && previous.slot != slot.index && previous.slot < slot_count_) {
  auto& prior = slots_[previous.slot];
  if (claim_live_slot(prior.state, SlotState::Published)) publish_slot(prior, SlotState::Free);
 }
 frames_.fetch_add(1U, std::memory_order_relaxed);
 revision_signal_.notify();
}
bool LiveCompositor::try_acquire(const PhysicalFrameRevision revision, LiveCompositeOutputLease* output, void* callback_owner, const LiveCompositeOutputLease::CompleteCallback on_complete,
 const LiveCompositeOutputLease::AbandonCallback abandon) {
 if (output == nullptr || static_cast<bool>(*output) || callback_owner == nullptr || on_complete == nullptr || abandon == nullptr || !revision.valid() || revision.slot >= slot_count_) return false;
 CompositeSlot& slot = slots_[revision.slot];
 if (!transition_slot_state(slot.state, SlotState::Published, SlotState::Acquired)) return false;
 const auto relinquish = [&] {
  const auto checked = slot.revision;
  publish_live_slot_state(slot.state, SlotState::Published);
  if (!spare_layers_.empty() && checked != revision_.load()) completion_signal_->notify();
 };
 if (slot.revision != revision.revision || slot.metadata.frame != revision.frame || reinterpret_cast<std::uintptr_t>(slot.ready) != revision.ready_event || !slot.analysis.ready() ||
     slot.analysis.frame() != revision.frame || (analyzer_ && !analyzer_->display(slot.input()))) {
  relinquish();
  return false;
 }
 gpu::ImageSourceBinding binding;
 gpu::ImagePlaneView clean{};
 try {
  binding = LiveInstanceDrawing::RetainSource(slot.input().source());
  if (binding.read) {
   binding.layer = slot.layer.storage;
   binding.semantic = {
    slot.overlay, {gpu::ImagePlaneKind::Semantic, gpu::ImageFormat::Rgba8, slot.metadata.region.width, slot.metadata.region.height, slot.overlay_pitch}, {slot.layer.identity, width_, height_}
   };
   if (!binding.valid(&clean)) throw std::invalid_argument("typed Live layer and source do not match");
   // The receiver may write skeletons under its exclusive candidate.
   // Never propagate the earlier transparency proof across that write.
  }
 } catch (...) {
  relinquish();
  throw;
 }
 *output = LiveCompositeOutputLease::Create(callback_owner, on_complete, abandon,
  {.clean = binding.read ? clean.data : static_cast<std::uintptr_t>(slot.rgba),
   .clean_pitch_bytes = binding.read ? clean.descriptor.pitch_bytes : slot.rgba_pitch,
   .semantic = static_cast<std::uintptr_t>(slot.overlay),
   .semantic_pitch_bytes = slot.overlay_pitch,
   .semantic_transparent = slot.transparent_extent.valid(),
   .width = slot.metadata.region.width,
   .height = slot.metadata.region.height,
   .ready_event = reinterpret_cast<std::uintptr_t>(slot.ready),
   .capture = slot.metadata.capture,
   .arrival = slot.metadata.arrival,
   .produced_ns = slot.metadata.produced_ns,
   .model_generation = slot.input().generation(),
   .display = slot.input().display,
   .analysis = slot.metadata.capture.preview ? nullptr : &slot.analysis,
   .binding = std::move(binding),
   .physical_capture = slot.metadata.physical_capture && !slot.metadata.capture.preview},
  revision);
 if (clean.valid()) slot.transparent_extent = {};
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
   if (slot_state_is(slot.state, SlotState::Uploading)) release_manual(slot, true);
  }
  if (!receiver_settled || !producer_settled) {
   settled = false;
   continue;
  }
  if (scope.Record(slot.drawing.Release()) != cudaSuccess) settled = false;
  destroy_live_cuda_event(scope, slot.ready);
  destroy_live_cuda_stream(scope, slot.stream);
  free_live_cuda_allocation(scope, slot.rgba);
  slot.layer.storage.reset();
 }
 // A late callback sees its detached signal. Failed handles and their backing
 // remain in the same slots that owned them at submission.
 if (!settled || !scope) std::move(*custody_).Install(gpu::TerminalCudaCustody::Share(std::move(slots_)), scope.status() == cudaSuccess ? cudaErrorUnknown : scope.status());
}
}  // namespace mmltk::backend::media::live
