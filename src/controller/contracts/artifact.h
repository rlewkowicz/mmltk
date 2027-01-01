#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "backend/data/compiler/dataset_compile_phase.h"
#include "backend/data/compiler/dataset_compile_progress.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include "backend/data/catalog/class_catalog.h"
#include "workflow/workflows.h"

namespace mmltk::controller::contracts {
/// Maximum number of compiled splits described by a single inspection.
inline constexpr std::size_t kArtifactSplitCapacity = 3U;
/// Byte limit for each reported split or published artifact path.
inline constexpr std::size_t kArtifactPathCapacity = 4096U;
/// Byte limit for diagnostic details retained from inspection or compilation.
inline constexpr std::size_t kArtifactErrorCapacity = 4096U;
/// Maximum preset name length in bytes when resolving stored weights.
inline constexpr std::size_t kArtifactPresetCapacity = 256U;
/// Serialized byte budget for the dataset snapshot, including split inspection.
inline constexpr std::size_t kArtifactUiStateByteBudget = 64U * 1024U;
/// Reuse the compiler's byte limit for activity text throughout the UI.
inline constexpr std::size_t kArtifactProgressTextCapacity =
    mmltk::backend::data::kDatasetCompileProgressTextCapacity;

/// Copy the leading bytes that fit the artifact diagnostic budget.
[[nodiscard]] inline std::string bounded_artifact_detail(const std::string_view value) {
  return std::string{value.substr(0U, kArtifactErrorCapacity)};
}

/// Observed dimensions and label catalog of one compiled dataset split.
struct ArtifactSplitFact final {
  /// Nonempty split location reported by the artifact store.
  MMLTK_MAX_BYTES(kArtifactPathCapacity) std::string path;
  /// Number of images represented by this split. Must be positive.
  std::uint32_t image_count = 0U;
  /// Width of each compiled image in pixels.
  std::uint32_t width = 0U;
  /// Height of each compiled image in pixels.
  std::uint32_t height = 0U;
  /// Number of channels stored per pixel.
  std::uint32_t channels = 0U;
  /// Largest instance count reported for a single image in this split.
  std::uint32_t max_instances_per_image = 0U;
  /// Whether the split carries keypoint annotations.
  bool has_keypoints = false;
  /// Class labels in the split's catalog order.
  MMLTK_MAX_ITEMS(mmltk::backend::data::catalog::kClassCatalogCapacity)
  std::vector<mmltk::backend::data::catalog::ClassName> class_names;

  /// Require a bounded path, nonzero geometry and image count, and a nonempty valid catalog.
  [[nodiscard]] bool valid() const noexcept {
    if (path.empty() || path.size() > kArtifactPathCapacity || image_count == 0U || width == 0U ||
        height == 0U || channels == 0U || class_names.empty() ||
        class_names.size() > mmltk::backend::data::catalog::kClassCatalogCapacity)
      return false;
    for (const auto& name : class_names)
      if (!name.valid())
        return false;
    return true;
  }

  /// Compare the path, image statistics and ordered labels.
  bool operator==(const ArtifactSplitFact&) const = default;
};

/// Store inspection retained by Dataset for model selection. Paths used to request inspection stay
/// in the service.
struct ArtifactInspection final {
  /// Whether the observed splits can be used together.
  bool compatible = false;
  /// Compatible split facts in selection order. Empty on incompatibility.
  MMLTK_MAX_ITEMS(kArtifactSplitCapacity) std::vector<ArtifactSplitFact> splits;
  /// Optional explanation when the store cannot supply compatible splits.
  MMLTK_MAX_BYTES(kArtifactErrorCapacity) std::string detail;

  /// Report whether compatible splits are present without an error.
  [[nodiscard]] bool available() const noexcept {
    return compatible && !splits.empty() && detail.empty();
  }

  /// Require bounded valid splits on success and an empty list on incompatibility. Only
  /// incompatible results may carry diagnostic text.
  [[nodiscard]] bool valid() const noexcept {
    if (detail.size() > kArtifactErrorCapacity || splits.size() > kArtifactSplitCapacity)
      return false;
    for (const auto& split : splits)
      if (!split.valid())
        return false;
    return compatible ? !splits.empty() && detail.empty() : splits.empty();
  }

