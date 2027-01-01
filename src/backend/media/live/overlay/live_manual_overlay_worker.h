#pragma once
#include "manual_overlay_document.h"
#include "backend/media/live/live_types.h"
#include "backend/media/live/drawing/live_drawing_storage.h"
#include "backend/media/live/gpu/live_slot_state.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include "backend/media/live/gpu/live_device_types.h"
#include "backend/media/live/detail/live_state_signal.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::backend::media::live {
/// Render immutable manual documents into bounded GPU slots for acquisition by the composition
/// owner.
class LiveManualOverlayWorker final {
public:
  /// Borrow the document and allocate positive fixed target and packing capacities, retiring
  /// partial state on failure.
  LiveManualOverlayWorker(ManualOverlayDocument& document, std::uint32_t slots, std::uint32_t width,
                          std::uint32_t height, std::uint32_t maximum_instances,
                          LiveManualOverlayUploadLimits upload_limits,
                          LivePhysicalCudaContext cuda);
  /// Close admission and retire or quarantine all remaining slot resources.
  ~LiveManualOverlayWorker();
  /// Keep the manual rendering slots under a unique execution owner.
  LiveManualOverlayWorker(const LiveManualOverlayWorker&) = delete;
  /// Forbid replacing the owner of outstanding upload callbacks.
  LiveManualOverlayWorker& operator=(const LiveManualOverlayWorker&) = delete;
  /// Enable processing of newly published document generations.
  void start() noexcept;
  /// Stop admitting more rendering work without waiting for device completion.
  void close_admission() noexcept;
  /// Close admission and settle slots in the worker's CUDA scope.
  void stop() noexcept;
  /// Promote completed slots and attempt one changed snapshot, counting a consumed capacity refusal
  /// as progress.
  [[nodiscard]] bool render_pending();

  /// Identify the overlay publication selected by the composition owner.
  struct Revision {
    /// Index the selected slot or use minus one when no overlay is published.
    int slot{-1};
    /// Match the rendered document generation to guard against slot reuse.
    std::uint64_t generation{};
  };

  /// Read the composition owner's selected revision or an empty revision before publication.
  [[nodiscard]] Revision latest() const noexcept {
    return published_.slot < 0 ? Revision{} : published_;
  }

  /// Claim the matching published generation and populate a retained GPU view, returning false on
  /// contention or mismatch.
  [[nodiscard]] bool try_acquire(Revision, OverlayView* output);
  /// Return an acquired slot to publication while running or free it on shutdown, optionally
  /// suppressing the publication wakeup.
  void release(std::uint32_t slot, bool notify = true) noexcept;
  /// Retire an acquired slot permanently after an unsafe read and notify the owner.
  void terminalize(std::uint32_t slot) noexcept;
  /// Install or clear the callback waking composition when slot availability changes.
  void set_ready_listener(std::function<void()> listener);

private:
  /// Distinguish usable staging from a rejected document or an uncertain device submission.
  enum class PrepareResult : std::uint8_t {
    /// The instance payloads are queued and any required brush staging is ready for drawing.
    Ready,
    /// Consume this generation without rendering because validation or staging capacity failed.
    Refused,
    /// Require device settlement before the slot can be reused.
    CudaFailure,
  };

  /// Locate one document instance's payloads in shared per-slot buffers.
  struct PackedInstance final {
    /// Offset into packed dense mask storage in bytes.
    std::size_t mask_offset = 0U;
    /// Index the first unsigned scalar of this instance's offset and length pairs.
    std::size_t run_value_offset = 0U;
    /// Index the first signed coordinate of the polyline in the shared point buffer.
    std::size_t polyline_value_offset = 0U;
    /// Index the first signed coordinate of the independent points after the polyline.
    std::size_t point_value_offset = 0U;
    /// Index the first unsigned endpoint value in the packed skeleton buffer.
    std::size_t edge_value_offset = 0U;
    /// Retain checked source mapping and run counts when rasterization requires projection.
    std::optional<ManualOverlayDeferredMaskProjection> deferred_mask_projection;
  };

