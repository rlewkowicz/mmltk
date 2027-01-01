module;
#include <c10/core/ScalarType.h>
#include <cstdint>
#include <functional>
#include <c10/core/InferenceMode.h>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <stdexcept>
#include "torch_cuda_utils.h"
#include "torch_autocast_scope.h"
module mmltk.backend.ml.cuda.torch_scope;

namespace mmltk::backend::ml::cuda {
namespace {
/// Reject a negative execution device before narrowing to LibTorch's index range.
[[nodiscard]] c10::DeviceIndex execution_device_index(const std::int32_t device) {
  if (device < 0) {
    throw std::invalid_argument("LibTorch CUDA stream scope requires a valid device");
  }
  return checked_device_index(device);
}

/// Resolve a default or external stream after ensuring a driver context exists even on a fresh
/// worker.
[[nodiscard]] c10::cuda::CUDAStream torch_stream(const std::uintptr_t stream,
                                                 const c10::DeviceIndex device_index) {
  // A same-device CUDAGuard may leave a fresh worker without a driver
  // context, especially once LibTorch has initialized its stream tables.
  // Pinned host work needs that context before the first tensor allocation.
  CUcontext current{};
  const auto context_status = cuCtxGetCurrent(&current);
  if (context_status != CUDA_SUCCESS && context_status != CUDA_ERROR_NOT_INITIALIZED)
    throw std::runtime_error("failed to inspect LibTorch CUDA execution context");
  if (current == nullptr) {
    const auto status = cudaSetDevice(device_index);
    if (status != cudaSuccess)
      throw std::runtime_error(cudaGetErrorString(status));
  }
  if (stream == 0U) {
    return c10::cuda::getDefaultCUDAStream(device_index);
  }
  return external_torch_cuda_stream(stream, device_index);
}

/// Restores the previous stream before releasing its enclosing device guard.
struct StreamScope {
  /// Selects the target device before resolving the requested stream.
  TorchCudaDeviceGuard device;
  /// Keeps the chosen CUDA stream current while the callback executes.
  TorchCudaStreamGuard stream;

  /// Enter the device first and then bind the default or supplied native handle.
  StreamScope(TorchDeviceIndex index, std::uintptr_t handle)
      : device(index), stream(torch_stream(handle, index)) {}
};
}  // namespace

void run_on_torch_cuda_stream(const std::int32_t device, const std::uintptr_t stream,
                              std::function_ref<void()> work) {
  const StreamScope scope(execution_device_index(device), stream);
  work();
}

void run_with_torch_cuda_scope(const TorchCudaExecutionOptions& options,
                               std::function_ref<void()> work) {
  const StreamScope scope(execution_device_index(options.device), options.stream);
  c10::InferenceMode inference_mode{options.inference_mode};
  const auto precision = options.precision;
  if (precision != c10::ScalarType::Float && precision != c10::ScalarType::Half &&
      precision != c10::ScalarType::BFloat16)
    throw std::invalid_argument("invalid LibTorch CUDA precision");
  TorchAutocastScope autocast_scope{options.autocast, precision};
  work();
}

std::uintptr_t current_torch_cuda_stream(const std::int32_t device) {
  const auto device_index = execution_device_index(device);
  c10::cuda::CUDAGuard device_guard{device_index};
  return reinterpret_cast<std::uintptr_t>(current_torch_cuda_stream_object(device_index).stream());
}
}  // namespace mmltk::backend::ml::cuda
