#pragma once
#include <cstdint>
#include <string>
#include "live_capture_geometry.h"
#include "live_frame_id.h"
#include <optional>
#include <vector>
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
inline constexpr std::size_t kLiveSampleSlots = 8;
enum class LiveCollectionPhase : std::uint8_t { Idle, Preparing, Collecting, Draining, Failed };
enum class LiveSampleDisposition : std::uint8_t { Pending, Published, Failed, Uncertain };
enum class LiveSampleOrigin : std::uint8_t { Automatic, Kept, Reviewed };
struct LiveSampleIdentity final {
 LiveFrameId frame{};
 std::uint64_t model{},segment{};
 std::uint32_t ordinal{};
 LiveSampleOrigin origin{};
 LiveSampleDisposition disposition{};
 MMLTK_MAX_PATH_BYTES std::string path{};
 bool operator==(const LiveSampleIdentity&) const = default;
};
struct LiveCollectionState final {
 std::uint64_t revision{};
 LiveCollectionPhase phase{};
 bool pressure{};
 std::uint64_t saved{},failed{};
 std::uint32_t pending{};
 MMLTK_MAX_PATH_BYTES std::string segment_path{};
 std::optional<LiveSampleIdentity> last{};
 MMLTK_MAX_ITEMS(kLiveSampleSlots+1) std::vector<LiveSampleIdentity> outstanding{};
 MMLTK_MAX_BYTES(512) std::string detail{};
 bool operator==(const LiveCollectionState&) const = default;
};
MMLTK_REFLECT_ENUM(LiveCollectionPhase)
MMLTK_REFLECT_ENUM(LiveSampleDisposition)
MMLTK_REFLECT_ENUM(LiveSampleOrigin)
MMLTK_REFLECT_FIELDS(LiveSampleIdentity)
MMLTK_REFLECT_FIELDS(LiveCollectionState)
}  // namespace mmltk::backend::media::live
