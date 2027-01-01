#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <functional>
#include <span>
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cuda_runtime_api.h>
#include <torch/types.h>
#include "backend/data/loading/dataset_loader.h"

namespace mmltk::backend::models::rfdetr {
/// Owns reusable CUDA storage for normalizing RGB image batches with explicit reader ordering.
class GpuBatchPreprocessor final {
public:
  /// Allocates positive-capacity NCHW output and a completion event for a fixed device, size and
  /// floating precision.
  GpuBatchPreprocessor(std::int64_t batch_capacity, int height, int width, int device_id,
                       at::ScalarType output_type);
  /// Waits for recorded work and retires storage if synchronization or event destruction fails.
  ~GpuBatchPreprocessor();
  /// Keeps the writable output and reader event exclusive to one preprocessor.
  GpuBatchPreprocessor(const GpuBatchPreprocessor&) = delete;
  /// Prevents copied ownership of in-flight preprocessing storage.
  GpuBatchPreprocessor& operator=(const GpuBatchPreprocessor&) = delete;
  /// Normalizes active images on the current stream into reusable output sized from the active
  /// count through the admitted capacity.
  [[nodiscard]] torch::Tensor run(
      const mmltk::backend::data::Batch& batch, std::int64_t output_batch_size = 0,
      const std::function<std::span<float>(std::size_t)>& retained = {});
  /// Borrows a positive prefix within capacity on the selected device and orders its next write
  /// after any recorded reader.
  [[nodiscard]] torch::Tensor acquire_output(std::int64_t output_batch_size, cudaStream_t stream);
  /// Records the last reader on the supplied stream before output reuse or destruction.
  void record_consumer(cudaStream_t stream);

  /// Reports the maximum number of images the allocated tensor can hold.
  [[nodiscard]] inline std::int64_t batch_capacity() const noexcept { return batch_capacity_; }

  /// Returns the scalar precision written by the normalization kernel.
  [[nodiscard]] inline at::ScalarType output_type() const noexcept { return output_type_; }

private:
  /// Keeps reusable output and its reader fence together for safe release or retirement.
  struct Resources final {
    /// Stores the full-capacity image tensor whose leading prefix callers borrow.
    torch::Tensor output;
    /// Marks completion of the last consumer that must precede a new producer.
    cudaEvent_t consumer_complete = nullptr;
  };

  /// Retires shared resources on CUDA failure before reporting the failed operation.
  void Check(cudaError_t status, const char* operation);
  /// Reserves terminal custody for output whose safe reuse cannot be established.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Owns the current allocation and event until cleanup or terminal transfer.
  std::shared_ptr<Resources> resources_ = std::make_shared<Resources>();
  /// Bounds every acquired output prefix in images.
  std::int64_t batch_capacity_ = 0;
  /// Fixes the number of pixel rows per normalized image.
  int height_ = 0;
  /// Fixes the number of pixel columns per normalized image.
  int width_ = 0;
  /// Identifies the CUDA device owning both the output and completion event.
  int device_id_ = -1;
  /// Determines the destination element type and matching GPU conversion.
  at::ScalarType output_type_ = at::kFloat;
  /// Remembers the last writing stream for teardown without a recorded reader.
  cudaStream_t producer_stream_ = nullptr;
  /// Requires the next writer to wait on the last recorded consumer event.
  bool consumer_pending_ = false;
  /// Distinguishes untouched storage from a buffer whose producer may still be active.
  bool has_run_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
