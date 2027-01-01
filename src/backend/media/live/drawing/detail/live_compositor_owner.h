#pragma once
#include "backend/media/live/live_types.h"
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/gpu/live_device_types.h"
#include "backend/media/live/gpu/live_slot_state.h"
#include "backend/media/live/detail/live_state_signal.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include "backend/media/live/analysis/analysis_frame.h"
#include "live_instance_drawing.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "backend/media/live/overlay/live_manual_overlay_worker.h"
#include "backend/media/live/detail/workspace_frame_signal.h"

namespace mmltk::backend::media::live {
class LiveAnalyzerWorker;

/// Summarizes compositor admission, publication and drop counters.
struct LiveCompositorTelemetry {
  /// Indicates that new drawing submissions are enabled.
  bool running = false;
  /// Counts completed frames admitted to publication.
  std::uint64_t frames_composited = 0;
  /// Counts recorded drops from layer pressure or failed submissions.
  std::uint64_t frames_dropped = 0;
  /// Identifies the latest revision published by this compositor.
  std::uint64_t front_revision = 0;
};

// CLEANUP-IGNORE: LiveCompositor has distinct physical compositor custody despite a conventional sealed-owner API.
/// Coordinates GPU composition, ordered publication and exclusive output leases over fixed slots.
class LiveCompositor final {
public:
  // CLEANUP-IGNORE: Its constructor and lifecycle are independent from manual-overlay worker ownership.
  /// Require positive dimensions and slot count with valid CUDA access, optionally allocating spare
  /// layers for retained sources.
  LiveCompositor(
      LiveAnalyzerWorker* analyzer, LiveManualOverlayWorker* manual_overlay,
      LiveCompletedFramePublication& publication, std::uint32_t slot_count, std::uint32_t width,
      // CLEANUP-IGNORE: Physical compositor dimensions and CUDA context are explicit construction facts.
      std::uint32_t height, LivePhysicalCudaContext cuda,
      std::optional<std::uint32_t> retained_layers = {});
  /// Detach completion notifications and release settled resources or retain unresolved slots in
  /// terminal custody.
  ~LiveCompositor();
  /// Keep live streams and output state under a single compositor owner.
  LiveCompositor(const LiveCompositor&) = delete;
  /// Prevent assignment from replacing slots referenced by callbacks or readers.
  LiveCompositor& operator=(const LiveCompositor&) = delete;
  /// Reset submission ordering and enable drawing for this processing run.
  void start() noexcept;
  /// Stop accepting new submissions without revoking outstanding output leases.
  void close_admission() noexcept;
  /// Synchronize producers and withdraw publication while leaving acquired slots to returning
  /// readers.
  void stop() noexcept;

  /// Permit resubmission of the current frame even when its other revisions match.
  void invalidate_submission() noexcept { submitted_frame_ = {}; }

  /// Queue an eligible changed input, reporting skipped or refused work as false and throwing on
  /// incompatible targets.
  [[nodiscard]] bool process(LiveAnalyzedInput, std::size_t* semantic_clear_bytes = nullptr);
  /// Process producer callbacks and reclaim eligible superseded offers, reporting whether any
  /// progress occurred.
  [[nodiscard]] bool drain_completions();
  /// Check that every slot is free or terminal, including slots whose physical release failed.
  [[nodiscard]] bool settled() const noexcept;
  /// Claim an exact published revision into an empty lease with required completion and abandonment
  /// callbacks.
  [[nodiscard]] bool try_acquire(PhysicalFrameRevision revision, LiveCompositeOutputLease* output,
                                 void* callback_owner,
                                 LiveCompositeOutputLease::CompleteCallback complete,
                                 LiveCompositeOutputLease::AbandonCallback abandon);

  /// Retain the clean source for a valid slot already acquired by the caller.
  [[nodiscard]] DeviceFrameLease acquired_source(PhysicalFrameRevision revision) const {
    return slots_[revision.slot].input().source();
  }

  /// Return an acquired revision after consumer work has physically settled.
  void complete_output(PhysicalFrameRevision frame_revision) noexcept;
  /// Close admission and mark an acquired revision terminal when safe return cannot be proved.
  void abandon_output(PhysicalFrameRevision frame_revision) noexcept;
  /// Replace the callback notified after a newer frame becomes available.
  void set_revision_listener(std::function<void()> listener);
  /// Install a wake callback for producer completion and output returns.
  void set_completion_listener(std::function<void()> listener);
  /// Read the current shared publication without acquiring its slot.
  [[nodiscard]] std::optional<PhysicalFrameRevision> newest_revision() const noexcept;
  /// Snapshot admission, published frame and drop counters and the latest local revision.
  [[nodiscard]] LiveCompositorTelemetry status() const noexcept;

private:
  /// Associates a retained semantic allocation with its pitch and unique identity.
  struct DrawingLayer {
    /// Keeps overlay pixels alive independently of a reusable slot.
    std::shared_ptr<LiveRetainedCudaStorage> storage;
    /// Measures the allocated RGBA row stride in bytes.
    std::size_t pitch{};
    /// Distinguishes layer allocations even when device addresses are reused.
    std::uint64_t identity{};
  };

  /// Offers replacement layers when readers still retain the previous pixels.
  std::vector<DrawingLayer> spare_layers_;

