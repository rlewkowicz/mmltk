#pragma once
#include "deployment_input.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/model_topology.h"
#include <optional>
#include <string_view>

namespace mmltk_onnx {
/// Borrowed graph representation used for interface and computation inspection.
class GraphProto;
class ModelProto;
/// ONNX operation carrying the serialized native trace name.
class NodeProto;
/// Typed declaration describing a graph input or output.
class ValueInfoProto;
}  // namespace mmltk_onnx

namespace mmltk::backend::models::rfdetr::precision {
/// Selects the first noninitializer input or the first declaration if all are initializers,
/// throwing when the graph has no inputs.
const mmltk_onnx::ValueInfoProto& image_input(const mmltk_onnx::GraphProto& graph);
/// Tests an operation scope against the appropriate native or upstream encoder prefix.
bool encoder_region(std::string_view scope, bool native);

/// Borrows module and operation names from a recognized native trace path.
struct Origin {
  /// Qualified native module responsible for the traced call.
  std::string_view module;
  /// Original primitive encoded in the node's trace name.
  std::string_view operation;
};

/// Checks standard domain, path structure and numbered operator suffix before returning the native
/// source.
std::optional<Origin> native_origin(const mmltk_onnx::NodeProto& node);
/// Metadata key identifying the native trace format.
inline constexpr auto native_format_key = "mmltk.rfdetr.trace";
/// Recognizes a model carrying the supported native trace marker.
bool native_trace(const mmltk_onnx::ModelProto& model);
/// Checks native output order for the task before appending the supported trace marker.
void mark_native_trace(mmltk_onnx::ModelProto& model, ModelTask task);
/// Decodes optional deployment provenance and rejects duplicate metadata entries.
std::optional<DeploymentArtifactFact> deployment_fact(const mmltk_onnx::ModelProto&);
/// Removes stored deployment evidence before a precision transformation.
void clear_deployment_fact(mmltk_onnx::ModelProto&);
/// Records the supplied deployment fact in model metadata.
void set_deployment_fact(mmltk_onnx::ModelProto&, const DeploymentArtifactFact&);
/// Verifies reachable operations for declared precision or dynamic profiles, requiring unquantized
/// floating inputs for dynamic execution.
void verify_graph_precision(const mmltk_onnx::ModelProto&,
                            const std::optional<DeploymentArtifactFact>&, bool dynamic = false);
/// Validates the source graph against admitted geometry and any additional mixed-precision
/// constraints.
void check_graph_input(const mmltk_onnx::ModelProto& source,
                       const AdmittedDeploymentInput& admitted, bool mixed);
/// Lifts older standard opsets to version 19, adapting known changes and rejecting operations whose
/// schema cannot be preserved.
void lift_qdq_opset(mmltk_onnx::ModelProto& model);
/// Returns the stored native weight module name or an empty view when absent.
std::string_view weight_module(const mmltk_onnx::NodeProto& node);
/// Canonicalizes recognized native projection weights and normalization geometry before graph
/// planning.
void normalize_native_weights(mmltk_onnx::ModelProto& model);
/// Rewrites eligible graph internals to half precision while maintaining floating input and output
/// interfaces.
void convert_fp16(mmltk_onnx::ModelProto& model);
/// Protects attention accumulation precision when surrounding operations use half precision.
void preserve_attention_accumulation(mmltk_onnx::ModelProto& model);
/// Required channel multiple when aligning patch computation for mixed precision.
inline constexpr int kInt8ChannelAlignment = 32;
/// Transforms recognized patch operations for the requested positive alignment.
void rewrite_patches(mmltk_onnx::ModelProto& model, int multiple);
/// Normalizes native weights, aligns patch computation and infers shapes for calibration.
void prepare_calibration_graph(mmltk_onnx::ModelProto& model,
                               const AdmittedDeploymentInput& admitted);
/// Applies requested precision transformations to a working model, leaving a full-precision request
/// unchanged.
void prepare_deployment_graph(mmltk_onnx::ModelProto& model,
                              const AdmittedDeploymentInput& admitted,
                              DeploymentPrecision precision);
}  // namespace mmltk::backend::models::rfdetr::precision
