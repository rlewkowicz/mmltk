#include "detail/synchronized_batch_norm.h"
#include "batch_moments.h"
#include "batch_norm_layer.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <ATen/ops/var_mean.h>
#include <torch/csrc/autograd/custom_function.h>
#include <torch/utils.h>
#include <string_view>

namespace mmltk::backend::models::rfdetr::detail {
namespace {
/// Names the Torch tensor representation shared by statistics, activations and local derivatives.
using torch::Tensor;
/// Selects batch, height and width for per-channel NCHW reductions.
constexpr std::array<int64_t, 3> axes{0, 2, 3};

/// Views a channel vector as a broadcastable four-axis NCHW tensor.
Tensor channel(const Tensor& v) {
  return v.view({1, -1, 1, 1});
}

/// Keeps double inputs in double precision and accumulates all other inputs in float32.
auto accumulation_type(const Tensor& x) {
  return x.scalar_type() == at::kDouble ? at::kDouble : at::kFloat;
}

/// Checks rank, double precision and packed row width before recovering the channel count.
int64_t channels_in_row(const Tensor& packet, int dimensions) {
  if (!packet.defined() || packet.dim() != dimensions || packet.scalar_type() != at::kDouble)
    throw std::invalid_argument("invalid BatchNorm statistics layout");
  const auto width = packet.size(dimensions - 1);
  if (width < 3 || width % 2 != 1)
    throw std::invalid_argument("invalid BatchNorm row width");
  return (width - 1) / 2;
}

/// Slices a packed row into borrowed scalar count, mean vector and squared deviation vector.
BatchMoments row_views(const Tensor& row, int64_t channels) {
  return {row[0], row.narrow(0, 1, channels), row.narrow(0, 1 + channels, channels)};
}

/// Merges two channel populations with a mean-shift correction and handles empty contributions.
BatchMoments combine(BatchMoments a, BatchMoments b) {
  const auto count = a.count + b.count;
  const auto fraction = b.count / count.clamp_min(1);
  const auto delta = b.mean - a.mean;
  return {count, a.mean + delta * fraction, a.m2 + b.m2 + delta.square() * (a.count * fraction)};
}

/// Implements synchronized normalization with global input derivatives and local affine gradients.
class Normalize final : public torch::autograd::Function<Normalize> {
  /// Retains saved tensors and a borrowed layer pointer between normalization passes.
  using Context = torch::autograd::AutogradContext;
  /// Represents ordered gradient slots including the nondifferentiable layer argument.
  using Variables = torch::autograd::variable_list;

public:
  /// Observes global moments, normalizes and applies affine parameters while retaining state for
  /// backward.
  static Tensor forward(Context* ctx, const Tensor& input, const Tensor& weight, const Tensor& bias,
                        SynchronizedBatchNormImpl* layer) {
    const auto moments = layer->observe(input);
    const auto type = accumulation_type(input);
    auto inverse =
        (moments.m2 / moments.count.clamp_min(1) + layer->options.eps()).rsqrt().to(type);
    auto mean = moments.mean.to(type);
    // Autograd is joined by the owning worker before the next window or
    // unbind. Retain the feature and small statistics, not another feature map.
    ctx->saved_data["layer"] = reinterpret_cast<int64_t>(layer);
    ctx->save_for_backward({input, weight, mean, inverse, moments.count});
    const auto normalized = (input.to(type) - channel(mean)) * channel(inverse);
    return (normalized * channel(weight.to(type)) + channel(bias.to(type))).to(input.scalar_type());
  }

