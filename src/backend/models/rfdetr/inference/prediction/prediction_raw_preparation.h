#pragma once
#include <cuda_runtime_api.h>
#include <exception>
#include <string>
#include <utility>
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"

namespace mmltk::backend::models::rfdetr {
/// Contains optional preview failures only after settlement, requiring the caller to retain tensor
/// owners through preparation or terminal CUDA failure. Successful preparation adds no CPU wait.
class PredictionRawPreparation final {
public:
  /// Stream settlement hook used only after preparation fails.
  using Settle = cudaError_t (*)(cudaStream_t);

  /// Borrows the annotation, failure destination and stream for one optional raw preparation
  /// transaction.
  PredictionRawPreparation(bool requested,
                           mmltk::backend::ml::runtime::AnalysisAnnotationStorage& annotation,
                           std::string& failure, cudaStream_t stream,
                           Settle settle = &cudaStreamSynchronize) noexcept
      : available_(requested),
        annotation_(annotation),
        failure_(failure),
        stream_(stream),
        settle_(settle) {}

  /// Reports whether preparation was requested and has remained successful.
  [[nodiscard]] bool available() const noexcept { return available_; }

  /// Runs requested work without waiting on success, clearing optional planes while preserving
  /// geometry on failure and throwing if settlement fails.
  template <typename Operation>
  void Execute(Operation&& operation) {
    if (!available_)
      return;
    try {
      std::forward<Operation>(operation)();
    } catch (...) {
      const auto failure = std::current_exception();
      available_ = false;
      const auto region = annotation_.source_region;
      annotation_ = {};
      annotation_.source_region = region;
      const auto status = settle_(stream_);
      if (status != cudaSuccess)
        throw mmltk::backend::ml::runtime::CudaOperationError{
          status, "prediction raw preparation settlement"};
      failure_ = "Prediction raw preparation failed";
      try {
        std::rethrow_exception(failure);
      } catch (const std::exception& error) {
        failure_ = error.what();
      } catch (...) {
      }
    }
  }

private:
  /// Cleared after the first contained preparation error.
  bool available_;
  /// Borrowed destination reset on failure while retaining the source region.
  mmltk::backend::ml::runtime::AnalysisAnnotationStorage& annotation_;
  /// Receives the contained error message after successful stream settlement.
  std::string& failure_;
  /// Stream carrying optional visual work that may need draining.
  cudaStream_t stream_;
  /// Callback establishing safe completion before containing an error.
  Settle settle_;
};
}  // namespace mmltk::backend::models::rfdetr
