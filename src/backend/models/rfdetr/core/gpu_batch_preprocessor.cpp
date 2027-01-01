#include "gpu_batch_preprocessor.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "backend/data/loading/compiled_slice.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/dataset_loader.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <cuda_runtime_api.h>
#include "backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "pch_std.h"

// CLEANUP-IGNORE: These local aliases name the shared CUDA helpers; they contain no duplicated algorithm.
namespace mmltk::backend::models::rfdetr {
/// Validates the preprocessing device ordinal before passing it to Torch.
using mmltk::backend::ml::cuda::checked_device_index;
/// Resolves the current Torch stream used for normalization on the selected device.
using mmltk::backend::ml::cuda::current_torch_cuda_stream_object;
/// Restores the caller’s CUDA device after preprocessing operations.
using mmltk::backend::ml::cuda::TorchCudaDeviceGuard;
/// Reports failed CUDA API calls with the preprocessing operation that failed.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
/// Rejects invalid batch or storage conditions with the supplied argument diagnostic.
void require(bool condition, std::string_view message) {
  if (!condition)
    throw std::invalid_argument(std::string(message));
}

/// Maps float32, float16 and bfloat16 output types to normalization kernels and rejects other
/// types.
GpuPreprocessOutputType preprocess_output_type(const at::ScalarType output_type) {
  switch (output_type) {
    case at::kFloat:
      return GpuPreprocessOutputType::Float32;
    case at::kHalf:
      return GpuPreprocessOutputType::Float16;
    case torch::kBFloat16:
      return GpuPreprocessOutputType::BFloat16;
    default:
      require(false,
              "GPU batch preprocessing supports only FP32, FP16, and "
              "BF16 output");
  }
  return GpuPreprocessOutputType::Float32;
}
}  // namespace

GpuBatchPreprocessor::GpuBatchPreprocessor(const std::int64_t batch_capacity, const int height,
                                           const int width, const int device_id,
                                           const at::ScalarType output_type)
    : batch_capacity_(batch_capacity),
      height_(height),
      width_(width),
      device_id_(device_id),
      output_type_(output_type) {
  require(batch_capacity_ > 0 && height_ > 0 && width_ > 0,
          "invalid GPU preprocessing tensor shape");
  (void)preprocess_output_type(output_type_);
  TorchCudaDeviceGuard device_guard(checked_device_index(device_id_));
  resources_->output = torch::empty({batch_capacity_, 3, height_, width_},
                                    torch::TensorOptions()
                                        .dtype(output_type_)
                                        .device(mmltk::backend::ml::cuda::cuda_device(device_id_)));
  if (auto* activity = ml::runtime::AnalysisActivity::current)
    ++activity->input_allocations;
  ensure_cuda_ok(cudaEventCreateWithFlags(&resources_->consumer_complete, cudaEventDisableTiming),
                 "cudaEventCreateWithFlags for GPU preprocessing consumer");
}

void GpuBatchPreprocessor::Check(cudaError_t status, const char* operation) {
  if (status != cudaSuccess && resources_)
    std::move(retirement_.lease)
        .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(resources_)), status);
  ensure_cuda_ok(status, operation);
}

GpuBatchPreprocessor::~GpuBatchPreprocessor() {
  if (!resources_)
    return;
  int previous = -1;
  auto status = cudaGetDevice(&previous);
  if (status == cudaSuccess && previous != device_id_)
    status = cudaSetDevice(device_id_);
  if (status == cudaSuccess && has_run_)
    status = consumer_pending_ ? cudaEventSynchronize(resources_->consumer_complete)
                               : cudaStreamSynchronize(producer_stream_);
  if (status == cudaSuccess && resources_->consumer_complete)
    status = cudaEventDestroy(resources_->consumer_complete);
  if (status != cudaSuccess)
    std::move(retirement_.lease)
        .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(resources_)), status);
  if (previous >= 0 && previous != device_id_)
    static_cast<void>(cudaSetDevice(previous));
}

torch::Tensor GpuBatchPreprocessor::run(
    const mmltk::backend::data::Batch& batch, std::int64_t output_batch_size,
    const std::function<std::span<float>(std::size_t)>& retained) {
  const auto active_batch_size = static_cast<std::int64_t>(batch.num_images);
  if (output_batch_size == 0) {
    output_batch_size = active_batch_size;
  }
  require(active_batch_size > 0 && active_batch_size <= output_batch_size,
          "GPU preprocessing requires a non-empty active batch within the output batch");
  require(batch.has_images(), "GPU preprocessing requires loader device images");
  const auto device_index = checked_device_index(device_id_);
  TorchCudaDeviceGuard device_guard(device_index);
  const auto stream = current_torch_cuda_stream_object(device_index).stream();
  auto output = acquire_output(output_batch_size, stream);
  if (batch.ranges) {
    batch.ranges->images(
        {batch.image_indices, batch.num_images}, stream,
        [&](std::size_t row, const data::CompiledSlice& slice) {
          if (retained) {
            auto storage = retained(row);
            if (!storage.empty())
              data::CompiledSourceReader::copy_output(slice, storage, stream);
          }
          const auto count =
              row + 1 == batch.num_images ? output_batch_size - static_cast<std::int64_t>(row) : 1;
          normalize_gpu_batch(nullptr, output[static_cast<std::int64_t>(row)].data_ptr(), 1, count,
                              height_, width_, preprocess_output_type(output_type_), stream, slice);
        },
        batch.stop);
  } else
    normalize_gpu_batch(batch.device_images, output.data_ptr(), active_batch_size,
                        output_batch_size, height_, width_, preprocess_output_type(output_type_),
                        stream);
  return output;
}

torch::Tensor GpuBatchPreprocessor::acquire_output(const std::int64_t output_batch_size,
                                                   cudaStream_t stream) {
  require(resources_ != nullptr, "GPU preprocessing has terminal custody");
  require(output_batch_size > 0 && output_batch_size <= batch_capacity_,
          "GPU preprocessing batch exceeds preallocated capacity");
  if (consumer_pending_) {
    Check(cudaStreamWaitEvent(stream, resources_->consumer_complete, 0),
          "cudaStreamWaitEvent for GPU preprocessing buffer reuse");
    if (auto* activity = ml::runtime::AnalysisActivity::current)
      ++activity->input_reuse_dependencies;
    consumer_pending_ = false;
  }
  producer_stream_ = stream;
  has_run_ = true;
  return output_batch_size == batch_capacity_ ? resources_->output
                                              : resources_->output.narrow(0, 0, output_batch_size);
}

void GpuBatchPreprocessor::record_consumer(cudaStream_t stream) {
  require(resources_ != nullptr, "GPU preprocessing has terminal custody");
  TorchCudaDeviceGuard device_guard(checked_device_index(device_id_));
  Check(cudaEventRecord(resources_->consumer_complete, stream),
        "cudaEventRecord for GPU preprocessing consumer");
  consumer_pending_ = true;
}
}  // namespace mmltk::backend::models::rfdetr
