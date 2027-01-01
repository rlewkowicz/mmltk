#pragma once
#include "backend/models/rfdetr/core/layers/batch_moments.h"
#include "backend/models/rfdetr/core/layers/batch_norm_layer.h"
#include <vector>
#include <torch/nn/modules/batchnorm.h>
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr::detail {
/// Coordinates forward moments and backward reductions for borrowed synchronized normalization
/// layers.
class BatchNormExchange {
public:
  /// Returns merged per-channel moments for this layer, allowing workers with no local features to
  /// participate.
  virtual BatchMoments forward_statistics(SynchronizedBatchNormImpl&,
                                          const torch::Tensor& features) = 0;
  /// Combines gradient sums and normalized-feature projections across participants for the input
  /// derivative.
  virtual torch::Tensor backward_statistics(SynchronizedBatchNormImpl&, const torch::Tensor& sum,
                                            const torch::Tensor& projected) = 0;

protected:
  /// Restricts destruction to the concrete exchange owner because layers borrow this interface.
  ~BatchNormExchange() = default;
};

/// Uses exchanged channel statistics during active training and ordinary BatchNorm behavior
/// otherwise.
class SynchronizedBatchNormImpl final : public torch::nn::BatchNorm2dImpl {
public:
  /// Accepts the standard Torch BatchNorm2d construction options for registered affine and running
  /// state.
  using torch::nn::BatchNorm2dImpl::BatchNorm2dImpl;
  /// Switches frozen training layers to evaluation and synchronizes active training only when an
  /// exchange is bound.
  [[nodiscard]] torch::Tensor forward(const torch::Tensor& input);
  /// Reports whether affine parameters exist and at least one requires gradients.
  [[nodiscard]] bool active() const;

  /// Borrows an exchange through forward and backward work, with null disabling synchronization.
  void bind(BatchNormExchange* exchange) noexcept { exchange_ = exchange; }

  /// Returns the bound exchange or throws when no collective owner is available.
  [[nodiscard]] BatchNormExchange& exchange() const;
  /// Advances batch age before checking for a global singleton and updates running mean and
  /// unbiased variance from admitted moments.
  [[nodiscard]] BatchMoments observe(const torch::Tensor& input);
  /// Participates in the gradient collective with empty operands for a worker without a local
  /// backward.
  void neutral_backward();

private:
  /// Points to the external exchange that must outlive outstanding synchronized autograd calls.
  BatchNormExchange* exchange_{};
};

/// Registers shared synchronized normalization state as a Torch module.
TORCH_MODULE(SynchronizedBatchNorm);
/// Returns borrowed normalization owners and rejects unsupported layers or unowned running buffers.
[[nodiscard]] std::vector<BatchNormLayer> batch_norm_inventory(torch::nn::Module&);
}  // namespace mmltk::backend::models::rfdetr::detail
