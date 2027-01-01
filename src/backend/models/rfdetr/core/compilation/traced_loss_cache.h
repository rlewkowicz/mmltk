#pragma once
#include "traced_graph.h"
#include <ATen/autocast_mode.h>
#include <torch/script.h>
#include <torch/csrc/jit/frontend/tracer.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace mmltk::backend::models::rfdetr {
/// Caches one loss graph per lane and operator with dynamic tensor extents and fixed scalar
/// coefficients.
template <size_t Arity, size_t Coefficients = 0>
class TracedLossOp final {
public:
  /// Captures or reuses a coefficient-free loss with the template’s fixed number of tensor inputs.
  template <typename TraceFn, typename... Tensors>
  torch::Tensor invoke(const char* class_name, TraceFn&& fn, const Tensors&... tensors)
    requires(Coefficients == 0 && sizeof...(Tensors) == Arity)
  {
    return invoke(class_name, std::array<double, 0>{}, std::forward<TraceFn>(fn), tensors...);
  }

  /// Refreshes the graph when ranks, device types, precisions or coefficients change and executes
  /// it on the supplied tensors.
  template <typename TraceFn, typename... Tensors>
  torch::Tensor invoke(const char* class_name, const std::array<double, Coefficients>& coefficients,
                       TraceFn&& fn, const Tensors&... tensors) {
    static_assert(sizeof...(Tensors) == Arity);
    const Signature signature{{tensors.device().type()...},
                              {tensors.scalar_type()...},
                              {tensors.dim()...},
                              coefficients,
                              (... || tensors.is_cuda())};
    if (!state_ || state_->signature != signature) {
      auto cu = std::make_shared<torch::jit::CompilationUnit>();
      auto cls = torch::jit::ClassType::create(class_name, cu, true);
      auto candidate = std::make_unique<State>(torch::jit::Module(cu, cls), signature);
      auto trace_res = torch::jit::tracer::trace(
          {tensors.detach().contiguous()...},
          [&](torch::jit::Stack args) -> torch::jit::Stack {
            return [&]<size_t... I>(std::index_sequence<I...>) -> torch::jit::Stack {
              return {fn(args[I].toTensor()...)};
            }(std::make_index_sequence<Arity>{});
          },
          [](const torch::autograd::Variable&) { return ""; }, false, false, &candidate->module);
      detail::install_recorded_forward(candidate->module, *cu, trace_res.first->graph);
      state_ = std::move(candidate);
    }
    return detail::run_recorded_forward(state_->module, {tensors...},
                                        signature.device_types.front())
        .toTensor();
  }

  /// Exposes the current cache entry solely for identity comparisons or returns null before
  /// capture.
  [[nodiscard]] const void* identity() const noexcept { return state_.get(); }

private:
  /// Defines loss replay compatibility independently of concrete axis lengths.
  struct Signature {
    /// Stores the backend type of each operand in argument order.
    std::array<c10::DeviceType, Arity> device_types;
    /// Preserves the input scalar types seen by the loss tracer.
    std::array<c10::ScalarType, Arity> dtypes;
    /// Records each operand’s rank while permitting different extents.
    std::array<int64_t, Arity> dims;
    /// Holds numeric loss parameters embedded as constants in the graph.
    std::array<double, Coefficients> coefficients;
    /// Captures active CUDA autocast only when at least one operand uses CUDA.
    bool cuda_autocast;
    /// Records the effective CUDA autocast precision or undefined when inactive.
    c10::ScalarType autocast_dtype;

    /// Combines argument metadata and loss parameters with the current CUDA autocast policy.
    Signature(std::array<c10::DeviceType, Arity> devices, std::array<c10::ScalarType, Arity> types,
              std::array<int64_t, Arity> ranks, std::array<double, Coefficients> parameters,
              bool uses_cuda)
        : device_types(devices),
          dtypes(types),
          dims(ranks),
          coefficients(parameters),
          cuda_autocast(uses_cuda && at::autocast::is_autocast_enabled(at::kCUDA)),
          autocast_dtype(cuda_autocast ? at::autocast::get_autocast_dtype(at::kCUDA)
                                       : c10::ScalarType::Undefined) {}

    /// Compares all graph-dependent loss inputs including exact scalar coefficient values.
    bool operator==(const Signature&) const = default;
  };

  /// Keeps one compiled loss and its admission criteria together.
  struct State {
    /// Owns the traced loss method used for execution.
    torch::jit::Module module;
    /// Identifies which future loss calls may reuse this module.
    Signature signature;
  };

  /// Retains the prior loss graph until a replacement has been installed successfully.
  std::unique_ptr<State> state_;
};

/// Specializes tracing for two loss operands without scalar parameters.
using TracedBinaryLossOp = TracedLossOp<2>;
/// Supports loss graphs with three tensor operands and no numeric coefficients.
using TracedTernaryLossOp = TracedLossOp<3>;
/// Captures two-operand losses whose formula depends on two scalar constants.
using TracedParametricBinaryLossOp = TracedLossOp<2, 2>;

/// Partitions lane-local graphs by loss formula so matching signatures never alias different
/// objectives.
struct TracedLossOpCache {
  /// Caches binary cross-entropy on sigmoid logits for matched masks.
  TracedBinaryLossOp sigmoid_ce;
  /// Retains the graph for Dice overlap on paired predictions and targets.
  TracedBinaryLossOp dice;
  /// Stores the pairwise Dice cost graph used for batch matching.
  TracedBinaryLossOp batch_dice;
  /// Stores the pairwise sigmoid cross-entropy graph for mask assignment.
  TracedBinaryLossOp batch_sigmoid_ce;
  /// Separates focal-loss graphs by the supplied weighting and focusing coefficients.
  TracedParametricBinaryLossOp sigmoid_focal;
  /// Specializes varifocal scoring to the active scalar weight parameters.
  TracedParametricBinaryLossOp sigmoid_varifocal;
  /// Tracks the parameters embedded by the position-supervised classification loss.
  TracedParametricBinaryLossOp position_supervised;
  /// Caches the three-input instance-aware binary cross-entropy calculation.
  TracedTernaryLossOp ia_bce;
};
}  // namespace mmltk::backend::models::rfdetr