  /// Keep one overlay target, staging storage and completion signal together through asynchronous
  /// rendering.
  struct Slot final {
    /// Coordinate exclusive preparation, callback completion, publication and reader ownership.
    std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
    /// Own the pitched RGBA surface, rendering stream and readiness event.
    LiveRgbaTarget target;
    /// Identify which document snapshot produced the current pixels.
    std::uint64_t generation = 0U;
    /// Give this slot a stable position in the worker allocation.
    std::uint32_t index = 0U;
    /// Indicate submission of at least one drawing primitive beyond the surface clear, independent
    /// of visible pixel coverage.
    bool has_content = false;
    /// Stage dense per-pixel mask bytes for this slot.
    LiveDrawingStorage masks;
    /// Stage consecutive mask start and length pairs.
    LiveDrawingStorage runs;
    /// Pack polyline and point coordinates into reusable signed integer storage.
    LiveDrawingStorage points;
    /// Pack pairs of instance-local skeleton point indices.
    LiveDrawingStorage edges;
    /// Stage the circular brush preview outline separately from instance geometry.
    LiveDrawingStorage brush;
    /// Retain a bounded table of offsets for base and interaction instances.
    std::unique_ptr<PackedInstance[]> packed;
    /// Share a callback-safe wakeup signal with the composition owner.
    std::shared_ptr<LiveStateSignal> completed;
  };

  /// Represent a successful slot claim or unavailable rendering capacity.
  struct SlotReservation final {
    /// Borrow the claimed slot exclusively during snapshot preparation.
    Slot* slot = nullptr;

    /// Report whether storage was available for this render.
    [[nodiscard]] inline explicit operator bool() const noexcept { return slot != nullptr; }
  };

  /// Mark the upload complete and signal composition, leaving revision selection to the owner.
  static void CUDART_CB RenderComplete(void* context) noexcept;
  /// Clear generation and content metadata when a slot no longer exposes a product.
  static void ScrubProduct(Slot& slot) noexcept;
  /// Invalidate any matching selection before publishing the slot's new state.
  void publish_slot(Slot& slot, SlotState published) noexcept;
  /// Try to claim reusable overlay storage without waiting for readers.
  [[nodiscard]] SlotReservation reserve() noexcept;
  /// Prepare settled pinned and device capacity in bytes, reporting allocation refusal or CUDA
  /// failure.
  bool ensure_upload(LiveDrawingStorage& storage, std::size_t bytes, LiveCudaCommandScope& scope);
  /// Validate dimensions, payload limits and indices before packing and enqueueing uploads,
  /// returning the combined instance count.
  [[nodiscard]] PrepareResult prepare_uploads(const ManualOverlayDocumentSnapshot& snapshot,
                                              Slot& slot, std::size_t* instance_count);
  /// Clear the full RGBA target and queue masks plus applicable native geometry on the reserved
  /// stream.
  [[nodiscard]] bool render_snapshot(const ManualOverlayDocumentSnapshot& snapshot, Slot& slot,
                                     std::size_t instance_count);
  /// Reset publication and consumed history while retiring each slot under the supplied CUDA scope.
  void settle_slots(LiveCudaCommandScope&) noexcept;
  /// Detach callbacks and release proven resources, quarantining the slot array if settlement or
  /// cleanup fails.
  void destroy() noexcept;
  /// Borrow the document whose changing snapshots drive rendering.
  ManualOverlayDocument& document_;
  /// Use the run's physical CUDA authority for submissions and failure reporting.
  LivePhysicalCudaContext cuda_{};
  /// Reserve terminal custody before any asynchronous slot work begins.
  gpu::ReservedCudaRetirement retirement_;
  /// Share slot lifetime with acquired overlay views and unresolved device work.
  std::shared_ptr<Slot[]> slots_;
  /// Bound concurrent rendering and acquired overlay storage.
  std::uint32_t slot_count_ = 0U;
  /// Limit accepted snapshot width to this many pixel columns.
  std::uint32_t width_ = 0U;
  /// Limit accepted snapshot height to this many pixel rows.
  std::uint32_t height_ = 0U;
  /// Bound the combined count of document and interaction instances including disabled entries.
  std::uint32_t maximum_instances_ = 0U;
  /// Fix per-slot upload budgets before any document is processed.
  const LiveManualOverlayUploadLimits upload_limits_{};
  /// Track the composition owner's selected revision independently of CUDA callbacks.
  Revision published_;
  /// Gate rendering and republication across start and shutdown.
  std::atomic<bool> running_{false};
  /// Avoid retrying an already processed or refused document generation.
  std::uint64_t consumed_generation_ = 0U;
  /// Keep the completion and availability wakeup alive across slot callbacks.
  std::shared_ptr<LiveStateSignal> ready_ = std::make_shared<LiveStateSignal>();
};
}  // namespace mmltk::backend::media::live