  /// Couples capture and semantic output under one producer completion and consumer lease.
  struct CompositeSlot final {
    /// Coordinates exclusive transitions between producer, publication and reader ownership.
    std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
    /// Owns the producer stream, readiness event and optional converted clean plane. Capture and
    /// semantics share the slot and its completion and output lease.
    LiveRgbaTarget target;
    /// Holds the replaceable allocation for semantic pixels.
    DrawingLayer layer;
    /// Borrows the selected layer's device address for the current submission.
    CUdeviceptr overlay = 0U;
    /// Specifies the semantic plane's row stride in bytes.
    std::size_t overlay_pitch = 0U;
    /// Records the pixel extent known transparent until drawing or an external writer invalidates
    /// it.
    imaging::VisualExtent transparent_extent{};
    /// Retains decisions and candidate values for the exact rendered frame.
    LiveAnalysisProduct analysis;
    /// Captures source identity, geometry and timing for the accepted output.
    DeviceFrameMetadata metadata{};
    /// Stores the globally issued publication number for this slot.
    std::uint64_t revision = 0U;
    /// Orders completion against other submissions in the current run.
    std::uint64_t submission{};
    /// Identifies this slot within the fixed output array.
    std::uint32_t index = 0U;

    /// Combine revision, frame, slot index and readiness event for an exact lease check.
    [[nodiscard]] PhysicalFrameRevision physical_revision() const noexcept {
      return {revision, metadata.frame, index, reinterpret_cast<std::uintptr_t>(target.ready)};
    }

    /// Retains unbound input through preparation and raw-only submissions.
    LiveAnalyzedInput pending;

    /// Borrow the bound analyzed rendering or the pending raw input.
    [[nodiscard]] const LiveAnalyzedInput& input() const noexcept {
      return analysis.rendering_ ? *analysis.rendering_ : pending;
    }

    /// Reuses packed geometry and upload buffers across draws on this slot.
    LiveInstanceDrawing drawing;
    /// Borrows a manual overlay until the producer stream settles.
    OverlayView manual;
    /// Publishes the stream callback's completion to the composing thread.
    std::atomic<bool> producer_complete{false};
    /// Keeps the wake signal alive independently of listener detachment.
    std::shared_ptr<LiveStateSignal> completed;
  };

  /// Mark the slot complete from the stream callback and signal the composing worker.
  static void CUDART_CB ProducerComplete(void* context) noexcept;
  /// Clear frame-specific values and readiness before a settled slot returns to reuse.
  static void ScrubLogicalProduct(CompositeSlot& slot) noexcept;
  /// Release a slot to the requested state while preserving terminal resources.
  void publish_slot(CompositeSlot& slot, SlotState published) noexcept;
  /// Verify the returned revision and release a completed slot or close admission on invalid or
  /// abandoned output.
  void finish_output(PhysicalFrameRevision, bool completed) noexcept;
  /// Reserve a slot with an exclusively writable layer, swapping in a spare or declining when none
  /// is available.
  [[nodiscard]] CompositeSlot* reserve(LiveFrameId) noexcept;
  /// Publish only eligible completions newer than the last accepted submission and reclaim
  /// superseded unclaimed direct offers.
  void complete(CompositeSlot& slot) noexcept;
  /// Return a borrowed manual slot after settlement or prevent its reuse on failure.
  void release_manual(CompositeSlot&, bool settled) noexcept;
  /// Detach callbacks and quarantine original slot storage when device cleanup or consumer
  /// settlement is unproved.
  void destroy() noexcept;
  /// Shares one immutable manual copy per generation across analyzed outputs and held frames.
  std::shared_ptr<const LiveManualLayer> retained_manual_;
  /// Remembers the source identity used for duplicate submission checks.
  LiveFrameId submitted_frame_{};
  /// Distinguishes submissions after a model generation changes.
  std::uint64_t submitted_model_{};
  /// Tracks the manual layer generation of the latest submitted frame.
  std::uint64_t submitted_manual_{};
  /// Tracks the display revision included in the most recent submission.
  std::uint64_t submitted_display_{};
  /// Assigns increasing order to successfully queued producer work.
  std::uint64_t submission_{};
  /// Rejects older submissions completing after a newer accepted frame.
  std::uint64_t published_submission_{};
  /// Optionally borrows the worker validating model generations and display decisions.
  LiveAnalyzerWorker* analyzer_ = nullptr;
  /// Borrows the manual layer producer when the graph supports manual drawing.
  LiveManualOverlayWorker* manual_overlay_ = nullptr;
  /// Borrows the run-wide frame identity shared with output observers.
  LiveCompletedFramePublication& publication_;
  /// Supplies scoped device access and the run's physical failure channel.
  LivePhysicalCudaContext cuda_{};
  /// Reserves terminal custody for slots that cannot be safely destroyed.
  gpu::ReservedCudaRetirement retirement_;
  /// Keeps per-slot callback addresses stable through producer and receiver lifetime.
  std::shared_ptr<CompositeSlot[]> slots_;
  /// Bounds concurrent output storage and valid slot indices.
  std::uint32_t slot_count_ = 0U;
  /// Limits input and drawing width in pixels.
  std::uint32_t width_ = 0U;
  /// Limits input and drawing height in pixels.
  std::uint32_t height_ = 0U;
  /// Gates drawing and publication across start and closure.
  std::atomic<bool> running_{false};
  /// Exposes the most recent local revision to readers and telemetry.
  std::atomic<std::uint64_t> revision_{0U};
  /// Accumulates accepted publications across compositor starts.
  std::atomic<std::uint64_t> frames_{0U};
  /// Accumulates recorded layer exhaustion and submission failures.
  std::atomic<std::uint64_t> dropped_{0U};
  /// Notifies listeners after the publication state becomes visible.
  LiveStateSignal revision_signal_;
  /// Shares callback wakeups with slots that may outlive the active listener.
  std::shared_ptr<LiveStateSignal> completion_signal_ = std::make_shared<LiveStateSignal>();
};
}  // namespace mmltk::backend::media::live
