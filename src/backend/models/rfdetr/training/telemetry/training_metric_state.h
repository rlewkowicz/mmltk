#pragma once
#include <cstdint>
#include "backend/models/rfdetr/contract/training_metrics.h"

namespace mmltk::backend::models::rfdetr {
/// Preserves accumulated epoch losses and scalar metrics for mid-epoch continuation.
struct TrainingEpochMetricState final {
  /// Counts logical microbatches contributing to the epoch totals.
  std::uint64_t microbatches = 0;
  /// Sums complete training losses before temporal averaging.
  double loss_sum = 0;
  /// Sums classification losses across the epoch’s completed draws.
  double class_loss_sum = 0;
  /// Sums box loss contributions before averaging by microbatch count.
  double box_loss_sum = 0;
  /// Retains optional per-metric totals with unavailable values left absent.
  TrainingScalars scalar_sums;

  /// Divides each present total by all consumed microbatches or returns empty metrics when none
  /// have been consumed.
  [[nodiscard]] TrainingScalars scalar_means() const {
    if (!microbatches)
      return {};
    auto result = scalar_sums;
    mmltk::frameworks::reflection::visit_materialized_members<TrainingScalars>(
        [&]<class Declaration>(const auto&) {
          auto& value = result.*Declaration::pointer;
          if (value)
            *value /= static_cast<double>(microbatches);
        });
    return result;
  }
};
MMLTK_REFLECT_FIELDS(TrainingEpochMetricState)
}  // namespace mmltk::backend::models::rfdetr
