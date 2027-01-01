#pragma once
#include <cstdint>
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr::detail {
/// Represents mergeable channel statistics in a double row containing a count and two vectors.
struct BatchMoments final {
  /// Counts observations per channel exactly within the admitted communication range.
  torch::Tensor count;
  /// Carries one average per feature channel.
  torch::Tensor mean;
  /// Carries each channel’s sum of squared deviations from its mean.
  torch::Tensor m2;
  /// Returns one plus twice the positive channel count and rejects overflow.
  [[nodiscard]] static std::int64_t row_width(std::int64_t channels);
  /// Validates the packed double statistics matrix and its expected positive row count.
  static void require_rows(const torch::Tensor& rows, std::int64_t expected);
  /// Copies this contribution into one correctly sized row, rejecting incompatible channel vectors.
  void store(torch::Tensor row) const;
};

/// Writes detached NCHW channel moments or an empty row and rejects local counts exceeding 2^53
/// divided by the worker count.
void write_batch_moments(torch::Tensor row, const torch::Tensor& features, int workers);
/// Combines rows within each card before merging cards and rejects incomplete worker groups.
[[nodiscard]] BatchMoments merge_batch_moments(const torch::Tensor& rows, int per_card);
}  // namespace mmltk::backend::models::rfdetr::detail
