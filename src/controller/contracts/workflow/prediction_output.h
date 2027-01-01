#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>

namespace mmltk::controller::contracts {
/// How to choose saved predictions from a compiled dataset.
enum class PredictionCompiledSampling : std::uint8_t {
  /// Select a percentage of processed images.
  Percent,
  /// Request a fixed number of samples.
  Total
};
/// Output policy when predicting on video frames.
enum class PredictionVideoSaving : std::uint8_t {
  /// Save selected frames as individual samples.
  Samples,
  /// Save the full prediction video.
  Full
};
MMLTK_REFLECT_ENUM(PredictionCompiledSampling)
MMLTK_REFLECT_ENUM(PredictionVideoSaving)

/// Per-source saving preferences for prediction runs.
struct PredictionOutputSettings final {
  /// Save output for a single input image.
  bool single_enabled = true;
  /// Enable sampling of compiled dataset predictions.
  bool compiled_enabled = true;
  /// Choose a percentage or fixed sample budget for compiled inputs.
  PredictionCompiledSampling compiled_mode = PredictionCompiledSampling::Percent;
  /// Requested share of compiled images to save, from 1 to 100 percent.
  MMLTK_MINIMUM(unsigned, 1U) MMLTK_MAXIMUM(unsigned, 100U) unsigned compiled_percent = 10U;
  /// Positive sample count requested in fixed-count mode.
  MMLTK_MINIMUM(std::uint64_t, 1U) std::uint64_t compiled_total = 6U;
  /// Enable output for video predictions.
  bool video_enabled = true;
  /// Choose individual frames or full video output.
  PredictionVideoSaving video_mode = PredictionVideoSaving::Full;
  /// Positive number of frames requested in sample mode.
  MMLTK_MINIMUM(std::uint64_t, 1U) std::uint64_t video_samples = 6U;
  /// Compare all source-specific saving choices and budgets.
  bool operator==(const PredictionOutputSettings&) const = default;
};

/// Overlay choices and display threshold captured for a prediction run.
struct PredictionRunPreview final {
  /// Include class captions in the preview.
  bool labels = true;
  /// Show detected object bounds.
  bool boxes = true;
  /// Show predicted segmentation regions.
  bool masks = true;
  /// Draw predicted landmarks.
  bool keypoints = true;
  /// Display uncertainty information when available.
  bool uncertainty = false;
  /// Minimum displayed confidence on the inclusive zero-to-one scale.
  MMLTK_UNIT_FLOAT float confidence_threshold = 0.25F;
  /// Compare preview layer choices and confidence cutoff.
  bool operator==(const PredictionRunPreview&) const = default;
};
MMLTK_REFLECT_FIELDS(PredictionOutputSettings)
MMLTK_REFLECT_FIELDS(PredictionRunPreview)
}  // namespace mmltk::controller::contracts
