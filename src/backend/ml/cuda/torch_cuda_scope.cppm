module;
#include <c10/core/ScalarType.h>
#include <cstdint>
#include <functional>
#include <type_traits>
/// Exports synchronous callback scopes for LibTorch work on an explicitly selected CUDA stream.
export module mmltk.backend.ml.cuda.torch_scope;

export namespace mmltk::backend::ml::cuda {
/// Groups device and stream selection with optional inference and mixed precision modes.
struct TorchCudaExecutionOptions final {
  /// Requires a nonnegative device representable by the LibTorch device index.
  std::int32_t device = -1;
  /// Carries a native stream handle with zero selecting the device's default stream.
  std::uintptr_t stream = 0U;
  /// Selects LibTorch inference mode for the callback's duration.
  bool inference_mode = false;
  /// Enables CUDA autocast and its cache within the callback.
  bool autocast = false;
  /// Accepts float, half or bfloat16 as the requested scalar type.
  c10::ScalarType precision = c10::ScalarType::Float;
};

/// Invoke required borrowed work synchronously on the selected stream and restore the previous
/// device and stream on exit. Check nullable function pointers before borrowing them.
void run_on_torch_cuda_stream(std::int32_t device, std::uintptr_t stream,
                              std::function_ref<void()> work);
/// Run the callback synchronously under the requested guards, rejecting unsupported precision
/// before invoking work.
void run_with_torch_cuda_scope(const TorchCudaExecutionOptions& options,
                               std::function_ref<void()> work);
/// Reject raw pointer callbacks so callers establish a non-null callable before entering the stream
/// scope.
template <class Work>
  requires std::is_pointer_v<std::remove_reference_t<Work>>
void run_on_torch_cuda_stream(std::int32_t, std::uintptr_t, Work&&) = delete;
/// Disallow direct pointer conversion to the required callback for scoped execution.
template <class Work>
  requires std::is_pointer_v<std::remove_reference_t<Work>>
void run_with_torch_cuda_scope(const TorchCudaExecutionOptions&, Work&&) = delete;
/// Return the current LibTorch stream handle for a valid device while restoring the prior device.
[[nodiscard]] std::uintptr_t current_torch_cuda_stream(std::int32_t device);
}  // namespace mmltk::backend::ml::cuda
