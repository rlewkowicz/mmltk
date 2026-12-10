#pragma once
#include <cstdint>
#include <inplace_vector>
#include <vector>
#include "mmltk/frameworks/reflection/member_relation.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::media::live {
enum class LiveSource : std::uint8_t { Screen, VideoDevice };
MMLTK_REFLECT_ENUM(LiveSource)
struct LiveGeometryIdentity final {
 std::uint64_t session{}, generation{};
 bool operator==(const LiveGeometryIdentity&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveGeometryIdentity)
inline constexpr imaging::VisualExtent kDefaultLiveCrop{640, 640};
// Offsets from the centered rectangle, in oriented source pixels.
struct LiveCropPlacement final {
 std::int32_t x{}, y{};
 imaging::VisualExtent extent{432, 432};
 bool operator==(const LiveCropPlacement&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveCropPlacement)
inline const std::vector<LiveCropPlacement> kDefaultLiveCropPlacements{{0, -50}, {-400, 0}, {400, 0}};
struct LiveFrameGeometry final {
 LiveSource source = LiveSource::VideoDevice;
 LiveGeometryIdentity identity{};
 imaging::VisualExtent source_extent{};
 imaging::VisualRegion sampled{};
 bool preview = false;
 // Source-space crop layout paired with these pixels, including retained frames.
 std::inplace_vector<imaging::VisualRegion, ml::runtime::kMaximumAnalysisRegions> crop_regions{};
 bool operator==(const LiveFrameGeometry&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveFrameGeometry)
struct LiveSpatialBinding final {
 LiveSource source = LiveSource::Screen;
 LiveGeometryIdentity geometry{};
 imaging::VisualExtent source_extent{};
 imaging::VisualRegion sampled{};
 [[nodiscard]] bool valid() const noexcept { return sampled.fits_within(source_extent) && (geometry.session != 0) == (geometry.generation != 0); }
 [[nodiscard]] bool matches(const LiveSpatialBinding& current) const noexcept { return geometry.session != 0 && *this == current; }
 bool operator==(const LiveSpatialBinding&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveSpatialBinding)
using LiveSpatialBindingRelation = frameworks::reflection::StaticMemberRelation<LiveFrameGeometry, LiveSpatialBinding, frameworks::reflection::field_declarations<LiveSpatialBinding>().size(),
 frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::source, &LiveSpatialBinding::source>,
 frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::identity, &LiveSpatialBinding::geometry>,
 frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::source_extent, &LiveSpatialBinding::source_extent>,
 frameworks::reflection::MemberRelationEntry<&LiveFrameGeometry::sampled, &LiveSpatialBinding::sampled>>;
static_assert(LiveSpatialBindingRelation::valid());
[[nodiscard]] inline constexpr LiveSpatialBinding spatial_binding(const LiveFrameGeometry& frame) noexcept {
 LiveSpatialBinding binding;
 LiveSpatialBindingRelation::Project(frame, binding);
 return binding;
}
}  // namespace mmltk::backend::media::live
