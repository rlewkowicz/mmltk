#include "onnx_cuda_session.h"
#include <array>
#include <memory>
#include <string>
#include <utility>

namespace mmltk::backend::ml::runtime {
void configure_onnx_cuda_session(Ort::SessionOptions& session, int device, cudaStream_t stream,
                                 bool tf32, std::optional<bool> graph) {
  session.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
  session.SetIntraOpNumThreads(1);
  session.SetInterOpNumThreads(1);
  const auto& api = Ort::GetApi();
  OrtCUDAProviderOptionsV2* provider = nullptr;
  Ort::ThrowOnError(api.CreateCUDAProviderOptions(&provider));
  const std::unique_ptr<OrtCUDAProviderOptionsV2, decltype(api.ReleaseCUDAProviderOptions)>
      cuda_options(provider, api.ReleaseCUDAProviderOptions);
  const auto device_id = std::to_string(device);
  const std::array<const char*, 4> keys{"device_id", "do_copy_in_default_stream", "use_tf32",
                                        "enable_cuda_graph"};
  const std::array<const char*, 4> values{device_id.c_str(), "1", tf32 ? "1" : "0",
                                          graph.value_or(false) ? "1" : "0"};
  Ort::ThrowOnError(api.UpdateCUDAProviderOptions(cuda_options.get(), keys.data(), values.data(),
                                                  graph ? keys.size() : keys.size() - 1));
  Ort::ThrowOnError(
      api.UpdateCUDAProviderOptionsWithValue(cuda_options.get(), "user_compute_stream", stream));
  session.AppendExecutionProvider_CUDA_V2(*cuda_options);
}

void configure_onnx_async_run(Ort::RunOptions& run) {
  run.AddConfigEntry("disable_synchronize_execution_providers", "1");
}

void configure_onnx_cuda(Ort::SessionOptions& session, Ort::RunOptions& run, int device,
                         cudaStream_t stream, bool tf32) {
  configure_onnx_cuda_session(session, device, stream, tf32);
  configure_onnx_async_run(run);
}

OnnxCudaSession::OnnxCudaSession(Ort::Session session, int device, cudaStream_t stream) noexcept
    : device_(device), stream_(stream), session_(std::move(session)) {
}

void OnnxCudaSession::retain_pinned_allocator() {
  if (!pinned_allocator_) {
    const Ort::MemoryInfo pinned("CudaPinned", OrtArenaAllocator, device_, OrtMemTypeCPUOutput);
    pinned_allocator_.emplace(*session_, pinned);
  }
}

cudaError_t OnnxCudaSession::retire(std::function_ref<void() noexcept> release_bindings) {
  if (session_) {
    // A partially admitted session may still need its first successful allocator acquisition.
    retain_pinned_allocator();
    release_bindings();
    session_.reset();
  }
  if (!pinned_allocator_)
    return cudaSuccess;
  // Session destruction can enqueue deferred CPU frees on the admitted stream.
  const auto status = cudaStreamSynchronize(stream_);
  if (status == cudaSuccess)
    pinned_allocator_.reset();
  return status;
}
}  // namespace mmltk::backend::ml::runtime
