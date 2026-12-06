#pragma once
#include <cstdint>
#include "src/backend/imaging/visual_geometry.h"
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
}  // namespace mmltk::backend::media::live
