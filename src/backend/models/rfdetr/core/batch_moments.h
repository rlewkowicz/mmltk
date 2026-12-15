#pragma once
#include <cstdint>
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr::detail {
// Each feature-device row holds an exact double count followed by two channel vectors.
struct BatchMoments final {
 torch::Tensor count, mean, m2;
 [[nodiscard]] static std::int64_t row_width(std::int64_t channels);
 static void require_rows(const torch::Tensor& rows, std::int64_t expected);
 void store(torch::Tensor row) const;
};
void write_batch_moments(torch::Tensor row, const torch::Tensor& features, int workers);
[[nodiscard]] BatchMoments merge_batch_moments(const torch::Tensor& rows, int per_card);
}  // namespace mmltk::backend::models::rfdetr::detail