  /// Exchanges gradient sums and projections and returns input and local affine derivatives at
  /// their original precisions.
  static Variables backward(Context* ctx, Variables gradient) {
    auto* layer = reinterpret_cast<SynchronizedBatchNormImpl*>(ctx->saved_data.at("layer").toInt());
    const auto saved = ctx->get_saved_variables();
    const auto& x = saved.at(0);
    const auto& weight = saved.at(1);
    const auto type = accumulation_type(x);
    const auto dy = gradient.at(0).to(type);
    const auto normalized = (x.to(type) - channel(saved.at(2))) * channel(saved.at(3));
    const auto sum = dy.sum(axes);
    const auto projected = (dy * normalized).sum(axes);
    // Only the input derivative needs synchronized channel sums. Affine
    // derivatives remain local until the ordinary global parameter SUM.
    const auto means =
        (layer->exchange().backward_statistics(*layer, sum, projected) / saved.at(4).clamp_min(1))
            .to(type);
    auto dx = (dy - channel(means[0]) - normalized * channel(means[1])) *
              channel(weight.to(type) * saved.at(3));
    return {dx.to(x.scalar_type()), projected.to(weight.scalar_type()),
            sum.to(layer->bias.scalar_type()), Tensor{}};
  }
};
}  // namespace

int64_t BatchMoments::row_width(int64_t channels) {
  if (channels <= 0 || channels > (std::numeric_limits<int64_t>::max() - 1) / 2)
    throw std::invalid_argument("invalid BatchNorm channel count");
  return 1 + 2 * channels;
}

void BatchMoments::require_rows(const Tensor& rows, int64_t expected) {
  (void)channels_in_row(rows, 2);
  if (expected <= 0 || rows.size(0) != expected)
    throw std::invalid_argument("invalid BatchNorm row count");
}

void BatchMoments::store(Tensor row) const {
  const auto channels = channels_in_row(row, 1);
  if (count.dim() != 0 || mean.dim() != 1 || mean.numel() != channels || m2.sizes() != mean.sizes())
    throw std::invalid_argument("invalid merged BatchNorm contribution");
  auto target = row_views(row, channels);
  target.count.copy_(count);
  target.mean.copy_(mean);
  target.m2.copy_(m2);
}

void write_batch_moments(Tensor row, const Tensor& features, int workers) {
  const auto channels = channels_in_row(row, 1);
  if (workers <= 0)
    throw std::invalid_argument("invalid BatchNorm contribution layout");
  if (!features.defined() || !features.numel()) {
    row.zero_();
    return;
  }
  if (features.dim() != 4 || features.size(1) != channels)
    throw std::invalid_argument("BatchNorm expects NCHW features");
  const auto count = features.numel() / channels;
  if (count > (int64_t{1} << 53) / workers)
    throw std::overflow_error("BatchNorm channel count exceeds exact communication range");
  const auto [variance, mean] =
      at::var_mean(features.detach().to(accumulation_type(features)), axes, false, false);
  auto target = row_views(row, channels);
  target.count.fill_(count);
  target.mean.copy_(mean);
  target.m2.copy_(variance).mul_(count);
}

BatchMoments merge_batch_moments(const Tensor& rows, int per_card) {
  const auto channels = channels_in_row(rows, 2);
  if (per_card < 1 || !rows.size(0) || rows.size(0) % per_card)
    throw std::invalid_argument("invalid BatchNorm statistics layout");
  const auto card = [&](int64_t first) {
    auto result = row_views(rows[first], channels);
    for (int i = 1; i < per_card; ++i)
      result = combine(result, row_views(rows[first + i], channels));
    return result;
  };
  auto result = card(0);
  for (int64_t i = per_card; i < rows.size(0); i += per_card)
    result = combine(result, card(i));
  // Single-contributor results must also survive reuse of the scratch packet.
  if (rows.size(0) == 1)
    return {result.count.clone(), result.mean.clone(), result.m2.clone()};
  return result;
}

BatchNormExchange& SynchronizedBatchNormImpl::exchange() const {
  if (!exchange_)
    throw std::logic_error("unbound synchronized BatchNorm");
  return *exchange_;
}

BatchMoments SynchronizedBatchNormImpl::observe(const Tensor& input) {
  torch::NoGradGuard no_grad;
  if (input.defined() && input.dim() != 4)
    throw std::invalid_argument("BatchNorm expects NCHW features");
  // The pinned BatchNorm2d implementation advances the batch age after
  // dimensional admission, before the functional singleton check.
  num_batches_tracked.add_(1);
  auto moments = exchange().forward_statistics(*this, input);
  // A singleton is possible only when a nonempty contributor itself saw
  // one element. Avoid any host scalar wait on ordinary feature maps.
  if (input.defined() && input.numel() == options.num_features() &&
      moments.count.item<double>() == 1)
    throw std::invalid_argument("Expected more than 1 value per channel when training BatchNorm");
  const auto factor = options.momentum().has_value()
                          ? moments.count.new_full({}, *options.momentum())
                          : num_batches_tracked.to(at::kDouble).reciprocal();
  const auto rate = factor * moments.count.gt(0);
  running_mean.add_(((moments.mean - running_mean) * rate).to(running_mean.scalar_type()));
  const auto unbiased = moments.m2 / (moments.count - 1).clamp_min(1);
  running_var.add_(((unbiased - running_var) * rate).to(running_var.scalar_type()));
  return moments;
}

bool SynchronizedBatchNormImpl::active() const {
  return options.affine() && (weight.requires_grad() || bias.requires_grad());
}

Tensor SynchronizedBatchNormImpl::forward(const Tensor& input) {
  // A parent train() is recursive, including for a frozen encoder.
  // Fixed statistics stay fixed until the epoch owner unfreezes the affine pair.
  if (is_training() && !active())
    eval();
  if (!exchange_ || !is_training())
    return torch::nn::BatchNorm2dImpl::forward(input);
  return Normalize::apply(input, weight, bias, this);
}

void SynchronizedBatchNormImpl::neutral_backward() {
  (void)exchange().backward_statistics(*this, {}, {});
}

namespace {
/// Identifies the standard running-mean suffix in registered state. Calibration is restricted to
/// exact leaf names in inventoried modules.
constexpr std::string_view kMean = "running_mean";
/// Identifies the standard running-variance suffix in registered state.
constexpr std::string_view kVariance = "running_var";
/// Identifies the tracked-batch counter suffix in registered state.
constexpr std::string_view kBatches = "num_batches_tracked";

/// Separates a candidate normalization key into a borrowed module path and classified running
/// field.
struct RunningField {
  /// Borrows the qualified path preceding the last separator in the source key.
  std::string_view owner;
  /// Describes the recognized buffer suffix independently of module ownership.
  BatchNormBuffer field;

