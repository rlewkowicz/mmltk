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
#include "tensorrt_engine_access.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/ml/runtime/tensorrt_context.h"
#include <optional>

namespace mmltk::backend::ml::runtime {
namespace {
// CLEANUP-IGNORE: This exhaustive TensorRT-to-runtime conversion owns a distinct external ABI boundary.
/// Translate supported TensorRT floating, integer and boolean bindings and reject unknown scalar
/// types.
[[nodiscard]] RuntimeElementType runtime_element_type(const nvinfer1::DataType value) {
  switch (value) {
    case nvinfer1::DataType::kFLOAT:
      return RuntimeElementType::Float32;
    case nvinfer1::DataType::kHALF:
      return RuntimeElementType::Float16;
    case nvinfer1::DataType::kINT32:
      return RuntimeElementType::Int32;
    case nvinfer1::DataType::kINT64:
      return RuntimeElementType::Int64;
    case nvinfer1::DataType::kBOOL:
      return RuntimeElementType::Bool;
    default:
      throw std::runtime_error("unsupported TensorRT tensor element type");
  }
}

/// Read one named input and bounded named outputs with any profile limits from the engine.
[[nodiscard]] RuntimeModelInfo read_model_info(const TensorRtEngine& owner,
                                               const std::filesystem::path& model_path) {
  const detail::TensorRtEngineAccess access(owner);
  const auto& native = access.inspect();
  RuntimeModelInfo info{};
  info.model_path = model_path;
  for (std::int32_t index = 0; index < native.getNbIOTensors(); ++index) {
    const char* name = native.getIOTensorName(index);
    if (name == nullptr) {
      throw std::runtime_error("TensorRT exposed an unnamed model tensor");
    }
    RuntimeTensorDescriptor descriptor{
      .name = name,
      .shape = detail::runtime_shape(native.getTensorShape(name)),
      .element_type = runtime_element_type(native.getTensorDataType(name)),
    };
    if (native.getTensorIOMode(name) == nvinfer1::TensorIOMode::kINPUT) {
      if (!info.input.name.empty()) {
        throw std::runtime_error("runtime backend requires exactly one model input");
      }
      info.input = std::move(descriptor);
      continue;
    }
    if (info.output_count == kMaximumRuntimeOutputs) {
      throw std::runtime_error("model output count exceeds the public runtime bound");
    }
    info.outputs[info.output_count++] = std::move(descriptor);
  }
  if (info.input.name.empty()) {
    throw std::runtime_error("runtime backend requires exactly one model input");
  }
  if (!native.isShapeInferenceIO(info.input.name.c_str())) {
    const auto& declared = info.input.shape;
    if (!std::ranges::contains(declared.active(), -1)) {
      info.input_profile = RuntimeInputProfile{declared, declared};
    } else {
      const auto name = info.input.name.c_str();
      const auto minimum = native.getProfileShape(name, 0, nvinfer1::OptProfileSelector::kMIN);
      const auto maximum = native.getProfileShape(name, 0, nvinfer1::OptProfileSelector::kMAX);
      if (minimum.nbDims == declared.rank && maximum.nbDims == declared.rank)
        info.input_profile =
            RuntimeInputProfile{detail::runtime_shape(minimum), detail::runtime_shape(maximum)};
    }
  }
  return info;
}

/// Project device and build permissions while preserving the model-defined types used by TensorRT
/// 11.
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

/// Shares immutable engine state across lanes and serializes persistence operations.
class TensorRtSharedState final {
public:
  /// Adopt or construct the requested engine and read its model metadata for subsequent lane
  /// creation.
  explicit TensorRtSharedState(const RuntimeBackendOptions& options)
      : engine_(options.prepared_engine ? options.prepared_engine
                                        : std::make_shared<TensorRtEngine>(
                                              options.model_path, make_engine_options(options))),
        model_info_(read_model_info(*engine_, options.model_path)),
        device_(options.device) {}

  /// Borrow the engine that must outlive each dependent execution context.
  [[nodiscard]] const TensorRtEngine& engine() const noexcept { return *engine_; }

  /// Return the inspected descriptors common to every lane of this model.
  [[nodiscard]] const RuntimeModelInfo& model_info() const noexcept { return model_info_; }

