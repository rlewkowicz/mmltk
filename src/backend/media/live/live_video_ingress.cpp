#include "detail/live_video_ingress.h"
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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
 common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
  log.trace(R"({{"event":"live.screen.transfer","session":{},"frame":{},"stage":"{}","code":{}}})", frame.session, frame.sequence, stage, static_cast<unsigned>(status.code));
 });
}
}  // namespace
struct LiveVideoIngress::AllocationOwner final {
 CUdeviceptr bytes{};
 cudaStream_t stream{};
 std::optional<ScreenCopyTarget::Allocation> view;
 // Only an independently retained allocation detached under valid authority
 // can require normal release after its ingress owner has gone.
 int detached_device{-1};
 ~AllocationOwner() {
  if (detached_device < 0) return;
  gpu::CudaDeviceScope scope(detached_device);
  if (scope) {
   if (stream) static_cast<void>(cudaStreamDestroy(stream));
   if (bytes) static_cast<void>(cudaFree(reinterpret_cast<void*>(bytes)));
  }
  static_cast<void>(scope.Finalize());
 }
};
LiveVideoIngress::LiveVideoIngress(capture::CaptureSession* camera, VisualExtent capacity, const std::uint32_t count, LivePhysicalCudaContext cuda)
    : capacity_(capacity), cuda_(std::move(cuda)), camera_(camera), slots_(count ? std::make_unique<DeviceSlot[]>(count) : nullptr), slot_count_(count) {
 if (count == 0U || !cuda_.valid()) throw std::invalid_argument("Live ingress requires fixed slots and a CUDA owner");
 try {
  auto scope = cuda_.scope();
  if (!scope) throw std::runtime_error("enter Live ingress CUDA scope");
  for (std::uint32_t index = 0; index < count; ++index) {
   DeviceSlot& slot = slots_[index];
   slot.owner = this;
   slot.index = index;
   slot.storage = std::make_shared<AllocationOwner>();
   if (scope.Allocation(cudaStreamCreateWithFlags(&slot.storage->stream, cudaStreamNonBlocking)) != cudaSuccess) throw std::runtime_error("create Live ingress stream");
   slot.stream = slot.storage->stream;
   if (scope.Allocation(cudaEventCreateWithFlags(&slot.ready, cudaEventDisableTiming)) != cudaSuccess) throw std::runtime_error("create Live ingress event");
   if (scope.Allocation(cudaMallocPitch(reinterpret_cast<void**>(&slot.storage->bytes), &slot.pitch_bytes, static_cast<std::size_t>(capacity.width) * 3U, capacity.height)) != cudaSuccess)
    throw std::runtime_error("allocate Live ingress slot");
   slot.pixels = slot.storage->bytes;
   auto& view = slot.storage->view.emplace(reinterpret_cast<std::uint8_t*>(slot.pixels), slot.pitch_bytes, capacity.width, capacity.height, slot.stream);
   slot.target = {slot.storage, &view};
  }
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
 retire_live_slots(scope, slots_.get(), slot_count_, [this](DeviceSlot& slot, const SlotState published) noexcept { publish_slot(slot, published); });
 screen_slot_ = nullptr;
}
LiveVideoIngress::DeviceSlot* LiveVideoIngress::reserve() noexcept { return reserve_live_slot(slots_.get(), slot_count_, &latest_).slot; }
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
  fail_upload(*slot, cudaErrorNotPermitted);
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
 auto status = transfer.submit(std::move(lease), output.capture.sampled, {slot->target, extent.width, extent.height});
 if (!status.ok()) {
  observe_screen_transfer(frame, "submit", status);
  publish_slot(*slot, SlotState::Free);
  if (status.code != capture::StatusCode::kUnsupported) publish_failure(std::move(status));
  return true;
 }
 if (scope.Record(cudaEventRecord(slot->ready, slot->stream)) != cudaSuccess || scope.Record(cudaLaunchHostFunc(slot->stream, CompleteSlot, slot)) != cudaSuccess) {
  publish_slot(*slot, SlotState::Terminal);
 } else
  screen_slot_ = slot;
 return true;
}
void LiveVideoIngress::complete_screen(ScreenFrameTransfer& transfer) {
 if (!screen_slot_ || !slot_state_is(screen_slot_->state, SlotState::Completing)) return;
 auto& slot = *screen_slot_;
 auto scope = cuda_.scope();
 auto status = scope ? transfer.settle() : transfer.lose_authority(scope.status());
 observe_screen_transfer(slot.metadata.frame, "settle", status);
 if (!status.ok()) {
  screen_slot_ = nullptr;
  publish_slot(slot, SlotState::Terminal);
  publish_failure(std::move(status));
  return;
 }
 publish_ready(slot);
}
void CUDART_CB LiveVideoIngress::CompleteSlot(void* context) noexcept {
 auto& slot = *static_cast<DeviceSlot*>(context);
 slot.owner->complete(slot);
}
void LiveVideoIngress::complete(DeviceSlot& slot) noexcept {
 slot.metadata.ready_ns = system::steady_clock_now_ns();
 if (!camera_) {
  publish_live_slot_state(slot.state, SlotState::Completing);
  ready_signal_.notify();
  return;
 }
 const auto returned = camera_->return_after_h2d(std::move(slot.lease));
 if (!returned.ok()) {
  publish_failure(returned);
  publish_slot(slot, SlotState::Free);
  return;
 }
 publish_ready(slot);
}
void LiveVideoIngress::publish_ready(DeviceSlot& slot) noexcept {
 if (running_.load(std::memory_order_acquire)) {
  publish_live_slot_state(slot.state, SlotState::Published);
  latest_.store(static_cast<int>(slot.index), std::memory_order_release);
  ready_signal_.notify();
  return;
 }
 publish_slot(slot, SlotState::Free);
}
void LiveVideoIngress::fail_upload(DeviceSlot& slot, const cudaError_t failure, capture::Status capture_failure) noexcept {
 auto scope = cuda_.scope();
 bool synchronized = static_cast<bool>(scope);
 if (scope) {
  if (failure != cudaSuccess) static_cast<void>(scope.Record(failure));
  synchronized = scope.Record(cudaStreamSynchronize(slot.stream)) == cudaSuccess;
 }
 const capture::Status returned = camera_->return_after_h2d(std::move(slot.lease));
 if (!capture_failure.ok()) publish_failure(std::move(capture_failure));
 if (!returned.ok()) publish_failure(returned);
 publish_slot(slot, synchronized ? SlotState::Free : SlotState::Terminal);
}
bool LiveVideoIngress::try_acquire_latest(DeviceFrameView* output) {
 // CLEANUP-IGNORE: Published-slot lookup precedes distinct raw-frame and overlay lease construction; slot-state transition is already shared.
 if (output == nullptr) return false;
 const int index = latest_.load(std::memory_order_acquire);
 if (index < 0 || index >= static_cast<int>(slot_count_)) return false;
 DeviceSlot& slot = slots_[static_cast<std::uint32_t>(index)];
 if (!transition_slot_state(slot.state, SlotState::Published, SlotState::Acquired)) return false;
 // The worker can now admit a newer screen input. Fanout owns the issuing
 // slot until its last physical reader returns it to the free pool.
 if (screen_slot_ == &slot) screen_slot_ = nullptr;
 *output = slot.metadata.View(slot.index, slot.pixels, slot.pitch_bytes, slot.ready, slot.stream);
 return true;
}
void LiveVideoIngress::release(const std::uint32_t index) noexcept {
 if (index >= slot_count_) {
  publish_failure({capture::StatusCode::kInternalError, "Live ingress release slot is out of range"});
  return;
 }
 DeviceSlot& slot = slots_[index];
 if (!claim_live_slot(slot.state, SlotState::Acquired)) {
  publish_failure({capture::StatusCode::kInternalError, "Live ingress release lost exact-slot custody"});
  return;
 }
 publish_slot(slot, SlotState::Free);
 if (!camera_) ready_signal_.notify();
}
void LiveVideoIngress::terminalize(const std::uint32_t index) noexcept {
 if (index >= slot_count_) {
  publish_failure({capture::StatusCode::kInternalError, "Live ingress terminal slot is out of range"});
  return;
 }
 DeviceSlot& slot = slots_[index];
 if (!claim_live_slot(slot.state, SlotState::Acquired)) {
  publish_failure({capture::StatusCode::kInternalError, "Live ingress terminalization lost exact-slot custody"});
  return;
 }
 publish_slot(slot, SlotState::Terminal);
}
void LiveVideoIngress::set_ready_listener(std::function<void()> listener) { ready_signal_.set_listener(std::move(listener)); }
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
 auto scope = cuda_.scope();
 for (std::uint32_t index = 0; index < slot_count_; ++index) {
  DeviceSlot& slot = slots_[index];
  if (scope) synchronize_live_cuda_stream(scope, slot.stream);
  if (slot.lease.valid()) {
   const capture::Status returned = camera_->return_after_h2d(std::move(slot.lease));
   if (!returned.ok()) publish_failure(returned);
  }
  if (scope) {
   destroy_live_cuda_event(scope, slot.ready);
   slot.target.reset();
   if (slot.storage && slot.storage.use_count() == 1) {
    destroy_live_cuda_stream(scope, slot.storage->stream);
    free_live_cuda_allocation(scope, slot.storage->bytes);
   } else if (slot.storage) {
    slot.storage->detached_device = cuda_.device();
   }
  }
  slot.ready = nullptr;
  slot.stream = nullptr;
  slot.pixels = 0U;
  slot.pitch_bytes = 0U;
  slot.metadata = {};
 }
 slots_.reset();
 latest_.store(-1, std::memory_order_release);
}
}  // namespace mmltk::backend::media::live
