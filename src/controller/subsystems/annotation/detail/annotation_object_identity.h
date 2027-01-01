#pragma once
#include <cstdint>
#include <optional>
#include <vector>
#include "backend/media/live/live_candidate_facts.h"

namespace mmltk::controller::subsystems::annotation {
/// Tracks stable object and element identities through edits and history traversal.
struct AnnotationObjectIdentity final {
  /// Identifies the object independently of its current scene position.
  std::uint64_t object = 0U;
  /// Preserves individual knot or joint identities across selection and reordering.
  std::vector<std::uint64_t> elements{};
  /// Links an imported training candidate and stays absent for manually authored objects.
  std::optional<backend::media::live::LiveCandidateOrigin>
      candidate{};  // Absent for manually authored objects.
  /// Compares object identity, element identities and candidate provenance together.
  bool operator==(const AnnotationObjectIdentity&) const = default;
};
}  // namespace mmltk::controller::subsystems::annotation
