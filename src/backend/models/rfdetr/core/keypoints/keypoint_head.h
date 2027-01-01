#pragma once
#include <cstdint>
#include <torch/torch.h>

namespace mmltk::backend::models::rfdetr::detail {
/// Initializes joint queries by applying a condition-dependent residual to learned embeddings.
class ConditionalQueryInitializer final : public torch::nn::Module {
public:
  /// Allocates the requested query count and initializes modulation to reproduce the base
  /// embeddings.
  ConditionalQueryInitializer(int64_t dimension, int64_t count, int64_t output_dimension);
  /// Applies condition-derived scale, shift and gate to a projected normalized query residual.
  [[nodiscard]] torch::Tensor forward(const torch::Tensor& condition);

private:
  /// Stores learned base queries in the output feature dimension.
  torch::Tensor queries_;
  /// Normalizes query channels without learned affine parameters before conditioning.
  torch::nn::LayerNorm query_norm_{nullptr};
  /// Maps each condition to three output-width vectors with a zero-initialized final projection.
  torch::nn::Sequential modulation_{nullptr};
  /// Projects the modulated values before gating and adding the base queries.
  torch::nn::Linear output_{nullptr};
};
}  // namespace mmltk::backend::models::rfdetr::detail
