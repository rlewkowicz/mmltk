#pragma once
#include <ATen/cuda/CUDAEvent.h>
#include <cuda_runtime_api.h>

namespace mmltk::backend::models::rfdetr::detail {
/// Collects optional publication timing while the collective owner retains responsibility for join
/// and completion fences.
struct TrainingPublicationTiming final {
  /// CUDA event marking the beginning of the measured stream interval.
  at::cuda::CUDAEvent begin{cudaEventDefault};
  /// CUDA event marking the end of the measured stream interval.
  at::cuda::CUDAEvent end{cudaEventDefault};
  /// Indicates that timing records have succeeded so far.
  bool recorded{};

  /// Records the start on the supplied stream, disabling measurement on error.
  void start(auto stream) noexcept {
    try {
      begin.record(stream);
      recorded = true;
    } catch (...) {
      recorded = false;
    }
  }

  /// Records the end only after a valid start and suppresses timing failures.
  void finish(auto stream) noexcept {
    if (!recorded)
      return;
    try {
      end.record(stream);
    } catch (...) {
      recorded = false;
    }
  }
};
}  // namespace mmltk::backend::models::rfdetr::detail
