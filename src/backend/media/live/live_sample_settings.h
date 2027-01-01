#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include "live_capture_geometry.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::media::live {
/// Select the source of output dimensions for saved Live samples.
enum class LiveSaveSize : std::uint8_t {
  /// Use the target dimensions resolved from the reference dataset.
  MatchDataset,
  /// Preserve the native dimensions of the captured sample or chosen crop.
  Capture,
  /// Use the explicitly configured output dimensions.
  Custom
};
MMLTK_REFLECT_ENUM(LiveSaveSize)

/// Return actual sample dimensions for capture sizing and the resolved configuration otherwise.
[[nodiscard]] constexpr imaging::VisualExtent live_save_target(
    LiveSaveSize size, imaging::VisualExtent configured, imaging::VisualExtent actual) noexcept {
  return size == LiveSaveSize::Capture ? actual : configured;
}
/// Choose how captured pixels fit the sample's output dimensions.
enum class LiveResizePreference : std::uint8_t {
  /// Adopt the resize behavior resolved from the selected dataset.
  MatchDataset,
  /// Preserve image proportions and pad uncovered target pixels.
  Letterbox,
  /// Scale each axis independently to fill the target.
  Stretch
};
MMLTK_REFLECT_ENUM(LiveResizePreference)

/// Describe how sample dimensions and pixel resampling are selected.
struct LiveSaveFormat {
  /// Choose native, dataset-derived or explicit output dimensions.
  LiveSaveSize size = LiveSaveSize::MatchDataset;
  /// Select dataset, aspect-preserving or direct scaling behavior.
  LiveResizePreference resize = LiveResizePreference::MatchDataset;
  /// Specify custom target pixel dimensions, initially the default Live crop size.
  imaging::VisualExtent custom = kDefaultLiveCrop;
  /// Match sizing mode, resize policy and custom dimensions.
  bool operator==(const LiveSaveFormat&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveSaveFormat)

/// Configure the output location, reference dataset and optional learning crop for Live samples.
struct LiveSampleSettings final : LiveSaveFormat {
  /// Name the directory root under which sample segments are written.
  MMLTK_MAX_PATH_BYTES std::string destination = "./live-samples/";
  /// Override the reference dataset path used to resolve dataset-dependent save settings.
  MMLTK_MAX_PATH_BYTES std::string bin_override;
  /// Use zero for stitched output or a one-based native crop number within the analysis limit.
  MMLTK_MAXIMUM(std::uint32_t, ml::runtime::kMaximumAnalysisRegions) std::uint32_t learning_crop {};
  /// Compare inherited formatting and all sample destination choices.
  bool operator==(const LiveSampleSettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveSampleSettings)

/// Borrow the controller's immutable label vocabulary for a native crop size.
struct LiveCropProfile {
  /// Name a nonempty directory component excluding dot entries, slashes and embedded NULs.
  std::string_view key;
  /// Borrow the ordered nonempty class list for category remapping throughout sample use.
  std::span<const std::string> classes;
};

/// Resolve a native pixel extent to a borrowed profile whose storage outlives the sample.
using LiveCropProfileLookup = LiveCropProfile (*)(imaging::VisualExtent);
}  // namespace mmltk::backend::media::live
