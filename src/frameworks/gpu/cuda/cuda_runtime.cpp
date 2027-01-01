#include <cuda_runtime_api.h>
#include "pch_std.h"
#include "cuda_device_scope.h"
#include "cuda_error.h"
#include "cuda_priority.h"
#include "opaque_cuda_memory.h"

namespace mmltk::frameworks::gpu {
namespace {
/// Write the runtime's selected ordinal through the device API callback.
cudaError_t runtime_get_device(void*, int* device) noexcept {
  return cudaGetDevice(device);
}

/// Select the requested runtime ordinal and propagate CUDA's result unchanged.
cudaError_t runtime_set_device(void*, const int device) noexcept {
  return cudaSetDevice(device);
}
}  // namespace

void ensure_cuda_ok(const cudaError_t status, const char* context) {
  if (status != cudaSuccess) {
    throw CudaError(status, context);
  }
}

void ensure_cuda_driver_ok(const CUresult status, const char* operation, const char* fallback) {
  if (status == CUDA_SUCCESS)
    return;
  const char* detail = nullptr;
  (void)cuGetErrorString(status, &detail);
  throw std::runtime_error(std::string(operation) + ": " + (detail ? detail : fallback));
}

int current_cuda_highest_stream_priority() {
  int least_priority = 0;
  int greatest_priority = 0;
  const cudaError_t status = cudaDeviceGetStreamPriorityRange(&least_priority, &greatest_priority);
  ensure_cuda_ok(status, "cudaDeviceGetStreamPriorityRange");
  return greatest_priority;
}

cudaError_t cuda_stream_create_with_highest_priority(cudaStream_t* stream,
                                                     const unsigned int flags) noexcept {
  int least_priority = 0;
  int greatest_priority = 0;
  const cudaError_t status = cudaDeviceGetStreamPriorityRange(&least_priority, &greatest_priority);
  if (status != cudaSuccess)
    return status;
  return cudaStreamCreateWithPriority(stream, flags, greatest_priority);
}

CUresult import_opaque_cuda_memory(mmltk::common::io::ScopedFd& opaque, std::size_t bytes,
                                   bool dedicated, CUexternalMemory& memory) noexcept {
  if (!bytes || opaque.get() < 0 || memory)
    return CUDA_ERROR_INVALID_VALUE;
  CUDA_EXTERNAL_MEMORY_HANDLE_DESC descriptor{};
  descriptor.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
  descriptor.handle.fd = opaque.get();
  descriptor.size = bytes;
  descriptor.flags = dedicated ? CUDA_EXTERNAL_MEMORY_DEDICATED : 0U;
  const auto status = cuImportExternalMemory(&memory, &descriptor);
  if (status == CUDA_SUCCESS)
    static_cast<void>(opaque.release());
  return status;
}

CudaDeviceApi cuda_runtime_device_api() noexcept {
  return {.get = runtime_get_device, .set = runtime_set_device};
}
}  // namespace mmltk::frameworks::gpu
