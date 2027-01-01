#pragma once
#include "live_frame_id.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mmltk::backend::media::live {
/// Set an eight-slot collection budget, with actual writer capacity reduced according to available
/// CPUs.
inline constexpr std::size_t kLiveSampleSlots = 8;
/// Bound reported outstanding outcomes for ordinary slots and one extra admission across all crop
/// regions.
inline constexpr std::size_t kLiveSampleOutstanding =
    (kLiveSampleSlots + 1) * ml::runtime::kMaximumAnalysisRegions;
/// Expose whether the collector can admit samples or still owes publication outcomes.
enum class LiveCollectionPhase : std::uint8_t {
  /// No active automatic collection or draining work remains.
  Idle,
  /// The destination is being prepared and manual admission may be busy.
  Preparing,
  /// Automatic collection is active for the configured destination.
  Collecting,
  /// Report pending publication work after automatic collection stops or a standalone Keep request
  /// is accepted.
  Draining,
  /// A collection failure stopped automatic admission and exposed diagnostic detail.
  Failed
};
/// Describe the publication status of one assigned sample ordinal.
enum class LiveSampleDisposition : std::uint8_t {
  /// Await a confirmed publication prefix or final failure resolution.
  Pending,
  /// The sample ordinal lies in the directory writer's confirmed prefix.
  Published,
  /// Publication failed outside any reported range of uncertainty.
  Failed,
  /// The writer could not establish whether this ordinal became visible.
  Uncertain
};
/// Identify the action responsible for creating a training sample.
enum class LiveSampleOrigin : std::uint8_t {
  /// Policy selected the sample during active collection.
  Automatic,
  /// An explicit Keep action requested this frame.
  Kept,
  /// An annotation review supplied the label set for this sample.
  Reviewed
};

/// Trace a sample from capture and model through its assigned directory segment and publication
/// result.
struct LiveSampleIdentity final {
  /// Identify the source pixels by Live session and frame sequence.
  LiveFrameId frame{};
  /// Record the model generation used to derive the sample.
  std::uint64_t model{};
  /// Distinguish destination runs when source, configuration or label meaning changes.
  std::uint64_t segment{};
  /// Number assigned samples from one within each segment, reserving zero for refusal before
  /// assignment.
  std::uint32_t ordinal{};
  /// Preserve how the sample entered the training writer.
  LiveSampleOrigin origin{};
  /// Track this ordinal's publication outcome independently of the collector phase.
  LiveSampleDisposition disposition{};
  /// Carry the segment path when known, including applicable uncertain publication outcomes.
  MMLTK_MAX_PATH_BYTES std::string path{};
  /// Identify the selected zero-based crop or leave absent for whole-sample collection.
  std::optional<std::uint16_t> crop{};
  /// Compare the full sample identity including its current outcome and path.
  bool operator==(const LiveSampleIdentity&) const = default;
};

/// Snapshot collection progress with enough detail to reconcile individual sample outcomes.
struct LiveCollectionState final {
  /// Advance on collector changes so consumers can recognize fresh state.
  std::uint64_t revision{};
  /// Report the current admission or drain phase to the workspace.
  LiveCollectionPhase phase{};
  /// Signal that writer capacity is delaying admission.
  bool pressure{};
  /// Count samples confirmed in published segment prefixes.
  std::uint64_t saved{};
  /// Count failed and uncertain outcomes, including automatic attempts rejected before ordinal
  /// assignment.
  std::uint64_t failed{};
  /// Count admitted jobs still awaiting publication reconciliation.
  std::uint32_t pending{};
  /// Expose the most recent confirmed segment's directory when available.
  MMLTK_MAX_PATH_BYTES std::string segment_path{};
  /// Report the latest referenced receipt including reuse of an existing sample.
  std::optional<LiveSampleIdentity> last{};
  /// List retained failures and uncertain outcomes followed by pending sample receipts.
  MMLTK_MAX_ITEMS(kLiveSampleOutstanding) std::vector<LiveSampleIdentity> outstanding {};
  /// Carry up to 512 bytes of collection status or failure text.
  MMLTK_MAX_BYTES(512) std::string detail {};
  /// Compare progress, publication receipts and diagnostic state together.
  bool operator==(const LiveCollectionState&) const = default;
};
MMLTK_REFLECT_ENUM(LiveCollectionPhase)
MMLTK_REFLECT_ENUM(LiveSampleDisposition)
MMLTK_REFLECT_ENUM(LiveSampleOrigin)
MMLTK_REFLECT_FIELDS(LiveSampleIdentity)
MMLTK_REFLECT_FIELDS(LiveCollectionState)
}  // namespace mmltk::backend::media::live
