#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <stdexcept>
#include <vector>
#include "workflows.h"

namespace mmltk::controller::contracts {
/// Maximum completed artifact paths advertised by one workflow result.
inline constexpr std::size_t kWorkflowArtifactCapacity = 8U;

/// Automatic workflow destination or explicitly selected output folder.
struct WorkflowOutputSelection final {
  /// Derive the output root from the workflow when enabled.
  bool automatic = true;
  /// User-selected output path used in manual mode.
  MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select output directory", "Directories", "*">{
    .mode = FileDialogMode::OpenFolder}]] std::string directory;
  /// Compare the selection policy and stored destination.
  bool operator==(const WorkflowOutputSelection&) const = default;
};

/// Bounded run outputs independent of image count. Recoverable video stays separate from completed
/// artifacts.
struct WorkflowOutputFacts final {
  /// Directory containing this run's output.
  MMLTK_MAX_PATH_BYTES std::string directory;
  /// Completed artifact paths within the publication limit.
  MMLTK_MAX_ITEMS(kWorkflowArtifactCapacity)
  MMLTK_MAX_PATH_BYTES std::vector<std::filesystem::path> artifacts;
  /// Folder holding individual saved samples.
  MMLTK_MAX_PATH_BYTES std::string samples_directory;
  /// Number of samples successfully written.
  std::uint64_t completed_samples = 0;
  /// Path to the latest completed sample.
  MMLTK_MAX_PATH_BYTES std::string recent_sample;
  /// Recoverable in-progress video path excluded from completed results.
  MMLTK_MAX_PATH_BYTES std::string partial_video;

  /// Copy a completed path or throw with the supplied diagnostic when capacity is exhausted.
  void append_artifact(const std::filesystem::path& path, const char* exhausted) {
    if (artifacts.size() >= kWorkflowArtifactCapacity)
      throw std::runtime_error(exhausted);
    artifacts.push_back(path);
  }

  /// Retain distinct older paths in order until capacity is reached, prioritizing current results.
  void merge_artifacts(const std::vector<std::filesystem::path>& previous) {
    for (const auto& path : previous) {
      if (artifacts.size() >= kWorkflowArtifactCapacity)
        break;
      if (!std::ranges::contains(artifacts, path))
        artifacts.push_back(path);
    }
  }

  /// Compare published destinations, completed paths, sample progress and partial video.
  bool operator==(const WorkflowOutputFacts&) const = default;
};

/// Return the explicit directory or derive the workflow default. Unsupported automatic destinations
/// throw.
[[nodiscard]] inline std::filesystem::path workflow_output_root(
    const WorkflowOutputSelection& selection, FeatureId workflow) {
  if (!selection.automatic)
    return selection.directory;
  switch (workflow) {
    case FeatureId::Train:
      return "./output/train";
    case FeatureId::Validate:
      return "./output/validate";
    case FeatureId::Predict:
      return "./output/predict";
    case FeatureId::Export:
      return "./output/export";
    case FeatureId::Explore:
      return "./output/explore";
    default:
      throw std::invalid_argument("workflow has no run output");
  }
}
MMLTK_REFLECT_FIELDS(WorkflowOutputSelection)
MMLTK_REFLECT_FIELDS(WorkflowOutputFacts)
}  // namespace mmltk::controller::contracts