  /// Requires a nonempty exact module-path match in the admitted normalization inventory.
  [[nodiscard]] bool owned_by(std::span<const BatchNormLayer> layers) const {
    return !owner.empty() &&
           std::ranges::find(layers, owner, &BatchNormLayer::name) != layers.end();
  }
};

/// Splits the final key component and classifies its normalization suffix without allocating a new
/// path.
RunningField running_field(std::string_view key) {
  const auto separator = key.rfind('.');
  const auto owner = separator == key.npos ? std::string_view{} : key.substr(0, separator);
  const auto name = separator == key.npos ? key : key.substr(separator + 1);
  if (name == kMean)
    return {owner, BatchNormBuffer::Mean};
  if (name == kVariance)
    return {owner, BatchNormBuffer::Variance};
  if (name == kBatches)
    return {owner, BatchNormBuffer::Batches};
  return {owner, BatchNormBuffer::None};
}
}  // namespace

BatchNormBuffer batch_norm_buffer(std::span<const BatchNormLayer> layers, std::string_view key) {
  if (layers.empty())
    return BatchNormBuffer::None;
  const auto match = running_field(key);
  return match.field != BatchNormBuffer::None && match.owned_by(layers) ? match.field
                                                                        : BatchNormBuffer::None;
}

bool contains_batch_norm_field(std::string_view key) {
  return key.contains(kMean) || key.contains(kVariance) || key.contains(kBatches);
}

std::vector<BatchNormLayer> batch_norm_inventory(torch::nn::Module& model) {
  std::vector<BatchNormLayer> layers;
  for (const auto& entry : model.named_modules("", false)) {
    auto* bn = dynamic_cast<torch::nn::BatchNorm2dImpl*>(entry.value().get());
    if (!bn)
      continue;
    auto* owner = dynamic_cast<SynchronizedBatchNormImpl*>(bn);
    if (!owner || !owner->options.track_running_stats() || !owner->options.affine())
      throw std::invalid_argument("no synchronized running-state owner for " + entry.key());
    layers.push_back({entry.key(), owner});
  }
  for (const auto& item : model.named_buffers(true)) {
    const auto& key = item.key();
    const auto match = running_field(key);
    if (match.field != BatchNormBuffer::None && !match.owned_by(layers))
      throw std::invalid_argument("no synchronized running-state owner for " + key);
  }
  return layers;
}
}  // namespace mmltk::backend::models::rfdetr::detail
