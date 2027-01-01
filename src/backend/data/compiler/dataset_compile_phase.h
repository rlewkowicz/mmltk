#pragma once
#include <cstdint>
#include <string_view>
#include <utility>
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::data {
/// Identify the current stage reported by a dataset compilation.
enum class DatasetCompilePhase : std::uint8_t {
  /// Indicate that no compiler stage is running.
  Idle,
  /// Choose the source population, output layout and resource requirements.
  Planning,
  /// Acquire the source artifacts needed by the build.
  Downloading,
  /// Construct the lookup tables for locating input records.
  Indexing,
  /// Unpack the selected source data for further processing.
  Extracting,
  /// Parse annotations and prepare them for the target image geometry.
  Labels,
  /// Decode and transform the image samples for storage.
  Pixels,
  /// Complete metadata and verify the prepared output.
  Finalizing,
  /// Flush written data before exposing the artifact.
  Syncing,
  /// Make the completed dataset visible at the chosen destination.
  Publishing,
};

/// Return the stable lowercase text for a valid compile phase.
[[nodiscard]] inline constexpr std::string_view dataset_compile_phase_label(
    const DatasetCompilePhase phase) noexcept {
  switch (phase) {
    case DatasetCompilePhase::Idle:
      return "idle";
    case DatasetCompilePhase::Planning:
      return "planning";
    case DatasetCompilePhase::Downloading:
      return "downloading";
    case DatasetCompilePhase::Indexing:
      return "indexing";
    case DatasetCompilePhase::Extracting:
      return "extracting";
    case DatasetCompilePhase::Labels:
      return "labels";
    case DatasetCompilePhase::Pixels:
      return "pixels";
    case DatasetCompilePhase::Finalizing:
      return "finalizing";
    case DatasetCompilePhase::Syncing:
      return "syncing";
    case DatasetCompilePhase::Publishing:
      return "publishing";
  }
  std::unreachable();
}
MMLTK_REFLECT_ENUM(DatasetCompilePhase)
}  // namespace mmltk::backend::data
