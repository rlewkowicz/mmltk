#pragma once
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller {
/// Layer and primitive visibility when comparing predictions with reference annotations.
struct ValidationOverlays final {
  /// Draw boxes around detected objects.
  bool prediction_boxes = true;
  /// Draw predicted segmentation masks.
  bool prediction_masks = true;
  /// Show reference object bounds.
  bool ground_truth_boxes = true;
  /// Show reference segmentation regions.
  bool ground_truth_masks = true;
  /// Enable the prediction layer as a whole.
  bool prediction_layer = true;
  /// Enable the reference layer as a whole.
  bool ground_truth_layer = true;
  /// Draw predicted keypoint locations.
  bool prediction_keypoints = true;
  /// Draw annotated reference keypoints.
  bool ground_truth_keypoints = true;
  /// Show prediction uncertainty when available.
  bool uncertainty = false;
  /// Compare all layer and primitive switches.
  bool operator==(const ValidationOverlays&) const = default;
};
MMLTK_REFLECT_FIELDS(ValidationOverlays)
}  // namespace mmltk::controller

namespace mmltk::controller::contracts {
/// Persisted confidence filter for the evaluation viewer.
struct ValidationDisplaySettings final {
  /// Minimum displayed prediction confidence from zero through one.
  MMLTK_UNIT_FLOAT float confidence_threshold = 0.4F;
  /// Compare the evaluation display cutoff.
  bool operator==(const ValidationDisplaySettings&) const = default;
};

/// Validation preview combining native overlays with independent caption preferences.
struct ValidationRunPreview final {
  /// Shapes and layers selected for visual comparison.
  ValidationOverlays overlays{};
  /// Score filtering applied to displayed predictions.
  ValidationDisplaySettings display{};
  /// Show labels for reference annotations.
  bool ground_truth_labels = true;
  /// Show labels for predicted objects.
  bool prediction_labels = true;
  /// Compare overlay policy, confidence filter and both caption choices.
  bool operator==(const ValidationRunPreview&) const = default;
};
MMLTK_REFLECT_FIELDS(ValidationRunPreview)
MMLTK_REFLECT_FIELDS(ValidationDisplaySettings)
}  // namespace mmltk::controller::contracts
