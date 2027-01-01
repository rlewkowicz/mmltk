#pragma once
#include "backend/models/rfdetr/core/compilation/export_trace.h"
#include <ATen/ops/linear.h>
#include <ATen/ops/baddbmm.h>
#include <ATen/ops/stack.h>
#include <torch/nn/modules/linear.h>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mmltk::backend::models::rfdetr::detail {
/// Applies registered linear weights and bias under the owning module’s export scope. Dispatch the
/// combined linear primitive to avoid an extra autocast rounding boundary between batched
/// multiplication and bias.
[[nodiscard]] inline torch::Tensor linear_forward(const torch::nn::LinearImpl& layer,
                                                  const torch::Tensor& input) {
  ExportModuleScope origin(layer);
  return at::linear(input, layer.weight, layer.bias);
}

/// Evaluates a linear projection followed by ReLU using the supported execution path.
[[nodiscard]] torch::Tensor linear_relu_forward(const torch::nn::LinearImpl& layer,
                                                const torch::Tensor& input);

/// Requires one leading input slice per positive group and applies its corresponding weight and
/// bias in a batched product. Live parameters keep their registered gradient and optimizer
/// ownership.
template <typename LayerAt>
[[nodiscard]] torch::Tensor grouped_linear_forward(const torch::Tensor& input, std::size_t groups,
                                                   LayerAt&& layer_at) {
  TORCH_CHECK(input.dim() >= 3 && input.size(0) == static_cast<int64_t>(groups) && groups > 0,
              "grouped linear input does not match its parameter groups");
  std::vector<torch::Tensor> weights, biases;
  weights.reserve(groups);
  biases.reserve(groups);
  for (std::size_t group = 0; group < groups; ++group) {
    const auto& layer = layer_at(group);
    weights.push_back(layer.weight);
    biases.push_back(layer.bias);
  }
  const auto weight = at::stack(weights);
  auto shape = input.sizes().vec();
  shape.back() = weight.size(1);
  return at::baddbmm(at::stack(biases).unsqueeze(1),
                     input.reshape({input.size(0), -1, input.size(-1)}), weight.transpose(1, 2))
      .reshape(shape);
}
}  // namespace mmltk::backend::models::rfdetr::detail
