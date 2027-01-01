#pragma once
#include <torch/types.h>
#include <cstdint>

namespace mmltk::backend::models::rfdetr::detail {
/// Resizes the square spatial position grid with antialiased float32 bicubic interpolation while
/// preserving the leading class token and output dtype. Callers validate the one-prefix row-major
/// layout. Interpolation retains device placement and autograd connectivity.
[[nodiscard]] torch::Tensor interpolate_position_embedding(const torch::Tensor& positions,
                                                           std::int64_t stored_grid,
                                                           std::int64_t height, std::int64_t width);
}  // namespace mmltk::backend::models::rfdetr::detail