  /// Compare compatibility, all reported splits and the explanation.
  bool operator==(const ArtifactInspection&) const = default;
};

/// Use the dataset compiler's phase vocabulary directly in progress reports.
using ArtifactCompilePhase = mmltk::backend::data::DatasetCompilePhase;

/// Snapshot of one active compiler phase and its concurrent source work.
struct ArtifactProgress final {
  /// Processing stage to which the reported counters apply.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::StageOrStatus}]] ArtifactCompilePhase phase =
      ArtifactCompilePhase::Idle;
  /// Bounded text describing what the compiler is doing now.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::
        ActivityOrDetail}]] MMLTK_MAX_BYTES(kArtifactProgressTextCapacity) std::string activity;
  // CLEANUP-IGNORE: Artifact progress fields carry compile-specific semantics and generated identities.
  /// Units finished within the current stage.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::Completed}]] std::uint64_t completed = 0U;
  /// Expected work in the same units. Zero allows an unknown total.
  [[= reflection::ProgressField{reflection::ProgressFieldSemantic::Total}]] std::uint64_t total =
      0U;
  /// Elapsed compilation time in whole seconds.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::Elapsed}]] std::uint64_t elapsed_seconds = 0U;
  // CLEANUP-IGNORE: Remaining-time projection is specific to dataset compilation progress.
  /// Estimated time to completion in whole seconds.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::Remaining}]] std::uint64_t remaining_seconds = 0U;
  /// Work units processed per second.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::Throughput}]] std::uint64_t throughput_per_second =
      // CLEANUP-IGNORE: Every progress semantic is an independently generated typed field, not an indexed metric
      // table.
      0U;
  /// Estimated final size of the compiled output in bytes.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::ProjectedOutput}]] std::uint64_t projected_output_bytes = 0U;
  /// Number of annotations omitted during compilation.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::Dropped}]] std::uint64_t dropped_instances = 0U;
  /// Number of images set aside for review during compilation.
  [[= reflection::ProgressField{
    reflection::ProgressFieldSemantic::Quarantined}]] std::uint64_t quarantined_images = 0U;
  /// Concurrent work counters retained from the dataset compiler.
  mmltk::backend::data::DatasetCompileTracks tracks{};
  /// Per-source activity and transfer progress for up to five benchmark inputs.
  MMLTK_MAX_ITEMS(5U) std::vector<mmltk::backend::data::BenchmarkSourceProgress> sources {};

  /// Require an active phase, valid tracks and transfers, bounded text and consistent work counts.
  [[nodiscard]] bool valid() const noexcept {
    if (!tracks.valid() || sources.size() > 5U)
      return false;
    for (const auto& source : sources)
      if (source.activity.size() > kArtifactProgressTextCapacity ||
          (source.transfer && !source.transfer->valid()))
        return false;
    const auto phase_value = static_cast<std::uint8_t>(phase);
    return phase_value > static_cast<std::uint8_t>(ArtifactCompilePhase::Idle) &&
           phase_value <= static_cast<std::uint8_t>(ArtifactCompilePhase::Publishing) &&
           activity.size() <= kArtifactProgressTextCapacity && (total == 0U || completed <= total);
  }

  /// Compare stage, estimates, counters and per-source progress.
  bool operator==(const ArtifactProgress&) const = default;
};
/// Compile disposition shown while awaiting cancellation or after the request settles.
enum class ArtifactTerminalOutcome : std::uint8_t {
  /// No compile result is available.
  Idle,
  /// The compiler published an artifact at the reported path.
  Succeeded,
  /// Compilation ended with an error and produced no published path.
  Failed,
  /// The compiler acknowledged cancellation and returned no artifact.
  Cancelled,
  /// A stop has been requested and completion is still pending.
  CancellationRequested,
  /// The request was declined before successful execution.
  Refused
};

/// Compile result with an output path on success or diagnostic detail on failure or refusal.
struct ArtifactTerminal final {
  /// Determines which result fields may be populated.
  ArtifactTerminalOutcome outcome = ArtifactTerminalOutcome::Idle;
  /// Bounded location of the published output, required on success.
  MMLTK_MAX_BYTES(kArtifactPathCapacity) std::string artifact;
  /// Optional diagnostic for a failed or refused request.
  MMLTK_MAX_BYTES(kArtifactErrorCapacity) std::string detail;

  /// Check text limits and the payload permitted for the reported outcome.
  [[nodiscard]] bool valid() const noexcept {
    if (artifact.size() > kArtifactPathCapacity || detail.size() > kArtifactErrorCapacity)
      return false;
    switch (outcome) {
      case ArtifactTerminalOutcome::Idle:
      case ArtifactTerminalOutcome::CancellationRequested:
        return artifact.empty() && detail.empty();
      case ArtifactTerminalOutcome::Succeeded:
        return !artifact.empty() && detail.empty();
      case ArtifactTerminalOutcome::Failed:
      case ArtifactTerminalOutcome::Refused:
        return artifact.empty();
      case ArtifactTerminalOutcome::Cancelled:
        return artifact.empty() && detail.empty();
    }
    return false;
  }

  /// Compare disposition, published path and diagnostic text.
  bool operator==(const ArtifactTerminal&) const = default;
};

/// Progress and result projection that can be updated independently of the split inspection.
struct ArtifactCompileState {
  /// Version of the published dataset state used to order updates.
  std::uint64_t revision = 0U;
  /// Identifies the compile request to which progress and completion belong.
  std::uint64_t generation = 0U;
  /// Whether compilation still owns an active operation.
  [[= reflection::OperationStateField{reflection::OperationStateSemantic::Active}]] bool active =
      false;
  /// Most recent work counters for the selected compile generation.
  [[= reflection::OperationStateField{
    reflection::OperationStateSemantic::Progress}]] ArtifactProgress progress{};
  /// Reported disposition and any published path or failure detail.
  [[= reflection::OperationStateField{
    reflection::OperationStateSemantic::Terminal}]] ArtifactTerminal terminal{};
  /// Compare versions, activity, progress and compile result.
  bool operator==(const ArtifactCompileState&) const = default;
};

/// Complete dataset snapshot combining compile state with observed artifact compatibility.
struct ArtifactUiState final : ArtifactCompileState {
  /// Latest store observations used to determine whether model selection can proceed.
  ArtifactInspection inspection{};
  /// Compare both the compile projection and the retained inspection.
  bool operator==(const ArtifactUiState&) const = default;
};
MMLTK_REFLECT_FIELDS(ArtifactSplitFact)
MMLTK_REFLECT_FIELDS(ArtifactInspection)
MMLTK_REFLECT_FIELDS(ArtifactProgress)
MMLTK_REFLECT_FIELDS(ArtifactTerminal)
MMLTK_REFLECT_FIELDS(ArtifactCompileState)
MMLTK_REFLECT_FIELDS(ArtifactUiState)
MMLTK_REFLECT_ENUM(ArtifactTerminalOutcome)
}  // namespace mmltk::controller::contracts
