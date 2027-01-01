#pragma once
#include "backend/media/capture/capture_types.h"
#include "ingress/live_capture.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/image/image_types.h"
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include "live_frame_id.h"

namespace mmltk::backend::media::live {
class LiveAnalysisProduct;
/// Use 64 segments for the manual brush outline.
inline constexpr std::size_t kManualOverlayBrushSegments = 64U;
/// Reserve a pair of coordinate values per brush outline segment.
inline constexpr std::size_t kManualOverlayBrushValueCount = kManualOverlayBrushSegments * 2U;

/// Bound per-slot manual overlay uploads in bytes or typed scalar counts.
struct LiveManualOverlayUploadLimits final {
  /// Limit uploaded binary mask data in bytes.
  std::size_t mask_bytes = 2'073'600U;
  /// Limit the number of unsigned 32-bit values available for mask runs.
  std::size_t run_values = 1'048'576U;
  /// Limit signed integer values for point coordinates.
  std::size_t point_values = 131'072U;
  /// Limit unsigned 32-bit values for edge indices.
  std::size_t edge_values = 131'072U;
  /// Reserve at least enough integer coordinates for one complete brush outline.
  std::size_t brush_values = kManualOverlayBrushValueCount;
  /// Require nonzero capacities, a full brush and representable byte sizes for every typed buffer.
  [[nodiscard]] bool valid() const noexcept;
};

/// Identify a particular completed output together with its physical slot and readiness event.
struct PhysicalFrameRevision final {
  /// Distinguish repeated output publications even when the captured frame is unchanged.
  std::uint64_t revision = 0U;
  /// Associate output pixels with their original capture session and sequence.
  LiveFrameId frame{};
  /// Index the compositor slot whose publication must still match this revision.
  std::uint32_t slot = 0U;
  /// Borrow the nonzero CUDA event handle ordering readers after output production.
  std::uintptr_t ready_event = 0U;
  /// Compare publication number, source identity, slot and readiness event together.
  bool operator==(const PhysicalFrameRevision&) const noexcept = default;

  /// Require a nonzero publication and readiness handle plus a valid frame identity.
  [[nodiscard]] bool valid() const noexcept {
    return revision != 0U && frame.valid() && ready_event != 0U;
  }
};

/// Describe clean and semantic device planes borrowed through a compositor output lease.
struct LiveOutputFrame final {
  /// Address the clean frame pixels retained for this output.
  std::uintptr_t clean = 0U;
  /// Stride between clean rows in bytes according to the source binding or four-byte image layout.
  std::size_t clean_pitch_bytes = 0U;
  /// Address the separate four-channel semantic overlay in device memory.
  std::uintptr_t semantic = 0U;
  /// Stride between overlay rows in bytes, at least four times the image width.
  std::size_t semantic_pitch_bytes = 0U;
  /// Allow a reader to skip overlay composition when the semantic layer contributes no pixels.
  bool semantic_transparent = false;
  /// Give the shared plane width in positive pixel columns.
  std::uint32_t width = 0U;
  /// Give the shared plane height in positive pixel rows.
  std::uint32_t height = 0U;
  /// Order downstream reads using the event matching this output revision.
  std::uintptr_t ready_event = 0U;
  /// Carry the capture extent, sample rectangle and crop mapping paired with these pixels.
  LiveFrameGeometry capture{};
  /// Correlate this output with its physical source ordinal and arrival clocks.
  mmltk::backend::media::capture::SourceArrival arrival{};
  /// Preserve the optional source production time in nanoseconds.
  std::uint64_t produced_ns{};
  /// Distinguish analyzed outputs by the generation of the contributing model.
  std::uint64_t model_generation{};
  /// Retain overlay choices used to render this publication.
  LiveDisplaySettings display{};
  /// Borrow a ready analysis product matching the lease's frame until lease completion, absent on
  /// previews.
  const LiveAnalysisProduct* analysis = nullptr;
  /// Describe any retained source view, conversion operations and semantic layer backing these
  /// addresses.
  frameworks::gpu::ImageSourceBinding binding{};
  /// Identify a nonpreview direct desktop or USB VRAM capture eligible for transport qualification.
  bool physical_capture{};
  /// Describe any source-frame delay introduced for annotation pacing.
  LivePacing pacing{};
  /// Accept absent analysis or a ready nonpreview product belonging to the requested frame.
  [[nodiscard]] bool matches_analysis(LiveFrameId) const noexcept;

