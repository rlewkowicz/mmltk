#include "detail/live_video_ingress.h"
#include "src/frameworks/gpu/cuda/cuda_priority.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <cuda_runtime_api.h>
#include <linux/videodev2.h>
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
video::VideoColorConversion camera_color(const capture::CaptureFormatInfo& format) {
 video::VideoColorConversion conversion;
 const auto colorspace =
  format.colorspace ? format.colorspace : static_cast<std::uint32_t>(V4L2_MAP_COLORSPACE_DEFAULT(format.width <= 720 && format.height <= 576, format.width >= 1280 && format.height >= 720));
 const auto encoding = format.ycbcr_encoding ? format.ycbcr_encoding : static_cast<std::uint32_t>(V4L2_MAP_YCBCR_ENC_DEFAULT(colorspace));
 switch (encoding) {
  case V4L2_YCBCR_ENC_601:
  case V4L2_YCBCR_ENC_XV601:
  case V4L2_YCBCR_ENC_SYCC: break;
  case V4L2_YCBCR_ENC_709:
  case V4L2_YCBCR_ENC_XV709:
   conversion.kr = 0.2126F;
   conversion.kb = 0.0722F;
   break;
  case V4L2_YCBCR_ENC_BT2020:
   conversion.kr = 0.2627F;
   conversion.kb = 0.0593F;
   break;
  case V4L2_YCBCR_ENC_SMPTE240M:
   conversion.kr = 0.212F;
   conversion.kb = 0.087F;
   break;
  default: throw std::runtime_error("unsupported camera YCbCr color matrix");
 }
 const auto quantization = format.quantization ? format.quantization : static_cast<std::uint32_t>(V4L2_MAP_QUANTIZATION_DEFAULT(false, colorspace, encoding));
 conversion.full_range = quantization == V4L2_QUANTIZATION_FULL_RANGE;
 return conversion;
}
}  // namespace
LiveVideoIngress::LiveVideoIngress(
 capture::CaptureSession* camera, VisualExtent capacity, const std::uint32_t count, LivePhysicalCudaContext cuda, ScreenFrameTransfer* screen_transfer, LivePerformanceTracker* performance)
    : capacity_(capacity), cuda_(std::move(cuda)), camera_(camera), performance_(performance), slots_(count ? std::make_shared_for_overwrite<DeviceSlot[]>(count) : nullptr), slot_count_(count) {
 if (count == 0U || !cuda_.valid() || bool(camera) == bool(screen_transfer)) throw std::invalid_argument("Live ingress requires fixed slots and a CUDA owner");
 try {
  auto scope = cuda_.scope();
  if (!scope) throw std::runtime_error("enter Live ingress CUDA scope");
  const auto allocating = !camera && common::logging::enabled(spdlog::level::trace) ? system::steady_clock_now_ns() : 0;
  const bool nv12 = camera && camera->snapshot_format().pixel_format == V4L2_PIX_FMT_NV12;
  if (nv12) camera_color_ = camera_color(camera->snapshot_format());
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
    if (nv12) {
     slot.staging = std::make_shared<LiveRetainedCudaStorage>(cuda_.device(), cuda_.release_status());
     auto& staging = slot.staging->handles().allocation;
     // Admit the chroma cell surrounding an odd crop origin or extent.
     const auto aligned_width = (std::size_t{capacity.width} + 2) & ~std::size_t{1};
     const auto aligned_height = (std::size_t{capacity.height} + 2) & ~std::size_t{1};
     const auto prepared = staging.AllocateCandidate([&](void*& address) { return cudaMallocPitch(&address, &slot.staging_pitch, aligned_width, aligned_height + aligned_height / 2); });
     if (scope.Allocation(prepared.failure) != cudaSuccess) throw std::runtime_error("allocate Live NV12 upload slot");
     if (scope.Record(staging.PromoteCandidate([](void* address) { return cudaFree(address); }).failure) != cudaSuccess) throw std::runtime_error("install Live NV12 upload slot");
    }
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
 const auto reserved = reserve_live_slot(slots_.get(), slot_count_, &latest_);
 if (reserved.replaced && performance_) performance_->ingress_dropped();
 return reserved.slot;
}
bool LiveVideoIngress::ingest_camera(LiveOutputGeometry output) {
 if (!running()) return false;
 capture::FilledCaptureSlotLease lease;
 const capture::Status status = camera_->try_take_filled(&lease);
 if (!status.ok()) {
  if (status.code != capture::StatusCode::kNotReady) publish_failure(status);
  return false;
 }
 DeviceSlot* slot = reserve();
 if (slot == nullptr) {
  if (performance_) performance_->ingress_dropped();
  const capture::Status returned = camera_->return_after_h2d(std::move(lease));
  if (!returned.ok()) publish_failure(returned);
  return true;
 }
 const auto region = output.capture.sampled;
 const auto format = camera_->snapshot_format();
 if (!region.fits_within({format.width, format.height}) || region.width > capacity_.width || region.height > capacity_.height || output.extent != VisualExtent{region.width, region.height} ||
     output.capture.identity.session != lease.identity().session) {
  const auto returned = camera_->return_after_h2d(std::move(lease));
  publish_slot(*slot, SlotState::Free);
  publish_failure(returned.ok() ? capture::Status{capture::StatusCode::kUnsupported, "Live camera negotiated an extent larger than its receiver"} : returned);
  return false;
 }
 slot->metadata = DeviceFrameMetadata::Captured(lease);
 slot->metadata.region = {0, 0, region.width, region.height};
 slot->metadata.capture = output.capture;
 slot->lease = std::move(lease);
 auto scope = cuda_.scope();
 if (!scope) {
  const auto returned = camera_->return_after_h2d(std::move(slot->lease));
  if (!returned.ok()) publish_failure(returned);
  publish_slot(*slot, SlotState::Free);
  return false;
 }
 cudaError_t failure = cudaSuccess;
 capture::Status capture_failure = capture::Status::Ok();
 if (slot->staging) {
  auto* staging = static_cast<std::uint8_t*>(slot->staging->handles().allocation.active());
  auto conversion = camera_color_;
  conversion.source_x = region.x & 1U;
  conversion.source_y = region.y & 1U;
  const auto width = (region.width + conversion.source_x + 1U) & ~1U;
  const auto height = (region.height + conversion.source_y + 1U) & ~1U;
  const auto x = region.x - conversion.source_x, y = region.y - conversion.source_y;
  const auto pitch = slot->lease.stride_bytes();
  const auto* source = slot->lease.data();
  auto* chroma = staging + slot->staging_pitch * height;
  if (region == VisualRegion{0, 0, format.width, format.height}) {
   failure = scope.Record(cudaMemcpy2DAsync(staging, slot->staging_pitch, source, pitch, width, height + height / 2, cudaMemcpyHostToDevice, slot->stream));
  } else {
   failure = scope.Record(cudaMemcpy2DAsync(staging, slot->staging_pitch, source + std::size_t{y} * pitch + x, pitch, width, height, cudaMemcpyHostToDevice, slot->stream));
   if (failure == cudaSuccess)
    failure = scope.Record(cudaMemcpy2DAsync(chroma, slot->staging_pitch, source + (std::size_t{format.height} + y / 2) * pitch + x, pitch, width, height / 2, cudaMemcpyHostToDevice, slot->stream));
  }
  conversion.planes[0] = {staging, slot->staging_pitch, 1, 0, 0, 8};
  conversion.planes[1] = {chroma, slot->staging_pitch, 2, 0, 0, 8};
  conversion.planes[2] = {chroma, slot->staging_pitch, 2, 1, 0, 8};
  if (failure == cudaSuccess) failure = scope.Record(video::convert_video_bgr(conversion, region.width, region.height, reinterpret_cast<std::uint8_t*>(slot->pixels), slot->pitch_bytes, slot->stream));
 } else {
  const std::size_t row_bytes = static_cast<std::size_t>(region.width) * 3U;
  const std::uint8_t* const source = slot->lease.data() + static_cast<std::size_t>(region.y) * slot->lease.stride_bytes() + static_cast<std::size_t>(region.x) * 3U;
  failure = scope.Record(
   cudaMemcpy2DAsync(reinterpret_cast<void*>(slot->pixels), slot->pitch_bytes, source, slot->lease.stride_bytes(), row_bytes, slot->metadata.region.height, cudaMemcpyHostToDevice, slot->stream));
 }
 if (failure == cudaSuccess && capture_failure.ok()) failure = scope.Record(cudaEventRecord(slot->ready, slot->stream));
 if (failure == cudaSuccess && capture_failure.ok()) capture_failure = camera_->mark_h2d_completion_pending(slot->lease);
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
 slot->metadata = {
  .frame = frame,
  .capture_identity = source.geometry.identity,
  .region = {0, 0, extent.width, extent.height},
  .capture = output.capture,
  .captured_ns = source.capture_ns,
  .produced_ns = source.produced_ns
 };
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
 slot.gpu_ready_ns = system::steady_clock_now_ns();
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
   if (running_.load(std::memory_order_relaxed) && performance_) performance_->ingress_dropped();
   publish_slot(slot, SlotState::Free);
   return;
  }
  newest_sequence_ = slot.metadata.frame.sequence;
  const auto previous = latest_.load(std::memory_order_acquire);
  if (previous >= 0 && previous != static_cast<int>(slot.index) && claim_live_slot(slots_[previous].state, SlotState::Published)) {
   if (performance_) performance_->ingress_dropped();
   publish_slot(slots_[previous], SlotState::Free);
  }
  publish_live_slot_state(slot.state, SlotState::Published);
  latest_.store(static_cast<int>(slot.index), std::memory_order_release);
  if (timing) published_ns = system::steady_clock_now_ns();
 }
 const auto received_ns = slot.metadata.capture.source == LiveSource::VideoDevice ? slot.metadata.captured_ns : 0;
 if (performance_) performance_->captured(slot.metadata.produced_ns, received_ns, slot.gpu_ready_ns);
 common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
  log.trace(R"({{"event":"live.performance.capture","session":{},"frame":{},"produced_ns":{},"received_ns":{},"gpu_ready_ns":{}}})", slot.metadata.frame.session, slot.metadata.frame.sequence,
   slot.metadata.produced_ns, received_ns, slot.gpu_ready_ns);
 });
 if (timing)
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   log.trace(
    R"({{"event":"live.screen.gpu_ready","session":{},"frame":{},"accepted_ns":{},"callback_ns":{},"settling_ns":{},"settled_ns":{},"ready_ns":{},"import_begin":{},"image_begin":{},"image_created":{},"image_bound":{},"imported":{},"drawn":{},"mapped":{},"arrayed":{},"copied":{},"unmapped":{},"restored":{},"joined":{},"recorded":{},"cuda_ms":[{},{},{}],"slot":{},"slot_count":{}}})",
    slot.metadata.frame.session, slot.metadata.frame.sequence, slot.screen_accepted_ns, slot.gpu_ready_ns, timing->settling, timing->settled, published_ns, timing->import_begin, timing->image_begin,
    timing->image_created, timing->image_bound, timing->imported, timing->drawn, timing->mapped, timing->arrayed, timing->copied, timing->unmapped, timing->restored, timing->joined, timing->recorded,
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
