#pragma once
#include <cstdint>
#include <string>
#include "live_capture_geometry.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::media::live {
enum class LiveSaveSize : std::uint8_t { MatchDataset, Capture, Custom };
MMLTK_REFLECT_ENUM(LiveSaveSize)
enum class LiveResizePreference : std::uint8_t { MatchDataset, Letterbox, Stretch };
MMLTK_REFLECT_ENUM(LiveResizePreference)
struct LiveSaveFormat {
 LiveSaveSize size = LiveSaveSize::MatchDataset;
 LiveResizePreference resize = LiveResizePreference::MatchDataset;
 imaging::VisualExtent custom = kDefaultLiveCrop;
 bool operator==(const LiveSaveFormat&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveSaveFormat)
struct LiveSampleSettings final : LiveSaveFormat {
 MMLTK_MAX_PATH_BYTES std::string destination = "./live-samples/";
 MMLTK_MAX_PATH_BYTES std::string bin_override;
 bool operator==(const LiveSampleSettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveSampleSettings)
}  // namespace mmltk::backend::media::live
