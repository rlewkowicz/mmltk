#pragma once
#include "deployment_input.h"
#ifndef ONNX_NAMESPACE
#define ONNX_NAMESPACE mmltk_onnx
#define MMLTK_PRECISION_UNDEF_ONNX_NAMESPACE
#endif
#ifndef ONNX_ML
#define ONNX_ML 1
#endif
#include <onnx/onnx_pb.h>
#ifdef MMLTK_PRECISION_UNDEF_ONNX_NAMESPACE
#undef ONNX_NAMESPACE
#undef MMLTK_PRECISION_UNDEF_ONNX_NAMESPACE
#endif
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mmltk::backend::models::rfdetr::precision {
using Graph = mmltk_onnx::GraphProto;
using Model = mmltk_onnx::ModelProto;
using Node = mmltk_onnx::NodeProto;
using Tensor = mmltk_onnx::TensorProto;
using Value = mmltk_onnx::ValueInfoProto;
using Attribute = mmltk_onnx::AttributeProto;
using Names = std::unordered_set<std::string>;
struct Operand { const Node* node; int slot; };
struct Index final {
 explicit Index(const Graph& graph);
 const Node* producer(const std::string& value) const;
 const Tensor* constant(const std::string& value) const;
 std::span<const Operand> readers(const std::string& value) const;
 std::vector<std::int64_t> shape(const std::string& value) const;
 std::unordered_map<std::string, const Node*> producers;
 std::unordered_map<std::string, const Tensor*> constants;
 std::unordered_map<std::string, std::vector<Operand>> consumers;
 std::unordered_map<std::string, const Value*> declarations;
 std::unordered_map<std::string, int> occurrences;
 Names outputs;
};
template<class G, class F> void visit_graphs(G& graph, const F& visit) {
 visit(graph);
 if constexpr (std::is_const_v<G>) {
  for (const auto& node : graph.node()) for (const auto& attr : node.attribute()) {
   if (attr.has_g()) visit_graphs(attr.g(), visit);
   for (const auto& nested : attr.graphs()) visit_graphs(nested, visit);
  }
 } else {
  for (auto& node : *graph.mutable_node()) for (auto& attr : *node.mutable_attribute()) {
   if (attr.has_g()) visit_graphs(*attr.mutable_g(), visit);
   for (auto& nested : *attr.mutable_graphs()) visit_graphs(nested, visit);
  }
 }
}
const Value& image_input(const Graph& graph);
const Attribute* attribute(const Node& node, std::string_view name);
std::int64_t integer(const Node& node, std::string_view name, std::int64_t fallback);
bool one_of(std::string_view value, std::initializer_list<std::string_view> options);
Names tensor_names(const Graph& graph);
std::string unique_name(std::string base, Names& taken);
Tensor& append_integers(Graph& graph, std::string name, std::span<const std::int64_t> data);
std::vector<std::int64_t> integers(const Tensor& data);
std::size_t element_count(const Tensor& tensor);
std::string floating_bytes(const Tensor& tensor);
void infer_shapes(Model& model);
// A path is recognized only when all three serialized origin components agree.
struct Origin { std::string_view module, operation; };
std::optional<Origin> native_origin(const Node& node);
inline constexpr auto native_format_key = "mmltk.rfdetr.trace";
bool native_trace(const Model& model);
void mark_native_trace(Model& model, ModelTask task);
void check_graph_input(const Model& source, const AdmittedDeploymentInput& admitted, bool mixed);
void lift_qdq_opset(Model& model);
std::string_view weight_module(const Node& node);
void normalize_native_weights(Model& model);
void convert_fp16(Model& model);
void rewrite_patches(Model& model, int multiple);
void prepare_calibration_graph(Model& model, const AdmittedDeploymentInput& admitted);
void prepare_deployment_graph(Model& model, const AdmittedDeploymentInput& admitted, DeploymentPrecision precision);
}  // namespace mmltk::backend::models::rfdetr::precision
