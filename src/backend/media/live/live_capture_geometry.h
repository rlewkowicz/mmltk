#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <cstdint>
#include <inplace_vector>
#include <vector>
#include <string>
#include "backend/data/catalog/class_catalog.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::media::live {
/// Select the source family that supplies oriented pixels to a Live session.
enum class LiveSource : std::uint8_t {
  /// Acquire desktop pixels using the negotiated screen capture route.
  Screen,
  /// Acquire camera frames from a video capture device.
  VideoDevice,
  /// Receive frames through the connected phone capture session.
  Phone
};
MMLTK_REFLECT_ENUM(LiveSource)

/// Identify a capture mapping across source sessions and within-session geometry changes.
struct LiveGeometryIdentity final {
  /// Scope geometry revisions to the capture session that issued them.
  std::uint64_t session{};
  /// Distinguish successive mappings within the same capture session.
  std::uint64_t generation{};
  /// Require identical session and mapping generation for geometry identity.
  bool operator==(const LiveGeometryIdentity&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveGeometryIdentity)
/// Allow at most ten frames of lag beyond any explicitly paced delay.
inline constexpr std::uint64_t kMaximumLiveFrameLag = 10;
/// Prefer a 640 by 640 pixel region when selecting the default Live crop.
inline constexpr imaging::VisualExtent kDefaultLiveCrop{640, 640};
/// Bound model routing to four independently addressable slots.
inline constexpr std::uint32_t kLiveModelSlots = 4U;
/// Mark model slots referenced by current, prior, retained or rejected crop layouts.
using LiveProtectedSlots = std::array<bool, kLiveModelSlots>;

/// Associate a capture crop with one model and optional class-name restrictions.
struct LiveCropRoute final {
  /// Select a zero-based model index below the Live slot count.
  MMLTK_MAXIMUM(std::uint32_t, kLiveModelSlots - 1) std::uint32_t slot {};
  /// Restrict accepted classes by catalog name, leaving the list empty for unrestricted routing.
  MMLTK_MAX_ITEMS(data::catalog::kClassCatalogCapacity)
  MMLTK_MAX_BYTES(data::catalog::kClassNameCapacity) std::vector<std::string> classes {};

  /// Check slot and catalog bounds and reject empty, oversized or NUL-containing names.
  [[nodiscard]] bool valid() const noexcept {
    if (slot >= kLiveModelSlots || classes.size() > data::catalog::kClassCatalogCapacity)
      return false;
    for (const auto& name : classes)
      if (name.empty() || name.size() > data::catalog::kClassNameCapacity || name.contains('\0'))
        return false;
    return true;
  }

  /// Match model slot and ordered class-name restrictions.
  bool operator==(const LiveCropRoute&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveCropRoute)

/// Accept implicit default routing or exactly one valid route per region.
[[nodiscard]] inline bool valid_crop_routes(std::span<const LiveCropRoute> routes,
                                            std::size_t regions) noexcept {
  return routes.empty() ||
         (routes.size() == regions && std::ranges::all_of(routes, &LiveCropRoute::valid));
}

/// Place a routed rectangle relative to the centered crop in oriented source pixels.
struct LiveCropPlacement final {
  /// Shift the centered rectangle horizontally by this signed pixel count.
  std::int32_t x{};
  /// Shift the centered rectangle vertically by this signed pixel count.
  std::int32_t y{};
  /// Request crop dimensions in pixels, defaulting to a 432 pixel square.
  imaging::VisualExtent extent{432, 432};
  /// Carry model and class selection with this placement across layout changes.
  LiveCropRoute route{};
  /// Compare both the requested rectangle and the model routing.
  bool operator==(const LiveCropPlacement&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveCropPlacement)

/// Retain the capture mapping and crop layout belonging to this frame's pixels.
struct LiveFrameGeometry final {
  /// Identify the input family for interpreting the captured geometry.
  LiveSource source = LiveSource::VideoDevice;
  /// Bind these pixels to the session and geometry generation that produced them.
  LiveGeometryIdentity identity{};
  /// Give the full oriented input width and height in pixels.
  imaging::VisualExtent source_extent{};
  /// Locate the sampled rectangle in original source coordinates.
  imaging::VisualRegion sampled{};
  /// Mark a selection preview that does not carry ordinary analysis output.
  bool preview = false;
  /// Preserve source-space rectangles in analysis order even for retained frames.
  std::inplace_vector<imaging::VisualRegion, ml::runtime::kMaximumAnalysisRegions> crop_regions{};
  /// Compare source, mapping identity, extents, preview state and ordered crop layout.
  bool operator==(const LiveFrameGeometry&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveFrameGeometry)

/// Bind a spatial policy or edit to an exact source coordinate mapping.
struct LiveSpatialBinding final {
  /// Identify the capture family in which these coordinates were authored.
  LiveSource source = LiveSource::Screen;
  /// Carry the originating mapping identity or a pair of zero values for an unbound session.
  LiveGeometryIdentity geometry{};
  /// Bound this mapping by the full oriented input dimensions in pixels.
  imaging::VisualExtent source_extent{};
  /// Set the source-space rectangle used as the origin of local pixel coordinates.
  imaging::VisualRegion sampled{};

  /// Require an in-bounds sample and either both identity components set or both absent.
  [[nodiscard]] bool valid() const noexcept {
    return sampled.fits_within(source_extent) &&
           (geometry.session != 0) == (geometry.generation != 0);
  }

  /// Require a bound session and equality of every spatial field with the current mapping.
  [[nodiscard]] bool matches(const LiveSpatialBinding& current) const noexcept {
    return geometry.session != 0 && *this == current;
  }

  /// Compare all mapping facts including a possibly absent session.
  bool operator==(const LiveSpatialBinding&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveSpatialBinding)
/// Project only spatial policy fields from frame geometry using a checked static member relation.
using LiveSpatialBindingRelation = frameworks::reflection::StaticMemberRelation<
    LiveFrameGeometry, LiveSpatialBinding,
    frameworks::reflection::field_declarations<LiveSpatialBinding>().size(),
    frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::source,
                                                &LiveSpatialBinding::source>,
    frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::identity,
                                                &LiveSpatialBinding::geometry>,
    frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::source_extent,
                                                &LiveSpatialBinding::source_extent>,
    frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::sampled,
                                                &LiveSpatialBinding::sampled>>;
static_assert(LiveSpatialBindingRelation::valid());

/// Extract the mapping relevant to spatial policy independently of preview and analysis layout.
[[nodiscard]] inline constexpr LiveSpatialBinding spatial_binding(
    const LiveFrameGeometry& frame) noexcept {
  LiveSpatialBinding binding;
  LiveSpatialBindingRelation::Project(frame, binding);
  return binding;
}
}  // namespace mmltk::backend::media::live
