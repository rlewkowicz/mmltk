module;
#include <string>
#include "backend/ml/cuda/tensor_readback.h"
/// Defines the boundary between native RF-DETR tracing and ONNX graph rewriting.
export module mmltk.backend.models.rfdetr.model_export.onnx_lowering;

export namespace mmltk::backend::models::rfdetr {
/// Only ONNX operator set version implemented by the native lowering pass.
constexpr int kSupportedOnnxExportOpsetVersion = 19;
/// Nonthrowing callback resolving a named initializer in a borrowed opaque context.
using OnnxInitializerLookup = const void* (*)(const void*, const std::string&) noexcept;

/// Supplies the mutable graph, parameter lookup and serialization storage for one pass.
struct OnnxLoweringRequest final {
  /// Required borrowed TorchScript graph rewritten in place.
  void* graph = nullptr;
  /// Caller-owned object passed through to initializer resolution.
  const void* initializer_context = nullptr;
  /// Function used to resolve traced parameter names.
  OnnxInitializerLookup find_initializer = nullptr;
  /// Required owner of host staging buffers for device tensors.
  mmltk::backend::ml::cuda::TensorReadbackBuffers* readback = nullptr;
};

/// Throws when the requested operator set differs from the supported export version.
void validate_supported_onnx_export_opset(int opset_version);
/// Stages tensors, lowers the borrowed graph and rejects unsupported operations before
/// serialization.
void lower_graph_for_onnx_export(const OnnxLoweringRequest& request);
}  // namespace mmltk::backend::models::rfdetr
