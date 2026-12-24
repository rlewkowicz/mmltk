#pragma once
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/live/live_frame_id.h"
#include "src/backend/media/live/live_capture_geometry.h"
#include "src/frameworks/gpu/cuda/cuda_device_scope.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "src/frameworks/gpu/cuda/resource_owner_command_authority.h"
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/backend/media/live/live_capture.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "src/common/math/checked_arithmetic.h"
#include <atomic>
#include <limits>
#include <mutex>
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include "live_slot_state.h"
#include "live_gpu_publication.h"
namespace mmltk::frameworks::gpu {
class PinnedHostBuffer;
}
namespace mmltk::backend::media::live {
namespace capture = mmltk::backend::media::capture;
namespace gpu = mmltk::frameworks::gpu;
namespace detail {
struct ActiveLiveCudaContext final {
 std::uintptr_t worker = 0U;
 void* owner = nullptr;
 int device = -1;
};
extern thread_local ActiveLiveCudaContext active_live_cuda_context;
}  // namespace detail
// Immutable projection of the one physical Live owner's command identity and
// CUDA device. Satellites borrow this value; they cannot select another
// device or become an independent failure authority.
// Commands and escaped allocations share the physical run's first failure.
// Retained allocations keep the receipt after its owner detaches at shutdown.
class LiveCudaReleaseStatus final {
public:
 explicit LiveCudaReleaseStatus(gpu::CudaDeviceOwner owner) : owner_(owner) {}
 [[nodiscard]] cudaError_t status() const noexcept { return failure_.load(std::memory_order_acquire); }
 [[nodiscard]] std::shared_ptr<const gpu::DeviceContext> retain_context(int device);
 void detach() noexcept;
 void record(cudaError_t) noexcept;

private:
 std::mutex mutex_;
 gpu::CudaDeviceOwner owner_;
 std::shared_ptr<const gpu::DeviceContext> context_;
 std::atomic<cudaError_t> failure_{cudaSuccess};
};
class LiveRetainedCudaStorage final {
public:
 struct Handles {
  std::shared_ptr<const gpu::DeviceContext> context;
  cudaStream_t stream{};
  cudaEvent_t event{};
  gpu::CudaHighWaterAllocation<void*> allocation;
 };
 LiveRetainedCudaStorage(int device, std::shared_ptr<LiveCudaReleaseStatus> status);
 ~LiveRetainedCudaStorage() noexcept;
 Handles& handles() noexcept { return *handles_; }

private:
 std::shared_ptr<LiveCudaReleaseStatus> status_;
 gpu::TerminalCudaRetirementOwner retirement_{1};
 gpu::TerminalCudaRetirementLease custody_ = gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<Handles> handles_;
};
class LivePhysicalCudaContext;
class LiveCudaCommandScope final {
public:
 LiveCudaCommandScope(const LiveCudaCommandScope&) = delete;
 LiveCudaCommandScope& operator=(const LiveCudaCommandScope&) = delete;
 LiveCudaCommandScope(LiveCudaCommandScope&&) = delete;
 LiveCudaCommandScope& operator=(LiveCudaCommandScope&&) = delete;
 ~LiveCudaCommandScope() noexcept;
 [[nodiscard]] explicit operator bool() const noexcept;
 [[nodiscard]] cudaError_t Record(cudaError_t status) noexcept;
 [[nodiscard]] cudaError_t Record(std::int32_t status) noexcept;
 // A refused allocation owns no device work. Other errors retain their ordinary
 // terminal meaning, including failures while unwinding prepared allocations.
 [[nodiscard]] cudaError_t Allocation(cudaError_t status);
 [[nodiscard]] bool TryPrepareSettledPinned(gpu::PinnedHostBuffer&, std::size_t bytes);
 [[nodiscard]] cudaError_t status() const noexcept { return first_status_; }

private:
 explicit LiveCudaCommandScope(const LivePhysicalCudaContext& context) noexcept;
 const LivePhysicalCudaContext* context_ = nullptr;
 gpu::ResourceOwnerCommandScope command_{};
 cudaError_t first_status_ = cudaSuccess;
 bool nested_ = false;
 bool finalizing_ = false;
 gpu::CudaDeviceScope device_{gpu::CudaDeviceOwner{}};
 bool owns_active_context_ = false;
 friend class LivePhysicalCudaContext;
};
class LivePhysicalCudaContext final {
public:
 LivePhysicalCudaContext() noexcept = default;
 LivePhysicalCudaContext(gpu::ResourceOwnerCommandBinding command, gpu::CudaDeviceOwner device, gpu::CudaDeviceApi api, std::shared_ptr<LiveCudaReleaseStatus> release = {});
 [[nodiscard]] const std::shared_ptr<LiveCudaReleaseStatus>& release_status() const noexcept { return release_; }
 [[nodiscard]] bool valid() const noexcept;
 [[nodiscard]] int device() const noexcept;
 [[nodiscard]] LiveCudaCommandScope scope() const noexcept;
 [[nodiscard]] LivePhysicalCudaContext for_crop_preparation() const noexcept {
  auto preparation = *this;
  preparation.permit_capacity_refusal_ = true;
  return preparation;
 }
 [[nodiscard]] gpu::ResourceOwnerCommandScope delegate(const gpu::ResourceOwnerCommandBinding& primary) const noexcept { return command_.EnterDelegated(primary); }
 void Record(cudaError_t status) const noexcept;

private:
 [[nodiscard]] gpu::ResourceOwnerCommandScope EnterCommand() const noexcept;
 gpu::ResourceOwnerCommandBinding command_{};
 gpu::CudaDeviceOwner device_{};
 gpu::CudaDeviceApi api_{};
 std::shared_ptr<LiveCudaReleaseStatus> release_;
 bool permit_capacity_refusal_ = false;
 friend class LiveCudaCommandScope;
};
[[nodiscard]] inline std::optional<SlotState> retire_live_slot(LiveCudaCommandScope& scope, std::atomic<std::uint32_t>& state, const cudaStream_t stream) noexcept {
 bool synchronized = static_cast<bool>(scope);
 if (scope && stream != nullptr) synchronized = scope.Record(cudaStreamSynchronize(stream)) == cudaSuccess;
 // The composing stream belongs to the acquired reader. Settling the upload
 // stream permits that reader to return its slot after admission closes.
 if (slot_state_is(state, SlotState::Acquired)) return std::nullopt;
 if (!claim_live_slot_retirement(state)) return std::nullopt;
 return synchronized ? SlotState::Free : SlotState::Terminal;
}
template <class Slot, class Publish>
void retire_live_slots(LiveCudaCommandScope& scope, Slot* const slots, const std::uint32_t count, Publish&& publish) noexcept {
 for (std::uint32_t index = 0U; index < count; ++index) {
  Slot& slot = slots[index];
  if (const auto state = retire_live_slot(scope, slot.state, slot.stream)) std::forward<Publish>(publish)(slot, *state);
 }
}
[[nodiscard]] inline bool claim_acquired_live_slot(std::atomic<std::uint32_t>* const state, const LivePhysicalCudaContext& cuda) noexcept {
 if (state != nullptr && claim_live_slot(*state, SlotState::Acquired)) return true;
 cuda.Record(cudaErrorUnknown);
 return false;
}
void synchronize_live_cuda_stream(LiveCudaCommandScope& scope, cudaStream_t stream) noexcept;
void destroy_live_cuda_event(LiveCudaCommandScope& scope, cudaEvent_t& event) noexcept;
void destroy_live_cuda_stream(LiveCudaCommandScope& scope, cudaStream_t& stream) noexcept;
void free_live_cuda_allocation(LiveCudaCommandScope& scope, CUdeviceptr& allocation) noexcept;
struct DeviceFrameView;
struct DeviceFrameMetadata {
 LiveFrameId frame{};
 // The original camera or screen publication can be processed again after a crop edit.
 std::uint64_t capture_sequence{};
 capture::CaptureSessionIdentity capture_identity{};
 std::uint32_t capture_slot = 0U;
 std::uint32_t capture_pixel_format = 0U;
 gpu::SourceChannels clean_order = gpu::SourceChannels::Bgr;
 gpu::SourceChannels requested_order = gpu::SourceChannels::Bgr;
 capture::CaptureRegion region{};
 LiveFrameGeometry capture{};
 std::uint64_t captured_ns = 0U;
 std::uint64_t produced_ns = 0U;
 capture::SourceArrival arrival{};
 bool short_frame = false;
 bool physical_capture{};
 void desktop_transfer(bool direct, bool neutral) noexcept { physical_capture = direct && !neutral && !capture.preview; }
 [[nodiscard]] static DeviceFrameMetadata Captured(const capture::FilledCaptureSlotLease& lease) noexcept;
 [[nodiscard]] static DeviceFrameMetadata From(const DeviceFrameView& view) noexcept;
 [[nodiscard]] DeviceFrameView View(std::uint32_t slot, CUdeviceptr pixels, std::size_t pitch_bytes, VisualExtent allocation, std::size_t bytes, cudaEvent_t ready, cudaStream_t stream) const noexcept;
};
// Clean byte pixels. The allocation starts at the initialized image's
// top left; capture.sampled maps its visible pixels back to the full source.
struct DeviceFrameView final : DeviceFrameMetadata {
 static constexpr std::size_t channels = 3;
 std::uint32_t slot = 0U;
 CUdeviceptr pixels = 0U;
 std::size_t pitch_bytes = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 cudaEvent_t ready = nullptr;
 cudaStream_t stream = nullptr;
 // Present only on directly addressable pool-backed images. The enclosing
 // DeviceFrameLease, including any cropped alias, retains this exact reader.
 const gpu::DmaImageRead* source{};
 // The independent checkout retains the producer marker, the shared arm
 // and the consumer event. Neither can be recycled while a reader exists.
 const detail::DeviceFrameGeneration* publication{};
 detail::DeviceFrameAdmission* admission{};
 std::shared_ptr<const void> admission_owner;
 const std::uint64_t* visibility_stamp{};
 CUdeviceptr allocation_base{};
 VisualExtent allocation_extent{}, initialized_extent{};
 std::size_t allocation_bytes{};
 [[nodiscard]] std::size_t pixel_stride() const noexcept { return source && source->lease.grant().request.view.shape.layout == gpu::SourceLayout::Planar ? 1U : channels; }
 [[nodiscard]] std::size_t remaining_bytes() const noexcept {
  if (pixels < allocation_base || pixels - allocation_base >= allocation_bytes) return 0;
  return allocation_bytes - static_cast<std::size_t>(pixels - allocation_base);
 }
 [[nodiscard]] bool valid() const noexcept {
  const auto stride = pixel_stride();
  if ((requested_order != gpu::SourceChannels::Rgb && requested_order != gpu::SourceChannels::Bgr) || (clean_order != gpu::SourceChannels::Rgb && clean_order != gpu::SourceChannels::Bgr) ||
      (source && (!*source || source->lease.grant().request.view.shape.channels != clean_order)))
   return false;
  if (!frame.valid() || !capture_identity.valid() || !allocation_base || !ready || !pitch_bytes || !width || !height || !capture.sampled.fits_within(capture.source_extent) ||
      initialized_extent.width > allocation_extent.width || initialized_extent.height > allocation_extent.height || std::size_t{allocation_extent.width} * stride > pitch_bytes)
   return false;
  const auto span = common::math::pitched_span_bytes(height, pitch_bytes, std::size_t{width} * stride);
  if (!span || span > remaining_bytes() || span - 1 > std::numeric_limits<CUdeviceptr>::max() - pixels) return false;
  const auto offset = pixels - allocation_base;
  const auto col = offset % pitch_bytes;
  return col % stride == 0 && col / stride + width <= initialized_extent.width && offset / pitch_bytes + height <= initialized_extent.height;
 }
};
using DeviceFrameLease = std::shared_ptr<const DeviceFrameView>;
// An ROI borrows the original product slot through its final reader. The source
// mapping of an unscaled clean BGR image is one-to-one, including a crop origin.
[[nodiscard]] inline DeviceFrameLease crop_device_frame(DeviceFrameLease source, const LiveFrameGeometry& geometry) {
 if (!source || !source->valid()) return {};
 const auto sampled = geometry.sampled;
 if (geometry.preview || geometry.identity != source->capture.identity || geometry.source_extent != source->capture.source_extent || geometry.source != source->capture.source) return {};
 const auto parent = source->capture.sampled;
 if (parent.width != source->width || parent.height != source->height || sampled.x < parent.x || sampled.y < parent.y) return {};
 const VisualRegion local{sampled.x - parent.x, sampled.y - parent.y, sampled.width, sampled.height};
 if (!local.fits_within({source->width, source->height})) return {};
 if (geometry == source->capture) return source;
 struct Read {
  DeviceFrameView view;
  DeviceFrameLease source;
 };
 auto cropped = std::make_shared<Read>(Read{*source, source});
 auto& view = cropped->view;
 view.pixels += local.y * view.pitch_bytes + std::size_t{local.x} * view.pixel_stride();
 // A stationary alias has no matching producer generation of its own.
 view.publication = nullptr;
 view.capture = geometry;
 view.region = {0, 0, local.width, local.height};
 view.width = local.width;
 view.height = local.height;
 return {std::move(cropped), &view};
}
inline DeviceFrameMetadata DeviceFrameMetadata::Captured(const capture::FilledCaptureSlotLease& lease) noexcept {
 return {
  .frame = {lease.identity().session, lease.sequence()},
  .capture_sequence = lease.sequence(),
  .capture_identity = lease.identity(),
  .capture_slot = lease.slot(),
  .capture_pixel_format = lease.pixel_format(),
  .region = lease.region(),
  .captured_ns = lease.capture_ns(),
  .produced_ns = lease.produced_ns(),
  .arrival = lease.arrival(),
  .short_frame = lease.short_frame(),
  .physical_capture = lease.transport() == capture::CaptureTransport::UsbVramDma && !lease.short_frame()
 };
}
inline DeviceFrameMetadata DeviceFrameMetadata::From(const DeviceFrameView& view) noexcept { return static_cast<const DeviceFrameMetadata&>(view); }
inline DeviceFrameView DeviceFrameMetadata::View(
 const std::uint32_t slot, const CUdeviceptr pixels, const std::size_t pitch_bytes, VisualExtent allocation, std::size_t bytes, const cudaEvent_t ready, const cudaStream_t stream) const noexcept {
 DeviceFrameView view;
 static_cast<DeviceFrameMetadata&>(view) = *this;
 view.slot = slot;
 view.pixels = view.allocation_base = pixels;
 view.allocation_extent = allocation;
 view.allocation_bytes = bytes;
 view.initialized_extent = {region.width, region.height};
 view.pitch_bytes = pitch_bytes;
 view.width = region.width;
 view.height = region.height;
 view.ready = ready;
 view.stream = stream;
 return view;
}
struct OverlayView final {
 std::shared_ptr<const void> custody;
 std::uint64_t generation{};
 std::uint32_t slot = 0U;
 LiveFrameId frame{};
 CUdeviceptr rgba = 0U;
 std::size_t pitch_bytes = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 cudaEvent_t ready = nullptr;
 cudaStream_t stream = nullptr;
 bool has_content = false;
};
}  // namespace mmltk::backend::media::live
