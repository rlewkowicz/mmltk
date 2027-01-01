#pragma once
#include "backend_factory.h"
#include <cuda_runtime_api.h>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace mmltk::backend::ml::runtime {
class TensorRtEngine;

/// Owns a lane-specific execution context and recorder while the shared engine outlives the lane.
/// Create the context under the engine lock so it inherits only its own recorder.
class TensorRtContext final {
public:
  /// Create an independent execution context under locked recorder installation and report the
  /// named operation on failure.
  explicit TensorRtContext(
      const TensorRtEngine&,
      std::string_view operation = "TensorRT failed to create an execution context");
  /// Release the native context before its private error recorder.
  ~TensorRtContext();
  /// Forbid sharing mutable execution bindings by copying the context.
  TensorRtContext(const TensorRtContext&) = delete;
  /// Prevent assignment from disconnecting a context from its recorder.
  TensorRtContext& operator=(const TensorRtContext&) = delete;
  /// Return bounded shapes only for an available engine with the specified float input and output
  /// as its sole bindings.
  [[nodiscard]] static std::optional<std::array<RuntimeShape, 2>> FloatPair(const TensorRtEngine&,
                                                                            const char* input,
                                                                            const char* output);
  /// Read the context device memory requirement in bytes under the inspection lock of an available
  /// engine.
  [[nodiscard]] static std::uint64_t DeviceMemorySize(const TensorRtEngine&);
  /// Set dimensions for a named input and report shape rejection using the operation label.
  void SetInputShape(const char* name, const RuntimeShape&, std::string_view operation);
  /// Bind a borrowed device input address to the named tensor.
  void SetInputAddress(const char* name, const void*, std::string_view operation);
  /// Resolve output dimensions and report incomplete shape inference.
  void InferShapes(std::string_view operation);
  /// Return a named output's dimensions after inference or report invalid rank or execution errors.
  [[nodiscard]] RuntimeShape OutputShape(const char* name, std::string_view operation) const;
  /// Set the caller-owned destination address for a named output.
  void SetOutputAddress(const char* name, void*, std::string_view operation);
  /// Submit the context on the provided stream and check recorded failures.
  void Enqueue(cudaStream_t, std::string_view operation);
  /// Try enqueueing without throwing so capture can end before diagnostics are evaluated.
  [[nodiscard]] bool TryEnqueue(cudaStream_t) noexcept;
  /// Reconcile enqueue acceptance and CUDA status samples after ending stream capture.
  [[nodiscard]] bool CheckCapture(bool issued, cudaError_t submitted, cudaError_t ended,
                                  cudaError_t pending) const;
  /// Check operation success against the execution context's private recorder.
  void Check(bool succeeded, std::string_view operation) const;
  /// Clear prior context error evidence before the next operation.
  void Clear() noexcept;

private:
  struct State;
  /// Keeps the recorder and its dependent context under one lifetime owner.
  std::unique_ptr<State> state_;
};

/// Leaves failed CUDA graph handles in lane custody so the owner can decide how to retire them.
struct TensorRtGraph final {
  /// Holds the captured graph definition that other graphs may clone.
  cudaGraph_t definition{};
  /// Holds the instantiated graph used for replay.
  cudaGraphExec_t executable{};
  /// Start with neither a captured definition nor a replay executable.
  TensorRtGraph() = default;
  /// Prohibit copying graph handles with explicit destruction responsibilities.
  TensorRtGraph(const TensorRtGraph&) = delete;
  /// Disallow overwriting graph handles through copy assignment.
  TensorRtGraph& operator=(const TensorRtGraph&) = delete;

  /// Check whether either graph handle still requires custody.
  explicit operator bool() const noexcept { return definition || executable; }

  /// End capture on the supplied stream and retain the resulting definition.
  [[nodiscard]] cudaError_t EndCapture(cudaStream_t stream) noexcept {
    return cudaStreamEndCapture(stream, &definition);
  }

  /// Create an executable from the retained graph and return the native status.
  [[nodiscard]] cudaError_t Instantiate() noexcept {
    return cudaGraphInstantiate(&executable, definition, 0U);
  }

  /// Queue replay on the specified CUDA stream without synchronizing it.
  [[nodiscard]] cudaError_t Launch(cudaStream_t stream) const noexcept {
    return cudaGraphLaunch(executable, stream);
  }

  /// Destroy the executable and clear its handle only on success.
  [[nodiscard]] cudaError_t ReleaseExecutable() noexcept {
    const auto status = executable ? cudaGraphExecDestroy(executable) : cudaSuccess;
    if (status == cudaSuccess)
      executable = nullptr;
    return status;
  }

  /// Destroy the definition and preserve its handle on failure for later retirement.
  [[nodiscard]] cudaError_t ReleaseDefinition() noexcept {
    const auto status = definition ? cudaGraphDestroy(definition) : cudaSuccess;
    if (status == cudaSuccess)
      definition = nullptr;
    return status;
  }
};
}  // namespace mmltk::backend::ml::runtime
