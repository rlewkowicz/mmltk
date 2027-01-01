#pragma once
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr {
/// Runs the depthwise segmentation convolution with operation-local backend selection and explicit
/// recording precision.
[[nodiscard]] torch::Tensor segmentation_depthwise(const torch::Tensor& input,
                                                   const torch::Tensor& weight,
                                                   const torch::Tensor& bias);
}  // namespace mmltk::backend::models::rfdetr
