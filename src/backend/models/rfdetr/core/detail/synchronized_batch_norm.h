#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <torch/nn/modules/batchnorm.h>
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr::detail {
// All three quantities stay on the feature device. The count is an exactly
// representable integer in a bounded double packet, never a feature scalar.
struct BatchMoments final {
 torch::Tensor count, mean, m2;
};
void write_batch_moments(torch::Tensor row, const torch::Tensor& features, int workers);
[[nodiscard]] BatchMoments merge_batch_moments(const torch::Tensor& rows, int per_card);

class SynchronizedBatchNormImpl;
class BatchNormExchange {
public:
 virtual BatchMoments forward_statistics(SynchronizedBatchNormImpl&, const torch::Tensor& features)=0;
 virtual torch::Tensor backward_statistics(SynchronizedBatchNormImpl&, const torch::Tensor& sum, const torch::Tensor& projected)=0;
protected:
 ~BatchNormExchange()=default;
};
// Uses the donor's actual registered parameters and running buffers, including
// their state keys. Unbound/inference invocation is ordinary BatchNorm2d.
class SynchronizedBatchNormImpl final : public torch::nn::BatchNorm2dImpl {
public:
 using torch::nn::BatchNorm2dImpl::BatchNorm2dImpl;
 [[nodiscard]] torch::Tensor forward(const torch::Tensor& input);
 [[nodiscard]] bool active() const;
 void bind(BatchNormExchange* exchange) noexcept { exchange_=exchange; }
 [[nodiscard]] BatchNormExchange& exchange() const;
 [[nodiscard]] BatchMoments observe(const torch::Tensor& input);
 void neutral_backward();
private:
 BatchNormExchange* exchange_{};
};
TORCH_MODULE(SynchronizedBatchNorm);
struct BatchNormLayer final {
 std::string name;
 SynchronizedBatchNormImpl* module;
 [[nodiscard]] bool owns_buffer(const std::string& key) const;
};
[[nodiscard]] std::vector<BatchNormLayer> batch_norm_inventory(torch::nn::Module&);
}  // namespace mmltk::backend::models::rfdetr::detail
