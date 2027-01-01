#pragma once
#include <cstddef>
#include <exception>
#include <memory>
#include <string>
#include <vector>
#include <torch/types.h>
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::backend::models::rfdetr {
namespace testsupport {
/// Allows fixtures to inspect reducer scheduling and bucket completion.
struct TrainingGradientReducerTestAccess;
}  // namespace testsupport
struct DistributedContext;
struct TrainingRunObservation;

/// Owns one trajectory's gradient collection on the session's launch stream, draining each attempt
/// before another model communicates.
class TrainingGradientReducer final {
public:
  /// Binds matching dense floating CUDA leaves to named master tensors with a positive bucket byte
  /// target.
  TrainingGradientReducer(const DistributedContext&, int device,
                          mmltk::backend::ml::cuda::TorchCudaStream launch_stream,
                          const std::vector<std::string>& names,
                          const std::vector<torch::Tensor>& master,
                          const std::vector<std::vector<torch::Tensor>>& leaves,
                          std::size_t bucket_bytes = 4U * 1024U * 1024U);
  /// Retires outstanding communication and streams before releasing hooks or retaining unsettled
  /// resources.
  ~TrainingGradientReducer();
  /// Prevents copied reducers from installing competing hooks on the same leaves.
  TrainingGradientReducer(const TrainingGradientReducer&) = delete;
  /// Disallows overwriting active reducer state by assignment.
  TrainingGradientReducer& operator=(const TrainingGradientReducer&) = delete;
  /// Rebinds the complete parameter and lane inventory only at a drained boundary.
  void rebuild(const std::vector<std::string>& names, const std::vector<torch::Tensor>& master,
               const std::vector<std::vector<torch::Tensor>>& leaves);
  /// Opens one nonempty logical attempt and orders buffer reuse after prior optimizer activity.
  void begin_attempt(std::size_t logical_contributions, TrainingRunObservation* timing = nullptr);
  /// Reserves an idle lane contribution before backward and rejects duplicate or excess admissions.
  void arm(std::size_t slot);
  /// Closes any buckets left open after backward, accounting for unused leaves and releasing the
  /// lane slot.
  void collect(std::size_t slot);
  /// Accounts for one admitted contribution without local gradients and advances bucket completion.
  void contribute_empty();
  /// Allows ready gradients to launch in bucket order after target-count submissions.
  void enable_gradient_launch_after_counts();
  /// Orders gradient access on the caller's stream and returns the reducer's inventory for finite
  /// checks and unscaling before finalization.
  [[nodiscard]] const std::vector<torch::Tensor>& finish_attempt();
  /// After the metric host fence, reclaims completed communication and installs only globally used
  /// gradients.
  void finalize_attempt();
  /// Latches the first failure for later calls and requests a distributed abort without throwing.
  void abort(std::exception_ptr first_error) noexcept;
  /// Number of bucket positions advanced by ordered gradient launch.
  [[nodiscard]] std::size_t launched_buckets() const;
  /// Total gradient buckets in the current parameter binding.
  [[nodiscard]] std::size_t bucket_count() const;

private:
  friend struct testsupport::TrainingGradientReducerTestAccess;
  /// Settles streams and transport or transfers the entire reducer state to terminal custody on
  /// failure.
  void retire() noexcept;
  struct Impl;
  /// Reserved CUDA retirement lease protecting outstanding hooks, tensors and communication.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Shared per-trajectory bindings, bucket storage and synchronization state.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::models::rfdetr
