#pragma once
#include <cmath>
#include <cstddef>
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "backend/models/rfdetr/core/reflected_tensor_packet.h"

namespace mmltk::backend::models::rfdetr {
/// Projects reflected metric tensor slots into optional host training scalars.
struct TrainingScalarPacket final : ReflectedTensorPacket<TrainingScalars> {
  /// Divides finite slot values by a positive count, leaving invalid or unobserved fields unset.
  static TrainingScalars project(const float* values, double count) {
    TrainingScalars result;
    visit([&]<auto Member, std::size_t Index>() {
      const auto value = static_cast<double>(values[Index]);
      if (count > 0 && std::isfinite(value))
        result.*Member = value / count;
    });
    return result;
  }
};
}  // namespace mmltk::backend::models::rfdetr
