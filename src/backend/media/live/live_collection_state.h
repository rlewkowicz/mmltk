#pragma once
#include "live_frame_id.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace mmltk::backend::media::live {
inline constexpr std::size_t kLiveSampleSlots = 8;
inline constexpr std::size_t kLiveSampleOutstanding = (kLiveSampleSlots + 1) * ml::runtime::kMaximumAnalysisRegions;
enum class LiveCollectionPhase : std::uint8_t { Idle, Preparing, Collecting, Draining, Failed };
enum class LiveSampleDisposition : std::uint8_t { Pending, Published, Failed, Uncertain };
enum class LiveSampleOrigin : std::uint8_t { Automatic, Kept, Reviewed };
struct LiveSampleIdentity final {
 LiveFrameId frame{};
 std::uint64_t model{}, segment{};
 std::uint32_t ordinal{};
 LiveSampleOrigin origin{};
 LiveSampleDisposition disposition{};
 MMLTK_MAX_PATH_BYTES std::string path{};
 std::optional<std::uint16_t> crop{};
 bool operator==(const LiveSampleIdentity&) const = default;
};
struct LiveCollectionState final {
 std::uint64_t revision{};
 LiveCollectionPhase phase{};
 bool pressure{};
 std::uint64_t saved{}, failed{};
 std::uint32_t pending{};
 MMLTK_MAX_PATH_BYTES std::string segment_path{};
 std::optional<LiveSampleIdentity> last{};
 MMLTK_MAX_ITEMS(kLiveSampleOutstanding) std::vector<LiveSampleIdentity> outstanding {};
 MMLTK_MAX_BYTES(512) std::string detail {};
 bool operator==(const LiveCollectionState&) const = default;
};
MMLTK_REFLECT_ENUM(LiveCollectionPhase)
MMLTK_REFLECT_ENUM(LiveSampleDisposition)
MMLTK_REFLECT_ENUM(LiveSampleOrigin)
MMLTK_REFLECT_FIELDS(LiveSampleIdentity)
MMLTK_REFLECT_FIELDS(LiveCollectionState)
}  // namespace mmltk::backend::media::live
