#pragma once
#include "reflected_tensor_packet.h"

namespace mmltk::backend::models::rfdetr {
/// Carries additive main-layer totals to combine across ranks before computing microbatch errors.
struct DetectionSufficientStatistics final {
  /// Accumulates classification error percentages weighted by matched instance count.
  double class_error_sum = 0;
  /// Counts assignments contributing to the classification error denominator.
  double matched_count = 0;
  /// Sums absolute query-count errors over the observed images.
  double cardinality_error_sum = 0;
  /// Counts images contributing to the mean cardinality error.
  double image_count = 0;
};

/// Maps additive detection statistics to tensor slots for device reduction and readback.
using DetectionStatisticsPacket = ReflectedTensorPacket<DetectionSufficientStatistics>;
}  // namespace mmltk::backend::models::rfdetr
