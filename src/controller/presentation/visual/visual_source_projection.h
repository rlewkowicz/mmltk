#pragma once
#include <concepts>
#include <cstdint>
#include <mutex>
#include <optional>
#include <type_traits>
#include "mmltk/frameworks/reflection/member_relation.h"
#include "visual_system_types.h"
#include "frameworks/reflection/record_projection.h"

namespace mmltk::controller {
/// Minimal reflected image metadata for producers without additional payload.
struct VisualImageMetadata final {
  /// Frame identifying the pixels described by this metadata.
  VisualFrame frame{};
};
MMLTK_REFLECT_FIELDS(VisualImageMetadata)

/// Compile-time relation from a producer snapshot to observation and image metadata.
template <class Snapshot, PresentationSourceKind Kind, auto Frame, auto Revision,
          class Image = VisualImageMetadata>
struct VisualSourceProjection final {
  /// Producer record from which frame and revision are read.
  using snapshot_type = Snapshot;
  /// Payload projected for a matching frame.
  using image_type = Image;

  /// Extract the frame alone or project the declared image record.
  [[nodiscard]] static Image ImageOf(const Snapshot& snapshot) {
    if constexpr (std::same_as<Image, VisualImageMetadata>)
      return {.frame = mmltk::frameworks::reflection::access<const Snapshot, Frame>(snapshot)};
    else
      return mmltk::frameworks::reflection::project_record<Image>(snapshot);
  }

  /// Producer category associated with this projection.
  static constexpr auto kind = Kind;
  /// Default presentation identity using instance one of the declared category.
  static constexpr PresentationSourceIdentity identity{Kind, 1U};
  /// Compile-time accessor selecting the producer’s visual frame.
  static constexpr auto frame = Frame;
  /// Compile-time accessor selecting its snapshot revision.
  static constexpr auto revision = Revision;

  /// Check accessor types, registered source session and reflected relation at compile time.
  [[nodiscard]] static consteval bool valid() {
    /// Reflection utilities for verifying applicability and projected field types.
    using namespace mmltk::frameworks::reflection;
    if constexpr (!accessor_is_applicable<Snapshot, Frame>() ||
                  !accessor_is_applicable<Snapshot, Revision>()) {
      return false;
    } else if constexpr (!std::same_as<accessor_value_t<Snapshot, Frame>, VisualFrame> ||
                         !std::same_as<accessor_value_t<Snapshot, Revision>, std::uint64_t>) {
      return false;
    } else {
      return Kind != PresentationSourceKind::None && presentation_source_session(Kind) != 0U &&
             relation::valid();
    }
  }

  /// Map frame and snapshot revision to their canonical observation fields.
  using relation = mmltk::frameworks::reflection::StaticMemberRelation<
      Snapshot, VisualSourceObservation, 2U,
      mmltk::frameworks::reflection::MemberRelationEntry<Frame, &VisualSourceObservation::frame>,
      mmltk::frameworks::reflection::MemberRelationEntry<
          Revision, &VisualSourceObservation::snapshot_revision>>;

  /// Project a stable snapshot and include its input frame when available.
  [[nodiscard]] static constexpr VisualSourceObservation Observe(const Snapshot& snapshot) {
    static_assert(valid(), "invalid visual snapshot projection");
    VisualSourceObservation result;
    relation::Project(snapshot, result);
    if constexpr (requires {
                    { snapshot.input } -> std::same_as<const VisualFrame&>;
                  })
      result.input = snapshot.input;
    return result;
  }

  /// Project the producer snapshot under the supplied mutex.
  [[nodiscard]] static VisualSourceObservation Observe(std::mutex& mutex,
                                                       const Snapshot& snapshot) {
    std::scoped_lock lock(mutex);
    return Observe(snapshot);
  }

  /// Copy image metadata under lock only if the expected frame still matches.
  [[nodiscard]] static std::optional<Image> ImageSnapshot(std::mutex& mutex,
                                                          const Snapshot& snapshot,
                                                          const VisualFrame& expected) {
    std::scoped_lock lock(mutex);
    if (mmltk::frameworks::reflection::access<const Snapshot, Frame>(snapshot) != expected)
      return std::nullopt;
    return ImageOf(snapshot);
  }
};
}  // namespace mmltk::controller
