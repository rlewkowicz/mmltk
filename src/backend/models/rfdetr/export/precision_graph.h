#pragma once
#include "deployment_input.h"
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/backend/models/rfdetr/contract/model_topology.h"
#include <optional>
#include <string_view>
namespace mmltk_onnx {
class GraphProto;
class ModelProto;
class NodeProto;
class ValueInfoProto;
}  // namespace mmltk_onnx
namespace mmltk::backend::models::rfdetr::precision {
const mmltk_onnx::ValueInfoProto& image_input(const mmltk_onnx::GraphProto& graph);
bool encoder_region(std::string_view scope, bool native);
// A path is recognized only when all three serialized origin components agree.
struct Origin {
 std::string_view module, operation;
};
std::optional<Origin> native_origin(const mmltk_onnx::NodeProto& node);
inline constexpr auto native_format_key = "mmltk.rfdetr.trace";
bool native_trace(const mmltk_onnx::ModelProto& model);
void mark_native_trace(mmltk_onnx::ModelProto& model, ModelTask task);
std::optional<DeploymentArtifactFact> deployment_fact(const mmltk_onnx::ModelProto&);
void clear_deployment_fact(mmltk_onnx::ModelProto&);
void set_deployment_fact(mmltk_onnx::ModelProto&, const DeploymentArtifactFact&);
void verify_graph_precision(const mmltk_onnx::ModelProto&, const std::optional<DeploymentArtifactFact>&, bool dynamic = false);
void check_graph_input(const mmltk_onnx::ModelProto& source, const AdmittedDeploymentInput& admitted, bool mixed);
void lift_qdq_opset(mmltk_onnx::ModelProto& model);
std::string_view weight_module(const mmltk_onnx::NodeProto& node);
void normalize_native_weights(mmltk_onnx::ModelProto& model);
void convert_fp16(mmltk_onnx::ModelProto& model);
void preserve_attention_accumulation(mmltk_onnx::ModelProto& model);
void rewrite_patches(mmltk_onnx::ModelProto& model, int multiple);
void prepare_calibration_graph(mmltk_onnx::ModelProto& model, const AdmittedDeploymentInput& admitted);
void prepare_deployment_graph(mmltk_onnx::ModelProto& model, const AdmittedDeploymentInput& admitted, DeploymentPrecision precision);
}  // namespace mmltk::backend::models::rfdetr::precision
