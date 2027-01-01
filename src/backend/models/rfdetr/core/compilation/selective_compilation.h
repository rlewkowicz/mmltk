#pragma once
#include "tensor_trace.h"
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <inplace_vector>
#include <string>

namespace mmltk::backend::models::rfdetr::detail {
/// Keeps one compatible tensor trace per training or inference mode within a lane.
class SelectiveTensorRegion final {
public:
  /// Inline argument or result collection holding up to two tensors.
  using Tensors = std::inplace_vector<torch::Tensor, 2>;
  /// Synchronous borrowed callable supplying ordinary tensor execution.
  using Operation = std::function_ref<Tensors(const Tensors&)>;
  /// Name the region and optionally allow batch and query dimensions to vary.
  explicit SelectiveTensorRegion(std::string name, bool dynamic_batch_queries = false);
  /// Release retained traces and their captured tensor references.
  ~SelectiveTensorRegion();
  /// Keep the region’s compilation cache under one owner.
  SelectiveTensorRegion(const SelectiveTensorRegion&) = delete;
  /// Prevent overwriting a region by copying another cache.
  SelectiveTensorRegion& operator=(const SelectiveTensorRegion&) = delete;
  /// Prepare this mode for an expected positive batch size, even when tracing is disabled.
  void prepare(bool training, bool enabled, std::int64_t batch_size);
  /// Discard recorded specializations before reusing changed model state.
  void invalidate();
  /// Use eager execution when disabled, otherwise trace or replay one or two tensor outputs.
  Tensors invoke(bool training, const Tensors& inputs,
                 std::initializer_list<torch::nn::Module*> owners, Operation ordinary,
                 std::uint64_t specialization = 0);
  /// Return the mode’s current trace identity for comparison while cached.
  [[nodiscard]] const void* identity(bool training) const noexcept;

private:
  /// Trace owner shared by the region’s eager and compiled dispatch paths.
  TensorTrace trace_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
