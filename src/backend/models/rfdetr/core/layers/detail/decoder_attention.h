#pragma once
#include <torch/torch.h>
#include <memory>
#include <optional>
#include "detection_types.h"

namespace mmltk::backend::models::rfdetr {
/// Adds optional position features once and shares the autocast training result between
/// projections.
[[nodiscard]] torch::Tensor positioned_attention_input(const torch::Tensor& target,
                                                       const torch::Tensor& position,
                                                       bool training);
/// Runs self-attention separately within ordinary and denoising groups and checks their layout and
/// padding.
[[nodiscard]] torch::Tensor isolated_group_self_attention(torch::nn::MultiheadAttention& attention,
                                                          const torch::Tensor& target,
                                                          const torch::Tensor& query_position,
                                                          const DecoderQueryLayout& layout,
                                                          bool force_math = false);
/// Applies positional queries and keys to joint attention with true exclusion entries blocking
/// interactions.
[[nodiscard]] torch::Tensor keypoint_self_attention(torch::nn::MultiheadAttention&,
                                                    const torch::Tensor&, const torch::Tensor&,
                                                    const torch::Tensor& excluded = {},
                                                    bool force_math = false);
/// Chooses ordinary or explicit math attention per call without changing process-wide backend
/// settings.
[[nodiscard]] torch::Tensor model_scaled_dot_product_attention(
    const torch::Tensor& query, const torch::Tensor& key, const torch::Tensor& value,
    const torch::Tensor& admitted_mask = {}, std::optional<double> scale = std::nullopt,
    bool force_math = false);

namespace test_support {
/// Exposes isolated construction and execution of the decoder tail for numerical checks.
struct DecoderTailTestAccess {
  /// Builds a two-head decoder layer with the specified model and feed-forward widths.
  static std::shared_ptr<torch::nn::Module> make(int width, int feedforward);
  /// Prepares the requested compilation mode and runs only the residual and post-cross-attention
  /// path.
  static torch::Tensor invoke(torch::nn::Module& layer, const torch::Tensor& residual,
                              const torch::Tensor& cross, bool selective);
};
}  // namespace test_support
}  // namespace mmltk::backend::models::rfdetr