  /// Expose the CUDA ordinal selected for the shared engine.
  [[nodiscard]] std::int32_t device() const noexcept { return device_; }

  /// Serialize persistence requests for this engine under the shared save lock.
  void Save(const std::filesystem::path& path) const {
    std::lock_guard lock(save_mutex_);
    engine_->Save(path);
  }

private:
  /// Extends engine lifetime across independent execution contexts.
  std::shared_ptr<const TensorRtEngine> engine_;
  /// Caches binding descriptors and profile limits for submission checks.
  RuntimeModelInfo model_info_;
  /// Associates all lanes of this model with the same CUDA device.
  std::int32_t device_ = -1;
  /// Prevents overlapping engine saves by lanes sharing this state.
  mutable std::mutex save_mutex_;
};

/// Runs TensorRT on one stream with lane-local bindings and optional fixed CUDA graph replay.
class TensorRtRuntimeBackend final : public RuntimeBackend {
public:
  /// Create a private context and allow capture for a fixed profile on a suitable nonblocking
  /// stream.
  explicit TensorRtRuntimeBackend(std::shared_ptr<const TensorRtSharedState> shared,
                                  BorrowedCommandStream stream)
      : RuntimeBackend(shared->device(), stream), shared_(std::move(shared)) {
    shape_input_ = detail::TensorRtEngineAccess(shared_->engine())
                       .inspect()
                       .isShapeInferenceIO(model_info().input.name.c_str());
    const auto& profile = model_info().input_profile;
    const auto native_stream = Stream();
    if (profile && profile->minimum == profile->maximum && native_stream &&
        native_stream != cudaStreamLegacy && native_stream != cudaStreamPerThread) {
      unsigned flags{};
      CudaOperationError::Check(cudaStreamGetFlags(native_stream, &flags),
                                "inspect TensorRT execution stream");
      capture_available_ = (flags & cudaStreamNonBlocking) != 0;
    }
    CreateContext();
  }

  /// Borrow shared model descriptors without inspecting the engine for each run.
  [[nodiscard]] const RuntimeModelInfo& model_info() const noexcept override {
    return shared_->model_info();
  }

  /// Create a separately owned lane on the supplied stream while sharing the engine.
  [[nodiscard]] std::shared_ptr<RuntimeBackend> MakeLane(
      BorrowedCommandStream stream) const override {
    return Own(std::make_unique<TensorRtRuntimeBackend>(shared_, stream));
  }

  /// Borrow the captured graph or return zero without executable, valid bindings and matching
  /// non-shape input address, dimensions and type.
  [[nodiscard]] std::uintptr_t CapturedInference(
      const RuntimeTensorBuffer& input) const noexcept override {
    if (!bindings_valid_ || shape_input_ || !graph_.executable ||
        input_address_ != input.device_data || input_shape_ != input.shape ||
        input.element_type != model_info().input.element_type)
      return 0;
    return reinterpret_cast<std::uintptr_t>(graph_.definition);
  }

  /// Persist the shared engine through its serialized save path.
  void SaveCompiledModel(const std::filesystem::path& path) const override { shared_->Save(path); }

private:
  /// Recover the lane's native CUDA stream from the borrowed command handle.
  cudaStream_t Stream() const noexcept {
    return reinterpret_cast<cudaStream_t>(cuda_lane().native_stream());
  }

  /// Create an execution context owned exclusively by this lane.
  void CreateContext() { context_.emplace(shared_->engine()); }

