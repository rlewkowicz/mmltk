#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/model.h"
#include "model_ema.h"
#include <ATen/ops/_foreach_add.h>
#include <ATen/ops/_foreach_mul.h>
#include "pch_std.h"
#include "backend/ml/cuda/tensor_readback.h"

namespace mmltk::backend::models::rfdetr {
/// Selects CUDA tensor readback for grouped shadow replacement checks.
namespace torch_cuda = mmltk::backend::ml::cuda;

namespace {
/// Accepts nonnegative update counts with room for one more signed 64-bit increment.
bool valid_update_count(int64_t count) {
  return count >= 0 && count < std::numeric_limits<int64_t>::max();
}

/// Checks floating-point source definition, expected device and destination shape, type and layout.
bool matches_shadow(const torch::Tensor& source, const torch::Tensor& destination,
                    const torch::Device& device) {
  return source.defined() && source.is_floating_point() && source.device() == device &&
         source.sizes() == destination.sizes() &&
         source.scalar_type() == destination.scalar_type() &&
         source.layout() == destination.layout();
}

/// Clones detached values onto corresponding destination devices after inventory validation.
ModelEma::ShadowCandidate copy_shadow(const std::vector<torch::Tensor>& sources,
                                      const std::vector<torch::Tensor>& destinations) {
  ModelEma::ShadowCandidate result;
  result.tensors.reserve(sources.size());
  for (std::size_t index = 0; index < sources.size(); ++index)
    result.tensors.push_back(sources[index].detach().to(destinations[index].device(),
                                                        sources[index].scalar_type(), false, true));
  return result;
}
}  // namespace

ModelEma::ModelEma(const std::vector<torch::Tensor>& parameters, const double decay,
                   const double tau)
    : decay_(decay), tau_(tau), source_(parameters) {
  shadow_.reserve(parameters.size());
  for (const auto& parameter : parameters)
    shadow_.push_back(parameter.detach().clone());
}

void ModelEma::update() {
  if (selected_)
    throw std::logic_error("cannot update selected EMA weights");
  if (shadow_.empty())
    return;
  if (!valid_update_count(completed_updates_))
    throw std::overflow_error("EMA update count is exhausted");
  const double updates = static_cast<double>(completed_updates_ + 1);
  const double decay = tau_ > 0.0 ? decay_ * (1.0 - std::exp(-updates / tau_)) : decay_;
  torch::NoGradGuard guard;
  if (completed_updates_ == 0) {
    for (std::size_t index = 0; index < shadow_.size(); ++index)
      shadow_[index].copy_(source_[index]);
  } else {
    at::_foreach_mul_(shadow_, decay);
    at::_foreach_add_(shadow_, source_, 1.0 - decay);
  }
  ++completed_updates_;
}

ModelEma::ModelEma(const std::vector<torch::Tensor>& parameters, ShadowCandidate candidate,
                   double decay, double tau, int64_t completed_updates)
    : decay_(decay),
      tau_(tau),
      completed_updates_(completed_updates),
      source_(parameters),
      shadow_(std::move(candidate.tensors)) {
}

void ModelEma::validate_cpu_shadow(const std::vector<torch::Tensor>& parameters,
                                   const std::vector<torch::Tensor>& cpu_shadow,
                                   std::stop_token stop) {
  if (parameters.size() != cpu_shadow.size())
    throw std::invalid_argument("EMA CPU inventory differs from active parameters");
  // Validate the entire CPU inventory before any device allocation or copy.
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    const auto& source = cpu_shadow[index];
    const auto& destination = parameters[index];
    if (!matches_shadow(source, destination, torch::Device(torch::kCPU)) ||
        !torch::isfinite(source).all().item<bool>())
      throw std::invalid_argument("EMA CPU tensor differs from its active parameter");
  }
}

ModelEma ModelEma::from_cpu_shadow(const std::vector<torch::Tensor>& parameters,
                                   const std::vector<torch::Tensor>& cpu_shadow, double decay,
                                   double tau, int64_t completed_updates) {
  if (!valid_update_count(completed_updates))
    throw std::invalid_argument("invalid EMA completed update count");
  validate_cpu_shadow(parameters, cpu_shadow);
  return ModelEma(parameters, copy_shadow(cpu_shadow, parameters), decay, tau, completed_updates);
}

void ModelEma::reserve_selection() {
  if (!backup_.empty())
    return;
  torch::NoGradGuard guard;
  std::vector<torch::Tensor> candidate;
  candidate.reserve(source_.size());
  for (const auto& parameter : source_)
    candidate.push_back(torch::empty_like(parameter));
  backup_.swap(candidate);
}

