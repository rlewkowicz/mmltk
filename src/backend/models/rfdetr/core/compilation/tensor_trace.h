#pragma once
#include <torch/torch.h>
#include <array>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>

namespace torch::jit {
struct Graph;
}

namespace mmltk::backend::models::rfdetr::detail {
/// Caches one lane-local forward graph per mode over live owner tensors while callers manage output
/// storage and schema.
class TensorTrace final {
public:
  /// Borrows the ordinary operation for the duration of capture or fallback.
  using Operation = std::function_ref<c10::IValue(std::span<const torch::Tensor>)>;
  /// Names a trace region and optionally permits changing batch and query extents on matching
  /// rank-three inputs.
  explicit TensorTrace(std::string name, bool dynamic_batch_queries = false);
  /// Releases both forward slots while outstanding backwards retain their saved state.
  ~TensorTrace();
  /// Prevents copying graph ownership into another execution lane.
  TensorTrace(const TensorTrace&) = delete;
  /// Disallows replacing lane-local trace state by copy.
  TensorTrace& operator=(const TensorTrace&) = delete;
  /// Arms changed enabled configurations and requires a positive batch size even when disabling
  /// capture.
  void prepare(bool training, bool enabled, std::int64_t batch_size);
  /// Drops both graphs and rearms every enabled mode for the next compatible call.
  void invalidate();

  /// Reports the operation output and whether this invocation installed a graph.
  struct Result {
    /// Carries the caller-defined value from eager execution, capture or replay.
    c10::IValue output;
    /// Reports successful installation of a new trace during this call.
    bool recorded = false;
  };

  /// Uses eager execution for disabled or incompatible calls, checking one or two defined inputs of
  /// rank at most four when enabled.
  Result invoke(bool training, std::span<const torch::Tensor> inputs,
                std::initializer_list<torch::nn::Module*> owners, Operation ordinary,
                std::uint64_t specialization = 0);
  /// Reports the requested capture policy even before a graph has been admitted.
  [[nodiscard]] bool enabled(bool training) const noexcept;
  /// Returns a borrowed opaque state identity for comparison or null when the mode has no graph.
  [[nodiscard]] const void* identity(bool training) const noexcept;
  /// Shares the installed forward graph for inspection or returns null before successful capture.
  [[nodiscard]] std::shared_ptr<torch::jit::Graph> graph(bool training) const;

private:
  struct State;

  /// Separates a mode’s requested capture policy from its last successful graph.
  struct Slot {
    /// Allows this mode to attempt capture and replay on compatible inputs.
    bool enabled = false;
    /// Requests recording at the next eligible invocation even if an older graph remains.
    bool armed = false;
    /// Specifies the prepared leading extent for fixed-batch calls.
    std::int64_t batch_size = 0;
    /// Keeps the last admitted graph alive until invalidation or successful replacement.
    /// Outstanding backwards retain their executor implementation and saved tensors when the
    /// forward slot retires.
    std::unique_ptr<State> state;
  };

  /// Labels this region in trace construction and diagnostics.
  std::string name_;
  /// Permits rank-three arguments to vary together along their batch and query axes.
  bool dynamic_batch_queries_;
  /// Keeps evaluation and training captures independent within this lane.
  std::array<Slot, 2> slots_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
