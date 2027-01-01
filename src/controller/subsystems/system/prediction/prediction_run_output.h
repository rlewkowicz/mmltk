#pragma once
#include <filesystem>
#include <functional>
#include <cstdint>
#include "controller/contracts/workflow/prediction_output.h"
#include "controller/contracts/workflow/workflow_output.h"

namespace mmltk::controller {
/// Collects per-run saving controls, source counts and output observations.
struct PredictionRunOutput final {
  /// Names the reserved output directory, with empty disabling saving.
  std::filesystem::path directory;
  /// Selects source-specific sample or full-video output.
  contracts::PredictionOutputSettings saving{};
  /// Defines overlay rendering for saved prediction images.
  contracts::PredictionRunPreview preview{};
  /// Total number of images in the admitted compiled source.
  std::uint64_t population = 0;
  /// Eligible image count after the inference limit, defaulting to the full population when zero.
  std::uint64_t processing_population = 0;
  /// Receives updated sample paths, counts and video completion facts.
  std::function<void(const contracts::WorkflowOutputFacts&)> progress{};
};
}  // namespace mmltk::controller
