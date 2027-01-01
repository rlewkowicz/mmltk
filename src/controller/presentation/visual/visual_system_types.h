#pragma once
#include <cstdint>
#include <optional>
#include "mmltk/frameworks/reflection/member_relation.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/imaging/visual_geometry.h"
#include "controller/contracts/visual_source.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::frameworks::gpu {
class BorrowedImageProductReadView;
}

namespace mmltk::controller {
/// Shared imaging dimensions measured in pixels.
using backend::imaging::VisualExtent;
/// Shared pixel rectangle locating content within an image.
using backend::imaging::VisualRegion;

/// Identifies producer pixels and records their sampling geometry.
struct VisualFrame final {
  /// Producer kind and instance owning the frame.
  PresentationSourceIdentity source{};
  /// Dimensions of the published pixel canvas.
  VisualExtent extent{};
  /// Nonzero product version shared by all image planes.
  std::uint64_t revision = 0U;
  /// Pixel rectangle occupied by source content within the canvas.
  VisualRegion content{};
  /// Independent clean-plane version or zero to use the product revision.
  std::uint64_t clean_revision = 0U;
  /// Original pixel dimensions before resizing when known.
  VisualExtent source_extent{};
  /// Resize policy recorded at compilation when known, since even a rounded letterbox can fill the
  /// canvas.
  std::optional<mmltk::backend::imaging::resample::ImageResizeMode> resize_mode{};
  /// Compare producer, revisions and all geometry provenance.
  bool operator==(const VisualFrame&) const = default;

  /// Require a source, positive dimensions and nonzero revision.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return source.valid() && extent.valid() && revision != 0U;
  }
};

/// Wake readers after installation or withdrawal so they can observe the producer’s own state.
struct VisualSourceChanged final {};

/// Producer snapshot linking an output to any upstream input and withdrawal cutoff.
struct VisualSourceObservation final {
  /// Output observed when the snapshot was taken.
  VisualFrame frame{};
  /// Nonzero version of the source snapshot containing this frame.
  std::uint64_t snapshot_revision = 0U;
  /// Inclusive source product revision invalidated by completed unload.
  std::uint64_t withdrawn_through = 0U;
  /// Upstream frame retained by a derived product.
  VisualFrame input{};

  /// Match an output or input with a nonzero revision at or below the specified source cutoff.
  [[nodiscard]] bool affected_by(PresentationSourceIdentity source,
                                 std::uint64_t through) const noexcept {
    const auto retired = [&](const VisualFrame& product) {
      return product.source == source && product.revision != 0U && product.revision <= through;
    };
    return retired(frame) || retired(input);
  }

  /// Compare output, snapshot version, withdrawal and dependency facts.
  bool operator==(const VisualSourceObservation&) const = default;

  /// Require an identified frame and nonzero snapshot version.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return frame.valid() && snapshot_revision != 0U;
  }
};

/// Cache identity of clean pixels independent of overlay-only changes.
struct VisualCleanContentIdentity final {
  /// Producer owning the clean image.
  PresentationSourceIdentity source{};
  /// Pixel canvas dimensions included in the cache key.
  VisualExtent extent{};
  /// Content placement included in the cache key.
  VisualRegion content{};
  /// Clean version with product revision as fallback.
  std::uint64_t revision = 0U;
  /// Match producer, geometry and effective clean version.
  bool operator==(const VisualCleanContentIdentity&) const = default;
};

/// Require a valid one- or two-plane borrow matching frame dimensions and revision on every plane.
[[nodiscard]] bool visual_product_matches_frame(
    const VisualFrame&, const mmltk::frameworks::gpu::BorrowedImageProductReadView&) noexcept;
/// Retain the supplied product only when every plane matches, otherwise release it and return
/// empty.
[[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView borrow_matching_visual_product(
    const VisualFrame&, mmltk::frameworks::gpu::BorrowedImageProductReadView);

/// Build a frame from source, pixel dimensions and product revision without guessing resize
/// provenance.
[[nodiscard]] constexpr VisualFrame visual_frame(const PresentationSourceIdentity source,
                                                 const VisualExtent extent,
                                                 const std::uint64_t revision) noexcept {
  return {
    .source = source,
    .extent = extent,
    .revision = revision,
  };
}
MMLTK_REFLECT_FIELDS(VisualFrame)
MMLTK_REFLECT_FIELDS(VisualSourceObservation)
MMLTK_REFLECT_FIELDS(VisualCleanContentIdentity)

/// Project producer and geometry fields into the clean-content cache key.
struct VisualCleanContentRelation final
    : mmltk::frameworks::reflection::StaticMemberRelation<
          VisualFrame, VisualCleanContentIdentity, 4U,
          mmltk::frameworks::reflection::MemberRelationEntry<&VisualFrame::source,
                                                             &VisualCleanContentIdentity::source>,
          mmltk::frameworks::reflection::MemberRelationEntry<&VisualFrame::extent,
                                                             &VisualCleanContentIdentity::extent>,
          mmltk::frameworks::reflection::MemberRelationEntry<&VisualFrame::content,
                                                             &VisualCleanContentIdentity::content>,
          mmltk::frameworks::reflection::MemberRelationEntry<
              &VisualFrame::clean_revision, &VisualCleanContentIdentity::revision>> {
  /// Read the full product revision when no clean version is specified.
  static constexpr auto zero_fallback_source = &VisualFrame::revision;
  /// Member receiving the fallback product version.
  static constexpr auto zero_fallback_destination = &VisualCleanContentIdentity::revision;
};

static_assert(VisualCleanContentRelation::valid());

/// Return the reflected clean key with zero clean revision replaced by the frame revision.
[[nodiscard]] constexpr VisualCleanContentIdentity visual_clean_content_identity(
    const VisualFrame& frame) {
  VisualCleanContentIdentity identity;
  VisualCleanContentRelation::Project(frame, identity);
  if (identity.*VisualCleanContentRelation::zero_fallback_destination == 0U)
    identity.*VisualCleanContentRelation::zero_fallback_destination =
        frame.*VisualCleanContentRelation::zero_fallback_source;
  return identity;
}
}  // namespace mmltk::controller
