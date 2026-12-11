#pragma once
#include "live_display_settings.h"
#include "src/backend/ml/runtime/analysis_catalog.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "live_capture_geometry.h"
#include "src/backend/media/capture/source_rate.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/media/capture/status.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>
namespace mmltk::backend::media::live {
using imaging::VisualExtent;
using imaging::VisualRegion;
enum class LiveModelPhase : std::uint8_t { Disabled, Preparing, Ready, Failed };
struct LivePerformance final {
 std::uint32_t window_size = 15;
 std::uint32_t capture_samples{}, source_samples{}, upload_samples{}, inference_samples{}, total_samples{};
 double capture_ms{}, source_ms{}, upload_ms{}, inference_ms{}, total_ms{};
 double capture_fps{}, detection_fps{};
 std::uint64_t capture_dropped{}, ingress_dropped{}, model_dropped{};
 double producer_fps{}, producer_ms{};
 std::uint32_t producer_samples{};
 bool operator==(const LivePerformance&) const = default;
};
struct LiveModelState {
 LiveModelPhase phase = LiveModelPhase::Disabled;
 std::string error{};
 bool has_masks{}, has_keypoints{};
 std::uint64_t generation{};
 LivePerformance performance{};
 ml::runtime::AnalysisCatalog catalog{};
 bool operator==(const LiveModelState&) const = default;
};
enum class LiveCaptureMode : std::uint8_t { Selecting, Editing, Processing, WaitingForSource, Failed };
struct LiveCrop final {
 LiveGeometryIdentity identity{};
 VisualRegion region{};
 MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<VisualRegion> regions {};
};
struct BeginLiveCrop {};
struct CancelLiveCrop {};
struct UndoLiveCrop {
 LiveGeometryIdentity identity{};
};
using LiveCropCommand = std::variant<BeginLiveCrop, LiveCrop, CancelLiveCrop, UndoLiveCrop>;
struct LiveCaptureFacts final {
 LiveSource source = LiveSource::Screen;
 LiveCaptureMode mode = LiveCaptureMode::Selecting;
 LiveGeometryIdentity identity{};
 VisualExtent source_extent{}, maximum_crop{};
 VisualRegion committed{}, default_crop{};
 std::optional<VisualRegion> previous_crop{};
 capture::SourceCadence cadence{};
 MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<VisualRegion> regions {};
 MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<VisualRegion> default_regions {};
 MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<VisualRegion> previous_regions {};
 std::uint32_t maximum_regions = ml::runtime::kMaximumAnalysisRegions;
 bool operator==(const LiveCaptureFacts&) const = default;
 static LiveCaptureFacts initial(LiveSource);
 [[nodiscard]] capture::Status check(const LiveCropCommand&) const;
};
[[nodiscard]] VisualRegion live_crop_bounds(std::span<const VisualRegion>);
[[nodiscard]] std::vector<LiveCropPlacement> live_crop_placements(std::span<const VisualRegion>, VisualExtent);
struct LiveOutputGeometry final {
 VisualExtent extent{};
 LiveFrameGeometry capture{};
 std::uint64_t model_generation{};
 LiveDisplaySettings display{};
};
MMLTK_REFLECT_ENUM(LiveModelPhase)
MMLTK_REFLECT_FIELDS(LivePerformance)
MMLTK_REFLECT_ENUM(LiveCaptureMode)
MMLTK_REFLECT_FIELDS(LiveCrop)
MMLTK_REFLECT_FIELDS(LiveCaptureFacts)
}  // namespace mmltk::backend::media::live
