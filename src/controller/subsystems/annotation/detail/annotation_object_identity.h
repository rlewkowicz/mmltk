#pragma once
#include <cstdint>
#include <optional>
#include <vector>
#include "src/backend/media/live/live_candidate_facts.h"

namespace mmltk::controller::subsystems::annotation {
struct AnnotationObjectIdentity final {
 std::uint64_t object = 0U;
 std::vector<std::uint64_t> elements{};
 std::optional<backend::media::live::LiveCandidateOrigin> candidate{};  // Absent for manually authored objects.
 bool operator==(const AnnotationObjectIdentity&) const = default;
};
}  // namespace mmltk::controller::subsystems::annotation
