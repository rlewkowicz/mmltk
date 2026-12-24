#pragma once
#include <NvInfer.h>
#include <memory>
#include <mutex>
#include "tensorrt_errors.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
namespace mmltk::backend::ml::runtime::detail {
class TensorRtEngineAccess final {
public:
 explicit TensorRtEngineAccess(const TensorRtEngine& owner, EngineErrors* creation_errors = nullptr);
 ~TensorRtEngineAccess();
 [[nodiscard]] const nvinfer1::ICudaEngine& inspect() const noexcept { return engine_; }
 [[nodiscard]] std::unique_ptr<nvinfer1::IExecutionContext> CreateContext() const;
 [[nodiscard]] static EngineErrors ContextErrors(const TensorRtEngine& owner) noexcept;

private:
 std::lock_guard<std::mutex> lock_;
 nvinfer1::ICudaEngine& engine_;
 EngineErrors* creation_errors_;
 nvinfer1::IErrorRecorder* previous_{};
};
}  // namespace mmltk::backend::ml::runtime::detail
