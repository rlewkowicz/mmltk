#pragma once
#include <cstddef>
#include <stdexcept>
#include <utility>
#include "backend/data/catalog/class_catalog.h"
#include "backend/models/rfdetr/contract/evaluation_metrics.h"
#include "backend/models/rfdetr/inference/validate.h"
#include "controller/subsystems/system/prediction/detail/prediction_preview.h"

namespace mmltk::controller::detail {
/// Bounds raw slots for three coexisting generations including rollback and displayed or pending
/// samples.
inline constexpr std::size_t kValidationRawCapacity =
    3U * backend::models::rfdetr::kValidationSampleCapacity;

/// Checks an annotation category against captured class names and throws the supplied diagnostic on
/// mismatch.
[[nodiscard]] inline int validation_category(const PredictionPreviewFrame& frame, int category,
                                             const char* error) {
  if (category < 0 || static_cast<std::size_t>(category) >= frame.classes().size())
    throw std::invalid_argument(error);
  return category;
}

/// Checks the catalog before pool acquisition and returns a one-shot callback borrowing the sample.
/// Invoking it moves pixel custody and preserves metadata for adoption.
[[nodiscard]] inline auto prepare_validation_capture(
    backend::models::rfdetr::ValidationSampleView& sample) {
  const auto& catalog = sample.annotations.class_catalog;
  if (!catalog)
    throw std::invalid_argument("validation sample class catalog is unavailable");
  if (!std::in_range<int>(catalog->size()))
    throw std::invalid_argument("prediction preview source is invalid");
  return [&sample, classes = static_cast<int>(catalog->size())](PredictionPreviewPool& pool) {
    return pool.Capture(std::move(sample.pixels), sample.prediction.detections, sample.annotations,
                        sample.annotations.class_catalog, classes, sample.ground_truth, true);
  };
}
}  // namespace mmltk::controller::detail
