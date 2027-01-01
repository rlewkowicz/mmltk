#pragma once
#include <memory>
#include <mutex>
#include <optional>
#include "controller/subsystems/live/live_image_metadata.h"
#include "backend/media/live/live_display_settings.h"
#include "backend/media/live/live_sample_settings.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::media::live {
class LiveAnalysisProduct;
class LiveTrainingSample;
}  // namespace mmltk::backend::media::live

namespace mmltk::controller {
/// Returns empty for excess candidates or nonfinite decisions, including hidden ones. Inconsistent
/// catalogs, schema counts or decision lengths and label overflow throw.
[[nodiscard]] std::optional<LiveImageMetadata> project_live_metadata(
    const VisualFrame&, const backend::media::live::LiveAnalysisProduct&,
    backend::media::live::LiveDisplaySettings, bool complete_decisions);

/// Reserves an image document identity before its scene and masks are needed.
class LiveDocumentState final {
public:
  /// Binds a fresh document to the supplied Live frame revision.
  explicit LiveDocumentState(const VisualFrame&);

  /// Exposes stable resource facts without materializing the document.
  [[nodiscard]] const VisualDocumentFacts& facts() const noexcept { return facts_; }

  /// Shares the first complete scene and preserves document identity across failed attempts.
  [[nodiscard]] std::shared_ptr<const VisualDocument> Read(
      const VisualFrame&, const backend::media::live::LiveAnalysisProduct&, float confidence);

private:
  /// Holds the reserved document populated on first successful read.
  std::shared_ptr<VisualDocument> document_;
  /// Caches the identity available immediately to image metadata consumers.
  VisualDocumentFacts facts_;
  /// Serializes lazy scene construction across simultaneous readers.
  std::mutex mutex_;
  /// Prevents rebuilding the scene after its mask reader and objects are installed.
  bool complete_{};
};

/// Returns the learning profile matching the pixel dimensions or an empty profile.
[[nodiscard]] backend::media::live::LiveCropProfile learning_crop_profile(VisualExtent);

/// Tracks which training save choices depend on the target dataset.
struct DatasetMatch {
  /// Requests the pixel dimensions established by the dataset.
  bool extent;
  /// Inherits the dataset resize preference when selected.
  bool resize;

  /// Derives both inheritance flags from the requested save format.
  explicit DatasetMatch(const backend::media::live::LiveSaveFormat& format) noexcept
      : extent(format.size == backend::media::live::LiveSaveSize::MatchDataset),
        resize(format.resize == backend::media::live::LiveResizePreference::MatchDataset) {}

  /// Reports whether either setting requires dataset geometry.
  [[nodiscard]] bool any() const noexcept { return extent || resize; }
};

/// Limits save diagnostics to the reflected training source byte budget.
inline constexpr auto kTrainingSaveErrorBytes =
    frameworks::reflection::policy_of_member<&VisualTrainingSource::save_error>().maximum_bytes;
static_assert(kTrainingSaveErrorBytes > 0);
/// Projects a retained sample into editable annotations, rejecting crops beyond 16-bit dimensions.
[[nodiscard]] VisualTrainingDocument refine_document(
    const backend::media::live::LiveTrainingSample&, VisualTrainingSource, DatasetMatch);
}  // namespace mmltk::controller
