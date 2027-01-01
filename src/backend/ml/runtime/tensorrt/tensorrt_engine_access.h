#pragma once
#include <NvInfer.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include "tensorrt_errors.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"

/// Contains the native TensorRT inspection and context creation boundary.
namespace mmltk::backend::ml::runtime::detail {
/// Convert TensorRT dimensions to a bounded runtime shape or return empty for invalid rank.
[[nodiscard]] inline std::optional<RuntimeShape> try_runtime_shape(const nvinfer1::Dims& dims) {
  static_assert(kMaximumRuntimeRank <= nvinfer1::Dims::MAX_DIMS);
  if (dims.nbDims < 0 || dims.nbDims > static_cast<std::int32_t>(kMaximumRuntimeRank))
    return {};
  return RuntimeShape::From({dims.d, static_cast<std::size_t>(dims.nbDims)});
}

/// Require a representable TensorRT shape and throw when its rank is out of bounds.
[[nodiscard]] inline RuntimeShape runtime_shape(const nvinfer1::Dims& dims) {
  const auto shape = try_runtime_shape(dims);
  if (!shape)
    throw std::runtime_error("TensorRT tensor rank exceeds the public bound");
  return *shape;
}

/// Locks a shared engine during inspection or temporary installation of a context-specific
/// recorder.
class TensorRtEngineAccess final {
public:
  /// Acquire exclusive engine access and optionally install the creating lane's recorder.
  explicit TensorRtEngineAccess(const TensorRtEngine& owner,
                                EngineErrors* creation_errors = nullptr);
  /// Restore the previous error recorder before releasing the engine lock.
  ~TensorRtEngineAccess();

  /// Borrow the native engine for inspection while the access guard lives.
  [[nodiscard]] const nvinfer1::ICudaEngine& inspect() const noexcept { return engine_; }

  /// Construct an independently owned execution context and report creation errors under the
  /// supplied operation name.
  [[nodiscard]] std::unique_ptr<nvinfer1::IExecutionContext> CreateContext(
      std::string_view operation = "TensorRT failed to create an execution context") const;
  /// Create a fresh recorder associated with the engine owner's logger.
  [[nodiscard]] static EngineErrors ContextErrors(const TensorRtEngine& owner) noexcept;

private:
  /// Keeps recorder changes and native inspection serialized for this guard's lifetime.
  std::lock_guard<std::mutex> lock_;
  /// Borrows the underlying engine while its owning object remains alive.
  nvinfer1::ICudaEngine& engine_;
  /// Optionally points to the recorder inherited by the context being created.
  EngineErrors* creation_errors_;
  /// Preserves the original engine recorder for restoration on guard exit.
  nvinfer1::IErrorRecorder* previous_{};
};
}  // namespace mmltk::backend::ml::runtime::detail
