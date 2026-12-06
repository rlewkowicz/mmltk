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
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/onnx_environment.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::ml::runtime {
namespace {
[[nodiscard]] RuntimeElementType runtime_element_type(const ONNXTensorElementDataType value) {
 switch (value) {
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT: return RuntimeElementType::Float32;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16: return RuntimeElementType::Float16;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32: return RuntimeElementType::Int32;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64: return RuntimeElementType::Int64;
  case ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL: return RuntimeElementType::Bool;
  default: throw std::runtime_error("unsupported ONNX Runtime tensor element type");
 }
}
[[nodiscard]] ONNXTensorElementDataType onnx_element_type(const RuntimeElementType value) {
 switch (value) {
  case RuntimeElementType::Float16: return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
  case RuntimeElementType::Float32: return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  case RuntimeElementType::Int32: return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32;
  case RuntimeElementType::Int64: return ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
  case RuntimeElementType::Bool: return ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL;
 }
 throw std::runtime_error("invalid runtime tensor element type");
}
[[nodiscard]] RuntimeShape runtime_shape(const std::vector<std::int64_t>& extents) {
 if (extents.size() > kMaximumRuntimeRank) { throw std::runtime_error("runtime tensor rank exceeds the public bound"); }
 RuntimeShape shape{.rank = static_cast<std::uint8_t>(extents.size())};
 std::copy(extents.begin(), extents.end(), shape.extents.begin());
 return shape;
}
[[nodiscard]] std::span<const std::int64_t> shape_extents(const RuntimeShape& shape) {
 if (shape.rank > kMaximumRuntimeRank) { throw std::invalid_argument("runtime tensor rank exceeds the public bound"); }
 return {shape.extents.data(), shape.rank};
}
// Ort::Value owns only a wrapper around the current caller's external storage.
struct BoundTensor final {
 RuntimeTensorBuffer buffer{};
 Ort::Value value{nullptr};

 bool Update(const RuntimeTensorBuffer& next, const Ort::MemoryInfo& memory) {
  if (buffer == next) return false;
  const auto shape = shape_extents(next.shape);
  value = Ort::Value::CreateTensor(memory, next.device_data, next.capacity_bytes, shape.data(), shape.size(), onnx_element_type(next.element_type));
  buffer = next;
  return true;
 }
};
class OnnxRuntimeBackend final : public RuntimeBackend {
public:
 [[nodiscard]] static std::shared_ptr<RuntimeBackend> Create(RuntimeBackendOptions options) {
  auto native = std::unique_ptr<OnnxRuntimeBackend>(new OnnxRuntimeBackend(std::move(options)));
  auto& backend = *native;
  auto owner = Own(std::move(native));
  try {
   backend.Admit();
  } catch (const std::exception& error) {
   const auto status = owner->Close();
   if (status != kRuntimeSuccess) throw CudaOperationError{status, std::string("ONNX lane admission cleanup after ") + error.what()};
   throw;
  }
  return owner;
 }

private:
 explicit OnnxRuntimeBackend(RuntimeBackendOptions options)
     : RuntimeBackend(options.device, options.command_stream), environment_(ORT_LOGGING_LEVEL_WARNING, "mmltk_runtime"), options_(std::move(options)),
       cuda_memory_("Cuda", OrtArenaAllocator, options_.device, OrtMemTypeDefault), pinned_memory_("CudaPinned", OrtArenaAllocator, options_.device, OrtMemTypeCPUOutput) {}
 void RetainPinnedAllocator() { pinned_allocator_.emplace(*session_, pinned_memory_); }
 void Admit() {
  if (options_.model_path.empty()) { throw std::invalid_argument("ONNX runtime model path is empty"); }
  session_options_.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
  session_options_.SetIntraOpNumThreads(1);
  session_options_.SetInterOpNumThreads(1);
  const auto& api = Ort::GetApi();
  OrtCUDAProviderOptionsV2* provider = nullptr;
  Ort::ThrowOnError(api.CreateCUDAProviderOptions(&provider));
  const std::unique_ptr<OrtCUDAProviderOptionsV2, decltype(api.ReleaseCUDAProviderOptions)> cuda_options(provider, api.ReleaseCUDAProviderOptions);
  const auto device = std::to_string(options_.device);
  const std::array<const char*, 3> keys{"device_id", "do_copy_in_default_stream", "use_tf32"};
  const std::array<const char*, 3> values{device.c_str(), "1", options_.allow_tf32 ? "1" : "0"};
  Ort::ThrowOnError(api.UpdateCUDAProviderOptions(cuda_options.get(), keys.data(), values.data(), keys.size()));
  Ort::ThrowOnError(api.UpdateCUDAProviderOptionsWithValue(cuda_options.get(), "user_compute_stream", reinterpret_cast<void*>(cuda_lane().native_stream())));
  session_options_.AppendExecutionProvider_CUDA_V2(*cuda_options);
  run_options_.AddConfigEntry("disable_synchronize_execution_providers", "1");
  session_.emplace(environment_.get(), options_.model_path.c_str(), session_options_);
  RetainPinnedAllocator();
  binding_.emplace(*session_);
  ReadModelInfo();
  // BindInput may copy the pixels when a graph consumes its input on another device.
  // Refresh that feed even when the caller reuses the same CUDA tensor.
  const auto placement = session_->GetMemoryInfoForInputs();
  if (placement.size() == 1 && placement.front()) {
   const auto& input = placement.front();
   input_on_device_ = input.GetDeviceType() == cuda_memory_.GetDeviceType() && input.GetVendorId() == cuda_memory_.GetVendorId() &&
                      input.GetDeviceId() == options_.device && input.GetDeviceMemoryType() == cuda_memory_.GetDeviceMemoryType();
  }
 }
 [[nodiscard]] const RuntimeModelInfo& model_info() const noexcept override { return info_; }
 [[nodiscard]] RawSubmission Submit(const RuntimeTensorBuffer& input, const std::span<RuntimeTensorBuffer> outputs, const RuntimeContinuation continuation) override {
  cuda_lane().Activate();
  if (!std::exchange(bindings_valid_, false)) {
   // Run only re-admits this lane after the failed submission physically settled.
   ClearBindings();
   binding_.emplace(*session_);
  }
  if (input_binding_.Update(input, cuda_memory_) || !input_on_device_) {
   // A CPU-only plan may copy on the default stream. A mixed plan may copy
   // asynchronously on the configured CUDA stream before CPU execution.
   if (!input_on_device_) cuda_lane().Synchronize();
   binding_->BindInput(info_.input.name.c_str(), input_binding_.value);
   if (!input_on_device_) cuda_lane().Synchronize();
  }
  for (std::size_t i = 0; i < outputs.size(); ++i) {
   if (output_bindings_[i].Update(outputs[i], cuda_memory_)) binding_->BindOutput(info_.outputs[i].name.c_str(), output_bindings_[i].value);
  }
  session_->Run(run_options_, *binding_);
  cuda_lane().Record(continuation);
  bindings_valid_ = true;
  return cuda_lane().Receipt(outputs.size());
 }
 [[nodiscard]] RuntimeStatus ReleaseBackendResources() noexcept override {
  if (session_) {
   if (!pinned_allocator_) {
    // Admission may have failed on its first attempt to retain the session's arena.
    try { RetainPinnedAllocator(); }
    catch (...) { return cudaErrorUnknown; }  // ORT exposes no CUDA status for a refused allocator.
   }
   mmltk::common::logging::trace([&](auto& logger) {
    logger.trace("event=onnx.runtime.release phase=before_session stream={} status={} last_error={}", cuda_lane().native_stream(),
     static_cast<int>(cudaStreamQuery(reinterpret_cast<cudaStream_t>(cuda_lane().native_stream()))), static_cast<int>(cudaPeekAtLastError()));
   });
   ClearBindings();
   session_.reset();
  }
  if (!pinned_allocator_) return kRuntimeSuccess;
  // Session destruction can enqueue deferred CPU frees. Keep its actual arena
  // alive until those callbacks finish, so its final cudaFreeHost runs here.
  const auto settled = cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(cuda_lane().native_stream()));
  if (settled != cudaSuccess) return static_cast<RuntimeStatus>(settled);
  pinned_allocator_.reset();
  mmltk::common::logging::trace([&](auto& logger) {
   logger.trace("event=onnx.runtime.release phase=after_session stream={} status={} last_error={}", cuda_lane().native_stream(),
    static_cast<int>(cudaStreamQuery(reinterpret_cast<cudaStream_t>(cuda_lane().native_stream()))), static_cast<int>(cudaPeekAtLastError()));
  });
  return kRuntimeSuccess;
 }
 [[nodiscard]] std::shared_ptr<RuntimeBackend> MakeLane(BorrowedCommandStream command_stream) const override {
  auto options = options_;
  options.command_stream = command_stream;
  return Create(std::move(options));
 }
 void SaveCompiledModel(const std::filesystem::path&) const override { throw std::logic_error("ONNX Runtime does not produce a compiled model artifact"); }

 void ClearBindings() noexcept {
  binding_.reset();
  input_binding_ = {};
  for (std::size_t i = 0; i < info_.output_count; ++i) output_bindings_[i] = {};
 }
 void ReadModelInfo() {
  Ort::AllocatorWithDefaultOptions allocator;
  if (session_->GetInputCount() != 1U) { throw std::runtime_error("runtime backend requires exactly one model input"); }
  const auto input_name = session_->GetInputNameAllocated(0U, allocator);
  const auto input_info = session_->GetInputTypeInfo(0U);
  const auto input_type = input_info.GetTensorTypeAndShapeInfo();
  info_.model_path = options_.model_path;
  info_.input = RuntimeTensorDescriptor{
   .name = input_name.get(),
   .shape = runtime_shape(input_type.GetShape()),
   .element_type = runtime_element_type(input_type.GetElementType()),
  };
  const auto output_count = session_->GetOutputCount();
  if (output_count > info_.outputs.size()) { throw std::runtime_error("model output count exceeds the public runtime bound"); }
  info_.output_count = output_count;
  for (std::size_t index = 0U; index < info_.output_count; ++index) {
   const auto name = session_->GetOutputNameAllocated(index, allocator);
   const auto output_info = session_->GetOutputTypeInfo(index);
   const auto type = output_info.GetTensorTypeAndShapeInfo();
   info_.outputs[index] = RuntimeTensorDescriptor{
    .name = name.get(),
    .shape = runtime_shape(type.GetShape()),
    .element_type = runtime_element_type(type.GetElementType()),
   };
  }
 }
 OnnxEnvironment environment_;
 RuntimeBackendOptions options_;
 RuntimeModelInfo info_;
 Ort::SessionOptions session_options_;
 Ort::MemoryInfo cuda_memory_;
 Ort::MemoryInfo pinned_memory_;
 Ort::RunOptions run_options_;
 std::optional<Ort::Allocator> pinned_allocator_;
 std::optional<Ort::Session> session_;
 bool input_on_device_{};
 bool bindings_valid_ = true;
 BoundTensor input_binding_;
 std::array<BoundTensor, kMaximumRuntimeOutputs> output_bindings_{};
 std::optional<Ort::IoBinding> binding_;
};
}  // namespace
[[nodiscard]] std::shared_ptr<RuntimeBackend> make_onnx_runtime_backend(const RuntimeBackendOptions& options) { return OnnxRuntimeBackend::Create(options); }
}  // namespace mmltk::backend::ml::runtime
