#pragma once
#include "src/backend/media/live/live_types.h"
#include "src/backend/media/live/live_analysis_product.h"
#include "live_device_types.h"
#include "live_slot_state.h"
#include "live_state_signal.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include "analysis_frame.h"
#include "live_instance_drawing.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "live_manual_overlay_worker.h"
#include "workspace_frame_signal.h"
namespace mmltk::backend::media::live {
class LiveAnalyzerWorker;
struct LiveCompositorTelemetry {
 bool running = false;
 std::uint64_t frames_composited = 0;
 std::uint64_t frames_dropped = 0;
 std::uint64_t front_revision = 0;
};
// CLEANUP-IGNORE: LiveCompositor has distinct physical compositor custody despite a conventional sealed-owner API.
class LiveCompositor final {
public:
 // CLEANUP-IGNORE: Its constructor and lifecycle are independent from manual-overlay worker ownership.
 LiveCompositor(LiveAnalyzerWorker* analyzer, LiveManualOverlayWorker* manual_overlay, LiveCompletedFramePublication& publication, std::uint32_t slot_count, std::uint32_t width,
  // CLEANUP-IGNORE: Physical compositor dimensions and CUDA context are explicit construction facts.
  std::uint32_t height, LivePhysicalCudaContext cuda, std::optional<std::uint32_t> retained_layers = {});
 ~LiveCompositor();
 LiveCompositor(const LiveCompositor&) = delete;
 LiveCompositor& operator=(const LiveCompositor&) = delete;
 void start() noexcept;
 void close_admission() noexcept;
 void stop() noexcept;
 void invalidate_submission() noexcept { submitted_frame_ = {}; }
 [[nodiscard]] bool process(LiveAnalyzedInput, std::size_t* semantic_clear_bytes = nullptr);
 [[nodiscard]] bool drain_completions();
 [[nodiscard]] bool settled() const noexcept;
 [[nodiscard]] bool try_acquire(
  PhysicalFrameRevision revision, LiveCompositeOutputLease* output, void* callback_owner, LiveCompositeOutputLease::CompleteCallback complete, LiveCompositeOutputLease::AbandonCallback abandon);
 [[nodiscard]] DeviceFrameLease acquired_source(PhysicalFrameRevision revision) const { return slots_[revision.slot].input().source(); }
 void complete_output(PhysicalFrameRevision frame_revision) noexcept;
 void abandon_output(PhysicalFrameRevision frame_revision) noexcept;
 void set_revision_listener(std::function<void()> listener);
 void set_completion_listener(std::function<void()> listener);
 [[nodiscard]] std::optional<PhysicalFrameRevision> newest_revision() const noexcept;
 [[nodiscard]] LiveCompositorTelemetry status() const noexcept;

private:
 struct DrawingLayer {
  std::shared_ptr<LiveRetainedCudaStorage> storage;
  std::size_t pitch{};
  std::uint64_t identity{};
 };
 std::vector<DrawingLayer> spare_layers_;
 struct CompositeSlot final {
  std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
  // Capture and semantics share this slot and its completion/output lease.
  CUdeviceptr rgba = 0U;
  std::size_t rgba_pitch = 0U;
  DrawingLayer layer;
  CUdeviceptr overlay = 0U;
  std::size_t overlay_pitch = 0U;
  imaging::VisualExtent transparent_extent{};
  cudaStream_t stream = nullptr;
  cudaEvent_t ready = nullptr;
  LiveAnalysisProduct analysis;
  DeviceFrameMetadata metadata{};
  std::uint64_t revision = 0U;
  std::uint64_t submission{};
  std::uint32_t index = 0U;
  LiveAnalyzedInput pending;
  [[nodiscard]] const LiveAnalyzedInput& input() const noexcept { return analysis.rendering_ ? *analysis.rendering_ : pending; }
  LiveInstanceDrawing drawing;
  OverlayView manual;
  std::atomic<bool> producer_complete{false};
  std::shared_ptr<LiveStateSignal> completed;
 };
 static void CUDART_CB ProducerComplete(void* context) noexcept;
 static void ScrubLogicalProduct(CompositeSlot& slot) noexcept;
 void publish_slot(CompositeSlot& slot, SlotState published) noexcept;
 void finish_output(PhysicalFrameRevision, bool completed) noexcept;
 [[nodiscard]] CompositeSlot* reserve(LiveFrameId) noexcept;
 void complete(CompositeSlot& slot) noexcept;
 void release_manual(CompositeSlot&, bool settled) noexcept;
 void destroy() noexcept;
 std::shared_ptr<const LiveManualLayer> retained_manual_;
 LiveFrameId submitted_frame_{};
 std::uint64_t submitted_model_{}, submitted_manual_{}, submitted_display_{}, submission_{}, published_submission_{};
 LiveAnalyzerWorker* analyzer_ = nullptr;
 LiveManualOverlayWorker* manual_overlay_ = nullptr;
 LiveCompletedFramePublication& publication_;
 LivePhysicalCudaContext cuda_{};
 gpu::TerminalCudaRetirementOwner retirement_{1};
 std::optional<gpu::TerminalCudaRetirementLease> custody_ = retirement_.Reserve();
 std::shared_ptr<CompositeSlot[]> slots_;
 std::uint32_t slot_count_ = 0U;
 std::uint32_t width_ = 0U;
 std::uint32_t height_ = 0U;
 std::atomic<bool> running_{false};
 std::atomic<std::uint64_t> revision_{0U};
 std::atomic<std::uint64_t> frames_{0U};
 std::atomic<std::uint64_t> dropped_{0U};
 LiveStateSignal revision_signal_;
 std::shared_ptr<LiveStateSignal> completion_signal_ = std::make_shared<LiveStateSignal>();
};
}  // namespace mmltk::backend::media::live
