#pragma once
#include "live_frame_id.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <array>
#include <cstdint>
#include <optional>

namespace mmltk::backend::media::live {
/// Record policy outcomes for one proposal while preserving its model identity and score.
struct LiveDecision final {
  /// Locate the originating analysis region within this frame's candidate product.
  std::uint32_t region{};
  /// Locate the proposal within its originating region's result planes.
  std::uint32_t candidate{};
  /// Resolve the candidate's category in the applicable analysis or training catalog.
  std::int32_t class_reference{};
  /// Preserve the model confidence before applying policy.
  float raw{};
  /// Record finite assist evidence when available, using zero for bypassed assistance.
  float evidence{};
  /// Carry the confidence used for admission and ranking, unchanged by mask edits.
  float adjusted{};
  /// Retain the class override or inherited confidence cutoff applied to this proposal.
  float threshold{};
  /// Indicate whether routing and applicable allowed-region rules permit display.
  bool allowed{};
  /// Mark candidates classified as background by region or crop policy.
  bool background{};
  /// Mark an intersection with the compiled background clip when the proposal misses the applicable
  /// background rules, before crop overrides.
  bool overlap{};
  /// Permit drawing this candidate after admission, stitching and display limits.
  bool display{};
  /// Mark eligibility for a positive annotation independently of display limits.
  bool training{};
  /// Flag a qualifying background detection for automatic sample collection.
  bool collect{};
  /// Distinguish known evidence, including a bypassed zero, from a missing reduction.
  bool evidence_available{};
  /// Mark a nonrepresentative proposal suppressed during stitching.
  bool duplicate{};
  /// Carry the user-visible track label when assigned, leaving zero otherwise.
  std::uint64_t track_id{};
  /// Override the displayed pixel corners after refinement, stitching or temporal smoothing.
  std::optional<std::array<float, 4>> display_box{};
  /// Compare complete decision facts including optional presentation geometry.
  bool operator==(const LiveDecision&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDecision)

/// Address a proposal only within the candidate product of this exact frame.
struct LiveCandidateIndex final {
  /// Select the zero-based region within the frame's analysis results.
  std::uint32_t region{};
  /// Select the zero-based proposal within that region.
  std::uint32_t candidate{};
  /// Compare both local indices without establishing frame identity.
  bool operator==(const LiveCandidateIndex&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveCandidateIndex)

/// Trace an annotation to a model candidate or an authored mask in one frame.
struct LiveCandidateOrigin final {
  /// Identify the capture session and sequence that produced the annotation.
  LiveFrameId frame{};
  /// Disambiguate inference generations applied to the same source pixels.
  std::uint64_t model{};
  /// Locate the original proposal when the label comes from model output.
  LiveCandidateIndex index{};
  /// Identify the authoring layer instead of a provider proposal for a created mask.
  std::optional<std::uint32_t> authored_layer{};
  /// Match frame, model and the recorded candidate or layer provenance.
  bool operator==(const LiveCandidateOrigin&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveCandidateOrigin)

/// Persist the decision and original region geometry for a training candidate.
struct LiveTrainingCandidateFacts final {
  /// Use the destination category and omit the display override for profile-local labels.
  LiveDecision decision{};
  /// Record region origin and dimensions in pixels with a zero origin for local profiles.
  std::array<std::uint32_t, 4> region_xywh{};
  /// Preserve four proposal corner positions with nulls for nonfinite coordinates.
  std::array<std::optional<float>, 4> proposal_xyxy{};
  /// Keep all four visible corner positions including JSON nulls even when the proposal is valid.
  std::array<std::optional<float>, 4> visible_xyxy{};
  /// Compare persisted training facts including missing coordinate positions.
  bool operator==(const LiveTrainingCandidateFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveTrainingCandidateFacts)
}  // namespace mmltk::backend::media::live
