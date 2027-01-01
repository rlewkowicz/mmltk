#include "backend/ml/runtime/tensorrt_context.h"
#include <NvInfer.h>
#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <string>
#include "tensorrt_engine_access.h"
#include "tensorrt_errors.h"
#include "backend/ml/runtime/tensorrt_runtime.h"

namespace mmltk::backend::ml::runtime {
/// Keeps the lane's private recorder alive through execution context destruction.
struct TensorRtContext::State {
  /// Collects typed TensorRT errors from this execution context alone.
  detail::EngineErrors errors;
  /// Owns native execution state created under the engine lock.
  std::unique_ptr<nvinfer1::IExecutionContext> context;

  /// Create a context while the engine temporarily exposes this lane's error recorder.
  State(const TensorRtEngine& engine, std::string_view operation)
      : errors(detail::TensorRtEngineAccess::ContextErrors(engine)),
        context(detail::TensorRtEngineAccess(engine, &errors).CreateContext(operation)) {}
};

TensorRtContext::TensorRtContext(const TensorRtEngine& engine, std::string_view operation) {
  if (!engine.available())
    throw std::logic_error(std::string(operation));
  state_ = std::make_unique<State>(engine, operation);
}

TensorRtContext::~TensorRtContext() = default;

std::optional<std::array<RuntimeShape, 2>> TensorRtContext::FloatPair(const TensorRtEngine& engine,
                                                                      const char* input,
                                                                      const char* output) {
  if (!engine.available())
    return {};
  const detail::TensorRtEngineAccess access(engine);
  const auto& native = access.inspect();
  /// Names TensorRT's input and output roles when checking a two-tensor model.
  using Mode = nvinfer1::TensorIOMode;
  /// Identifies the required float data type during paired binding inspection.
  using Type = nvinfer1::DataType;
  if (native.getNbIOTensors() != 2 || native.getTensorIOMode(input) != Mode::kINPUT ||
      native.getTensorIOMode(output) != Mode::kOUTPUT ||
      native.getTensorDataType(input) != Type::kFLOAT ||
      native.getTensorDataType(output) != Type::kFLOAT)
    return {};
  std::array<RuntimeShape, 2> shapes;
  for (std::size_t i = 0; i < shapes.size(); ++i) {
    const auto shape = detail::try_runtime_shape(native.getTensorShape(i ? output : input));
    if (!shape)
      return {};
    shapes[i] = *shape;
  }
  return shapes;
}

std::uint64_t TensorRtContext::DeviceMemorySize(const TensorRtEngine& engine) {
  return detail::TensorRtEngineAccess(engine).inspect().getDeviceMemorySizeV2();
}

void TensorRtContext::SetInputShape(const char* name, const RuntimeShape& shape,
                                    std::string_view operation) {
  static_assert(kMaximumRuntimeRank <= nvinfer1::Dims::MAX_DIMS);
  nvinfer1::Dims dimensions{};
  dimensions.nbDims = shape.rank;
  std::ranges::copy(shape.active(), dimensions.d);
  if (!state_->context->setInputShape(name, dimensions))
    Check(false, operation);
}

void TensorRtContext::SetInputAddress(const char* name, const void* address,
                                      std::string_view operation) {
  if (!state_->context->setInputTensorAddress(name, address))
    Check(false, operation);
}

void TensorRtContext::InferShapes(std::string_view operation) {
  if (state_->context->inferShapes(0, nullptr) != 0)
    Check(false, operation);
}

RuntimeShape TensorRtContext::OutputShape(const char* name, std::string_view operation) const {
  const auto shape = detail::try_runtime_shape(state_->context->getTensorShape(name));
  if (!shape)
    Check(false, operation);
  return *shape;
}

void TensorRtContext::SetOutputAddress(const char* name, void* address,
                                       std::string_view operation) {
  if (!state_->context->setOutputTensorAddress(name, address))
    Check(false, operation);
}

void TensorRtContext::Enqueue(cudaStream_t stream, std::string_view operation) {
  Check(TryEnqueue(stream), operation);
}

bool TensorRtContext::TryEnqueue(cudaStream_t stream) noexcept {
  return state_->context->enqueueV3(stream);
}

bool TensorRtContext::CheckCapture(bool issued, cudaError_t submitted, cudaError_t ended,
                                   cudaError_t pending) const {
  return state_->errors.CheckCapture(issued, submitted, ended, pending);
}

void TensorRtContext::Check(bool succeeded, std::string_view operation) const {
  state_->errors.Check(succeeded, operation);
}

void TensorRtContext::Clear() noexcept {
  state_->errors.clear();
}
}  // namespace mmltk::backend::ml::runtime
