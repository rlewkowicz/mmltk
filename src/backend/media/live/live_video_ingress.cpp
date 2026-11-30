#include "detail/live_video_ingress.h"
#include "src/frameworks/gpu/cuda/cuda_priority.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include "src/common/system/time_utils.h"
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
namespace system = mmltk::common::system;
namespace {
void observe_screen_transfer(const LiveFrameId& frame, const char* stage, const capture::Status& status) noexcept {
 common::logging::observe("live", spdlog::level::trace,
  [&](auto& log) { log.trace(R"({{"event":"live.screen.transfer","session":{},"frame":{},"stage":"{}","code":{}}})", frame.session, frame.sequence, stage, static_cast<unsigned>(status.code)); });
}
}  // namespace
LiveVideoIngress::LiveVideoIngress(capture::CaptureSession* camera, VisualExtent capacity, const std::uint32_t count, LivePhysicalCudaContext cuda, ScreenFrameTransfer* screen_transfer)
    : capacity_(capacity), cuda_(std::move(cuda)), camera_(camera), slots_(count ? std::make_shared_for_overwrite<DeviceSlot[]>(count) : nullptr), slot_count_(count) {
 if (count == 0U || !cuda_.valid() || bool(camera) == bool(screen_transfer)) throw std::invalid_argument("Live ingress requires fixed slots and a CUDA owner");
 try {
  auto scope = cuda_.scope();
  if (!scope) throw std::runtime_error("enter Live ingress CUDA scope");
  const auto allocating = !camera && common::logging::enabled(spdlog::level::trace) ? system::steady_clock_now_ns() : 0;
  for (std::uint32_t index = 0; index < count; ++index) {
   DeviceSlot& slot = slots_[index];
   slot.completed = ready_signal_;
   slot.index = index;
   slot.published = std::make_shared<PublishedFrame>();
   if (camera) {
    slot.storage = std::make_shared<LiveRetainedCudaStorage>(cuda_.device(), cuda_.release_status());
    auto& handles = slot.storage->handles();
    if (scope.Allocation(frameworks::gpu::cuda_stream_create_with_highest_priority(&handles.stream, cudaStreamNonBlocking)) != cudaSuccess) throw std::runtime_error("create Live ingress stream");
    slot.stream = handles.stream;
    if (scope.Allocation(cudaEventCreateWithFlags(&handles.event, cudaEventDisableTiming)) != cudaSuccess) throw std::runtime_error("create Live ingress event");
    slot.ready = handles.event;
    const auto allocated = handles.allocation.AllocateCandidate([&](void*& address) { return cudaMallocPitch(&address, &slot.pitch_bytes, std::size_t(capacity.width) * 3, capacity.height); });
    if (scope.Allocation(allocated.failure) != cudaSuccess) throw std::runtime_error("allocate Live ingress slot");
    if (scope.Record(handles.allocation.PromoteCandidate([](void* address) { return cudaFree(address); }).failure) != cudaSuccess) throw std::runtime_error("install Live ingress slot");
    slot.pixels = reinterpret_cast<CUdeviceptr>(handles.allocation.active());
    slot.published->allocation = slot.storage;
   } else {
    slot.pitch_bytes = (std::size_t(capacity.width) * 3 + 255) & ~std::size_t{255};
    try {
     slot.target = screen_transfer->allocate(capacity, slot.pitch_bytes);
    } catch (const gpu::CudaError& error) {
     static_cast<void>(scope.Allocation(error.status()));
     throw;
    }
    slot.pixels = reinterpret_cast<CUdeviceptr>(slot.target->bgr);
    slot.stream = slot.target->stream;
    slot.ready = slot.target->ready;
    slot.published->allocation = slot.target;
   }
  }
  if (allocating)
   common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    log.trace(R"({{"event":"live.screen.ingress_allocated","storage":"pitched_bgr","extent":[{},{}],"slots":{},"started_ns":{},"allocated_ns":{}}})", capacity.width, capacity.height, count,
     allocating, system::steady_clock_now_ns());
   });
 } catch (...) {
  release_resources();
  throw;
 }
}
LiveVideoIngress::~LiveVideoIngress() { release_resources(); }
void LiveVideoIngress::ScrubProduct(DeviceSlot& slot) noexcept {
 slot.lease = {};
 slot.metadata = {};
}
void LiveVideoIngress::publish_slot(DeviceSlot& slot, const SlotState published) noexcept {
 publish_latest_live_owner_slot(latest_, slot.index, slot.state, published, [&slot] noexcept { ScrubProduct(slot); });
}
void LiveVideoIngress::settle() noexcept {
 running_.store(false, std::memory_order_release);
 latest_.store(-1, std::memory_order_release);
 auto scope = cuda_.scope();
 for (std::uint32_t i = 0; slots_ && i < slot_count_; ++i) {
  auto& slot = slots_[i];
  const auto status = !slot.stream ? cudaSuccess : scope ? scope.Record(cudaStreamSynchronize(slot.stream)) : scope.status();
  if (slot.lease.valid()) {
   const auto returned = status == cudaSuccess ? camera_->return_after_h2d(std::move(slot.lease)) : camera_->retire_unconfirmed_h2d(std::move(slot.lease), status);
   if (!returned.ok()) publish_failure(returned);
  }
  if (status != cudaSuccess)
   publish_slot(slot, SlotState::Terminal);
  else if (!slot_state_is(slot.state, SlotState::Acquired) && claim_live_slot_retirement(slot.state))
   publish_slot(slot, SlotState::Free);
 }
 screen_slot_ = nullptr;
}
LiveVideoIngress::DeviceSlot* LiveVideoIngress::reserve() noexcept {
 for (std::uint32_t i = 0; i < slot_count_; ++i) {
  auto& slot = slots_[i];
  if (slot.published.use_count() == 1 && transition_slot_state(slot.state, SlotState::Acquired, SlotState::Uploading)) return &slot;
 }
 return reserve_live_slot(slots_.get(), slot_count_, &latest_).slot;
}
bool LiveVideoIngress::ingest_camera() {
 if (!running()) return false;
 capture::FilledCaptureSlotLease lease;
 const capture::Status status = camera_->try_take_filled(&lease);
 if (!status.ok()) {
  if (status.code != capture::StatusCode::kNotReady) publish_failure(status);
  return false;
 }
 DeviceSlot* slot = reserve();
 if (slot == nullptr) {
  const capture::Status returned = camera_->return_after_h2d(std::move(lease));
  if (!returned.ok()) publish_failure(returned);
  return true;
 }
 const auto region = lease.region();
 if (region.width > capacity_.width || region.height > capacity_.height) {
  const auto returned = camera_->return_after_h2d(std::move(lease));
  publish_slot(*slot, SlotState::Free);
  publish_failure(returned.ok() ? capture::Status{capture::StatusCode::kUnsupported, "Live camera negotiated an extent larger than its receiver"} : returned);
  return false;
 }
 slot->metadata = DeviceFrameMetadata::Captured(lease);
 const auto format = camera_->snapshot_format();
 slot->metadata.capture = {LiveSource::VideoDevice, {lease.identity().session, lease.identity().generation}, {format.width, format.height}, {region.x, region.y, region.width, region.height}, false};
 slot->lease = std::move(lease);
 auto scope = cuda_.scope();
 if (!scope) {
  const auto returned = camera_->return_after_h2d(std::move(slot->lease));
  if (!returned.ok()) publish_failure(returned);
  publish_slot(*slot, SlotState::Free);
  return false;
 }
 const std::size_t row_bytes = static_cast<std::size_t>(slot->metadata.region.width) * 3U;
 const std::uint8_t* const source = slot->lease.data() + static_cast<std::size_t>(slot->metadata.region.y) * slot->lease.stride_bytes() + static_cast<std::size_t>(slot->metadata.region.x) * 3U;
 cudaError_t failure = scope.Record(
  cudaMemcpy2DAsync(reinterpret_cast<void*>(slot->pixels), slot->pitch_bytes, source, slot->lease.stride_bytes(), row_bytes, slot->metadata.region.height, cudaMemcpyHostToDevice, slot->stream));
 if (failure == cudaSuccess) failure = scope.Record(cudaEventRecord(slot->ready, slot->stream));
 capture::Status capture_failure = capture::Status::Ok();
 if (failure == cudaSuccess) capture_failure = camera_->mark_h2d_completion_pending(slot->lease);
 if (failure == cudaSuccess && capture_failure.ok()) failure = scope.Record(cudaLaunchHostFunc(slot->stream, CompleteSlot, slot));
 if (failure != cudaSuccess || !capture_failure.ok()) {
  fail_upload(*slot, failure, std::move(capture_failure));
  return false;
 }
 return true;
}
bool LiveVideoIngress::ingest_screen(capture::ScreenFrameLease lease, ScreenFrameTransfer& transfer, LiveOutputGeometry output, LiveFrameId frame) {
 if (!running() || !lease || screen_slot_) return false;
 auto* slot = reserve();
 if (!slot) return false;
 const auto& source = lease.frame();
 const auto extent = output.extent;
 slot->metadata = {.frame = frame, .capture_identity = source.geometry.identity, .region = {0, 0, extent.width, extent.height}, .capture = output.capture, .captured_ns = source.capture_ns};
 auto scope = cuda_.scope();
 if (!scope) {
  publish_slot(*slot, SlotState::Terminal);
  return true;
 }
 slot->screen_accepted_ns = common::logging::enabled(spdlog::level::trace) ? system::steady_clock_now_ns() : 0;
 const auto sequence = source.sequence;
 auto status = transfer.submit(std::move(lease), output.capture.sampled, {slot->target, extent.width, extent.height});
 if (!status.ok()) {
  observe_screen_transfer(frame, "submit", status);
  publish_slot(*slot, SlotState::Free);
  if (status.code != capture::StatusCode::kUnsupported) publish_failure(std::move(status));
  return true;
 }
 if (scope.Record(cudaEventRecord(slot->ready, slot->stream)) != cudaSuccess || scope.Record(cudaLaunchHostFunc(slot->stream, CompleteSlot, slot)) != cudaSuccess) {
  publish_slot(*slot, SlotState::Terminal);
 } else {
  screen_slot_ = slot;
  if (slot->screen_accepted_ns)
   common::logging::observe("live", spdlog::level::trace,
    [&](auto& log) { log.trace(R"({{"event":"live.screen.accepted","session":{},"frame":{},"sequence":{},"accepted_ns":{}}})", frame.session, frame.sequence, sequence, slot->screen_accepted_ns); });
 }
 return true;
}
void LiveVideoIngress::complete_screen(ScreenFrameTransfer& transfer) {
 if (!screen_slot_ || !slot_state_is(screen_slot_->state, SlotState::Completing)) return;
 auto& slot = *screen_slot_;
 auto scope = cuda_.scope();
 std::optional<ScreenTransferTiming> timing;
 if (slot.screen_accepted_ns) timing.emplace();
 const auto settling = timing ? system::steady_clock_now_ns() : 0;
 auto status = scope ? transfer.settle(timing ? &*timing : nullptr) : transfer.lose_authority(scope.status());
 if (timing) {
  timing->settling = settling;
  timing->settled = system::steady_clock_now_ns();
 }
 observe_screen_transfer(slot.metadata.frame, "settle", status);
 if (!status.ok()) {
  screen_slot_ = nullptr;
  publish_slot(slot, SlotState::Terminal);
  publish_failure(std::move(status));
  return;
 }
 publish_ready(slot, timing ? &*timing : nullptr);
}
void CUDART_CB LiveVideoIngress::CompleteSlot(void* context) noexcept {
 auto& slot = *static_cast<DeviceSlot*>(context);
 // The slot and its detached wake route survive unconfirmed callbacks.
 if (slot.screen_accepted_ns) slot.screen_callback_ns = system::steady_clock_now_ns();
 if (transition_slot_state(slot.state, SlotState::Uploading, SlotState::Completing)) slot.completed->notify();
}
void LiveVideoIngress::complete_camera() {
 for (std::uint32_t i = 0; i < slot_count_; ++i) {
  auto& slot = slots_[i];
  if (!slot_state_is(slot.state, SlotState::Completing)) continue;
  const auto returned = camera_->return_after_h2d(std::move(slot.lease));
  if (!returned.ok()) {
   publish_failure(returned);
   publish_slot(slot, SlotState::Free);
  } else
   publish_ready(slot);
 }
}
void LiveVideoIngress::publish_ready(DeviceSlot& slot, const ScreenTransferTiming* timing) noexcept {
 std::uint64_t published_ns{};
 {
  std::lock_guard lock(publication_mutex_);
  if (!running_.load(std::memory_order_acquire) || slot.metadata.frame.sequence <= newest_sequence_) {
   publish_slot(slot, SlotState::Free);
   return;
  }
  newest_sequence_ = slot.metadata.frame.sequence;
  publish_live_slot_state(slot.state, SlotState::Published);
  latest_.store(static_cast<int>(slot.index), std::memory_order_release);
  if (timing) published_ns = system::steady_clock_now_ns();
 }
 if (timing)
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   log.trace(
    R"({{"event":"live.screen.gpu_ready","session":{},"frame":{},"accepted_ns":{},"callback_ns":{},"settling_ns":{},"settled_ns":{},"ready_ns":{},"import_begin":{},"image_begin":{},"image_created":{},"image_bound":{},"imported":{},"drawn":{},"mapped":{},"arrayed":{},"copied":{},"unmapped":{},"restored":{},"joined":{},"recorded":{},"cuda_ms":[{},{},{}],"slot":{},"slot_count":{}}})",
    slot.metadata.frame.session, slot.metadata.frame.sequence, slot.screen_accepted_ns, slot.screen_callback_ns, timing->settling, timing->settled, published_ns, timing->import_begin,
    timing->image_begin, timing->image_created, timing->image_bound, timing->imported, timing->drawn, timing->mapped, timing->arrayed, timing->copied, timing->unmapped, timing->restored, timing->joined, timing->recorded,
    timing->cuda_ms[0], timing->cuda_ms[1], timing->cuda_ms[2], slot.index, slot_count_);
  });
 ready_signal_->notify();
}
void LiveVideoIngress::fail_upload(DeviceSlot& slot, const cudaError_t failure, capture::Status capture_failure) noexcept {
 auto scope = cuda_.scope();
 const auto status = scope ? scope.Record(cudaStreamSynchronize(slot.stream)) : scope.status();
 if (failure != cudaSuccess) cuda_.Record(failure);
 const auto returned = status == cudaSuccess ? camera_->return_after_h2d(std::move(slot.lease)) : camera_->retire_unconfirmed_h2d(std::move(slot.lease), status);
 if (!capture_failure.ok()) publish_failure(std::move(capture_failure));
 if (!returned.ok()) publish_failure(returned);
 publish_slot(slot, status == cudaSuccess ? SlotState::Free : SlotState::Terminal);
}
DeviceFrameLease LiveVideoIngress::take_latest() {
 const int index = latest_.load(std::memory_order_acquire);
 if (index < 0 || index >= static_cast<int>(slot_count_)) return {};
 auto& slot = slots_[index];
 if (!transition_slot_state(slot.state, SlotState::Published, SlotState::Acquired)) return {};
 if (screen_slot_ == &slot) screen_slot_ = nullptr;
 slot.published->view = slot.metadata.View(slot.index, slot.pixels, slot.pitch_bytes, slot.ready, slot.stream);
 return {slot.published, &slot.published->view};
}
void LiveVideoIngress::set_ready_listener(std::function<void()> listener) { ready_signal_->set_listener(std::move(listener)); }
void LiveVideoIngress::set_failure_listener(FailureListener listener) {
 if (!listener) {
  failure_listener_.store(nullptr, std::memory_order_release);
  return;
 }
 failure_listener_.store(std::make_shared<const FailureListener>(std::move(listener)), std::memory_order_release);
}
void LiveVideoIngress::publish_failure(capture::Status failure) const noexcept {
 if (failure.ok()) return;
 const auto listener = failure_listener_.load(std::memory_order_acquire);
 if (listener == nullptr || !*listener) return;
 try {
  (*listener)(std::move(failure));
 } catch (...) {}
}
bool LiveVideoIngress::running() const noexcept { return running_.load(std::memory_order_acquire); }
void LiveVideoIngress::release_resources() noexcept {
 running_.store(false, std::memory_order_release);
 if (slots_ == nullptr) return;
 settle();
 ready_signal_->set_listener({});
 auto scope = cuda_.scope();
 for (std::uint32_t index = 0; index < slot_count_; ++index) {
  if (!scope || slot_state_is(slots_[index].state, SlotState::Terminal)) {
   const auto reason = scope.status() == cudaSuccess ? cudaErrorUnknown : scope.status();
   std::move(custody_).Install(gpu::TerminalCudaCustody::Share(std::move(slots_)), reason);
   return;
  }
 }
 slots_.reset();
 latest_.store(-1, std::memory_order_release);
}
}  // namespace mmltk::backend::media::live
