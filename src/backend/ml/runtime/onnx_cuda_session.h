#pragma once
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <functional>
#include <optional>

namespace mmltk::backend::ml::runtime {
/// Attach CUDA provider options for the device, user stream, TF32 policy and optional graph
/// selection.
void configure_onnx_cuda_session(Ort::SessionOptions&, int device, cudaStream_t user_stream,
                                 bool tf32, std::optional<bool> graph = {});
/// Disable automatic provider synchronization so callers own completion ordering.
void configure_onnx_async_run(Ort::RunOptions&);
/// Configure a CUDA session and asynchronous runs together for a borrowed stream.
void configure_onnx_cuda(Ort::SessionOptions&, Ort::RunOptions&, int device,
                         cudaStream_t user_stream, bool tf32);

/// Retain the session until retirement succeeds or custody transfers, with stream, bindings and
/// external tensors owned by the caller.
class OnnxCudaSession final {
public:
  /// Take ownership of the session and remember its device and borrowed stream.
  OnnxCudaSession(Ort::Session session, int device, cudaStream_t stream) noexcept;
  /// Keep the session and pinned allocator under a single retirement owner.
  OnnxCudaSession(const OnnxCudaSession&) = delete;
  /// Disallow assignment over resources that could still have pending callbacks.
  OnnxCudaSession& operator=(const OnnxCudaSession&) = delete;

  /// Borrow the installed session before retirement begins.
  [[nodiscard]] Ort::Session& get() noexcept { return *session_; }

  /// Acquire the session's pinned CPU output allocator once and propagate acquisition errors.
  void retain_pinned_allocator();
  /// After physical settlement release bindings and the session, preserving the session on
  /// allocator error and the allocator on stream wait failure.
  [[nodiscard]] cudaError_t retire(std::function_ref<void() noexcept> release_bindings);

private:
  /// Selects the CUDA device for pinned output allocation.
  int device_;
  /// Borrows the stream that may receive deferred frees during session destruction.
  cudaStream_t stream_;
  /// Keeps pinned memory management alive until deferred callbacks have completed.
  std::optional<Ort::Allocator> pinned_allocator_;
  /// Holds the admitted ONNX session until the retirement callback releases its bindings.
  std::optional<Ort::Session> session_;
};
}  // namespace mmltk::backend::ml::runtime