  /// Check distinct plane addresses, dimensions, event, row widths and consistency with any typed
  /// source binding.
  [[nodiscard]] bool valid() const noexcept {
    if (!clean || !semantic || clean == semantic || !width || !height || !ready_event ||
        semantic_pitch_bytes < std::size_t{width} * 4U)
      return false;
    if (!binding.typed())
      return !binding.layer && !binding.semantic.data && !binding.view.bytes && !binding.convert &&
             !binding.compose && clean_pitch_bytes >= std::size_t{width} * 4U;
    frameworks::gpu::ImagePlaneView plane{};
    return binding.valid(&plane) && binding.layer && binding.semantic.data == semantic &&
           binding.semantic.descriptor.pitch_bytes == semantic_pitch_bytes && plane.data == clean &&
           plane.allocation.identity && binding.semantic.allocation.identity &&
           plane.descriptor.kind == frameworks::gpu::ImagePlaneKind::Clean &&
           plane.descriptor.pitch_bytes == clean_pitch_bytes && plane.descriptor.width == width &&
           plane.descriptor.height == height;
  }
};

/// Request asynchronous delivery of one retained clean frame to caller-owned storage.
struct LiveRawFrameReadback final {
  /// Select the exact captured frame from acquired output or raw history.
  LiveFrameId frame{};
  /// Keep writable space for three packed BGR bytes per pixel alive through callback delivery.
  std::span<std::uint8_t> destination{};
  /// Retain this nonnull borrowed recipient until the accepted request completes.
  void* context = nullptr;
  /// Report the requested identity, byte count and success, with zero bytes on failure.
  void (*complete)(void*, LiveFrameId, std::size_t, bool) noexcept = nullptr;

  /// Require a valid frame, nonempty destination and complete callback pair before queueing.
  [[nodiscard]] bool valid() const noexcept {
    return frame.valid() && !destination.empty() && context != nullptr && complete != nullptr;
  }
};

/// Own one compositor read until explicit completion or abandonment, transferring responsibility
/// only by move.
class LiveCompositeOutputLease final {
public:
  /// Notify the issuing owner that all reads of the specified revision have finished safely.
  using CompleteCallback = void (*)(void*, PhysicalFrameRevision) noexcept;
  /// Notify the owner when completion cannot be proved, closing compositor admission.
  using AbandonCallback = void (*)(void*, PhysicalFrameRevision) noexcept;
  /// Create an empty destination suitable for output acquisition.
  LiveCompositeOutputLease() noexcept = default;
  /// Abandon any remaining revision if the reader did not explicitly complete it.
  ~LiveCompositeOutputLease() noexcept;
  /// Prevent two readers from claiming the same return obligation.
  LiveCompositeOutputLease(const LiveCompositeOutputLease&) = delete;
  /// Forbid duplicating an acquisition by copy assignment.
  LiveCompositeOutputLease& operator=(const LiveCompositeOutputLease&) = delete;
  /// Transfer callbacks, borrowed planes and revision identity while emptying the source.
  LiveCompositeOutputLease(LiveCompositeOutputLease&& other) noexcept;
  /// Abandon an existing read before taking ownership from another lease.
  LiveCompositeOutputLease& operator=(LiveCompositeOutputLease&& other) noexcept;
  /// Return an empty lease on invalid plane or revision data, mismatched events or incompatible
  /// analysis, leaving owner and callback validity to the caller.
  [[nodiscard]] static LiveCompositeOutputLease Create(
      void* owner, CompleteCallback complete, AbandonCallback abandon, LiveOutputFrame view,
      PhysicalFrameRevision frame_revision) noexcept;

