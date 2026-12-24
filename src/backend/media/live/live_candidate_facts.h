#pragma once
#include "live_frame_id.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <array>
#include <cstdint>
#include <optional>
namespace mmltk::backend::media::live {
struct LiveDecision final {
 std::uint32_t region{}, candidate{};
 std::int32_t class_reference{};
 float raw{}, evidence{}, adjusted{}, threshold{};
 bool allowed{}, background{}, overlap{}, display{}, training{}, collect{};
 bool evidence_available{};
 bool duplicate{};
 std::uint64_t track_id{};
 std::optional<std::array<float, 4>> display_box{};
 bool operator==(const LiveDecision&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDecision)
// Indices are local to the candidate product of this exact frame.
struct LiveCandidateIndex final {
 std::uint32_t region{}, candidate{};
 bool operator==(const LiveCandidateIndex&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveCandidateIndex)
struct LiveCandidateOrigin final {
 LiveFrameId frame{};
 std::uint64_t model{};
 LiveCandidateIndex index{};
 std::optional<std::uint32_t> authored_layer{};
 bool operator==(const LiveCandidateOrigin&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveCandidateOrigin)
struct LiveTrainingCandidateFacts final {
 LiveDecision decision{};
 std::array<std::uint32_t, 4> region_xywh{};
 std::array<std::optional<float>, 4> proposal_xyxy{};
 // A provider may supply a valid proposal and an unusable visible coordinate.
 // The persisted array retains its four positions, including JSON nulls.
 std::array<std::optional<float>, 4> visible_xyxy{};
 bool operator==(const LiveTrainingCandidateFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveTrainingCandidateFacts)
}  // namespace mmltk::backend::media::live