  /// Resolve shapes and validate device buffers before binding them, reevaluating mutable shape
  /// inputs.
  void Bind(const RuntimeTensorBuffer& input, std::span<RuntimeTensorBuffer> outputs, bool reuse) {
    const RuntimeModelInfo& info = shared_->model_info();
    const bool changed_shape = !reuse || input.shape != input_shape_;
    constexpr auto bind_input = "TensorRT failed to bind the model input";
    constexpr auto bind_output = "TensorRT failed to bind a model output";
    if (changed_shape)
      context_->SetInputShape(info.input.name.c_str(), input.shape, bind_input);
    if (!reuse || input_address_ != input.device_data)
      context_->SetInputAddress(info.input.name.c_str(), input.device_data, bind_input);
    input_address_ = input.device_data;
    input_shape_ = input.shape;
    // Shape-tensor values can change in place.
    if (changed_shape || shape_input_) {
      context_->InferShapes("TensorRT model shapes are not fully specified");
      for (std::size_t i = 0; i < outputs.size(); ++i)
        resolved_shapes_[i] = context_->OutputShape(info.outputs[i].name.c_str(), bind_output);
    }
    for (std::size_t i = 0; i < outputs.size(); ++i)
      static_cast<void>(
          validate_runtime_tensor_buffer(info.outputs[i], outputs[i], &resolved_shapes_[i]));
    for (std::size_t i = 0; i < outputs.size(); ++i) {
      outputs[i].shape = resolved_shapes_[i];
      if (!reuse || output_addresses_[i] != outputs[i].device_data)
        context_->SetOutputAddress(info.outputs[i].name.c_str(), outputs[i].device_data,
                                   bind_output);
      output_addresses_[i] = outputs[i].device_data;
    }
  }

  /// Submit the current TensorRT context on the lane stream with error checks.
  void Enqueue() { context_->Enqueue(Stream(), "TensorRT enqueueV3 failed"); }

  /// Release the executable before its graph definition and stop on destruction failure.
  cudaError_t ReleaseGraph() noexcept {
    if (const auto status = graph_.ReleaseExecutable(); status != cudaSuccess)
      return status;
    return graph_.ReleaseDefinition();
  }

  /// Attempt capture once, sampling CUDA status before ending capture and separating refusal from
  /// execution failure. Read the status before any call that could throw, even after invalidation.
  bool Capture(const RuntimeTensorBuffer& input, std::span<RuntimeTensorBuffer> outputs) {
    capture_available_ = false;
    const auto prior = cudaGetLastError();
    if (prior != cudaErrorNotReady)
      CudaOperationError::Check(prior, "TensorRT before inference capture");
    const auto stream = Stream();
    const auto begun = cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal);
    if (begun != cudaErrorStreamCaptureUnsupported)
      CudaOperationError::Check(begun, "begin TensorRT inference capture");
    if (begun == cudaSuccess) {
      const bool issued = context_->TryEnqueue(stream);
      const auto submitted = cudaGetLastError();
      const auto ended = graph_.EndCapture(stream);
      const auto pending = cudaGetLastError();
      if (context_->CheckCapture(issued, submitted, ended, pending)) {
        if (!graph_.definition)
          throw std::runtime_error("TensorRT inference capture returned no graph");
        CudaOperationError::Check(graph_.Instantiate(), "instantiate TensorRT inference graph");
        // Complete detection graphs clone this fixed definition with the selected
        // outputs. Both executables retire before any context binding can change.
        return true;
      }
    } else {
      const auto pending = cudaGetLastError();
      if (!detail::EngineErrors::capture_refusal(pending))
        CudaOperationError::Check(pending, "recover TensorRT inference stream");
    }
    cudaStreamCaptureStatus state{};
    CudaOperationError::Check(cudaStreamIsCapturing(stream, &state),
                              "verify TensorRT inference capture ended");
    if (state != cudaStreamCaptureStatusNone)
      throw CudaOperationError(cudaErrorStreamCaptureInvalidated,
                               "TensorRT inference stream still in capture");
    if (begun == cudaSuccess) {
      cuda_lane().Synchronize();
      CudaOperationError::Check(ReleaseGraph(), "release unsupported TensorRT inference graph");
      context_.reset();
      CreateContext();
      Bind(input, outputs, false);
    }
    return false;
  }

