#include <cuda_runtime.h>
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "backend_factory.h"
#include "onnx_cuda_session.h"
#include "onnx_environment.h"
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::ml::runtime {
namespace {
/// Translate the element type for tensor binding. Reject unknown runtime values.
[[nodiscard]] constexpr ONNXTensorElementDataType onnx_element_type(
    const RuntimeElementType value) {
  switch (value) {
    case RuntimeElementType::Float16:
      return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
    case RuntimeElementType::Float32:
      return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
    case RuntimeElementType::Int32:
      return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32;
    case RuntimeElementType::Int64:
      return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
    case RuntimeElementType::Bool:
      return ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL;
  }
  throw std::runtime_error("invalid runtime tensor element type");
}

/// Invert the checked element mapping, rejecting ONNX types with no native representation.
[[nodiscard]] RuntimeElementType runtime_element_type(ONNXTensorElementDataType value) {
  static constexpr auto mapping = [] consteval {
    std::array<ONNXTensorElementDataType, kRuntimeElements.size()> values{};
    for (auto entry : frameworks::reflection::enum_entries<RuntimeElementType>()) {
      const auto mapped = onnx_element_type(entry.value);
      if (std::ranges::contains(values, mapped))
        throw "ambiguous ONNX tensor element mapping";
      values[std::to_underlying(entry.value)] = mapped;
    }
    return values;
  }();
  const auto it = std::ranges::find(mapping, value);
  if (it == mapping.end())
    throw std::runtime_error("unsupported ONNX Runtime tensor element type");
  return static_cast<RuntimeElementType>(it - mapping.begin());
}

/// Retain an ONNX wrapper for storage borrowed from a caller. Keep the storage alive through use.
struct BoundTensor final {
  /// Last descriptor wrapped by this binding, including device address, extent and scalar type.
  RuntimeTensorBuffer buffer{};
  /// Tensor wrapper sharing the caller's external device storage.
  Ort::Value value{nullptr};

  /// Recreate the ONNX view only when the descriptor changes.
  /// @return Whether the caller needs to bind the replacement view.
  bool Update(const RuntimeTensorBuffer& next, const Ort::MemoryInfo& memory) {
    if (buffer == next)
      return false;
    const auto shape = next.shape.active();
    value = Ort::Value::CreateTensor(memory, next.device_data, next.capacity_bytes, shape.data(),
                                     shape.size(), onnx_element_type(next.element_type));
    buffer = next;
    return true;
  }
};

/// Run one admitted ONNX session on its CUDA lane with reusable external tensor bindings.
class OnnxRuntimeBackend final : public RuntimeBackend {
public:
  /// Install close ownership before admitting the model. If admission and cleanup both fail,
  /// report the cleanup status with the original failure context.
  [[nodiscard]] static std::shared_ptr<RuntimeBackend> Create(RuntimeBackendOptions options) {
    auto native = std::unique_ptr<OnnxRuntimeBackend>(new OnnxRuntimeBackend(std::move(options)));
    auto& backend = *native;
    auto owner = Own(std::move(native));
    try {
      backend.Admit();
    } catch (const std::exception& error) {
      const auto status = owner->Close();
      if (status != kRuntimeSuccess)
        throw CudaOperationError{status,
                                 std::string("ONNX lane admission cleanup after ") + error.what()};
      throw;
    }
    return owner;
  }

private:
  /// Prepare the environment and device memory descriptor before opening the model.
  explicit OnnxRuntimeBackend(RuntimeBackendOptions options)
      : RuntimeBackend(options.device, options.command_stream),
        environment_(ORT_LOGGING_LEVEL_WARNING, "mmltk_runtime"),
        options_(std::move(options)),
        cuda_memory_("Cuda", OrtArenaAllocator, options_.device, OrtMemTypeDefault) {}

  /// Require a model path even when loading bytes. Configure the caller's CUDA stream,
  /// retain the pinned allocator and discover whether the input can stay on this device.
  void Admit() {
    if (options_.model_path.empty()) {
      throw std::invalid_argument("ONNX runtime model path is empty");
    }
    const auto stream = reinterpret_cast<cudaStream_t>(cuda_lane().native_stream());
    configure_onnx_cuda(session_options_, run_options_, options_.device, stream,
                        options_.allow_tf32);
    auto session =
        options_.onnx_bytes
            ? Ort::Session(environment_.get(), options_.onnx_bytes->data(),
                           options_.onnx_bytes->size(), session_options_)
            : Ort::Session(environment_.get(), options_.model_path.c_str(), session_options_);
    session_.emplace(std::move(session), options_.device, stream);
    session_->retain_pinned_allocator();
    binding_.emplace(session_->get());
    ReadModelInfo();
    // BindInput may copy the pixels when a graph consumes its input on another device.
    // Refresh that feed even when the caller reuses the same CUDA tensor.
    const auto placement = session_->get().GetMemoryInfoForInputs();
    if (placement.size() == 1 && placement.front()) {
      const auto& input = placement.front();
      input_on_device_ = input.GetDeviceType() == cuda_memory_.GetDeviceType() &&
                         input.GetVendorId() == cuda_memory_.GetVendorId() &&
                         input.GetDeviceId() == options_.device &&
                         input.GetDeviceMemoryType() == cuda_memory_.GetDeviceMemoryType();
    }
  }

  /// Borrow the descriptors copied from the admitted model for the backend's lifetime.
  [[nodiscard]] const RuntimeModelInfo& model_info() const noexcept override { return info_; }

  /// Submit borrowed CUDA buffers, refreshing inputs consumed off-device on every run.
  /// Only reuse bindings after a successful lane recording. On failure wait for physical
  /// settlement before the next attempt reconstructs them.
  [[nodiscard]] RawSubmission Submit(const RuntimeTensorBuffer& input,
                                     const std::span<RuntimeTensorBuffer> outputs,
                                     const RuntimeContinuation continuation,
                                     RuntimeExecutionPurpose) override {
    cuda_lane().Activate();
    if (!std::exchange(bindings_valid_, false)) {
      // Run only re-admits this lane after the failed submission physically settled.
      ClearBindings();
      binding_.emplace(session_->get());
    }
    if (input_binding_.Update(input, cuda_memory_) || !input_on_device_) {
      // A CPU-only plan may copy on the default stream. A mixed plan may copy
      // asynchronously on the configured CUDA stream before CPU execution.
      if (!input_on_device_)
        cuda_lane().Synchronize();
      binding_->BindInput(info_.input.name.c_str(), input_binding_.value);
      if (!input_on_device_)
        cuda_lane().Synchronize();
    }
    for (std::size_t i = 0; i < outputs.size(); ++i) {
      if (output_bindings_[i].Update(outputs[i], cuda_memory_))
        binding_->BindOutput(info_.outputs[i].name.c_str(), output_bindings_[i].value);
    }
    if (continuation.timing)
      DetectorExecution::Stamp(command_stream().native_handle, continuation.timing->begin_ns);
    session_->get().Run(run_options_, *binding_);
    // CLEANUP-IGNORE: Provider-local binding validity commits between shared lane recording and receipt; it cannot move into the CUDA lane owner.
    cuda_lane().Record(continuation);
    bindings_valid_ = true;
    return cuda_lane().Receipt(outputs.size());
  }

  /// Clear bindings during session retirement and propagate the retirement status.
  /// Trace before_session before clearing and after_session only after successful reset.
  /// A thrown retirement error maps to cudaErrorUnknown. An absent session is already released.
  [[nodiscard]] RuntimeStatus ReleaseBackendResources() noexcept override {
    if (!session_)
      return kRuntimeSuccess;
    try {
      const auto status = session_->retire([&]() noexcept {
        mmltk::common::logging::trace([&](auto& logger) {
          logger.trace(
              "event=onnx.runtime.release phase=before_session stream={} status={} last_error={}",
              cuda_lane().native_stream(),
              static_cast<int>(
                  cudaStreamQuery(reinterpret_cast<cudaStream_t>(cuda_lane().native_stream()))),
              static_cast<int>(cudaPeekAtLastError()));
        });
        ClearBindings();
      });
      if (status != cudaSuccess)
        return static_cast<RuntimeStatus>(status);
    } catch (...) {
      return cudaErrorUnknown;
    }  // ORT exposes no CUDA status for a refused allocator.
    session_.reset();
    mmltk::common::logging::trace([&](auto& logger) {
      logger.trace(
          "event=onnx.runtime.release phase=after_session stream={} status={} last_error={}",
          cuda_lane().native_stream(),
          static_cast<int>(
              cudaStreamQuery(reinterpret_cast<cudaStream_t>(cuda_lane().native_stream()))),
          static_cast<int>(cudaPeekAtLastError()));
    });
    return kRuntimeSuccess;
  }

  /// Open an independent session with the same model options on a borrowed command stream.
  [[nodiscard]] std::shared_ptr<RuntimeBackend> MakeLane(
      BorrowedCommandStream command_stream) const override {
    auto options = options_;
    options.command_stream = command_stream;
    return Create(std::move(options));
  }

  /// Reject artifact requests because this backend produces no compiled model.
  void SaveCompiledModel(const std::filesystem::path&) const override {
    throw std::logic_error("ONNX Runtime does not produce a compiled model artifact");
  }

  /// Release the I/O binding and external tensor wrappers before retiring the session.
  void ClearBindings() noexcept {
    binding_.reset();
    input_binding_ = {};
    for (std::size_t i = 0; i < info_.output_count; ++i)
      output_bindings_[i] = {};
  }

  /// Copy owned tensor names, shapes and types. Require one input and bounded output count.
  void ReadModelInfo() {
    Ort::AllocatorWithDefaultOptions allocator;
    auto& session = session_->get();
    if (session.GetInputCount() != 1U) {
      throw std::runtime_error("runtime backend requires exactly one model input");
    }
    const auto input_name = session.GetInputNameAllocated(0U, allocator);
    const auto input_info = session.GetInputTypeInfo(0U);
    const auto input_type = input_info.GetTensorTypeAndShapeInfo();
    info_.model_path = options_.model_path;
    info_.input = RuntimeTensorDescriptor{
      .name = input_name.get(),
      .shape = RuntimeShape::From(input_type.GetShape()),
      .element_type = runtime_element_type(input_type.GetElementType()),
    };
    const auto output_count = session.GetOutputCount();
    if (output_count > info_.outputs.size()) {
      throw std::runtime_error("model output count exceeds the public runtime bound");
    }
    info_.output_count = output_count;
    for (std::size_t index = 0U; index < info_.output_count; ++index) {
      const auto name = session.GetOutputNameAllocated(index, allocator);
      const auto output_info = session.GetOutputTypeInfo(index);
      const auto type = output_info.GetTensorTypeAndShapeInfo();
      info_.outputs[index] = RuntimeTensorDescriptor{
        .name = name.get(),
        .shape = RuntimeShape::From(type.GetShape()),
        .element_type = runtime_element_type(type.GetElementType()),
      };
    }
  }

  /// Keep the ONNX environment alive until the session and its bindings are gone.
  OnnxEnvironment environment_;
  /// Preserve device, stream and model options for independent lane creation.
  RuntimeBackendOptions options_;
  /// Descriptors resolved once during model admission.
  RuntimeModelInfo info_;
  /// Provider configuration used to construct the CUDA session.
  Ort::SessionOptions session_options_;
  /// Memory location advertised for external tensor views on the selected CUDA device.
  Ort::MemoryInfo cuda_memory_;
  /// Per-run settings configured alongside the session's CUDA provider.
  Ort::RunOptions run_options_;
  /// Active session and pinned allocator, released together after successful retirement.
  std::optional<OnnxCudaSession> session_;
  /// True only when the sole input's declared placement matches this lane's CUDA memory.
  bool input_on_device_{};
  /// Clear during submission so a failed attempt forces a complete rebind on the next run.
  bool bindings_valid_ = true;
  /// Reusable view of the caller's latest input buffer.
  BoundTensor input_binding_;
  /// Bounded external output views in the admitted model's output order.
  std::array<BoundTensor, kMaximumRuntimeOutputs> output_bindings_{};
  /// Named tensor bindings associated with the current session, rebuilt after a failed submission.
  std::optional<Ort::IoBinding> binding_;
};
}  // namespace

[[nodiscard]] std::shared_ptr<RuntimeBackend> make_onnx_runtime_backend(
    const RuntimeBackendOptions& options) {
  return OnnxRuntimeBackend::Create(options);
}
}  // namespace mmltk::backend::ml::runtime
