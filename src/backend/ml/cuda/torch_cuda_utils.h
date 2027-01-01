#pragma once
#include <c10/core/Device.h>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <cuda_runtime_api.h>
#include <cstdint>

namespace mmltk::backend::ml::cuda {
/// Uses LibTorch's device ordinal representation at CUDA API boundaries.
using TorchDeviceIndex = ::c10::DeviceIndex;
/// Restores the caller's CUDA device after scoped Torch work.
using TorchCudaDeviceGuard = ::c10::cuda::CUDAGuard;
/// Represents a CUDA stream paired with its owning Torch device.
using TorchCudaStream = ::c10::cuda::CUDAStream;
/// Temporarily selects a Torch stream and its associated device.
using TorchCudaStreamGuard = ::c10::cuda::CUDAStreamGuard;
/// Names the raw CUDA stream handle accepted by LibTorch's external stream adapter.
using TorchCudaStreamHandle = ::cudaStream_t;
/// Exposes the CPU device tag for host tensor construction.
using ::c10::kCPU;
/// Reads the stream currently selected by LibTorch on a device.
using ::c10::cuda::getCurrentCUDAStream;
/// Wraps a caller-owned CUDA stream for use by Torch.
using ::c10::cuda::getStreamFromExternal;
/// Acquires a stream from the LibTorch CUDA pool.
using ::c10::cuda::getStreamFromPool;
/// Narrow a device ordinal or throw if it lies outside the LibTorch index range.
[[nodiscard]] TorchDeviceIndex checked_device_index(int device_id);
/// Temporarily select the indexed device and acquire a pooled stream at the requested priority.
[[nodiscard]] TorchCudaStream get_priority_cuda_stream(TorchDeviceIndex device_index, int priority);
/// Check integer device range before acquiring a pooled stream at the requested priority.
[[nodiscard]] TorchCudaStream get_priority_cuda_stream(int device_id, int priority);
/// Return the current device-specific stream as a LibTorch object.
[[nodiscard]] TorchCudaStream current_torch_cuda_stream_object(TorchDeviceIndex device_index);
/// Wrap a numeric native stream handle without taking ownership of the stream.
[[nodiscard]] TorchCudaStream external_torch_cuda_stream(std::uintptr_t stream,
                                                         TorchDeviceIndex device_index);

/// Construct a CUDA device after checking its integer ordinal fits the Torch index type.
[[nodiscard]] inline c10::Device cuda_device(int device_id) {
  return {c10::kCUDA, checked_device_index(device_id)};
}
}  // namespace mmltk::backend::ml::cuda
