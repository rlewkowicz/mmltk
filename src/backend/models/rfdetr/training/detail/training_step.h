#pragma once
#include <torch/types.h>
#include <torch/csrc/autograd/autograd.h>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
#include "backend/ml/cuda/torch_autocast_scope.h"

namespace mmltk::backend::models::rfdetr {
/// Shares forward precision and backward scaling for one admitted microbatch while callers retain
/// targets and streams.
class TrainingStep final {
public:
  /// Rejects a zero contribution count and divides the gradient scale by the squared microbatch
  /// count.
  TrainingStep(std::size_t admitted_microbatches, double gradient_scale, bool amp_enabled,
               at::ScalarType dtype)
      : factor_(gradient_scale), amp_(amp_enabled), dtype_(dtype) {
    if (admitted_microbatches == 0)
      throw std::invalid_argument("training step requires an admitted effective batch");
    const auto count = static_cast<double>(admitted_microbatches);
    factor_ /= count * count;
  }

  /// Invokes the supplied forward and criterion work within the selected autocast scope.
  template <typename Forward>
  void forward(Forward&& run) const {
    mmltk::backend::ml::cuda::TorchAutocastScope precision(amp_, dtype_);
    std::forward<Forward>(run)();
  }

  /// Accumulates parameter gradients from the scaled loss.
  void backward(const torch::Tensor& loss) const { scaled_loss(loss).backward(); }

  /// Returns gradients of the scaled loss in parameter order, permitting unused leaves.
  [[nodiscard]] std::vector<torch::Tensor> gradients(
      const torch::Tensor& loss, const std::vector<torch::Tensor>& parameters) const {
    return torch::autograd::grad({scaled_loss(loss)}, parameters, {}, std::nullopt, false, true);
  }

private:
  /// Multiplies the loss tensor by the combined scaling factor.
  [[nodiscard]] torch::Tensor scaled_loss(const torch::Tensor& loss) const {
    return loss * factor_;
  }

  /// Combines loss and closure averaging with AMP scaling before distributed summation, unscaling
  /// and clipping.
  double factor_;
  /// Enables mixed-precision autocasting during the forward scope.
  bool amp_;
  /// Floating-point type selected for autocast operations.
  at::ScalarType dtype_;
};
}  // namespace mmltk::backend::models::rfdetr
