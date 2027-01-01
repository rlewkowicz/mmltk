#pragma once
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "keypoint_visibility.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::data::catalog {
/// Addresses a joint within one class's ordered schema.
using JointIndex = std::uint16_t;
/// Bounds each class to 256 named joints.
inline constexpr std::size_t kKeypointsPerClassCapacity = 256U;
/// Allows up to 512 skeleton connections per class.
inline constexpr std::size_t kSkeletonEdgeCapacity = 512U;
/// Uses the reflected name byte limit for each joint label.
inline constexpr std::size_t kKeypointNameCapacity =
    mmltk::frameworks::reflection::kMaximumNameBytes;

/// Connects two distinct joint positions in a class skeleton.
struct SkeletonEdge final {
  /// Identifies one endpoint in the owning class's joint order.
  JointIndex first = 0U;
  /// Identifies the other endpoint of this undirected connection.
  JointIndex second = 0U;
  /// Compare stored endpoint pairs in order without normalizing their direction.
  auto operator<=>(const SkeletonEdge&) const = default;
};
MMLTK_REFLECT_FIELDS(SkeletonEdge)

/// Defines joint order, connectivity, mirroring and evaluation scales for one class.
struct ClassKeypointSchema final {
  /// Assigns a unique nonempty label to each joint index.
  MMLTK_MAX_ITEMS(kKeypointsPerClassCapacity)
  MMLTK_MAX_BYTES(kKeypointNameCapacity) std::vector<std::string> names {};
  /// Lists bounded undirected connections without duplicates or self-loops.
  MMLTK_MAX_ITEMS(kSkeletonEdgeCapacity) std::vector<SkeletonEdge> skeleton {};
  /// Maps each joint to its mirror partner and must invert itself.
  MMLTK_MAX_ITEMS(kKeypointsPerClassCapacity) std::vector<JointIndex> horizontal_flip {};
  /// Gives each joint a positive finite scale for object keypoint similarity.
  MMLTK_MAX_ITEMS(kKeypointsPerClassCapacity) std::vector<double> oks_sigmas {};
  /// Compare all ordered joint metadata including flip partners and evaluation scales.
  auto operator<=>(const ClassKeypointSchema&) const = default;
};
MMLTK_REFLECT_FIELDS(ClassKeypointSchema)

/// Stores a finite point and its annotation visibility state.
struct KeypointAnnotation final {
  /// Records the joint's finite horizontal coordinate.
  MMLTK_FINITE float x = 0.0F;
  /// Records the joint's finite vertical coordinate.
  MMLTK_FINITE float y = 0.0F;
  /// Distinguishes missing, occluded and visible joint annotations.
  KeypointVisibility visibility = KeypointVisibility::Unannotated;
  /// Require both stored coordinates and the visibility tag to agree.
  bool operator==(const KeypointAnnotation&) const = default;
};
MMLTK_REFLECT_FIELDS(KeypointAnnotation)

/// Check coordinate finiteness and membership in the reflected visibility enumeration.
template <std::floating_point Coordinate>
[[nodiscard]] constexpr bool valid_keypoint(Coordinate x, Coordinate y,
                                            KeypointVisibility visibility) noexcept {
  return std::isfinite(x) && std::isfinite(y) &&
         mmltk::frameworks::reflection::enum_contains(visibility);
}

/// Validate names, counts, undirected edges, mirror pairing and positive sigmas before catalog
/// admission.
void validate_keypoint_schema(const ClassKeypointSchema& schema);
/// Require the expected joint count and finite coordinates with recognized visibility throughout.
void validate_keypoint_annotations(std::span<const KeypointAnnotation> joints,
                                   std::size_t expected_count);
/// Require an index within the admitted bounded joint count before narrowing it.
[[nodiscard]] JointIndex checked_joint_index(std::size_t index, std::size_t count);
/// Compute the total joint payload count and reject unsupported or overflowing byte extents.
[[nodiscard]] std::uint32_t checked_keypoint_payload_count(std::size_t instances,
                                                           std::size_t joints_per_instance);
/// Map source indices to destination indices for identical joint sets with matching sigma, flip and
/// skeleton meaning.
[[nodiscard]] std::vector<JointIndex> keypoint_permutation(const ClassKeypointSchema& source,
                                                           const ClassKeypointSchema& destination);
/// Pair shared names in destination order and require matching sigmas, named flip partners and
/// edges among shared joints.
[[nodiscard]] std::vector<std::pair<JointIndex, JointIndex>> shared_keypoint_correspondence(
    const ClassKeypointSchema& source, const ClassKeypointSchema& destination);
/// Reorder a validated schema through a bijective index map while translating connectivity and flip
/// partners.
[[nodiscard]] ClassKeypointSchema permute_keypoint_schema(
    const ClassKeypointSchema& source, std::span<const JointIndex> source_to_destination);
/// Return the standard person joint order and associated COCO evaluation and mirroring metadata.
[[nodiscard]] ClassKeypointSchema coco_person_keypoint_schema();
}  // namespace mmltk::backend::data::catalog
