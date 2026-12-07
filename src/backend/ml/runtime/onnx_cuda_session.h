#pragma once
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <functional>
#include <optional>

namespace mmltk::backend::ml::runtime {
void configure_onnx_cuda(Ort::SessionOptions&, Ort::RunOptions&, int device, cudaStream_t user_stream, bool tf32);

// The caller owns the admitted stream, its bindings and all external tensor storage.
// Retain this owner through a successful retire or transfer it into terminal custody.
class OnnxCudaSession final {
public:
 OnnxCudaSession(Ort::Session session, int device, cudaStream_t stream) noexcept;
 OnnxCudaSession(const OnnxCudaSession&) = delete;
 OnnxCudaSession& operator=(const OnnxCudaSession&) = delete;
 [[nodiscard]] Ort::Session& get() noexcept { return *session_; }
 void retain_pinned_allocator();
 // Call after issued work settles. A refused allocator leaves the session installed
 // and throws its ORT exception. A refused callback wait leaves the allocator installed.
 [[nodiscard]] cudaError_t retire(std::function_ref<void() noexcept> release_bindings);

private:
 int device_;
 cudaStream_t stream_;
 std::optional<Ort::Allocator> pinned_allocator_;
 std::optional<Ort::Session> session_;
};
}  // namespace mmltk::backend::ml::runtime