ModelEma::Selection::Selection(ModelEma& owner, NativeRfDetrModel& module,
                               std::span<const NormalizedModelStateEntry> ordinary)
    : owner_(&owner), module_(&module), training_(module.is_training()), ordinary_(ordinary) {
  if (owner.selected_)
    throw std::logic_error("EMA weights already selected");
  owner.reserve_selection();
  torch::NoGradGuard guard;
  for (std::size_t index = 0; index < owner.source_.size(); ++index)
    owner.backup_[index].copy_(owner.source_[index]);
  owner.selected_ = true;
  try {
    owner.copy_to(owner.source_);
  } catch (...) {
    const auto failure = std::current_exception();
    try {
      restore();
    } catch (...) {
    }
    std::rethrow_exception(failure);
  }
}

void ModelEma::Selection::install_buffers(std::span<const NormalizedModelStateEntry> values) {
  if (values.empty())
    return;
  torch::NoGradGuard guard;
  auto buffers = module_->named_buffers(true);
  for (const auto& entry : values)
    buffers[entry.name].copy_(entry.tensor);
}

void ModelEma::Selection::restore() {
  auto* owner = std::exchange(owner_, nullptr);
  if (!owner)
    return;
  torch::NoGradGuard guard;
  std::exception_ptr failed;
  try {
    install_buffers(ordinary_);
  } catch (...) {
    failed = std::current_exception();
  }
  try {
    for (std::size_t index = 0; index < owner->source_.size(); ++index)
      owner->source_[index].copy_(owner->backup_[index]);
    module_->train(training_);
  } catch (...) {
    if (!failed)
      throw;
  }
  if (failed)
    std::rethrow_exception(failed);
  owner->selected_ = false;
}

ModelEma::Selection::~Selection() noexcept {
  // Explicit normal-path restoration propagates failure. During unwinding,
  // preserve the original error and leave admission sealed by selected_.
  try {
    restore();
  } catch (...) {
  }
}

const std::vector<torch::Tensor>& ModelEma::shadow_params() const noexcept {
  return shadow_;
}

ModelEma::ShadowCandidate ModelEma::stage_shadow_params(
    const std::vector<torch::Tensor>& parameters) const {
  if (selected_)
    throw std::logic_error("cannot replace selected EMA weights");
  if (!valid_update_count(completed_updates_))
    throw std::invalid_argument("invalid EMA completed update count");
  if (parameters.size() != shadow_.size()) {
    throw std::runtime_error("RF-DETR EMA state does not match the active parameter inventory");
  }

  /// Collects finiteness checks by device for a single packet readback per group.
  struct DeviceChecks {
    /// Identifies the device on which these validation reductions reside.
    torch::Device device;
    /// Holds one scalar finiteness result per candidate tensor on that device.
    std::vector<torch::Tensor> finite;
  };

  std::vector<DeviceChecks> checks;
  // Validate the complete structural inventory before allocating candidates.
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const auto& parameter = parameters[index];
    const auto& destination = shadow_[index];
    if (!matches_shadow(parameter, destination, destination.device()))
      throw std::runtime_error("RF-DETR EMA tensor does not match its active parameter");
    auto group = std::ranges::find(checks, parameter.device(), &DeviceChecks::device);
    if (group == checks.end()) {
      checks.push_back({parameter.device(), {}});
      group = std::prev(checks.end());
    }
    group->finite.push_back(torch::isfinite(parameter).all());
  }
  std::vector<torch::Tensor> packets;
  packets.reserve(checks.size());
  for (const auto& group : checks)
    packets.push_back(torch::stack(group.finite));
  torch_cuda::TensorReadbackBuffers readback;
  readback.Begin();
  readback.Reserve(packets);
  for (std::size_t index = 0; index < packets.size(); ++index)
    (void)readback.Stage(index);
  readback.Complete();
  for (std::size_t index = 0; index < packets.size(); ++index)
    if (!readback.Stage(index).all().item<bool>())
      throw std::runtime_error("RF-DETR EMA tensor does not match its active parameter");
  readback.Release();
  return copy_shadow(parameters, shadow_);
}

void ModelEma::commit_shadow_params(ShadowCandidate candidate) {
  if (selected_)
    throw std::logic_error("cannot replace selected EMA weights");
  shadow_.swap(candidate.tensors);
}

void ModelEma::load_shadow_params(const std::vector<torch::Tensor>& parameters) {
  commit_shadow_params(stage_shadow_params(parameters));
}

void ModelEma::copy_to(std::vector<torch::Tensor>& parameters) const {
  torch::NoGradGuard guard;
  for (size_t index = 0; index < std::min(shadow_.size(), parameters.size()); ++index)
    parameters[index].copy_(shadow_[index]);
}
}  // namespace mmltk::backend::models::rfdetr