  /// Retire stale graph bindings before mutation, then prime, replay or enqueue and record
  /// completion after the continuation.
  [[nodiscard]] RawSubmission Submit(const RuntimeTensorBuffer& input,
                                     const std::span<RuntimeTensorBuffer> outputs,
                                     const RuntimeContinuation continuation,
                                     RuntimeExecutionPurpose purpose) override {
    cuda_lane().Activate();
    const bool reuse = std::exchange(bindings_valid_, false);
    if (!reuse && context_)
      context_->Clear();
    const bool checking_graph = capture_available_ || graph_;
    const bool same = checking_graph && reuse && input_shape_ == input.shape &&
                      input_address_ == input.device_data &&
                      std::equal(outputs.begin(), outputs.end(), output_addresses_.begin(),
                                 [](const auto& output, const void* address) {
                                   return output.device_data == address;
                                 });
    // A graph belongs to one context state. A moving reader, input, or failed
    // submission retires it before any binding mutation. Never recapture it.
    if (!same && graph_)
      CudaOperationError::Check(ReleaseGraph(), "retire TensorRT inference graph");
    if (reuse && !same)
      capture_available_ = false;
    if (!context_)
      CreateContext();
    Bind(input, outputs, reuse);
    if (capture_available_ && purpose == RuntimeExecutionPurpose::Prime) {
      Enqueue();
      cuda_lane().Synchronize();
      context_->Check(true, "warm TensorRT inference");
      if (!Capture(input, outputs))
        Enqueue();
    } else {
      if (capture_available_ && same)
        Capture(input, outputs);
      if (continuation.timing)
        DetectorExecution::Stamp(command_stream().native_handle, continuation.timing->begin_ns);
      if (graph_.executable)
        CudaOperationError::Check(graph_.Launch(Stream()), "launch TensorRT inference graph");
      else
        Enqueue();
    }
    cuda_lane().Record(continuation);
    bindings_valid_ = true;
    return cuda_lane().Receipt(outputs.size());
  }

  /// Release graph resources before destroying the lane's context and report the first failure.
  [[nodiscard]] RuntimeStatus ReleaseBackendResources() noexcept override {
    if (const auto status = ReleaseGraph(); status != cudaSuccess)
      return status;
    context_.reset();
    return kRuntimeSuccess;
  }

  /// Keeps the engine and its descriptors alive for the private context.
  std::shared_ptr<const TensorRtSharedState> shared_;
  /// Owns execution state specific to this stream and its current bindings.
  std::optional<TensorRtContext> context_;
  /// Caches the input dimensions used for the last binding pass.
  RuntimeShape input_shape_{};
  /// Records inferred output dimensions used to validate each destination.
  std::array<RuntimeShape, kMaximumRuntimeOutputs> resolved_shapes_{};
  /// Identifies the input allocation required for graph reuse.
  void* input_address_{};
  /// Preserves the ordered output addresses captured by the context.
  std::array<void*, kMaximumRuntimeOutputs> output_addresses_{};
  /// Requires shape inference to account for data that may change at a stable address.
  bool shape_input_ = false;
  /// Allows reuse only after a successful submission established all bindings.
  bool bindings_valid_ = false;
  /// Tracks the remaining opportunity to capture a fixed set of bindings.
  bool capture_available_ = false;
  /// Owns the captured definition and executable for this precise context state.
  TensorRtGraph graph_;
};
}  // namespace

[[nodiscard]] std::shared_ptr<RuntimeBackend> make_runtime_backend(
    const RuntimeBackendOptions& options) {
  if (options.serialized_engine_file &&
      (options.kind != RuntimeBackendKind::TensorRt || options.prepared_engine))
    throw std::invalid_argument("serialized engine evidence requires a TensorRT file load");
  if (options.onnx_bytes &&
      (options.kind != RuntimeBackendKind::Onnx || options.onnx_bytes->empty()))
    throw std::invalid_argument("admitted ONNX bytes require an ONNX runtime lane");
  if (options.prepared_engine &&
      (options.kind != RuntimeBackendKind::TensorRt || options.prepared_engine->cancelled() ||
       options.prepared_engine->device() != options.device ||
       options.prepared_engine->model_path() != options.model_path))
    throw std::invalid_argument("prepared TensorRT engine differs from the requested runtime lane");
  switch (options.kind) {
    case RuntimeBackendKind::Onnx:
      return make_onnx_runtime_backend(options);
    case RuntimeBackendKind::TensorRt:
      return RuntimeBackend::Own(std::make_unique<TensorRtRuntimeBackend>(
          std::make_shared<const TensorRtSharedState>(options), options.command_stream));
  }
  throw std::invalid_argument("invalid runtime backend kind");
}
}  // namespace mmltk::backend::ml::runtime
