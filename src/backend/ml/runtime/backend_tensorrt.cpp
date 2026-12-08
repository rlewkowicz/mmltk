#include <NvInfer.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include "detail/tensorrt_engine_access.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
namespace mmltk::backend::ml::runtime {
namespace {
void destroy_execution_context(nvinfer1::IExecutionContext* pointer) noexcept { delete pointer; }
using ExecutionContextOwner = std::unique_ptr<nvinfer1::IExecutionContext, decltype(&destroy_execution_context)>;
// CLEANUP-IGNORE: This exhaustive TensorRT-to-runtime conversion owns a distinct external ABI boundary.
[[nodiscard]] RuntimeElementType runtime_element_type(const nvinfer1::DataType value) {
 switch (value) {
  case nvinfer1::DataType::kFLOAT: return RuntimeElementType::Float32;
  case nvinfer1::DataType::kHALF: return RuntimeElementType::Float16;
  case nvinfer1::DataType::kINT32: return RuntimeElementType::Int32;
  case nvinfer1::DataType::kINT64: return RuntimeElementType::Int64;
  case nvinfer1::DataType::kBOOL: return RuntimeElementType::Bool;
  default: throw std::runtime_error("unsupported TensorRT tensor element type");
 }
}
[[nodiscard]] RuntimeShape runtime_shape(const nvinfer1::Dims& dimensions) {
 if (dimensions.nbDims < 0 || dimensions.nbDims > static_cast<std::int32_t>(kMaximumRuntimeRank)) { throw std::runtime_error("TensorRT tensor rank exceeds the public bound"); }
 RuntimeShape shape{.rank = static_cast<std::uint8_t>(dimensions.nbDims)};
 std::copy_n(dimensions.d, dimensions.nbDims, shape.extents.begin());
 return shape;
}
[[nodiscard]] nvinfer1::Dims tensor_dimensions(const RuntimeShape& shape) {
 nvinfer1::Dims dimensions{};
 dimensions.nbDims = shape.rank;
 std::copy_n(shape.extents.begin(), shape.rank, dimensions.d);
 return dimensions;
}
[[nodiscard]] RuntimeModelInfo read_model_info(const TensorRtEngine& owner, const std::filesystem::path& model_path) {
 nvinfer1::ICudaEngine& native = detail::TensorRtEngineAccess::Get(owner);
 RuntimeModelInfo info{};
 info.model_path = model_path;
 for (std::int32_t index = 0; index < native.getNbIOTensors(); ++index) {
  const char* name = native.getIOTensorName(index);
  if (name == nullptr) { throw std::runtime_error("TensorRT exposed an unnamed model tensor"); }
  RuntimeTensorDescriptor descriptor{
   .name = name,
   .shape = runtime_shape(native.getTensorShape(name)),
   .element_type = runtime_element_type(native.getTensorDataType(name)),
  };
  if (native.getTensorIOMode(name) == nvinfer1::TensorIOMode::kINPUT) {
   if (!info.input.name.empty()) { throw std::runtime_error("runtime backend requires exactly one model input"); }
   info.input = std::move(descriptor);
   continue;
  }
  if (info.output_count == kMaximumRuntimeOutputs) { throw std::runtime_error("model output count exceeds the public runtime bound"); }
  info.outputs[info.output_count++] = std::move(descriptor);
 }
 if (info.input.name.empty()) { throw std::runtime_error("runtime backend requires exactly one model input"); }
 return info;
}
[[nodiscard]] TensorRtEngineOptions make_engine_options(const RuntimeBackendOptions& options) {
 TensorRtEngineOptions result{};
 result.device = options.device;
 // Preserve the request permission; TensorRT 11 builds the model's declared types.
 result.allow_fp16 = options.allow_fp16;
 result.allow_tf32 = options.allow_tf32;
 result.save_engine_path = options.save_compiled_model_path;
 result.serialized_engine_file=options.serialized_engine_file;
 return result;
}
class TensorRtSharedState final {
public:
 explicit TensorRtSharedState(const RuntimeBackendOptions& options)
     : engine_(options.prepared_engine ? options.prepared_engine : std::make_shared<TensorRtEngine>(options.model_path, make_engine_options(options))), model_info_(read_model_info(*engine_, options.model_path)), device_(options.device) {}
 [[nodiscard]] const TensorRtEngine& engine() const noexcept { return *engine_; }
 [[nodiscard]] const RuntimeModelInfo& model_info() const noexcept { return model_info_; }
 [[nodiscard]] std::int32_t device() const noexcept { return device_; }
 void Save(const std::filesystem::path& path) const {
  std::lock_guard lock(save_mutex_);
  engine_->Save(path);
 }

private:
 std::shared_ptr<const TensorRtEngine> engine_;
 RuntimeModelInfo model_info_;
 std::int32_t device_ = -1;
 mutable std::mutex save_mutex_;
};
class TensorRtRuntimeBackend final : public RuntimeBackend {
public:
 explicit TensorRtRuntimeBackend(std::shared_ptr<const TensorRtSharedState> shared, BorrowedCommandStream stream)
     : RuntimeBackend(shared->device(), stream), shared_(std::move(shared)), context_(nullptr, destroy_execution_context) {
  auto& engine = detail::TensorRtEngineAccess::Get(shared_->engine());
  shape_input_ = engine.isShapeInferenceIO(model_info().input.name.c_str());
  context_.reset(engine.createExecutionContext());
  if (context_ == nullptr) throw std::runtime_error("TensorRT failed to create an execution context");
 }
 [[nodiscard]] const RuntimeModelInfo& model_info() const noexcept override { return shared_->model_info(); }
 [[nodiscard]] std::shared_ptr<RuntimeBackend> MakeLane(BorrowedCommandStream stream) const override { return Own(std::make_unique<TensorRtRuntimeBackend>(shared_, stream)); }
 void SaveCompiledModel(const std::filesystem::path& path) const override { shared_->Save(path); }

private:
 [[nodiscard]] RawSubmission Submit(const RuntimeTensorBuffer& input, const std::span<RuntimeTensorBuffer> outputs, const RuntimeContinuation continuation) override {
  cuda_lane().Activate();
  const RuntimeModelInfo& info = shared_->model_info();
  // Only a fully issued submission establishes reusable context state. Any exception
  // leaves the next request responsible for restoring every shape and address.
  const bool reuse = std::exchange(bindings_valid_, false);
  const bool changed_shape = !reuse || input.shape != input_shape_;
  if (changed_shape && !context_->setInputShape(info.input.name.c_str(), tensor_dimensions(input.shape))) throw std::runtime_error("TensorRT failed to bind the model input");
  if ((!reuse || input_address_ != input.device_data) && !context_->setInputTensorAddress(info.input.name.c_str(), input.device_data))
   throw std::runtime_error("TensorRT failed to bind the model input");
  input_address_ = input.device_data;
  input_shape_ = input.shape;
  // This context has one fixed profile. Shape-tensor values can change in place.
  if (changed_shape || shape_input_) {
   if (context_->inferShapes(0, nullptr) != 0) throw std::runtime_error("TensorRT model shapes are not fully specified");
   for (std::size_t i = 0; i < outputs.size(); ++i) resolved_shapes_[i] = runtime_shape(context_->getTensorShape(info.outputs[i].name.c_str()));
  }
  for (std::size_t i = 0; i < outputs.size(); ++i) static_cast<void>(validate_runtime_tensor_buffer(info.outputs[i], outputs[i], &resolved_shapes_[i]));
  for (std::size_t i = 0; i < outputs.size(); ++i) {
   outputs[i].shape = resolved_shapes_[i];
   if ((!reuse || output_addresses_[i] != outputs[i].device_data) && !context_->setOutputTensorAddress(info.outputs[i].name.c_str(), outputs[i].device_data))
    throw std::runtime_error("TensorRT failed to bind a model output");
   output_addresses_[i] = outputs[i].device_data;
  }
  if (!context_->enqueueV3(reinterpret_cast<cudaStream_t>(cuda_lane().native_stream()))) throw std::runtime_error("TensorRT enqueueV3 failed");
  cuda_lane().Record(continuation);
  bindings_valid_ = true;
  return cuda_lane().Receipt(outputs.size());
 }
 [[nodiscard]] RuntimeStatus ReleaseBackendResources() noexcept override {
  context_.reset();
  return kRuntimeSuccess;
 }
 std::shared_ptr<const TensorRtSharedState> shared_;
 ExecutionContextOwner context_;
 RuntimeShape input_shape_{};
 std::array<RuntimeShape, kMaximumRuntimeOutputs> resolved_shapes_{};
 void* input_address_{};
 std::array<void*, kMaximumRuntimeOutputs> output_addresses_{};
 bool shape_input_ = false;
 bool bindings_valid_ = false;
};
}  // namespace
[[nodiscard]] std::shared_ptr<RuntimeBackend> make_runtime_backend(const RuntimeBackendOptions& options) {
 if (options.serialized_engine_file && (options.kind!=RuntimeBackendKind::TensorRt || options.prepared_engine))
  throw std::invalid_argument("serialized engine evidence requires a TensorRT file load");
 if (options.onnx_bytes && (options.kind!=RuntimeBackendKind::Onnx || options.onnx_bytes->empty()))
  throw std::invalid_argument("admitted ONNX bytes require an ONNX runtime lane");
 if (options.prepared_engine && (options.kind != RuntimeBackendKind::TensorRt || options.prepared_engine->cancelled() ||
     options.prepared_engine->device() != options.device || options.prepared_engine->model_path() != options.model_path))
  throw std::invalid_argument("prepared TensorRT engine differs from the requested runtime lane");
 switch (options.kind) {
  case RuntimeBackendKind::Onnx: return make_onnx_runtime_backend(options);
  case RuntimeBackendKind::TensorRt: return RuntimeBackend::Own(std::make_unique<TensorRtRuntimeBackend>(std::make_shared<const TensorRtSharedState>(options), options.command_stream));
 }
 throw std::invalid_argument("invalid runtime backend kind");
}
}  // namespace mmltk::backend::ml::runtime
