#pragma once
#include "src/backend/media/live/manual_overlay_document.h"
#include "src/backend/media/live/live_types.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "live_slot_state.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include "live_device_types.h"
#include "live_state_signal.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
namespace mmltk::backend::media::live {
class LiveManualOverlayWorker final {
public:
 LiveManualOverlayWorker(ManualOverlayDocument& document, std::uint32_t slots, std::uint32_t width, std::uint32_t height, std::uint32_t maximum_instances, LiveManualOverlayUploadLimits upload_limits,
  LivePhysicalCudaContext cuda);
 ~LiveManualOverlayWorker();
 LiveManualOverlayWorker(const LiveManualOverlayWorker&) = delete;
 LiveManualOverlayWorker& operator=(const LiveManualOverlayWorker&) = delete;
 void start() noexcept;
 void close_admission() noexcept;
 void stop() noexcept;
 [[nodiscard]] bool render_pending();
 struct Revision {
  int slot{-1};
  std::uint64_t generation{};
 };
 [[nodiscard]] Revision latest() const noexcept { return published_.slot < 0 ? Revision{} : published_; }
 [[nodiscard]] bool try_acquire(Revision, OverlayView* output);
 void release(std::uint32_t slot, bool notify = true) noexcept;
 void terminalize(std::uint32_t slot) noexcept;
 void set_ready_listener(std::function<void()> listener);

private:
 enum class PrepareResult : std::uint8_t {
  Ready,
  Refused,
  CudaFailure,
 };
 struct UploadStorage final {
  std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> storage;
  gpu::CudaHighWaterAllocation<CUdeviceptr> device;
  std::size_t device_capacity{};
 };
 struct PackedInstance final {
  std::size_t mask_offset = 0U;
  std::size_t run_value_offset = 0U;
  std::size_t polyline_value_offset = 0U;
  std::size_t point_value_offset = 0U;
  std::size_t edge_value_offset = 0U;
  std::optional<ManualOverlayDeferredMaskProjection> deferred_mask_projection;
 };
 struct Slot final {
  std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
  CUdeviceptr rgba = 0U;
  std::size_t pitch = 0U;
  cudaStream_t stream = nullptr;
  cudaEvent_t ready = nullptr;
  std::uint64_t generation = 0U;
  std::uint32_t index = 0U;
  bool has_content = false;
  UploadStorage masks;
  UploadStorage runs;
  UploadStorage points;
  UploadStorage edges;
  UploadStorage brush;
  std::unique_ptr<PackedInstance[]> packed;
  std::shared_ptr<LiveStateSignal> completed;
 };
 struct SlotReservation final {
  Slot* slot = nullptr;
  [[nodiscard]] inline explicit operator bool() const noexcept { return slot != nullptr; }
 };
 static void CUDART_CB RenderComplete(void* context) noexcept;
 static void ScrubProduct(Slot& slot) noexcept;
 void publish_slot(Slot& slot, SlotState published) noexcept;
 [[nodiscard]] SlotReservation reserve() noexcept;
 bool ensure_upload(UploadStorage& storage, std::size_t bytes, LiveCudaCommandScope& scope);
 [[nodiscard]] PrepareResult prepare_uploads(const ManualOverlayDocumentSnapshot& snapshot, Slot& slot, std::size_t* instance_count);
 [[nodiscard]] bool render_snapshot(const ManualOverlayDocumentSnapshot& snapshot, Slot& slot, std::size_t instance_count);
 void settle_slots(LiveCudaCommandScope&) noexcept;
 static void release_upload(UploadStorage&, LiveCudaCommandScope&) noexcept;
 void destroy() noexcept;
 ManualOverlayDocument& document_;
 LivePhysicalCudaContext cuda_{};
 gpu::TerminalCudaRetirementOwner retirement_{1};
 gpu::TerminalCudaRetirementLease custody_ = gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<Slot[]> slots_;
 std::uint32_t slot_count_ = 0U;
 std::uint32_t width_ = 0U;
 std::uint32_t height_ = 0U;
 std::uint32_t maximum_instances_ = 0U;
 const LiveManualOverlayUploadLimits upload_limits_{};
 // Publication and acquisition run on the composition owner. CUDA callbacks
 // only signal a completed slot, never update the selected revision.
 Revision published_;
 std::atomic<bool> running_{false};
 std::uint64_t consumed_generation_ = 0U;
 std::shared_ptr<LiveStateSignal> ready_ = std::make_shared<LiveStateSignal>();
};
}  // namespace mmltk::backend::media::live
