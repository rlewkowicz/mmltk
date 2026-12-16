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
 const detail::TensorRtEngineAccess access(owner);
 const auto& native = access.inspect();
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
 if (!native.isShapeInferenceIO(info.input.name.c_str())) {
  const auto& declared = info.input.shape;
  if (!std::ranges::contains(std::span(declared.extents).first(declared.rank), -1)) {
   info.input_profile = RuntimeInputProfile{declared, declared};
  } else {
   const auto name = info.input.name.c_str();
   const auto minimum = native.getProfileShape(name, 0, nvinfer1::OptProfileSelector::kMIN);
   const auto maximum = native.getProfileShape(name, 0, nvinfer1::OptProfileSelector::kMAX);
   if (minimum.nbDims == declared.rank && maximum.nbDims == declared.rank) info.input_profile = RuntimeInputProfile{runtime_shape(minimum), runtime_shape(maximum)};
  }
 }
 return info;
}
[[nodiscard]] TensorRtEngineOptions make_engine_options(const RuntimeBackendOptions& options) {
 TensorRtEngineOptions result{};
 result.device = options.device;
 // Preserve the request permission; TensorRT 11 builds the model's declared types.
 result.allow_fp16 = options.allow_fp16;
 result.allow_tf32 = options.allow_tf32;
 result.save_engine_path = options.save_compiled_model_path;
 result.serialized_engine_file = options.serialized_engine_file;
 return result;
}
class TensorRtSharedState final {
public:
 explicit TensorRtSharedState(const RuntimeBackendOptions& options)
     : engine_(options.prepared_engine ? options.prepared_engine : std::make_shared<TensorRtEngine>(options.model_path, make_engine_options(options))),
       model_info_(read_model_info(*engine_, options.model_path)),
       device_(options.device) {}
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
 explicit TensorRtRuntimeBackend(std::shared_ptr<const TensorRtSharedState> shared, BorrowedCommandStream stream) : RuntimeBackend(shared->device(), stream), shared_(std::move(shared)) {
  shape_input_ = detail::TensorRtEngineAccess(shared_->engine()).inspect().isShapeInferenceIO(model_info().input.name.c_str());
  const auto& profile = model_info().input_profile;
  const auto native_stream = Stream();
  if (profile && profile->minimum == profile->maximum && native_stream && native_stream != cudaStreamLegacy && native_stream != cudaStreamPerThread) {
   unsigned flags{};
   CudaOperationError::Check(cudaStreamGetFlags(native_stream, &flags), "inspect TensorRT execution stream");
   capture_available_ = (flags & cudaStreamNonBlocking) != 0;
  }
  CreateContext();
 }
 [[nodiscard]] const RuntimeModelInfo& model_info() const noexcept override { return shared_->model_info(); }
 [[nodiscard]] std::shared_ptr<RuntimeBackend> MakeLane(BorrowedCommandStream stream) const override { return Own(std::make_unique<TensorRtRuntimeBackend>(shared_, stream)); }
 [[nodiscard]] std::uintptr_t CapturedInference(const RuntimeTensorBuffer& input) const noexcept override {
  if (!bindings_valid_ || shape_input_ || !executable_ || input_address_ != input.device_data || input_shape_ != input.shape ||
      input.element_type != model_info().input.element_type) return 0;
  return reinterpret_cast<std::uintptr_t>(definition_);
 }
 void SaveCompiledModel(const std::filesystem::path& path) const override { shared_->Save(path); }

private:
 cudaStream_t Stream() const noexcept { return reinterpret_cast<cudaStream_t>(cuda_lane().native_stream()); }
 void CreateContext() { context_ = detail::TensorRtEngineAccess(shared_->engine(), &errors_).CreateContext(); }
 void Bind(const RuntimeTensorBuffer& input, std::span<RuntimeTensorBuffer> outputs, bool reuse) {
  const RuntimeModelInfo& info = shared_->model_info();
  const bool changed_shape = !reuse || input.shape != input_shape_;
  if (changed_shape && !context_->setInputShape(info.input.name.c_str(), tensor_dimensions(input.shape))) errors_.Check(false, "TensorRT failed to bind the model input");
  if ((!reuse || input_address_ != input.device_data) && !context_->setInputTensorAddress(info.input.name.c_str(), input.device_data)) errors_.Check(false, "TensorRT failed to bind the model input");
  input_address_ = input.device_data;
  input_shape_ = input.shape;
  // Shape-tensor values can change in place.
  if (changed_shape || shape_input_) {
   if (context_->inferShapes(0, nullptr) != 0) errors_.Check(false, "TensorRT model shapes are not fully specified");
   for (std::size_t i = 0; i < outputs.size(); ++i) resolved_shapes_[i] = runtime_shape(context_->getTensorShape(info.outputs[i].name.c_str()));
  }
  for (std::size_t i = 0; i < outputs.size(); ++i) static_cast<void>(validate_runtime_tensor_buffer(info.outputs[i], outputs[i], &resolved_shapes_[i]));
  for (std::size_t i = 0; i < outputs.size(); ++i) {
   outputs[i].shape = resolved_shapes_[i];
   if ((!reuse || output_addresses_[i] != outputs[i].device_data) && !context_->setOutputTensorAddress(info.outputs[i].name.c_str(), outputs[i].device_data))
    errors_.Check(false, "TensorRT failed to bind a model output");
   output_addresses_[i] = outputs[i].device_data;
  }
 }
 void Enqueue() { errors_.Check(context_->enqueueV3(Stream()), "TensorRT enqueueV3 failed"); }
 cudaError_t ReleaseGraph() noexcept {
  if (executable_) {
   if (const auto status = cudaGraphExecDestroy(executable_); status != cudaSuccess) return status;
   executable_ = nullptr;
  }
  if (definition_) {
   if (const auto status = cudaGraphDestroy(definition_); status != cudaSuccess) return status;
   definition_ = nullptr;
  }
  return cudaSuccess;
 }
 // Sample the enqueue's CUDA status before ending capture. No throwing call
 // intervenes, including when TensorRT has already invalidated the capture.
 bool Capture(const RuntimeTensorBuffer& input, std::span<RuntimeTensorBuffer> outputs) {
  capture_available_ = false;
  const auto prior = cudaGetLastError();
  if (prior != cudaErrorNotReady) CudaOperationError::Check(prior, "TensorRT before inference capture");
  const auto stream = Stream();
  const auto begun = cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal);
  if (begun != cudaErrorStreamCaptureUnsupported) CudaOperationError::Check(begun, "begin TensorRT inference capture");
  if (begun == cudaSuccess) {
   const bool issued = context_->enqueueV3(stream);
   const auto submitted = cudaGetLastError();
   const auto ended = cudaStreamEndCapture(stream, &definition_);
   const auto pending = cudaGetLastError();
   if (errors_.CheckCapture(issued, submitted, ended, pending)) {
    if (!definition_) throw std::runtime_error("TensorRT inference capture returned no graph");
    CudaOperationError::Check(cudaGraphInstantiate(&executable_, definition_, 0U), "instantiate TensorRT inference graph");
    // Complete detection graphs clone this fixed definition with the selected
    // outputs. Both executables retire before any context binding can change.
    return true;
   }
  } else {
   const auto pending = cudaGetLastError();
   if (!detail::EngineErrors::capture_refusal(pending)) CudaOperationError::Check(pending, "recover TensorRT inference stream");
  }
  cudaStreamCaptureStatus state{};
  CudaOperationError::Check(cudaStreamIsCapturing(stream, &state), "verify TensorRT inference capture ended");
  if (state != cudaStreamCaptureStatusNone) throw CudaOperationError(cudaErrorStreamCaptureInvalidated, "TensorRT inference stream still in capture");
  if (begun == cudaSuccess) {
   cuda_lane().Synchronize();
   CudaOperationError::Check(ReleaseGraph(), "release unsupported TensorRT inference graph");
   context_.reset();
   CreateContext();
   Bind(input, outputs, false);
  }
  return false;
 }
 [[nodiscard]] RawSubmission Submit(const RuntimeTensorBuffer& input, const std::span<RuntimeTensorBuffer> outputs, const RuntimeContinuation continuation, RuntimeExecutionPurpose purpose) override {
  cuda_lane().Activate();
  const bool reuse = std::exchange(bindings_valid_, false);
  if (!reuse) errors_.clear();
  const bool checking_graph = capture_available_ || definition_ || executable_;
  const bool same = checking_graph && reuse && input_shape_ == input.shape && input_address_ == input.device_data &&
                    std::equal(outputs.begin(), outputs.end(), output_addresses_.begin(), [](const auto& output, const void* address) { return output.device_data == address; });
  // A graph belongs to one context state. A moving reader, input, or failed
  // submission retires it before any binding mutation. Never recapture it.
  if (!same && (definition_ || executable_)) CudaOperationError::Check(ReleaseGraph(), "retire TensorRT inference graph");
  if (reuse && !same) capture_available_ = false;
  if (!context_) CreateContext();
  Bind(input, outputs, reuse);
  if (capture_available_ && purpose == RuntimeExecutionPurpose::Prime) {
   Enqueue();
   cuda_lane().Synchronize();
   errors_.Check(true, "warm TensorRT inference");
   if (!Capture(input, outputs)) Enqueue();
  } else {
   if (capture_available_ && same) Capture(input, outputs);
   if (continuation.timing) DetectorExecution::Stamp(command_stream().native_handle, continuation.timing->begin_ns);
   if (executable_)
    CudaOperationError::Check(cudaGraphLaunch(executable_, Stream()), "launch TensorRT inference graph");
   else
    Enqueue();
  }
  cuda_lane().Record(continuation);
  bindings_valid_ = true;
  return cuda_lane().Receipt(outputs.size());
 }
 [[nodiscard]] RuntimeStatus ReleaseBackendResources() noexcept override {
  if (const auto status = ReleaseGraph(); status != cudaSuccess) return status;
  context_.reset();
  return kRuntimeSuccess;
 }
 std::shared_ptr<const TensorRtSharedState> shared_;
 detail::EngineErrors errors_{detail::TensorRtEngineAccess::ContextErrors(shared_->engine())};
 std::unique_ptr<nvinfer1::IExecutionContext> context_;
 RuntimeShape input_shape_{};
 std::array<RuntimeShape, kMaximumRuntimeOutputs> resolved_shapes_{};
 void* input_address_{};
 std::array<void*, kMaximumRuntimeOutputs> output_addresses_{};
 bool shape_input_ = false;
 bool bindings_valid_ = false;
 bool capture_available_ = false;
 cudaGraph_t definition_{};
 cudaGraphExec_t executable_{};
};
}  // namespace
[[nodiscard]] std::shared_ptr<RuntimeBackend> make_runtime_backend(const RuntimeBackendOptions& options) {
 if (options.serialized_engine_file && (options.kind != RuntimeBackendKind::TensorRt || options.prepared_engine))
  throw std::invalid_argument("serialized engine evidence requires a TensorRT file load");
 if (options.onnx_bytes && (options.kind != RuntimeBackendKind::Onnx || options.onnx_bytes->empty())) throw std::invalid_argument("admitted ONNX bytes require an ONNX runtime lane");
 if (options.prepared_engine && (options.kind != RuntimeBackendKind::TensorRt || options.prepared_engine->cancelled() || options.prepared_engine->device() != options.device ||
                                 options.prepared_engine->model_path() != options.model_path))
  throw std::invalid_argument("prepared TensorRT engine differs from the requested runtime lane");
 switch (options.kind) {
  case RuntimeBackendKind::Onnx: return make_onnx_runtime_backend(options);
  case RuntimeBackendKind::TensorRt: return RuntimeBackend::Own(std::make_unique<TensorRtRuntimeBackend>(std::make_shared<const TensorRtSharedState>(options), options.command_stream));
 }
 throw std::invalid_argument("invalid runtime backend kind");
}
}  // namespace mmltk::backend::ml::runtime