  /// Require an owner, both return callbacks and valid view and revision descriptors.
  [[nodiscard]] explicit operator bool() const noexcept {
    return owner_ != nullptr && complete_ != nullptr && abandon_ != nullptr && view_.valid() &&
           frame_revision_.valid();
  }

  /// Borrow the output descriptors only for the active lifetime of this lease.
  [[nodiscard]] const LiveOutputFrame& view() const noexcept { return view_; }

  /// Copy the physical identity used when returning this acquisition.
  [[nodiscard]] PhysicalFrameRevision frame_revision() const noexcept { return frame_revision_; }

  /// Consume the lease after reads settle, notifying its owner and clearing the borrowed view.
  void Complete() && noexcept;

private:
  /// Pair checked view and revision descriptors with a borrowed owner and its return functions.
  LiveCompositeOutputLease(void* owner, CompleteCallback complete, AbandonCallback abandon,
                           LiveOutputFrame view, PhysicalFrameRevision frame_revision) noexcept;
  /// Signal an unconfirmed read when possible and discard the local descriptors.
  void Abandon() noexcept;
  /// Release retained view state and disarm both callbacks without notifying the owner.
  void Clear() noexcept;
  /// Borrow the processing owner responsible for this acquisition's return.
  void* owner_ = nullptr;
  /// Route successful physical completion to the issuing compositor.
  CompleteCallback complete_ = nullptr;
  /// Route unproved completion to the compositor's failure path.
  AbandonCallback abandon_ = nullptr;
  /// Retain the output binding and borrowed addresses until return.
  LiveOutputFrame view_{};
  /// Preserve the exact acquisition identity through moves and callback delivery.
  PhysicalFrameRevision frame_revision_{};
};

/// Try to populate an empty lease for one requested physical publication.
using LiveOutputAcquire = bool (*)(void*, PhysicalFrameRevision, LiveCompositeOutputLease*);
/// Invoke acquisition only with a source, valid revision, callback and unoccupied output
/// destination.
[[nodiscard]] bool try_acquire_live_output(void* source, PhysicalFrameRevision, LiveOutputAcquire,
                                           LiveCompositeOutputLease*);

/// Wait for a strictly newer physical publication using revision notifications and cancellation.
class LiveRevisionWait final {
public:
  /// Read the latest optional physical revision under the wait lock without throwing.
  using Snapshot = std::optional<PhysicalFrameRevision> (*)(void*) noexcept;
  /// Clear failure, notification history and the accepted revision before a new run.
  void Reset() noexcept;
  /// Wake one waiter and fail if advancing the notification counter would overflow.
  void RevisionReady() noexcept;
  /// Latch failure and wake every blocked reader.
  void Fail() noexcept;
  /// Read the latched failure state under synchronization.
  [[nodiscard]] bool failed() const noexcept;
  /// Check immediately and after at most one notification, returning empty on cancellation, failure
  /// or no newer valid revision.
  [[nodiscard]] std::optional<PhysicalFrameRevision> Wait(std::stop_token, void* source, Snapshot);

private:
  /// Block further revision delivery after explicit failure or counter exhaustion.
  bool failed_ = false;
  /// Distinguish new wakeups from those already checked independently of publication numbers.
  std::uint64_t notification_generation_ = 0U;
  /// Suppress observations at or below the last returned revision number.
  std::uint64_t last_revision_ = 0U;
  /// Serialize snapshot selection, failure and wakeup generation changes.
  mutable std::mutex mutex_;
  /// Wake blocked readers on revision changes, failure or requested stop.
  std::condition_variable_any ready_;
};
}  // namespace mmltk::backend::media::live
